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
#include "perfetto/ext/profiling/smaps.h"
#include "src/profiling/smaps/smaps_internal.h"

#include <stdio.h>
#include <unistd.h>

#include <cinttypes>
#include <cstdint>
#include <string>
#include <vector>

#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/pipe.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/utils.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "protos/perfetto/config/profiling/smaps_config.gen.h"
#include "protos/perfetto/trace/profiling/smaps.gen.h"
#include "protos/perfetto/trace/trace_packet.gen.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"
#include "src/base/test/tmp_dir_tree.h"
#include "src/profiling/smaps/archive_entry_resolver.h"
#include "src/profiling/smaps/test_zip_utils.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace profiling {
namespace {

using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::IsEmpty;

struct MemFile {
  explicit MemFile(const std::string& data) {
    // fmemopen not available on android api < 23, use pipe instead
    auto pipe = base::Pipe::Create();
    if (!data.empty()) {
      ssize_t res = write(pipe.wr.get(), data.data(), data.size());
      PERFETTO_CHECK(res == static_cast<ssize_t>(data.size()));
    }
    pipe.wr.reset();
    file = fdopen(pipe.rd.release(), "r");
    PERFETTO_CHECK(file);
  }
  ~MemFile() {
    if (file)
      fclose(file);
  }
  FILE* file = nullptr;
};

protos::gen::SmapsPacket ParseAndGetGenPacket(
    const std::string& smaps_content,
    const protos::gen::SmapsConfig& config) {
  protozero::HeapBuffered<protos::pbzero::TracePacket> packet;
  auto* smaps_packet = packet->set_smaps_packet();

  MemFile mem_file(smaps_content);
  ParseAndSerializeSmaps(mem_file.file, config, smaps_packet);

  protos::gen::TracePacket gen_packet;
  gen_packet.ParseFromString(packet.SerializeAsString());
  return gen_packet.smaps_packet();
}

std::string ToSmapsFormat(const std::vector<std::string>& names) {
  std::string ret;
  for (const std::string& name : names) {
    ret += "0000-0000 rw-p 00000000 00:00 0    " + name +
           "\nSize:                   0 kB\n";
  }
  return ret;
}

constexpr char kTestSmaps[] =
    R"(72359000-7235c000 ---p 00000000 00:00 0                                  [anon:dalvik-Boot image reservation]
Size:                 12 kB
KernelPageSize:        4 kB
MMUPageSize:           4 kB
Rss:                   0 kB
Pss:                   0 kB
Pss_Dirty:             0 kB
Shared_Clean:          0 kB
Shared_Dirty:          0 kB
Private_Clean:         0 kB
Private_Dirty:         0 kB
Referenced:            0 kB
Anonymous:             0 kB
LazyFree:              0 kB
AnonHugePages:         0 kB
ShmemPmdMapped:        0 kB
FilePmdMapped:         0 kB
Shared_Hugetlb:        0 kB
Private_Hugetlb:       0 kB
Swap:                  0 kB
SwapPss:               0 kB
Locked:                0 kB
THPeligible:    0
VmFlags: mr mw me 
7235c000-72360000 r--p 00000000 fe:0c 1370                               /system/framework/arm64/boot-apache-xml.oat
Size:                 16 kB
KernelPageSize:        4 kB
MMUPageSize:           4 kB
Rss:                   0 kB
Pss:                   0 kB
Pss_Dirty:             0 kB
Shared_Clean:          0 kB
Shared_Dirty:          0 kB
Private_Clean:         0 kB
Private_Dirty:         0 kB
Referenced:            0 kB
Anonymous:             0 kB
LazyFree:              0 kB
AnonHugePages:         0 kB
ShmemPmdMapped:        0 kB
FilePmdMapped:         0 kB
Shared_Hugetlb:        0 kB
Private_Hugetlb:       0 kB
Swap:                  0 kB
SwapPss:               0 kB
Locked:                0 kB
THPeligible:    0
VmFlags: rd mr mw me 
72360000-72554000 r--p 00000000 fe:0c 1424                               /system/framework/arm64/boot-framework.oat
Size:               2000 kB
KernelPageSize:        4 kB
MMUPageSize:           4 kB
Rss:                1936 kB
Pss:                  35 kB
Pss_Dirty:             0 kB
Shared_Clean:       1936 kB
Shared_Dirty:          0 kB
Private_Clean:         0 kB
Private_Dirty:         0 kB
Referenced:         1916 kB
Anonymous:             0 kB
LazyFree:              0 kB
AnonHugePages:         0 kB
ShmemPmdMapped:        0 kB
FilePmdMapped:         0 kB
Shared_Hugetlb:        0 kB
Private_Hugetlb:       0 kB
Swap:                  0 kB
SwapPss:               0 kB
Locked:                0 kB
THPeligible:    0
VmFlags: rd mr mw me 
72554000-72bbd000 r-xp 001f4000 fe:0c 1424                               /system/framework/arm64/boot-framework.oat
Size:               6564 kB
KernelPageSize:        4 kB
MMUPageSize:           4 kB
Rss:                6048 kB
Pss:                 107 kB
Pss_Dirty:             0 kB
Shared_Clean:       6048 kB
Shared_Dirty:          0 kB
Private_Clean:         0 kB
Private_Dirty:         0 kB
Referenced:         6036 kB
Anonymous:             0 kB
LazyFree:              0 kB
AnonHugePages:         0 kB
ShmemPmdMapped:        0 kB
FilePmdMapped:         0 kB
Shared_Hugetlb:        0 kB
Private_Hugetlb:       0 kB
Swap:                  0 kB
SwapPss:               0 kB
Locked:                0 kB
THPeligible:    0
VmFlags: rd ex mr mw me 
72bbd000-72bc0000 ---p 00000000 00:00 0                                  [anon:dalvik-Boot image reservation]
Size:                 12 kB
KernelPageSize:        4 kB
MMUPageSize:           4 kB
Rss:                   0 kB
Pss:                   0 kB
Pss_Dirty:             0 kB
Shared_Clean:          0 kB
Shared_Dirty:          0 kB
Private_Clean:         0 kB
Private_Dirty:         0 kB
Referenced:            0 kB
Anonymous:             0 kB
LazyFree:              0 kB
AnonHugePages:         0 kB
ShmemPmdMapped:        0 kB
FilePmdMapped:         0 kB
Shared_Hugetlb:        0 kB
Private_Hugetlb:       0 kB
Swap:                  0 kB
SwapPss:               0 kB
Locked:                0 kB
THPeligible:    0
VmFlags: mr mw me 
72bc0000-72bc1000 rw-p 00000000 00:00 0                                  [anon:.bss]
Size:                  4 kB
KernelPageSize:        4 kB
MMUPageSize:           4 kB
Rss:                   4 kB
Pss:                   4 kB
Pss_Dirty:             4 kB
Shared_Clean:          0 kB
Shared_Dirty:          0 kB
Private_Clean:         0 kB
Private_Dirty:         4 kB
Referenced:            4 kB
Anonymous:             4 kB
LazyFree:              0 kB
AnonHugePages:         0 kB
ShmemPmdMapped:        0 kB
FilePmdMapped:         0 kB
Shared_Hugetlb:        0 kB
Private_Hugetlb:       0 kB
Swap:                  0 kB
SwapPss:               0 kB
Locked:                0 kB
THPeligible:    0
VmFlags: rd wr mr mw me ac 
7273ac9000-7274504000 ---p 00000000 00:00 0 
Size:              10476 kB
KernelPageSize:        4 kB
MMUPageSize:           4 kB
Rss:                   0 kB
Pss:                   0 kB
Pss_Dirty:             0 kB
Shared_Clean:          0 kB
Shared_Dirty:          0 kB
Private_Clean:         0 kB
Private_Dirty:         0 kB
Referenced:            0 kB
Anonymous:             0 kB
LazyFree:              0 kB
AnonHugePages:         0 kB
ShmemPmdMapped:        0 kB
FilePmdMapped:         0 kB
Shared_Hugetlb:        0 kB
Private_Hugetlb:       0 kB
Swap:                  0 kB
SwapPss:               0 kB
Locked:                0 kB
THPeligible:    0
VmFlags: mr mw me 
)";

