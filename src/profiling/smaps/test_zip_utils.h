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

#ifndef SRC_PROFILING_SMAPS_TEST_ZIP_UTILS_H_
#define SRC_PROFILING_SMAPS_TEST_ZIP_UTILS_H_

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/build_config.h"
#include "perfetto/base/compiler.h"
#include "perfetto/base/endian.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/scoped_file.h"
#include "src/base/test/tmp_dir_tree.h"

#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
#include <sys/sysmacros.h>
#else
#include <sys/types.h>
#endif

namespace perfetto {
namespace profiling {

constexpr uint16_t kTestZipStored = 0;
constexpr uint16_t kTestZipDeflated = 8;
constexpr uint16_t kTestZipFlagDataDescriptor = 0x0008;
constexpr uint64_t kTestZipLfhSize = 30;
constexpr uint64_t kTestZipCdHeaderSize = 46;
constexpr uint64_t kTestZipEocdSize = 22;
constexpr uint64_t kTestZip64LocatorSize = 20;
constexpr uint64_t kTestZip64EocdSize = 56;

struct TestZipEntry {
  std::string name;
  uint64_t lfh_offset = 0;
  uint64_t size = 0;
  uint16_t method = kTestZipStored;
  // Local File Header padding, as added by zipalign.
  uint16_t lfh_extra_len = 0;
  uint16_t gpbf = 0;
  // Store the size and/or |lfh_offset| in a ZIP64 extra field.
  bool zip64_size = false;
  bool zip64_offset = false;

