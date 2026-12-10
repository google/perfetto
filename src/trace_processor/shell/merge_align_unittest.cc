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

#include "src/trace_processor/shell/merge_align.h"

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "src/trace_processor/util/json_value.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::shell {
namespace {

using ::testing::ElementsAre;
using ::testing::HasSubstr;

MergeInputStart Start(int64_t ts, const char* clock = "BOOTTIME") {
  MergeInputStart s;
  s.start_ts = ts;
  if (clock) {
    s.clock = clock;
  }
  return s;
}

// Returns the files[] entry for |path| in |manifest|, serialized.
std::string Entry(const std::string& manifest, const std::string& path) {
  auto root = json::Parse(manifest);
  EXPECT_TRUE(root.ok());
  const json::Dom& files = (*root)["perfetto_manifest"]["files"];
  for (size_t i = 0; i < files.size(); ++i) {
    if (files[i]["path"].AsString() == path) {
      return json::Serialize(files[i]);
    }
  }
  return "";
}

TEST(MergeAlignTest, OverlayGivesEachFileAMachineAndOffset) {
  std::vector<std::string> report;
  auto res = AlignStartsInManifest("", {"old.pftrace", "new.pftrace"},
                                   {Start(1'000), Start(301'000)},
                                   /*overlay=*/true, &report);
  ASSERT_TRUE(res.ok()) << res.status().message();
  EXPECT_EQ(Entry(*res, "old.pftrace"),
            R"({"machine":{"name":"old.pftrace"},"path":"old.pftrace"})");
  EXPECT_EQ(Entry(*res, "new.pftrace"),
            R"({"clocks":{"clock":"BOOTTIME","offset_ns":-300000,)"
            R"("sync_to":{"clock":"BOOTTIME","file":"old.pftrace"}},)"
            R"("machine":{"name":"new.pftrace"},"path":"new.pftrace"})");
  EXPECT_THAT(report, ElementsAre("new.pftrace: shifted earlier by 300us "
                                  "to start with old.pftrace."));
}

TEST(MergeAlignTest, ClocklessFilesArePinned) {
  std::vector<std::string> report;
  auto res = AlignStartsInManifest("", {"a.json", "b.json"},
                                   {Start(10, nullptr), Start(5, nullptr)},
                                   /*overlay=*/false, &report);
  ASSERT_TRUE(res.ok()) << res.status().message();
  EXPECT_EQ(Entry(*res, "b.json"),
            R"({"clocks":{"offset_ns":5,"sync_to":{"file":"a.json"}},)"
            R"("path":"b.json"})");
}

TEST(MergeAlignTest, AlignStartsRejectsSharedMachine) {
  std::vector<std::string> report;
  auto res =
      AlignStartsInManifest("", {"a.pftrace", "b.pftrace"},
                            {Start(1), Start(2)}, /*overlay=*/false, &report);
  ASSERT_FALSE(res.ok());
  EXPECT_THAT(res.status().message(), HasSubstr("Use --overlay"));
}

TEST(MergeAlignTest, ManifestWins) {
  const char* manifest = R"({"perfetto_manifest":{"version":1,"files":[
    {"path":"a.pftrace","machine":{"name":"old toolchain"}},
    {"path":"b.pftrace","clocks":{"clock":"BOOTTIME",
      "sync_to":{"file":"a.pftrace","clock":"BOOTTIME"},"offset_ns":7}}]}})";
  std::vector<std::string> report;
  auto res =
      AlignStartsInManifest(manifest, {"a.pftrace", "b.pftrace"},
                            {Start(1), Start(500)}, /*overlay=*/true, &report);
  ASSERT_TRUE(res.ok()) << res.status().message();
  EXPECT_THAT(Entry(*res, "a.pftrace"), HasSubstr(R"("name":"old toolchain")"));
  EXPECT_THAT(Entry(*res, "b.pftrace"), HasSubstr(R"("offset_ns":7)"));
  EXPECT_THAT(Entry(*res, "b.pftrace"), HasSubstr(R"("name":"b.pftrace")"));
  EXPECT_THAT(report,
              ElementsAre("b.pftrace: keeping its clocks from the manifest."));
}

TEST(MergeAlignTest, ManifestMachineSatisfiesAlignStarts) {
  const char* manifest = R"({"perfetto_manifest":{"version":1,"files":[
    {"path":"b.pftrace","machine":{"name":"phone"}}]}})";
  std::vector<std::string> report;
  auto res = AlignStartsInManifest(manifest, {"a.pftrace", "b.pftrace"},
                                   {Start(100), Start(100)}, /*overlay=*/false,
                                   &report);
  ASSERT_TRUE(res.ok()) << res.status().message();
  EXPECT_THAT(Entry(*res, "b.pftrace"), HasSubstr(R"("offset_ns":0)"));
  // The baseline needs an entry for sync_to.file to name.
  EXPECT_EQ(Entry(*res, "a.pftrace"), R"({"path":"a.pftrace"})");
  EXPECT_THAT(report,
              ElementsAre("b.pftrace: starts together with a.pftrace."));
}

TEST(MergeAlignTest, FormatsLargeAndLaterOffsetsWithoutScientificNotation) {
  constexpr int64_t kDayNs = 86'400LL * 1'000'000'000LL;
  std::vector<std::string> report;
  auto res = AlignStartsInManifest(
      "", {"base.pftrace", "future.pftrace", "earlier.pftrace"},
      {Start(10 * kDayNs), Start(130 * kDayNs + 123'456'789),
       Start(10 * kDayNs - 36'000LL * 1'000'000'000LL)},
      /*overlay=*/true, &report);
  ASSERT_TRUE(res.ok()) << res.status().message();
  EXPECT_THAT(
      report,
      ElementsAre(
          "future.pftrace: shifted earlier by 120d to start with base.pftrace.",
          "earlier.pftrace: shifted later by 36000s to start with "
          "base.pftrace."));
}

TEST(MergeAlignTest, RejectsOutOfRangeOffset) {
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  std::vector<std::string> report;
  auto min_res = AlignStartsInManifest("", {"a.pftrace", "b.pftrace"},
                                       {Start(-1), Start(kMax)},
                                       /*overlay=*/true, &report);
  ASSERT_FALSE(min_res.ok());
  EXPECT_THAT(min_res.status().message(), HasSubstr("too far apart"));

  auto overflow_res = AlignStartsInManifest("", {"a.pftrace", "b.pftrace"},
                                            {Start(kMax), Start(-1)},
                                            /*overlay=*/true, &report);
  ASSERT_FALSE(overflow_res.ok());
  EXPECT_THAT(overflow_res.status().message(), HasSubstr("too far apart"));
}

}  // namespace
}  // namespace perfetto::trace_processor::shell
