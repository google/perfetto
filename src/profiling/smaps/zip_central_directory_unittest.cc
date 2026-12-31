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

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/pipe.h"
#include "perfetto/ext/base/scoped_file.h"
#include "perfetto/ext/base/utils.h"
#include "src/base/test/tmp_dir_tree.h"
#include "src/profiling/smaps/test_zip_utils.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace profiling {
namespace {

using ::testing::ElementsAre;

constexpr uint64_t kPage = 4096;
constexpr uint64_t kPage16K = 16384;

std::optional<ZipArchiveIndex> ReadIndex(const ArchiveFixture& apk) {
  base::ScopedFile fd = base::OpenFile(apk.path, O_RDONLY);
  PERFETTO_CHECK(fd);
  return ReadZipCentralDirectoryFromFd(*fd, apk.file_size);
}

// (name, data_start, data_end)
using Span = std::tuple<std::string, uint64_t, uint64_t>;

Span PayloadOf(const TestZipEntry& e) {
  return Span(e.name, e.data_start(), e.data_end());
}

std::vector<Span> SpansOf(const ZipArchiveIndex& index) {
  std::vector<Span> spans;
  for (const ZipEntrySpan& e : index.entries) {
    spans.emplace_back(index.EntryName(e), e.data_start, e.data_end);
  }
  return spans;
}

// Builds an index with the given payload ranges and a CD at
// [cd_offset, cd_end), followed by an EOCD.
ZipArchiveIndex MakeIndex(const std::vector<Span>& spans,
                          uint64_t cd_offset,
                          uint64_t cd_end) {
  ZipArchiveIndex index;
  index.file_size = cd_end + kTestZipEocdSize;
  index.cd_offset = cd_offset;
  index.cd_end = cd_end;
  for (const auto& [name, data_start, data_end] : spans) {
    index.entries.push_back({data_start, data_end,
                             static_cast<uint32_t>(index.names_blob.size()),
                             static_cast<uint16_t>(name.size())});
    index.names_blob += name;
  }
  return index;
}

// Matches the mapping of file range [start, end).
std::optional<std::string_view> Match(const ZipArchiveIndex& index,
                                      uint64_t start,
                                      uint64_t end,
                                      uint64_t page_size = kPage) {
  return MatchVmaToZipArchive(index, start, end - start, page_size);
}

TEST(ZipCentralDirectoryTest, IndexesOnlyStoredEntries) {
  base::TmpDirTree dir;
  const TestZipEntry dex = MakeStoredEntry("classes.dex", 100, 3 * kPage);
  const TestZipEntry last = MakeStoredEntry("last.so", 8 * kPage, 9 * kPage);
  TestZipEntry deflated = MakeStoredEntry("res.xml", 5 * kPage, 6 * kPage);
  deflated.method = kTestZipDeflated;
  TestZipEntry non_empty_dir = MakeStoredEntry("dir2/", 7 * kPage, 8 * kPage);
  TestZipEntry huge{"huge", 6 * kPage + 100, UINT64_MAX};
  huge.zip64_size = true;

  ArchiveFixture apk = WriteSparseZip(
      &dir, "a.apk",
      {
          last,
          deflated,
          {"dir/", 0, 0},
          dex,
          MakeStoredEntry("new\nline", 3 * kPage, 4 * kPage),
          MakeStoredEntry(std::string("nul\0", 4), 4 * kPage, 5 * kPage),
          non_empty_dir,
          // These overlap the next record.
          {"overlap", 6 * kPage, kPage},
          huge,
      },
      9 * kPage);

  std::optional<ZipArchiveIndex> index = ReadIndex(apk);
  ASSERT_TRUE(index);
  EXPECT_THAT(SpansOf(*index), ElementsAre(PayloadOf(dex), PayloadOf(last)));
}

TEST(ZipCentralDirectoryTest, ResolvesPayloadsSurroundedBySlack) {
  base::TmpDirTree dir;
  // 16 KiB zipalign padding before the payload (>=30 B slack).
  const TestZipEntry padded =
      MakeAlignedEntry("lib/libpadded.so", 0, kPage16K + 2576, kPage16K);
  // Minimal 30 B (kZipLfhSize) post-payload gap (e.g., orphaned re-signing
  // LFH).
  const TestZipEntry orphan_gap =
      MakeStoredEntry("resources.arsc", padded.data_end(), 5 * kPage16K);
  // Non-final STORED entry with a Data Descriptor and <30 B total slack (16 B
  // trailer, 0 B LFH extra), exercising the Data Descriptor LFH fallback.
  TestZipEntry data_desc = MakeStoredEntry(
      "streamed.bin", orphan_gap.data_end() + kTestZipLfhSize, 6 * kPage16K);
  data_desc.gpbf = kTestZipFlagDataDescriptor;
  const uint64_t after_dd = data_desc.data_end() + 16;
  // Final entry followed by zero padding and an APK Signing Block.
  const TestZipEntry last =
      MakeAlignedEntry("lib/liblast.so", after_dd, 3000, kPage16K);
  ArchiveFixture apk =
      WriteSparseZip(&dir, "a.apk", {padded, orphan_gap, data_desc, last},
                     /*cd_offset=*/last.data_end() + 2000 + 4096);

  std::optional<ZipArchiveIndex> index = ReadIndex(apk);
  ASSERT_TRUE(index);
  EXPECT_THAT(SpansOf(*index),
              ElementsAre(PayloadOf(padded), PayloadOf(orphan_gap),
                          PayloadOf(data_desc), PayloadOf(last)));

  // Final entry with <30 B trailing slack still reads its LFH.
  const TestZipEntry final_tight = MakeStoredEntry("tail.bin", 0, kPage);
  ArchiveFixture tight_apk = WriteSparseZip(
      &dir, "tight_final.apk", {final_tight}, final_tight.data_end() + 16);

  std::optional<ZipArchiveIndex> tight_index = ReadIndex(tight_apk);

  ASSERT_TRUE(tight_index);
  EXPECT_THAT(SpansOf(*tight_index), ElementsAre(PayloadOf(final_tight)));

  // An entry with a corrupt LFH is dropped without affecting the others.
  PatchU16(apk.path, padded.lfh_offset, 0);

  index = ReadIndex(apk);

  ASSERT_TRUE(index);
  EXPECT_THAT(SpansOf(*index),
              ElementsAre(PayloadOf(orphan_gap), PayloadOf(data_desc),
                          PayloadOf(last)));

  // Same if the LFH places the payload past the end of the record.
  PatchU16(apk.path, last.lfh_offset + 28, 0xFFFF);  // extra field length

  index = ReadIndex(apk);

  ASSERT_TRUE(index);
  EXPECT_THAT(SpansOf(*index),
              ElementsAre(PayloadOf(orphan_gap), PayloadOf(data_desc)));
}

TEST(ZipCentralDirectoryTest, FailsClosedOnReadErrors) {
  base::TmpDirTree dir;
  const TestZipEntry first = MakeStoredEntry("first.dex", 0, kPage);
  const TestZipEntry second = MakeStoredEntry("second.dex", kPage, 2 * kPage);
  // Place the CD past the 64 KiB EOCD tail buffer so the final entry's LFH
  // forces a separate Pass 3 pread after |first| is already indexed.
  const ArchiveFixture apk =
      WriteSparseZip(&dir, "a.apk", {first, second}, 20 * kPage);
  base::ScopedFile write_only = base::OpenFile(apk.path, O_WRONLY);
  ASSERT_TRUE(write_only);
  base::Pipe pipe = base::Pipe::Create();

  EXPECT_FALSE(ReadZipCentralDirectoryFromFd(*write_only, apk.file_size));
  EXPECT_FALSE(ReadZipCentralDirectoryFromFd(*pipe.rd, apk.file_size));

  enum class Fault { kNone, kError, kShortEof };
  struct HookState {
    int fd;
    uint64_t fault_offset;
    Fault fault;
    bool injected = false;
    bool returned_partial = false;
  };
  auto pread_hook = [](void* ctx, void* dst, size_t len,
                       uint64_t offset) -> int64_t {
    auto* s = static_cast<HookState*>(ctx);
    if (s->fault != Fault::kNone && offset >= s->fault_offset &&
        offset < s->fault_offset + kTestZipLfhSize) {
      s->injected = true;
      if (s->fault == Fault::kError) {
        return -1;
      }
      if (!s->returned_partial) {
        s->returned_partial = true;
        return static_cast<int64_t>(std::min<size_t>(len, 10));
      }
      return 0;
    }
    return PERFETTO_EINTR(pread(s->fd, dst, len, static_cast<off_t>(offset)));
  };

  base::ScopedFile rd = base::OpenFile(apk.path, O_RDONLY);
  ASSERT_TRUE(rd);

  HookState ok{*rd, second.lfh_offset, Fault::kNone};
  std::optional<ZipArchiveIndex> index =
      ReadZipCentralDirectoryForTesting(apk.file_size, pread_hook, &ok);
  ASSERT_TRUE(index);
  EXPECT_THAT(SpansOf(*index),
              ElementsAre(PayloadOf(first), PayloadOf(second)));

  // A Pass 3 LFH read error or truncated read aborts the whole archive rather
  // than returning a partial index containing only |first|.
  for (Fault fault : {Fault::kError, Fault::kShortEof}) {
    HookState state{*rd, second.lfh_offset, fault};
    EXPECT_FALSE(
        ReadZipCentralDirectoryForTesting(apk.file_size, pread_hook, &state));
    EXPECT_TRUE(state.injected);
  }
}

TEST(ZipCentralDirectoryTest, RejectsDuplicateAndOutOfBoundsOffsets) {
  base::TmpDirTree dir;
  TestZipEntry deflated = MakeStoredEntry("dup.xml", 0, kPage);
  deflated.method = kTestZipDeflated;
  ArchiveFixture dup_apk =
      WriteSparseZip(&dir, "dup.apk",
                     {MakeStoredEntry("a.dex", 0, kPage), deflated}, 2 * kPage);
  ArchiveFixture oob_apk = WriteSparseZip(
      &dir, "oob.apk", {MakeStoredEntry("a.dex", kPage, 2 * kPage)}, kPage);

  EXPECT_FALSE(ReadIndex(dup_apk));
  EXPECT_FALSE(ReadIndex(oob_apk));
}

TEST(ZipCentralDirectoryTest, FindsCentralDirectoryBehindMaxLengthComment) {
  base::TmpDirTree dir;
  const TestZipEntry dex = MakeStoredEntry("classes.dex", 0, kPage);
  // The longest possible comment pushes the Central Directory out of the
  // trailing read buffer. It also contains a decoy EOCD signature.
  std::string comment(65535, 'c');
  comment.replace(1000, 4, "PK\x05\x06");
  ArchiveFixture apk = WriteSparseZip(&dir, "a.apk", {dex}, kPage,
                                      /*use_zip64_eocd=*/false, comment);

  std::optional<ZipArchiveIndex> index = ReadIndex(apk);
  ASSERT_TRUE(index);
  EXPECT_THAT(SpansOf(*index), ElementsAre(PayloadOf(dex)));
}

TEST(ZipCentralDirectoryTest, Zip64) {
  base::TmpDirTree dir;
  TestZipEntry all64 = MakeStoredEntry("all64.dex", 0, kPage);
  all64.zip64_size = true;
  all64.zip64_offset = true;
  TestZipEntry offset64 = MakeStoredEntry("offset64.dex", kPage, 2 * kPage);
  offset64.zip64_offset = true;
  ArchiveFixture apk = WriteSparseZip(&dir, "a.apk", {all64, offset64},
                                      2 * kPage, /*use_zip64_eocd=*/true);

  std::optional<ZipArchiveIndex> index = ReadIndex(apk);
  ASSERT_TRUE(index);
  EXPECT_THAT(SpansOf(*index),
              ElementsAre(PayloadOf(all64), PayloadOf(offset64)));
}

TEST(ZipCentralDirectoryTest, RejectsCorruptHeaders) {
  base::TmpDirTree dir;
  TestZipEntry entry = MakeStoredEntry("classes.dex", 0, kPage);
  entry.zip64_size = true;
  entry.zip64_offset = true;
  ArchiveFixture apk =
      WriteSparseZip(&dir, "a.apk", {entry}, kPage, /*use_zip64_eocd=*/true);

  const uint64_t cd = kPage;
  const uint64_t extra = cd + kTestZipCdHeaderSize + entry.name.size();
  const uint64_t eocd = apk.file_size - kTestZipEocdSize;
  const uint64_t locator = eocd - kTestZip64LocatorSize;
  const uint64_t zip64_eocd = locator - kTestZip64EocdSize;
  const struct {
    const char* field;
    uint64_t offset;
    uint16_t bad_value;
  } kCases[] = {
      {"CD signature", cd, 0},
      {"CD name length", cd + 28, 0xFFFF},
      {"CD extra length (missing)", cd + 30, 0},
      {"CD extra tag", extra, 0x9999},
      {"CD extra size (truncated)", extra + 2, 16},
      {"CD extra size (out of bounds)", extra + 2, 25},
      {"EOCD signature", eocd, 0},
      {"EOCD disk", eocd + 4, 1},
      {"EOCD CD disk", eocd + 6, 1},
      {"ZIP64 locator signature", locator, 0},
      {"ZIP64 locator disk", locator + 4, 1},
      {"ZIP64 locator EOCD offset", locator + 8, 0xFFFF},
      {"ZIP64 locator disk count", locator + 16, 2},
      {"ZIP64 EOCD signature", zip64_eocd, 0},
      {"ZIP64 EOCD size (too small)", zip64_eocd + 4, 43},
      {"ZIP64 EOCD size (out of bounds)", zip64_eocd + 4, 45},
      {"ZIP64 EOCD disk", zip64_eocd + 16, 1},
      {"ZIP64 EOCD CD disk", zip64_eocd + 20, 1},
      {"ZIP64 EOCD CD size", zip64_eocd + 40, 0xFFFF},
      {"ZIP64 EOCD CD offset", zip64_eocd + 48, 0xFFFF},
  };
  for (const auto& c : kCases) {
    SCOPED_TRACE(c.field);
    const uint16_t good_value = PatchU16(apk.path, c.offset, c.bad_value);
    EXPECT_FALSE(ReadIndex(apk));
    PatchU16(apk.path, c.offset, good_value);
  }
  EXPECT_TRUE(ReadIndex(apk));
}

TEST(MatchVmaToZipArchiveTest, MatchesDominantEntry) {
  const uint64_t mid = 7 * kPage + kPage / 2;
  const ZipArchiveIndex index = MakeIndex({{"a.dex", 100, 4 * kPage + 16},
                                           {"b.dex", 4 * kPage + 100, mid},
                                           {"c.dex", mid, 9 * kPage}},
                                          20 * kPage, 21 * kPage);

  EXPECT_EQ(Match(index, 0, 5 * kPage), "a.dex");
  EXPECT_EQ(Match(index, kPage, 2 * kPage), "a.dex");
  EXPECT_EQ(Match(index, 4 * kPage, 8 * kPage), "b.dex");

  // Mappings with a page or more of slop on either side are ambiguous.
  EXPECT_EQ(Match(index, 0, 6 * kPage), std::nullopt);
  EXPECT_EQ(Match(index, 3 * kPage, 7 * kPage), std::nullopt);
  // So are those that no entry covers more than half of.
  EXPECT_EQ(Match(index, 7 * kPage, 8 * kPage), std::nullopt);
  EXPECT_EQ(Match(index, 10 * kPage, 11 * kPage), std::nullopt);

  // Degenerate or overflowing inputs fail closed; huge page_size works.
  EXPECT_EQ(MatchVmaToZipArchive(index, 20 * kPage, 0, kPage), std::nullopt);
  EXPECT_EQ(MatchVmaToZipArchive(index, kPage, kPage, 0), std::nullopt);
  EXPECT_EQ(MatchVmaToZipArchive(index, kPage, UINT64_MAX, kPage),
            std::nullopt);
  EXPECT_EQ(Match(index, 0, 4 * kPage, uint64_t{1} << 63), "a.dex");
}

TEST(MatchVmaToZipArchiveTest, RejectsWholeArchiveAndPastEof) {
  const ZipArchiveIndex index = MakeIndex(
      {{"apex_payload.img", 100, 8 * kPage}}, 8 * kPage, 8 * kPage + 100);

  EXPECT_EQ(Match(index, 0, 8 * kPage), "apex_payload.img");
  EXPECT_EQ(Match(index, 0, index.file_size), std::nullopt);
  EXPECT_EQ(Match(index, 0, 9 * kPage), std::nullopt);
  EXPECT_EQ(Match(index, 9 * kPage, 10 * kPage), std::nullopt);
}

// The last page of a page-aligned library is mapped by its final PT_LOAD
// segment, even if other data takes up most of that page.
TEST(MatchVmaToZipArchiveTest, PageAlignedEntryOwnsItsLastPage) {
  const ZipArchiveIndex index =
      MakeIndex({{"aligned.so", kPage16K, 2 * kPage16K + 2376},
                 {"unaligned.txt", 2 * kPage16K + 2500, 4 * kPage16K + 100},
                 {"small.so", 5 * kPage16K, 5 * kPage16K + 100}},
                8 * kPage16K, 9 * kPage16K);

  EXPECT_EQ(Match(index, 2 * kPage16K, 3 * kPage16K, kPage16K), "aligned.so");
  EXPECT_EQ(Match(index, 5 * kPage16K, 6 * kPage16K, kPage16K), "small.so");

  // Doesn't apply to unaligned entries, or if the mapping starts before the
  // entry or extends past its last page.
  EXPECT_EQ(Match(index, 4 * kPage16K, 5 * kPage16K, kPage16K), std::nullopt);
  EXPECT_EQ(Match(index, 0, 3 * kPage16K, kPage16K), std::nullopt);
  EXPECT_EQ(Match(index, 5 * kPage16K, 7 * kPage16K, kPage16K), std::nullopt);
}

TEST(MatchVmaToZipArchiveTest, CentralDirectory) {
  // A Central Directory is mapped from the start of its first page, which it
  // can share with an entry. The larger of the two owns the mapping.
  const uint64_t cd_offset = 2 * kPage + 1000;
  EXPECT_EQ(Match(MakeIndex({{"a.so", kPage, 2 * kPage + 100}}, cd_offset,
                            cd_offset + 200),
                  2 * kPage, 3 * kPage),
            "[zip_cd]");
  EXPECT_EQ(Match(MakeIndex({{"a.so", kPage, 2 * kPage + 900}}, cd_offset,
                            cd_offset + 200),
                  2 * kPage, 3 * kPage),
            "a.so");
  EXPECT_EQ(Match(MakeIndex({{"a.txt", 100, 2 * kPage + 900}}, cd_offset,
                            cd_offset + 200),
                  2 * kPage, 3 * kPage),
            "a.txt");
  // A tie is ambiguous (CD + EOCD = 222 B).
  EXPECT_EQ(Match(MakeIndex({{"a.so", kPage, 2 * kPage + 222}}, cd_offset,
                            cd_offset + 200),
                  2 * kPage, 3 * kPage),
            std::nullopt);

  const ZipArchiveIndex index =
      MakeIndex({{"a.txt", 100, kPage + 100}}, cd_offset, 4 * kPage);
  EXPECT_EQ(Match(index, 3 * kPage, 4 * kPage), "[zip_cd]");
  // Mappings ending before cd_end, starting >=1 page before cd_offset, or
  // starting at offset 0 are not attributed to the Central Directory.
  EXPECT_EQ(Match(index, 2 * kPage, 3 * kPage), std::nullopt);
  EXPECT_EQ(Match(index, kPage, 5 * kPage), std::nullopt);
  const ZipArchiveIndex tiny = MakeIndex({}, 100, 500);
  EXPECT_EQ(Match(tiny, 0, 500), std::nullopt);
}

// The kernel rounds the length of a mapping up to the page size, past EOF.
TEST(MatchVmaToZipArchiveTest, ClampsToEof) {
  const uint64_t cd_offset = kPage16K + 6144;
  const ZipArchiveIndex index =
      MakeIndex({{"resources.arsc", kPage16K + 50, cd_offset}}, cd_offset,
                cd_offset + 99);

  EXPECT_EQ(Match(index, kPage16K, 2 * kPage16K, kPage16K), "resources.arsc");
}

}  // namespace
}  // namespace profiling
}  // namespace perfetto
