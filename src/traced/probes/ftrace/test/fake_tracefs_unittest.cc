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

#include "src/traced/probes/ftrace/test/fake_tracefs.h"

#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace {

using ::testing::ElementsAre;
using ::testing::IsEmpty;

TEST(FakeTracefsTest, ReadsFiles) {
  FakeTracefs tracefs;
  tracefs.SetFile("events/header_page", "header");
  tracefs.SetFile("events/sched/sched_switch/format", "format");

  EXPECT_EQ(tracefs.ReadPageHeaderFormat(), "header");
  EXPECT_EQ(tracefs.ReadEventFormat("sched", "sched_switch"), "format");
  EXPECT_EQ(tracefs.ReadEventFormat("sched", "sched_waking"), "");
  EXPECT_TRUE(tracefs.IsEventFormatReadable("sched", "sched_switch"));
  EXPECT_FALSE(tracefs.IsEventFormatReadable("sched", "sched_waking"));
}

TEST(FakeTracefsTest, DefaultFiles) {
  FakeTracefs tracefs;
  EXPECT_FALSE(tracefs.GetTracingOn());
  EXPECT_EQ(tracefs.GetCurrentTracer(), "nop");
  EXPECT_EQ(tracefs.GetClock(), "local");
  EXPECT_TRUE(tracefs.IsGenericSetEventWritable());
  EXPECT_THAT(tracefs.ReadEnabledEvents(), IsEmpty());
}

TEST(FakeTracefsTest, WritesOnlyToExistingFiles) {
  FakeTracefs tracefs;

  EXPECT_TRUE(tracefs.SetTracingOn(true));
  EXPECT_EQ(tracefs.GetFile("tracing_on"), "1");
  EXPECT_TRUE(tracefs.GetTracingOn());

  EXPECT_FALSE(tracefs.SetTracefsOption("no-such-option", true));
  EXPECT_FALSE(tracefs.HasFile("options/no-such-option"));
}

TEST(FakeTracefsTest, AppendsAndClears) {
  FakeTracefs tracefs;
  tracefs.RemoveFile("set_graph_function");

  EXPECT_TRUE(tracefs.AppendFunctionFilters({"foo", "bar"}));
  EXPECT_EQ(tracefs.GetFile("set_ftrace_filter"), "foo\nbar");
  EXPECT_TRUE(tracefs.ClearFunctionFilters());
  EXPECT_EQ(tracefs.GetFile("set_ftrace_filter"), "");

  EXPECT_FALSE(tracefs.AppendFunctionGraphFilters({"foo"}));
  EXPECT_FALSE(tracefs.ClearFunctionGraphFilters());
}

TEST(FakeTracefsTest, PathsRelativeToRoot) {
  FakeTracefs tracefs("/sys/kernel/tracing/instances/foo/");
  tracefs.SetFile("trace_clock", "[boot]");
  tracefs.SetFile("/sys/devices/system/cpu/offline", "1");

  EXPECT_EQ(tracefs.GetClock(), "boot");
  EXPECT_EQ(tracefs.GetFile("/sys/kernel/tracing/instances/foo/trace_clock"),
            "[boot]");
  EXPECT_EQ(tracefs.GetFile("/sys/devices/system/cpu/offline"), "1");
}

TEST(FakeTracefsTest, EventNamesFromFiles) {
  FakeTracefs tracefs;
  tracefs.SetFile("events/sched/sched_switch/format", "");
  tracefs.SetFile("events/sched/sched_waking/enable", "0");
  tracefs.SetFile("events/sched/enable", "0");
  tracefs.SetFile("events/schedx/foo/format", "");

  EXPECT_THAT(tracefs.GetEventNamesForGroup("events/sched"),
              ElementsAre("sched_switch", "sched_waking"));
  EXPECT_THAT(tracefs.GetEventNamesForGroup("events/power"), IsEmpty());
}

TEST(FakeTracefsTest, EnableEvents) {
  FakeTracefs tracefs;
  tracefs.AddEvent("sched", "sched_switch");
  tracefs.AddEvent("sched", "sched_waking");

  EXPECT_TRUE(tracefs.EnableEvent("sched", "sched_waking"));
  EXPECT_TRUE(tracefs.EnableEvent("sched", "sched_switch"));
  EXPECT_EQ(tracefs.GetFile("events/sched/sched_switch/enable"), "1");
  EXPECT_EQ(tracefs.GetFile("set_event"),
            "sched:sched_waking\nsched:sched_switch\n");
  EXPECT_THAT(tracefs.ReadEnabledEvents(),
              ElementsAre("sched/sched_waking", "sched/sched_switch"));

  EXPECT_TRUE(tracefs.DisableEvent("sched", "sched_waking"));
  EXPECT_EQ(tracefs.GetFile("events/sched/sched_waking/enable"), "0");
  EXPECT_EQ(tracefs.GetFile("set_event"), "sched:sched_switch\n");

  EXPECT_TRUE(tracefs.DisableAllEvents());
  EXPECT_EQ(tracefs.GetFile("events/sched/sched_switch/enable"), "0");
  EXPECT_EQ(tracefs.GetFile("set_event"), "");

  EXPECT_FALSE(tracefs.EnableEvent("sched", "sched_foo"));
}