  uint64_t data_start() const {
    return lfh_offset + kTestZipLfhSize + name.size() + lfh_extra_len;
  }
  uint64_t data_end() const { return data_start() + size; }
};

// Returns a STORED entry whose Local File Header and payload exactly fill
// [lfh_offset, end_offset).
inline TestZipEntry MakeStoredEntry(std::string name,
                                    uint64_t lfh_offset,
                                    uint64_t end_offset) {
  TestZipEntry e;
  e.name = std::move(name);
  e.lfh_offset = lfh_offset;
  PERFETTO_CHECK(end_offset > e.data_start());
  e.size = end_offset - e.data_start();
  return e;
}

// Returns a STORED entry at |lfh_offset| whose Local File Header is padded so
// that the payload starts at the next multiple of |alignment|.
inline TestZipEntry MakeAlignedEntry(std::string name,
                                     uint64_t lfh_offset,
                                     uint64_t size,
                                     uint64_t alignment) {
  TestZipEntry e;
  e.name = std::move(name);
  e.lfh_offset = lfh_offset;
  e.size = size;
  const uint64_t misalignment = e.data_start() % alignment;
  e.lfh_extra_len =
      static_cast<uint16_t>(misalignment ? alignment - misalignment : 0);
  return e;
}

// Stats |path| and unpoisons |st| under MSAN.
inline struct stat StatPath(const std::string& path) {
  struct stat st{};
  PERFETTO_CHECK(stat(path.c_str(), &st) == 0);
  PERFETTO_MSAN_UNPOISON(&st, sizeof(st));
  return st;
}

struct ArchiveFixture {
  std::string path;
  uint64_t dev = 0;
  unsigned int dev_major = 0;
  unsigned int dev_minor = 0;
  uint64_t inode = 0;
  uint64_t file_size = 0;
};

template <typename T>
inline void AppendLe(std::vector<uint8_t>* out, T v) {
  size_t off = out->size();
  out->resize(off + sizeof(T));
  base::StoreLE(out->data() + off, v);
}

inline void WriteAt(int fd, uint64_t offset, const std::vector<uint8_t>& data) {
  PERFETTO_CHECK(base::SeekFile(fd, offset));
  PERFETTO_CHECK(base::WriteAll(fd, data.data(), data.size()) ==
                 static_cast<ssize_t>(data.size()));
}

inline std::vector<uint8_t> BuildZipCentralDirectory(
    const std::vector<TestZipEntry>& entries) {
  std::vector<uint8_t> cd;
  for (const auto& e : entries) {
    const bool need_z64_sz = e.zip64_size || e.size >= 0xFFFFFFFFULL;
    const bool need_z64_off = e.zip64_offset || e.lfh_offset >= 0xFFFFFFFFULL;
    std::vector<uint8_t> extra;
    if (need_z64_sz || need_z64_off) {
      AppendLe<uint16_t>(&extra, 0x0001u);  // ZIP64 extra tag
      AppendLe<uint16_t>(&extra, static_cast<uint16_t>((need_z64_sz ? 16 : 0) +
                                                       (need_z64_off ? 8 : 0)));
      if (need_z64_sz) {
        AppendLe<uint64_t>(&extra, e.size);  // uncompressed size
        AppendLe<uint64_t>(&extra, e.size);  // compressed size
      }
      if (need_z64_off) {
        AppendLe<uint64_t>(&extra, e.lfh_offset);
      }
    }
    const uint32_t size32 =
        need_z64_sz ? 0xFFFFFFFFu : static_cast<uint32_t>(e.size);
    const uint32_t lfh_offset32 =
        need_z64_off ? 0xFFFFFFFFu : static_cast<uint32_t>(e.lfh_offset);

    AppendLe<uint32_t>(&cd, 0x02014b50u);  // CD header signature
    AppendLe<uint16_t>(&cd, 45u);          // version made by
    AppendLe<uint16_t>(&cd, 45u);          // version needed
    AppendLe<uint16_t>(&cd, e.gpbf);       // flags
    AppendLe<uint16_t>(&cd, e.method);
    AppendLe<uint16_t>(&cd, 0u);  // mod time
    AppendLe<uint16_t>(&cd, 0u);  // mod date
    AppendLe<uint32_t>(&cd, 0u);  // crc32
    AppendLe<uint32_t>(&cd, size32);
    AppendLe<uint32_t>(&cd, size32);
    AppendLe<uint16_t>(&cd, static_cast<uint16_t>(e.name.size()));
    AppendLe<uint16_t>(&cd, static_cast<uint16_t>(extra.size()));
    AppendLe<uint16_t>(&cd, 0u);  // comment len
    AppendLe<uint16_t>(&cd, 0u);  // disk start
    AppendLe<uint16_t>(&cd, 0u);  // internal attrs
    AppendLe<uint32_t>(&cd, 0u);  // external attrs
    AppendLe<uint32_t>(&cd, lfh_offset32);
    cd.insert(cd.end(), e.name.begin(), e.name.end());
    cd.insert(cd.end(), extra.begin(), extra.end());
  }
  return cd;
}

// Writes a sparse ZIP containing only the Local File Headers, Central Directory
// (at |cd_offset|), and EOCD. Registers |rel_path| with |dir| for cleanup when
// |track_for_cleanup| is true.
inline ArchiveFixture WriteSparseZip(base::TmpDirTree* dir,
                                     const std::string& rel_path,
                                     const std::vector<TestZipEntry>& entries,
                                     uint64_t cd_offset,
                                     bool use_zip64_eocd = false,
                                     const std::string& comment = "",
                                     bool track_for_cleanup = true) {
  std::vector<uint8_t> tail = BuildZipCentralDirectory(entries);
  const size_t cd_size = tail.size();

  if (use_zip64_eocd) {
    AppendLe<uint32_t>(&tail, 0x06064b50u);  // ZIP64 EOCD signature
    AppendLe<uint64_t>(&tail, 44u);          // remaining size
    AppendLe<uint16_t>(&tail, 45u);          // version made by
    AppendLe<uint16_t>(&tail, 45u);          // version needed
    AppendLe<uint32_t>(&tail, 0u);           // disk num
    AppendLe<uint32_t>(&tail, 0u);           // cd disk
    AppendLe<uint64_t>(&tail, entries.size());
    AppendLe<uint64_t>(&tail, entries.size());
    AppendLe<uint64_t>(&tail, cd_size);
    AppendLe<uint64_t>(&tail, cd_offset);

    // ZIP64 EOCD locator
    AppendLe<uint32_t>(&tail, 0x07064b50u);
    AppendLe<uint32_t>(&tail, 0u);
    AppendLe<uint64_t>(&tail, cd_offset + cd_size);
    AppendLe<uint32_t>(&tail, 1u);
  }

  // Standard EOCD
  AppendLe<uint32_t>(&tail, 0x06054b50u);
  AppendLe<uint16_t>(&tail, 0u);
  AppendLe<uint16_t>(&tail, 0u);
  AppendLe<uint16_t>(&tail, static_cast<uint16_t>(entries.size()));
  AppendLe<uint16_t>(&tail, static_cast<uint16_t>(entries.size()));
  AppendLe<uint32_t>(
      &tail, use_zip64_eocd ? 0xFFFFFFFFu : static_cast<uint32_t>(cd_size));
  AppendLe<uint32_t>(
      &tail, use_zip64_eocd ? 0xFFFFFFFFu : static_cast<uint32_t>(cd_offset));
  AppendLe<uint16_t>(&tail, static_cast<uint16_t>(comment.size()));
  tail.insert(tail.end(), comment.begin(), comment.end());

  const std::string path = dir->AbsolutePath(rel_path);
  if (track_for_cleanup) {
    dir->TrackFile(rel_path);
  }
  base::ScopedFile fd = base::OpenFile(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
  PERFETTO_CHECK(fd);

  for (const auto& e : entries) {
    if (e.data_start() > cd_offset) {
      continue;
    }
    std::vector<uint8_t> lfh;
    AppendLe<uint32_t>(&lfh, 0x04034b50u);  // LFH signature
    AppendLe<uint16_t>(&lfh, 45u);          // version needed
    AppendLe<uint16_t>(&lfh, e.gpbf);       // flags
    AppendLe<uint16_t>(&lfh, e.method);
    AppendLe<uint16_t>(&lfh, 0u);  // mod time
    AppendLe<uint16_t>(&lfh, 0u);  // mod date
    AppendLe<uint32_t>(&lfh, 0u);  // crc32
    AppendLe<uint32_t>(&lfh, 0u);  // comp size
    AppendLe<uint32_t>(&lfh, 0u);  // uncomp size
    AppendLe<uint16_t>(&lfh, static_cast<uint16_t>(e.name.size()));
    AppendLe<uint16_t>(&lfh, e.lfh_extra_len);
    lfh.insert(lfh.end(), e.name.begin(), e.name.end());
    WriteAt(*fd, e.lfh_offset, lfh);
  }
  WriteAt(*fd, cd_offset, tail);
  fd.reset();

  const struct stat st = StatPath(path);
  return ArchiveFixture{
      path,
      static_cast<uint64_t>(st.st_dev),
      static_cast<unsigned int>(major(st.st_dev)),
      static_cast<unsigned int>(minor(st.st_dev)),
      static_cast<uint64_t>(st.st_ino),
      static_cast<uint64_t>(st.st_size),
  };
}

// Overwrites 16 bits at |offset| in |path| and returns their previous value.
inline uint16_t PatchU16(const std::string& path,
                         uint64_t offset,
                         uint16_t value) {
  base::ScopedFile fd = base::OpenFile(path, O_RDWR);
  PERFETTO_CHECK(fd);
  uint8_t old_value[sizeof(value)];
  PERFETTO_CHECK(base::SeekFile(*fd, offset));
  PERFETTO_CHECK(base::Read(*fd, old_value, sizeof(old_value)) ==
                 static_cast<ssize_t>(sizeof(old_value)));
  std::vector<uint8_t> data;
  AppendLe(&data, value);
  WriteAt(*fd, offset, data);
  return base::LoadLE<uint16_t>(old_value);
}

}  // namespace profiling
}  // namespace perfetto

#endif  // SRC_PROFILING_SMAPS_TEST_ZIP_UTILS_H_
