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

#ifndef SRC_PROFILING_SMAPS_ZIP_CENTRAL_DIRECTORY_H_
#define SRC_PROFILING_SMAPS_ZIP_CENTRAL_DIRECTORY_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace perfetto {
namespace profiling {

// Half-open file byte range [data_start, data_end) of a single STORED ZIP
// entry's payload (excluding the Local File Header and any padding).
// |name_offset| and |name_len| slice into ZipArchiveIndex::names_blob.
struct ZipEntrySpan {
  uint64_t data_start = 0;
  uint64_t data_end = 0;
  uint32_t name_offset = 0;
  uint16_t name_len = 0;
};

// Compact in-memory index of a ZIP archive's Central Directory, pruned to
// non-empty STORED entries that can plausibly match a file mapping.
struct ZipArchiveIndex {
  uint64_t file_size = 0;
  // Byte range [cd_offset, cd_end) of the Central Directory in the archive.
  uint64_t cd_offset = 0;
  uint64_t cd_end = 0;
  // Disjoint and sorted by |data_start|.
  std::vector<ZipEntrySpan> entries;
  // Entry names packed into one buffer rather than a std::string per entry, to
  // avoid thousands of heap allocations per archive (framework-res.apk alone
  // has ~6.3k names).
  std::string names_blob;

  // Returns a view of |span|'s entry name backed by |names_blob|.
  std::string_view EntryName(const ZipEntrySpan& span) const {
    return std::string_view(names_blob.data() + span.name_offset,
                            span.name_len);
  }

  // Approximate heap footprint of this index for bounded LRU accounting.
  size_t ApproxBytes() const {
    return entries.capacity() * sizeof(ZipEntrySpan) + names_blob.capacity();
  }
};

// Locates the EOCD (or ZIP64 EOCD) in |fd| and indexes the Central Directory
// via pread. Returns std::nullopt on I/O errors or malformed/oversized
// archives.
std::optional<ZipArchiveIndex> ReadZipCentralDirectoryFromFd(
    int fd,
    uint64_t file_size);

// Exposed for unit tests to inject pread failures or EOF at specific offsets
// (e.g., an out-of-tail Local File Header read after the Central Directory has
// already been parsed).
using ZipPreadFn = int64_t (*)(void* ctx,
                               void* dst,
                               size_t len,
                               uint64_t offset);
std::optional<ZipArchiveIndex> ReadZipCentralDirectoryForTesting(
    uint64_t file_size,
    ZipPreadFn pread_fn,
    void* ctx);

// Matches a VMA byte range [file_offset, file_offset + vma_len) against
// |index| using |page_size|-byte page alignment. Returns an entry name view
// backed by |index.names_blob|, "[zip_cd]" for Central Directory mappings, or
// std::nullopt for whole-archive mappings or ambiguous overlaps.
//
// Attribution prefers:
//  1) "[zip_cd]" if the VMA starts at or past |index.cd_offset|,
//  2) page-aligned tail ownership for a page-aligned STORED entry whose final
//     sub-page tail falls inside the VMA (e.g., an .so's last PT_LOAD page),
//  3) the largest-overlap STORED entry with <1 page of slop on each side and
//     strictly >50% overlap, or
//  4) "[zip_cd]" for a leading-slop CD mmap where the CD outweighs any entry.
std::optional<std::string_view> MatchVmaToZipArchive(
    const ZipArchiveIndex& index,
    uint64_t file_offset,
    uint64_t vma_len,
    uint64_t page_size);

}  // namespace profiling
}  // namespace perfetto

#endif  // SRC_PROFILING_SMAPS_ZIP_CENTRAL_DIRECTORY_H_
