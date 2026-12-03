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

bool Sniff(const std::string& s) {
  return IsJournalTextTrace(reinterpret_cast<const uint8_t*>(s.data()),
                            s.size());
}

TEST(JournalTextHeaderTest, ShortPrecise) {
  auto h = ParseJournalTextHeader(
      "Sep 08 12:54:45.601910 myhost "
      "sshd[1441]: INFO: Collecting logs");
  ASSERT_TRUE(h.has_value());
  EXPECT_EQ(h->month, 9);
  EXPECT_EQ(h->day, 8);
  EXPECT_EQ(h->hour, 12);
  EXPECT_EQ(h->minute, 54);
  EXPECT_EQ(h->second, 45);
  EXPECT_EQ(h->nanos, 601910000);
  EXPECT_EQ(h->hostname, "myhost");
  EXPECT_EQ(h->tag, "sshd");
  EXPECT_EQ(h->pid, 1441u);
  EXPECT_EQ(h->message, "INFO: Collecting logs");
}

TEST(JournalTextHeaderTest, ShortNoFractionNoPid) {
  auto h = ParseJournalTextHeader("Jul 01 15:11:45 myhost kernel: Booting");
  ASSERT_TRUE(h.has_value());
  EXPECT_EQ(h->day, 1);
  EXPECT_EQ(h->nanos, 0);
  EXPECT_EQ(h->tag, "kernel");
  EXPECT_FALSE(h->pid.has_value());
  EXPECT_EQ(h->message, "Booting");
}

TEST(JournalTextHeaderTest, OverlongPidStaysInTag) {
  auto h = ParseJournalTextHeader("Jul 01 15:11:45 myhost t[9999999999]: m");
  ASSERT_TRUE(h.has_value());
  EXPECT_EQ(h->tag, "t[9999999999]");
  EXPECT_FALSE(h->pid.has_value());
}

TEST(JournalTextHeaderTest, MessageWithColonsAndEmptyMessage) {
  auto h = ParseJournalTextHeader(
      "Sep 08 12:54:45.1 host mydaemon[2836]: W0908 Utils.cpp:38] x: "
      "y");
  ASSERT_TRUE(h.has_value());
  EXPECT_EQ(h->tag, "mydaemon");
  EXPECT_EQ(h->message, "W0908 Utils.cpp:38] x: y");

  auto empty = ParseJournalTextHeader("Sep 08 12:54:45.1 host tag[1]:");
  ASSERT_TRUE(empty.has_value());
  EXPECT_EQ(empty->tag, "tag");
  EXPECT_EQ(empty->message, "");
}

TEST(JournalTextHeaderTest, RejectsNonHeaders) {
  EXPECT_FALSE(ParseJournalTextHeader("Domain:[audio]").has_value());
  EXPECT_FALSE(ParseJournalTextHeader("EGL_KHR_image").has_value());
  EXPECT_FALSE(
      ParseJournalTextHeader("06-24 23:10:00.123  1 1 D tag: m").has_value());
  EXPECT_FALSE(ParseJournalTextHeader("Foo 08 12:54:45 host t: m").has_value());
  EXPECT_FALSE(ParseJournalTextHeader("Sep 08 25:54:45 host t: m").has_value());
  EXPECT_FALSE(
      ParseJournalTextHeader("Sep 08 12:54:45 host no colon").has_value());
  // Classic syslog's space-padded day and journalctl's ISO forms.
  EXPECT_FALSE(ParseJournalTextHeader("Jul  1 15:11:45 host t: m").has_value());
  EXPECT_FALSE(
      ParseJournalTextHeader("2026-09-08T12:54:45Z host t: m").has_value());
}

TEST(JournalTextSniffTest, Detects) {
  EXPECT_TRUE(
      Sniff("Sep 08 18:48:08.568259 myhost cron[860]: "
            "ERR:pid=860\nSep 08 ..."));
  EXPECT_TRUE(Sniff("-- Journal begins at Mon 2026-09-07 17:36:10 CEST. --\n"));
  // Cut off before the tag's colon, as a 128-byte sniff of a long line is.
  EXPECT_TRUE(Sniff("Sep 08 18:48:08.568259 myhost some_daemon"));
  EXPECT_FALSE(Sniff("06-24 23:10:00.123  1 1 D tag: message\n"));
  EXPECT_FALSE(Sniff("# tracer: nop\n"));
  EXPECT_FALSE(Sniff("Timestamp,Thermal zone: cpu\n"));
}

TEST(JournalTextPriorityTest, Markers) {
  EXPECT_EQ(InferPriority("[E/mytag] failed"), 3u);
  EXPECT_EQ(InferPriority("[V/x] y"), 7u);
  EXPECT_EQ(InferPriority("W20260908 18:37:08.682724  3197 Utils.cpp:38] m"),
            4u);
  EXPECT_EQ(InferPriority("E0908 18:37:08.682724 m"), 3u);
  EXPECT_EQ(InferPriority("ERR:RPMB init wakelock failed"), 3u);
  EXPECT_EQ(InferPriority("WARNING: low"), 4u);
  EXPECT_EQ(InferPriority("DBG:mydaemon: Checking"), 7u);
  EXPECT_EQ(InferPriority("INFO: Starting"), 6u);
  EXPECT_EQ(InferPriority("Contacted time server"), 6u);
  EXPECT_EQ(InferPriority("Event: something"), 6u);
}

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

    // A fixed reference, not the wall clock: test devices can boot near 1970.
    JournalTextTokenizer tokenizer(&context_,
                                   base::MkTime(2025, 9, 8, 0, 0, 0));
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

TEST(JournalTextTokenizerTest, CountsUnparsableLines) {
  TokenizerRun run(
      {"Sep 08 12:00:00.000000 host kernel: a\n"
       "not a journal line\n"
       "Sep 08 12:00:01.000000 host kernel: b\n"});
  EXPECT_THAT(run.messages(), ::testing::ElementsAre("a", "b"));
  EXPECT_EQ(run.parse_failures(), 1);
}

}  // namespace
}  // namespace perfetto::trace_processor::journal_text
