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

#include "src/profiling/smaps/zip_central_directory.h"

#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "perfetto/base/build_config.h"
#include "perfetto/base/endian.h"
#include "perfetto/ext/base/utils.h"

namespace perfetto {
namespace profiling {
namespace {

// Perfetto's existing src/trace_processor/util/zip_reader streams full
// compressed payloads sequentially from byte 0 via zlib, ignores the Central
// Directory, and lives in trace_processor (unavailable to profiling daemons).
// This zero-dependency reader reads only the trailing EOCD, Central Directory,
// and selected Local File Headers via pread without touching zlib or mmap.

// Reject corrupt or adversarial Central Directories larger than 16 MiB so a
// single archive cannot spike daemon memory during smaps collection.
constexpr uint64_t kMaxCentralDirectoryBytes = 16ULL * 1024 * 1024;

// ZIP / ZIP64 record sizes, signatures, and byte offsets (APPNOTE 4.3).
constexpr size_t kZipEocdMinSize = 22;
constexpr size_t kZipMaxEocdSearchBytes = kZipEocdMinSize + 65535;
constexpr size_t kZipEocdDiskNumOff = 4;
constexpr size_t kZipEocdCdDiskOff = 6;
constexpr size_t kZipEocdCdSizeOff = 12;
constexpr size_t kZipEocdCdOffsetOff = 16;
constexpr size_t kZipEocdCommentLenOff = 20;

constexpr size_t kZip64LocatorSize = 20;
constexpr size_t kZip64LocatorDiskOff = 4;
constexpr size_t kZip64LocatorEocdOff = 8;
constexpr size_t kZip64LocatorTotalDisksOff = 16;
constexpr size_t kZip64EocdMinSize = 56;
constexpr size_t kZip64EocdSizeOff = 4;
constexpr size_t kZip64EocdHeaderPrefixSize = 12;
constexpr size_t kZip64EocdDiskNumOff = 16;
constexpr size_t kZip64EocdCdDiskOff = 20;
constexpr size_t kZip64EocdCdSizeOff = 40;
constexpr size_t kZip64EocdCdOffsetOff = 48;

constexpr size_t kZipCdHeaderSize = 46;
constexpr size_t kZipCdFlagsOff = 8;
constexpr size_t kZipCdMethodOff = 10;
constexpr size_t kZipCdCompSizeOff = 20;
constexpr size_t kZipCdUncompSizeOff = 24;
constexpr size_t kZipCdNameLenOff = 28;
constexpr size_t kZipCdExtraLenOff = 30;
constexpr size_t kZipCdCommentLenOff = 32;
constexpr size_t kZipCdLocalHeaderOff = 42;

constexpr size_t kZipLfhSize = 30;
constexpr size_t kZipLfhNameLenOff = 26;
constexpr size_t kZipLfhExtraLenOff = 28;

constexpr uint32_t kZipLfhSig = 0x04034b50u;
constexpr uint32_t kZipEocdSig = 0x06054b50u;
constexpr uint32_t kZipCdSig = 0x02014b50u;
constexpr uint32_t kZip64LocatorSig = 0x07064b50u;
constexpr uint32_t kZip64EocdSig = 0x06064b50u;
constexpr uint16_t kZip64ExtraTag = 0x0001u;
constexpr uint16_t kZipMethodStored = 0u;
constexpr uint16_t kZipFlagDataDescriptor = 0x0008u;
constexpr uint16_t kZip64Sentinel16 = 0xFFFFu;
constexpr uint32_t kZip64Sentinel32 = 0xFFFFFFFFu;
constexpr uint8_t kAsciiSpace = 0x20u;
constexpr uint8_t kAsciiDel = 0x7fu;

constexpr std::string_view kZipCentralDirectoryName = "[zip_cd]";

// Trailing <= 64 KiB read buffer retained from EOCD scanning so Central
// Directory, ZIP64, and trailing LFH reads avoid extra pread syscalls on small
// archives.
struct TailBuffer {
  std::vector<uint8_t> data;
  uint64_t offset = 0;

