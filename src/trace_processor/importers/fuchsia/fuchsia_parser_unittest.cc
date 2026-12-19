/*
 * Copyright (C) 2022 The Android Open Source Project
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

#include "perfetto/base/status.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/endian.h"
#include "perfetto/ext/base/string_view.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "perfetto/trace_processor/trace_blob.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/args_translation_table.h"
#include "src/trace_processor/importers/common/chunked_trace_reader.h"
#include "src/trace_processor/importers/common/clock_tracker.h"
#include "src/trace_processor/importers/common/cpu_tracker.h"
#include "src/trace_processor/importers/common/event_tracker.h"
#include "src/trace_processor/importers/common/flow_tracker.h"
#include "src/trace_processor/importers/common/global_metadata_tracker.h"
#include "src/trace_processor/importers/common/global_stats_tracker.h"
#include "src/trace_processor/importers/common/import_logs_tracker.h"
#include "src/trace_processor/importers/common/machine_tracker.h"
#include "src/trace_processor/importers/common/metadata_tracker.h"
#include "src/trace_processor/importers/common/process_track_translation_table.h"
#include "src/trace_processor/importers/common/process_tracker.h"
#include "src/trace_processor/importers/common/slice_tracker.h"
#include "src/trace_processor/importers/common/slice_translation_table.h"
#include "src/trace_processor/importers/common/stack_profile_tracker.h"
#include "src/trace_processor/importers/common/stats_tracker.h"
#include "src/trace_processor/importers/common/trace_file_tracker.h"
#include "src/trace_processor/importers/common/track_tracker.h"
#include "src/trace_processor/importers/ftrace/ftrace_sched_event_tracker.h"
#include "src/trace_processor/importers/fuchsia/fuchsia_trace_parser.h"
#include "src/trace_processor/importers/fuchsia/fuchsia_trace_tokenizer.h"
#include "src/trace_processor/importers/proto/additional_modules.h"
#include "src/trace_processor/importers/proto/proto_importer_module.h"
#include "src/trace_processor/importers/proto/proto_trace_parser_impl.h"
#include "src/trace_processor/sorter/trace_sorter.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/flow_tables_py.h"
#include "src/trace_processor/tables/metadata_tables_py.h"
#include "src/trace_processor/types/variadic.h"
#include "src/trace_processor/util/descriptors.h"
#include "test/gtest_and_gmock.h"

#include "protos/perfetto/common/builtin_clock.pbzero.h"
#include "protos/perfetto/trace/trace.pbzero.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"
#include "protos/perfetto/trace/track_event/thread_descriptor.pbzero.h"
#include "protos/perfetto/trace/track_event/track_descriptor.pbzero.h"
#include "protos/perfetto/trace/track_event/track_event.pbzero.h"

namespace perfetto::trace_processor {
namespace {

using ::testing::_;
using ::testing::Args;
using ::testing::AtLeast;
using ::testing::DoAll;
using ::testing::ElementsAreArray;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::IgnoreResult;
using ::testing::InSequence;
using ::testing::InvokeArgument;
using ::testing::NiceMock;
using ::testing::Pointwise;
using ::testing::Return;
using ::testing::ReturnRef;
using ::testing::UnorderedElementsAreArray;

class MockSchedEventTracker : public FtraceSchedEventTracker {
 public:
  explicit MockSchedEventTracker(TraceProcessorContext* context)
      : FtraceSchedEventTracker(context) {}

  MOCK_METHOD(void,
              PushSchedSwitch,
              (uint32_t cpu,
               int64_t timestamp,
               int64_t prev_pid,
               base::StringView prev_comm,
               int32_t prev_prio,
               int64_t prev_state,
               int64_t next_pid,
               base::StringView next_comm,
               int32_t next_prio),
              (override));
};

class MockProcessTracker : public ProcessTracker {
 public:
  explicit MockProcessTracker(TraceProcessorContext* context)
      : ProcessTracker(context) {}

  MOCK_METHOD(void,
              UpdateThreadName,
              (UniqueTid utid,
               StringId thread_name_id,
               ThreadNamePriority priority),
              (override));
  MOCK_METHOD(UniqueTid, UpdateThread, (int64_t tid, int64_t tgid), (override));

  MOCK_METHOD(UniquePid, GetOrCreateProcess, (int64_t pid), (override));
  MOCK_METHOD(void,
              UpdateProcessName,
              (UniquePid upid,
               StringId process_name_id,
               ProcessNamePriority priority),
              (override));
};
class MockEventTracker : public EventTracker {
 public:
  explicit MockEventTracker(TraceProcessorContext* context)
      : EventTracker(context) {}
  ~MockEventTracker() override = default;

  MOCK_METHOD(void,
              PushSchedSwitch,
              (uint32_t cpu,
               int64_t timestamp,
               uint32_t prev_pid,
               base::StringView prev_comm,
               int32_t prev_prio,
               int64_t prev_state,
               uint32_t next_pid,
               base::StringView next_comm,
               int32_t next_prio));

  MOCK_METHOD(std::optional<CounterId>,
              PushCounter,
              (int64_t timestamp, double value, TrackId track_id),
              (override));
};

class FuchsiaTraceParserTest : public ::testing::Test {
 public:
  FuchsiaTraceParserTest() {
    context_.storage = std::make_unique<TraceStorage>();
    storage_ = context_.storage.get();
    context_.machine_tracker =
        std::make_unique<MachineTracker>(&context_, kDefaultMachineId);
    context_.track_tracker = std::make_unique<TrackTracker>(&context_);
    context_.args_tracker =
        std::make_unique<ArgsTracker>(context_.storage.get());
    context_.global_metadata_tracker =
        std::make_unique<GlobalMetadataTracker>(context_.storage.get());
    context_.global_stats_tracker =
        std::make_unique<GlobalStatsTracker>(context_.storage.get());
    context_.trace_state =
        TraceProcessorContextPtr<TraceProcessorContext::TraceState>::MakeRoot(
            TraceProcessorContext::TraceState{TraceId(0)});
    context_.import_logs_tracker =
        std::make_unique<ImportLogsTracker>(&context_, TraceId(1));
    context_.stack_profile_tracker.reset(new StackProfileTracker(&context_));
    context_.args_translation_table.reset(new ArgsTranslationTable(storage_));
    context_.metadata_tracker = std::make_unique<MetadataTracker>(&context_);
    context_.cpu_tracker = std::make_unique<CpuTracker>(&context_);
    event_ = new MockEventTracker(&context_);
    context_.event_tracker.reset(event_);
    sched_ = new MockSchedEventTracker(&context_);
    context_.ftrace_sched_tracker.reset(sched_);
    process_ = new NiceMock<MockProcessTracker>(&context_);
    context_.process_tracker.reset(process_);
    context_.process_track_translation_table.reset(
        new ProcessTrackTranslationTable(storage_));
    context_.slice_tracker = std::make_unique<SliceTracker>(&context_);
    context_.slice_translation_table =
        std::make_unique<SliceTranslationTable>(storage_);
    context_.trace_time_state = std::make_unique<TraceTimeState>(
        ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_BOOTTIME));
    primary_sync_ = std::make_unique<ClockSynchronizer>(
        context_.trace_time_state.get(),
        std::make_unique<ClockSynchronizerListenerImpl>(&context_));
    context_.clock_tracker = std::make_unique<ClockTracker>(
        &context_, primary_sync_.get(), /*is_primary=*/true);
    clock_ = context_.clock_tracker.get();
    // ForwardingTraceParser normally sets the file's default clock; the
    // tokenizer converts its events through it
    // (ConvertDefaultClockToTraceTime).
    clock_->SetTraceDefaultClock(
        ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_BOOTTIME));
    context_.stats_tracker = std::make_unique<StatsTracker>(&context_);
    context_.flow_tracker = std::make_unique<FlowTracker>(&context_);
    context_.sorter = std::make_unique<TraceSorter>(
        &context_, TraceSorter::SortingMode::kFullSort);
    context_.descriptor_pool_ = std::make_unique<DescriptorPool>();
    context_.register_additional_proto_modules = &RegisterAdditionalModules;
    tokenizer_ = std::make_unique<FuchsiaTraceTokenizer>(&context_);
  }

  void push_word(uint64_t word) {
    trace_bytes_.push_back(base::HostToLE(word));
  }

  void ResetTraceBuffers() {
    trace_bytes_.clear();
    // Write the FXT Magic Bytes
    push_word(0x0016547846040010);
  }

  void SetUp() override { ResetTraceBuffers(); }

  base::Status Tokenize() {
    const size_t num_bytes = trace_bytes_.size() * sizeof(uint64_t);
    std::unique_ptr<uint8_t[]> raw_trace(new uint8_t[num_bytes]);
    memcpy(raw_trace.get(), trace_bytes_.data(), num_bytes);

    auto status = tokenizer_->Parse(TraceBlobView(
        TraceBlob::TakeOwnership(std::move(raw_trace), num_bytes)));

    ResetTraceBuffers();
    return status;
  }

 protected:
  std::vector<uint64_t> trace_bytes_;

  TraceProcessorContext context_;
  std::unique_ptr<ClockSynchronizer> primary_sync_;
  MockEventTracker* event_;
  MockSchedEventTracker* sched_;
  MockProcessTracker* process_;
  ClockTracker* clock_;
  TraceStorage* storage_;
  std::unique_ptr<FuchsiaTraceTokenizer> tokenizer_;
};

TEST_F(FuchsiaTraceParserTest, CorruptedFxt) {
  // Invalid record of size 0
  push_word(0x0016547846040000);
  EXPECT_FALSE(Tokenize().ok());
}

TEST_F(FuchsiaTraceParserTest, InlineInstantEvent) {
  // Inline name of 8 bytes
  uint64_t name_ref = uint64_t{0x8008} << 48;
  // Inline category of 8 bytes
  uint64_t category_ref = uint64_t{0x8008} << 32;
  // Inline threadref
  uint64_t threadref = uint64_t{0};
  // Instant Event
  uint64_t event_type = 0 << 16;
  uint64_t size = 6 << 4;
  uint64_t record_type = 4;

  auto header =
      name_ref | category_ref | threadref | event_type | size | record_type;
  push_word(header);
  // Timestamp
  push_word(0x5555555555555555);
  // Pid + tid
  push_word(0xBBBBBBBBBBBBBBBB);
  push_word(0xCCCCCCCCCCCCCCCC);
  // Inline Category
  push_word(0xDDDDDDDDDDDDDDDD);
  // Inline Name
  push_word(0xEEEEEEEEEEEEEEEE);
  EXPECT_TRUE(Tokenize().ok());

  EXPECT_EQ(
      context_.stats_tracker->GetStats(stats::fuchsia_non_numeric_counters), 0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_timestamp_overflow),
            0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_record_read_error),
            0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_invalid_event), 0);
  EXPECT_EQ(
      context_.stats_tracker->GetStats(stats::fuchsia_invalid_event_arg_type),
      0);
  EXPECT_EQ(
      context_.stats_tracker->GetStats(stats::fuchsia_invalid_event_arg_name),
      0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_invalid_string_ref),
            0);
}