TEST(SmapsParserTest, DefaultAggregatedMode) {
  protos::gen::SmapsConfig config;

  auto packet = ParseAndGetGenPacket(kTestSmaps, config);
  const auto& packed = packet.packed_entries();

  EXPECT_THAT(
      packed.string_table(),
      ElementsAre("", "[anon:dalvik-Boot image reservation]",
                  "/system/framework/arm64/boot-apache-xml.oat",
                  "/system/framework/arm64/boot-framework.oat", "[anon:.bss]"));

  // aggregated -> name_id not written since it's exactly the string_table order
  EXPECT_THAT(packed.name_id(), IsEmpty());

  EXPECT_THAT(packed.aggregate_count(), ElementsAre(1u, 2u, 1u, 2u, 1u));
  EXPECT_THAT(packed.size_kb(), ElementsAre(10476u, 24u, 16u, 8564u, 4u));
  EXPECT_THAT(packed.rss_kb(), ElementsAre(0u, 0u, 0u, 7984u, 4u));
}

constexpr char kTestSmapsCustomConfig[] =
    R"(1000-2000 rw-p 00000000 00:00 0    [anon:dalvik]
Size:                  10 kB
Rss:                    5 kB
Swap:                  20 kB
)";

TEST(SmapsParserTest, CustomConfigFields) {
  // record only given fields
  protos::gen::SmapsConfig config;
  config.set_unaggregated(true);
  config.add_vma_fields(protos::gen::SmapsConfig::VMA_FIELD_SWAP);
  config.add_vma_fields(protos::gen::SmapsConfig::VMA_FIELD_SIZE);

  auto packet = ParseAndGetGenPacket(kTestSmapsCustomConfig, config);
  const auto& packed = packet.packed_entries();

  EXPECT_THAT(packed.size_kb(), ElementsAre(10u));
  EXPECT_THAT(packed.swap_kb(), ElementsAre(20u));
  // no rss_kb since not requested
  EXPECT_THAT(packed.rss_kb(), IsEmpty());
}