  const uint8_t* Find(uint64_t file_off, size_t len) const {
    if (file_off < offset || file_off - offset > data.size() ||
        len > data.size() - static_cast<size_t>(file_off - offset)) {
      return nullptr;
    }
    return data.data() + static_cast<size_t>(file_off - offset);
  }
};

bool HasControlChars(const uint8_t* data, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    if (data[i] < kAsciiSpace || data[i] == kAsciiDel) {
      return true;
    }
  }
  return false;
}

struct ByteReader {
  ZipPreadFn pread = nullptr;
  void* ctx = nullptr;
};

int64_t FdPread(void* ctx, void* dst, size_t len, uint64_t offset) {
  const int fd = *static_cast<const int*>(ctx);
#if PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
  return PERFETTO_EINTR(pread64(fd, dst, len, static_cast<off64_t>(offset)));
#else
  return PERFETTO_EINTR(pread(fd, dst, len, static_cast<off_t>(offset)));
#endif
}

bool PreadAll(const ByteReader& reader,
              uint8_t* dst,
              size_t len,
              uint64_t offset) {
#if PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
  using OffsetType = off64_t;
#else
  using OffsetType = off_t;
#endif
  const uint64_t max_off =
      static_cast<uint64_t>(std::numeric_limits<OffsetType>::max());
  if (offset > max_off || len > max_off - offset) {
    return false;
  }
  size_t done = 0;
  while (done < len) {
    int64_t n = reader.pread(reader.ctx, dst + done, len - done, offset + done);
    if (n <= 0) {
      return false;
    }
    done += static_cast<size_t>(n);
  }
  return true;
}

bool ReadFromTailOrFd(const ByteReader& reader,
                      const TailBuffer& tail,
                      uint64_t offset,
                      uint8_t* dst,
                      size_t len) {
  if (const uint8_t* ptr = tail.Find(offset, len)) {
    memcpy(dst, ptr, len);
    return true;
  }
  return PreadAll(reader, dst, len, offset);
}

// Scans the trailing <= 22 + 65,535 bytes of the archive backwards for the End
// of Central Directory (EOCD) record whose comment length lands exactly at EOF,
// then follows the optional ZIP64 locator + ZIP64 EOCD chain if 32-bit fields
// overflow. Rejects multi-disk archives and populates |tail_out| so callers
// can reuse already-read bytes.
bool LocateCentralDirectory(const ByteReader& reader,
                            uint64_t file_size,
                            uint64_t* cd_offset_out,
                            uint64_t* cd_size_out,
                            TailBuffer* tail_out) {
  if (file_size < kZipEocdMinSize) {
    return false;
  }

  const size_t tail_size = static_cast<size_t>(
      std::min<uint64_t>(file_size, kZipMaxEocdSearchBytes));
  TailBuffer tail;
  tail.offset = file_size - tail_size;
  tail.data.resize(tail_size);
  if (!PreadAll(reader, tail.data.data(), tail_size, tail.offset)) {
    return false;
  }

  size_t eocd_pos = tail_size - kZipEocdMinSize;
  const uint8_t* eocd = tail.data.data() + eocd_pos;
  while (base::LoadLE<uint32_t>(eocd) != kZipEocdSig ||
         eocd_pos + kZipEocdMinSize +
                 base::LoadLE<uint16_t>(eocd + kZipEocdCommentLenOff) !=
             tail_size) {
    if (eocd_pos == 0) {
      return false;
    }
    --eocd_pos;
    --eocd;
  }
  const uint64_t eocd_file_offset = tail.offset + eocd_pos;
  const uint16_t disk_num = base::LoadLE<uint16_t>(eocd + kZipEocdDiskNumOff);
  const uint16_t cd_disk = base::LoadLE<uint16_t>(eocd + kZipEocdCdDiskOff);
  uint64_t cd_size = base::LoadLE<uint32_t>(eocd + kZipEocdCdSizeOff);
  uint64_t cd_offset = base::LoadLE<uint32_t>(eocd + kZipEocdCdOffsetOff);
  uint64_t cd_limit = eocd_file_offset;

  // Reject multi-disk archives; 0xFFFF defers disk numbers to the ZIP64 EOCD.
  const bool need_zip64 =
      cd_size == kZip64Sentinel32 || cd_offset == kZip64Sentinel32 ||
      disk_num == kZip64Sentinel16 || cd_disk == kZip64Sentinel16;
  if ((disk_num != 0 && disk_num != kZip64Sentinel16) ||
      (cd_disk != 0 && cd_disk != kZip64Sentinel16)) {
    return false;
  }

  if (need_zip64) {
    if (eocd_file_offset < kZip64LocatorSize) {
      return false;
    }
    const uint64_t locator_offset = eocd_file_offset - kZip64LocatorSize;
    uint8_t locator[kZip64LocatorSize];
    if (!ReadFromTailOrFd(reader, tail, locator_offset, locator,
                          sizeof(locator)) ||
        base::LoadLE<uint32_t>(locator) != kZip64LocatorSig) {
      return false;
    }
    const uint32_t loc_cd_disk =
        base::LoadLE<uint32_t>(locator + kZip64LocatorDiskOff);
    const uint32_t total_disks =
        base::LoadLE<uint32_t>(locator + kZip64LocatorTotalDisksOff);
    // Allow 0 because some single-disk ZIP64 writers omit total_disks.
    if (loc_cd_disk != 0 || total_disks > 1) {
      return false;
    }

    const uint64_t z64_offset =
        base::LoadLE<uint64_t>(locator + kZip64LocatorEocdOff);
    if (z64_offset > locator_offset ||
        locator_offset - z64_offset < kZip64EocdMinSize) {
      return false;
    }
    uint8_t z64_eocd[kZip64EocdMinSize];
    if (!ReadFromTailOrFd(reader, tail, z64_offset, z64_eocd,
                          sizeof(z64_eocd)) ||
        base::LoadLE<uint32_t>(z64_eocd) != kZip64EocdSig) {
      return false;
    }
    // APPNOTE 4.3.14: remaining size excludes the 12-byte sig+size prefix.
    const uint64_t z64_size =
        base::LoadLE<uint64_t>(z64_eocd + kZip64EocdSizeOff);
    if (z64_size < kZip64EocdMinSize - kZip64EocdHeaderPrefixSize ||
        z64_size > (locator_offset - z64_offset) - kZip64EocdHeaderPrefixSize) {
      return false;
    }
    const uint32_t z64_disk_num =
        base::LoadLE<uint32_t>(z64_eocd + kZip64EocdDiskNumOff);
    const uint32_t z64_cd_disk =
        base::LoadLE<uint32_t>(z64_eocd + kZip64EocdCdDiskOff);
    if (z64_disk_num != 0 || z64_cd_disk != 0) {
      return false;
    }

    cd_size = base::LoadLE<uint64_t>(z64_eocd + kZip64EocdCdSizeOff);
    cd_offset = base::LoadLE<uint64_t>(z64_eocd + kZip64EocdCdOffsetOff);
    cd_limit = z64_offset;
  }

  if (cd_size == 0 || cd_size > kMaxCentralDirectoryBytes ||
      cd_offset > cd_limit || cd_size > cd_limit - cd_offset) {
    return false;
  }

  *cd_offset_out = cd_offset;
  *cd_size_out = cd_size;
  *tail_out = std::move(tail);
  return true;
}

// Replaces each field holding the 0xFFFFFFFF sentinel with its 64-bit value
// from a CD record's ZIP64 extra field. Per APPNOTE 4.5.3, only overflowed
// fields are present, in the fixed order below.
bool ReadZip64ExtraFields(const uint8_t* extra,
                          uint16_t extra_len,
                          uint64_t* uncomp_size,
                          uint64_t* comp_size,
                          uint64_t* lfh_offset) {
  size_t off = 0;
  while (off + 4 <= extra_len) {
    const uint16_t tag = base::LoadLE<uint16_t>(extra + off);
    const size_t end = off + 4 + base::LoadLE<uint16_t>(extra + off + 2);
    if (end > extra_len) {
      return false;
    }
    off += 4;
    if (tag != kZip64ExtraTag) {
      off = end;
      continue;
    }
    for (uint64_t* field : {uncomp_size, comp_size, lfh_offset}) {
      if (*field != kZip64Sentinel32) {
        continue;
      }
      if (end - off < sizeof(uint64_t)) {
        return false;
      }
      *field = base::LoadLE<uint64_t>(extra + off);
      off += sizeof(uint64_t);
    }
    return true;
  }
  return false;
}

// Indexes the STORED entries of the Central Directory at |cd_data|.
//
// Contiguous non-final entries without a Data Descriptor whose slack is below
// kZipLfhSize (30 B, the minimum size of an orphaned re-signing LFH; e.g.,
// 4-byte zipalign padding) derive data_start from the next entry's LFH offset,
// avoiding per-entry LFH preads. Final entries, Data Descriptor entries, and
// entries with >=30 B of slack (e.g., 4/16 KiB zipalign padding, orphaned LFH
// holes, or an APK Signing Block) read the exact payload start from their
// 30-byte LFH instead.
std::optional<ZipArchiveIndex> ParseZipCentralDirectory(
    const ByteReader& reader,
    uint64_t file_size,
    const TailBuffer& tail,
    const uint8_t* cd_data,
    size_t cd_size,
    uint64_t cd_offset) {
  struct RawEntry {
    uint64_t lfh_offset = 0;
    uint64_t payload_size = 0;
    uint32_t name_offset = 0;
    uint16_t name_len = 0;
    bool has_data_descriptor = false;
  };

  // Pass 1: Walk all Central Directory records to collect offsets, sizes, and
  // names. Keep non-STORED/dir/invalid records (with |name_len| = 0) through
  // Pass 2 so adjacent LFH offsets stay exact.
  std::vector<RawEntry> raw;
  size_t kept_name_bytes = 0;
  size_t pos = 0;
  while (pos < cd_size) {
    if (cd_size - pos < kZipCdHeaderSize) {
      return std::nullopt;
    }
    const uint8_t* rec = cd_data + pos;
    if (base::LoadLE<uint32_t>(rec) != kZipCdSig) {
      return std::nullopt;
    }

    const uint16_t flags = base::LoadLE<uint16_t>(rec + kZipCdFlagsOff);
    const uint16_t method = base::LoadLE<uint16_t>(rec + kZipCdMethodOff);
    uint64_t comp_size = base::LoadLE<uint32_t>(rec + kZipCdCompSizeOff);
    uint64_t uncomp_size = base::LoadLE<uint32_t>(rec + kZipCdUncompSizeOff);
    const uint16_t name_len = base::LoadLE<uint16_t>(rec + kZipCdNameLenOff);
    const uint16_t extra_len = base::LoadLE<uint16_t>(rec + kZipCdExtraLenOff);
    const uint16_t comment_len =
        base::LoadLE<uint16_t>(rec + kZipCdCommentLenOff);
    uint64_t lfh_offset = base::LoadLE<uint32_t>(rec + kZipCdLocalHeaderOff);

    const size_t rec_len =
        kZipCdHeaderSize + name_len + extra_len + comment_len;
    if (rec_len > cd_size - pos) {
      return std::nullopt;
    }

    const uint8_t* name_ptr = rec + kZipCdHeaderSize;
    // Non-STORED entries are skipped below, so omit their ZIP64 size fields;
    // only |lfh_offset| is needed to bound the preceding entry's span.
    const bool need_zip64 =
        lfh_offset == kZip64Sentinel32 ||
        (method == kZipMethodStored &&
         (uncomp_size == kZip64Sentinel32 || comp_size == kZip64Sentinel32));
    if (need_zip64 &&
        !ReadZip64ExtraFields(name_ptr + name_len, extra_len, &uncomp_size,
                              &comp_size, &lfh_offset)) {
      return std::nullopt;
    }

    // Every valid LFH precedes the Central Directory; fail closed on overlap.
    if (lfh_offset >= cd_offset) {
      return std::nullopt;
    }

    RawEntry e;
    e.lfh_offset = lfh_offset;
    // Only non-empty STORED files can be directly mapped; skip control chars so
    // emitted names cannot corrupt line-oriented consumers.
    if (method == kZipMethodStored && comp_size == uncomp_size &&
        uncomp_size > 0 && name_len > 0 && name_ptr[name_len - 1] != '/' &&
        !HasControlChars(name_ptr, name_len)) {
      e.payload_size = uncomp_size;
      e.name_offset = static_cast<uint32_t>(pos + kZipCdHeaderSize);
      e.name_len = name_len;
      e.has_data_descriptor = (flags & kZipFlagDataDescriptor) != 0;
      kept_name_bytes += name_len;
    }
    raw.push_back(e);
    pos += rec_len;
  }

  // Pass 2: Sort by LFH offset and reject duplicate offsets.
  std::sort(raw.begin(), raw.end(), [](const RawEntry& a, const RawEntry& b) {
    return a.lfh_offset < b.lfh_offset;
  });
  for (size_t i = 0; i + 1 < raw.size(); ++i) {
    if (raw[i].lfh_offset == raw[i + 1].lfh_offset) {
      return std::nullopt;
    }
  }

  // Pass 3: Resolve exact [data_start, data_end) for valid STORED entries and
  // pack their names.
  ZipArchiveIndex index;
  index.file_size = file_size;
  index.cd_offset = cd_offset;
  index.cd_end = cd_offset + cd_size;
  index.names_blob.reserve(kept_name_bytes);
  for (size_t i = 0; i < raw.size(); ++i) {
    const RawEntry& e = raw[i];
    if (e.name_len == 0) {
      continue;
    }
    const uint64_t next_offset =
        i + 1 < raw.size() ? raw[i + 1].lfh_offset : cd_offset;
    const uint64_t entry_span = next_offset - e.lfh_offset;
    const uint64_t min_header = kZipLfhSize + static_cast<uint64_t>(e.name_len);
    if (e.payload_size > entry_span ||
        entry_span - e.payload_size < min_header) {
      continue;
    }
    const uint64_t excess = entry_span - e.payload_size - min_header;
    uint64_t data_start = next_offset - e.payload_size;
    if (i + 1 == raw.size() || e.has_data_descriptor || excess >= kZipLfhSize) {
      uint8_t lfh[kZipLfhSize];
      if (!ReadFromTailOrFd(reader, tail, e.lfh_offset, lfh, sizeof(lfh))) {
        // Abort the archive on I/O errors (e.g., EIO) or truncation so the
        // caller negative-caches it rather than stalling on further LFH reads
        // or caching a partial index.
        return std::nullopt;
      }
      // Drop only the malformed entry rather than rejecting the whole archive.
      if (base::LoadLE<uint32_t>(lfh) != kZipLfhSig) {
        continue;
      }
      data_start = e.lfh_offset + kZipLfhSize +
                   base::LoadLE<uint16_t>(lfh + kZipLfhNameLenOff) +
                   base::LoadLE<uint16_t>(lfh + kZipLfhExtraLenOff);
      if (data_start > next_offset ||
          e.payload_size > next_offset - data_start) {
        continue;
      }
    }

    ZipEntrySpan span;
    span.data_start = data_start;
    span.data_end = data_start + e.payload_size;
    span.name_offset = static_cast<uint32_t>(index.names_blob.size());
    span.name_len = e.name_len;
    index.entries.push_back(span);
    index.names_blob.append(
        reinterpret_cast<const char*>(cd_data + e.name_offset), e.name_len);
  }
  index.entries.shrink_to_fit();
  return index;
}

std::optional<ZipArchiveIndex> ReadZipCentralDirectoryImpl(
    const ByteReader& reader,
    uint64_t file_size) {
  uint64_t cd_offset = 0;
  uint64_t cd_size = 0;
  TailBuffer tail;
  if (!LocateCentralDirectory(reader, file_size, &cd_offset, &cd_size, &tail)) {
    return std::nullopt;
  }

  // |cd_size| <= kMaxCentralDirectoryBytes, so it always fits in size_t.
  const size_t cd_len = static_cast<size_t>(cd_size);
  std::vector<uint8_t> cd_buf;
  const uint8_t* cd_data = tail.Find(cd_offset, cd_len);
  if (!cd_data) {
    cd_buf.resize(cd_len);
    if (!PreadAll(reader, cd_buf.data(), cd_len, cd_offset)) {
      return std::nullopt;
    }
    cd_data = cd_buf.data();
  }

  return ParseZipCentralDirectory(reader, file_size, tail, cd_data, cd_len,
                                  cd_offset);
}

}  // namespace

std::optional<ZipArchiveIndex> ReadZipCentralDirectoryFromFd(
    int fd,
    uint64_t file_size) {
  return ReadZipCentralDirectoryImpl(ByteReader{&FdPread, &fd}, file_size);
}

std::optional<ZipArchiveIndex> ReadZipCentralDirectoryForTesting(
    uint64_t file_size,
    ZipPreadFn pread_fn,
    void* ctx) {
  return ReadZipCentralDirectoryImpl(ByteReader{pread_fn, ctx}, file_size);
}

std::optional<std::string_view> MatchVmaToZipArchive(
    const ZipArchiveIndex& index,
    uint64_t file_offset,
    uint64_t vma_len,
    uint64_t page_size) {
  if (vma_len == 0 || page_size == 0 ||
      file_offset > std::numeric_limits<uint64_t>::max() - vma_len) {
    return std::nullopt;
  }

  const uint64_t vma_start = file_offset;
  if (vma_start >= index.file_size) {
    return std::nullopt;
  }
  // Clamp to file_size so EOF page-alignment slack neither inflates cd_overlap
  // nor penalizes valid final entries smaller than page_size / 2.
  const uint64_t vma_end =
      vma_start + std::min(vma_len, index.file_size - vma_start);

  // Reject whole-archive mmaps (e.g., libziparchive kOpenUsingMmap).
  if (vma_start == 0 && vma_end == index.file_size) {
    return std::nullopt;
  }

  if (vma_start >= index.cd_offset) {
    return kZipCentralDirectoryName;
  }

  // Page-aligned Central Directory mmaps begin at AlignDown(cd_offset, ps),
  // leaving <1 page of leading slop before cd_offset while covering cd_end.
  const uint64_t cd_overlap = (vma_start > 0 && vma_end >= index.cd_end &&
                               index.cd_offset - vma_start < page_size)
                                  ? vma_end - index.cd_offset
                                  : 0;

  // First entry ending strictly after vma_start (first possible overlap).
  auto it =
      std::upper_bound(index.entries.begin(), index.entries.end(), vma_start,
                       [](uint64_t offset, const ZipEntrySpan& e) {
                         return offset < e.data_end;
                       });

  // Page-aligned tail ownership: Bionic mmaps a page-aligned .so's final
  // PT_LOAD segment rounded up to page_size, so its tail page can contain <50%
  // payload alongside LFH padding, a deflated entry, or an unaligned neighbor.
  // Entries are disjoint and sorted, so only the first hit can start <= vma;
  // ties or larger CD overlaps fall through to [zip_cd] / nullopt below.
  if (it != index.entries.end() && it->data_start % page_size == 0 &&
      it->data_start <= vma_start && it->data_end <= vma_end &&
      vma_end - it->data_end < page_size &&
      it->data_end - vma_start > cd_overlap) {
    return index.EntryName(*it);
  }

  const ZipEntrySpan* best_entry = nullptr;
  uint64_t best_overlap = 0;
  for (; it != index.entries.end() && it->data_start < vma_end; ++it) {
    const uint64_t overlap =
        std::min(vma_end, it->data_end) - std::max(vma_start, it->data_start);
    if (overlap > best_overlap) {
      best_overlap = overlap;
      best_entry = &*it;
    }
  }

  // Attribute to |best_entry| if it covers strictly more than half of the
  // mapping (thus beating any disjoint entry or CD span), with <1 page of slop
  // on each side.
  if (best_entry) {
    const uint64_t leading_slop =
        std::max(vma_start, best_entry->data_start) - vma_start;
    const uint64_t trailing_slop =
        vma_end - std::min(vma_end, best_entry->data_end);
    if (leading_slop < page_size && trailing_slop < page_size &&
        best_overlap > leading_slop + trailing_slop) {
      return index.EntryName(*best_entry);
    }
  }

  if (cd_overlap > best_overlap) {
    return kZipCentralDirectoryName;
  }
  return std::nullopt;
}

}  // namespace profiling
}  // namespace perfetto