TEST_F(FuchsiaTraceParserTest, BooleanArguments) {
  // Inline name of 8 bytes
  uint64_t name_ref = uint64_t{0x8008} << 48;
  // Inline category of 8 bytes
  uint64_t category_ref = uint64_t{0x8008} << 32;
  // Inline threadref
  uint64_t threadref = uint64_t{0};
  // 2 arguments
  uint64_t argument_count = uint64_t{2} << 20;
  // Instant Event
  uint64_t event_type = 0 << 16;
  uint64_t size = 10 << 4;
  uint64_t record_type = 4;

  auto header = name_ref | category_ref | threadref | event_type |
                argument_count | size | record_type;
  push_word(header);
  // Timestamp
  push_word(0x5555555555555555);
  // Pid + tid
  push_word(0xBBBBBBBBBBBBBBBB);
  push_word(0xCCCCCCCCCCCCCCCC);
  // Inline Category
  push_word(0xDDDDDDDDDDDDDDDD);
  // Inline Name
  push_word(0xEEEEEEEEEEEEEEEE);
  // Boolean argument true
  push_word(0x0000'0001'8008'0029);
  // 8 byte arg name stream
  push_word(0x0000'0000'0000'0000);
  // Boolean argument false
  push_word(0x0000'0000'8008'002A);
  // 8 byte arg name stream
  push_word(0x0000'0000'0000'0000);
  EXPECT_TRUE(Tokenize().ok());

  EXPECT_EQ(
      context_.stats_tracker->GetStats(stats::fuchsia_non_numeric_counters), 0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_timestamp_overflow),
            0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_record_read_error),
            0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_invalid_event), 0);
  EXPECT_EQ(
      context_.stats_tracker->GetStats(stats::fuchsia_invalid_event_arg_type),
      0);
  EXPECT_EQ(
      context_.stats_tracker->GetStats(stats::fuchsia_invalid_event_arg_name),
      0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_invalid_string_ref),
            0);
}

TEST_F(FuchsiaTraceParserTest, FxtWithProtos) {
  // Serialize some protos to bytes
  protozero::HeapBuffered<protos::pbzero::Trace> protos;
  {
    auto* packet = protos->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(1000);
    thread_desc->set_reference_thread_time_us(2000);
  }
  {
    auto* packet = protos->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);   // absolute: 1010.
    event->set_thread_time_delta_us(5);  // absolute: 2005.
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('B');
  }
  {
    auto* packet = protos->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);   // absolute: 1020.
    event->set_thread_time_delta_us(5);  // absolute: 2010.
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('E');
  }
  {
    auto* packet = protos->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_absolute_us(1005);
    event->set_thread_time_absolute_us(2003);
    event->add_category_iids(2);
    event->add_category_iids(3);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(2);
    legacy_event->set_phase('X');
    legacy_event->set_duration_us(23);         // absolute end: 1028.
    legacy_event->set_thread_duration_us(12);  // absolute end: 2015.
  }

  protos->Finalize();
  std::vector<uint8_t> perfetto_bytes = protos.SerializeAsArray();

  // Set up an FXT Perfetto Blob Header
  uint64_t blob_type_perfetto = uint64_t{3} << 48;
  uint64_t unpadded_blob_size_bytes = uint64_t{perfetto_bytes.size()} << 32;
  uint64_t blob_name_ref = uint64_t{0x8008} << 16;
  uint64_t size_words = ((perfetto_bytes.size() + 7) / 8 + 2) << 4;
  uint64_t record_type = 5;

  uint64_t header = blob_type_perfetto | unpadded_blob_size_bytes |
                    blob_name_ref | size_words | record_type;

  // Pad the blob to a multiple of 8 bytes.
  while (perfetto_bytes.size() % 8) {
    perfetto_bytes.push_back(0);
  }

  push_word(header);
  // Inline Name Ref
  push_word(0xBBBBBBBBBBBBBBBB);
  trace_bytes_.insert(trace_bytes_.end(),
                      reinterpret_cast<uint64_t*>(perfetto_bytes.data()),
                      reinterpret_cast<uint64_t*>(perfetto_bytes.data() +
                                                  perfetto_bytes.size()));
  EXPECT_CALL(*process_, UpdateThread(16, 15)).WillRepeatedly(Return(1u));

  tables::ThreadTable::Row row(16);
  row.upid = 1u;
  storage_->mutable_thread_table()->Insert(row);

  StringId unknown_cat = storage_->InternString("unknown(1)");
  ASSERT_NE(storage_, nullptr);

  constexpr TrackId track{1u};
  constexpr TrackId thread_time_track{0u};

  InSequence in_sequence;  // Below slices should be sorted by timestamp.
  // Only the begin thread time can be imported into the counter table.
  EXPECT_CALL(*event_, PushCounter(1005000, testing::DoubleEq(2003000),
                                   thread_time_track));
  EXPECT_CALL(*event_, PushCounter(1010000, testing::DoubleEq(2005000),
                                   thread_time_track));
  EXPECT_CALL(*event_, PushCounter(1020000, testing::DoubleEq(2010000),
                                   thread_time_track));

  auto status = Tokenize();
  EXPECT_TRUE(status.ok());
  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(storage_->slice_table().row_count(), 2u);
  auto rr_0 = storage_->slice_table()[SliceId(0u)];
  EXPECT_EQ(rr_0.ts(), 1005000);
  EXPECT_EQ(rr_0.track_id(), track);

  auto rr_1 = storage_->slice_table()[SliceId(1u)];
  EXPECT_EQ(rr_1.ts(), 1010000);
  EXPECT_EQ(rr_1.track_id(), track);
  EXPECT_EQ(rr_1.dur(), 10000);
  EXPECT_EQ(rr_1.category(), unknown_cat);
}

TEST_F(FuchsiaTraceParserTest, SchedulerEvents) {
  uint64_t thread1_tid = 0x1AAA'AAAA'AAAA'AAAA;
  uint64_t thread2_tid = 0x2CCC'CCCC'CCCC'CCCC;

  // We'll emit a wake up for thread 1, a switch to thread 2, and a switch back
  // to thread 1 and expect to see that the process tracker was properly updated

  uint64_t wakeup_record_type = uint64_t{2} << 60;
  uint64_t context_switch_record_type = uint64_t{1} << 60;
  uint64_t cpu = 1 << 20;
  uint64_t record_type = 8;

  uint64_t wakeup_size = uint64_t{3} << 4;
  uint64_t context_switch_size = uint64_t{4} << 4;

  uint64_t wakeup_header = wakeup_record_type | cpu | record_type | wakeup_size;
  push_word(wakeup_header);
  // Timestamp
  push_word(0x1);
  // wakeup tid
  push_word(thread1_tid);

  uint64_t context_switch_header =
      context_switch_record_type | cpu | record_type | context_switch_size;
  push_word(context_switch_header);
  // Timestamp
  push_word(0x2);
  // outgoing tid
  push_word(thread1_tid);
  // incoming tid
  push_word(thread2_tid);

  push_word(context_switch_header);
  // Timestamp
  push_word(0x3);
  // outgoing tid
  push_word(thread2_tid);
  // incoming tid
  push_word(thread1_tid);

  // We should get:
  // - A thread1 update call on wake up
  // - thread1 & thread2 update calls on the first context switch
  // - thread2 & thread1 update cals on the second context switch
  EXPECT_CALL(*process_, UpdateThread(static_cast<uint32_t>(thread1_tid), _))
      .Times(3);
  EXPECT_CALL(*process_, UpdateThread(static_cast<uint32_t>(thread2_tid), _))
      .Times(2);

  EXPECT_TRUE(Tokenize().ok());

  EXPECT_EQ(
      context_.stats_tracker->GetStats(stats::fuchsia_non_numeric_counters), 0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_timestamp_overflow),
            0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_record_read_error),
            0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_invalid_event), 0);
  EXPECT_EQ(
      context_.stats_tracker->GetStats(stats::fuchsia_invalid_event_arg_type),
      0);
  EXPECT_EQ(
      context_.stats_tracker->GetStats(stats::fuchsia_invalid_event_arg_name),
      0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_invalid_string_ref),
            0);

  context_.sorter->ExtractEventsForced();
}

TEST_F(FuchsiaTraceParserTest, SchedulerEventsWithWaker) {
  uint64_t thread1_tid = 0x1AAA'AAAA'AAAA'AAAA;
  uint64_t thread2_tid = 0x2CCC'CCCC'CCCC'CCCC;

  uint64_t wakeup_record_type = uint64_t{2} << 60;
  uint64_t cpu = 1 << 20;
  uint64_t record_type = 8;
  uint64_t argument_count = uint64_t{1} << 16;
  uint64_t wakeup_size = uint64_t{6} << 4;

  uint64_t wakeup_header =
      wakeup_record_type | cpu | argument_count | record_type | wakeup_size;
  push_word(wakeup_header);
  // Timestamp
  push_word(0x1);
  // wakeup tid
  push_word(thread1_tid);

  // Waker argument
  uint64_t arg_type = uint64_t{8};  // kKoid
  uint64_t arg_size_words = uint64_t{3} << 4;
  uint64_t inline_string = uint64_t{1} << 15;
  uint64_t string_len = uint64_t{5};
  uint64_t arg_name_ref = (inline_string | string_len) << 16;
  uint64_t arg_header = arg_type | arg_size_words | arg_name_ref;
  push_word(arg_header);
  // string "waker\0\0\0"
  push_word(0x00000072656b6177);
  // koid value
  push_word(thread2_tid);

  EXPECT_CALL(*process_, UpdateThread(static_cast<uint32_t>(thread1_tid), _))
      .WillRepeatedly(testing::Return(0));

  EXPECT_TRUE(Tokenize().ok());

  EXPECT_EQ(
      context_.stats_tracker->GetStats(stats::fuchsia_non_numeric_counters), 0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_timestamp_overflow),
            0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_record_read_error),
            0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_invalid_event), 0);
  EXPECT_EQ(
      context_.stats_tracker->GetStats(stats::fuchsia_invalid_event_arg_type),
      0);
  EXPECT_EQ(
      context_.stats_tracker->GetStats(stats::fuchsia_invalid_event_arg_name),
      0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_invalid_string_ref),
            0);

  context_.sorter->ExtractEventsForced();

  // Verify waker_utid is recorded properly
  const auto& table = storage_->thread_state_table();
  bool found_waker = false;
  auto expected_waker_utid = context_.process_tracker->GetOrCreateThread(
      static_cast<uint32_t>(thread2_tid));

  for (auto it = table.IterateRows(); it; ++it) {
    if (it.waker_utid().has_value() &&
        it.waker_utid().value() == expected_waker_utid) {
      found_waker = true;
    }
  }
  EXPECT_TRUE(found_waker);
}