constexpr char kTestSmapsUnaggregated[] =
    R"(1000-2000 rw-p 00000000 00:00 0    /lib/libc.so
Size:                  10 kB
3000-4000 r--p 00000000 00:00 0    /lib/libc.so
Size:                  20 kB
)";

TEST(SmapsParserTest, UnaggregatedMode) {
  protos::gen::SmapsConfig config;
  config.set_unaggregated(true);

  auto packet = ParseAndGetGenPacket(kTestSmapsUnaggregated, config);
  const auto& packed = packet.packed_entries();

  EXPECT_THAT(packed.string_table(), ElementsAre("", "/lib/libc.so"));
  // two separate entries, both with same name_id
  EXPECT_THAT(packed.name_id(), ElementsAre(1u, 1u));
  // separate size_kb
  EXPECT_THAT(packed.size_kb(), ElementsAre(10u, 20u));
  // aggregate_count not written
  EXPECT_THAT(packed.aggregate_count(), IsEmpty());
}

TEST(SmapsParserTest, NameRedactionPrefixMatch) {
  protos::gen::SmapsConfig config;
  config.set_unaggregated(true);

  auto* rule = config.add_name_redaction_rules();
  rule->set_match_mode(protos::gen::RedactionRule::MATCH_MODE_PREFIX);
  rule->set_pattern("/usr/lib");

  std::string smaps_content = ToSmapsFormat({
      "/usr/test.so",
      "/usr/lib/test.so",
      "/usr/lib/libtest.so",
      "/usr/lib64/libtest.so",  // note: still matches prefix
      "/usr/lib64/libtest.so (deleted)",
      "/usr/lib/nested/libtest.so",
      "/proc/self/smaps",
      "/proc/cmdline",
      "[vdso]",
      "[anon:named-/lib/libtest.so]",
  });

  auto packet = ParseAndGetGenPacket(smaps_content, config);
  const auto& packed = packet.packed_entries();

  EXPECT_THAT(packed.string_table(),
              ElementsAre("",                                //
                          "/usr/test.so",                    //
                          "<pf_redacted>",                   //
                          "<pf_redacted>",                   //
                          "<pf_redacted>",                   //
                          "<pf_redacted> (deleted)",         //
                          "<pf_redacted>",                   //
                          "/proc/self/smaps",                //
                          "/proc/cmdline",                   //
                          "[vdso]",                          //
                          "[anon:named-/lib/libtest.so]"));  //
}

