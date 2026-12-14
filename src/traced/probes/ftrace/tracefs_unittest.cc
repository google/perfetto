/*
 * Copyright (C) 2018 The Android Open Source Project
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

#include "src/traced/probes/ftrace/tracefs.h"

#include <string>
#include <vector>

#include "perfetto/ext/base/utils.h"
#include "src/traced/probes/ftrace/test/fake_tracefs.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace {

using testing::ElementsAre;
using testing::IsEmpty;
using testing::Optional;
using testing::UnorderedElementsAre;

TEST(TracefsTest, ParseAvailableClocks) {
  FakeTracefs tracefs;

  tracefs.SetFile("trace_clock", "[local] global boot");
  EXPECT_THAT(tracefs.AvailableClocks(),
              UnorderedElementsAre("local", "global", "boot"));
  EXPECT_EQ(tracefs.GetClock(), "local");

  tracefs.SetFile("trace_clock", "local [global] boot");
  EXPECT_EQ(tracefs.GetClock(), "global");

  tracefs.SetFile("trace_clock", "local global [boot]");
  EXPECT_EQ(tracefs.GetClock(), "boot");

  tracefs.SetFile("trace_clock", "");
  EXPECT_THAT(tracefs.AvailableClocks(), IsEmpty());

  // trace_clock text may end in a new line:
  tracefs.SetFile("trace_clock", "[local] global boot\n");
  EXPECT_THAT(tracefs.AvailableClocks(),
              UnorderedElementsAre("local", "global", "boot"));

  tracefs.SetFile("trace_clock", "local global [boot]\n");
  EXPECT_THAT(tracefs.AvailableClocks(),
              UnorderedElementsAre("local", "global", "boot"));
  EXPECT_EQ(tracefs.GetClock(), "boot");

  tracefs.SetFile("trace_clock", "\n");
  EXPECT_THAT(tracefs.AvailableClocks(), IsEmpty());

  // We should handle many newlines (just in case):
  tracefs.SetFile("trace_clock", "local global [boot]\n\n\n");
  EXPECT_EQ(tracefs.GetClock(), "boot");

  tracefs.SetFile("trace_clock", "local global [boot]\n\n");
  EXPECT_EQ(tracefs.GetClock(), "boot");

  tracefs.SetFile("trace_clock", "\n\n\n\n");
  EXPECT_THAT(tracefs.AvailableClocks(), IsEmpty());
}

TEST(TracefsTest, ReadBufferSizeInPages) {
  FakeTracefs tracefs;
  uint32_t page_in_kb = base::GetSysPageSize() / 1024ul;

  // Boundary checks
  tracefs.SetFile("buffer_size_kb", std::to_string(page_in_kb) + "\n");
  EXPECT_EQ(tracefs.GetCpuBufferSizeInPages(), 1u);

  tracefs.SetFile("buffer_size_kb", std::to_string(page_in_kb - 1) + "\n");
  EXPECT_EQ(tracefs.GetCpuBufferSizeInPages(), 1u);

  tracefs.SetFile("buffer_size_kb", std::to_string(page_in_kb + 1) + "\n");
  EXPECT_EQ(tracefs.GetCpuBufferSizeInPages(), 2u);

  tracefs.SetFile("buffer_size_kb", std::to_string(2 * page_in_kb) + "\n");
  EXPECT_EQ(tracefs.GetCpuBufferSizeInPages(), 2u);

  tracefs.SetFile("buffer_size_kb", std::to_string(2 * page_in_kb + 1) + "\n");
  EXPECT_EQ(tracefs.GetCpuBufferSizeInPages(), 3u);

  // Read before setup buffer size.
  tracefs.SetFile("buffer_size_kb",
                  std::to_string(2 * page_in_kb - 1) + " (expanded: 1408)\n");
  EXPECT_EQ(tracefs.GetCpuBufferSizeInPages(), 2u);

  // Failed to read file (e.g. permission error)
  tracefs.RemoveFile("buffer_size_kb");
  EXPECT_EQ(tracefs.GetCpuBufferSizeInPages(), 1u);

  // Wrong string
  tracefs.SetFile("buffer_size_kb", "\n\n\n\n");
  EXPECT_EQ(tracefs.GetCpuBufferSizeInPages(), 1u);
}

class TracefsClearTraceTest : public testing::Test {
 protected:
  void SetUp() override {
    tracefs_.SetFile("trace", "data");
    for (size_t cpu = 0; cpu < 4; cpu++)
      tracefs_.SetFile(PerCpuTrace(cpu), "data");
  }

  static std::string PerCpuTrace(size_t cpu) {
    return "per_cpu/cpu" + std::to_string(cpu) + "/trace";
  }

  // Returns the cpus whose buffers were cleared.
  std::vector<size_t> ClearedCpus() {
    std::vector<size_t> cpus;
    for (size_t cpu = 0; cpu < 4; cpu++) {
      if (tracefs_.GetFile(PerCpuTrace(cpu)).empty())
        cpus.push_back(cpu);
    }
    return cpus;
  }

  FakeTracefs tracefs_;
};

TEST_F(TracefsClearTraceTest, AllCpusOnline) {
  // Clearing "trace" clears the buffers of all online cpus.
  tracefs_.SetNumberOfCpus(4, 4);
  tracefs_.ClearTrace();
  EXPECT_EQ(tracefs_.GetFile("trace"), "");
  EXPECT_THAT(ClearedCpus(), IsEmpty());
}

TEST_F(TracefsClearTraceTest, OfflineCpus) {
  // The buffers of offline cpus are cleared individually.
  tracefs_.SetNumberOfCpus(4, 2);
  tracefs_.SetFile("/sys/devices/system/cpu/offline", "1,3\n");
  tracefs_.ClearTrace();
  EXPECT_EQ(tracefs_.GetFile("trace"), "");
  EXPECT_THAT(ClearedCpus(), ElementsAre(1, 3));
}

TEST_F(TracefsClearTraceTest, UnknownOfflineCpus) {
  // If the offline cpus can't be read, all buffers are cleared individually.
  tracefs_.SetNumberOfCpus(4, 2);
  tracefs_.ClearTrace();
  EXPECT_EQ(tracefs_.GetFile("trace"), "");
  EXPECT_THAT(ClearedCpus(), ElementsAre(0, 1, 2, 3));
}

TEST(TracefsTest, GetOfflineCpus) {
  class TestTracefs : public FakeTracefs {
   public:
    using Tracefs::GetOfflineCpus;
  } tracefs;
  const char kOfflinePath[] = "/sys/devices/system/cpu/offline";

  // Can't read the file.
  EXPECT_EQ(tracefs.GetOfflineCpus(), std::nullopt);

  // Invalid value.
  tracefs.SetFile(kOfflinePath, "1,a,3");
  EXPECT_EQ(tracefs.GetOfflineCpus(), std::nullopt);

  // Empty offline CPU list.
  tracefs.SetFile(kOfflinePath, "");
  EXPECT_THAT(tracefs.GetOfflineCpus(), Optional(IsEmpty()));

  // Comma-separated list of single offline CPUs.
  tracefs.SetFile(kOfflinePath, "1,3\n");
  EXPECT_THAT(tracefs.GetOfflineCpus(), Optional(ElementsAre(1, 3)));

  // Range of offline CPUs (e.g., "0-2").
  tracefs.SetFile(kOfflinePath, "0-2,4-5\n");
  EXPECT_THAT(tracefs.GetOfflineCpus(), Optional(ElementsAre(0, 1, 2, 4, 5)));

  // Combination of single CPUs and ranges.
  tracefs.SetFile(kOfflinePath, "0,2-3,5\n");
  EXPECT_THAT(tracefs.GetOfflineCpus(), Optional(ElementsAre(0, 2, 3, 5)));
}

}  // namespace
}  // namespace perfetto