TEST_F(FuchsiaTraceParserTest, SchedulerEventsWithWakerId) {
  uint64_t thread1_tid = 0x1AAA'AAAA'AAAA'AAAA;
  uint64_t thread2_tid = 0x2CCC'CCCC'CCCC'CCCC;

  uint64_t context_switch_record_type = uint64_t{1} << 60;
  uint64_t wakeup_record_type = uint64_t{2} << 60;
  uint64_t cpu = 1 << 20;
  uint64_t record_type = 8;
  uint64_t context_switch_size = uint64_t{4} << 4;

  // 1. Context switch to thread 2 (so it gets a state row)
  uint64_t context_switch_header =
      context_switch_record_type | cpu | record_type | context_switch_size;
  push_word(context_switch_header);
  // Timestamp
  push_word(0x1);
  // outgoing tid
  push_word(thread1_tid);
  // incoming tid
  push_word(thread2_tid);

  // 2. Wakeup thread 1 by thread 2
  uint64_t argument_count = uint64_t{1} << 16;
  uint64_t wakeup_size = uint64_t{6} << 4;
  uint64_t wakeup_header =
      wakeup_record_type | cpu | argument_count | record_type | wakeup_size;
  push_word(wakeup_header);
  // Timestamp
  push_word(0x2);
  // wakeup tid
  push_word(thread1_tid);

  // Waker argument
  uint64_t arg_type = uint64_t{8};  // kKoid
  uint64_t arg_size_words = uint64_t{3} << 4;
  uint64_t inline_string = uint64_t{1} << 15;
  uint64_t string_len = uint64_t{5};
  uint64_t arg_name_ref = (inline_string | string_len) << 16;
  uint64_t arg_header = arg_type | arg_size_words | arg_name_ref;
  push_word(arg_header);
  // string "waker\0\0\0"
  push_word(0x00000072656b6177);
  // koid value
  push_word(thread2_tid);

  EXPECT_CALL(*process_, UpdateThread(static_cast<uint32_t>(thread1_tid), _))
      .WillRepeatedly(testing::Return(1));
  EXPECT_CALL(*process_, UpdateThread(static_cast<uint32_t>(thread2_tid), _))
      .WillRepeatedly(testing::Return(2));

  EXPECT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();

  // Verify waker_utid and waker_id are recorded properly
  const auto& table = storage_->thread_state_table();
  bool found_waker = false;

  auto expected_waker_utid = context_.process_tracker->GetOrCreateThread(
      static_cast<uint32_t>(thread2_tid));

  for (auto it = table.IterateRows(); it; ++it) {
    if (it.waker_utid().has_value() &&
        it.waker_utid().value() == expected_waker_utid) {
      found_waker = true;
      ASSERT_TRUE(it.waker_id().has_value());
      EXPECT_EQ(it.waker_id().value().value, 1u);
    }
  }
  EXPECT_TRUE(found_waker);
}

TEST_F(FuchsiaTraceParserTest, LegacySchedulerEvents) {
  uint64_t thread1_pid = 0x1AAA'AAAA'AAAA'AAAA;
  uint64_t thread1_tid = 0x1BBB'BBBB'BBBB'BBBB;
  uint64_t thread2_pid = 0x2CCC'CCCC'CCCC'CCCC;
  uint64_t thread2_tid = 0x2DDD'DDDD'DDDD'DDDD;

  // We'll emit a wake up for thread 1, a switch to thread 2, and a switch back
  // to thread 1 and expect to see that the process tracker was properly updated

  uint64_t context_switch_size = uint64_t{6} << 4;
  uint64_t cpu = 1 << 16;
  uint64_t record_type = 8;
  uint64_t outoing_state = 2 << 24;
  uint64_t outoing_thread = 0;   // Inline thread-ref
  uint64_t incoming_thread = 0;  // Inline thread-ref
  uint64_t outgoing_prio = uint64_t{1} << 44;
  uint64_t incoming_prio = uint64_t{1} << 52;
  uint64_t outgoing_idle_prio = uint64_t{0} << 44;

  uint64_t context_switch_header =
      record_type | context_switch_size | cpu | outoing_state | outoing_thread |
      incoming_thread | outgoing_prio | incoming_prio;
  uint64_t wakeup_header = record_type | context_switch_size | cpu |
                           outoing_state | outoing_thread | incoming_thread |
                           outgoing_idle_prio | incoming_prio;

  push_word(wakeup_header);
  // Timestamp
  push_word(0x1);
  // outgoing pid+tid
  push_word(0);  // Idle thread
  push_word(0);  // Idle thread
  // incoming pid+tid
  push_word(thread1_pid);
  push_word(thread1_tid);

  push_word(context_switch_header);
  // Timestamp
  push_word(0x2);
  // outgoing pid+tid
  push_word(thread1_pid);
  push_word(thread1_tid);
  // incoming pid+tid
  push_word(thread2_pid);
  push_word(thread2_tid);

  push_word(context_switch_header);
  // Timestamp
  push_word(0x3);
  // outgoing pid+tid
  push_word(thread2_pid);
  push_word(thread2_tid);
  // incoming pid+tid
  push_word(thread1_pid);
  push_word(thread1_tid);

  // We should get:
  // - A thread1 update call on wake up
  // - thread1 & thread2 update calls on the first context switch
  // - thread2 & thread1 update cals on the second context switch
  EXPECT_CALL(*process_, UpdateThread(static_cast<uint32_t>(thread1_tid), _))
      .Times(3);
  EXPECT_CALL(*process_, UpdateThread(static_cast<uint32_t>(thread2_tid), _))
      .Times(2);

  EXPECT_TRUE(Tokenize().ok());

  EXPECT_EQ(
      context_.stats_tracker->GetStats(stats::fuchsia_non_numeric_counters), 0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_timestamp_overflow),
            0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_record_read_error),
            0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_invalid_event), 0);
  EXPECT_EQ(
      context_.stats_tracker->GetStats(stats::fuchsia_invalid_event_arg_type),
      0);
  EXPECT_EQ(
      context_.stats_tracker->GetStats(stats::fuchsia_invalid_event_arg_name),
      0);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_invalid_string_ref),
            0);

  context_.sorter->ExtractEventsForced();
}

TEST_F(FuchsiaTraceParserTest, FlowEvents) {
  // Setup thread mapping
  EXPECT_CALL(*process_, UpdateThread(2, 1)).WillRepeatedly(Return(1u));
  EXPECT_CALL(*process_, UpdateThread(3, 1)).WillRepeatedly(Return(2u));

  // 1. ts=10: Thread 1 (pid=1, tid=2) - Duration Begin
  {
    uint64_t name_ref = uint64_t{0x8008} << 48;      // inline "NAME_S_1"
    uint64_t category_ref = uint64_t{0x8008} << 32;  // inline "CAT_AAAA"
    uint64_t threadref = uint64_t{0};
    uint64_t event_type = 2 << 16;  // kDurationBegin
    uint64_t size = 6 << 4;
    uint64_t record_type = 4;

    auto header =
        name_ref | category_ref | threadref | event_type | size | record_type;
    push_word(header);
    push_word(10);                  // Timestamp
    push_word(1);                   // inline thread: pid
    push_word(2);                   // inline thread: tid
    push_word(0x414141415f544143);  // "CAT_AAAA"
    push_word(0x315f535f454d414e);  // "NAME_S_1"
  }

  // 2. ts=12: Thread 1 (pid=1, tid=2) - Flow Begin (correlation_id=100)
  {
    uint64_t name_ref = uint64_t{0x8008} << 48;      // inline "FLOW_XXX"
    uint64_t category_ref = uint64_t{0x8008} << 32;  // inline "CAT_AAAA"
    uint64_t threadref = uint64_t{0};
    uint64_t event_type = 8 << 16;  // kFlowBegin
    uint64_t size = 7 << 4;
    uint64_t record_type = 4;

    auto header =
        name_ref | category_ref | threadref | event_type | size | record_type;
    push_word(header);
    push_word(12);                  // Timestamp
    push_word(1);                   // inline thread: pid
    push_word(2);                   // inline thread: tid
    push_word(0x414141415f544143);  // "CAT_AAAA"
    push_word(0x5858585f574f4c46);  // "FLOW_XXX"
    push_word(100);                 // correlation_id
  }

  // 3. ts=13: Thread 1 (pid=1, tid=2) - Duration End
  {
    uint64_t name_ref = uint64_t{0x8008} << 48;      // inline "NAME_S_1"
    uint64_t category_ref = uint64_t{0x8008} << 32;  // inline "CAT_AAAA"
    uint64_t threadref = uint64_t{0};
    uint64_t event_type = 3 << 16;  // kDurationEnd
    uint64_t size = 6 << 4;
    uint64_t record_type = 4;

    auto header =
        name_ref | category_ref | threadref | event_type | size | record_type;
    push_word(header);
    push_word(13);                  // Timestamp
    push_word(1);                   // inline thread: pid
    push_word(2);                   // inline thread: tid
    push_word(0x414141415f544143);  // "CAT_AAAA"
    push_word(0x315f535f454d414e);  // "NAME_S_1"
  }

  // 4. ts=14: Thread 2 (pid=1, tid=3) - Duration Begin
  {
    uint64_t name_ref = uint64_t{0x8008} << 48;      // inline "NAME_S_2"
    uint64_t category_ref = uint64_t{0x8008} << 32;  // inline "CAT_AAAA"
    uint64_t threadref = uint64_t{0};
    uint64_t event_type = 2 << 16;  // kDurationBegin
    uint64_t size = 6 << 4;
    uint64_t record_type = 4;

    auto header =
        name_ref | category_ref | threadref | event_type | size | record_type;
    push_word(header);
    push_word(14);                  // Timestamp
    push_word(1);                   // inline thread: pid
    push_word(3);                   // inline thread: tid
    push_word(0x414141415f544143);  // "CAT_AAAA"
    push_word(0x325f535f454d414e);  // "NAME_S_2"
  }

  // 5. ts=15: Thread 2 (pid=1, tid=3) - Flow End (correlation_id=100)
  {
    uint64_t name_ref = uint64_t{0x8008} << 48;      // inline "FLOW_XXX"
    uint64_t category_ref = uint64_t{0x8008} << 32;  // inline "CAT_AAAA"
    uint64_t threadref = uint64_t{0};
    uint64_t event_type = 10 << 16;  // kFlowEnd
    uint64_t size = 7 << 4;
    uint64_t record_type = 4;

    auto header =
        name_ref | category_ref | threadref | event_type | size | record_type;
    push_word(header);
    push_word(15);                  // Timestamp
    push_word(1);                   // inline thread: pid
    push_word(3);                   // inline thread: tid
    push_word(0x414141415f544143);  // "CAT_AAAA"
    push_word(0x5858585f574f4c46);  // "FLOW_XXX"
    push_word(100);                 // correlation_id
  }

  // 6. ts=16: Thread 2 (pid=1, tid=3) - Duration End
  {
    uint64_t name_ref = uint64_t{0x8008} << 48;      // inline "NAME_S_2"
    uint64_t category_ref = uint64_t{0x8008} << 32;  // inline "CAT_AAAA"
    uint64_t threadref = uint64_t{0};
    uint64_t event_type = 3 << 16;  // kDurationEnd
    uint64_t size = 6 << 4;
    uint64_t record_type = 4;

    auto header =
        name_ref | category_ref | threadref | event_type | size | record_type;
    push_word(header);
    push_word(16);                  // Timestamp
    push_word(1);                   // inline thread: pid
    push_word(3);                   // inline thread: tid
    push_word(0x414141415f544143);  // "CAT_AAAA"
    push_word(0x325f535f454d414e);  // "NAME_S_2"
  }

  EXPECT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();

  // Verify slice table
  const auto& slices = storage_->slice_table();
  ASSERT_EQ(slices.row_count(), 2u);

  auto slice_1 = slices[SliceId(0u)];
  EXPECT_EQ(slice_1.ts(), 10);
  EXPECT_EQ(slice_1.dur(), 3);
  EXPECT_EQ(
      storage_->GetString(slice_1.name().value_or(kNullStringId)).ToStdString(),
      "NAME_S_1");

  auto slice_2 = slices[SliceId(1u)];
  EXPECT_EQ(slice_2.ts(), 14);
  EXPECT_EQ(slice_2.dur(), 2);
  EXPECT_EQ(
      storage_->GetString(slice_2.name().value_or(kNullStringId)).ToStdString(),
      "NAME_S_2");

  // Verify flow table
  const auto& flows = storage_->flow_table();
  ASSERT_EQ(flows.row_count(), 1u);

  auto flow = flows[0u];
  EXPECT_EQ(flow.slice_out(), SliceId(0u));
  EXPECT_EQ(flow.slice_in(), SliceId(1u));
}