TEST(SmapsParserTest, NameRedactionGlobPathMatch) {
  protos::gen::SmapsConfig config;
  config.set_unaggregated(true);

  auto* rule = config.add_name_redaction_rules();
  rule->set_match_mode(protos::gen::RedactionRule::MATCH_MODE_GLOB_PATH);
  rule->set_pattern("/*/*/libtest.so");

  std::string smaps_content = ToSmapsFormat({
      "/usr/libtest.so",
      "/usr/lib/libtest.so",
      "/usr/lib64/libtest.so",
      "/usr/lib64/libtest.so (deleted)",
      "/usr/lib/nested/libtest.so",
      "/proc/self/smaps",
      "/proc/cmdline",
      "[vdso]",
      "[anon:named-/lib/libtest.so]",
  });

  auto packet = ParseAndGetGenPacket(smaps_content, config);
  const auto& packed = packet.packed_entries();

  // Expect that a glob only matches exactly one path element.
  EXPECT_THAT(packed.string_table(),
              ElementsAre("",                                //
                          "/usr/libtest.so",                 //
                          "<pf_redacted>",                   //
                          "<pf_redacted>",                   //
                          "<pf_redacted> (deleted)",         //
                          "/usr/lib/nested/libtest.so",      //
                          "/proc/self/smaps",                //
                          "/proc/cmdline",                   //
                          "[vdso]",                          //
                          "[anon:named-/lib/libtest.so]"));  //
}

TEST(SmapsParserTest, NameRedactionGlobStringMatch) {
  protos::gen::SmapsConfig config;
  config.set_unaggregated(true);

  auto* rule = config.add_name_redaction_rules();
  rule->set_match_mode(protos::gen::RedactionRule::MATCH_MODE_GLOB_STRING);
  rule->set_pattern("/usr/*/libtest.so");

  std::string smaps_content = ToSmapsFormat({
      "/usr/libtest.so",
      "/usr/lib/libtest.so",
      "/usr/lib64/libtest.so",
      "/usr/lib64/libtest.so (deleted)",
      "/usr/lib/nested/libtest.so",
      "/proc/self/smaps",
      "/proc/cmdline",
      "[vdso]",
      "[anon:named-/lib/libtest.so]",
  });

  auto packet = ParseAndGetGenPacket(smaps_content, config);
  const auto& packed = packet.packed_entries();

  // Expect that a glob can match across path elements.
  EXPECT_THAT(packed.string_table(),
              ElementsAre("",                                //
                          "/usr/libtest.so",                 //
                          "<pf_redacted>",                   //
                          "<pf_redacted>",                   //
                          "<pf_redacted> (deleted)",         //
                          "<pf_redacted>",                   //
                          "/proc/self/smaps",                //
                          "/proc/cmdline",                   //
                          "[vdso]",                          //
                          "[anon:named-/lib/libtest.so]"));  //
}

TEST(SmapsParserTest, NameRedactionKeepFileExtension) {
  protos::gen::SmapsConfig config;
  config.set_unaggregated(true);

  auto* rule = config.add_name_redaction_rules();
  rule->set_match_mode(protos::gen::RedactionRule::MATCH_MODE_PREFIX);
  rule->set_pattern("/");
  rule->set_keep_file_extension(true);

  std::string smaps_content = ToSmapsFormat({
      "/lib/lib64/libtest.so",
      "/lib/lib64/libtest.so (deleted)",
      "/files/file.txt",
      "/files/file.txt (deleted)",
      "[vdso]",
      "[anon:named-/lib/libtest.so]",
      "/files/.hidden",
      "/files/dot.dot/no_ext",
  });

  auto packet = ParseAndGetGenPacket(smaps_content, config);
  const auto& packed = packet.packed_entries();

  EXPECT_THAT(packed.string_table(),
              ElementsAre("",                              //
                          "<pf_redacted>.so",              //
                          "<pf_redacted>.so (deleted)",    //
                          "<pf_redacted>.txt",             //
                          "<pf_redacted>.txt (deleted)",   //
                          "[vdso]",                        //
                          "[anon:named-/lib/libtest.so]",  //
                          "<pf_redacted>",                 //
                          "<pf_redacted>"));               //
}

