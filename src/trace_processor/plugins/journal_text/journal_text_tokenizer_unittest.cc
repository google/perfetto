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

#include "src/trace_processor/plugins/journal_text/journal_text_tokenizer.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "perfetto/base/time.h"
#include "perfetto/trace_processor/trace_blob.h"
#include "perfetto/trace_processor/trace_blob_view.h"
#include "protos/perfetto/common/builtin_clock.pbzero.h"
#include "protos/perfetto/trace/clock_snapshot.pbzero.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/clock_tracker.h"
#include "src/trace_processor/importers/common/global_metadata_tracker.h"
#include "src/trace_processor/importers/common/global_stats_tracker.h"
#include "src/trace_processor/importers/common/import_logs_tracker.h"
#include "src/trace_processor/importers/common/machine_tracker.h"
#include "src/trace_processor/importers/common/metadata_tracker.h"
#include "src/trace_processor/importers/common/stats_tracker.h"
#include "src/trace_processor/importers/common/yearless_time.h"
#include "src/trace_processor/sorter/trace_sorter.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/log_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/types/trace_processor_context_ptr.h"
#include "src/trace_processor/util/clock_synchronizer.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::journal_text {
namespace {

// Runs the tokenizer over `chunks` and returns the messages it wrote.
class TokenizerRun {
 public:
  explicit TokenizerRun(const std::vector<std::string>& chunks) {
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
    context_.args_tracker =
        std::make_unique<ArgsTracker>(context_.storage.get());
    context_.import_logs_tracker.reset(
        new ImportLogsTracker(&context_, TraceId(1)));
    context_.trace_time_state = std::make_unique<TraceTimeState>(
        ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_BOOTTIME));
    sync_ = std::make_unique<ClockSynchronizer>(
        context_.trace_time_state.get(),
        std::make_unique<ClockSynchronizerListenerImpl>(&context_));
    context_.clock_tracker = std::make_unique<ClockTracker>(
        &context_, sync_.get(), /*is_primary=*/true);
    context_.clock_tracker->SetGlobalClock(
        ClockId::Machine(protos::pbzero::ClockSnapshot::Clock::REALTIME));
    // What the plugin's kRealtime clock policy sets up in a real import.
    context_.clock_tracker->SetTraceDefaultClock(
        ClockId::Machine(protos::pbzero::ClockSnapshot::Clock::REALTIME));
    context_.sorter = std::make_unique<TraceSorter>(
        &context_, TraceSorter::SortingMode::kDefault);

    // A fixed reference: the test doesn't depend on the device's clock.
    JournalTextTokenizer tokenizer(
        &context_, YearlessTimeResolver(base::MkTime(2026, 12, 31, 0, 0, 0)));
    for (const std::string& c : chunks) {
      EXPECT_TRUE(
          tokenizer
              .Parse(TraceBlobView(TraceBlob::CopyFrom(c.data(), c.size())))
              .ok());
    }
    EXPECT_TRUE(tokenizer.OnPushDataToSorter().ok());
    context_.sorter->ExtractEventsForced();
  }

  std::vector<std::string> messages() const {
    std::vector<std::string> out;
    const auto& logs = context_.storage->log_table();
    for (uint32_t i = 0; i < logs.row_count(); ++i)
      out.emplace_back(
          context_.storage->GetString(logs[i].msg()).ToStdString());
    return out;
  }

  int64_t parse_failures() {
    return context_.stats_tracker->GetStats(stats::journal_text_parse_failure);
  }

 private:
  TraceProcessorContext context_;
  std::unique_ptr<ClockSynchronizer> sync_;
};

// The rest is covered by the diff tests in parser/journal_text; they can't cut
// a line between two Parse() calls.
TEST(JournalTextTokenizerTest, AnySplitCrlfAndNoFinalNewline) {
  const std::string input =
      "Sep 08 12:00:00.000000 host kernel: a\r\n"
      "Sep 08 12:00:01.000000 host kernel: b";
  for (size_t cut = 0; cut <= input.size(); ++cut) {
    TokenizerRun run({input.substr(0, cut), input.substr(cut)});
    EXPECT_THAT(run.messages(), ::testing::ElementsAre("a", "b"))
        << "split at " << cut;
    EXPECT_EQ(run.parse_failures(), 0);
  }
}

}  // namespace
}  // namespace perfetto::trace_processor::journal_text