TEST_F(FuchsiaTraceParserTest, CrossProcessFlowEvents) {
  // Setup thread mapping
  EXPECT_CALL(*process_, UpdateThread(2, 1)).WillRepeatedly(Return(1u));
  EXPECT_CALL(*process_, UpdateThread(3, 2)).WillRepeatedly(Return(2u));

  // 1. ts=10: Thread 1 (pid=1, tid=2) - Duration Begin
  {
    uint64_t name_ref = uint64_t{0x8008} << 48;      // inline "NAME_S_1"
    uint64_t category_ref = uint64_t{0x8008} << 32;  // inline "CAT_AAAA"
    uint64_t threadref = uint64_t{0};
    uint64_t event_type = 2 << 16;  // kDurationBegin
    uint64_t size = 6 << 4;
    uint64_t record_type = 4;

    auto header =
        name_ref | category_ref | threadref | event_type | size | record_type;
    push_word(header);
    push_word(10);                  // Timestamp
    push_word(1);                   // inline thread: pid
    push_word(2);                   // inline thread: tid
    push_word(0x414141415f544143);  // "CAT_AAAA"
    push_word(0x315f535f454d414e);  // "NAME_S_1"
  }

  // 2. ts=12: Thread 1 (pid=1, tid=2) - Flow Begin (correlation_id=100)
  {
    uint64_t name_ref = uint64_t{0x8008} << 48;      // inline "FLOW_XXX"
    uint64_t category_ref = uint64_t{0x8008} << 32;  // inline "CAT_AAAA"
    uint64_t threadref = uint64_t{0};
    uint64_t event_type = 8 << 16;  // kFlowBegin
    uint64_t size = 7 << 4;
    uint64_t record_type = 4;

    auto header =
        name_ref | category_ref | threadref | event_type | size | record_type;
    push_word(header);
    push_word(12);                  // Timestamp
    push_word(1);                   // inline thread: pid
    push_word(2);                   // inline thread: tid
    push_word(0x414141415f544143);  // "CAT_AAAA"
    push_word(0x5858585f574f4c46);  // "FLOW_XXX"
    push_word(100);                 // correlation_id
  }

  // 3. ts=13: Thread 1 (pid=1, tid=2) - Duration End
  {
    uint64_t name_ref = uint64_t{0x8008} << 48;      // inline "NAME_S_1"
    uint64_t category_ref = uint64_t{0x8008} << 32;  // inline "CAT_AAAA"
    uint64_t threadref = uint64_t{0};
    uint64_t event_type = 3 << 16;  // kDurationEnd
    uint64_t size = 6 << 4;
    uint64_t record_type = 4;

    auto header =
        name_ref | category_ref | threadref | event_type | size | record_type;
    push_word(header);
    push_word(13);                  // Timestamp
    push_word(1);                   // inline thread: pid
    push_word(2);                   // inline thread: tid
    push_word(0x414141415f544143);  // "CAT_AAAA"
    push_word(0x315f535f454d414e);  // "NAME_S_1"
  }

  // 4. ts=14: Thread 2 (pid=2, tid=3) - Duration Begin
  {
    uint64_t name_ref = uint64_t{0x8008} << 48;      // inline "NAME_S_2"
    uint64_t category_ref = uint64_t{0x8008} << 32;  // inline "CAT_AAAA"
    uint64_t threadref = uint64_t{0};
    uint64_t event_type = 2 << 16;  // kDurationBegin
    uint64_t size = 6 << 4;
    uint64_t record_type = 4;

    auto header =
        name_ref | category_ref | threadref | event_type | size | record_type;
    push_word(header);
    push_word(14);                  // Timestamp
    push_word(2);                   // inline thread: pid
    push_word(3);                   // inline thread: tid
    push_word(0x414141415f544143);  // "CAT_AAAA"
    push_word(0x325f535f454d414e);  // "NAME_S_2"
  }

  // 5. ts=15: Thread 2 (pid=2, tid=3) - Flow End (correlation_id=100)
  {
    uint64_t name_ref = uint64_t{0x8008} << 48;      // inline "FLOW_XXX"
    uint64_t category_ref = uint64_t{0x8008} << 32;  // inline "CAT_AAAA"
    uint64_t threadref = uint64_t{0};
    uint64_t event_type = 10 << 16;  // kFlowEnd
    uint64_t size = 7 << 4;
    uint64_t record_type = 4;

    auto header =
        name_ref | category_ref | threadref | event_type | size | record_type;
    push_word(header);
    push_word(15);                  // Timestamp
    push_word(2);                   // inline thread: pid
    push_word(3);                   // inline thread: tid
    push_word(0x414141415f544143);  // "CAT_AAAA"
    push_word(0x5858585f574f4c46);  // "FLOW_XXX"
    push_word(100);                 // correlation_id
  }

  // 6. ts=16: Thread 2 (pid=2, tid=3) - Duration End
  {
    uint64_t name_ref = uint64_t{0x8008} << 48;      // inline "NAME_S_2"
    uint64_t category_ref = uint64_t{0x8008} << 32;  // inline "CAT_AAAA"
    uint64_t threadref = uint64_t{0};
    uint64_t event_type = 3 << 16;  // kDurationEnd
    uint64_t size = 6 << 4;
    uint64_t record_type = 4;

    auto header =
        name_ref | category_ref | threadref | event_type | size | record_type;
    push_word(header);
    push_word(16);                  // Timestamp
    push_word(2);                   // inline thread: pid
    push_word(3);                   // inline thread: tid
    push_word(0x414141415f544143);  // "CAT_AAAA"
    push_word(0x325f535f454d414e);  // "NAME_S_2"
  }

  EXPECT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();

  // Verify slice table
  const auto& slices = storage_->slice_table();
  ASSERT_EQ(slices.row_count(), 2u);

  auto slice_1 = slices[SliceId(0u)];
  EXPECT_EQ(slice_1.ts(), 10);
  EXPECT_EQ(slice_1.dur(), 3);

  auto slice_2 = slices[SliceId(1u)];
  EXPECT_EQ(slice_2.ts(), 14);
  EXPECT_EQ(slice_2.dur(), 2);

  // Verify flow table contains the cross-process flow
  const auto& flows = storage_->flow_table();
  ASSERT_EQ(flows.row_count(), 1u);

  auto flow = flows[0u];
  EXPECT_EQ(flow.slice_out(), SliceId(0u));
  EXPECT_EQ(flow.slice_in(), SliceId(1u));
}