TEST(SmapsParserTest, NameRedactionKeepPathElements) {
  protos::gen::SmapsConfig config;
  config.set_unaggregated(true);

  auto* rule = config.add_name_redaction_rules();
  rule->set_match_mode(protos::gen::RedactionRule::MATCH_MODE_PREFIX);
  rule->set_pattern("/");
  rule->set_keep_file_extension(true);
  rule->set_keep_path_elements(2);

  std::string smaps_content = ToSmapsFormat({
      "/lib/lib64/libtest.so",
      "/lib/lib64/libtest.so (deleted)",
      "/file.txt",
      "/files/file.txt",
      "/files/file.txt (deleted)",
      "/files/nested/file.txt",
      "/very/deep/path/file.txt",
      "[vdso]",
      "[anon:named-/lib/libtest.so]",
  });

  auto packet = ParseAndGetGenPacket(smaps_content, config);
  const auto& packed = packet.packed_entries();

  EXPECT_THAT(packed.string_table(),
              ElementsAre("",                                       //
                          "/lib/lib64/<pf_redacted>.so",            //
                          "/lib/lib64/<pf_redacted>.so (deleted)",  //
                          "/file.txt",                              //
                          "/files/file.txt",                        //
                          "/files/file.txt (deleted)",              //
                          "/files/nested/<pf_redacted>.txt",        //
                          "/very/deep/<pf_redacted>.txt",           //
                          "[vdso]",                                 //
                          "[anon:named-/lib/libtest.so]"));         //
}

TEST(SmapsParserTest, NameRedactionReplacementName) {
  protos::gen::SmapsConfig config;
  config.set_unaggregated(true);

  auto* rule = config.add_name_redaction_rules();
  rule->set_match_mode(protos::gen::RedactionRule::MATCH_MODE_PREFIX);
  rule->set_pattern("/");
  rule->set_keep_file_extension(true);
  rule->set_keep_path_elements(1);
  rule->set_replacement_name("<snip>");

  std::string smaps_content = ToSmapsFormat({
      "/lib/lib64/libtest.so",
      "/lib/lib64/libtest.so (deleted)",
  });

  auto packet = ParseAndGetGenPacket(smaps_content, config);
  const auto& packed = packet.packed_entries();

  EXPECT_THAT(packed.string_table(),
              ElementsAre("",                            //
                          "/lib/<snip>.so",              //
                          "/lib/<snip>.so (deleted)"));  //
}

TEST(SmapsParserTest, NameRedactionFirstMatchingRuleWins) {
  protos::gen::SmapsConfig config;
  config.set_unaggregated(true);

  // Two rules: first (keep_full) more specific than the second.
  {
    auto* rule = config.add_name_redaction_rules();
    rule->set_match_mode(protos::gen::RedactionRule::MATCH_MODE_PREFIX);
    rule->set_pattern("/usr/lib/libtest.so");
    rule->set_keep_full(true);
  }
  {
    auto* rule = config.add_name_redaction_rules();
    rule->set_match_mode(protos::gen::RedactionRule::MATCH_MODE_PREFIX);
    rule->set_pattern("/usr");
  }

  std::string smaps_content = ToSmapsFormat({
      "/usr/lib/libtest.so",
      "/usr/lib/libtest2.so",
      "/usr/lib64/libtest.so",
      "/proc/cmdline",
      "[vdso]",
  });

  auto packet = ParseAndGetGenPacket(smaps_content, config);
  const auto& packed = packet.packed_entries();

  // Everything under /usr is redacted unless it's exactly /usr/lib/libtest.so
  EXPECT_THAT(packed.string_table(),
              ElementsAre("",                     //
                          "/usr/lib/libtest.so",  //
                          "<pf_redacted>",        //
                          "<pf_redacted>",        //
                          "/proc/cmdline",        //
                          "[vdso]"));             //
}

TEST(SmapsParserTest, NameUniquenessPreservedInAggregatedMode) {
  protos::gen::SmapsConfig config;

  auto* rule = config.add_name_redaction_rules();
  rule->set_match_mode(protos::gen::RedactionRule::MATCH_MODE_PREFIX);
  rule->set_pattern("/system");
  rule->set_keep_path_elements(1);
  rule->set_keep_file_extension(true);

  auto packet = ParseAndGetGenPacket(kTestSmaps, config);
  const auto& packed = packet.packed_entries();

  // Redaction is applied after aggregation, so the two originally-distinct
  // /system/*.oat mappings stay distinct when serialised.
  // The string_table is not guaranteed to be as dense as possible.
  EXPECT_THAT(packed.string_table(),
              ElementsAre("", "[anon:dalvik-Boot image reservation]",
                          "/system/<pf_redacted>.oat",
                          "/system/<pf_redacted>.oat", "[anon:.bss]"));

  // aggregated -> name_id not written
  EXPECT_THAT(packed.name_id(), IsEmpty());

  // Aggregation was done under the original name: boot-apache-xml.oat had a
  // single mapping, boot-framework.oat had two.
  EXPECT_THAT(packed.aggregate_count(), ElementsAre(1u, 2u, 1u, 2u, 1u));

  // Value fields are summed under the original name.
  EXPECT_THAT(packed.size_kb(), ElementsAre(10476u, 24u, 16u, 8564u, 4u));
  EXPECT_THAT(packed.rss_kb(), ElementsAre(0u, 0u, 0u, 7984u, 4u));
}