TEST(FakeTracefsTest, EnableEventsViaSetEvent) {
  FakeTracefs tracefs;
  tracefs.AddEvent("sched", "sched_switch");
  tracefs.AddEvent("sched", "sched_waking");
  // Make EnableEvent and DisableEvent fall back to set_event.
  tracefs.RemoveFile("events/sched/sched_switch/enable");

  EXPECT_TRUE(tracefs.EnableEvent("sched", "sched_waking"));
  EXPECT_TRUE(tracefs.EnableEvent("sched", "sched_switch"));
  EXPECT_EQ(tracefs.GetFile("set_event"),
            "sched:sched_waking\nsched:sched_switch\n");

  EXPECT_TRUE(tracefs.DisableEvent("sched", "sched_switch"));
  EXPECT_EQ(tracefs.GetFile("set_event"), "sched:sched_waking\n");
}

TEST(FakeTracefsTest, SetEnabledEvents) {
  FakeTracefs tracefs;
  tracefs.AddEvent("sched", "sched_switch");
  tracefs.AddEvent("sched", "sched_waking");

  // Setting set_event enables the listed events, and only those.
  tracefs.SetFile("set_event", "sched:sched_waking\nsched:sched_switch\n");
  EXPECT_EQ(tracefs.GetFile("events/sched/sched_waking/enable"), "1");
  EXPECT_EQ(tracefs.GetFile("events/sched/sched_switch/enable"), "1");
  EXPECT_THAT(tracefs.ReadEnabledEvents(),
              ElementsAre("sched/sched_waking", "sched/sched_switch"));

  // Setting an enable file updates set_event.
  tracefs.SetFile("events/sched/sched_waking/enable", "0");
  EXPECT_EQ(tracefs.GetFile("set_event"), "sched:sched_switch\n");

  // Neither is recorded as a write.
  EXPECT_THAT(tracefs.TakeWrites(), IsEmpty());
}

TEST(FakeTracefsTest, TakeWrites) {
  FakeTracefs tracefs;
  tracefs.SetFile("events/sched/sched_switch/format", "");
  tracefs.RemoveFile("current_tracer");

  tracefs.SetTracingOn(false);
  tracefs.ClearTrace();
  tracefs.SetCurrentTracer("nop");               // Fails: no such file.
  tracefs.EnableEvent("sched", "sched_switch");  // Falls back to set_event.
  EXPECT_THAT(tracefs.TakeWrites(),
              ElementsAre("write tracing_on 0", "clear trace",
                          "write current_tracer nop",
                          "write events/sched/sched_switch/enable 1",
                          "append set_event sched:sched_switch"));
  EXPECT_THAT(tracefs.TakeWrites(), IsEmpty());
}

TEST(FakeTracefsTest, FilesOutliveTracefs) {
  auto files = std::make_shared<FakeTracefs::Files>();
  {
    FakeTracefs tracefs("/sys/kernel/tracing/instances/foo/", files);
    EXPECT_TRUE(tracefs.SetTracingOn(true));
  }
  EXPECT_EQ(files->GetFile("tracing_on"), "1");
}

TEST(FakeTracefsTest, SetClock) {
  FakeTracefs tracefs;
  tracefs.SetFile("trace_clock", "[local] global boot\n");

  EXPECT_TRUE(tracefs.SetClock("boot"));
  EXPECT_EQ(tracefs.GetFile("trace_clock"), "local global [boot]");
  EXPECT_EQ(tracefs.GetClock(), "boot");
  EXPECT_FALSE(tracefs.SetClock("mono"));
  EXPECT_EQ(tracefs.GetClock(), "boot");
}

TEST(FakeTracefsTest, NumberOfCpus) {
  FakeTracefs tracefs;
  EXPECT_EQ(tracefs.NumberOfCpus(), 1u);
  tracefs.SetNumberOfCpus(4, 2);
  EXPECT_EQ(tracefs.NumberOfCpus(), 4u);
}

}  // namespace
}  // namespace perfetto