TEST_F(FuchsiaTraceParserTest, AmbiguousFlowEvents) {
  // Setup thread mapping
  EXPECT_CALL(*process_, UpdateThread(2, 1)).WillRepeatedly(Return(1u));
  EXPECT_CALL(*process_, UpdateThread(3, 2)).WillRepeatedly(Return(2u));
  EXPECT_CALL(*process_, UpdateThread(4, 3)).WillRepeatedly(Return(3u));

  {
    uint64_t name = uint64_t{0x8008} << 48;
    uint64_t cat = uint64_t{0x8008} << 32;
    push_word(name | cat | 2 << 16 | 6 << 4 |
              4);  // event_type=2 (kDurationBegin), size=6, record_type=4
    push_word(10);
    push_word(1);                   // pid=1
    push_word(2);                   // tid=2
    push_word(0x414141415f544143);  // "CAT_AAAA"
    push_word(0x315f535f454d414e);  // "NAME_S_1"
  }
  // Flow Begin (correlation_id=100) from PID 1
  {
    uint64_t name = uint64_t{0x8008} << 48;
    uint64_t cat = uint64_t{0x8008} << 32;
    push_word(name | cat | 8 << 16 | 7 << 4 | 4);
    push_word(12);
    push_word(1);
    push_word(2);
    push_word(0x414141415f544143);
    push_word(0x5858585f574f4c46);
    push_word(100);
  }
  // Duration End
  {
    uint64_t name = uint64_t{0x8008} << 48;
    uint64_t cat = uint64_t{0x8008} << 32;
    push_word(name | cat | 3 << 16 | 6 << 4 | 4);
    push_word(13);
    push_word(1);
    push_word(2);
    push_word(0x414141415f544143);
    push_word(0x315f535f454d414e);
  }

  // 2. Process 3 (TID 4) - Duration Begin (Slice 1)
  {
    uint64_t name = uint64_t{0x8008} << 48;
    uint64_t cat = uint64_t{0x8008} << 32;
    push_word(name | cat | 2 << 16 | 6 << 4 | 4);
    push_word(10);
    push_word(3);  // pid=3
    push_word(4);  // tid=4
    push_word(0x414141415f544143);
    push_word(0x345f535f454d414e);  // "NAME_S_4"
  }
  // Flow Begin (correlation_id=100) from PID 3 (creates ambiguity!)
  {
    uint64_t name = uint64_t{0x8008} << 48;
    uint64_t cat = uint64_t{0x8008} << 32;
    push_word(name | cat | 8 << 16 | 7 << 4 | 4);
    push_word(12);
    push_word(3);
    push_word(4);
    push_word(0x414141415f544143);
    push_word(0x5858585f574f4c46);
    push_word(100);
  }
  // Duration End
  {
    uint64_t name = uint64_t{0x8008} << 48;
    uint64_t cat = uint64_t{0x8008} << 32;
    push_word(name | cat | 3 << 16 | 6 << 4 | 4);
    push_word(13);
    push_word(3);
    push_word(4);
    push_word(0x414141415f544143);
    push_word(0x345f535f454d414e);
  }

  // 3. Process 1 (TID 2) - Same-Process Flow End (Slice 2)
  {
    uint64_t name = uint64_t{0x8008} << 48;
    uint64_t cat = uint64_t{0x8008} << 32;
    push_word(name | cat | 2 << 16 | 6 << 4 | 4);
    push_word(14);
    push_word(1);
    push_word(2);
    push_word(0x414141415f544143);
    push_word(0x335f535f454d414e);  // "NAME_S_3"
  }
  // Flow End (correlation_id=100) under PID 1
  {
    uint64_t name = uint64_t{0x8008} << 48;
    uint64_t cat = uint64_t{0x8008} << 32;
    push_word(name | cat | 10 << 16 | 7 << 4 | 4);
    push_word(15);
    push_word(1);
    push_word(2);
    push_word(0x414141415f544143);
    push_word(0x5858585f574f4c46);
    push_word(100);
  }
  // Duration End
  {
    uint64_t name = uint64_t{0x8008} << 48;
    uint64_t cat = uint64_t{0x8008} << 32;
    push_word(name | cat | 3 << 16 | 6 << 4 | 4);
    push_word(16);
    push_word(1);
    push_word(2);
    push_word(0x414141415f544143);
    push_word(0x335f535f454d414e);
  }

  // 4. Process 2 (TID 3) - Cross-Process Flow End (Slice 3)
  {
    uint64_t name = uint64_t{0x8008} << 48;
    uint64_t cat = uint64_t{0x8008} << 32;
    push_word(name | cat | 2 << 16 | 6 << 4 | 4);
    push_word(14);
    push_word(2);
    push_word(3);
    push_word(0x414141415f544143);
    push_word(0x325f535f454d414e);  // "NAME_S_2"
  }
  // Flow End (correlation_id=100) under PID 2 (cross-process, should fail)
  {
    uint64_t name = uint64_t{0x8008} << 48;
    uint64_t cat = uint64_t{0x8008} << 32;
    push_word(name | cat | 10 << 16 | 7 << 4 | 4);
    push_word(15);
    push_word(2);
    push_word(3);
    push_word(0x414141415f544143);
    push_word(0x5858585f574f4c46);
    push_word(100);
  }
  // Duration End
  {
    uint64_t name = uint64_t{0x8008} << 48;
    uint64_t cat = uint64_t{0x8008} << 32;
    push_word(name | cat | 3 << 16 | 6 << 4 | 4);
    push_word(16);
    push_word(2);
    push_word(3);
    push_word(0x414141415f544143);
    push_word(0x325f535f454d414e);
  }

  EXPECT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();

  // Verify flow table contains ONLY the same-process flow (Slice 0 -> Slice 2)
  // and NOT the cross-process flow (Slice 1 -> Slice 3) because ID 100 was
  // ambiguous.
  const auto& flows = storage_->flow_table();
  ASSERT_EQ(flows.row_count(), 1u);

  auto flow = flows[0u];
  EXPECT_EQ(flow.slice_out(), SliceId(0u));  // Slice 0 (NAME_S_1)
  EXPECT_EQ(flow.slice_in(), SliceId(2u));   // Slice 2 (NAME_S_3)
}

TEST_F(FuchsiaTraceParserTest,
       FlowEventsSkipEndedDurationCompleteAndInstantChildren) {
  EXPECT_CALL(*process_, UpdateThread(2, 1)).WillRepeatedly(Return(1u));
  EXPECT_CALL(*process_, UpdateThread(3, 1)).WillRepeatedly(Return(2u));
  EXPECT_CALL(*process_, UpdateThread(4, 1)).WillRepeatedly(Return(3u));

  constexpr uint64_t kCat = 0x414141415f544143ULL;   // "CAT_AAAA"
  constexpr uint64_t kFlow = 0x5858585f574f4c46ULL;  // "FLOW_XXX"

  auto push_complete = [&](uint64_t ts, uint64_t end_ts, uint64_t pid,
                           uint64_t tid, uint64_t name_word) {
    uint64_t header = (uint64_t{0x8008} << 48) | (uint64_t{0x8008} << 32) |
                      (uint64_t{4} << 16) | (uint64_t{7} << 4) | 4;
    push_word(header);
    push_word(ts);
    push_word(pid);
    push_word(tid);
    push_word(kCat);
    push_word(name_word);
    push_word(end_ts);
  };
  auto push_instant = [&](uint64_t ts, uint64_t pid, uint64_t tid,
                          uint64_t name_word) {
    uint64_t header = (uint64_t{0x8008} << 48) | (uint64_t{0x8008} << 32) |
                      (uint64_t{0} << 16) | (uint64_t{6} << 4) | 4;
    push_word(header);
    push_word(ts);
    push_word(pid);
    push_word(tid);
    push_word(kCat);
    push_word(name_word);
  };
  auto push_flow = [&](uint64_t event_type, uint64_t ts, uint64_t pid,
                       uint64_t tid, uint64_t correlation_id) {
    uint64_t header = (uint64_t{0x8008} << 48) | (uint64_t{0x8008} << 32) |
                      (event_type << 16) | (uint64_t{7} << 4) | 4;
    push_word(header);
    push_word(ts);
    push_word(pid);
    push_word(tid);
    push_word(kCat);
    push_word(kFlow);
    push_word(correlation_id);
  };

  // Thread 1: multi-level stack — PARENT_1 [100, 300), CHILD__1 [110, 140),
  // instant INST___1 nested inside CHILD__1 @ 120, kFlowBegin @ 150.
  push_complete(100, 300, 1, 2, 0x315f544e45524150ULL);  // "PARENT_1" (id 0)
  push_complete(110, 140, 1, 2, 0x315f5f444c494843ULL);  // "CHILD__1" (id 1)
  push_instant(120, 1, 2, 0x315f5f5f54534e49ULL);        // "INST___1" (id 2)
  push_flow(8, 150, 1, 2, 100);

  // Thread 2: single ended child — PARENT_2 [160, 360), ended CHILD__2
  // [170, 180), kFlowStep @ 200.
  push_complete(160, 360, 1, 3, 0x325f544e45524150ULL);  // "PARENT_2" (id 3)
  push_complete(170, 180, 1, 3, 0x325f5f444c494843ULL);  // "CHILD__2" (id 4)
  push_flow(9, 200, 1, 3, 100);

  // Thread 3: earlier instant directly inside parent — PARENT_3 [220, 420),
  // INST___3 @ 250, kFlowEnd @ 280.
  push_complete(220, 420, 1, 4, 0x335f544e45524150ULL);  // "PARENT_3" (id 5)
  push_instant(250, 1, 4, 0x335f5f5f54534e49ULL);        // "INST___3" (id 6)
  push_flow(10, 280, 1, 4, 100);

  EXPECT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();

  const auto& flows = storage_->flow_table();
  ASSERT_EQ(flows.row_count(), 2u);
  EXPECT_EQ(flows[0u].slice_out(), SliceId(0u));  // PARENT_1
  EXPECT_EQ(flows[0u].slice_in(), SliceId(3u));   // PARENT_2
  EXPECT_EQ(flows[1u].slice_out(), SliceId(3u));  // PARENT_2
  EXPECT_EQ(flows[1u].slice_in(), SliceId(5u));   // PARENT_3
}

TEST_F(FuchsiaTraceParserTest,
       FlowEventAfterDurationCompleteEndsRecordsNoEnclosingSlice) {
  EXPECT_CALL(*process_, UpdateThread(2, 1)).WillRepeatedly(Return(1u));

  // kDurationComplete [100, 120)
  push_word((uint64_t{0x8008} << 48) | (uint64_t{0x8008} << 32) |
            (uint64_t{4} << 16) | (uint64_t{7} << 4) | 4);
  push_word(100);
  push_word(1);
  push_word(2);
  push_word(0x414141415f544143ULL);  // "CAT_AAAA"
  push_word(0x315f5f5f594c4e4fULL);  // "ONLY___1"
  push_word(120);

  // kFlowBegin @ 120 (at end_ts, half-open slice has already ended)
  push_word((uint64_t{0x8008} << 48) | (uint64_t{0x8008} << 32) |
            (uint64_t{8} << 16) | (uint64_t{7} << 4) | 4);
  push_word(120);
  push_word(1);
  push_word(2);
  push_word(0x414141415f544143ULL);  // "CAT_AAAA"
  push_word(0x5858585f574f4c46ULL);  // "FLOW_XXX"
  push_word(101);

  EXPECT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(storage_->flow_table().row_count(), 0u);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::flow_no_enclosing_slice),
            1);
}