using RR = protos::gen::RedactionRule;

class SmapsArchiveResolutionTest : public ::testing::Test {
 protected:
  // Writes an archive with a 4-page classes.dex and a 6-page libfoo.so.
  ArchiveFixture WriteApk(const std::string& name,
                          bool track_for_cleanup = true) {
    return WriteSparseZip(&dir_, name,
                          {
                              MakeStoredEntry("classes.dex", 0, 4 * page_size_),
                              MakeStoredEntry("lib/arm64-v8a/libfoo.so",
                                              4 * page_size_, 10 * page_size_),
                          },
                          10 * page_size_, /*use_zip64_eocd=*/false,
                          /*comment=*/"", track_for_cleanup);
  }

  std::string Vma(const ArchiveFixture& apk,
                  uint64_t first_page,
                  uint64_t num_pages,
                  uint64_t rss_kb = 4) {
    base::StackString<512> vma(
        "100000-%" PRIx64 " r--p %08" PRIx64 " %02x:%02x %" PRIu64
        "    %s\nRss: %" PRIu64 " kB\n",
        0x100000 + num_pages * page_size_, first_page * page_size_,
        apk.dev_major, apk.dev_minor, apk.inode, apk.path.c_str(), rss_kb);
    return vma.ToStdString();
  }

  static protos::gen::SmapsPacket ParseWithResolver(
      const std::string& smaps_content,
      const protos::gen::SmapsConfig& config,
      ArchiveEntryResolver* opt_resolver) {
    protozero::HeapBuffered<protos::pbzero::SmapsPacket> packet;
    MemFile mem_file(smaps_content);
    ParseAndSerializeSmaps(mem_file.file, config, packet.get(), opt_resolver);
    protos::gen::SmapsPacket gen_packet;
    gen_packet.ParseFromString(packet.SerializeAsString());
    return gen_packet;
  }

  base::TmpDirTree dir_;
  const uint64_t page_size_ = base::GetSysPageSize();
};

TEST_F(SmapsArchiveResolutionTest, DisabledByDefaultPreservesLiteralBang) {
  ArchiveFixture apk = WriteApk("base.apk");
  std::string smaps = Vma(apk, 0, 4, 16) +
                      "0000-1000 r--p 00000000 00:00 0 /data/literal!/file.so\n"
                      "Rss: 4 kB\n";

  protos::gen::SmapsConfig config;
  auto* rule = config.add_name_redaction_rules();
  rule->set_match_mode(RR::MATCH_MODE_PREFIX);
  rule->set_pattern("/data/literal!/");
  rule->set_keep_file_extension(true);

  auto packet = ParseAndGetGenPacket(smaps, config);

  EXPECT_THAT(packet.packed_entries().string_table(),
              ElementsAre("", apk.path, "<pf_redacted>.so"));
}

TEST_F(SmapsArchiveResolutionTest, AggregatesMultiSegmentLibrary) {
  ArchiveFixture apk = WriteApk("base.apk");
  protos::gen::SmapsConfig config;
  config.mutable_archive_resolution();

  auto packet =
      ParseAndGetGenPacket(Vma(apk, 0, 4, 16) + Vma(apk, 4, 2, 8) +
                               Vma(apk, 6, 4, 24) + Vma(apk, 10, 1, 4),
                           config);
  const auto& packed = packet.packed_entries();

  EXPECT_THAT(packed.string_table(),
              ElementsAre("", apk.path + "!/classes.dex",
                          apk.path + "!/lib/arm64-v8a/libfoo.so",
                          apk.path + "!/[zip_cd]"));
  EXPECT_THAT(packed.aggregate_count(), ElementsAre(0u, 1u, 2u, 1u));
  EXPECT_THAT(packed.rss_kb(), ElementsAre(0u, 16u, 32u, 4u));
}

