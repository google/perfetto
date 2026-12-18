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

#include "src/trace_processor/importers/android_bugreport/android_dumpstate_reader.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

#include "perfetto/ext/base/string_view.h"
#include "perfetto/trace_processor/trace_blob.h"
#include "perfetto/trace_processor/trace_blob_view.h"
#include "protos/perfetto/common/builtin_clock.pbzero.h"
#include "protos/perfetto/trace/clock_snapshot.pbzero.h"
#include "src/trace_processor/importers/common/clock_tracker.h"
#include "src/trace_processor/importers/common/global_metadata_tracker.h"
#include "src/trace_processor/importers/common/global_stats_tracker.h"
#include "src/trace_processor/importers/common/machine_tracker.h"
#include "src/trace_processor/importers/common/metadata_tracker.h"
#include "src/trace_processor/importers/common/stats_tracker.h"
#include "src/trace_processor/sorter/trace_sorter.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/android_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/types/trace_processor_context_ptr.h"
#include "src/trace_processor/util/clock_synchronizer.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor {
namespace {

class AndroidDumpstateReaderTest : public ::testing::Test {
 public:
  AndroidDumpstateReaderTest() {
    context_.storage = std::make_unique<TraceStorage>();
    context_.machine_tracker =
        std::make_unique<MachineTracker>(&context_, kDefaultMachineId);
    context_.global_metadata_tracker =
        std::make_unique<GlobalMetadataTracker>(context_.storage.get());
    context_.global_stats_tracker =
        std::make_unique<GlobalStatsTracker>(context_.storage.get());
    context_.trace_state =
        TraceProcessorContextPtr<TraceProcessorContext::TraceState>::MakeRoot(
            TraceProcessorContext::TraceState{TraceId(0)});
    context_.metadata_tracker = std::make_unique<MetadataTracker>(&context_);
    context_.stats_tracker = std::make_unique<StatsTracker>(&context_);
    context_.trace_time_state = std::make_unique<TraceTimeState>(
        ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_BOOTTIME));
    primary_sync_ = std::make_unique<ClockSynchronizer>(
        context_.trace_time_state.get(),
        std::make_unique<ClockSynchronizerListenerImpl>(&context_));
    context_.clock_tracker = std::make_unique<ClockTracker>(
        &context_, primary_sync_.get(), /*is_primary=*/true);
    context_.clock_tracker->SetGlobalClock(
        ClockId::Machine(protos::pbzero::ClockSnapshot::Clock::REALTIME));
    context_.sorter = std::make_unique<TraceSorter>(
        &context_, TraceSorter::SortingMode::kDefault);
  }

 protected:
  TraceBlobView MakeChunk(const std::string& data) {
    auto blob = TraceBlob::Allocate(data.size());
    std::memcpy(blob.mutable_data(), data.data(), data.size());
    return TraceBlobView(std::move(blob));
  }

  TraceProcessorContext context_;
  std::unique_ptr<ClockSynchronizer> primary_sync_;
};

// Regression test: service names parsed from "DUMP OF SERVICE ..." headers
// come from transient chunk/line buffers that are freed before subsequent
// lines in that service arrive.
TEST_F(AndroidDumpstateReaderTest, AlarmServiceAcrossSeparateChunks) {
  AndroidDumpstateReader reader(&context_);

  ASSERT_TRUE(
      reader
          .Parse(MakeChunk("------ DUMPSYS (/system/bin/dumpsys) ------\n"
                           "DUMP OF SERVICE alarm:\n"))
          .ok());
  // Chunk 2 replaces ChunkedLineReader's leftover buffer_, releasing the last
  // TraceBlob reference to chunk 1.
  ASSERT_TRUE(reader.Parse(MakeChunk("  unrelated line\n")).ok());
  // Chunk 3 now runs after chunk 1's backing TraceBlob has been freed; checking
  // whether we are in the "alarm" service must not read freed memory.
  ASSERT_TRUE(
      reader
          .Parse(MakeChunk("  nowRTC=1629844744041=2021-08-24 23:39:04.041 "
                           "nowELAPSED=403532\n"))
          .ok());
  ASSERT_TRUE(reader.OnPushDataToSorter().ok());

  ASSERT_TRUE(context_.clock_tracker->timezone_offset().has_value());
  EXPECT_EQ(*context_.clock_tracker->timezone_offset(),
            3600LL * 1000 * 1000 * 1000);
  EXPECT_EQ(context_.storage->android_dumpstate_table().row_count(), 3u);
}

TEST_F(AndroidDumpstateReaderTest, ServiceResetAfterDumpsysDurationMarker) {
  AndroidDumpstateReader reader(&context_);

  ASSERT_TRUE(
      reader
          .Parse(MakeChunk("------ DUMPSYS (/system/bin/dumpsys) ------\n"
                           "DUMP OF SERVICE alarm:\n"))
          .ok());
  ASSERT_TRUE(reader
                  .Parse(MakeChunk(
                      "--------- 0.123s was the duration of dumpsys alarm\n"
                      "  nowRTC=1629844744041=2021-08-24 23:39:04.041 "
                      "nowELAPSED=403532\n"))
                  .ok());
  ASSERT_TRUE(reader.OnPushDataToSorter().ok());

  EXPECT_FALSE(context_.clock_tracker->timezone_offset().has_value());
}

}  // namespace
}  // namespace perfetto::trace_processor
