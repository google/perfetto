/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "src/profiling/smaps/archive_entry_resolver.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <cerrno>

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>

#include "perfetto/base/build_config.h"
#include "perfetto/base/compiler.h"
#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/murmur_hash.h"
#include "perfetto/ext/base/scoped_file.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/utils.h"
#include "src/profiling/smaps/zip_central_directory.h"

#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX_BUT_NOT_QNX) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
#include <sys/vfs.h>
#endif

namespace perfetto {
namespace profiling {
namespace {

// Bounds traced_perf RSS during system-wide ticks.
constexpr size_t kMaxCachedIndexBytes = 4 * 1024 * 1024;
constexpr size_t kMaxNegativeCacheEntries = 512;

#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX_BUT_NOT_QNX) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
// Matches INCFS_MAGIC_NUMBER ("INCFS") without pulling <linux/incrementalfs.h>
// (which omits <climits> for ULONG_MAX on some Android header sets).
constexpr uint64_t kIncfsMagic = 0x5346434e49ull;
#endif

bool IsTransientOpenError(int err) {
  return err == EMFILE || err == ENFILE || err == ENOMEM;
}

bool IsSafeToReadWithoutBlocking(int fd) {
#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX_BUT_NOT_QNX) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
  struct statfs fs{};
  if (PERFETTO_EINTR(fstatfs(fd, &fs)) != 0) {
    return false;
  }
  PERFETTO_MSAN_UNPOISON(&fs, sizeof(fs));
  // IncFS does not support non-blocking reads: pread() can wake the dataloader
  // and stall the caller until ETIME. Skip IncFS-backed archives.
  using UnsignedFsType = std::make_unsigned_t<decltype(fs.f_type)>;
  return static_cast<UnsignedFsType>(fs.f_type) !=
         static_cast<UnsignedFsType>(kIncfsMagic);
#else
  base::ignore_result(fd);
  return true;
#endif
}

std::optional<ZipArchiveIndex> OpenAndParseArchive(std::string_view path,
                                                   uint64_t dev,
                                                   uint64_t inode,
                                                   bool* cacheable_failure) {
  *cacheable_failure = true;
  std::string path_str(path);
  // O_NONBLOCK avoids blocking if a FIFO was swapped at |path|; O_NOFOLLOW
  // avoids following symlink swaps (smaps paths are already kernel-resolved).
  // Retry EINTR here because base::OpenFile() does not wrap open() in
  // PERFETTO_EINTR.
  base::ScopedFile fd;
  do {
    fd =
        base::OpenFile(path_str, O_RDONLY | O_NOCTTY | O_NONBLOCK | O_NOFOLLOW);
  } while (!fd && errno == EINTR);
  if (!fd) {
    if (IsTransientOpenError(errno)) {
      *cacheable_failure = false;
    }
    return std::nullopt;
  }

  struct stat st{};
  static_assert(sizeof(st.st_size) >= sizeof(int64_t),
                "Expected 64-bit st_size for ZIP64 archives");
  if (PERFETTO_EINTR(fstat(*fd, &st)) != 0) {
    return std::nullopt;
  }
  PERFETTO_MSAN_UNPOISON(&st, sizeof(st));
  if (!S_ISREG(st.st_mode) || st.st_size < 0) {
    return std::nullopt;
  }

  // Strict (dev, inode) verification prevents misattributing replaced files.
  if (static_cast<uint64_t>(st.st_dev) != dev ||
      static_cast<uint64_t>(st.st_ino) != inode) {
    return std::nullopt;
  }

  if (!IsSafeToReadWithoutBlocking(*fd)) {
    return std::nullopt;
  }

  return ReadZipCentralDirectoryFromFd(*fd, static_cast<uint64_t>(st.st_size));
}

}  // namespace

struct ArchiveEntryResolver::CacheEntry {
  uint64_t dev = 0;
  uint64_t inode = 0;
  uint64_t last_used = 0;
  // Saved explicitly because std::string::capacity() may differ after moves
  // across standard libraries, so subtracting ApproxBytes() can underflow.
  size_t bytes = 0;
  ZipArchiveIndex index;
};

bool HasZipArchiveExtension(std::string_view path) {
  if (path.empty() || path[0] != '/') {
    return false;
  }
  size_t dot = path.rfind('.');
  // Reject dotfiles like "/.apk" and dots that only appear in parent dirs.
  if (dot == std::string_view::npos || dot <= path.rfind('/') + 1) {
    return false;
  }
  std::string_view ext = path.substr(dot);
  return base::CaseInsensitiveEqual(ext, ".apk") ||
         base::CaseInsensitiveEqual(ext, ".zip") ||
         base::CaseInsensitiveEqual(ext, ".jar") ||
         base::CaseInsensitiveEqual(ext, ".apex");
}

ArchiveEntryResolver::ArchiveEntryResolver(size_t max_cached_archives,
                                           size_t page_size)
    : max_cached_archives_(max_cached_archives > 0 ? max_cached_archives
                                                   : kDefaultMaxCachedArchives),
      page_size_(page_size > 0
                     ? static_cast<uint64_t>(page_size)
                     : static_cast<uint64_t>(base::GetSysPageSize())) {}

ArchiveEntryResolver::~ArchiveEntryResolver() = default;

void ArchiveEntryResolver::EvictIfNeeded(size_t new_bytes) {
  while (!cache_.empty() &&
         (cache_.size() >= max_cached_archives_ ||
          new_bytes > kMaxCachedIndexBytes - total_cached_bytes_)) {
    auto lru = std::min_element(cache_.begin(), cache_.end(),
                                [](const CacheEntry& a, const CacheEntry& b) {
                                  return a.last_used < b.last_used;
                                });
    total_cached_bytes_ -= lru->bytes;
    if (lru + 1 != cache_.end()) {
      std::iter_swap(lru, cache_.end() - 1);
    }
    cache_.pop_back();
  }
}

const ArchiveEntryResolver::CacheEntry* ArchiveEntryResolver::FindOrLoad(
    std::string_view path,
    uint64_t dev,
    uint64_t inode) {
  for (auto& entry : cache_) {
    if (entry.dev == dev && entry.inode == inode) {
      entry.last_used = ++use_counter_;
      return &entry;
    }
  }

  const uint64_t negative_key = base::MurmurHashCombine(dev, inode, path);
  if (negative_cache_.count(negative_key)) {
    return nullptr;
  }

  bool cacheable_failure = true;
  std::optional<ZipArchiveIndex> index =
      OpenAndParseArchive(path, dev, inode, &cacheable_failure);
  const size_t bytes = index ? index->ApproxBytes() : 0;
  // Also reject and negative-cache indexes above the byte cap so one archive
  // cannot exceed the RSS budget or trigger repeated uncached re-parses.
  if (!index || bytes > kMaxCachedIndexBytes) {
    if (cacheable_failure &&
        negative_cache_.size() < kMaxNegativeCacheEntries) {
      negative_cache_.insert(negative_key);
    }
    return nullptr;
  }

  EvictIfNeeded(bytes);
  total_cached_bytes_ += bytes;
  cache_.push_back(
      CacheEntry{dev, inode, ++use_counter_, bytes, std::move(*index)});
  return &cache_.back();
}

bool ArchiveEntryResolver::Resolve(std::string_view path,
                                   uint64_t file_offset,
                                   uint64_t vma_len,
                                   uint64_t dev,
                                   uint64_t inode,
                                   std::string* out) {
  if (!out || inode == 0 || !HasZipArchiveExtension(path)) {
    return false;
  }

  const CacheEntry* entry = FindOrLoad(path, dev, inode);
  if (!entry) {
    return false;
  }

  std::optional<std::string_view> entry_name =
      MatchVmaToZipArchive(entry->index, file_offset, vma_len, page_size_);
  if (!entry_name) {
    return false;
  }

  out->clear();
  out->reserve(path.size() + 2 + entry_name->size());
  out->append(path);
  out->append("!/");
  out->append(*entry_name);
  return true;
}

}  // namespace profiling
}  // namespace perfetto