TEST_F(SmapsArchiveResolutionTest, SharesResolverAndChecksHeaderLine) {
  ArchiveFixture apk = WriteApk("shared.apk", /*track_for_cleanup=*/false);
  const std::string smaps = Vma(apk, 0, 4, 16);
  protos::gen::SmapsConfig config;
  config.mutable_archive_resolution();

  // Null resolver skips resolution even when enabled.
  EXPECT_THAT(
      ParseWithResolver(smaps, config, nullptr).packed_entries().string_table(),
      ElementsAre("", apk.path));

  // Shared resolver caches across sequential parses even after unlink.
  ArchiveEntryResolver shared(/*max_cached_archives=*/4, page_size_);
  EXPECT_THAT(
      ParseWithResolver(smaps, config, &shared).packed_entries().string_table(),
      ElementsAre("", apk.path + "!/classes.dex"));
  ASSERT_TRUE(base::Unlink(apk.path.c_str()));
  EXPECT_THAT(
      ParseWithResolver(smaps, config, &shared).packed_entries().string_table(),
      ElementsAre("", apk.path + "!/classes.dex"));

  // Disabling archive_resolution skips lookup even with a warm resolver.
  EXPECT_THAT(
      ParseWithResolver(smaps, {}, &shared).packed_entries().string_table(),
      ElementsAre("", apk.path));

  // A fresh resolver cannot load the unlinked archive.
  ArchiveEntryResolver fresh(/*max_cached_archives=*/4, page_size_);
  EXPECT_THAT(
      ParseWithResolver(smaps, config, &fresh).packed_entries().string_table(),
      ElementsAre("", apk.path));

  // Malformed inode with trailing junk fails closed; padded valid line passes.
  ArchiveFixture valid = WriteApk("padded.apk");
  base::StackString<1024> mixed(
      "100000-%" PRIx64 " r--p 0 %02x:%02x %" PRIu64
      "x %s\nRss: 4 kB\n"
      "200000-%" PRIx64 "   r--p   0   %02x:%02x   %" PRIu64
      "   %s\nRss: 8 kB\n",
      0x100000 + 4 * page_size_, valid.dev_major, valid.dev_minor, valid.inode,
      valid.path.c_str(), 0x200000 + 4 * page_size_, valid.dev_major,
      valid.dev_minor, valid.inode, valid.path.c_str());
  EXPECT_THAT(ParseAndGetGenPacket(mixed.ToStdString(), config)
                  .packed_entries()
                  .string_table(),
              ElementsAre("", valid.path, valid.path + "!/classes.dex"));
}

TEST_F(SmapsArchiveResolutionTest, FirstMatchingPathRuleWins) {
  ArchiveFixture a = WriteApk("a.apk");
  ArchiveFixture b = WriteApk("b.apk");
  const std::string a_dex = a.path + "!/classes.dex";
  const std::string deleted_line =
      "00300000-00304000 r--p 00000000 00:00 123 " + a.path +
      " (deleted)\nRss: 8 kB\n";
  struct PathRule {
    std::string pattern;
    RR::MatchMode mode;
    bool allow;
  };
  const struct {
    const char* name;
    std::vector<PathRule> rules;
    std::vector<std::string> expected;
  } kCases[] = {
      {"allowlist",
       {{dir_.path() + "/a*.apk", RR::MATCH_MODE_GLOB_PATH, true},
        {"/", RR::MATCH_MODE_PREFIX, false}},
       {"", a_dex, b.path, a.path + " (deleted)"}},
      {"no matching rule",
       {{b.path, RR::MATCH_MODE_PREFIX, false}},
       {"", a_dex, b.path, a.path + " (deleted)"}},
      {"unknown mode doesn't allow",
       {{"/", RR::MATCH_MODE_UNKNOWN, true},
        {"/", RR::MATCH_MODE_PREFIX, false}},
       {"", a.path, b.path, a.path + " (deleted)"}},
      {"unknown mode denies",
       {{"/unrelated", RR::MATCH_MODE_UNKNOWN, false}},
       {"", a.path, b.path, a.path + " (deleted)"}},
  };
  for (const auto& c : kCases) {
    SCOPED_TRACE(c.name);
    protos::gen::SmapsConfig config;
    for (const PathRule& r : c.rules) {
      auto* rule = config.mutable_archive_resolution()->add_path_rules();
      rule->set_pattern(r.pattern);
      rule->set_match_mode(r.mode);
      rule->set_allow(r.allow);
    }

    auto packet = ParseAndGetGenPacket(
        Vma(a, 0, 4) + Vma(b, 0, 4) + deleted_line, config);

    EXPECT_THAT(packet.packed_entries().string_table(),
                ElementsAreArray(c.expected));
  }
}

