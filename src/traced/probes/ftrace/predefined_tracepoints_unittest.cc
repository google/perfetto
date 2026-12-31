/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include "src/traced/probes/ftrace/predefined_tracepoints.h"

#include <vector>

#include "src/traced/probes/ftrace/compact_sched.h"
#include "src/traced/probes/ftrace/proto_translation_table.h"
#include "src/traced/probes/ftrace/test/fake_tracefs.h"
#include "test/gtest_and_gmock.h"

using testing::ElementsAre;
using testing::Pair;
using testing::UnorderedElementsAre;

namespace perfetto::predefined_tracepoints {
namespace {

// A table with two events in the "mdss" group, which feeds the "gfx" category.
std::unique_ptr<ProtoTranslationTable> CreateTable(const Tracefs* tracefs) {
  std::vector<Event> events;
  for (auto [id, name] :
       {std::pair<uint32_t, const char*>{1, "mdss_inaccessible"},
        {2, "mdss_accessible"}}) {
    Event event{};
    event.name = name;
    event.group = "mdss";
    event.ftrace_event_id = id;
    events.push_back(event);
  }
  return std::make_unique<ProtoTranslationTable>(
      tracefs, events, std::vector<Field>{},
      ProtoTranslationTable::DefaultPageHeaderSpecForTesting(),
      InvalidCompactSchedEventFormatForTesting(), PrintkMap());
}

TEST(PredefinedTracepointsTest, GetAccessiblePredefinedTracePoints) {
  // Without a writable set_event file, events are accessible if their enable
  // file is writable.
  FakeTracefs tracefs;
  tracefs.RemoveFile("set_event");
  tracefs.SetFile("events/mdss/mdss_accessible/enable", "0");
  tracefs.SetFile("events/power/cpu_frequency/enable", "0");
  tracefs.SetFile("events/power/gpu_frequency/enable", "0");
  tracefs.SetFile("events/mdss/mdss_inaccessible/format", "");
  auto table = CreateTable(&tracefs);

  EXPECT_THAT(
      GetAccessiblePredefinedTracePoints(table.get(), &tracefs),
      ElementsAre(
          Pair("freq", ElementsAre(GroupAndName{"power", "cpu_frequency"},
                                   GroupAndName{"power", "gpu_frequency"})),
          Pair("gfx", ElementsAre(GroupAndName{"mdss", "mdss_accessible"}))));
}

TEST(PredefinedTracepointsTest, GetAccessiblePredefinedTracePointsSetEvent) {
  // With a writable set_event file, events are accessible if their format file
  // is readable.
  FakeTracefs tracefs;
  tracefs.SetFile("events/mdss/mdss_accessible/format", "");
  tracefs.SetFile("events/power/cpu_frequency/format", "");
  tracefs.SetFile("events/power/gpu_frequency/format", "");
  tracefs.SetFile("events/mdss/mdss_inaccessible/enable", "0");
  auto table = CreateTable(&tracefs);

  EXPECT_THAT(
      GetAccessiblePredefinedTracePoints(table.get(), &tracefs),
      ElementsAre(
          Pair("freq", ElementsAre(GroupAndName{"power", "cpu_frequency"},
                                   GroupAndName{"power", "gpu_frequency"})),
          Pair("gfx", ElementsAre(GroupAndName{"mdss", "mdss_accessible"}))));
}

TEST(PredefinedTracepointsTest, PagecacheCategoryExcludesFilemapAccessEvents) {
  FakeTracefs tracefs;
  std::vector<Event> events;
  uint32_t next_id = 1;
  for (const char* name :
       {"mm_filemap_add_to_page_cache", "mm_filemap_delete_from_page_cache",
        "mm_filemap_fault", "mm_filemap_get_pages", "mm_filemap_map_pages"}) {
    Event event{};
    event.name = name;
    event.group = "filemap";
    event.ftrace_event_id = next_id++;
    events.push_back(event);
  }
  ProtoTranslationTable table(
      &tracefs, events, std::vector<Field>{},
      ProtoTranslationTable::DefaultPageHeaderSpecForTesting(),
      InvalidCompactSchedEventFormatForTesting(), PrintkMap());

  auto tracepoints = GetPredefinedTracePoints(&table, &tracefs);
  EXPECT_THAT(tracepoints["pagecache"],
              UnorderedElementsAre(
                  GroupAndName("filemap", "mm_filemap_add_to_page_cache"),
                  GroupAndName("filemap", "mm_filemap_delete_from_page_cache"),
                  GroupAndName("filemap", "filemap_set_wb_err"),
                  GroupAndName("filemap", "file_check_and_advance_wb_err")));
}

}  // namespace
}  // namespace perfetto::predefined_tracepoints