class FuchsiaKernelObjectTest : public ::testing::Test {
 public:
  FuchsiaKernelObjectTest() {
    context_.storage = std::make_unique<TraceStorage>();
    storage_ = context_.storage.get();
    context_.machine_tracker =
        std::make_unique<MachineTracker>(&context_, kDefaultMachineId);
    context_.track_tracker = std::make_unique<TrackTracker>(&context_);
    context_.args_tracker =
        std::make_unique<ArgsTracker>(context_.storage.get());
    context_.global_metadata_tracker =
        std::make_unique<GlobalMetadataTracker>(context_.storage.get());
    context_.global_stats_tracker =
        std::make_unique<GlobalStatsTracker>(context_.storage.get());
    context_.trace_state =
        TraceProcessorContextPtr<TraceProcessorContext::TraceState>::MakeRoot(
            TraceProcessorContext::TraceState{TraceId(0)});
    context_.import_logs_tracker =
        std::make_unique<ImportLogsTracker>(&context_, TraceId(1));
    context_.stack_profile_tracker =
        std::make_unique<StackProfileTracker>(&context_);
    context_.args_translation_table =
        std::make_unique<ArgsTranslationTable>(storage_);
    context_.metadata_tracker = std::make_unique<MetadataTracker>(&context_);
    context_.cpu_tracker = std::make_unique<CpuTracker>(&context_);
    context_.event_tracker = std::make_unique<EventTracker>(&context_);
    context_.ftrace_sched_tracker =
        std::make_unique<FtraceSchedEventTracker>(&context_);
    context_.process_tracker = std::make_unique<ProcessTracker>(&context_);
    context_.process_track_translation_table =
        std::make_unique<ProcessTrackTranslationTable>(storage_);
    context_.slice_tracker = std::make_unique<SliceTracker>(&context_);
    context_.slice_translation_table =
        std::make_unique<SliceTranslationTable>(storage_);
    context_.trace_time_state = std::make_unique<TraceTimeState>(
        ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_BOOTTIME));
    primary_sync_ = std::make_unique<ClockSynchronizer>(
        context_.trace_time_state.get(),
        std::make_unique<ClockSynchronizerListenerImpl>(&context_));
    context_.clock_tracker = std::make_unique<ClockTracker>(
        &context_, primary_sync_.get(), /*is_primary=*/true);
    context_.clock_tracker->SetTraceDefaultClock(
        ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_BOOTTIME));
    context_.stats_tracker = std::make_unique<StatsTracker>(&context_);
    context_.flow_tracker = std::make_unique<FlowTracker>(&context_);
    context_.sorter = std::make_unique<TraceSorter>(
        &context_, TraceSorter::SortingMode::kFullSort);
    context_.descriptor_pool_ = std::make_unique<DescriptorPool>();
    context_.register_additional_proto_modules = &RegisterAdditionalModules;
    tokenizer_ = std::make_unique<FuchsiaTraceTokenizer>(&context_);
  }

  void SetUp() override { ResetTraceBuffers(); }

  void PushWord(uint64_t word) { trace_bytes_.push_back(base::HostToLE(word)); }

  void ResetTraceBuffers() {
    trace_bytes_.clear();
    // Write the FXT Magic Bytes
    PushWord(0x0016547846040010);
  }

  base::Status Tokenize() {
    const size_t num_bytes = trace_bytes_.size() * sizeof(uint64_t);
    std::unique_ptr<uint8_t[]> raw_trace(new uint8_t[num_bytes]);
    memcpy(raw_trace.get(), trace_bytes_.data(), num_bytes);
    auto status = tokenizer_->Parse(TraceBlobView(
        TraceBlob::TakeOwnership(std::move(raw_trace), num_bytes)));
    ResetTraceBuffers();
    return status;
  }

  void PushStringWords(base::StringView str) {
    size_t num_words = (str.size() + 7) / 8;
    for (size_t i = 0; i < num_words; ++i) {
      uint64_t word = 0;
      size_t offset = i * 8;
      size_t count = std::min<size_t>(8, str.size() - offset);
      memcpy(&word, str.data() + offset, count);
      trace_bytes_.push_back(word);
    }
  }

  void PushStringRecord(uint16_t index, base::StringView str) {
    uint64_t str_words = (str.size() + 7) / 8;
    uint64_t size_words = 1 + str_words;
    uint64_t header = uint64_t{2} | (size_words << 4) |
                      (uint64_t{index} << 16) | (uint64_t{str.size()} << 32);
    PushWord(header);
    PushStringWords(str);
  }

  void PushProcessKernelObject(uint64_t pid,
                               base::StringView inline_name,
                               std::optional<uint16_t> indexed_name_ref,
                               std::optional<uint64_t> timestamp_ticks,
                               bool include_extra_arg = false,
                               bool truncate_timestamp = false) {
    uint64_t name_ref = indexed_name_ref.has_value()
                            ? uint64_t{*indexed_name_ref}
                            : (uint64_t{0x8000} | inline_name.size());
    uint64_t name_words =
        indexed_name_ref.has_value() ? 0 : (inline_name.size() + 7) / 8;
    uint64_t n_args = include_extra_arg ? 1 : 0;
    // Uint32 arg with inline name "tag" (1 word header + 1 word name).
    uint64_t arg_words = include_extra_arg ? 2 : 0;
    bool has_ts = timestamp_ticks.has_value();
    uint64_t ts_words = (has_ts && !truncate_timestamp) ? 1 : 0;
    uint64_t size_words = 2 + name_words + arg_words + ts_words;

    uint64_t header = uint64_t{7} | (size_words << 4) | (uint64_t{1} << 16) |
                      (name_ref << 24) | (n_args << 40) |
                      ((has_ts ? uint64_t{1} : uint64_t{0}) << 44);
    PushWord(header);
    PushWord(pid);
    if (!indexed_name_ref.has_value()) {
      PushStringWords(inline_name);
    }
    if (include_extra_arg) {
      // Uint32 arg: type=2, size=2 words, inline name "tag" (len 3), value=42.
      uint64_t arg_header = uint64_t{2} | (uint64_t{2} << 4) |
                            (uint64_t{0x8003} << 16) | (uint64_t{42} << 32);
      PushWord(arg_header);
      PushStringWords("tag");
    }
    if (has_ts && !truncate_timestamp) {
      PushWord(*timestamp_ticks);
    }
  }

  void PushThreadKernelObject(uint64_t tid,
                              uint64_t pid,
                              base::StringView inline_name,
                              std::optional<uint16_t> indexed_name_ref,
                              std::optional<uint16_t> indexed_process_arg_ref,
                              std::optional<uint64_t> timestamp_ticks,
                              bool truncate_timestamp = false) {
    uint64_t name_ref = indexed_name_ref.has_value()
                            ? uint64_t{*indexed_name_ref}
                            : (uint64_t{0x8000} | inline_name.size());
    uint64_t name_words =
        indexed_name_ref.has_value() ? 0 : (inline_name.size() + 7) / 8;

    uint64_t proc_arg_name_ref = indexed_process_arg_ref.has_value()
                                     ? uint64_t{*indexed_process_arg_ref}
                                     : uint64_t{0x8007};  // inline "process"
    uint64_t proc_arg_name_words = indexed_process_arg_ref.has_value() ? 0 : 1;
    uint64_t arg_words = 2 + proc_arg_name_words;

    bool has_ts = timestamp_ticks.has_value();
    uint64_t ts_words = (has_ts && !truncate_timestamp) ? 1 : 0;
    uint64_t size_words = 2 + name_words + arg_words + ts_words;

    uint64_t header = uint64_t{7} | (size_words << 4) | (uint64_t{2} << 16) |
                      (name_ref << 24) | (uint64_t{1} << 40) |
                      ((has_ts ? uint64_t{1} : uint64_t{0}) << 44);
    PushWord(header);
    PushWord(tid);
    if (!indexed_name_ref.has_value()) {
      PushStringWords(inline_name);
    }
    // Koid arg for "process".
    uint64_t arg_header =
        uint64_t{8} | (arg_words << 4) | (proc_arg_name_ref << 16);
    PushWord(arg_header);
    if (!indexed_process_arg_ref.has_value()) {
      PushStringWords("process");
    }
    PushWord(pid);
    if (has_ts && !truncate_timestamp) {
      PushWord(*timestamp_ticks);
    }
  }

  void PushContextSwitch(uint64_t ticks,
                         uint64_t outgoing_tid,
                         uint64_t incoming_tid) {
    uint64_t header = uint64_t{8} | (uint64_t{4} << 4) | (uint64_t{1} << 20) |
                      (uint64_t{1} << 60);
    PushWord(header);
    PushWord(ticks);
    PushWord(outgoing_tid);
    PushWord(incoming_tid);
  }

  base::Status TokenizeAndExtract() {
    auto status = Tokenize();
    if (!status.ok()) {
      return status;
    }
    context_.sorter->ExtractEventsForced();
    return base::OkStatus();
  }

  std::optional<std::string> GetProcessName(uint32_t pid) {
    auto upid = context_.process_tracker->UpidForPidForTesting(pid);
    if (!upid.has_value()) {
      return std::nullopt;
    }
    auto name = storage_->process_table()[*upid].name();
    if (!name.has_value()) {
      return std::nullopt;
    }
    return storage_->GetString(*name).ToStdString();
  }

  std::optional<std::string> GetThreadName(uint32_t tid) {
    auto utid = context_.process_tracker->GetThreadOrNull(tid);
    if (!utid.has_value()) {
      return std::nullopt;
    }
    auto name = storage_->thread_table()[*utid].name();
    if (!name.has_value()) {
      return std::nullopt;
    }
    return storage_->GetString(*name).ToStdString();
  }

  std::optional<int64_t> GetThreadPid(uint32_t tid) {
    auto utid = context_.process_tracker->GetThreadOrNull(tid);
    if (!utid.has_value()) {
      return std::nullopt;
    }
    auto upid = storage_->thread_table()[*utid].upid();
    if (!upid.has_value()) {
      return std::nullopt;
    }
    return storage_->process_table()[*upid].pid();
  }

  void ExpectZeroErrors() {
    EXPECT_EQ(
        context_.stats_tracker->GetStats(stats::fuchsia_record_read_error), 0);
    EXPECT_EQ(
        context_.stats_tracker->GetStats(stats::fuchsia_timestamp_overflow), 0);
    EXPECT_EQ(
        context_.stats_tracker->GetStats(stats::fuchsia_invalid_string_ref), 0);
    EXPECT_EQ(
        context_.stats_tracker->GetStats(stats::fuchsia_invalid_event_arg_type),
        0);
  }

 protected:
  std::vector<uint64_t> trace_bytes_;
  TraceProcessorContext context_;
  std::unique_ptr<ClockSynchronizer> primary_sync_;
  TraceStorage* storage_;
  std::unique_ptr<FuchsiaTraceTokenizer> tokenizer_;
};