TEST_F(SmapsArchiveResolutionTest, RedactionStripsEntrySuffixAndIsolates) {
  ArchiveFixture apk = WriteApk("secret.apk");
  const std::string smaps = Vma(apk, 0, 4, 16) + Vma(apk, 4, 6, 24);
  protos::gen::SmapsConfig config;
  config.mutable_archive_resolution();
  auto* rule = config.add_name_redaction_rules();
  rule->set_match_mode(RR::MATCH_MODE_GLOB_PATH);
  rule->set_pattern(dir_.path() + "/*.apk");
  rule->set_keep_file_extension(true);

  EXPECT_THAT(
      ParseAndGetGenPacket(smaps, config).packed_entries().string_table(),
      ElementsAre("", "<pf_redacted>.apk", "<pf_redacted>.apk"));

  rule->set_keep_path_elements(99);
  EXPECT_THAT(
      ParseAndGetGenPacket(smaps, config).packed_entries().string_table(),
      ElementsAre("", apk.path, apk.path));

  rule->set_keep_full(true);
  EXPECT_THAT(
      ParseAndGetGenPacket(smaps, config).packed_entries().string_table(),
      ElementsAre("", apk.path + "!/classes.dex",
                  apk.path + "!/lib/arm64-v8a/libfoo.so"));

  // Literal paths containing "!/" (even after ".apk") are never treated as
  // synthetic archive suffixes, preventing keep_full bypass or extension loss.
  {
    const std::string literal_smaps =
        "00100000-00104000 r-xp 00000000 00:00 123 "
        "/data/data/pkg/a.apk!/secret.db\nRss: 16 kB\n"
        "00200000-00204000 r-xp 00000000 00:00 124 "
        "/data/dir.apk!/secret.so (deleted)\nRss: 16 kB\n";
    protos::gen::SmapsConfig lit_cfg;
    lit_cfg.mutable_archive_resolution();
    auto* allow_apk = lit_cfg.add_name_redaction_rules();
    allow_apk->set_match_mode(RR::MATCH_MODE_GLOB_STRING);
    allow_apk->set_pattern("*.apk");
    allow_apk->set_keep_full(true);
    auto* redact_all = lit_cfg.add_name_redaction_rules();
    redact_all->set_match_mode(RR::MATCH_MODE_PREFIX);
    redact_all->set_pattern("/data/");
    redact_all->set_keep_file_extension(true);
    redact_all->set_keep_path_elements(1);

    EXPECT_THAT(ParseAndGetGenPacket(literal_smaps, lit_cfg)
                    .packed_entries()
                    .string_table(),
                ElementsAre("", "/data/<pf_redacted>.db",
                            "/data/<pf_redacted>.so (deleted)"));
  }

  // A resolved archive under a literal "*.apk!/" directory matches rules
  // against the full archive path (not the first "!/"), an entry ending in
  // " (deleted)" preserves its synthetic boundary, and an identical literal
  // path in the same packet stays distinct from the resolved entry.
  {
    dir_.AddDir("dir.apk!");
    dir_.AddDir("dir.apk!/sub");
    ArchiveFixture nested =
        WriteSparseZip(&dir_, "dir.apk!/sub/base.apk",
                       {MakeStoredEntry("weird (deleted)", 0, 4 * page_size_)},
                       4 * page_size_);
    const std::string literal_same = nested.path + "!/weird (deleted)";
    const std::string nested_smaps =
        Vma(nested, 0, 4, 16) + "00200000-00204000 r--p 00000000 00:00 124 " +
        literal_same + "\nRss: 8 kB\n";

    protos::gen::SmapsConfig nested_cfg;
    nested_cfg.mutable_archive_resolution();
    auto* deny_nested = nested_cfg.add_name_redaction_rules();
    deny_nested->set_match_mode(RR::MATCH_MODE_GLOB_PATH);
    deny_nested->set_pattern(dir_.path() + "/dir.apk!/sub/*.apk");
    deny_nested->set_keep_file_extension(true);

    EXPECT_THAT(ParseAndGetGenPacket(nested_smaps, nested_cfg)
                    .packed_entries()
                    .string_table(),
                ElementsAre("", "<pf_redacted>.apk", literal_same));
  }
}

}  // namespace
}  // namespace profiling
}  // namespace perfetto
