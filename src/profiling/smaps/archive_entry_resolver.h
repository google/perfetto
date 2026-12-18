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

#ifndef SRC_PROFILING_SMAPS_ARCHIVE_ENTRY_RESOLVER_H_
#define SRC_PROFILING_SMAPS_ARCHIVE_ENTRY_RESOLVER_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "perfetto/base/flat_set.h"

namespace perfetto {
namespace profiling {

// Returns true if |path| is an absolute path ending with a ZIP-format archive
// extension (.apk, .zip, .jar, .apex, case-insensitive) and a non-empty stem
// before the dot. Paths ending with " (deleted)" fail the check.
bool HasZipArchiveExtension(std::string_view path);

// Resolves file-backed VMAs of ZIP-format archives to "<path>!/<entry_name>"
// (or "<path>!/[zip_cd]") with bounded positive LRU and negative caching.
// Not thread-safe; intended for single-threaded smaps collection ticks.
class ArchiveEntryResolver final {
 public:
  // Typical Android processes map ~10-30 distinct archives; 64 covers a
  // single-process (and shared framework/APEX/GMS) working set across a tick
  // without LRU thrashing.
  static constexpr size_t kDefaultMaxCachedArchives = 64;

  // If |max_cached_archives| is 0, defaults to kDefaultMaxCachedArchives. If
  // |page_size| is 0, queries base::GetSysPageSize(); non-zero overrides it
  // for deterministic unit tests.
  explicit ArchiveEntryResolver(
      size_t max_cached_archives = kDefaultMaxCachedArchives,
      size_t page_size = 0);
  ~ArchiveEntryResolver();

  ArchiveEntryResolver(const ArchiveEntryResolver&) = delete;
  ArchiveEntryResolver& operator=(const ArchiveEntryResolver&) = delete;
  ArchiveEntryResolver(ArchiveEntryResolver&&) = delete;
  ArchiveEntryResolver& operator=(ArchiveEntryResolver&&) = delete;

  // Resolves a VMA at byte offset |file_offset| of length |vma_len| mapped from
  // |path| with backing |(dev, inode)| (verified via fstat on the opened fd on
  // cache miss so replaced/unlinked archives fail closed). On success, writes
  // "<path>!/<entry>" (or "<path>!/[zip_cd]") to |*out| and returns true; on
  // failure, leaves |*out| untouched and returns false. |path| must not alias
  // |*out|.
  bool Resolve(std::string_view path,
               uint64_t file_offset,
               uint64_t vma_len,
               uint64_t dev,
               uint64_t inode,
               std::string* out);

 private:
  struct CacheEntry;

  const CacheEntry* FindOrLoad(std::string_view path,
                               uint64_t dev,
                               uint64_t inode);
  void EvictIfNeeded(size_t new_bytes);

  const size_t max_cached_archives_;
  const uint64_t page_size_;
  uint64_t use_counter_ = 0;
  size_t total_cached_bytes_ = 0;
  std::vector<CacheEntry> cache_;
  // Hashes of (dev, inode, path) that failed to open or parse. Kept out of the
  // LRU so unreadable APKs never evict shared framework archives, and keyed on
  // the path too so a failure via a symlink or another mount namespace doesn't
  // poison a readable path to the same file.
  base::FlatSet<uint64_t> negative_cache_;
};

}  // namespace profiling
}  // namespace perfetto

#endif  // SRC_PROFILING_SMAPS_ARCHIVE_ENTRY_RESOLVER_H_