TEST_F(FuchsiaKernelObjectTest, LegacyUntimestampedInlineAndIndexed) {
  PushStringRecord(1, "indexed_proc");
  PushStringRecord(2, "indexed_thread");
  PushStringRecord(3, "process");

  PushProcessKernelObject(/*pid=*/100, "inline_proc", std::nullopt,
                          std::nullopt);
  PushProcessKernelObject(/*pid=*/200, "", /*indexed_name_ref=*/1,
                          std::nullopt);
  PushThreadKernelObject(/*tid=*/101, /*pid=*/100, "inline_thread",
                         std::nullopt, std::nullopt, std::nullopt);
  PushThreadKernelObject(/*tid=*/201, /*pid=*/200, "", /*indexed_name_ref=*/2,
                         /*indexed_process_arg_ref=*/3, std::nullopt);

  ASSERT_TRUE(TokenizeAndExtract().ok());
  ExpectZeroErrors();

  EXPECT_EQ(context_.stats_tracker->GetStats(
                stats::fuchsia_kernel_object_mixed_timestamps),
            0);
  EXPECT_EQ(GetProcessName(100), "inline_proc");
  EXPECT_EQ(GetProcessName(200), "indexed_proc");
  EXPECT_EQ(GetThreadName(101), "inline_thread");
  EXPECT_EQ(GetThreadPid(101), 100);
  EXPECT_EQ(GetThreadName(201), "indexed_thread");
  EXPECT_EQ(GetThreadPid(201), 200);
}

TEST_F(FuchsiaKernelObjectTest, TimestampedInlineIndexedZeroTsAndArgs) {
  PushStringRecord(1, "ts_indexed_proc");
  PushStringRecord(2, "ts_indexed_thread");
  PushStringRecord(3, "process");

  // ts == 0 with extra argument on process.
  PushProcessKernelObject(/*pid=*/100, "ts_zero_proc", std::nullopt,
                          /*timestamp_ticks=*/0, /*include_extra_arg=*/true);
  // ts > 0 with indexed name.
  PushProcessKernelObject(/*pid=*/200, "", /*indexed_name_ref=*/1,
                          /*timestamp_ticks=*/500);
  // ts == 0 thread with inline name and inline "process" arg.
  PushThreadKernelObject(/*tid=*/101, /*pid=*/100, "ts_zero_thread",
                         std::nullopt, std::nullopt, /*timestamp_ticks=*/0);
  // ts > 0 thread with indexed name and indexed "process" arg.
  PushThreadKernelObject(/*tid=*/201, /*pid=*/200, "", /*indexed_name_ref=*/2,
                         /*indexed_process_arg_ref=*/3,
                         /*timestamp_ticks=*/1000);

  ASSERT_TRUE(TokenizeAndExtract().ok());
  ExpectZeroErrors();

  EXPECT_EQ(context_.stats_tracker->GetStats(
                stats::fuchsia_kernel_object_mixed_timestamps),
            0);
  EXPECT_EQ(GetProcessName(100), "ts_zero_proc");
  EXPECT_EQ(GetProcessName(200), "ts_indexed_proc");
  EXPECT_EQ(GetThreadName(101), "ts_zero_thread");
  EXPECT_EQ(GetThreadPid(101), 100);
  EXPECT_EQ(GetThreadName(201), "ts_indexed_thread");
  EXPECT_EQ(GetThreadPid(201), 200);
}

TEST_F(FuchsiaKernelObjectTest, OutOfOrderPerCpuArrivalNewerWins) {
  // Newer rename (t1 = 2000) arrives FIRST in byte order; older creation
  // (t0 = 1000) arrives SECOND in byte order.
  PushProcessKernelObject(/*pid=*/100, "renamed_proc", std::nullopt,
                          /*timestamp_ticks=*/2000);
  PushProcessKernelObject(/*pid=*/100, "initial_proc", std::nullopt,
                          /*timestamp_ticks=*/1000);

  PushThreadKernelObject(/*tid=*/101, /*pid=*/100, "renamed_thread",
                         std::nullopt, std::nullopt, /*timestamp_ticks=*/2000);
  PushThreadKernelObject(/*tid=*/101, /*pid=*/100, "initial_thread",
                         std::nullopt, std::nullopt, /*timestamp_ticks=*/1000);

  ASSERT_TRUE(TokenizeAndExtract().ok());
  ExpectZeroErrors();

  EXPECT_EQ(GetProcessName(100), "renamed_proc");
  EXPECT_EQ(GetThreadName(101), "renamed_thread");
  EXPECT_EQ(GetThreadPid(101), 100);
}

TEST_F(FuchsiaKernelObjectTest, MixedLegacyAndTimestampedTimestampedWins) {
  // Untimestamped records are applied as they are tokenized and timestamped
  // ones when the sorter is drained, so the timestamped name wins whichever
  // comes first in the trace.
  PushProcessKernelObject(/*pid=*/100, "legacy_proc_1", std::nullopt,
                          std::nullopt);
  PushProcessKernelObject(/*pid=*/100, "ts_proc_1", std::nullopt,
                          /*timestamp_ticks=*/1000);
  PushThreadKernelObject(/*tid=*/101, /*pid=*/100, "legacy_thread_1",
                         std::nullopt, std::nullopt, std::nullopt);
  PushThreadKernelObject(/*tid=*/101, /*pid=*/100, "ts_thread_1", std::nullopt,
                         std::nullopt, /*timestamp_ticks=*/1000);

  PushProcessKernelObject(/*pid=*/200, "ts_proc_2", std::nullopt,
                          /*timestamp_ticks=*/1000);
  PushProcessKernelObject(/*pid=*/200, "legacy_proc_2", std::nullopt,
                          std::nullopt);
  PushThreadKernelObject(/*tid=*/201, /*pid=*/200, "ts_thread_2", std::nullopt,
                         std::nullopt, /*timestamp_ticks=*/1000);
  PushThreadKernelObject(/*tid=*/201, /*pid=*/200, "legacy_thread_2",
                         std::nullopt, std::nullopt, std::nullopt);

  ASSERT_TRUE(TokenizeAndExtract().ok());
  ExpectZeroErrors();

  EXPECT_EQ(context_.stats_tracker->GetStats(
                stats::fuchsia_kernel_object_mixed_timestamps),
            1);
  EXPECT_EQ(GetProcessName(100), "ts_proc_1");
  EXPECT_EQ(GetThreadName(101), "ts_thread_1");
  EXPECT_EQ(GetThreadPid(101), 100);
  EXPECT_EQ(GetProcessName(200), "ts_proc_2");
  EXPECT_EQ(GetThreadName(201), "ts_thread_2");
  EXPECT_EQ(GetThreadPid(201), 200);
}

TEST_F(FuchsiaKernelObjectTest, TimestampedErrorHandling) {
  // Truncated timestamped process record (has_timestamp=1, missing ts word).
  PushProcessKernelObject(/*pid=*/100, "trunc_proc", std::nullopt,
                          /*timestamp_ticks=*/1000, /*include_extra_arg=*/false,
                          /*truncate_timestamp=*/true);
  // Truncated timestamped thread record.
  PushThreadKernelObject(/*tid=*/101, /*pid=*/100, "trunc_thread", std::nullopt,
                         std::nullopt, /*timestamp_ticks=*/1000,
                         /*truncate_timestamp=*/true);
  // Timestamp overflow (ticks = UINT64_MAX -> TicksToNs returns -1).
  PushProcessKernelObject(/*pid=*/200, "overflow_proc", std::nullopt,
                          /*timestamp_ticks=*/UINT64_MAX);
  PushThreadKernelObject(/*tid=*/201, /*pid=*/200, "overflow_thread",
                         std::nullopt, std::nullopt,
                         /*timestamp_ticks=*/UINT64_MAX);

  ASSERT_TRUE(TokenizeAndExtract().ok());

  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_record_read_error),
            2);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_timestamp_overflow),
            2);
  // No names should have been applied by the failed timestamped records.
  EXPECT_EQ(GetProcessName(100), std::nullopt);
  EXPECT_EQ(GetThreadName(101), std::nullopt);
  EXPECT_EQ(GetProcessName(200), std::nullopt);
  EXPECT_EQ(GetThreadName(201), std::nullopt);

  // Subsequent valid legacy records for the failed koids must still apply.
  PushProcessKernelObject(/*pid=*/100, "recovered_proc", std::nullopt,
                          std::nullopt);
  PushThreadKernelObject(/*tid=*/101, /*pid=*/100, "recovered_thread",
                         std::nullopt, std::nullopt, std::nullopt);
  PushProcessKernelObject(/*pid=*/200, "recovered_proc_2", std::nullopt,
                          std::nullopt);
  PushThreadKernelObject(/*tid=*/201, /*pid=*/200, "recovered_thread_2",
                         std::nullopt, std::nullopt, std::nullopt);

  ASSERT_TRUE(TokenizeAndExtract().ok());

  EXPECT_EQ(GetProcessName(100), "recovered_proc");
  EXPECT_EQ(GetThreadName(101), "recovered_thread");
  EXPECT_EQ(GetThreadPid(101), 100);
  EXPECT_EQ(GetProcessName(200), "recovered_proc_2");
  EXPECT_EQ(GetThreadName(201), "recovered_thread_2");
  EXPECT_EQ(GetThreadPid(201), 200);
  EXPECT_EQ(context_.stats_tracker->GetStats(
                stats::fuchsia_kernel_object_mixed_timestamps),
            0);
}

TEST_F(FuchsiaKernelObjectTest, UnsupportedObjectTypeIsCountedAndSkipped) {
  // ZX_OBJ_TYPE_VMO (3) records with koid 300 and the inline name "vmo", first
  // without and then with a trailing timestamp.
  for (bool has_ts : {false, true}) {
    uint64_t size_words = has_ts ? 4 : 3;
    PushWord(uint64_t{7} | (size_words << 4) | (uint64_t{3} << 16) |
             (uint64_t{0x8003} << 24) | ((has_ts ? uint64_t{1} : 0) << 44));
    PushWord(300);
    PushStringWords("vmo");
    if (has_ts) {
      PushWord(1000);
    }
  }
  // The record after the skipped ones must still be imported.
  PushProcessKernelObject(/*pid=*/100, "after_skipped", std::nullopt,
                          std::nullopt);

  ASSERT_TRUE(TokenizeAndExtract().ok());
  ExpectZeroErrors();

  EXPECT_EQ(context_.stats_tracker->GetIndexedStats(
                stats::fuchsia_kernel_object_type_skipped, /*index=*/3),
            2);
  EXPECT_EQ(context_.stats_tracker->GetStats(
                stats::fuchsia_kernel_object_mixed_timestamps),
            0);
  EXPECT_EQ(context_.process_tracker->GetProcessOrNull(300), std::nullopt);
  EXPECT_EQ(context_.process_tracker->GetThreadOrNull(300), std::nullopt);
  EXPECT_EQ(GetProcessName(100), "after_skipped");
}

TEST_F(FuchsiaKernelObjectTest, TimestampedProcessWithZeroSizeArgIsRejected) {
  // A timestamped process record (koid 100, inline name "proc") whose single
  // argument declares a size of zero words. The argument cannot be skipped,
  // so the trailing timestamp cannot be located.
  PushWord(uint64_t{7} | (uint64_t{5} << 4) | (uint64_t{1} << 16) |
           (uint64_t{0x8004} << 24) | (uint64_t{1} << 40) |
           (uint64_t{1} << 44));
  PushWord(100);
  PushStringWords("proc");
  PushWord(0);  // Null argument header with size == 0.
  PushWord(1000);

  ASSERT_TRUE(TokenizeAndExtract().ok());

  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_record_read_error),
            1);
  EXPECT_EQ(context_.process_tracker->GetProcessOrNull(100), std::nullopt);
}

TEST_F(FuchsiaKernelObjectTest, TimestampedThreadWithZeroSizeArgIsRejected) {
  // A timestamped thread record (koid 101, inline name "thr") whose single
  // argument declares a size of zero words. ParseArgs must reject it rather
  // than rewinding the cursor onto the argument header.
  PushWord(uint64_t{7} | (uint64_t{5} << 4) | (uint64_t{2} << 16) |
           (uint64_t{0x8003} << 24) | (uint64_t{1} << 40) |
           (uint64_t{1} << 44));
  PushWord(101);
  PushStringWords("thr");
  PushWord(0);  // Null argument header with size == 0.
  PushWord(1000);

  ASSERT_TRUE(TokenizeAndExtract().ok());

  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_record_read_error),
            1);
  EXPECT_EQ(context_.process_tracker->GetThreadOrNull(101), std::nullopt);
}

TEST_F(FuchsiaKernelObjectTest, ThreadWithNonKoidProcessArgIsRejected) {
  // Thread record (koid 101, inline name "bad_arg") with a Uint32 "process"
  // argument instead of a Koid argument.
  PushWord(uint64_t{7} | (uint64_t{6} << 4) | (uint64_t{2} << 16) |
           (uint64_t{0x8007} << 24) | (uint64_t{1} << 40) |
           (uint64_t{1} << 44));
  PushWord(101);
  PushStringWords("bad_arg");
  // Uint32 arg: type=2, size=2 words, inline name "process" (len 7), value=100.
  PushWord(uint64_t{2} | (uint64_t{2} << 4) | (uint64_t{0x8007} << 16) |
           (uint64_t{100} << 32));
  PushStringWords("process");
  PushWord(1000);

  ASSERT_TRUE(TokenizeAndExtract().ok());

  EXPECT_EQ(
      context_.stats_tracker->GetStats(stats::fuchsia_invalid_event_arg_type),
      1);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_record_read_error),
            0);
  EXPECT_EQ(context_.process_tracker->GetThreadOrNull(101), std::nullopt);
  EXPECT_EQ(context_.process_tracker->GetProcessOrNull(100), std::nullopt);
}

TEST_F(FuchsiaKernelObjectTest, TimestampedThreadMultiArgAndNoArgs) {
  // Thread 101: 2 args — a non-"process" Uint32 arg followed by a Koid
  // "process" arg, plus trailing timestamp.
  PushWord(uint64_t{7} | (uint64_t{9} << 4) | (uint64_t{2} << 16) |
           (uint64_t{0x8005} << 24) | (uint64_t{2} << 40) |
           (uint64_t{1} << 44));
  PushWord(101);
  PushStringWords("multi");
  // Arg 1: Uint32 "tag" = 7 (2 words).
  PushWord(uint64_t{2} | (uint64_t{2} << 4) | (uint64_t{0x8003} << 16) |
           (uint64_t{7} << 32));
  PushStringWords("tag");
  // Arg 2: Koid "process" = 100 (3 words).
  PushWord(uint64_t{8} | (uint64_t{3} << 4) | (uint64_t{0x8007} << 16));
  PushStringWords("process");
  PushWord(100);
  PushWord(1000);

  // Thread 102: n_args == 0 (pid defaults to 0) with trailing timestamp.
  PushWord(uint64_t{7} | (uint64_t{4} << 4) | (uint64_t{2} << 16) |
           (uint64_t{0x8007} << 24) | (uint64_t{1} << 44));
  PushWord(102);
  PushStringWords("no_args");
  PushWord(2000);

  ASSERT_TRUE(TokenizeAndExtract().ok());
  ExpectZeroErrors();

  EXPECT_EQ(GetThreadName(101), "multi");
  EXPECT_EQ(GetThreadPid(101), 100);
  EXPECT_EQ(GetThreadName(102), "no_args");
  EXPECT_EQ(GetThreadPid(102), 0);
}

TEST_F(FuchsiaKernelObjectTest, TimestampedProcessMultiArgOrdering) {
  // Process 100: 2 args with small payload values (10, 100) and trailing
  // timestamp 2000 arrives BEFORE a competing record with timestamp 1500.
  // SkipArgs must advance past both args and land on 2000 so "newer_multi"
  // wins over "older_proc".
  PushWord(uint64_t{7} | (uint64_t{10} << 4) | (uint64_t{1} << 16) |
           (uint64_t{0x800b} << 24) | (uint64_t{2} << 40) |
           (uint64_t{1} << 44));
  PushWord(100);
  PushStringWords("newer_multi");
  // Arg 1: Uint32 "tag" = 10 (2 words).
  PushWord(uint64_t{2} | (uint64_t{2} << 4) | (uint64_t{0x8003} << 16) |
           (uint64_t{10} << 32));
  PushStringWords("tag");
  // Arg 2: Uint64 "val" = 100 (3 words).
  PushWord(uint64_t{4} | (uint64_t{3} << 4) | (uint64_t{0x8003} << 16));
  PushStringWords("val");
  PushWord(100);
  PushWord(2000);
  PushProcessKernelObject(/*pid=*/100, "older_proc", std::nullopt,
                          /*timestamp_ticks=*/1500);

  // Process 200: 2 args with a large payload value (5000) and trailing
  // timestamp 1000 arrives BEFORE a competing record with timestamp 1500.
  // SkipArgs must advance past the 5000 payload word and read 1000 so
  // "newer_proc" wins over "older_multi".
  PushWord(uint64_t{7} | (uint64_t{10} << 4) | (uint64_t{1} << 16) |
           (uint64_t{0x800b} << 24) | (uint64_t{2} << 40) |
           (uint64_t{1} << 44));
  PushWord(200);
  PushStringWords("older_multi");
  // Arg 1: Uint32 "tag" = 10 (2 words).
  PushWord(uint64_t{2} | (uint64_t{2} << 4) | (uint64_t{0x8003} << 16) |
           (uint64_t{10} << 32));
  PushStringWords("tag");
  // Arg 2: Uint64 "val" = 5000 (3 words).
  PushWord(uint64_t{4} | (uint64_t{3} << 4) | (uint64_t{0x8003} << 16));
  PushStringWords("val");
  PushWord(5000);
  PushWord(1000);
  PushProcessKernelObject(/*pid=*/200, "newer_proc", std::nullopt,
                          /*timestamp_ticks=*/1500);

  ASSERT_TRUE(TokenizeAndExtract().ok());
  ExpectZeroErrors();

  EXPECT_EQ(GetProcessName(100), "newer_multi");
  EXPECT_EQ(GetProcessName(200), "newer_proc");
}

TEST_F(FuchsiaKernelObjectTest, UnregisteredIndexedNameRefIsRejected) {
  // Indexed name_ref 99 was never registered via a String record.
  PushProcessKernelObject(/*pid=*/100, "", /*indexed_name_ref=*/99,
                          /*timestamp_ticks=*/1000);
  PushThreadKernelObject(/*tid=*/101, /*pid=*/100, "", /*indexed_name_ref=*/99,
                         std::nullopt, /*timestamp_ticks=*/1000);

  ASSERT_TRUE(TokenizeAndExtract().ok());

  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_invalid_string_ref),
            2);
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_record_read_error),
            0);
  EXPECT_EQ(context_.process_tracker->GetProcessOrNull(100), std::nullopt);
  EXPECT_EQ(context_.process_tracker->GetThreadOrNull(101), std::nullopt);
}

TEST_F(FuchsiaKernelObjectTest, TruncatedArgumentPayloadsAreRejected) {
  // Timestamped process record declaring 1 arg, truncated before the arg
  // header (SkipArgs fails).
  PushWord(uint64_t{7} | (uint64_t{3} << 4) | (uint64_t{1} << 16) |
           (uint64_t{0x8004} << 24) | (uint64_t{1} << 40) |
           (uint64_t{1} << 44));
  PushWord(100);
  PushStringWords("proc");

  // Timestamped thread record declaring 1 Koid "process" arg, truncated before
  // the koid value word (ParseProcessKoidArg fails).
  PushWord(uint64_t{7} | (uint64_t{5} << 4) | (uint64_t{2} << 16) |
           (uint64_t{0x8003} << 24) | (uint64_t{1} << 40) |
           (uint64_t{1} << 44));
  PushWord(101);
  PushStringWords("thr");
  PushWord(uint64_t{8} | (uint64_t{3} << 4) | (uint64_t{0x8007} << 16));
  PushStringWords("process");

  ASSERT_TRUE(TokenizeAndExtract().ok());

  EXPECT_EQ(context_.stats_tracker->GetStats(stats::fuchsia_record_read_error),
            2);
  EXPECT_EQ(context_.process_tracker->GetProcessOrNull(100), std::nullopt);
  EXPECT_EQ(context_.process_tracker->GetThreadOrNull(101), std::nullopt);
}

TEST_F(FuchsiaKernelObjectTest, ThreadPidVisibleBeforeKernelObjectTimestamp) {
  // Context switch at t0 = 100 references tid=101 before the timestamped
  // KernelObject at t1 = 500.
  PushContextSwitch(/*ticks=*/100, /*outgoing_tid=*/999, /*incoming_tid=*/101);
  PushThreadKernelObject(/*tid=*/101, /*pid=*/100, "worker_thread",
                         std::nullopt, std::nullopt, /*timestamp_ticks=*/500);

  ASSERT_TRUE(TokenizeAndExtract().ok());
  ExpectZeroErrors();

  EXPECT_EQ(GetThreadPid(101), 100);
  EXPECT_EQ(GetThreadName(101), "worker_thread");

  // Verify the sched_slice at ts=100 is attributed to the utid belonging to
  // pid=100.
  const auto& sched = storage_->sched_slice_table();
  ASSERT_EQ(sched.row_count(), 1u);
  UniqueTid sched_utid = sched[0u].utid();
  auto upid = storage_->thread_table()[sched_utid].upid();
  ASSERT_TRUE(upid.has_value());
  EXPECT_EQ(storage_->process_table()[*upid].pid(), 100);
}
}  // namespace
}  // namespace perfetto::trace_processor
