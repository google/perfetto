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

#include "src/trace_processor/importers/proto/proto_trace_parser_impl.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/string_view.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "perfetto/trace_processor/basic_types.h"
#include "perfetto/trace_processor/trace_blob.h"
#include "perfetto/trace_processor/trace_blob_view.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/args_translation_table.h"
#include "src/trace_processor/importers/common/clock_tracker.h"
#include "src/trace_processor/importers/common/cpu_tracker.h"
#include "src/trace_processor/importers/common/event_tracker.h"
#include "src/trace_processor/importers/common/flow_tracker.h"
#include "src/trace_processor/importers/common/global_metadata_tracker.h"
#include "src/trace_processor/importers/common/global_stats_tracker.h"
#include "src/trace_processor/importers/common/gpu_tracker.h"
#include "src/trace_processor/importers/common/import_logs_tracker.h"
#include "src/trace_processor/importers/common/machine_tracker.h"
#include "src/trace_processor/importers/common/mapping_tracker.h"
#include "src/trace_processor/importers/common/metadata_tracker.h"
#include "src/trace_processor/importers/common/process_track_translation_table.h"
#include "src/trace_processor/importers/common/process_tracker.h"
#include "src/trace_processor/importers/common/profiler_sample_tracker.h"
#include "src/trace_processor/importers/common/slice_tracker.h"
#include "src/trace_processor/importers/common/slice_translation_table.h"
#include "src/trace_processor/importers/common/stack_profile_tracker.h"
#include "src/trace_processor/importers/common/stats_tracker.h"
#include "src/trace_processor/importers/common/trace_diagnostics_tracker.h"
#include "src/trace_processor/importers/common/track_compressor.h"
#include "src/trace_processor/importers/common/track_tracker.h"
#include "src/trace_processor/importers/ftrace/ftrace_sched_event_tracker.h"
#include "src/trace_processor/importers/proto/additional_modules.h"
#include "src/trace_processor/importers/proto/heap_graph_tracker.h"
#include "src/trace_processor/importers/proto/proto_importer_module.h"
#include "src/trace_processor/importers/proto/proto_trace_reader.h"
#include "src/trace_processor/sorter/trace_sorter.h"
#include "src/trace_processor/storage/metadata.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/log_tables_py.h"
#include "src/trace_processor/tables/metadata_tables_py.h"
#include "src/trace_processor/tables/profiler_tables_py.h"
#include "src/trace_processor/tables/slice_tables_py.h"
#include "src/trace_processor/tables/track_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/types/trace_processor_context_ptr.h"
#include "src/trace_processor/types/variadic.h"
#include "src/trace_processor/util/args_utils.h"
#include "src/trace_processor/util/clock_synchronizer.h"
#include "src/trace_processor/util/descriptors.h"
#include "test/gtest_and_gmock.h"

#include "protos/perfetto/common/builtin_clock.pbzero.h"
#include "protos/perfetto/common/perf_events.pbzero.h"
#include "protos/perfetto/common/sys_stats_counters.pbzero.h"
#include "protos/perfetto/common/system_info.pbzero.h"
#include "protos/perfetto/common/trace_attributes.pbzero.h"
#include "protos/perfetto/config/trace_config.pbzero.h"
#include "protos/perfetto/trace/android/packages_list.pbzero.h"
#include "protos/perfetto/trace/android/recovered_trace_info.pbzero.h"
#include "protos/perfetto/trace/chrome/chrome_benchmark_metadata.pbzero.h"
#include "protos/perfetto/trace/chrome/chrome_trace_event.pbzero.h"
#include "protos/perfetto/trace/clock_snapshot.pbzero.h"
#include "protos/perfetto/trace/ftrace/ftrace.pbzero.h"
#include "protos/perfetto/trace/ftrace/ftrace_event.pbzero.h"
#include "protos/perfetto/trace/ftrace/ftrace_event_bundle.pbzero.h"
#include "protos/perfetto/trace/ftrace/generic.pbzero.h"
#include "protos/perfetto/trace/ftrace/power.pbzero.h"
#include "protos/perfetto/trace/ftrace/sched.pbzero.h"
#include "protos/perfetto/trace/ftrace/task.pbzero.h"
#include "protos/perfetto/trace/gpu/vulkan_memory_event.pbzero.h"
#include "protos/perfetto/trace/interned_data/interned_data.pbzero.h"
#include "protos/perfetto/trace/profiling/profile_common.pbzero.h"
#include "protos/perfetto/trace/profiling/profile_packet.pbzero.h"
#include "protos/perfetto/trace/ps/process_tree.pbzero.h"
#include "protos/perfetto/trace/sys_stats/sys_stats.pbzero.h"
#include "protos/perfetto/trace/system_info/cpu_info.pbzero.h"
#include "protos/perfetto/trace/trace.pbzero.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"
#include "protos/perfetto/trace/trace_uuid.pbzero.h"
#include "protos/perfetto/trace/track_event/chrome_thread_descriptor.pbzero.h"
#include "protos/perfetto/trace/track_event/counter_descriptor.pbzero.h"
#include "protos/perfetto/trace/track_event/debug_annotation.pbzero.h"
#include "protos/perfetto/trace/track_event/log_message.pbzero.h"
#include "protos/perfetto/trace/track_event/process_descriptor.pbzero.h"
#include "protos/perfetto/trace/track_event/source_location.pbzero.h"
#include "protos/perfetto/trace/track_event/task_execution.pbzero.h"
#include "protos/perfetto/trace/track_event/thread_descriptor.pbzero.h"
#include "protos/perfetto/trace/track_event/track_descriptor.pbzero.h"
#include "protos/perfetto/trace/track_event/track_event.pbzero.h"
#include "protos/third_party/chromium/chrome_enums.pbzero.h"

namespace perfetto::trace_processor {
namespace {

using ::std::make_pair;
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

namespace {
MATCHER_P(DoubleEq, exp, "Double matcher that satisfies -Wfloat-equal") {
  // The IEEE standard says that any comparison operation involving
  // a NAN must return false.
  double d_exp = exp;
  double d_arg = arg;
  if (std::isnan(d_exp) || std::isnan(d_arg))
    return false;
  return fabs(d_arg - d_exp) < 1e-128;
}
}  // namespace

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

class MockProcessTracker : public ProcessTracker {
 public:
  explicit MockProcessTracker(TraceProcessorContext* context)
      : ProcessTracker(context) {}

  MOCK_METHOD(UniquePid,
              StartNewProcess,
              (std::optional<int64_t> timestamp,
               std::optional<UniquePid> parent_upid,
               int64_t pid,
               StringId process_name,
               ThreadNamePriority priority),
              (override));

  MOCK_METHOD(void,
              SetProcessParent,
              (UniquePid upid,
               UniquePid pupid,
               std::optional<int64_t> timestamp),
              (override));

  MOCK_METHOD(void,
              SetProcessMetadata,
              (UniquePid upid,
               base::StringView process_name,
               base::StringView cmdline),
              (override));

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

class ProtoTraceParserTest : public ::testing::Test {
 public:
  ProtoTraceParserTest() {
    context_.register_additional_proto_modules = &RegisterAdditionalModules;
    storage_ = new TraceStorage();
    context_.storage.reset(storage_);
    context_.machine_tracker.reset(
        new MachineTracker(&context_, kDefaultMachineId));
    context_.track_tracker = std::make_unique<TrackTracker>(&context_);
    context_.args_tracker =
        std::make_unique<ArgsTracker>(context_.storage.get());
    context_.global_metadata_tracker =
        std::make_unique<GlobalMetadataTracker>(context_.storage.get());
    context_.global_stats_tracker =
        std::make_unique<GlobalStatsTracker>(context_.storage.get());
    context_.import_logs_tracker =
        std::make_unique<ImportLogsTracker>(&context_, TraceId(1));
    context_.mapping_tracker.reset(new MappingTracker(&context_));
    context_.trace_state =
        TraceProcessorContextPtr<TraceProcessorContext::TraceState>::MakeRoot(
            TraceProcessorContext::TraceState{TraceId(0)});
    context_.stack_profile_tracker =
        std::make_unique<StackProfileTracker>(&context_);
    context_.args_translation_table.reset(new ArgsTranslationTable(storage_));
    context_.metadata_tracker.reset(new MetadataTracker(&context_));
    context_.cpu_tracker.reset(new CpuTracker(&context_));
    context_.gpu_tracker.reset(new GpuTracker(&context_));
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
    context_.stats_tracker = std::make_unique<StatsTracker>(&context_);
    context_.profiler_sample_tracker =
        std::make_unique<ProfilerSampleTracker>(&context_);
    context_.trace_diagnostics_tracker =
        std::make_unique<TraceDiagnosticsTracker>(&context_);
    context_.flow_tracker = std::make_unique<FlowTracker>(&context_);
    context_.sorter = std::make_unique<TraceSorter>(
        &context_, TraceSorter::SortingMode::kFullSort);
    context_.descriptor_pool_ = std::make_unique<DescriptorPool>();
    context_.uuid_state = std::make_unique<TraceProcessorContext::UuidState>();
    context_.heap_graph_tracker = std::make_unique<HeapGraphTracker>(
        storage_, context_.global_stats_tracker.get());
    context_.trace_diagnostics_tracker =
        std::make_unique<TraceDiagnosticsTracker>(&context_);
    context_.track_compressor.reset(new TrackCompressor(&context_));
    context_.track_group_idx_state =
        std::make_unique<TrackCompressorGroupIdxState>();

    clock_ = context_.clock_tracker.get();
    reader_ = std::make_unique<ProtoTraceReader>(&context_);
  }

  void ResetTraceBuffers() { trace_.Reset(); }

  void SetUp() override { ResetTraceBuffers(); }

  base::Status Tokenize() {
    trace_->Finalize();
    std::vector<uint8_t> trace_bytes = trace_.SerializeAsArray();
    std::unique_ptr<uint8_t[]> raw_trace(new uint8_t[trace_bytes.size()]);
    memcpy(raw_trace.get(), trace_bytes.data(), trace_bytes.size());

    auto status = reader_->Parse(TraceBlobView(
        TraceBlob::TakeOwnership(std::move(raw_trace), trace_bytes.size())));
    if (status.ok()) {
      status = reader_->OnPushDataToSorter();
    }
    if (status.ok()) {
      reader_->OnEventsFullyExtracted();
    }

    ResetTraceBuffers();
    return status;
  }

  bool HasArg(ArgSetId set_id, StringId key_id, Variadic value) {
    const auto& args = storage_->arg_table();
    auto cursor = args.CreateCursor({
        dataframe::FilterSpec{
            tables::ArgTable::ColumnIndex::arg_set_id,
            0,
            dataframe::Eq{},
            std::nullopt,
        },
        dataframe::FilterSpec{
            tables::ArgTable::ColumnIndex::key,
            1,
            dataframe::Eq{},
            std::nullopt,
        },
    });
    cursor.SetFilterValueUnchecked(0, set_id);
    cursor.SetFilterValueUnchecked(1, storage_->GetString(key_id).data());

    bool found = false;
    for (cursor.Execute(); !cursor.Eof(); cursor.Next()) {
      EXPECT_EQ(cursor.flat_key(), key_id);
      if (GetArgValue(*storage_, cursor) == value) {
        found = true;
        break;
      }
    }
    return found;
  }

 protected:
  protos::pbzero::VulkanMemoryEvent* PopulateVulkanMemoryEvent(
      protos::pbzero::TracePacket* packet,
      int64_t ts,
      protos::pbzero::VulkanMemoryEvent::Source source,
      protos::pbzero::VulkanMemoryEvent::Operation op,
      uint64_t dm,
      uint64_t obj,
      uint64_t size,
      uint32_t pid) {
    packet->set_timestamp(static_cast<uint64_t>(ts));
    auto* ev = packet->set_vulkan_memory_event();
    ev->set_source(source);
    ev->set_operation(op);
    ev->set_timestamp(ts);
    ev->set_pid(pid);
    if (dm != 0) {
      ev->set_device_memory(dm);
    }
    if (obj != 0) {
      ev->set_object_handle(obj);
    }
    ev->set_memory_size(size);
    return ev;
  }

  protos::pbzero::VulkanMemoryEvent* AddVulkanMemoryEvent(
      int64_t ts,
      protos::pbzero::VulkanMemoryEvent::Source source,
      protos::pbzero::VulkanMemoryEvent::Operation op,
      uint64_t dm,
      uint64_t obj,
      uint64_t size,
      uint32_t pid = 42,
      uint32_t sequence_id = 0) {
    auto* packet = trace_->add_packet();
    if (sequence_id != 0) {
      packet->set_trusted_packet_sequence_id(sequence_id);
    }
    return PopulateVulkanMemoryEvent(packet, ts, source, op, dm, obj, size,
                                     pid);
  }

  protos::pbzero::VulkanMemoryEvent* AddVulkanMemoryEventWithKeys(
      int64_t ts,
      protos::pbzero::VulkanMemoryEvent::Source source,
      protos::pbzero::VulkanMemoryEvent::Operation op,
      uint64_t dm,
      uint64_t obj,
      uint64_t size,
      const std::vector<std::pair<uint64_t, const char*>>& keys,
      uint32_t pid = 42,
      uint32_t sequence_id = 1) {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(sequence_id);
    packet->set_sequence_flags(1);
    auto* idata = packet->set_interned_data();
    for (const auto& [iid, str] : keys) {
      auto* k = idata->add_vulkan_memory_keys();
      k->set_iid(iid);
      k->set_str(str);
    }
    return PopulateVulkanMemoryEvent(packet, ts, source, op, dm, obj, size,
                                     pid);
  }

  std::string VulkanClusterAt(uint32_t row) {
    auto id =
        context_.storage->vulkan_memory_allocations_table()[row].cluster();
    EXPECT_TRUE(id.has_value());
    return id ? context_.storage->GetString(*id).ToStdString() : "";
  }

  void CaptureVulkanCounters(
      std::vector<std::tuple<int64_t, std::string, double>>* counters,
      std::vector<std::string> prefixes = {}) {
    ON_CALL(*event_, PushCounter(_, _, _))
        .WillByDefault([this, counters, prefixes = std::move(prefixes)](
                           int64_t ts, double val, TrackId track_id) {
          auto name_id = context_.storage->track_table()[track_id.value].name();
          auto name = context_.storage->GetString(name_id).ToStdString();
          if (prefixes.empty() ||
              std::any_of(prefixes.begin(), prefixes.end(),
                          [&name](const std::string& prefix) {
                            return base::StartsWith(name, prefix);
                          })) {
            counters->emplace_back(ts, std::move(name), val);
          }
          return std::nullopt;
        });
  }

  std::optional<UniquePid> TrackUpid(TrackId track_id) {
    auto dim_set_id =
        context_.storage->track_table()[track_id.value].dimension_arg_set_id();
    if (!dim_set_id.has_value()) {
      return std::nullopt;
    }
    ArgExtractor args_cursor(context_.storage->arg_table());
    uint32_t arg_row = args_cursor.Get(*dim_set_id, "upid");
    if (arg_row == std::numeric_limits<uint32_t>::max()) {
      return std::nullopt;
    }
    Variadic upid = GetArgValue(*context_.storage, args_cursor.cursor());
    return upid.type == Variadic::Type::kInt
               ? std::optional<UniquePid>(
                     static_cast<UniquePid>(upid.int_value))
               : std::nullopt;
  }

  protozero::HeapBuffered<protos::pbzero::Trace> trace_;
  TraceProcessorContext context_;
  std::unique_ptr<ClockSynchronizer> primary_sync_;
  MockEventTracker* event_;
  MockSchedEventTracker* sched_;
  MockProcessTracker* process_;
  ClockTracker* clock_;
  TraceStorage* storage_;
  std::unique_ptr<ProtoTraceReader> reader_;
};

// TODO(eseckler): Refactor these into a new file for ftrace tests.

TEST_F(ProtoTraceParserTest, LoadSingleEvent) {
  auto* bundle = trace_->add_packet()->set_ftrace_events();
  bundle->set_cpu(10);

  auto* event = bundle->add_event();
  event->set_timestamp(1000);
  event->set_pid(12);

  static const char kProc1Name[] = "proc1";
  static const char kProc2Name[] = "proc2";
  auto* sched_switch = event->set_sched_switch();
  sched_switch->set_prev_pid(10);
  sched_switch->set_prev_comm(kProc2Name);
  sched_switch->set_prev_prio(256);
  sched_switch->set_prev_state(32);
  sched_switch->set_next_comm(kProc1Name);
  sched_switch->set_next_pid(100);
  sched_switch->set_next_prio(1024);

  EXPECT_CALL(*sched_,
              PushSchedSwitch(10, 1000, 10, base::StringView(kProc2Name), 256,
                              32, 100, base::StringView(kProc1Name), 1024));
  Tokenize();
  context_.sorter->ExtractEventsForced();
}

TEST_F(ProtoTraceParserTest, LoadEventsIntoFtraceEvent) {
  auto* bundle = trace_->add_packet()->set_ftrace_events();
  bundle->set_cpu(10);

  // This event is unknown and will only appear in
  // raw events table.
  auto* event = bundle->add_event();
  event->set_timestamp(1000);
  event->set_pid(12);
  auto* task = event->set_task_newtask();
  task->set_pid(123);
  static const char task_newtask[] = "task_newtask";
  task->set_comm(task_newtask);
  task->set_clone_flags(12);
  task->set_oom_score_adj(15);

  // This event has specific parsing logic, but will
  // also appear in raw events table.
  event = bundle->add_event();
  event->set_timestamp(1001);
  event->set_pid(12);
  auto* print = event->set_print();
  print->set_ip(20);
  static const char buf_value[] = "This is a print event";
  print->set_buf(buf_value);

  EXPECT_CALL(
      *process_,
      StartNewProcess(std::optional<int64_t>{1000}, std::optional<UniquePid>{},
                      123L, testing::_, ThreadNamePriority::kFtrace));

  Tokenize();
  context_.sorter->ExtractEventsForced();

  const auto& raw = context_.storage->ftrace_event_table();
  ASSERT_EQ(raw.row_count(), 2u);
  const auto& args = context_.storage->arg_table();
  ASSERT_EQ(args.row_count(), 6u);
  // Order is by row and then in the same order as encountered in the trace.
  std::vector<std::string> expected_keys;
  for (uint32_t i = 0; i < args.row_count(); i++) {
    expected_keys.push_back(
        context_.storage->GetString(args[i].key()).ToStdString());
  }
  ASSERT_THAT(expected_keys,
              testing::ElementsAre("pid", "comm", "clone_flags",
                                   "oom_score_adj", "ip", "buf"));
  ASSERT_EQ(args[0].int_value(), 123);
  ASSERT_EQ(context_.storage->GetString(args[1].string_value()), task_newtask);
  ASSERT_EQ(args[2].int_value(), 12);
  ASSERT_EQ(args[3].int_value(), 15);
  ASSERT_EQ(args[4].int_value(), 20);
  ASSERT_EQ(context_.storage->GetString(args[5].string_value()), buf_value);

  // TODO(hjd): Add test ftrace event with all field types
  // and test here.
}

TEST_F(ProtoTraceParserTest, LoadGenericFtrace) {
  auto* packet = trace_->add_packet();
  packet->set_timestamp(100);

  auto* bundle = packet->set_ftrace_events();
  bundle->set_cpu(4);

  auto* ftrace = bundle->add_event();
  ftrace->set_timestamp(100);
  ftrace->set_pid(10);

  auto* generic = ftrace->set_generic();
  generic->set_event_name("Test");

  auto* field = generic->add_field();
  field->set_name("meta1");
  field->set_str_value("value1");

  field = generic->add_field();
  field->set_name("meta2");
  field->set_int_value(-2);

  field = generic->add_field();
  field->set_name("meta3");
  field->set_uint_value(3);

  Tokenize();
  context_.sorter->ExtractEventsForced();

  const auto& raw = storage_->ftrace_event_table();

  ASSERT_EQ(raw.row_count(), 1u);
  ASSERT_EQ(raw[raw.row_count() - 1].ts(), 100);
  ASSERT_EQ(storage_->thread_table()[raw[raw.row_count() - 1].utid()].tid(),
            10u);
  ASSERT_EQ(storage_->GetString(raw[raw.row_count() - 1].name()), "Test");

  auto set_id = raw[raw.row_count() - 1].arg_set_id();

  const auto& args = storage_->arg_table();
  auto cursor = args.CreateCursor({
      dataframe::FilterSpec{
          tables::ArgTable::ColumnIndex::arg_set_id,
          0,
          dataframe::Eq{},
          std::nullopt,
      },
  });
  cursor.SetFilterValueUnchecked(0, set_id);
  cursor.Execute();
  ASSERT_FALSE(cursor.Eof());

  ASSERT_EQ(storage_->GetString(cursor.key()), "meta1");
  ASSERT_EQ(storage_->GetString(cursor.string_value()), "value1");
  cursor.Next();
  ASSERT_FALSE(cursor.Eof());

  ASSERT_EQ(storage_->GetString(cursor.key()), "meta2");
  ASSERT_EQ(cursor.int_value(), -2);
  cursor.Next();
  ASSERT_FALSE(cursor.Eof());

  ASSERT_EQ(storage_->GetString(cursor.key()), "meta3");
  ASSERT_EQ(cursor.int_value(), 3);
  cursor.Next();
  ASSERT_TRUE(cursor.Eof());
}

TEST_F(ProtoTraceParserTest, LoadMultipleEvents) {
  auto* bundle = trace_->add_packet()->set_ftrace_events();
  bundle->set_cpu(10);

  auto* event = bundle->add_event();
  event->set_timestamp(1000);
  event->set_pid(12);

  static const char kProcName1[] = "proc1";
  static const char kProcName2[] = "proc2";
  auto* sched_switch = event->set_sched_switch();
  sched_switch->set_prev_pid(10);
  sched_switch->set_prev_comm(kProcName2);
  sched_switch->set_prev_prio(256);
  sched_switch->set_prev_state(32);
  sched_switch->set_next_comm(kProcName1);
  sched_switch->set_next_pid(100);
  sched_switch->set_next_prio(1024);

  event = bundle->add_event();
  event->set_timestamp(1001);
  event->set_pid(12);

  sched_switch = event->set_sched_switch();
  sched_switch->set_prev_pid(100);
  sched_switch->set_prev_comm(kProcName1);
  sched_switch->set_prev_prio(256);
  sched_switch->set_prev_state(32);
  sched_switch->set_next_comm(kProcName2);
  sched_switch->set_next_pid(10);
  sched_switch->set_next_prio(512);

  EXPECT_CALL(*sched_,
              PushSchedSwitch(10, 1000, 10, base::StringView(kProcName2), 256,
                              32, 100, base::StringView(kProcName1), 1024));

  EXPECT_CALL(*sched_,
              PushSchedSwitch(10, 1001, 100, base::StringView(kProcName1), 256,
                              32, 10, base::StringView(kProcName2), 512));

  Tokenize();
  context_.sorter->ExtractEventsForced();
}

TEST_F(ProtoTraceParserTest, LoadMultiplePackets) {
  auto* bundle = trace_->add_packet()->set_ftrace_events();
  bundle->set_cpu(10);

  auto* event = bundle->add_event();
  event->set_timestamp(1000);
  event->set_pid(12);

  static const char kProcName1[] = "proc1";
  static const char kProcName2[] = "proc2";
  auto* sched_switch = event->set_sched_switch();
  sched_switch->set_prev_pid(10);
  sched_switch->set_prev_comm(kProcName2);
  sched_switch->set_prev_prio(256);
  sched_switch->set_prev_state(32);
  sched_switch->set_next_comm(kProcName1);
  sched_switch->set_next_pid(100);
  sched_switch->set_next_prio(1024);

  bundle = trace_->add_packet()->set_ftrace_events();
  bundle->set_cpu(10);

  event = bundle->add_event();
  event->set_timestamp(1001);
  event->set_pid(12);

  sched_switch = event->set_sched_switch();
  sched_switch->set_prev_pid(100);
  sched_switch->set_prev_comm(kProcName1);
  sched_switch->set_prev_prio(256);
  sched_switch->set_prev_state(32);
  sched_switch->set_next_comm(kProcName2);
  sched_switch->set_next_pid(10);
  sched_switch->set_next_prio(512);

  EXPECT_CALL(*sched_,
              PushSchedSwitch(10, 1000, 10, base::StringView(kProcName2), 256,
                              32, 100, base::StringView(kProcName1), 1024));

  EXPECT_CALL(*sched_,
              PushSchedSwitch(10, 1001, 100, base::StringView(kProcName1), 256,
                              32, 10, base::StringView(kProcName2), 512));
  Tokenize();
  context_.sorter->ExtractEventsForced();
}

TEST_F(ProtoTraceParserTest, RepeatedLoadSinglePacket) {
  auto* bundle = trace_->add_packet()->set_ftrace_events();
  bundle->set_cpu(10);
  auto* event = bundle->add_event();
  event->set_timestamp(1000);
  event->set_pid(12);
  static const char kProcName1[] = "proc1";
  static const char kProcName2[] = "proc2";
  auto* sched_switch = event->set_sched_switch();
  sched_switch->set_prev_pid(10);
  sched_switch->set_prev_comm(kProcName2);
  sched_switch->set_prev_prio(256);
  sched_switch->set_prev_state(32);
  sched_switch->set_next_comm(kProcName1);
  sched_switch->set_next_pid(100);
  sched_switch->set_next_prio(1024);
  EXPECT_CALL(*sched_,
              PushSchedSwitch(10, 1000, 10, base::StringView(kProcName2), 256,
                              32, 100, base::StringView(kProcName1), 1024));
  Tokenize();
  context_.sorter->ExtractEventsForced();

  bundle = trace_->add_packet()->set_ftrace_events();
  bundle->set_cpu(10);
  event = bundle->add_event();
  event->set_timestamp(1001);
  event->set_pid(12);
  sched_switch = event->set_sched_switch();
  sched_switch->set_prev_pid(100);
  sched_switch->set_prev_comm(kProcName1);
  sched_switch->set_prev_prio(256);
  sched_switch->set_prev_state(32);
  sched_switch->set_next_comm(kProcName2);
  sched_switch->set_next_pid(10);
  sched_switch->set_next_prio(512);

  EXPECT_CALL(*sched_,
              PushSchedSwitch(10, 1001, 100, base::StringView(kProcName1), 256,
                              32, 10, base::StringView(kProcName2), 512));
  Tokenize();
  context_.sorter->ExtractEventsForced();
}

TEST_F(ProtoTraceParserTest, LoadCpuFreq) {
  auto* bundle = trace_->add_packet()->set_ftrace_events();
  bundle->set_cpu(12);
  auto* event = bundle->add_event();
  event->set_timestamp(1000);
  event->set_pid(12);
  auto* cpu_freq = event->set_cpu_frequency();
  cpu_freq->set_cpu_id(10);
  cpu_freq->set_state(2000);

  EXPECT_CALL(*event_, PushCounter(1000, DoubleEq(2000), TrackId{0}));
  Tokenize();
  context_.sorter->ExtractEventsForced();

  auto dim_set_id = context_.storage->track_table()[0].dimension_arg_set_id();
  ASSERT_TRUE(dim_set_id.has_value());
  ArgExtractor args_cursor(context_.storage->arg_table());
  uint32_t row = args_cursor.Get(*dim_set_id, "cpu");
  ASSERT_NE(row, std::numeric_limits<uint32_t>::max());
  Variadic cpu = GetArgValue(*context_.storage, args_cursor.cursor());
  EXPECT_EQ(cpu.int_value, 10u);
}

TEST_F(ProtoTraceParserTest, LoadCpuFreqKHz) {
  auto* packet = trace_->add_packet();
  uint64_t ts = 1000;
  packet->set_timestamp(ts);
  auto* bundle = packet->set_sys_stats();
  bundle->add_cpufreq_khz(2650000u);
  bundle->add_cpufreq_khz(3698200u);

  EXPECT_CALL(*event_, PushCounter(static_cast<int64_t>(ts), DoubleEq(2650000u),
                                   TrackId{0u}));
  EXPECT_CALL(*event_, PushCounter(static_cast<int64_t>(ts), DoubleEq(3698200u),
                                   TrackId{1u}));
  Tokenize();
  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(context_.storage->track_table().row_count(), 2u);

  auto track_row = context_.storage->track_table()[TrackId(0)];
  EXPECT_EQ(context_.storage->GetString(track_row.name()), "cpufreq");
  ArgExtractor args_cursor(context_.storage->arg_table());
  uint32_t arg_row =
      args_cursor.Get(track_row.dimension_arg_set_id().value(), "cpu");
  ASSERT_NE(arg_row, std::numeric_limits<uint32_t>::max());
  Variadic cpu = GetArgValue(*context_.storage, args_cursor.cursor());
  ASSERT_EQ(cpu.type, Variadic::Type::kInt);
  EXPECT_EQ(cpu.uint_value, 0u);

  track_row = context_.storage->track_table()[TrackId(1)];
  arg_row = args_cursor.Get(track_row.dimension_arg_set_id().value(), "cpu");
  ASSERT_NE(arg_row, std::numeric_limits<uint32_t>::max());
  cpu = GetArgValue(*context_.storage, args_cursor.cursor());
  ASSERT_EQ(cpu.type, Variadic::Type::kInt);
  EXPECT_EQ(cpu.uint_value, 1u);
}

TEST_F(ProtoTraceParserTest, LoadCpuIdleStats) {
  auto* packet = trace_->add_packet();
  uint64_t ts = 1000;
  packet->set_timestamp(ts);
  auto* bundle = packet->set_sys_stats();
  auto* cpuidle_state = bundle->add_cpuidle_state();
  cpuidle_state->set_cpu_id(0);
  auto* cpuidle_state_entry = cpuidle_state->add_cpuidle_state_entry();
  cpuidle_state_entry->set_state("mock_state0");
  cpuidle_state_entry->set_duration_us(20000);
  EXPECT_CALL(*event_, PushCounter(static_cast<int64_t>(ts),
                                   static_cast<double>(20000), TrackId{0u}));
  Tokenize();
  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(context_.storage->track_table().row_count(), 1u);
}

TEST_F(ProtoTraceParserTest, LoadGpuFreqStats) {
  auto* packet = trace_->add_packet();
  uint64_t ts = 1000;
  packet->set_timestamp(ts);
  auto* bundle = packet->set_sys_stats();
  bundle->add_gpufreq_mhz(300);
  EXPECT_CALL(*event_, PushCounter(static_cast<int64_t>(ts),
                                   static_cast<double>(300), TrackId{0u}));
  Tokenize();
  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(context_.storage->track_table().row_count(), 1u);
}

TEST_F(ProtoTraceParserTest, LoadVulkanMemoryEventNativeOffsetAndTid) {
  auto* packet1 = trace_->add_packet();
  packet1->set_timestamp(1000);
  auto* event1 = packet1->set_vulkan_memory_event();
  event1->set_source(protos::pbzero::VulkanMemoryEvent::SOURCE_IMAGE);
  event1->set_operation(protos::pbzero::VulkanMemoryEvent::OP_BIND);
  event1->set_timestamp(1000);
  event1->set_pid(42);
  event1->set_device_memory(0x1000);
  event1->set_object_handle(0x2000);
  event1->set_memory_size(4096);
  event1->set_offset(512);
  event1->set_tid(43);

  auto* packet2 = trace_->add_packet();
  packet2->set_timestamp(2000);
  auto* event2 = packet2->set_vulkan_memory_event();
  event2->set_source(protos::pbzero::VulkanMemoryEvent::SOURCE_DEVICE_MEMORY);
  event2->set_operation(protos::pbzero::VulkanMemoryEvent::OP_CREATE);
  event2->set_timestamp(2000);
  event2->set_pid(42);
  event2->set_device_memory(0x1000);
  event2->set_object_handle(0x1000);
  event2->set_memory_size(8192);
  // Explicit tid=0 should be ignored rather than polluting thread(tid=0).
  event2->set_tid(0);

  auto* packet3 = trace_->add_packet();
  packet3->set_timestamp(3000);
  auto* event3 = packet3->set_vulkan_memory_event();
  event3->set_source(protos::pbzero::VulkanMemoryEvent::SOURCE_BUFFER);
  event3->set_operation(protos::pbzero::VulkanMemoryEvent::OP_BIND);
  event3->set_timestamp(3000);
  event3->set_pid(42);
  event3->set_device_memory(0x1000);
  event3->set_object_handle(0x3000);
  event3->set_memory_size(1024);
  // Explicit offset=0 must still populate offset (as distinct from absent).
  event3->set_offset(0);

  auto* packet4 = trace_->add_packet();
  packet4->set_timestamp(4000);
  auto* event4 = packet4->set_vulkan_memory_event();
  event4->set_source(protos::pbzero::VulkanMemoryEvent::SOURCE_DRIVER);
  event4->set_operation(protos::pbzero::VulkanMemoryEvent::OP_CREATE);
  event4->set_timestamp(4000);
  event4->set_memory_size(256);
  // Missing pid (or pid=0) must use GetOrCreateThread instead of UpdateThread.
  event4->set_tid(55);

  auto* packet5 = trace_->add_packet();
  packet5->set_timestamp(5000);
  auto* event5 = packet5->set_vulkan_memory_event();
  event5->set_source(protos::pbzero::VulkanMemoryEvent::SOURCE_DRIVER);
  event5->set_operation(protos::pbzero::VulkanMemoryEvent::OP_CREATE);
  event5->set_timestamp(5000);
  event5->set_pid(0);
  event5->set_memory_size(128);
  event5->set_tid(56);

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(3)
      .WillRepeatedly(Return(1u));
  EXPECT_CALL(*process_, GetOrCreateProcess(0))
      .Times(2)
      .WillRepeatedly(Return(0u));
  EXPECT_CALL(*process_, UpdateThread(43, 42)).WillOnce(Return(7u));
  EXPECT_CALL(*process_, UpdateThread(55, _)).Times(0);
  EXPECT_CALL(*process_, UpdateThread(56, _)).Times(0);

  Tokenize();
  context_.sorter->ExtractEventsForced();

  const auto& allocs = context_.storage->vulkan_memory_allocations_table();
  ASSERT_EQ(allocs.row_count(), 5u);
  EXPECT_EQ(allocs[0].offset(), 512);
  EXPECT_EQ(allocs[0].utid(), std::optional<UniqueTid>(7u));
  EXPECT_EQ(allocs[1].offset(), std::nullopt);
  EXPECT_EQ(allocs[1].utid(), std::nullopt);
  EXPECT_EQ(allocs[2].offset(), 0);
  EXPECT_EQ(allocs[2].utid(), std::nullopt);
  ASSERT_TRUE(allocs[3].utid().has_value());
  EXPECT_EQ(context_.storage->thread_table()[*allocs[3].utid()].tid(), 55);
  EXPECT_EQ(context_.storage->thread_table()[*allocs[3].utid()].upid(),
            std::nullopt);
  ASSERT_TRUE(allocs[4].utid().has_value());
  EXPECT_EQ(context_.storage->thread_table()[*allocs[4].utid()].tid(), 56);
  EXPECT_EQ(context_.storage->thread_table()[*allocs[4].utid()].upid(),
            std::nullopt);
}

TEST_F(ProtoTraceParserTest, LoadVulkanMemoryEventClusteringFromFlags) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  // Block 0x1000: HOST_VISIBLE (0x2)
  AddVulkanMemoryEvent(1000, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1000,
                       0x1000, 16 * 1024 * 1024)
      ->set_memory_property_flags(0x2);
  // Staging buffer (TRANSFER_SRC = 0x1) bound into HOST_VISIBLE block.
  AddVulkanMemoryEvent(1100, VME::SOURCE_BUFFER, VME::OP_BIND, 0x1000, 0x2001,
                       4096)
      ->set_usage_flags(0x1);
  // Geometry buffer (VERTEX_BUFFER | TRANSFER_DST = 0x82) into same block.
  AddVulkanMemoryEvent(1200, VME::SOURCE_BUFFER, VME::OP_BIND, 0x1000, 0x2002,
                       8192)
      ->set_usage_flags(0x82);
  // Block 0x3000: LAZILY_ALLOCATED (0x10)
  AddVulkanMemoryEvent(1300, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x3000,
                       0x3000, 4 * 1024 * 1024)
      ->set_memory_property_flags(0x10);
  // Image (COLOR_ATTACHMENT | SAMPLED = 0x14) in lazily allocated block.
  AddVulkanMemoryEvent(1400, VME::SOURCE_IMAGE, VME::OP_BIND, 0x3000, 0x4001,
                       2 * 1024 * 1024)
      ->set_usage_flags(0x14);
  // Unattributed driver allocation.
  AddVulkanMemoryEvent(1500, VME::SOURCE_DRIVER, VME::OP_CREATE, 0x9001, 0,
                       1024);

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(6)
      .WillRepeatedly(Return(1u));

  Tokenize();
  context_.sorter->ExtractEventsForced();

  ASSERT_EQ(context_.storage->vulkan_memory_allocations_table().row_count(),
            6u);
  EXPECT_EQ(VulkanClusterAt(0), "unbound_memory");
  EXPECT_EQ(VulkanClusterAt(1), "staging_transfer");
  EXPECT_EQ(VulkanClusterAt(2), "geometry_mesh");
  EXPECT_EQ(VulkanClusterAt(3), "unbound_memory");
  EXPECT_EQ(VulkanClusterAt(4), "transient_memoryless");
  EXPECT_EQ(VulkanClusterAt(5), "driver");
}

TEST_F(ProtoTraceParserTest,
       LoadVulkanMemoryEventLiveHandleReuseResetsLegacyCounters) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  // Block 0x1000 created on memory_type 1 with 1000 bytes, bound to buffer
  // 0x2001.
  AddVulkanMemoryEvent(1000, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1000,
                       0x1000, 1000)
      ->set_memory_type(1);
  {
    auto* ev = AddVulkanMemoryEvent(1100, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x1000, 0x2001, 400);
    ev->set_memory_type(1);
    ev->set_usage_flags(0x80);
  }
  // Reusing live handle 0x1000 without OP_DESTROY must retire old block and
  // its bound buffer across both usage and legacy allocation/bind counters.
  AddVulkanMemoryEvent(1200, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1000,
                       0x1000, 700)
      ->set_memory_type(2);
  // Driver alloc handle 0x9001 created under COMMAND, overwritten under OBJECT.
  AddVulkanMemoryEvent(1300, VME::SOURCE_DRIVER, VME::OP_CREATE, 0x9001, 0, 500)
      ->set_allocation_scope(VME::SCOPE_COMMAND);
  AddVulkanMemoryEvent(1400, VME::SOURCE_DRIVER, VME::OP_CREATE, 0x9001, 0, 300)
      ->set_allocation_scope(VME::SCOPE_OBJECT);

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(5)
      .WillRepeatedly(Return(1u));

  std::vector<std::tuple<int64_t, std::string, double>> counters;
  CaptureVulkanCounters(&counters);

  Tokenize();
  context_.sorter->ExtractEventsForced();

  EXPECT_THAT(
      counters,
      testing::ElementsAre(
          std::make_tuple(1000, "vulkan.mem.device.memory.type.1.allocation",
                          1000.0),
          std::make_tuple(1000, "vulkan.mem.app.usage.unbound_memory", 1000.0),
          std::make_tuple(1100, "vulkan.mem.device.memory.type.1.bind", 400.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.geometry_mesh", 400.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.unbound_memory", 600.0),
          std::make_tuple(1200, "vulkan.mem.device.memory.type.1.allocation",
                          0.0),
          std::make_tuple(1200, "vulkan.mem.device.memory.type.2.allocation",
                          700.0),
          std::make_tuple(1200, "vulkan.mem.device.memory.type.1.bind", 0.0),
          std::make_tuple(1200, "vulkan.mem.app.usage.unbound_memory", 700.0),
          std::make_tuple(1200, "vulkan.mem.app.usage.geometry_mesh", 0.0),
          std::make_tuple(1300, "vulkan.mem.driver.scope.COMMAND", 500.0),
          std::make_tuple(1300, "vulkan.mem.driver.usage.driver", 500.0),
          std::make_tuple(1400, "vulkan.mem.driver.scope.COMMAND", 0.0),
          std::make_tuple(1400, "vulkan.mem.driver.scope.OBJECT", 300.0),
          std::make_tuple(1400, "vulkan.mem.driver.usage.driver", 300.0)));
}

TEST_F(ProtoTraceParserTest, LoadVulkanMemoryEventCountersOverlapAndFallback) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  // Interned annotation keys/values for legacy fallback & offset/object_type.
  AddVulkanMemoryEventWithKeys(
      900, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1000, 0x1000, 1000,
      {{1, "offset"}, {2, "object_type"}, {3, "cluster"}, {4, "geometry_mesh"}})
      ->set_memory_property_flags(0x2);
  // Bind A at [100, 600) (500 bytes, TRANSFER_SRC on HOST_VISIBLE block), using
  // native offset field.
  {
    auto* ev = AddVulkanMemoryEvent(1000, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x1000, 0x2001, 500, 42, 1);
    ev->set_offset(100);
    ev->set_usage_flags(0x1);
  }
  // Overlapping Bind B at [300, 800) (500 bytes); union coverage = [100, 800) =
  // 700, unbound = 300.
  {
    auto* ev = AddVulkanMemoryEvent(1100, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x1000, 0x2002, 500, 42, 1);
    auto* ann_off = ev->add_annotations();
    ann_off->set_key_iid(1);
    ann_off->set_int_value(300);
    auto* ann_cl = ev->add_annotations();
    ann_cl->set_key_iid(3);
    ann_cl->set_string_iid(4);
  }
  // Destroy Bind A -> union drops to [300, 800) = 500, unbound rises to 500.
  AddVulkanMemoryEvent(1200, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0x1000,
                       0x2001, 500, 42, 1);
  // Destroy Bind B -> unbound returns to 1000.
  AddVulkanMemoryEvent(1300, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0x1000,
                       0x2002, 500, 42, 1);
  // Re-create same device_memory handle without memory_property_flags; flags
  // must reset to 0.
  AddVulkanMemoryEvent(1400, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1000,
                       0x1000, 2000, 42, 1);
  {
    auto* ev = AddVulkanMemoryEvent(1500, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x1000, 0x2003, 256, 42, 1);
    ev->set_usage_flags(0x1);
  }
  // Driver allocation with VK_OBJECT_TYPE_IMAGE (10) and SAMPLED (0x4) ->
  // static_texture, then destroy.
  {
    auto* ev = AddVulkanMemoryEvent(1600, VME::SOURCE_DRIVER, VME::OP_CREATE,
                                    0x9001, 0, 2048, 42, 1);
    ev->set_usage_flags(0x4);
    auto* ann = ev->add_annotations();
    ann->set_key_iid(2);
    ann->set_int_value(10);
  }
  AddVulkanMemoryEvent(1700, VME::SOURCE_DRIVER, VME::OP_DESTROY, 0x9001, 0,
                       2048, 42, 1);

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(9)
      .WillRepeatedly(Return(1u));

  std::vector<std::tuple<int64_t, std::string, double>> counters;
  CaptureVulkanCounters(&counters,
                        {"vulkan.mem.app.usage.", "vulkan.mem.driver.usage."});

  Tokenize();
  context_.sorter->ExtractEventsForced();

  ASSERT_EQ(context_.storage->vulkan_memory_allocations_table().row_count(),
            9u);
  EXPECT_EQ(VulkanClusterAt(2), "geometry_mesh");
  EXPECT_EQ(VulkanClusterAt(3), "staging_transfer");
  // Mem flags reset on OP_CREATE reuse: TRANSFER_SRC without HOST_VISIBLE is
  // general_buffer.
  EXPECT_EQ(VulkanClusterAt(6), "general_buffer");
  EXPECT_EQ(VulkanClusterAt(7), "static_texture");
  EXPECT_EQ(VulkanClusterAt(8), "static_texture");

  EXPECT_THAT(
      counters,
      testing::ElementsAre(
          std::make_tuple(900, "vulkan.mem.app.usage.unbound_memory", 1000.0),
          std::make_tuple(1000, "vulkan.mem.app.usage.staging_transfer", 500.0),
          std::make_tuple(1000, "vulkan.mem.app.usage.unbound_memory", 500.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.geometry_mesh", 500.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.unbound_memory", 300.0),
          std::make_tuple(1200, "vulkan.mem.app.usage.staging_transfer", 0.0),
          std::make_tuple(1200, "vulkan.mem.app.usage.unbound_memory", 500.0),
          std::make_tuple(1300, "vulkan.mem.app.usage.geometry_mesh", 0.0),
          std::make_tuple(1300, "vulkan.mem.app.usage.unbound_memory", 1000.0),
          std::make_tuple(1400, "vulkan.mem.app.usage.unbound_memory", 2000.0),
          std::make_tuple(1500, "vulkan.mem.app.usage.general_buffer", 256.0),
          std::make_tuple(1500, "vulkan.mem.app.usage.unbound_memory", 1744.0),
          std::make_tuple(1600, "vulkan.mem.driver.usage.static_texture",
                          2048.0),
          std::make_tuple(1700, "vulkan.mem.driver.usage.static_texture",
                          0.0)));
}

TEST_F(ProtoTraceParserTest, LoadVulkanMemoryEventFreedBlockReleasesBindings) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  AddVulkanMemoryEvent(1000, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1000,
                       0x1000, 1000)
      ->set_memory_type(1);
  {
    auto* ev = AddVulkanMemoryEvent(1100, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x1000, 0x2001, 400);
    ev->set_memory_type(1);
    ev->set_usage_flags(0x80);
  }
  // The block is freed while the buffer is still bound to it.
  AddVulkanMemoryEvent(1200, VME::SOURCE_DEVICE_MEMORY, VME::OP_DESTROY, 0x1000,
                       0x1000, 1000)
      ->set_memory_type(1);
  // A new block reuses the handle: the old binding must not cover it.
  AddVulkanMemoryEvent(1300, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1000,
                       0x1000, 1000)
      ->set_memory_type(1);
  // Destroying the buffer later must not change the totals again.
  AddVulkanMemoryEvent(1400, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0x1000,
                       0x2001, 400)
      ->set_memory_type(1);

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(5)
      .WillRepeatedly(Return(1u));

  std::vector<std::tuple<int64_t, std::string, double>> counters;
  CaptureVulkanCounters(
      &counters, {"vulkan.mem.app.usage.", "vulkan.mem.device.memory.type."});

  Tokenize();
  context_.sorter->ExtractEventsForced();

  EXPECT_THAT(
      counters,
      testing::ElementsAre(
          std::make_tuple(1000, "vulkan.mem.device.memory.type.1.allocation",
                          1000.0),
          std::make_tuple(1000, "vulkan.mem.app.usage.unbound_memory", 1000.0),
          std::make_tuple(1100, "vulkan.mem.device.memory.type.1.bind", 400.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.geometry_mesh", 400.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.unbound_memory", 600.0),
          std::make_tuple(1200, "vulkan.mem.device.memory.type.1.allocation",
                          0.0),
          std::make_tuple(1200, "vulkan.mem.device.memory.type.1.bind", 0.0),
          std::make_tuple(1200, "vulkan.mem.app.usage.unbound_memory", 0.0),
          std::make_tuple(1200, "vulkan.mem.app.usage.geometry_mesh", 0.0),
          std::make_tuple(1300, "vulkan.mem.device.memory.type.1.allocation",
                          1000.0),
          std::make_tuple(1300, "vulkan.mem.app.usage.unbound_memory",
                          1000.0)));
}

TEST_F(ProtoTraceParserTest, LoadVulkanMemoryEventMultiProcessIsolation) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  // Two processes using identical device_memory, object_handle, and driver
  // handles must maintain isolated legacy and usage counters.
  AddVulkanMemoryEvent(1000, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1000,
                       0x1000, 1000, /*pid=*/42)
      ->set_memory_type(1);
  AddVulkanMemoryEvent(1100, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1000,
                       0x1000, 2000, /*pid=*/99)
      ->set_memory_type(1);
  {
    auto* ev = AddVulkanMemoryEvent(1200, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x1000, 0x2001, 400, /*pid=*/42);
    ev->set_memory_type(1);
    ev->set_usage_flags(0x80);
  }
  {
    auto* ev = AddVulkanMemoryEvent(1300, VME::SOURCE_IMAGE, VME::OP_BIND,
                                    0x1000, 0x2001, 500, /*pid=*/99);
    ev->set_memory_type(1);
    ev->set_usage_flags(0x10);
  }
  AddVulkanMemoryEvent(1400, VME::SOURCE_DRIVER, VME::OP_CREATE, 0x9001, 0, 300,
                       /*pid=*/42)
      ->set_allocation_scope(VME::SCOPE_COMMAND);
  AddVulkanMemoryEvent(1500, VME::SOURCE_DRIVER, VME::OP_CREATE, 0x9001, 0, 700,
                       /*pid=*/99)
      ->set_allocation_scope(VME::SCOPE_COMMAND);
  // Destroying pid 42's block and driver alloc must only zero upid 1 counters.
  AddVulkanMemoryEvent(1600, VME::SOURCE_DEVICE_MEMORY, VME::OP_DESTROY, 0x1000,
                       0x1000, 1000, /*pid=*/42)
      ->set_memory_type(1);
  AddVulkanMemoryEvent(1700, VME::SOURCE_DRIVER, VME::OP_DESTROY, 0x9001, 0,
                       300, /*pid=*/42);

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(5)
      .WillRepeatedly(Return(1u));
  EXPECT_CALL(*process_, GetOrCreateProcess(99))
      .Times(3)
      .WillRepeatedly(Return(2u));

  std::vector<std::tuple<int64_t, UniquePid, std::string, double>> counters;
  ON_CALL(*event_, PushCounter(_, _, _))
      .WillByDefault([&](int64_t ts, double val, TrackId track_id) {
        auto name_id = context_.storage->track_table()[track_id.value].name();
        auto upid = TrackUpid(track_id);
        EXPECT_TRUE(upid.has_value());
        if (upid.has_value()) {
          counters.emplace_back(
              ts, *upid, context_.storage->GetString(name_id).ToStdString(),
              val);
        }
        return std::nullopt;
      });

  Tokenize();
  context_.sorter->ExtractEventsForced();

  EXPECT_THAT(
      counters,
      testing::ElementsAre(
          std::make_tuple(1000, 1u,
                          "vulkan.mem.device.memory.type.1.allocation", 1000.0),
          std::make_tuple(1000, 1u, "vulkan.mem.app.usage.unbound_memory",
                          1000.0),
          std::make_tuple(1100, 2u,
                          "vulkan.mem.device.memory.type.1.allocation", 2000.0),
          std::make_tuple(1100, 2u, "vulkan.mem.app.usage.unbound_memory",
                          2000.0),
          std::make_tuple(1200, 1u, "vulkan.mem.device.memory.type.1.bind",
                          400.0),
          std::make_tuple(1200, 1u, "vulkan.mem.app.usage.geometry_mesh",
                          400.0),
          std::make_tuple(1200, 1u, "vulkan.mem.app.usage.unbound_memory",
                          600.0),
          std::make_tuple(1300, 2u, "vulkan.mem.device.memory.type.1.bind",
                          500.0),
          std::make_tuple(1300, 2u, "vulkan.mem.app.usage.color_render_target",
                          500.0),
          std::make_tuple(1300, 2u, "vulkan.mem.app.usage.unbound_memory",
                          1500.0),
          std::make_tuple(1400, 1u, "vulkan.mem.driver.scope.COMMAND", 300.0),
          std::make_tuple(1400, 1u, "vulkan.mem.driver.usage.driver", 300.0),
          std::make_tuple(1500, 2u, "vulkan.mem.driver.scope.COMMAND", 700.0),
          std::make_tuple(1500, 2u, "vulkan.mem.driver.usage.driver", 700.0),
          std::make_tuple(1600, 1u,
                          "vulkan.mem.device.memory.type.1.allocation", 0.0),
          std::make_tuple(1600, 1u, "vulkan.mem.device.memory.type.1.bind",
                          0.0),
          std::make_tuple(1600, 1u, "vulkan.mem.app.usage.unbound_memory", 0.0),
          std::make_tuple(1600, 1u, "vulkan.mem.app.usage.geometry_mesh", 0.0),
          std::make_tuple(1700, 1u, "vulkan.mem.driver.scope.COMMAND", 0.0),
          std::make_tuple(1700, 1u, "vulkan.mem.driver.usage.driver", 0.0)));
}

TEST_F(ProtoTraceParserTest,
       LoadVulkanMemoryEventMissingHandlesAndOrphanBindings) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  // Mid-trace orphan bind for block 0x1000 before any OP_CREATE was seen.
  {
    auto* ev = AddVulkanMemoryEvent(1000, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x1000, 0x2001, 400);
    ev->set_memory_type(1);
    ev->set_usage_flags(0x80);
  }
  // Creating block 0x1000 clears the mid-trace orphan binding so it does not
  // subtract from the new block's unbound_memory.
  AddVulkanMemoryEvent(1100, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1000,
                       0x1000, 1000)
      ->set_memory_type(1);
  // Consecutive device memory and buffer events with omitted handles (0)
  // accumulate directly rather than overwriting key 0.
  AddVulkanMemoryEvent(1200, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0, 0,
                       500)
      ->set_memory_type(1);
  AddVulkanMemoryEvent(1300, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0, 0,
                       300)
      ->set_memory_type(1);
  AddVulkanMemoryEvent(1400, VME::SOURCE_BUFFER, VME::OP_BIND, 0, 0, 100)
      ->set_memory_type(1);
  AddVulkanMemoryEvent(1500, VME::SOURCE_BUFFER, VME::OP_BIND, 0, 0, 200)
      ->set_memory_type(1);
  // Driver event with omitted device_memory falls back to memory_address.
  {
    auto* ev = AddVulkanMemoryEvent(1600, VME::SOURCE_DRIVER, VME::OP_CREATE, 0,
                                    0, 600);
    ev->set_memory_address(0xA000);
    ev->set_allocation_scope(VME::SCOPE_COMMAND);
  }
  AddVulkanMemoryEvent(1700, VME::SOURCE_DRIVER, VME::OP_DESTROY, 0, 0, 0)
      ->set_memory_address(0xA000);
  // Driver events with both device_memory and memory_address omitted accumulate
  // directly.
  AddVulkanMemoryEvent(1800, VME::SOURCE_DRIVER, VME::OP_CREATE, 0, 0, 250)
      ->set_allocation_scope(VME::SCOPE_OBJECT);
  AddVulkanMemoryEvent(1900, VME::SOURCE_DRIVER, VME::OP_CREATE, 0, 0, 150)
      ->set_allocation_scope(VME::SCOPE_OBJECT);
  AddVulkanMemoryEvent(2000, VME::SOURCE_DRIVER, VME::OP_DESTROY, 0, 0, 150)
      ->set_allocation_scope(VME::SCOPE_OBJECT);

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(11)
      .WillRepeatedly(Return(1u));

  std::vector<std::tuple<int64_t, std::string, double>> counters;
  CaptureVulkanCounters(&counters);

  Tokenize();
  context_.sorter->ExtractEventsForced();

  EXPECT_THAT(
      counters,
      testing::ElementsAre(
          std::make_tuple(1000, "vulkan.mem.device.memory.type.1.bind", 400.0),
          std::make_tuple(1000, "vulkan.mem.app.usage.geometry_mesh", 400.0),
          std::make_tuple(1100, "vulkan.mem.device.memory.type.1.allocation",
                          1000.0),
          std::make_tuple(1100, "vulkan.mem.device.memory.type.1.bind", 0.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.geometry_mesh", 0.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.unbound_memory", 1000.0),
          std::make_tuple(1200, "vulkan.mem.device.memory.type.1.allocation",
                          1500.0),
          std::make_tuple(1200, "vulkan.mem.app.usage.unbound_memory", 1500.0),
          std::make_tuple(1300, "vulkan.mem.device.memory.type.1.allocation",
                          1800.0),
          std::make_tuple(1300, "vulkan.mem.app.usage.unbound_memory", 1800.0),
          std::make_tuple(1400, "vulkan.mem.device.memory.type.1.bind", 100.0),
          std::make_tuple(1400, "vulkan.mem.app.usage.general_buffer", 100.0),
          std::make_tuple(1500, "vulkan.mem.device.memory.type.1.bind", 300.0),
          std::make_tuple(1500, "vulkan.mem.app.usage.general_buffer", 300.0),
          std::make_tuple(1600, "vulkan.mem.driver.scope.COMMAND", 600.0),
          std::make_tuple(1600, "vulkan.mem.driver.usage.driver", 600.0),
          std::make_tuple(1700, "vulkan.mem.driver.scope.COMMAND", 0.0),
          std::make_tuple(1700, "vulkan.mem.driver.usage.driver", 0.0),
          std::make_tuple(1800, "vulkan.mem.driver.scope.OBJECT", 250.0),
          std::make_tuple(1800, "vulkan.mem.driver.usage.driver", 250.0),
          std::make_tuple(1900, "vulkan.mem.driver.scope.OBJECT", 400.0),
          std::make_tuple(1900, "vulkan.mem.driver.usage.driver", 400.0),
          std::make_tuple(2000, "vulkan.mem.driver.scope.OBJECT", 250.0),
          std::make_tuple(2000, "vulkan.mem.driver.usage.driver", 250.0)));
}

TEST_F(ProtoTraceParserTest, LoadVulkanMemoryEventClusterTaxonomy) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  // HOST_VISIBLE (0x2) block and DEVICE_LOCAL (0x1) block.
  AddVulkanMemoryEvent(1000, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1000,
                       0x1000, 1024 * 1024)
      ->set_memory_property_flags(0x2);
  AddVulkanMemoryEvent(1010, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1001,
                       0x1001, 1024 * 1024)
      ->set_memory_property_flags(0x1);

  // Buffer taxonomy.
  // TRANSFER_DST only on HOST_VISIBLE -> staging_transfer.
  AddVulkanMemoryEvent(1100, VME::SOURCE_BUFFER, VME::OP_BIND, 0x1000, 0x2001,
                       4096)
      ->set_usage_flags(0x2);
  // TRANSFER_SRC | SHADER_DEVICE_ADDRESS (0x20000) on HOST_VISIBLE ->
  // general_buffer, NOT staging_transfer.
  AddVulkanMemoryEvent(1110, VME::SOURCE_BUFFER, VME::OP_BIND, 0x1000, 0x2002,
                       4096)
      ->set_usage_flags(0x20001);
  // ACCEL_STRUCT_STORAGE -> ray_tracing.
  AddVulkanMemoryEvent(1120, VME::SOURCE_BUFFER, VME::OP_BIND, 0x1001, 0x2003,
                       4096)
      ->set_usage_flags(0x100000);
  // INDIRECT_BUFFER -> indirect_gpu_driven.
  AddVulkanMemoryEvent(1130, VME::SOURCE_BUFFER, VME::OP_BIND, 0x1001, 0x2004,
                       4096)
      ->set_usage_flags(0x100);
  // STORAGE_BUFFER -> compute_storage.
  AddVulkanMemoryEvent(1140, VME::SOURCE_BUFFER, VME::OP_BIND, 0x1001, 0x2005,
                       4096)
      ->set_usage_flags(0x20);
  // UNIFORM_BUFFER -> uniform_constants.
  AddVulkanMemoryEvent(1150, VME::SOURCE_BUFFER, VME::OP_BIND, 0x1001, 0x2006,
                       4096)
      ->set_usage_flags(0x10);
  // INDEX_BUFFER -> geometry_mesh.
  AddVulkanMemoryEvent(1160, VME::SOURCE_BUFFER, VME::OP_BIND, 0x1001, 0x2007,
                       4096)
      ->set_usage_flags(0x40);
  // TRANSFORM_FEEDBACK -> transform_feedback.
  AddVulkanMemoryEvent(1170, VME::SOURCE_BUFFER, VME::OP_BIND, 0x1001, 0x2008,
                       4096)
      ->set_usage_flags(0x800);
  // Unset usage_flags on DEVICE_LOCAL -> general_buffer.
  AddVulkanMemoryEvent(1180, VME::SOURCE_BUFFER, VME::OP_BIND, 0x1001, 0x2009,
                       4096);

  // Image taxonomy.
  // TRANSIENT_ATTACHMENT -> transient_memoryless.
  AddVulkanMemoryEvent(1200, VME::SOURCE_IMAGE, VME::OP_BIND, 0x1001, 0x3001,
                       4096)
      ->set_usage_flags(0x40);
  // STORAGE -> storage_compute_image.
  AddVulkanMemoryEvent(1210, VME::SOURCE_IMAGE, VME::OP_BIND, 0x1001, 0x3002,
                       4096)
      ->set_usage_flags(0x8);
  // DEPTH_STENCIL_ATTACHMENT -> depth_stencil_target.
  AddVulkanMemoryEvent(1220, VME::SOURCE_IMAGE, VME::OP_BIND, 0x1001, 0x3003,
                       4096)
      ->set_usage_flags(0x20);
  // SAMPLED -> static_texture.
  AddVulkanMemoryEvent(1230, VME::SOURCE_IMAGE, VME::OP_BIND, 0x1001, 0x3004,
                       4096)
      ->set_usage_flags(0x4);
  // Unset usage_flags -> general_image.
  AddVulkanMemoryEvent(1240, VME::SOURCE_IMAGE, VME::OP_BIND, 0x1001, 0x3005,
                       4096);

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(16)
      .WillRepeatedly(Return(1u));

  Tokenize();
  context_.sorter->ExtractEventsForced();

  ASSERT_EQ(context_.storage->vulkan_memory_allocations_table().row_count(),
            16u);
  EXPECT_EQ(VulkanClusterAt(2), "staging_transfer");
  EXPECT_EQ(VulkanClusterAt(3), "general_buffer");
  EXPECT_EQ(VulkanClusterAt(4), "ray_tracing");
  EXPECT_EQ(VulkanClusterAt(5), "indirect_gpu_driven");
  EXPECT_EQ(VulkanClusterAt(6), "compute_storage");
  EXPECT_EQ(VulkanClusterAt(7), "uniform_constants");
  EXPECT_EQ(VulkanClusterAt(8), "geometry_mesh");
  EXPECT_EQ(VulkanClusterAt(9), "transform_feedback");
  EXPECT_EQ(VulkanClusterAt(10), "general_buffer");
  EXPECT_EQ(VulkanClusterAt(11), "transient_memoryless");
  EXPECT_EQ(VulkanClusterAt(12), "storage_compute_image");
  EXPECT_EQ(VulkanClusterAt(13), "depth_stencil_target");
  EXPECT_EQ(VulkanClusterAt(14), "static_texture");
  EXPECT_EQ(VulkanClusterAt(15), "general_image");
}

TEST_F(ProtoTraceParserTest,
       LoadVulkanMemoryEventMultiBindingAndCreateUsageFlags) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  AddVulkanMemoryEvent(1000, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1000,
                       0x1000, 1000);
  AddVulkanMemoryEvent(1050, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1001,
                       0x1001, 1000);

  // OP_CREATE caches usage_flags (STORAGE_BUFFER = 0x20 -> compute_storage) for
  // a later OP_BIND that omits usage_flags.
  AddVulkanMemoryEvent(1100, VME::SOURCE_BUFFER, VME::OP_CREATE, 0, 0x2001, 0)
      ->set_usage_flags(0x20);
  AddVulkanMemoryEvent(1150, VME::SOURCE_BUFFER, VME::OP_BIND, 0x1000, 0x2001,
                       400)
      ->set_offset(0);
  // Rebinding the same BindingKey with size 0 clears it cleanly.
  AddVulkanMemoryEvent(1200, VME::SOURCE_BUFFER, VME::OP_BIND, 0x1000, 0x2001,
                       0)
      ->set_offset(0);
  // Clean up buffer 0x2001.
  AddVulkanMemoryEvent(1250, VME::SOURCE_BUFFER, VME::OP_DESTROY, 0, 0x2001, 0);

  // Disjoint/sparse image 0x4001 bound across multiple (dm, offset) ranges.
  AddVulkanMemoryEvent(1300, VME::SOURCE_IMAGE, VME::OP_CREATE, 0, 0x4001, 0)
      ->set_usage_flags(0x10);  // COLOR_ATTACHMENT -> color_render_target.
  AddVulkanMemoryEvent(1350, VME::SOURCE_IMAGE, VME::OP_BIND, 0x1000, 0x4001,
                       300)
      ->set_offset(0);
  AddVulkanMemoryEvent(1400, VME::SOURCE_IMAGE, VME::OP_BIND, 0x1000, 0x4001,
                       200)
      ->set_offset(400);
  AddVulkanMemoryEvent(1450, VME::SOURCE_IMAGE, VME::OP_BIND, 0x1001, 0x4001,
                       250)
      ->set_offset(0);

  // Exact-offset OP_DESTROY_BOUND retires only plane at (0x1000, offset=0).
  AddVulkanMemoryEvent(1500, VME::SOURCE_IMAGE, VME::OP_DESTROY_BOUND, 0x1000,
                       0x4001, 300)
      ->set_offset(0);
  // Non-offset OP_DESTROY_BOUND with dm=0x1000 retires remaining planes on
  // 0x1000 while leaving dm=0x1001 bound.
  AddVulkanMemoryEvent(1550, VME::SOURCE_IMAGE, VME::OP_DESTROY_BOUND, 0x1000,
                       0x4001, 0);
  // Reusing live image handle 0x4001 via OP_CREATE retires remaining stale
  // binding on dm=0x1001 and resets cached usage_flags.
  AddVulkanMemoryEvent(1600, VME::SOURCE_IMAGE, VME::OP_CREATE, 0, 0x4001, 0);
  // Binding 0x4001 without usage_flags after reset must fall back to
  // general_image rather than reusing old color_render_target flags.
  AddVulkanMemoryEvent(1650, VME::SOURCE_IMAGE, VME::OP_BIND, 0x1001, 0x4001,
                       100)
      ->set_offset(0);

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(14)
      .WillRepeatedly(Return(1u));

  std::vector<std::tuple<int64_t, std::string, double>> counters;
  CaptureVulkanCounters(&counters, {"vulkan.mem.app.usage."});

  Tokenize();
  context_.sorter->ExtractEventsForced();

  ASSERT_EQ(context_.storage->vulkan_memory_allocations_table().row_count(),
            14u);
  EXPECT_EQ(VulkanClusterAt(2), "compute_storage");
  EXPECT_EQ(VulkanClusterAt(3), "compute_storage");
  EXPECT_EQ(VulkanClusterAt(13), "general_image");

  EXPECT_THAT(
      counters,
      testing::ElementsAre(
          std::make_tuple(1000, "vulkan.mem.app.usage.unbound_memory", 1000.0),
          std::make_tuple(1050, "vulkan.mem.app.usage.unbound_memory", 2000.0),
          std::make_tuple(1150, "vulkan.mem.app.usage.compute_storage", 400.0),
          std::make_tuple(1150, "vulkan.mem.app.usage.unbound_memory", 1600.0),
          std::make_tuple(1200, "vulkan.mem.app.usage.compute_storage", 0.0),
          std::make_tuple(1200, "vulkan.mem.app.usage.unbound_memory", 2000.0),
          std::make_tuple(1350, "vulkan.mem.app.usage.color_render_target",
                          300.0),
          std::make_tuple(1350, "vulkan.mem.app.usage.unbound_memory", 1700.0),
          std::make_tuple(1400, "vulkan.mem.app.usage.color_render_target",
                          500.0),
          std::make_tuple(1400, "vulkan.mem.app.usage.unbound_memory", 1500.0),
          std::make_tuple(1450, "vulkan.mem.app.usage.color_render_target",
                          750.0),
          std::make_tuple(1450, "vulkan.mem.app.usage.unbound_memory", 1250.0),
          std::make_tuple(1500, "vulkan.mem.app.usage.color_render_target",
                          450.0),
          std::make_tuple(1500, "vulkan.mem.app.usage.unbound_memory", 1550.0),
          std::make_tuple(1550, "vulkan.mem.app.usage.color_render_target",
                          250.0),
          std::make_tuple(1550, "vulkan.mem.app.usage.unbound_memory", 1750.0),
          std::make_tuple(1600, "vulkan.mem.app.usage.color_render_target",
                          0.0),
          std::make_tuple(1600, "vulkan.mem.app.usage.unbound_memory", 2000.0),
          std::make_tuple(1650, "vulkan.mem.app.usage.general_image", 100.0),
          std::make_tuple(1650, "vulkan.mem.app.usage.unbound_memory",
                          1900.0)));
}

TEST_F(ProtoTraceParserTest,
       LoadVulkanMemoryEventMultiDeviceAndCoverageBounds) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  // Intern annotation key "offset" (1).
  AddVulkanMemoryEventWithKeys(900, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE,
                               0x1000, 0, 1000, {{1, "offset"}})
      ->set_device(1);
  // Same handle 0x1000 on device 2 must not clobber device 1's block.
  AddVulkanMemoryEvent(1000, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1000,
                       0x1000, 500)
      ->set_device(2);
  // Identical buffer handle 0x2001 on device 1 and device 2.
  {
    auto* ev = AddVulkanMemoryEvent(1100, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x1000, 0x2001, 500, 42, 1);
    ev->set_device(1);
    ev->set_usage_flags(0x80);
    // Overhang past block.size=1000: covers [800, 1000) = 200 bytes.
    ev->set_offset(800);
  }
  {
    auto* ev = AddVulkanMemoryEvent(1200, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x1000, 0x2001, 200, 42, 1);
    ev->set_device(2);
    ev->set_usage_flags(0x80);
    // Negative offset annotation must contribute 0 covered bytes on block.
    auto* ann = ev->add_annotations();
    ann->set_key_iid(1);
    ann->set_int_value(-64);
  }
  // Identical driver device_memory handle on device 1 vs device 2.
  {
    auto* ev = AddVulkanMemoryEvent(1300, VME::SOURCE_DRIVER, VME::OP_CREATE,
                                    0x9001, 0, 300);
    ev->set_device(1);
    ev->set_allocation_scope(VME::SCOPE_COMMAND);
  }
  {
    auto* ev = AddVulkanMemoryEvent(1400, VME::SOURCE_DRIVER, VME::OP_CREATE,
                                    0x9001, 0, 400);
    ev->set_device(2);
    ev->set_allocation_scope(VME::SCOPE_OBJECT);
  }
  // Destroy device 1's block and driver allocation; device 2's must remain.
  AddVulkanMemoryEvent(1500, VME::SOURCE_DEVICE_MEMORY, VME::OP_DESTROY, 0x1000,
                       0, 0)
      ->set_device(1);
  AddVulkanMemoryEvent(1600, VME::SOURCE_DRIVER, VME::OP_DESTROY, 0x9001, 0, 0)
      ->set_device(1);

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(8)
      .WillRepeatedly(Return(1u));

  std::vector<std::tuple<int64_t, std::string, double>> counters;
  CaptureVulkanCounters(&counters);

  Tokenize();
  context_.sorter->ExtractEventsForced();

  EXPECT_THAT(
      counters,
      testing::ElementsAre(
          std::make_tuple(900, "vulkan.mem.device.memory.type.0.allocation",
                          1000.0),
          std::make_tuple(900, "vulkan.mem.app.usage.unbound_memory", 1000.0),
          std::make_tuple(1000, "vulkan.mem.device.memory.type.0.allocation",
                          1500.0),
          std::make_tuple(1000, "vulkan.mem.app.usage.unbound_memory", 1500.0),
          std::make_tuple(1100, "vulkan.mem.device.memory.type.0.bind", 500.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.geometry_mesh", 500.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.unbound_memory", 1300.0),
          std::make_tuple(1200, "vulkan.mem.device.memory.type.0.bind", 700.0),
          std::make_tuple(1200, "vulkan.mem.app.usage.geometry_mesh", 700.0),
          std::make_tuple(1300, "vulkan.mem.driver.scope.COMMAND", 300.0),
          std::make_tuple(1300, "vulkan.mem.driver.usage.driver", 300.0),
          std::make_tuple(1400, "vulkan.mem.driver.scope.OBJECT", 400.0),
          std::make_tuple(1400, "vulkan.mem.driver.usage.driver", 700.0),
          std::make_tuple(1500, "vulkan.mem.device.memory.type.0.allocation",
                          500.0),
          std::make_tuple(1500, "vulkan.mem.device.memory.type.0.bind", 200.0),
          std::make_tuple(1500, "vulkan.mem.app.usage.unbound_memory", 500.0),
          std::make_tuple(1500, "vulkan.mem.app.usage.geometry_mesh", 200.0),
          std::make_tuple(1600, "vulkan.mem.driver.scope.COMMAND", 0.0),
          std::make_tuple(1600, "vulkan.mem.driver.usage.driver", 400.0)));
}

TEST_F(ProtoTraceParserTest,
       LoadVulkanMemoryEventAnnotationEdgeCasesAndDriverKeys) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  {
    // Empty "cluster" string must be ignored so buffer falls back to
    // general_buffer rather than "vulkan.mem.app.usage.".
    auto* ev = AddVulkanMemoryEventWithKeys(
        900, VME::SOURCE_BUFFER, VME::OP_BIND, 0, 0x2001, 100,
        {{1, "object_type"}, {2, "cluster"}, {3, ""}, {4, "custom_stage"}});
    auto* ann = ev->add_annotations();
    ann->set_key_iid(2);
    ann->set_string_iid(3);
  }
  // Explicit usage_flags = 0 plus valid "cluster" followed by unresolved iid:
  // unresolved iid must not clobber valid annotation_cluster, and usage_flags=0
  // must allow annotation_cluster fallback.
  {
    auto* ev = AddVulkanMemoryEvent(1000, VME::SOURCE_BUFFER, VME::OP_BIND, 0,
                                    0x2002, 200, 42, 1);
    ev->set_usage_flags(0);
    auto* ann1 = ev->add_annotations();
    ann1->set_key_iid(2);
    ann1->set_string_iid(4);
    auto* ann2 = ev->add_annotations();
    ann2->set_key_iid(2);
    ann2->set_string_iid(999);
  }
  // SOURCE_DRIVER with object_type = 9 (BUFFER) and UNIFORM_BUFFER (0x10).
  {
    auto* ev = AddVulkanMemoryEvent(1100, VME::SOURCE_DRIVER, VME::OP_CREATE,
                                    0x5000, 0, 300, 42, 1);
    ev->set_usage_flags(0x10);
    auto* ann = ev->add_annotations();
    ann->set_key_iid(1);
    ann->set_int_value(9);
  }
  // SOURCE_DRIVER with unmatched object_type = 1 and usage_flags != 0 must
  // still fall through to "cluster" annotation.
  {
    auto* ev = AddVulkanMemoryEvent(1200, VME::SOURCE_DRIVER, VME::OP_CREATE, 0,
                                    0, 400, 42, 1);
    ev->set_memory_address(0x5000);
    ev->set_usage_flags(0x10);
    auto* ann_obj = ev->add_annotations();
    ann_obj->set_key_iid(1);
    ann_obj->set_int_value(1);
    auto* ann_cl = ev->add_annotations();
    ann_cl->set_key_iid(2);
    ann_cl->set_string_iid(4);
  }
  // Destroying device_memory=0x5000 and memory_address=0x5000 independently
  // confirms tagged DriverAllocKey prevents collision.
  AddVulkanMemoryEvent(1300, VME::SOURCE_DRIVER, VME::OP_DESTROY, 0x5000, 0, 0,
                       42, 1);
  AddVulkanMemoryEvent(1400, VME::SOURCE_DRIVER, VME::OP_DESTROY, 0, 0, 0, 42,
                       1)
      ->set_memory_address(0x5000);
  // SOURCE_UNSPECIFIED and SOURCE_DEVICE honor "cluster" annotation on row.
  {
    auto* ev = AddVulkanMemoryEvent(1500, VME::SOURCE_UNSPECIFIED,
                                    VME::OP_CREATE, 0, 0, 128, 42, 1);
    auto* ann = ev->add_annotations();
    ann->set_key_iid(2);
    ann->set_string_iid(4);
  }
  {
    auto* ev = AddVulkanMemoryEvent(1600, VME::SOURCE_DEVICE, VME::OP_CREATE, 0,
                                    0, 256, 42, 1);
    auto* ann = ev->add_annotations();
    ann->set_key_iid(2);
    ann->set_string_iid(4);
  }
  // Metadata-only OP_ANNOTATIONS / OP_UNSPECIFIED rows without explicit cluster
  // annotation keep cluster NULL on DEVICE_MEMORY, DRIVER, and BUFFER/IMAGE
  // (even when OP_CREATE cached usage_flags for the resource handle).
  AddVulkanMemoryEvent(1700, VME::SOURCE_DEVICE_MEMORY, VME::OP_ANNOTATIONS,
                       0x1000, 0, 0, 42, 1);
  AddVulkanMemoryEvent(1800, VME::SOURCE_DRIVER, VME::OP_UNSPECIFIED, 0, 0, 0,
                       42, 1);
  AddVulkanMemoryEvent(1900, VME::SOURCE_BUFFER, VME::OP_ANNOTATIONS, 0, 0x2001,
                       0, 42, 1);
  AddVulkanMemoryEvent(1950, VME::SOURCE_BUFFER, VME::OP_CREATE, 0, 0x2003, 0,
                       42, 1)
      ->set_usage_flags(0x80);
  AddVulkanMemoryEvent(2000, VME::SOURCE_BUFFER, VME::OP_ANNOTATIONS, 0, 0x2003,
                       0, 42, 1);

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(13)
      .WillRepeatedly(Return(1u));

  std::vector<std::tuple<int64_t, std::string, double>> counters;
  CaptureVulkanCounters(&counters,
                        {"vulkan.mem.app.usage.", "vulkan.mem.driver.usage."});

  Tokenize();
  context_.sorter->ExtractEventsForced();

  const auto& allocs = context_.storage->vulkan_memory_allocations_table();
  ASSERT_EQ(allocs.row_count(), 13u);
  EXPECT_EQ(VulkanClusterAt(0), "general_buffer");
  EXPECT_EQ(VulkanClusterAt(1), "custom_stage");
  EXPECT_EQ(VulkanClusterAt(2), "uniform_constants");
  EXPECT_EQ(VulkanClusterAt(3), "custom_stage");
  EXPECT_EQ(VulkanClusterAt(4), "uniform_constants");
  EXPECT_EQ(VulkanClusterAt(5), "custom_stage");
  EXPECT_EQ(VulkanClusterAt(6), "custom_stage");
  EXPECT_EQ(VulkanClusterAt(7), "custom_stage");
  EXPECT_EQ(allocs[8].cluster(), std::nullopt);
  EXPECT_EQ(allocs[9].cluster(), std::nullopt);
  EXPECT_EQ(allocs[10].cluster(), std::nullopt);
  EXPECT_EQ(VulkanClusterAt(11), "geometry_mesh");
  EXPECT_EQ(allocs[12].cluster(), std::nullopt);

  EXPECT_THAT(
      counters,
      testing::ElementsAre(
          std::make_tuple(900, "vulkan.mem.app.usage.general_buffer", 100.0),
          std::make_tuple(1000, "vulkan.mem.app.usage.custom_stage", 200.0),
          std::make_tuple(1100, "vulkan.mem.driver.usage.uniform_constants",
                          300.0),
          std::make_tuple(1200, "vulkan.mem.driver.usage.custom_stage", 400.0),
          std::make_tuple(1300, "vulkan.mem.driver.usage.uniform_constants",
                          0.0),
          std::make_tuple(1400, "vulkan.mem.driver.usage.custom_stage", 0.0)));
}

TEST_F(ProtoTraceParserTest, LoadVulkanMemoryEventHandlelessBlockBindings) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  AddVulkanMemoryEvent(1000, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1000,
                       0, 1000);
  // Handleless OP_BIND (object_handle = 0) with non-zero dm updates coverage.
  {
    auto* ev = AddVulkanMemoryEvent(1100, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x1000, 0, 400);
    ev->set_offset(100);
    ev->set_usage_flags(0x80);
  }
  // Second handleless bind on same block.
  {
    auto* ev = AddVulkanMemoryEvent(1200, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x1000, 0, 200);
    ev->set_offset(600);
    ev->set_usage_flags(0x20);
  }
  // Handleless OP_DESTROY_BOUND omitting size matches by (source, offset) and
  // retires the 400-byte bind.
  AddVulkanMemoryEvent(1300, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0x1000,
                       0, 0)
      ->set_offset(100);
  // Destroying block 0x1000 also retires the remaining handleless 200-byte
  // bind.
  AddVulkanMemoryEvent(1400, VME::SOURCE_DEVICE_MEMORY, VME::OP_DESTROY, 0x1000,
                       0, 0);
  // Trailing handleless OP_DESTROY_BOUND for the already-released bind must
  // not subtract a second time.
  AddVulkanMemoryEvent(1450, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0x1000,
                       0, 200)
      ->set_offset(600);

  // Same-size handleless bindings with distinct explicit cluster / memory_type:
  // explicit matching disambiguates and conflicting attributes do not retire.
  AddVulkanMemoryEvent(2000, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x2000,
                       0x2000, 1024);
  {
    auto* ev = AddVulkanMemoryEvent(2100, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x2000, 0, 256);
    ev->set_memory_type(1);
    ev->set_usage_flags(0x80);  // geometry_mesh
  }
  {
    auto* ev = AddVulkanMemoryEvent(2200, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x2000, 0, 256);
    ev->set_memory_type(2);
    ev->set_usage_flags(0x20);  // compute_storage
  }
  // Duplicate/unmatched OP_DESTROY_BOUND with conflicting memory_type or
  // explicit cluster must not retire a live same-size binding.
  {
    auto* ev = AddVulkanMemoryEvent(2250, VME::SOURCE_BUFFER,
                                    VME::OP_DESTROY_BOUND, 0x2000, 0, 256);
    ev->set_memory_type(1);
    ev->set_usage_flags(0x20);  // compute_storage exists only on mem_type=2.
  }
  {
    auto* ev = AddVulkanMemoryEvent(2260, VME::SOURCE_BUFFER,
                                    VME::OP_DESTROY_BOUND, 0x2000, 0, 256);
    ev->set_memory_type(9);
  }
  // Mismatched size on live block with dm != 0 must also be ignored.
  AddVulkanMemoryEvent(2270, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0x2000,
                       0, 999);
  // Exact cluster + memory_type match retires the older geometry_mesh entry.
  {
    auto* ev = AddVulkanMemoryEvent(2300, VME::SOURCE_BUFFER,
                                    VME::OP_DESTROY_BOUND, 0x2000, 0, 256);
    ev->set_memory_type(1);
    ev->set_usage_flags(0x80);
  }

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(13)
      .WillRepeatedly(Return(1u));

  std::vector<std::tuple<int64_t, std::string, double>> counters;
  CaptureVulkanCounters(&counters);

  Tokenize();
  context_.sorter->ExtractEventsForced();

  ASSERT_EQ(context_.storage->vulkan_memory_allocations_table().row_count(),
            13u);
  EXPECT_EQ(VulkanClusterAt(12), "geometry_mesh");

  EXPECT_THAT(
      counters,
      testing::ElementsAre(
          std::make_tuple(1000, "vulkan.mem.device.memory.type.0.allocation",
                          1000.0),
          std::make_tuple(1000, "vulkan.mem.app.usage.unbound_memory", 1000.0),
          std::make_tuple(1100, "vulkan.mem.device.memory.type.0.bind", 400.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.geometry_mesh", 400.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.unbound_memory", 600.0),
          std::make_tuple(1200, "vulkan.mem.device.memory.type.0.bind", 600.0),
          std::make_tuple(1200, "vulkan.mem.app.usage.compute_storage", 200.0),
          std::make_tuple(1200, "vulkan.mem.app.usage.unbound_memory", 400.0),
          std::make_tuple(1300, "vulkan.mem.device.memory.type.0.bind", 200.0),
          std::make_tuple(1300, "vulkan.mem.app.usage.geometry_mesh", 0.0),
          std::make_tuple(1300, "vulkan.mem.app.usage.unbound_memory", 800.0),
          std::make_tuple(1400, "vulkan.mem.device.memory.type.0.allocation",
                          0.0),
          std::make_tuple(1400, "vulkan.mem.device.memory.type.0.bind", 0.0),
          std::make_tuple(1400, "vulkan.mem.app.usage.unbound_memory", 0.0),
          std::make_tuple(1400, "vulkan.mem.app.usage.compute_storage", 0.0),
          std::make_tuple(2000, "vulkan.mem.device.memory.type.0.allocation",
                          1024.0),
          std::make_tuple(2000, "vulkan.mem.app.usage.unbound_memory", 1024.0),
          std::make_tuple(2100, "vulkan.mem.device.memory.type.1.bind", 256.0),
          std::make_tuple(2100, "vulkan.mem.app.usage.geometry_mesh", 256.0),
          std::make_tuple(2100, "vulkan.mem.app.usage.unbound_memory", 768.0),
          std::make_tuple(2200, "vulkan.mem.device.memory.type.2.bind", 256.0),
          std::make_tuple(2200, "vulkan.mem.app.usage.compute_storage", 256.0),
          std::make_tuple(2200, "vulkan.mem.app.usage.unbound_memory", 512.0),
          std::make_tuple(2300, "vulkan.mem.device.memory.type.1.bind", 0.0),
          std::make_tuple(2300, "vulkan.mem.app.usage.geometry_mesh", 0.0),
          std::make_tuple(2300, "vulkan.mem.app.usage.unbound_memory", 768.0)));
}

TEST_F(ProtoTraceParserTest, LoadVulkanMemoryEventSizeOverflowAndLargeBlocks) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  constexpr uint64_t kOversized = (uint64_t{1} << 63) + 128;
  constexpr uint64_t kHalfMax = (uint64_t{1} << 62);

  // Oversized (> INT64_MAX) create/handle-0 destroy must be rejected.
  AddVulkanMemoryEvent(1000, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1001,
                       0, kOversized);
  AddVulkanMemoryEvent(1100, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0, 0,
                       kOversized);
  AddVulkanMemoryEvent(1200, VME::SOURCE_DEVICE_MEMORY, VME::OP_DESTROY, 0, 0,
                       kOversized);
  // Valid large blocks whose sum exceeds INT64_MAX stay non-negative when
  // converted from uint64_t to double and still subtract stored size on
  // OP_DESTROY.
  AddVulkanMemoryEvent(1300, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1002,
                       0, kHalfMax);
  AddVulkanMemoryEvent(1400, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1003,
                       0, kHalfMax);
  AddVulkanMemoryEvent(1500, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1004,
                       0, kHalfMax);
  AddVulkanMemoryEvent(1600, VME::SOURCE_DEVICE_MEMORY, VME::OP_DESTROY, 0x1004,
                       0, kOversized);

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(7)
      .WillRepeatedly(Return(1u));

  std::vector<std::tuple<int64_t, std::string, double>> counters;
  CaptureVulkanCounters(&counters);

  Tokenize();
  context_.sorter->ExtractEventsForced();

  EXPECT_THAT(
      counters,
      testing::ElementsAre(
          std::make_tuple(1300, "vulkan.mem.device.memory.type.0.allocation",
                          static_cast<double>(kHalfMax)),
          std::make_tuple(1300, "vulkan.mem.app.usage.unbound_memory",
                          static_cast<double>(kHalfMax)),
          std::make_tuple(1400, "vulkan.mem.device.memory.type.0.allocation",
                          static_cast<double>(kHalfMax * 2)),
          std::make_tuple(1400, "vulkan.mem.app.usage.unbound_memory",
                          static_cast<double>(kHalfMax * 2)),
          std::make_tuple(1500, "vulkan.mem.device.memory.type.0.allocation",
                          static_cast<double>(kHalfMax * 3)),
          std::make_tuple(1500, "vulkan.mem.app.usage.unbound_memory",
                          static_cast<double>(kHalfMax * 3)),
          std::make_tuple(1600, "vulkan.mem.device.memory.type.0.allocation",
                          static_cast<double>(kHalfMax * 2)),
          std::make_tuple(1600, "vulkan.mem.app.usage.unbound_memory",
                          static_cast<double>(kHalfMax * 2))));
}

TEST_F(ProtoTraceParserTest,
       LoadVulkanMemoryEventOffsetlessVsExplicitZeroBindings) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  AddVulkanMemoryEvent(1000, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1000,
                       0x1000, 16384);
  // Offset-omitted binds accumulate into unpositioned_bytes rather than
  // colliding at offset 0.
  AddVulkanMemoryEvent(1100, VME::SOURCE_BUFFER, VME::OP_BIND, 0x1000, 0x2001,
                       4096)
      ->set_usage_flags(0x80);
  AddVulkanMemoryEvent(1200, VME::SOURCE_BUFFER, VME::OP_BIND, 0x1000, 0x2002,
                       8192)
      ->set_usage_flags(0x80);
  // Explicit offset = 0 binds deduplicate via coverage_depth.
  {
    auto* ev = AddVulkanMemoryEvent(1300, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x1000, 0x2003, 1024);
    ev->set_offset(0);
    ev->set_usage_flags(0x20);
  }
  {
    auto* ev = AddVulkanMemoryEvent(1400, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x1000, 0x2004, 1024);
    ev->set_offset(0);
    ev->set_usage_flags(0x20);
  }
  AddVulkanMemoryEvent(1500, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0x1000,
                       0x2001, 0);

  // Unpositioned bind and explicit offset == 0 bind on the SAME
  // (object_handle, device_memory) must coexist independently.
  AddVulkanMemoryEvent(1600, VME::SOURCE_BUFFER, VME::OP_BIND, 0x1000, 0x2005,
                       512)
      ->set_usage_flags(0x10);  // uniform_constants
  {
    auto* ev = AddVulkanMemoryEvent(1700, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x1000, 0x2005, 512);
    ev->set_offset(0);
    ev->set_usage_flags(0x10);
  }
  // Explicit offset == 0 destroy retires only the positioned bind (covered at
  // [0, 512) inside [0, 1024), so unbound unchanged; 512 B unpositioned stays).
  AddVulkanMemoryEvent(1800, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0x1000,
                       0x2005, 0)
      ->set_offset(0);
  // Offsetless destroy retires the remaining 512 B unpositioned bind.
  AddVulkanMemoryEvent(1900, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0x1000,
                       0x2005, 0);

  // Handleless positioned offset == 0 followed by handleless unpositioned on
  // a fresh block: explicit offset == 0 destroy retires only positioned entry.
  AddVulkanMemoryEvent(2000, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x2000,
                       0x2000, 1024);
  {
    auto* ev = AddVulkanMemoryEvent(2100, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x2000, 0, 256);
    ev->set_offset(0);
    ev->set_usage_flags(0x80);  // geometry_mesh
  }
  AddVulkanMemoryEvent(2200, VME::SOURCE_BUFFER, VME::OP_BIND, 0x2000, 0, 256)
      ->set_usage_flags(0x20);  // compute_storage (unpositioned)
  AddVulkanMemoryEvent(2300, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0x2000,
                       0, 256)
      ->set_offset(0);
  // Repeating explicit offset == 0 destroy must NOT retire the unpositioned
  // compute_storage bind.
  AddVulkanMemoryEvent(2400, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0x2000,
                       0, 256)
      ->set_offset(0);

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(15)
      .WillRepeatedly(Return(1u));

  std::vector<std::tuple<int64_t, std::string, double>> counters;
  CaptureVulkanCounters(&counters, {"vulkan.mem.app.usage."});

  Tokenize();
  context_.sorter->ExtractEventsForced();

  EXPECT_THAT(
      counters,
      testing::ElementsAre(
          std::make_tuple(1000, "vulkan.mem.app.usage.unbound_memory", 16384.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.geometry_mesh", 4096.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.unbound_memory", 12288.0),
          std::make_tuple(1200, "vulkan.mem.app.usage.geometry_mesh", 12288.0),
          std::make_tuple(1200, "vulkan.mem.app.usage.unbound_memory", 4096.0),
          std::make_tuple(1300, "vulkan.mem.app.usage.compute_storage", 1024.0),
          std::make_tuple(1300, "vulkan.mem.app.usage.unbound_memory", 3072.0),
          std::make_tuple(1400, "vulkan.mem.app.usage.compute_storage", 2048.0),
          std::make_tuple(1500, "vulkan.mem.app.usage.geometry_mesh", 8192.0),
          std::make_tuple(1500, "vulkan.mem.app.usage.unbound_memory", 7168.0),
          std::make_tuple(1600, "vulkan.mem.app.usage.uniform_constants",
                          512.0),
          std::make_tuple(1600, "vulkan.mem.app.usage.unbound_memory", 6656.0),
          std::make_tuple(1700, "vulkan.mem.app.usage.uniform_constants",
                          1024.0),
          std::make_tuple(1800, "vulkan.mem.app.usage.uniform_constants",
                          512.0),
          std::make_tuple(1900, "vulkan.mem.app.usage.uniform_constants", 0.0),
          std::make_tuple(1900, "vulkan.mem.app.usage.unbound_memory", 7168.0),
          std::make_tuple(2000, "vulkan.mem.app.usage.unbound_memory", 8192.0),
          std::make_tuple(2100, "vulkan.mem.app.usage.geometry_mesh", 8448.0),
          std::make_tuple(2100, "vulkan.mem.app.usage.unbound_memory", 7936.0),
          std::make_tuple(2200, "vulkan.mem.app.usage.compute_storage", 2304.0),
          std::make_tuple(2200, "vulkan.mem.app.usage.unbound_memory", 7680.0),
          std::make_tuple(2300, "vulkan.mem.app.usage.geometry_mesh", 8192.0),
          std::make_tuple(2300, "vulkan.mem.app.usage.unbound_memory",
                          7936.0)));
}

TEST_F(ProtoTraceParserTest, LoadVulkanMemoryEventUnboundAnnotationRejected) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  AddVulkanMemoryEventWithKeys(900, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE,
                               0x1000, 0x1000, 1000,
                               {{1, "cluster"}, {2, "unbound_memory"}});
  // Resource OP_BIND with "cluster" = "unbound_memory" must reject it and fall
  // back to general_buffer rather than double-counting unbound_memory.
  {
    auto* ev = AddVulkanMemoryEvent(1000, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x1000, 0x2001, 400, 42, 1);
    auto* ann = ev->add_annotations();
    ann->set_key_iid(1);
    ann->set_string_iid(2);
  }
  {
    auto* ev = AddVulkanMemoryEvent(1100, VME::SOURCE_IMAGE, VME::OP_BIND, 0,
                                    0x3001, 200, 42, 1);
    auto* ann = ev->add_annotations();
    ann->set_key_iid(1);
    ann->set_string_iid(2);
  }

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(3)
      .WillRepeatedly(Return(1u));

  std::vector<std::tuple<int64_t, std::string, double>> counters;
  CaptureVulkanCounters(&counters, {"vulkan.mem.app.usage."});

  Tokenize();
  context_.sorter->ExtractEventsForced();

  ASSERT_EQ(context_.storage->vulkan_memory_allocations_table().row_count(),
            3u);
  EXPECT_EQ(VulkanClusterAt(1), "general_buffer");
  EXPECT_EQ(VulkanClusterAt(2), "general_image");

  EXPECT_THAT(
      counters,
      testing::ElementsAre(
          std::make_tuple(900, "vulkan.mem.app.usage.unbound_memory", 1000.0),
          std::make_tuple(1000, "vulkan.mem.app.usage.general_buffer", 400.0),
          std::make_tuple(1000, "vulkan.mem.app.usage.unbound_memory", 600.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.general_image", 200.0)));
}

TEST_F(ProtoTraceParserTest,
       LoadVulkanMemoryEventUnmatchedAndHandleZeroDestroys) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  AddVulkanMemoryEvent(1000, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x1000,
                       0x1000, 1000)
      ->set_memory_type(1);
  // Handle-0 DEVICE_MEMORY allocation & valid-size destroy subtract directly.
  AddVulkanMemoryEvent(1100, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0, 0,
                       500)
      ->set_memory_type(1);
  // Unmatched non-zero-handle DEVICE_MEMORY OP_DESTROY must be ignored.
  AddVulkanMemoryEvent(1200, VME::SOURCE_DEVICE_MEMORY, VME::OP_DESTROY, 0x9999,
                       0x9999, 500)
      ->set_memory_type(1);
  // Valid-size handle-0 DEVICE_MEMORY OP_DESTROY must subtract.
  AddVulkanMemoryEvent(1300, VME::SOURCE_DEVICE_MEMORY, VME::OP_DESTROY, 0, 0,
                       500)
      ->set_memory_type(1);

  AddVulkanMemoryEvent(1400, VME::SOURCE_DRIVER, VME::OP_CREATE, 0x5000, 0, 300)
      ->set_allocation_scope(VME::SCOPE_COMMAND);
  // Unmatched non-zero-handle DRIVER OP_DESTROY must be ignored.
  AddVulkanMemoryEvent(1500, VME::SOURCE_DRIVER, VME::OP_DESTROY, 0x8888, 0,
                       300)
      ->set_allocation_scope(VME::SCOPE_COMMAND);
  {
    auto* ev = AddVulkanMemoryEvent(1600, VME::SOURCE_DRIVER, VME::OP_DESTROY,
                                    0, 0, 300);
    ev->set_memory_address(0x8888);
    ev->set_allocation_scope(VME::SCOPE_COMMAND);
  }

  // Handleless dm=0 buffer bind & valid-size dm=0 OP_DESTROY_BOUND subtract.
  AddVulkanMemoryEvent(1700, VME::SOURCE_BUFFER, VME::OP_BIND, 0, 0, 200)
      ->set_memory_type(1);
  AddVulkanMemoryEvent(1800, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0, 0,
                       200)
      ->set_memory_type(1);

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(9)
      .WillRepeatedly(Return(1u));

  std::vector<std::tuple<int64_t, std::string, double>> counters;
  CaptureVulkanCounters(&counters);

  Tokenize();
  context_.sorter->ExtractEventsForced();

  EXPECT_THAT(
      counters,
      testing::ElementsAre(
          std::make_tuple(1000, "vulkan.mem.device.memory.type.1.allocation",
                          1000.0),
          std::make_tuple(1000, "vulkan.mem.app.usage.unbound_memory", 1000.0),
          std::make_tuple(1100, "vulkan.mem.device.memory.type.1.allocation",
                          1500.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.unbound_memory", 1500.0),
          std::make_tuple(1300, "vulkan.mem.device.memory.type.1.allocation",
                          1000.0),
          std::make_tuple(1300, "vulkan.mem.app.usage.unbound_memory", 1000.0),
          std::make_tuple(1400, "vulkan.mem.driver.scope.COMMAND", 300.0),
          std::make_tuple(1400, "vulkan.mem.driver.usage.driver", 300.0),
          std::make_tuple(1700, "vulkan.mem.device.memory.type.1.bind", 200.0),
          std::make_tuple(1700, "vulkan.mem.app.usage.general_buffer", 200.0),
          std::make_tuple(1800, "vulkan.mem.device.memory.type.1.bind", 0.0),
          std::make_tuple(1800, "vulkan.mem.app.usage.general_buffer", 0.0)));
}

TEST_F(ProtoTraceParserTest,
       LoadVulkanMemoryEventInvalidEnumsFallbackToUnspecified) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  {
    auto* pkt = trace_->add_packet();
    pkt->set_timestamp(1000);
    auto* ev = pkt->set_vulkan_memory_event();
    ev->set_source(static_cast<VME::Source>(99));
    ev->set_operation(static_cast<VME::Operation>(-1));
    ev->set_allocation_scope(static_cast<VME::AllocationScope>(42));
    ev->set_timestamp(1000);
    ev->set_pid(42);
  }

  EXPECT_CALL(*process_, GetOrCreateProcess(42)).WillOnce(Return(1u));

  Tokenize();
  context_.sorter->ExtractEventsForced();

  using VMA = tables::VulkanMemoryAllocationsTable;
  const auto& allocs = context_.storage->vulkan_memory_allocations_table();
  ASSERT_EQ(allocs.row_count(), 1u);
  auto cursor = allocs.CreateCursor({
      dataframe::FilterSpec{VMA::ColumnIndex::timestamp, 0, dataframe::Eq{},
                            std::nullopt},
      dataframe::FilterSpec{VMA::ColumnIndex::source, 1, dataframe::Eq{},
                            std::nullopt},
      dataframe::FilterSpec{VMA::ColumnIndex::operation, 2, dataframe::Eq{},
                            std::nullopt},
      dataframe::FilterSpec{VMA::ColumnIndex::scope, 3, dataframe::Eq{},
                            std::nullopt},
  });
  cursor.SetFilterValueUnchecked(0, int64_t{1000});
  cursor.SetFilterValueUnchecked(1, "UNSPECIFIED");
  cursor.SetFilterValueUnchecked(2, "UNSPECIFIED");
  cursor.SetFilterValueUnchecked(3, "UNSPECIFIED");
  cursor.Execute();
  ASSERT_FALSE(cursor.Eof());
  EXPECT_EQ(cursor.ToRowNumber().row_number(), 0u);
}

TEST_F(ProtoTraceParserTest,
       LoadVulkanMemoryEventZeroFloorAndDriverDualHandles) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  // Unmatched handle-0 OP_DESTROY, mismatched dm=0 OP_DESTROY_BOUND, and
  // unkeyed driver OP_DESTROY must clamp at zero rather than wrapping.
  AddVulkanMemoryEvent(1000, VME::SOURCE_DEVICE_MEMORY, VME::OP_DESTROY, 0, 0,
                       500)
      ->set_memory_type(1);
  AddVulkanMemoryEvent(1100, VME::SOURCE_BUFFER, VME::OP_BIND, 0, 0, 400)
      ->set_usage_flags(0x80);
  AddVulkanMemoryEvent(1200, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0, 0,
                       400);
  AddVulkanMemoryEvent(1250, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0, 0,
                       400);
  AddVulkanMemoryEvent(1300, VME::SOURCE_DRIVER, VME::OP_DESTROY, 0, 0, 300)
      ->set_allocation_scope(VME::SCOPE_COMMAND);

  // Driver allocation with both memory_address and device_memory retired by
  // device_memory alone, and vice versa.
  {
    auto* ev = AddVulkanMemoryEvent(1400, VME::SOURCE_DRIVER, VME::OP_CREATE,
                                    0xD000, 0, 500);
    ev->set_memory_address(0xA000);
    ev->set_allocation_scope(VME::SCOPE_COMMAND);
  }
  AddVulkanMemoryEvent(1500, VME::SOURCE_DRIVER, VME::OP_DESTROY, 0xD000, 0, 0);

  AddVulkanMemoryEvent(1600, VME::SOURCE_DRIVER, VME::OP_CREATE, 0xD001, 0, 250)
      ->set_allocation_scope(VME::SCOPE_OBJECT);
  {
    auto* ev = AddVulkanMemoryEvent(1700, VME::SOURCE_DRIVER, VME::OP_DESTROY,
                                    0xD001, 0, 0);
    ev->set_memory_address(0xA001);
  }

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(9)
      .WillRepeatedly(Return(1u));

  std::vector<std::tuple<int64_t, std::string, double>> counters;
  CaptureVulkanCounters(&counters);

  Tokenize();
  context_.sorter->ExtractEventsForced();

  EXPECT_THAT(
      counters,
      testing::ElementsAre(
          std::make_tuple(1100, "vulkan.mem.device.memory.type.0.bind", 400.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.geometry_mesh", 400.0),
          std::make_tuple(1200, "vulkan.mem.device.memory.type.0.bind", 0.0),
          std::make_tuple(1400, "vulkan.mem.driver.scope.COMMAND", 500.0),
          std::make_tuple(1400, "vulkan.mem.driver.usage.driver", 500.0),
          std::make_tuple(1500, "vulkan.mem.driver.scope.COMMAND", 0.0),
          std::make_tuple(1500, "vulkan.mem.driver.usage.driver", 0.0),
          std::make_tuple(1600, "vulkan.mem.driver.scope.OBJECT", 250.0),
          std::make_tuple(1600, "vulkan.mem.driver.usage.driver", 250.0),
          std::make_tuple(1700, "vulkan.mem.driver.scope.OBJECT", 0.0),
          std::make_tuple(1700, "vulkan.mem.driver.usage.driver", 0.0)));
}

TEST_F(ProtoTraceParserTest,
       LoadVulkanMemoryEventKeyedZeroDeviceMemoryOffsetDestroy) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  AddVulkanMemoryEvent(1000, VME::SOURCE_BUFFER, VME::OP_CREATE, 0, 0x2001, 0)
      ->set_usage_flags(0x80);
  {
    auto* ev = AddVulkanMemoryEvent(1100, VME::SOURCE_BUFFER, VME::OP_BIND, 0,
                                    0x2001, 300);
    ev->set_offset(0);
  }
  {
    auto* ev = AddVulkanMemoryEvent(1200, VME::SOURCE_BUFFER, VME::OP_BIND, 0,
                                    0x2001, 200);
    ev->set_offset(400);
  }
  AddVulkanMemoryEvent(1300, VME::SOURCE_BUFFER, VME::OP_BIND, 0, 0x2001, 100);
  // Unmatched explicit offset with dm=0 must be ignored.
  AddVulkanMemoryEvent(1350, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0,
                       0x2001, 0)
      ->set_offset(999);
  // Exact offset=0 with dm=0 must retire only the offset=0 binding and keep
  // both offset=400 and the unpositioned binding plus cached usage_flags.
  AddVulkanMemoryEvent(1400, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0,
                       0x2001, 0)
      ->set_offset(0);
  // Exact offset=400 with dm=0 retires only offset=400.
  AddVulkanMemoryEvent(1500, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0,
                       0x2001, 0)
      ->set_offset(400);
  // Offsetless OP_DESTROY_BOUND retires the remaining unpositioned binding.
  AddVulkanMemoryEvent(1600, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0,
                       0x2001, 0);

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(8)
      .WillRepeatedly(Return(1u));

  std::vector<std::tuple<int64_t, std::string, double>> counters;
  CaptureVulkanCounters(&counters, {"vulkan.mem.app.usage."});

  Tokenize();
  context_.sorter->ExtractEventsForced();

  EXPECT_THAT(
      counters,
      testing::ElementsAre(
          std::make_tuple(1100, "vulkan.mem.app.usage.geometry_mesh", 300.0),
          std::make_tuple(1200, "vulkan.mem.app.usage.geometry_mesh", 500.0),
          std::make_tuple(1300, "vulkan.mem.app.usage.geometry_mesh", 600.0),
          std::make_tuple(1400, "vulkan.mem.app.usage.geometry_mesh", 300.0),
          std::make_tuple(1500, "vulkan.mem.app.usage.geometry_mesh", 100.0),
          std::make_tuple(1600, "vulkan.mem.app.usage.geometry_mesh", 0.0)));
}

TEST_F(ProtoTraceParserTest,
       LoadVulkanMemoryEventHandlelessPresenceScoringAndLifoOrder) {
  using VME = protos::pbzero::VulkanMemoryEvent;
  // Block 0x1000: older explicit memory_type=0 / explicit general_buffer must
  // beat a newer unattributed bind with defaulted memory_type=0 / default
  // cluster.
  AddVulkanMemoryEventWithKeys(1000, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE,
                               0x1000, 0, 1024,
                               {{1, "cluster"}, {2, "general_buffer"}});
  {
    auto* ev = AddVulkanMemoryEvent(1100, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x1000, 0, 256, 42, 1);
    ev->set_offset(0);
    ev->set_memory_type(0);
    auto* ann = ev->add_annotations();
    ann->set_key_iid(1);
    ann->set_string_iid(2);
  }
  {
    auto* ev = AddVulkanMemoryEvent(1200, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x1000, 0, 256, 42, 1);
    ev->set_offset(256);
  }
  {
    // Offsetless destroy with explicit memory_type=0 and cluster=general_buffer
    // retires the older explicit entry at offset=0 rather than offset=256.
    auto* ev = AddVulkanMemoryEvent(
        1300, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0x1000, 0, 256, 42, 1);
    ev->set_memory_type(0);
    auto* ann = ev->add_annotations();
    ann->set_key_iid(1);
    ann->set_string_iid(2);
  }
  // Exact offset=256 destroy proves the newer unattributed entry stayed intact.
  AddVulkanMemoryEvent(1400, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0x1000,
                       0, 256, 42, 1)
      ->set_offset(256);

  // Block 0x2000: retiring index 0 [A] from [A, B, C] preserves LIFO order so
  // an unqualified destroy still retires newer [C] before [B].
  AddVulkanMemoryEvent(2000, VME::SOURCE_DEVICE_MEMORY, VME::OP_CREATE, 0x2000,
                       0, 1000);
  {
    auto* ev = AddVulkanMemoryEvent(2100, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x2000, 0, 100);
    ev->set_offset(0);
    ev->set_usage_flags(0x10);  // uniform_constants [A]
  }
  {
    auto* ev = AddVulkanMemoryEvent(2200, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x2000, 0, 200);
    ev->set_offset(100);
    ev->set_usage_flags(0x20);  // compute_storage [B]
  }
  {
    auto* ev = AddVulkanMemoryEvent(2300, VME::SOURCE_BUFFER, VME::OP_BIND,
                                    0x2000, 0, 200);
    ev->set_offset(300);
    ev->set_usage_flags(0x80);  // geometry_mesh [C]
  }
  // Retire oldest [A] by size=100.
  AddVulkanMemoryEvent(2400, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0x2000,
                       0, 100);
  // Unqualified size=200 destroy retires newest [C] (geometry_mesh), not [B].
  AddVulkanMemoryEvent(2500, VME::SOURCE_BUFFER, VME::OP_DESTROY_BOUND, 0x2000,
                       0, 200);

  EXPECT_CALL(*process_, GetOrCreateProcess(42))
      .Times(11)
      .WillRepeatedly(Return(1u));

  std::vector<std::tuple<int64_t, std::string, double>> counters;
  CaptureVulkanCounters(&counters, {"vulkan.mem.app.usage."});

  Tokenize();
  context_.sorter->ExtractEventsForced();

  EXPECT_THAT(
      counters,
      testing::ElementsAre(
          std::make_tuple(1000, "vulkan.mem.app.usage.unbound_memory", 1024.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.general_buffer", 256.0),
          std::make_tuple(1100, "vulkan.mem.app.usage.unbound_memory", 768.0),
          std::make_tuple(1200, "vulkan.mem.app.usage.general_buffer", 512.0),
          std::make_tuple(1200, "vulkan.mem.app.usage.unbound_memory", 512.0),
          std::make_tuple(1300, "vulkan.mem.app.usage.general_buffer", 256.0),
          std::make_tuple(1300, "vulkan.mem.app.usage.unbound_memory", 768.0),
          std::make_tuple(1400, "vulkan.mem.app.usage.general_buffer", 0.0),
          std::make_tuple(1400, "vulkan.mem.app.usage.unbound_memory", 1024.0),
          std::make_tuple(2000, "vulkan.mem.app.usage.unbound_memory", 2024.0),
          std::make_tuple(2100, "vulkan.mem.app.usage.uniform_constants",
                          100.0),
          std::make_tuple(2100, "vulkan.mem.app.usage.unbound_memory", 1924.0),
          std::make_tuple(2200, "vulkan.mem.app.usage.compute_storage", 200.0),
          std::make_tuple(2200, "vulkan.mem.app.usage.unbound_memory", 1724.0),
          std::make_tuple(2300, "vulkan.mem.app.usage.geometry_mesh", 200.0),
          std::make_tuple(2300, "vulkan.mem.app.usage.unbound_memory", 1524.0),
          std::make_tuple(2400, "vulkan.mem.app.usage.uniform_constants", 0.0),
          std::make_tuple(2400, "vulkan.mem.app.usage.unbound_memory", 1624.0),
          std::make_tuple(2500, "vulkan.mem.app.usage.geometry_mesh", 0.0),
          std::make_tuple(2500, "vulkan.mem.app.usage.unbound_memory",
                          1824.0)));
}

TEST_F(ProtoTraceParserTest, LoadMemInfo) {
  auto* packet = trace_->add_packet();
  uint64_t ts = 1000;
  packet->set_timestamp(ts);
  auto* bundle = packet->set_sys_stats();
  auto* meminfo = bundle->add_meminfo();
  meminfo->set_key(protos::pbzero::MEMINFO_MEM_TOTAL);
  uint32_t value = 10;
  meminfo->set_value(value);

  EXPECT_CALL(*event_, PushCounter(static_cast<int64_t>(ts),
                                   DoubleEq(value * 1024.0), TrackId{0u}));
  Tokenize();
  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(context_.storage->track_table().row_count(), 1u);
}

TEST_F(ProtoTraceParserTest, LoadVmStats) {
  auto* packet = trace_->add_packet();
  uint64_t ts = 1000;
  packet->set_timestamp(ts);
  auto* bundle = packet->set_sys_stats();
  auto* meminfo = bundle->add_vmstat();
  meminfo->set_key(protos::pbzero::VMSTAT_COMPACT_SUCCESS);
  uint32_t value = 10;
  meminfo->set_value(value);

  EXPECT_CALL(*event_, PushCounter(static_cast<int64_t>(ts), DoubleEq(value),
                                   TrackId{0u}));
  Tokenize();
  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(context_.storage->track_table().row_count(), 1u);
}

TEST_F(ProtoTraceParserTest, LoadThermal) {
  auto* packet = trace_->add_packet();
  uint64_t ts = 1000;
  packet->set_timestamp(ts);
  auto* bundle = packet->set_sys_stats();
  auto* thermal_zone = bundle->add_thermal_zone();
  thermal_zone->set_type("MOCKTYPE");
  uint64_t temp = 10000;
  thermal_zone->set_temp(temp);

  EXPECT_CALL(*event_,
              PushCounter(static_cast<int64_t>(ts),
                          DoubleEq(static_cast<double>(temp)), TrackId{0u}));
  Tokenize();
  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(context_.storage->track_table().row_count(), 1u);
}

TEST_F(ProtoTraceParserTest, LoadProcessPacket) {
  auto* tree = trace_->add_packet()->set_process_tree();
  auto* process = tree->add_processes();
  static const char kProcName1[] = "proc1";

  process->add_cmdline(kProcName1);
  process->set_pid(1);
  process->set_ppid(3);

  EXPECT_CALL(*process_, GetOrCreateProcess(3)).WillOnce(testing::Return(2u));
  EXPECT_CALL(*process_, GetOrCreateProcess(1)).WillOnce(testing::Return(4u));
  EXPECT_CALL(*process_, SetProcessParent(4u, 2u, _));
  EXPECT_CALL(*process_, SetProcessMetadata(4u, base::StringView(kProcName1),
                                            base::StringView(kProcName1)));
  Tokenize();
  context_.sorter->ExtractEventsForced();
}

TEST_F(ProtoTraceParserTest, LoadProcessPacket_FirstCmdline) {
  auto* tree = trace_->add_packet()->set_process_tree();
  auto* process = tree->add_processes();
  static const char kProcName1[] = "proc1";
  static const char kProcName2[] = "proc2";

  process->add_cmdline(kProcName1);
  process->add_cmdline(kProcName2);
  process->set_pid(1);
  process->set_ppid(3);

  EXPECT_CALL(*process_, GetOrCreateProcess(3)).WillOnce(testing::Return(2u));
  EXPECT_CALL(*process_, GetOrCreateProcess(1)).WillOnce(testing::Return(4u));
  EXPECT_CALL(*process_, SetProcessParent(4u, 2u, _));
  EXPECT_CALL(*process_, SetProcessMetadata(4u, base::StringView(kProcName1),
                                            base::StringView("proc1 proc2")));
  Tokenize();
  context_.sorter->ExtractEventsForced();
}

TEST_F(ProtoTraceParserTest, LoadThreadPacket) {
  auto* tree = trace_->add_packet()->set_process_tree();
  auto* thread = tree->add_threads();
  thread->set_tid(1);
  thread->set_tgid(2);

  EXPECT_CALL(*process_, UpdateThread(1, 2));
  Tokenize();
  context_.sorter->ExtractEventsForced();
}

TEST_F(ProtoTraceParserTest, ProcessNameFromProcessDescriptor) {
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* process_desc = packet->set_process_descriptor();
    process_desc->set_pid(15);
    process_desc->set_process_name("OldProcessName");
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* process_desc = packet->set_process_descriptor();
    process_desc->set_pid(15);
    process_desc->set_process_name("NewProcessName");
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(2);
    packet->set_incremental_state_cleared(true);
    auto* process_desc = packet->set_process_descriptor();
    process_desc->set_pid(16);
    process_desc->set_process_name("DifferentProcessName");
  }

  EXPECT_CALL(*process_, GetOrCreateProcess(15))
      .WillRepeatedly(testing::Return(1u));
  EXPECT_CALL(*process_, GetOrCreateProcess(16)).WillOnce(testing::Return(2u));

  EXPECT_CALL(*process_,
              UpdateProcessName(1u, storage_->InternString("OldProcessName"),
                                ProcessNamePriority::kTrackDescriptor));
  // Packet with same thread, but different name should update the name.
  EXPECT_CALL(*process_,
              UpdateProcessName(1u, storage_->InternString("NewProcessName"),
                                ProcessNamePriority::kTrackDescriptor));
  EXPECT_CALL(*process_, UpdateProcessName(
                             2u, storage_->InternString("DifferentProcessName"),
                             ProcessNamePriority::kTrackDescriptor));

  Tokenize();
  context_.sorter->ExtractEventsForced();
}

TEST_F(ProtoTraceParserTest, ThreadNameFromThreadDescriptor) {
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(1000);
    thread_desc->set_reference_thread_time_us(2000);
    thread_desc->set_thread_name("OldThreadName");
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(1000);
    thread_desc->set_reference_thread_time_us(2000);
    thread_desc->set_thread_name("NewThreadName");
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(2);
    packet->set_incremental_state_cleared(true);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(11);
    thread_desc->set_reference_timestamp_us(1000);
    thread_desc->set_reference_thread_time_us(2000);
    thread_desc->set_thread_name("DifferentThreadName");
  }

  EXPECT_CALL(*process_, UpdateThread(16, 15))
      .WillRepeatedly(testing::Return(1u));
  EXPECT_CALL(*process_, UpdateThread(11, 15)).WillOnce(testing::Return(2u));

  EXPECT_CALL(*process_,
              UpdateThreadName(1u, storage_->InternString("OldThreadName"),
                               ThreadNamePriority::kTrackDescriptor));
  // Packet with same thread, but different name should update the name.
  EXPECT_CALL(*process_,
              UpdateThreadName(1u, storage_->InternString("NewThreadName"),
                               ThreadNamePriority::kTrackDescriptor));
  EXPECT_CALL(*process_, UpdateThreadName(
                             2u, storage_->InternString("DifferentThreadName"),
                             ThreadNamePriority::kTrackDescriptor));

  Tokenize();
  context_.sorter->ExtractEventsForced();
}

TEST_F(ProtoTraceParserTest, TrackEventWithoutInternedData) {
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(1000);
    thread_desc->set_reference_thread_time_us(2000);
  }
  {
    auto* packet = trace_->add_packet();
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
    auto* packet = trace_->add_packet();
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
    auto* packet = trace_->add_packet();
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

  Tokenize();

  EXPECT_CALL(*process_, UpdateThread(16, 15)).WillRepeatedly(Return(1u));

  tables::ThreadTable::Row row(16);
  row.upid = 1u;
  storage_->mutable_thread_table()->Insert(row);

  constexpr TrackId thread_time_track{0u};

  InSequence in_sequence;  // Below slices should be sorted by timestamp.
  // Only the begin thread time can be imported into the counter table.
  EXPECT_CALL(*event_, PushCounter(1005000, testing::DoubleEq(2003000),
                                   thread_time_track));
  EXPECT_CALL(*event_, PushCounter(1010000, testing::DoubleEq(2005000),
                                   thread_time_track));
  EXPECT_CALL(*event_, PushCounter(1020000, testing::DoubleEq(2010000),
                                   thread_time_track));
  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(storage_->slice_table().row_count(), 2u);
  auto rr_0 = storage_->slice_table()[SliceId(0u)];
  EXPECT_EQ(rr_0.thread_ts(), 2003000);
  EXPECT_EQ(rr_0.thread_dur(), 12000);
  auto rr_1 = storage_->slice_table()[SliceId(1u)];
  EXPECT_EQ(rr_1.thread_ts(), 2005000);
  EXPECT_EQ(rr_1.thread_dur(), 5000);
}

TEST_F(ProtoTraceParserTest, TrackEventWithoutInternedDataWithTypes) {
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(1000);
    thread_desc->set_reference_thread_time_us(2000);
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);   // absolute: 1010.
    event->set_thread_time_delta_us(5);  // absolute: 2005.
    event->add_category_iids(1);
    event->set_type(protos::pbzero::TrackEvent::TYPE_SLICE_BEGIN);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);   // absolute: 1020.
    event->set_thread_time_delta_us(5);  // absolute: 2010.
    event->add_category_iids(1);
    event->set_type(protos::pbzero::TrackEvent::TYPE_SLICE_END);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_absolute_us(1015);
    event->set_thread_time_absolute_us(2007);
    event->add_category_iids(2);
    event->set_type(protos::pbzero::TrackEvent::TYPE_INSTANT);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(2);
  }

  Tokenize();

  EXPECT_CALL(*process_, UpdateThread(16, 15)).WillRepeatedly(Return(1u));

  tables::ThreadTable::Row row(16);
  row.upid = 1u;
  storage_->mutable_thread_table()->Insert(row);

  constexpr TrackId thread_time_track{0u};

  InSequence in_sequence;  // Below slices should be sorted by timestamp.
  EXPECT_CALL(*event_, PushCounter(1010000, testing::DoubleEq(2005000),
                                   thread_time_track));
  EXPECT_CALL(*event_, PushCounter(1015000, testing::DoubleEq(2007000),
                                   thread_time_track));
  EXPECT_CALL(*event_, PushCounter(1020000, testing::DoubleEq(2010000),
                                   thread_time_track));

  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(storage_->slice_table().row_count(), 2u);
  auto rr_0 = storage_->slice_table()[SliceId(0u)];
  EXPECT_EQ(rr_0.thread_ts(), 2005000);
  EXPECT_EQ(rr_0.thread_dur(), 5000);
  auto rr_1 = storage_->slice_table()[SliceId(1u)];
  EXPECT_EQ(rr_1.thread_ts(), 2007000);
  EXPECT_EQ(rr_1.thread_dur(), 0);
}

TEST_F(ProtoTraceParserTest, TrackEventWithInternedData) {
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(1000);
    thread_desc->set_reference_thread_time_us(2000);
    thread_desc->set_reference_thread_instruction_count(3000);
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);              // absolute: 1010.
    event->set_thread_time_delta_us(5);             // absolute: 2005.
    event->set_thread_instruction_count_delta(20);  // absolute: 3020.
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('B');

    auto* interned_data = packet->set_interned_data();
    auto* cat1 = interned_data->add_event_categories();
    cat1->set_iid(1);
    cat1->set_name("cat1");
    auto* ev1 = interned_data->add_event_names();
    ev1->set_iid(1);
    ev1->set_name("ev1");
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_absolute_us(1040);
    event->set_thread_time_absolute_us(2030);
    event->set_thread_instruction_count_absolute(3100);
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('I');
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_absolute_us(1050);
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('i');
    legacy_event->set_instant_event_scope(
        protos::pbzero::TrackEvent::LegacyEvent::SCOPE_PROCESS);
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);              // absolute: 1020.
    event->set_thread_time_delta_us(5);             // absolute: 2010.
    event->set_thread_instruction_count_delta(20);  // absolute: 3040.
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('E');
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_absolute_us(1005);
    event->set_thread_time_absolute_us(2003);
    event->set_thread_instruction_count_absolute(3010);
    event->add_category_iids(2);
    event->add_category_iids(3);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(4);
    legacy_event->set_phase('X');
    legacy_event->set_duration_us(23);               // absolute end: 1028.
    legacy_event->set_thread_duration_us(12);        // absolute end: 2015.
    legacy_event->set_thread_instruction_delta(50);  // absolute end: 3060.
    legacy_event->set_bind_id(9999);
    legacy_event->set_flow_direction(
        protos::pbzero::TrackEvent::LegacyEvent::FLOW_OUT);

    auto* interned_data = packet->set_interned_data();
    auto* cat2 = interned_data->add_event_categories();
    cat2->set_iid(2);
    cat2->set_name("cat2");
    auto* cat3 = interned_data->add_event_categories();
    cat3->set_iid(3);
    cat3->set_name("cat3");
    auto* ev2 = interned_data->add_event_names();
    ev2->set_iid(4);
    ev2->set_name("ev2");
  }

  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    auto* event = packet->set_track_event();
    event->set_timestamp_absolute_us(1005);
    event->add_category_iids(2);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(4);
    legacy_event->set_phase('t');
    legacy_event->set_unscoped_id(220);
  }

  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    auto* event = packet->set_track_event();
    event->set_timestamp_absolute_us(1005);
    event->add_category_iids(2);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(4);
    legacy_event->set_phase('f');
    legacy_event->set_unscoped_id(330);
    legacy_event->set_bind_to_enclosing(false);
  }

  Tokenize();

  EXPECT_CALL(*process_, UpdateThread(16, 15)).WillRepeatedly(Return(1u));

  tables::ThreadTable::Row row(16);
  row.upid = 2u;
  storage_->mutable_thread_table()->Insert(row);

  constexpr TrackId thread_time_track{0u};
  constexpr TrackId thread_instruction_count_track{1u};

  InSequence in_sequence;  // Below slices should be sorted by timestamp.

  // Only the begin timestamp counters can be imported into the counter table.
  EXPECT_CALL(*event_, PushCounter(1005000, testing::DoubleEq(2003000),
                                   thread_time_track));
  EXPECT_CALL(*event_, PushCounter(1005000, testing::DoubleEq(3010),
                                   thread_instruction_count_track));

  EXPECT_CALL(*event_, PushCounter(1010000, testing::DoubleEq(2005000),
                                   thread_time_track));
  EXPECT_CALL(*event_, PushCounter(1010000, testing::DoubleEq(3020),
                                   thread_instruction_count_track));

  EXPECT_CALL(*event_, PushCounter(1020000, testing::DoubleEq(2010000),
                                   thread_time_track));
  EXPECT_CALL(*event_, PushCounter(1020000, testing::DoubleEq(3040),
                                   thread_instruction_count_track));

  EXPECT_CALL(*event_, PushCounter(1040000, testing::DoubleEq(2030000),
                                   thread_time_track));
  EXPECT_CALL(*event_, PushCounter(1040000, testing::DoubleEq(3100),
                                   thread_instruction_count_track));

  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(storage_->slice_table().row_count(), 4u);
  auto rr_0 = storage_->slice_table()[SliceId(0u)];
  EXPECT_EQ(rr_0.thread_ts(), 2003000);
  EXPECT_EQ(rr_0.thread_dur(), 12000);
  EXPECT_EQ(rr_0.thread_instruction_count(), 3010);
  EXPECT_EQ(rr_0.thread_instruction_delta(), 50);
  auto rr_1 = storage_->slice_table()[SliceId(1u)];
  EXPECT_EQ(rr_1.thread_ts(), 2005000);
  EXPECT_EQ(rr_1.thread_dur(), 5000);
  EXPECT_EQ(rr_1.thread_instruction_count(), 3020);
  EXPECT_EQ(rr_1.thread_instruction_delta(), 20);
  auto rr_2 = storage_->slice_table()[SliceId(2u)];
  EXPECT_EQ(rr_2.thread_ts(), 2030000);
  EXPECT_EQ(rr_2.thread_dur(), 0);
  EXPECT_EQ(rr_2.thread_instruction_count(), 3100);
  EXPECT_EQ(rr_2.thread_instruction_delta(), 0);
}

TEST_F(ProtoTraceParserTest, TrackEventAsyncEvents) {
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(1000);
    thread_desc->set_reference_thread_time_us(2000);
    thread_desc->set_reference_thread_instruction_count(3000);
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);              // absolute: 1010.
    event->set_thread_time_delta_us(5);             // absolute: 2005.
    event->set_thread_instruction_count_delta(20);  // absolute: 3020.
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('b');
    legacy_event->set_global_id(10);
    legacy_event->set_use_async_tts(true);

    auto* interned_data = packet->set_interned_data();
    auto* cat1 = interned_data->add_event_categories();
    cat1->set_iid(1);
    cat1->set_name("cat1");
    auto* ev1 = interned_data->add_event_names();
    ev1->set_iid(1);
    ev1->set_name("ev1");
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);              // absolute: 1020.
    event->set_thread_time_delta_us(5);             // absolute: 2010.
    event->set_thread_instruction_count_delta(20);  // absolute: 3040.
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('e');
    legacy_event->set_global_id(10);
    legacy_event->set_use_async_tts(true);
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_absolute_us(1015);
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(2);
    legacy_event->set_phase('n');
    legacy_event->set_global_id(10);

    auto* interned_data = packet->set_interned_data();
    auto* ev2 = interned_data->add_event_names();
    ev2->set_iid(2);
    ev2->set_name("ev2");
  }
  {
    // Different category but same global_id -> separate track.
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_absolute_us(1018);
    event->add_category_iids(2);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(2);
    legacy_event->set_phase('n');
    legacy_event->set_global_id(15);

    auto* interned_data = packet->set_interned_data();
    auto* cat2 = interned_data->add_event_categories();
    cat2->set_iid(2);
    cat2->set_name("cat2");
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_absolute_us(1030);
    event->add_category_iids(2);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(2);
    legacy_event->set_phase('n');
    legacy_event->set_local_id(15);
    legacy_event->set_id_scope("scope1");
  }

  Tokenize();

  EXPECT_CALL(*process_, UpdateThread(16, 15)).WillRepeatedly(Return(1u));

  tables::ThreadTable::Row row(16);
  row.upid = 1u;
  storage_->mutable_thread_table()->Insert(row);

  StringId ev_1 = storage_->InternString("ev1");
  StringId ev_2 = storage_->InternString("ev2");

  TrackId thread_time_track{0u};
  TrackId thread_instruction_count_track{1u};

  InSequence in_sequence;  // Below slices should be sorted by timestamp.

  EXPECT_CALL(*event_, PushCounter(1010000, testing::DoubleEq(2005000),
                                   thread_time_track));
  EXPECT_CALL(*event_, PushCounter(1010000, testing::DoubleEq(3020),
                                   thread_instruction_count_track));
  EXPECT_CALL(*event_, PushCounter(1020000, testing::DoubleEq(2010000),
                                   thread_time_track));
  EXPECT_CALL(*event_, PushCounter(1020000, testing::DoubleEq(3040),
                                   thread_instruction_count_track));

  context_.sorter->ExtractEventsForced();

  // First track is for the thread; second first async, third and fourth for
  // thread time and instruction count, others are the async event tracks.
  EXPECT_EQ(storage_->track_table().row_count(), 5u);
  EXPECT_EQ(storage_->track_table()[2].name(), ev_1);
  EXPECT_EQ(storage_->track_table()[3].name(), ev_2);
  EXPECT_EQ(storage_->track_table()[4].name(), ev_2);

  EXPECT_EQ(storage_->track_table()[2].upid(), std::nullopt);
  EXPECT_EQ(storage_->track_table()[3].upid(), std::nullopt);
  EXPECT_EQ(storage_->track_table()[4].upid(), 1u);

  EXPECT_EQ(storage_->virtual_track_slices().slice_count(), 1u);
  EXPECT_EQ(storage_->virtual_track_slices().slice_ids()[0], SliceId(0u));
  EXPECT_EQ(storage_->virtual_track_slices().thread_timestamp_ns()[0], 2005000);
  EXPECT_EQ(storage_->virtual_track_slices().thread_duration_ns()[0], 5000);
  EXPECT_EQ(storage_->virtual_track_slices().thread_instruction_counts()[0],
            3020);
  EXPECT_EQ(storage_->virtual_track_slices().thread_instruction_deltas()[0],
            20);
}

// TODO(eseckler): Also test instant events on separate tracks.
TEST_F(ProtoTraceParserTest, TrackEventWithTrackDescriptors) {
  // Sequence 1.
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    packet->set_timestamp(1000000);
    auto* track_desc = packet->set_track_descriptor();
    track_desc->set_uuid(1234);
    track_desc->set_name("Thread track 1");
    track_desc->set_disallow_merging_with_system_tracks(true);
    auto* thread_desc = track_desc->set_thread();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    auto* chrome_thread = track_desc->set_chrome_thread();
    chrome_thread->set_thread_type(
        protos::chrome_enums::pbzero::THREAD_SAMPLING_PROFILER);
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_timestamp(1000000);
    auto* track_desc = packet->set_track_descriptor();
    track_desc->set_uuid(5678);
    track_desc->set_name("Async track 1");
  }
  {
    // Async event started on "Async track 1".
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_timestamp(1010000);
    auto* event = packet->set_track_event();
    event->set_track_uuid(5678);
    event->set_thread_time_absolute_us(2005);
    event->set_thread_instruction_count_absolute(3020);
    event->add_category_iids(1);
    event->set_name_iid(1);
    event->set_type(protos::pbzero::TrackEvent::TYPE_SLICE_BEGIN);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_use_async_tts(true);

    auto* interned_data = packet->set_interned_data();
    auto* cat1 = interned_data->add_event_categories();
    cat1->set_iid(1);
    cat1->set_name("cat1");
    auto* ev1 = interned_data->add_event_names();
    ev1->set_iid(1);
    ev1->set_name("ev1");
  }
  {
    // Instant event on "Thread track 1".
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_timestamp(1015000);
    auto* event = packet->set_track_event();
    event->set_track_uuid(1234);
    event->set_thread_time_absolute_us(2007);
    event->add_category_iids(2);
    event->set_name_iid(2);
    event->set_type(protos::pbzero::TrackEvent::TYPE_INSTANT);

    auto* interned_data = packet->set_interned_data();
    auto* cat1 = interned_data->add_event_categories();
    cat1->set_iid(2);
    cat1->set_name("cat2");
    auto* ev1 = interned_data->add_event_names();
    ev1->set_iid(2);
    ev1->set_name("ev2");
  }

  // Sequence 2.
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(2);
    packet->set_incremental_state_cleared(true);
    packet->set_timestamp(1000000);
    auto* track_desc = packet->set_track_descriptor();
    track_desc->set_uuid(4321);
    track_desc->set_name("Thread track 2");
    track_desc->set_disallow_merging_with_system_tracks(true);
    auto* thread_desc = track_desc->set_thread();
    thread_desc->set_pid(15);
    thread_desc->set_tid(17);
  }
  {
    // Async event completed on "Async track 1".
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(2);
    packet->set_timestamp(1020000);
    auto* event = packet->set_track_event();
    event->set_track_uuid(5678);
    event->set_thread_time_absolute_us(2010);
    event->set_thread_instruction_count_absolute(3040);
    event->set_type(protos::pbzero::TrackEvent::TYPE_SLICE_END);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_use_async_tts(true);
  }
  {
    // Instant event on "Thread track 2".
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(2);
    packet->set_timestamp(1016000);
    auto* event = packet->set_track_event();
    event->set_track_uuid(4321);
    event->set_thread_time_absolute_us(2008);
    event->add_category_iids(1);
    event->set_name_iid(1);
    event->set_type(protos::pbzero::TrackEvent::TYPE_INSTANT);

    auto* interned_data = packet->set_interned_data();
    auto* cat1 = interned_data->add_event_categories();
    cat1->set_iid(1);
    cat1->set_name("cat3");
    auto* ev1 = interned_data->add_event_names();
    ev1->set_iid(1);
    ev1->set_name("ev3");
  }

  EXPECT_CALL(
      *process_,
      UpdateThreadName(1u, storage_->InternString("StackSamplingProfiler"),
                       ThreadNamePriority::kTrackDescriptorThreadType));
  EXPECT_CALL(*process_,
              UpdateThreadName(2u, kNullStringId,
                               ThreadNamePriority::kTrackDescriptor));
  EXPECT_CALL(*process_,
              UpdateThreadName(1u, kNullStringId,
                               ThreadNamePriority::kTrackDescriptor));
  EXPECT_CALL(*process_, UpdateThread(16, 15)).WillRepeatedly(Return(1u));
  EXPECT_CALL(*process_, UpdateThread(17, 15)).WillRepeatedly(Return(2u));

  tables::ThreadTable::Row t1(16);
  t1.upid = 1u;
  storage_->mutable_thread_table()->Insert(t1);

  tables::ThreadTable::Row t2(16);
  t2.upid = 2u;
  storage_->mutable_thread_table()->Insert(t2);

  Tokenize();

  InSequence in_sequence;  // Below slices should be sorted by timestamp.

  EXPECT_CALL(*event_,
              PushCounter(1015000, testing::DoubleEq(2007000), TrackId{1}));

  EXPECT_CALL(*event_,
              PushCounter(1016000, testing::DoubleEq(2008000), TrackId{3}));

  context_.sorter->ExtractEventsForced();

  // First track is "Thread track 1"; second is "Async track 1", third is global
  // default track (parent of async track), fourth is "Thread track 2", fifth &
  // sixth are thread time tracks for thread 1 and 2.
  EXPECT_EQ(storage_->track_table().row_count(), 5u);
  EXPECT_EQ(storage_->GetString((storage_->track_table()[0].name())),
            "Async track 1");
  EXPECT_EQ(storage_->GetString((storage_->track_table()[2].name())),
            "Thread track 1");
  EXPECT_EQ(storage_->GetString((storage_->track_table()[4].name())),
            "Thread track 2");
  EXPECT_EQ(storage_->track_table()[2].utid(), 1u);
  EXPECT_EQ(storage_->track_table()[4].utid(), 2u);

  EXPECT_EQ(storage_->virtual_track_slices().slice_count(), 1u);
  EXPECT_EQ(storage_->virtual_track_slices().slice_ids()[0], SliceId(0u));
  EXPECT_EQ(storage_->virtual_track_slices().thread_timestamp_ns()[0], 2005000);
  EXPECT_EQ(storage_->virtual_track_slices().thread_duration_ns()[0], 5000);
  EXPECT_EQ(storage_->virtual_track_slices().thread_instruction_counts()[0],
            3020);
  EXPECT_EQ(storage_->virtual_track_slices().thread_instruction_deltas()[0],
            20);

  EXPECT_EQ(storage_->slice_table().row_count(), 3u);
  auto rr_0 = storage_->slice_table()[SliceId(1u)];
  EXPECT_EQ(rr_0.thread_ts(), 2007000);
  EXPECT_EQ(rr_0.thread_dur(), 0);
  // There was no thread instructions in the packets above.
  EXPECT_FALSE(rr_0.thread_instruction_count());
  EXPECT_FALSE(rr_0.thread_instruction_delta());
  auto rr_1 = storage_->slice_table()[SliceId(2u)];
  EXPECT_EQ(rr_1.thread_ts(), 2008000);
  EXPECT_EQ(rr_1.thread_dur(), 0);
  EXPECT_FALSE(rr_1.thread_instruction_count());
  EXPECT_FALSE(rr_1.thread_instruction_delta());
}

TEST_F(ProtoTraceParserTest, TrackEventWithResortedCounterDescriptor) {
  // Descriptors with timestamps after the event below. They will be tokenized
  // in the order they appear here, but then resorted before parsing to appear
  // after the events below.
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    packet->set_timestamp(3000);
    auto* track_desc = packet->set_track_descriptor();
    track_desc->set_uuid(1);
    auto* thread_desc = track_desc->set_thread();
    thread_desc->set_pid(5);
    thread_desc->set_tid(1);
    thread_desc->set_thread_name("t1");
    // Default to track for "t1" and an extra counter for thread time.
    auto* track_event_defaults =
        packet->set_trace_packet_defaults()->set_track_event_defaults();
    track_event_defaults->set_track_uuid(1);
    // Thread-time counter track defined below.
    track_event_defaults->add_extra_counter_track_uuids(10);
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_timestamp(3000);
    auto* track_desc = packet->set_track_descriptor();
    track_desc->set_uuid(10);
    track_desc->set_parent_uuid(1);
    auto* counter = track_desc->set_counter();
    counter->set_type(
        protos::pbzero::CounterDescriptor::COUNTER_THREAD_TIME_NS);
    counter->set_unit_multiplier(1000);  // provided in us.
    counter->set_is_incremental(true);
  }
  {
    // Event with timestamps before the descriptors above. The thread time
    // counter values should still be imported as counter values and as args for
    // JSON export. Should appear on default track "t1" with
    // extra_counter_values for "c1".
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_sequence_flags(
        protos::pbzero::TracePacket::SEQ_NEEDS_INCREMENTAL_STATE);
    packet->set_timestamp(1000);
    auto* event = packet->set_track_event();
    event->add_categories("cat1");
    event->set_name("ev1");
    event->set_type(protos::pbzero::TrackEvent::TYPE_SLICE_BEGIN);
    event->add_extra_counter_values(1000);  // absolute: 1000000.
  }
  {
    // End for "ev1".
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_timestamp(1100);
    auto* event = packet->set_track_event();
    event->set_type(protos::pbzero::TrackEvent::TYPE_SLICE_END);
    event->add_extra_counter_values(10);  // absolute: 1010000.
  }

  EXPECT_CALL(*process_, UpdateThread(1, 5)).WillRepeatedly(Return(1u));

  tables::ThreadTable::Row t1(16);
  t1.upid = 1u;
  storage_->mutable_thread_table()->Insert(t1);

  Tokenize();

  InSequence in_sequence;  // Below slices should be sorted by timestamp.

  EXPECT_CALL(*event_,
              PushCounter(1000, testing::DoubleEq(1000000), TrackId{1}));

  EXPECT_CALL(*event_,
              PushCounter(1100, testing::DoubleEq(1010000), TrackId{1}));

  EXPECT_CALL(*process_,
              UpdateThreadName(1u, storage_->InternString("t1"),
                               ThreadNamePriority::kTrackDescriptor));

  context_.sorter->ExtractEventsForced();

  // First track is thread time track, second is "t1".
  EXPECT_EQ(storage_->track_table().row_count(), 2u);
  EXPECT_EQ(storage_->track_table()[1].utid(), 1u);

  // Counter values should also be imported into thread slices.
  EXPECT_EQ(storage_->slice_table().row_count(), 1u);
  auto rr_0 = storage_->slice_table()[SliceId(0u)];
  EXPECT_EQ(rr_0.thread_ts(), 1000000);
  EXPECT_EQ(rr_0.thread_dur(), 10000);
}

TEST_F(ProtoTraceParserTest, TrackEventWithoutIncrementalStateReset) {
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(1000);
    thread_desc->set_reference_thread_time_us(2000);
  }
  {
    // Event should be discarded because delta timestamps require valid
    // incremental state + thread descriptor.
    auto* packet = trace_->add_packet();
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
    // Event should be discarded because it specifies
    // SEQ_NEEDS_INCREMENTAL_STATE.
    auto* packet = trace_->add_packet();
    packet->set_timestamp(2000000);
    packet->set_trusted_packet_sequence_id(1);
    packet->set_sequence_flags(
        protos::pbzero::TracePacket::SEQ_NEEDS_INCREMENTAL_STATE);
    auto* event = packet->set_track_event();
    event->add_categories("cat");
    event->set_name("ev1");
    event->set_type(protos::pbzero::TrackEvent::TYPE_INSTANT);
  }
  {
    // Event should be accepted because it does not specify
    // SEQ_NEEDS_INCREMENTAL_STATE and uses absolute timestamps.
    auto* packet = trace_->add_packet();
    packet->set_timestamp(2100000);
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->add_categories("cat1");
    event->set_name("ev2");
    event->set_type(protos::pbzero::TrackEvent::TYPE_INSTANT);
  }

  Tokenize();

  StringId cat1 = storage_->InternString("cat1");
  StringId ev2 = storage_->InternString("ev2");

  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(storage_->slice_table().row_count(), 1u);
  auto rr_0 = storage_->slice_table()[SliceId(0u)];
  EXPECT_EQ(rr_0.category(), cat1);
  EXPECT_EQ(rr_0.name(), ev2);
}

TEST_F(ProtoTraceParserTest, TrackEventWithoutThreadDescriptor) {
  {
    // Event should be discarded because it specifies delta timestamps and no
    // thread descriptor was seen yet.
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);
    event->set_thread_time_delta_us(5);
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('B');
  }
  {
    // Events that specify SEQ_NEEDS_INCREMENTAL_STATE should be accepted even
    // if there's no valid thread descriptor.
    auto* packet = trace_->add_packet();
    packet->set_timestamp(2000000);
    packet->set_trusted_packet_sequence_id(1);
    packet->set_sequence_flags(
        protos::pbzero::TracePacket::SEQ_NEEDS_INCREMENTAL_STATE);
    auto* event = packet->set_track_event();
    event->add_categories("cat1");
    event->set_name("ev1");
    event->set_type(protos::pbzero::TrackEvent::TYPE_INSTANT);
  }

  Tokenize();

  StringId cat1 = storage_->InternString("cat1");
  StringId ev1 = storage_->InternString("ev1");

  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(storage_->slice_table().row_count(), 1u);
  auto rr_0 = storage_->slice_table()[SliceId(0u)];
  EXPECT_EQ(rr_0.ts(), 2000000);
  EXPECT_EQ(rr_0.track_id(), TrackId{0});
  EXPECT_EQ(rr_0.dur(), 0);
  EXPECT_EQ(rr_0.category(), cat1);
  EXPECT_EQ(rr_0.name(), ev1);
}

TEST_F(ProtoTraceParserTest, TrackEventWithDataLoss) {
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(1000);
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);  // absolute: 1010.
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('B');
  }
  {
    // Event should be dropped because data loss occurred before.
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_previous_packet_dropped(true);  // Data loss occurred.
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('E');
  }
  {
    // Event should be dropped because incremental state is invalid.
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('E');
  }
  {
    // Event should be dropped because no new thread descriptor was seen yet.
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('E');
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(2000);
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);  // absolute: 2010.
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('E');
  }

  Tokenize();

  EXPECT_CALL(*process_, UpdateThread(16, 15)).WillRepeatedly(Return(1u));

  tables::ThreadTable::Row row(16);
  row.upid = 1u;
  storage_->mutable_thread_table()->Insert(row);

  StringId unknown_cat = storage_->InternString("unknown(1)");
  constexpr TrackId track{0u};
  InSequence in_sequence;  // Below slices should be sorted by timestamp.

  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(storage_->slice_table().row_count(), 1u);
  auto rr_0 = storage_->slice_table()[SliceId(0u)];
  EXPECT_EQ(rr_0.ts(), 1010000);
  EXPECT_EQ(rr_0.track_id(), track);
  EXPECT_EQ(rr_0.dur(), 1000000);
  EXPECT_EQ(rr_0.category(), unknown_cat);
  EXPECT_EQ(rr_0.name(), std::nullopt);
}

TEST_F(ProtoTraceParserTest, TrackEventMultipleSequences) {
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(1000);
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);  // absolute: 1010.
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('B');

    auto* interned_data = packet->set_interned_data();
    auto* cat1 = interned_data->add_event_categories();
    cat1->set_iid(1);
    cat1->set_name("cat1");
    auto* ev1 = interned_data->add_event_names();
    ev1->set_iid(1);
    ev1->set_name("ev1");
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(2);
    packet->set_incremental_state_cleared(true);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(17);
    thread_desc->set_reference_timestamp_us(995);
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(2);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);  // absolute: 1005.
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('B');

    auto* interned_data = packet->set_interned_data();
    auto* cat1 = interned_data->add_event_categories();
    cat1->set_iid(1);
    cat1->set_name("cat1");
    auto* ev2 = interned_data->add_event_names();
    ev2->set_iid(1);
    ev2->set_name("ev2");
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);  // absolute: 1020.
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('E');
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(2);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);  // absolute: 1015.
    event->add_category_iids(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('E');
  }

  Tokenize();

  EXPECT_CALL(*process_, UpdateThread(16, 15)).WillRepeatedly(Return(1u));
  EXPECT_CALL(*process_, UpdateThread(17, 15)).WillRepeatedly(Return(2u));

  tables::ThreadTable::Row t1(16);
  t1.upid = 1u;
  storage_->mutable_thread_table()->Insert(t1);

  tables::ThreadTable::Row t2(17);
  t2.upid = 1u;
  storage_->mutable_thread_table()->Insert(t2);

  StringId cat_1 = storage_->InternString("cat1");
  StringId ev_2 = storage_->InternString("ev2");
  StringId ev_1 = storage_->InternString("ev1");

  constexpr TrackId thread_2_track{0u};
  constexpr TrackId thread_1_track{1u};
  InSequence in_sequence;  // Below slices should be sorted by timestamp.

  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(storage_->slice_table().row_count(), 2u);
  auto rr_0 = storage_->slice_table()[SliceId(0u)];
  EXPECT_EQ(rr_0.ts(), 1005000);
  EXPECT_EQ(rr_0.track_id(), thread_2_track);
  EXPECT_EQ(rr_0.dur(), 10000);
  EXPECT_EQ(rr_0.category(), cat_1);
  EXPECT_EQ(rr_0.name(), ev_2);

  auto rr_1 = storage_->slice_table()[SliceId(1u)];
  EXPECT_EQ(rr_1.ts(), 1010000);
  EXPECT_EQ(rr_1.track_id(), thread_1_track);
  EXPECT_EQ(rr_1.dur(), 10000);
  EXPECT_EQ(rr_1.category(), cat_1);
  EXPECT_EQ(rr_1.name(), ev_1);
}

TEST_F(ProtoTraceParserTest, TrackEventWithDebugAnnotations) {
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(1000);
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);  // absolute: 1010.
    event->add_category_iids(1);
    auto* annotation1 = event->add_debug_annotations();
    annotation1->set_name_iid(1);
    annotation1->set_uint_value(10u);
    auto* annotation2 = event->add_debug_annotations();
    annotation2->set_name_iid(2);
    auto* nested = annotation2->set_nested_value();
    nested->set_nested_type(protos::pbzero::DebugAnnotation::NestedValue::DICT);
    nested->add_dict_keys("child1");
    nested->add_dict_keys("child2");
    auto* child1 = nested->add_dict_values();
    child1->set_nested_type(
        protos::pbzero::DebugAnnotation::NestedValue::UNSPECIFIED);
    child1->set_bool_value(true);
    auto* child2 = nested->add_dict_values();
    child2->set_nested_type(
        protos::pbzero::DebugAnnotation::NestedValue::ARRAY);
    auto* child21 = child2->add_array_values();
    child21->set_nested_type(
        protos::pbzero::DebugAnnotation::NestedValue::UNSPECIFIED);
    child21->set_string_value("child21");
    auto* child22 = child2->add_array_values();
    child22->set_nested_type(
        protos::pbzero::DebugAnnotation::NestedValue::UNSPECIFIED);
    child22->set_double_value(2.2);
    auto* child23 = child2->add_array_values();
    child23->set_nested_type(
        protos::pbzero::DebugAnnotation::NestedValue::UNSPECIFIED);
    child23->set_int_value(23);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('B');

    auto* interned_data = packet->set_interned_data();
    auto* cat1 = interned_data->add_event_categories();
    cat1->set_iid(1);
    cat1->set_name("cat1");
    auto* ev1 = interned_data->add_event_names();
    ev1->set_iid(1);
    ev1->set_name("ev1");
    auto* an1 = interned_data->add_debug_annotation_names();
    an1->set_iid(1);
    an1->set_name("an1");
    auto* an2 = interned_data->add_debug_annotation_names();
    an2->set_iid(2);
    an2->set_name("an2");
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);  // absolute: 1020.
    event->add_category_iids(1);
    auto* annotation3 = event->add_debug_annotations();
    annotation3->set_name_iid(3);
    annotation3->set_int_value(-3);
    auto* annotation4 = event->add_debug_annotations();
    annotation4->set_name_iid(4);
    annotation4->set_bool_value(true);
    auto* annotation5 = event->add_debug_annotations();
    annotation5->set_name_iid(5);
    annotation5->set_double_value(-5.5);
    auto* annotation6 = event->add_debug_annotations();
    annotation6->set_name_iid(6);
    annotation6->set_pointer_value(20u);
    auto* annotation7 = event->add_debug_annotations();
    annotation7->set_name_iid(7);
    annotation7->set_string_value("val7");
    auto* annotation8 = event->add_debug_annotations();
    annotation8->set_name_iid(8);
    annotation8->set_legacy_json_value(
        "{\"val8\": {\"a\": 42, \"b\": \"val8b\"}, \"arr8\": [1, 2, 3]}");
    auto* annotation9 = event->add_debug_annotations();
    annotation9->set_name_iid(9);
    annotation9->set_int_value(15);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('E');

    auto* interned_data = packet->set_interned_data();
    auto* an3 = interned_data->add_debug_annotation_names();
    an3->set_iid(3);
    an3->set_name("an3");
    auto* an4 = interned_data->add_debug_annotation_names();
    an4->set_iid(4);
    an4->set_name("an4");
    auto* an5 = interned_data->add_debug_annotation_names();
    an5->set_iid(5);
    an5->set_name("an5");
    auto* an6 = interned_data->add_debug_annotation_names();
    an6->set_iid(6);
    an6->set_name("an6");
    auto* an7 = interned_data->add_debug_annotation_names();
    an7->set_iid(7);
    an7->set_name("an7");
    auto* an8 = interned_data->add_debug_annotation_names();
    an8->set_iid(8);
    an8->set_name("an8");
    auto* an9 = interned_data->add_debug_annotation_names();
    an9->set_iid(9);
    an9->set_name("an8.foo");
  }

  Tokenize();

  EXPECT_CALL(*process_, UpdateThread(16, 15)).WillRepeatedly(Return(1u));

  tables::ThreadTable::Row row(16);
  row.upid = 1u;
  storage_->mutable_thread_table()->Insert(row);

  StringId cat_1 = storage_->InternString("cat1");
  StringId ev_1 = storage_->InternString("ev1");

  constexpr TrackId track{0u};

  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(storage_->slice_table().row_count(), 1u);
  auto rr_0 = storage_->slice_table()[SliceId(0u)];
  EXPECT_EQ(rr_0.ts(), 1010000);
  EXPECT_EQ(rr_0.track_id(), track);
  EXPECT_EQ(rr_0.dur(), 10000);
  EXPECT_EQ(rr_0.category(), cat_1);
  EXPECT_EQ(rr_0.name(), ev_1);
}

TEST_F(ProtoTraceParserTest, TrackEventWithTaskExecution) {
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(1000);
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);  // absolute: 1010.
    event->add_category_iids(1);
    auto* task_execution = event->set_task_execution();
    task_execution->set_posted_from_iid(1);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('B');

    auto* interned_data = packet->set_interned_data();
    auto* cat1 = interned_data->add_event_categories();
    cat1->set_iid(1);
    cat1->set_name("cat1");
    auto* ev1 = interned_data->add_event_names();
    ev1->set_iid(1);
    ev1->set_name("ev1");
    auto* loc1 = interned_data->add_source_locations();
    loc1->set_iid(1);
    loc1->set_file_name("file1");
    loc1->set_function_name("func1");
    loc1->set_line_number(42);
  }

  Tokenize();

  EXPECT_CALL(*process_, UpdateThread(16, 15)).WillRepeatedly(Return(1u));

  tables::ThreadTable::Row row(16);
  row.upid = 1u;
  storage_->mutable_thread_table()->Insert(row);

  constexpr TrackId track{0u};

  InSequence in_sequence;  // Below slices should be sorted by timestamp.

  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(storage_->slice_table().row_count(), 1u);
  auto rr_0 = storage_->slice_table()[SliceId(0u)];
  EXPECT_EQ(rr_0.ts(), 1010000);
  EXPECT_EQ(rr_0.track_id(), track);
}

TEST_F(ProtoTraceParserTest, TrackEventWithLogMessage) {
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(1000);
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);  // absolute: 1010.
    event->add_category_iids(1);

    auto* log_message = event->set_log_message();
    log_message->set_body_iid(1);
    log_message->set_source_location_iid(1);

    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    legacy_event->set_phase('I');

    auto* interned_data = packet->set_interned_data();
    auto* cat1 = interned_data->add_event_categories();
    cat1->set_iid(1);
    cat1->set_name("cat1");

    auto* ev1 = interned_data->add_event_names();
    ev1->set_iid(1);
    ev1->set_name("ev1");

    auto* body = interned_data->add_log_message_body();
    body->set_iid(1);
    body->set_body("body1");

    auto* loc1 = interned_data->add_source_locations();
    loc1->set_iid(1);
    loc1->set_file_name("file1");
    loc1->set_function_name("func1");
    loc1->set_line_number(1);
  }

  Tokenize();

  EXPECT_CALL(*process_, UpdateThread(16, 15)).WillRepeatedly(Return(1u));

  tables::ThreadTable::Row row(16);
  row.upid = 1u;
  storage_->mutable_thread_table()->Insert(row);

  StringId body_1 = storage_->InternString("body1");
  StringId source_location_id = storage_->InternString("file1:1");

  constexpr TrackId track{0};
  InSequence in_sequence;  // Below slices should be sorted by timestamp.

  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(storage_->slice_table().row_count(), 1u);
  auto rr_0 = storage_->slice_table()[SliceId(0u)];
  EXPECT_EQ(rr_0.ts(), 1010000);
  EXPECT_EQ(rr_0.track_id(), track);

  EXPECT_GT(context_.storage->log_table().row_count(), 0u);
  EXPECT_EQ(context_.storage->log_table()[0].ts(), 1010000);
  EXPECT_EQ(context_.storage->log_table()[0].msg(), body_1);
  EXPECT_EQ(context_.storage->log_table()[0].tag(),
            std::make_optional(source_location_id));
}

TEST_F(ProtoTraceParserTest, TrackEventParseLegacyEventIntoRawTable) {
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(1000);
    thread_desc->set_reference_thread_time_us(2000);
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);   // absolute: 1010.
    event->set_thread_time_delta_us(5);  // absolute: 2005.
    event->add_category_iids(1);

    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
    // Represents a phase that isn't parsed into regular trace processor tables.
    legacy_event->set_phase('?');
    legacy_event->set_duration_us(23);
    legacy_event->set_thread_duration_us(15);
    legacy_event->set_global_id(99u);
    legacy_event->set_id_scope("scope1");
    legacy_event->set_use_async_tts(true);

    auto* annotation1 = event->add_debug_annotations();
    annotation1->set_name_iid(1);
    annotation1->set_uint_value(10u);

    auto* interned_data = packet->set_interned_data();
    auto* cat1 = interned_data->add_event_categories();
    cat1->set_iid(1);
    cat1->set_name("cat1");
    auto* ev1 = interned_data->add_event_names();
    ev1->set_iid(1);
    ev1->set_name("ev1");
    auto* an1 = interned_data->add_debug_annotation_names();
    an1->set_iid(1);
    an1->set_name("an1");
  }

  Tokenize();

  EXPECT_CALL(*process_, UpdateThread(16, 15)).WillRepeatedly(Return(1u));
  // Only the begin thread time can be imported into the counter table.
  EXPECT_CALL(*event_,
              PushCounter(1010000, testing::DoubleEq(2005000), TrackId{0}));

  tables::ThreadTable::Row row(16);
  row.upid = 1u;
  storage_->mutable_thread_table()->Insert(row);

  StringId cat_1 = storage_->InternString("cat1");
  StringId ev_1 = storage_->InternString("ev1");
  StringId scope_1 = storage_->InternString("scope1");
  StringId question = storage_->InternString("?");
  StringId debug_an_1 = storage_->InternString("debug.an1");

  context_.sorter->ExtractEventsForced();

  ::testing::Mock::VerifyAndClearExpectations(storage_);

  // Verify raw_table and args contents.
  const auto& raw_table = storage_->chrome_raw_table();
  EXPECT_EQ(raw_table.row_count(), 1u);
  EXPECT_EQ(raw_table[0].ts(), 1010000);
  EXPECT_EQ(raw_table[0].name(),
            storage_->InternString("track_event.legacy_event"));
  EXPECT_EQ(raw_table[0].utid(), 1u);
  EXPECT_TRUE(raw_table[0].arg_set_id());

  uint32_t arg_set_id = raw_table[0].arg_set_id();
  EXPECT_TRUE(HasArg(arg_set_id,
                     storage_->InternString("legacy_event.category"),
                     Variadic::String(cat_1)));
  EXPECT_TRUE(HasArg(arg_set_id, storage_->InternString("legacy_event.name"),
                     Variadic::String(ev_1)));
  EXPECT_TRUE(HasArg(arg_set_id, storage_->InternString("legacy_event.phase"),
                     Variadic::String(question)));
  EXPECT_TRUE(HasArg(arg_set_id,
                     storage_->InternString("legacy_event.duration_ns"),
                     Variadic::Integer(23000)));
  EXPECT_TRUE(HasArg(arg_set_id,
                     storage_->InternString("legacy_event.thread_timestamp_ns"),
                     Variadic::Integer(2005000)));
  EXPECT_TRUE(HasArg(arg_set_id,
                     storage_->InternString("legacy_event.thread_duration_ns"),
                     Variadic::Integer(15000)));
  EXPECT_TRUE(HasArg(arg_set_id,
                     storage_->InternString("legacy_event.use_async_tts"),
                     Variadic::Boolean(true)));
  EXPECT_TRUE(HasArg(arg_set_id,
                     storage_->InternString("legacy_event.global_id"),
                     Variadic::UnsignedInteger(99u)));
  EXPECT_TRUE(HasArg(arg_set_id,
                     storage_->InternString("legacy_event.id_scope"),
                     Variadic::String(scope_1)));
  EXPECT_TRUE(HasArg(arg_set_id, debug_an_1, Variadic::UnsignedInteger(10u)));
}

TEST_F(ProtoTraceParserTest, TrackEventLegacyTimestampsWithClockSnapshot) {
  clock_->AddSnapshot(
      {{ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_BOOTTIME), 0},
       {ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_MONOTONIC), 1000000}});

  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(1000);  // MONOTONIC.
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->set_timestamp_delta_us(10);  // absolute: 1010 (mon), 10 (boot).
    event->add_category_iids(1);
    event->set_type(protos::pbzero::TrackEvent::TYPE_SLICE_BEGIN);
    auto* legacy_event = event->set_legacy_event();
    legacy_event->set_name_iid(1);
  }

  Tokenize();

  EXPECT_CALL(*process_, UpdateThread(16, 15)).WillRepeatedly(Return(1u));

  tables::ThreadTable::Row row(16);
  row.upid = 1u;
  storage_->mutable_thread_table()->Insert(row);

  constexpr TrackId track{0u};

  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(storage_->slice_table().row_count(), 1u);
  auto rr_0 = storage_->slice_table()[SliceId(0u)];
  EXPECT_EQ(rr_0.ts(), 10000);
  EXPECT_EQ(rr_0.track_id(), track);
}

TEST_F(ProtoTraceParserTest, ParseEventWithClockIdButWithoutClockSnapshot) {
  {
    auto* packet = trace_->add_packet();
    packet->set_timestamp(1000);
    packet->set_timestamp_clock_id(3);
    packet->set_trusted_packet_sequence_id(1);
    auto* bundle = packet->set_chrome_events();
    auto* metadata = bundle->add_metadata();
    metadata->set_name("test");
    metadata->set_int_value(23);
  }

  base::Status status = Tokenize();
  EXPECT_TRUE(status.ok());
  context_.sorter->ExtractEventsForced();

  // Metadata should have created a raw event.
  const auto& raw_table = storage_->chrome_raw_table();
  EXPECT_EQ(raw_table.row_count(), 1u);
}

TEST_F(ProtoTraceParserTest, ParseEventWithClockIdButDelayedClockSnapshot) {
  {
    auto* packet = trace_->add_packet();
    packet->set_timestamp(1010);
    packet->set_timestamp_clock_id(3);
    packet->set_trusted_packet_sequence_id(1);
    auto* event = packet->set_track_event();
    event->add_category_iids(1);
    event->set_type(protos::pbzero::TrackEvent::TYPE_SLICE_BEGIN);
  }

  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(0);
    auto* clock_snapshot = packet->set_clock_snapshot();
    auto* clock_boot = clock_snapshot->add_clocks();
    clock_boot->set_clock_id(protos::pbzero::BUILTIN_CLOCK_BOOTTIME);
    clock_boot->set_timestamp(10000000);
    auto* clock_monotonic = clock_snapshot->add_clocks();
    clock_monotonic->set_clock_id(3);
    clock_monotonic->set_timestamp(1000);
  }

  Tokenize();

  EXPECT_CALL(*process_, UpdateThread(16, 15)).WillRepeatedly(Return(1u));

  tables::ThreadTable::Row row(16);
  row.upid = 1u;
  storage_->mutable_thread_table()->Insert(row);

  constexpr TrackId track{0u};

  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(storage_->slice_table().row_count(), 1u);
  auto rr_0 = storage_->slice_table()[SliceId(0u)];
  EXPECT_EQ(rr_0.ts(), 10000010);
  EXPECT_EQ(rr_0.track_id(), track);
}

TEST_F(ProtoTraceParserTest, ParseChromeMetadataEventIntoRawTable) {
  static const char kStringName[] = "string_name";
  static const char kStringValue[] = "string_value";
  static const char kIntName[] = "int_name";
  static const int kIntValue = 123;

  {
    auto* packet = trace_->add_packet();
    packet->set_timestamp(1000);
    packet->set_timestamp_clock_id(3);
    packet->set_trusted_packet_sequence_id(1);
    auto* bundle = packet->set_chrome_events();
    auto* metadata = bundle->add_metadata();
    metadata->set_name(kStringName);
    metadata->set_string_value(kStringValue);
    metadata = bundle->add_metadata();
    metadata->set_name(kIntName);
    metadata->set_int_value(kIntValue);
  }

  Tokenize();
  context_.sorter->ExtractEventsForced();

  // Verify raw_table and args contents.
  const auto& raw_table = storage_->chrome_raw_table();
  EXPECT_EQ(raw_table.row_count(), 1u);
  EXPECT_EQ(raw_table[0].name(),
            storage_->InternString("chrome_event.metadata"));

  uint32_t arg_set_id = raw_table[0].arg_set_id();
  EXPECT_TRUE(HasArg(arg_set_id, storage_->InternString(kStringName),
                     Variadic::String(storage_->InternString(kStringValue))));
  EXPECT_TRUE(HasArg(arg_set_id, storage_->InternString(kIntName),
                     Variadic::Integer(kIntValue)));
}

TEST_F(ProtoTraceParserTest, ParseChromeLegacyFtraceIntoRawTable) {
  static const char kDataPart0[] = "aaa";
  static const char kDataPart1[] = "bbb";
  static const char kFullData[] = "aaabbb";

  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* bundle = packet->set_chrome_events();
    bundle->add_legacy_ftrace_output(kDataPart0);
    bundle->add_legacy_ftrace_output(kDataPart1);
  }

  Tokenize();

  context_.sorter->ExtractEventsForced();

  // Verify raw_table and args contents.
  const auto& raw_table = storage_->chrome_raw_table();
  EXPECT_EQ(raw_table.row_count(), 1u);
  EXPECT_EQ(raw_table[0].name(),
            storage_->InternString("chrome_event.legacy_system_trace"));

  EXPECT_EQ(storage_->arg_table().row_count(), 1u);
  uint32_t arg_set_id = raw_table[0].arg_set_id();
  EXPECT_TRUE(HasArg(arg_set_id, storage_->InternString("data"),
                     Variadic::String(storage_->InternString(kFullData))));
}

TEST_F(ProtoTraceParserTest, ParseChromeLegacyJsonIntoRawTable) {
  static const char kUserTraceEvent[] = "{\"user\":1}";

  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* bundle = packet->set_chrome_events();
    auto* user_trace = bundle->add_legacy_json_trace();
    user_trace->set_type(protos::pbzero::ChromeLegacyJsonTrace::USER_TRACE);
    user_trace->set_data(kUserTraceEvent);
  }

  Tokenize();

  context_.sorter->ExtractEventsForced();

  // Verify raw_table and args contents.
  const auto& raw_table = storage_->chrome_raw_table();
  EXPECT_EQ(raw_table.row_count(), 1u);
  EXPECT_EQ(raw_table[0].name(),
            storage_->InternString("chrome_event.legacy_user_trace"));

  uint32_t arg_set_id = raw_table[0].arg_set_id();
  EXPECT_EQ(storage_->arg_table().row_count(), 1u);
  EXPECT_TRUE(
      HasArg(arg_set_id, storage_->InternString("data"),
             Variadic::String(storage_->InternString(kUserTraceEvent))));
}

TEST_F(ProtoTraceParserTest, LoadChromeBenchmarkMetadata) {
  static const char kName[] = "name";
  static const char kTag1[] = "tag1";
  static const char kTag2[] = "tag2";

  auto* metadata = trace_->add_packet()->set_chrome_benchmark_metadata();
  metadata->set_benchmark_name(kName);
  metadata->add_story_tags(kTag1);
  metadata->add_story_tags(kTag2);

  Tokenize();

  base::StringView benchmark = metadata::kNames[metadata::benchmark_name];
  base::StringView tags = metadata::kNames[metadata::benchmark_story_tags];

  context_.sorter->ExtractEventsForced();

  std::vector<std::pair<base::StringView, base::StringView>> meta_entries;
  for (auto it = storage_->metadata_table().IterateRows(); it; ++it) {
    base::StringView name = storage_->GetString(it.name());
    if (name == metadata::kNames[metadata::trace_time_clock_id])
      continue;
    meta_entries.emplace_back(name, storage_->GetString(*it.str_value()));
  }
  EXPECT_THAT(meta_entries,
              UnorderedElementsAreArray({make_pair(benchmark, kName),
                                         std::make_pair(tags, kTag1),
                                         std::make_pair(tags, kTag2)}));
}

TEST_F(ProtoTraceParserTest, LoadChromeMetadata) {
  auto* track_event = trace_->add_packet()->set_chrome_events();
  {
    auto* metadata = track_event->add_metadata();
    metadata->set_name("str_name");
    metadata->set_string_value("foostr");
  }

  {
    auto* metadata = track_event->add_metadata();
    metadata->set_name("int_name");
    metadata->set_int_value(42);
  }

  {
    auto* metadata = track_event->add_metadata();
    metadata->set_name("bool_name");
    metadata->set_bool_value(true);
  }

  {
    auto* metadata = track_event->add_metadata();
    metadata->set_name("json_name");
    metadata->set_json_value("{key: value}");
  }

  Tokenize();
  context_.sorter->ExtractEventsForced();

  const auto& metadata = storage_->metadata_table();

  EXPECT_STREQ(storage_->GetString(metadata[0].name()).c_str(), "cr-str_name");
  EXPECT_STREQ(storage_->GetString(*metadata[0].str_value()).c_str(), "foostr");

  EXPECT_STREQ(storage_->GetString(metadata[1].name()).c_str(), "cr-int_name");
  EXPECT_EQ(metadata[1].int_value(), 42);

  EXPECT_STREQ(storage_->GetString(metadata[2].name()).c_str(), "cr-bool_name");
  EXPECT_EQ(metadata[2].int_value(), 1);

  EXPECT_STREQ(storage_->GetString(metadata[3].name()).c_str(), "cr-json_name");
  EXPECT_STREQ(storage_->GetString(*metadata[3].str_value()).c_str(),
               "{key: value}");
}

TEST_F(ProtoTraceParserTest, AndroidPackagesList) {
  auto* packet = trace_->add_packet();
  auto* pkg_list = packet->set_packages_list();

  pkg_list->set_read_error(false);
  pkg_list->set_parse_error(true);
  {
    auto* pkg = pkg_list->add_packages();
    pkg->set_name("com.test.app");
    pkg->set_uid(1000);
    pkg->set_debuggable(false);
    pkg->set_profileable_from_shell(true);
    pkg->set_profileable(true);
    pkg->set_version_code(42);
  }
  {
    auto* pkg = pkg_list->add_packages();
    pkg->set_name("com.test.app2");
    pkg->set_uid(1001);
    pkg->set_debuggable(false);
    pkg->set_profileable_from_shell(false);
    pkg->set_profileable(false);
    pkg->set_version_code(43);
  }
  {
    auto* pkg = pkg_list->add_packages();
    pkg->set_name("com.test.app3");
    pkg->set_uid(1002);
  }

  Tokenize();
  context_.sorter->ExtractEventsForced();

  // Packet-level errors reflected in stats storage.
  EXPECT_FALSE(
      context_.stats_tracker->GetStats(stats::packages_list_has_read_errors));
  EXPECT_TRUE(
      context_.stats_tracker->GetStats(stats::packages_list_has_parse_errors));

  // Expect two metadata rows, each with an int_value of a separate arg set id.
  // The relevant arg sets have the info about the packages. To simplify test
  // structure, make an assumption that metadata storage is filled in in the
  // FIFO order of seen packages.
  const auto& package_list = context_.storage->package_list_table();
  ASSERT_EQ(package_list.row_count(), 3u);

  EXPECT_STREQ(storage_->GetString(package_list[0].package_name()).c_str(),
               "com.test.app");
  EXPECT_EQ(package_list[0].uid(), 1000u);
  EXPECT_EQ(package_list[0].debuggable(), false);
  EXPECT_EQ(package_list[0].profileable_from_shell(), true);
  EXPECT_EQ(package_list[0].profileable(), true);
  EXPECT_EQ(package_list[0].version_code(), 42);

  EXPECT_STREQ(storage_->GetString(package_list[1].package_name()).c_str(),
               "com.test.app2");
  EXPECT_EQ(package_list[1].uid(), 1001u);
  EXPECT_EQ(package_list[1].debuggable(), false);
  EXPECT_EQ(package_list[1].profileable_from_shell(), false);
  EXPECT_EQ(package_list[1].profileable(), false);
  EXPECT_EQ(package_list[1].version_code(), 43);

  EXPECT_STREQ(storage_->GetString(package_list[2].package_name()).c_str(),
               "com.test.app3");
  EXPECT_FALSE(package_list[2].version_code().has_value());
}

TEST_F(ProtoTraceParserTest, AndroidPackagesListDuplicate) {
  auto* packet = trace_->add_packet();
  auto* pkg_list = packet->set_packages_list();

  pkg_list->set_read_error(false);
  pkg_list->set_parse_error(true);
  {
    auto* pkg = pkg_list->add_packages();
    pkg->set_name("com.test.app");
    pkg->set_uid(1000);
    pkg->set_debuggable(false);
    pkg->set_profileable_from_shell(true);
    pkg->set_profileable(true);
    pkg->set_version_code(42);
  }
  {
    auto* pkg = pkg_list->add_packages();
    pkg->set_name("com.test.app");
    pkg->set_uid(1000);
    pkg->set_debuggable(false);
    pkg->set_profileable_from_shell(true);
    pkg->set_profileable(true);
    pkg->set_version_code(42);
  }

  Tokenize();
  context_.sorter->ExtractEventsForced();

  // Packet-level errors reflected in stats storage.
  EXPECT_FALSE(
      context_.stats_tracker->GetStats(stats::packages_list_has_read_errors));
  EXPECT_TRUE(
      context_.stats_tracker->GetStats(stats::packages_list_has_parse_errors));

  // Expect two metadata rows, each with an int_value of a separate arg set id.
  // The relevant arg sets have the info about the packages. To simplify test
  // structure, make an assumption that metadata storage is filled in in the
  // FIFO order of seen packages.
  const auto& package_list = context_.storage->package_list_table();
  ASSERT_EQ(package_list.row_count(), 1u);

  EXPECT_STREQ(storage_->GetString(package_list[0].package_name()).c_str(),
               "com.test.app");
  EXPECT_EQ(package_list[0].uid(), 1000u);
  EXPECT_EQ(package_list[0].debuggable(), false);
  EXPECT_EQ(package_list[0].profileable_from_shell(), true);
  EXPECT_EQ(package_list[0].profileable(), true);
  EXPECT_EQ(package_list[0].version_code(), 42);
}

TEST_F(ProtoTraceParserTest, ParseCPUProfileSamplesIntoTable) {
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);

    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(1);
    thread_desc->set_reference_thread_time_us(2);

    auto* interned_data = packet->set_interned_data();

    auto* mapping = interned_data->add_mappings();
    mapping->set_iid(1);
    mapping->set_build_id(1);

    auto* build_id = interned_data->add_build_ids();
    build_id->set_iid(1);
    build_id->set_str("3BBCFBD372448A727265C3E7C4D954F91");

    auto* frame = interned_data->add_frames();
    frame->set_iid(1);
    frame->set_rel_pc(0x42);
    frame->set_mapping_id(1);

    auto* frame2 = interned_data->add_frames();
    frame2->set_iid(2);
    frame2->set_rel_pc(0x4242);
    frame2->set_mapping_id(1);

    auto* callstack = interned_data->add_callstacks();
    callstack->set_iid(1);
    callstack->add_frame_ids(1);

    auto* callstack2 = interned_data->add_callstacks();
    callstack2->set_iid(42);
    callstack2->add_frame_ids(2);
  }

  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);

    auto* samples = packet->set_streaming_profile_packet();
    samples->add_callstack_iid(42);
    samples->add_timestamp_delta_us(10);

    samples->add_callstack_iid(1);
    samples->add_timestamp_delta_us(15);
    samples->set_process_priority(20);
  }

  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    auto* samples = packet->set_streaming_profile_packet();

    samples->add_callstack_iid(42);
    samples->add_timestamp_delta_us(42);
    samples->set_process_priority(30);
  }

  EXPECT_CALL(*process_, UpdateThread(16, 15)).WillRepeatedly(Return(1u));

  Tokenize();
  context_.sorter->ExtractEventsForced();

  // Verify the profiler samples.
  const auto& samples = storage_->profiler_sample_table();
  EXPECT_EQ(samples.row_count(), 3u);

  const auto& task_contexts = storage_->profiler_task_context_table();
  EXPECT_EQ(samples[0].ts(), 11000);
  EXPECT_EQ(samples[0].callsite_id(), CallsiteId{0});
  EXPECT_EQ(task_contexts[*samples[0].task_context_id()].utid(), 1u);

  EXPECT_EQ(samples[1].ts(), 26000);
  EXPECT_EQ(samples[1].callsite_id(), CallsiteId{1});
  EXPECT_EQ(task_contexts[*samples[1].task_context_id()].utid(), 1u);

  EXPECT_EQ(samples[2].ts(), 68000);
  EXPECT_EQ(samples[2].callsite_id(), CallsiteId{0});
  EXPECT_EQ(task_contexts[*samples[2].task_context_id()].utid(), 1u);

  // Process priorities land in the chrome extras table, keyed by sample.
  const auto& extras = storage_->chrome_stack_sample_extras_table();
  EXPECT_EQ(extras.row_count(), 3u);
  EXPECT_EQ(extras[0].profiler_sample_id(), samples[0].id());
  EXPECT_EQ(extras[0].process_priority(), 20);
  EXPECT_EQ(extras[1].profiler_sample_id(), samples[1].id());
  EXPECT_EQ(extras[1].process_priority(), 20);
  EXPECT_EQ(extras[2].profiler_sample_id(), samples[2].id());
  EXPECT_EQ(extras[2].process_priority(), 30);

  // Breakpad build_ids should not be modified/mangled.
  ASSERT_STREQ(
      context_.storage
          ->GetString(storage_->stack_profile_mapping_table()[0].build_id())
          .c_str(),
      "3BBCFBD372448A727265C3E7C4D954F91");
}

TEST_F(ProtoTraceParserTest, CPUProfileSamplesTimestampsAreClockMonotonic) {
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(0);

    // 1000 us monotonic == 10000 us boottime.
    auto* clock_snapshot = packet->set_clock_snapshot();
    auto* clock_boot = clock_snapshot->add_clocks();
    clock_boot->set_clock_id(protos::pbzero::BUILTIN_CLOCK_BOOTTIME);
    clock_boot->set_timestamp(10000000);
    auto* clock_monotonic = clock_snapshot->add_clocks();
    clock_monotonic->set_clock_id(protos::pbzero::BUILTIN_CLOCK_MONOTONIC);
    clock_monotonic->set_timestamp(1000000);
  }

  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);

    auto* thread_desc = packet->set_thread_descriptor();
    thread_desc->set_pid(15);
    thread_desc->set_tid(16);
    thread_desc->set_reference_timestamp_us(1000);
    thread_desc->set_reference_thread_time_us(2000);

    auto* interned_data = packet->set_interned_data();

    auto* mapping = interned_data->add_mappings();
    mapping->set_iid(1);
    mapping->set_build_id(1);

    auto* build_id = interned_data->add_build_ids();
    build_id->set_iid(1);
    build_id->set_str("3BBCFBD372448A727265C3E7C4D954F91");

    auto* frame = interned_data->add_frames();
    frame->set_iid(1);
    frame->set_rel_pc(0x42);
    frame->set_mapping_id(1);

    auto* callstack = interned_data->add_callstacks();
    callstack->set_iid(1);
    callstack->add_frame_ids(1);
  }

  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);

    auto* samples = packet->set_streaming_profile_packet();
    samples->add_callstack_iid(1);
    samples->add_timestamp_delta_us(15);
  }

  EXPECT_CALL(*process_, UpdateThread(16, 15)).WillRepeatedly(Return(1u));

  Tokenize();
  context_.sorter->ExtractEventsForced();

  const auto& samples = storage_->profiler_sample_table();
  EXPECT_EQ(samples.row_count(), 1u);

  // Should have been translated to boottime, i.e. 10015 us absolute.
  EXPECT_EQ(samples[0].ts(), 10015000);
  EXPECT_EQ(samples[0].callsite_id(), CallsiteId{0});
  auto task_context =
      storage_->profiler_task_context_table()[*samples[0].task_context_id()];
  EXPECT_EQ(task_context.utid(), 1u);
}

TEST_F(ProtoTraceParserTest, ConfigUuid) {
  auto* config = trace_->add_packet()->set_trace_config();
  config->set_trace_uuid_lsb(1);
  config->set_trace_uuid_msb(2);

  ASSERT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();

  SqlValue value =
      context_.metadata_tracker->GetMetadata(metadata::trace_uuid).value();
  EXPECT_STREQ(value.string_value, "00000000-0000-0002-0000-000000000001");
  ASSERT_TRUE(context_.uuid_state->uuid_found_in_trace);
}

TEST_F(ProtoTraceParserTest, PacketUuid) {
  auto* uuid = trace_->add_packet()->set_trace_uuid();
  uuid->set_lsb(1);
  uuid->set_msb(2);

  ASSERT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();

  SqlValue value =
      context_.metadata_tracker->GetMetadata(metadata::trace_uuid).value();
  EXPECT_STREQ(value.string_value, "00000000-0000-0002-0000-000000000001");
  ASSERT_TRUE(context_.uuid_state->uuid_found_in_trace);
}

// If both the TraceConfig and TracePacket.trace_uuid are present, the latter
// is considered the source of truth.
TEST_F(ProtoTraceParserTest, PacketAndConfigUuid) {
  auto* uuid = trace_->add_packet()->set_trace_uuid();
  uuid->set_lsb(1);
  uuid->set_msb(2);

  auto* config = trace_->add_packet()->set_trace_config();
  config->set_trace_uuid_lsb(42);
  config->set_trace_uuid_msb(42);

  ASSERT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();

  SqlValue value =
      context_.metadata_tracker->GetMetadata(metadata::trace_uuid).value();
  EXPECT_STREQ(value.string_value, "00000000-0000-0002-0000-000000000001");
  ASSERT_TRUE(context_.uuid_state->uuid_found_in_trace);
}

TEST_F(ProtoTraceParserTest, ConfigPbtxt) {
  auto* config = trace_->add_packet()->set_trace_config();
  config->add_buffers()->set_size_kb(42);

  ASSERT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();

  SqlValue value =
      context_.metadata_tracker->GetMetadata(metadata::trace_config_pbtxt)
          .value();
  EXPECT_THAT(value.string_value, HasSubstr("size_kb: 42"));
}

TEST_F(ProtoTraceParserTest, RecoveredTraceInfoWithReason) {
  auto* packet = trace_->add_packet();
  auto* info = packet->set_recovered_trace_info();
  info->set_reason(
      protos::pbzero::RecoveredTraceInfo::REASON_UNEXPECTED_REBOOT);

  ASSERT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();

  SqlValue reason =
      context_.metadata_tracker->GetMetadata(metadata::trace_recovery_reason)
          .value();
  EXPECT_STREQ(reason.string_value, "REASON_UNEXPECTED_REBOOT");
}

TEST_F(ProtoTraceParserTest,
       RecoveredTraceInfoOmittedReasonDefaultsToUnspecified) {
  trace_->add_packet()->set_recovered_trace_info();

  ASSERT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();

  SqlValue reason =
      context_.metadata_tracker->GetMetadata(metadata::trace_recovery_reason)
          .value();
  EXPECT_STREQ(reason.string_value, "REASON_UNSPECIFIED");
}

TEST_F(ProtoTraceParserTest, RecoveredTraceInfoNotPresentIsNull) {
  {
    auto* packet = trace_->add_packet();
    packet->set_timestamp(1000);
  }
  ASSERT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();

  auto reason =
      context_.metadata_tracker->GetMetadata(metadata::trace_recovery_reason);
  EXPECT_FALSE(reason.has_value());
}

TEST_F(ProtoTraceParserTest, PerfEventWithMultipleCounter) {
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_incremental_state_cleared(true);
    packet->set_timestamp(3000);
    auto* perf_sample_default =
        packet->set_trace_packet_defaults()->set_perf_sample_defaults();

    // leader description:
    auto* timebase = perf_sample_default->set_timebase();
    timebase->set_name("leader");
    timebase->set_counter(
        protos::pbzero::PerfEvents::Counter::SW_CONTEXT_SWITCHES);
    timebase->set_frequency(1000);

    // followers description:
    auto* follower = perf_sample_default->add_followers();
    follower->set_counter(protos::pbzero::PerfEvents::Counter::HW_CPU_CYCLES);
    follower->set_name("cycle-follower");

    follower = perf_sample_default->add_followers();
    follower->set_counter(protos::pbzero::PerfEvents::Counter::HW_CACHE_MISSES);
    follower->set_name("cache-follower");
  }
  {
    auto* packet = trace_->add_packet();
    packet->set_trusted_packet_sequence_id(1);
    packet->set_timestamp(3000);
    auto* perf_sample = packet->set_perf_sample();
    perf_sample->set_cpu(0);
    perf_sample->set_pid(1);
    perf_sample->set_tid(42);
    perf_sample->set_cpu_mode(
        ::perfetto::protos::pbzero::Profiling_CpuMode::MODE_USER);
    perf_sample->set_timebase_count(512);
    perf_sample->add_follower_counts(1024);
    perf_sample->add_follower_counts(2048);
  }

  EXPECT_CALL(*event_, PushCounter(3000, testing::DoubleEq(512), TrackId{0u}));
  EXPECT_CALL(*event_, PushCounter(3000, testing::DoubleEq(1024), TrackId{1u}));
  EXPECT_CALL(*event_, PushCounter(3000, testing::DoubleEq(2048), TrackId{2u}));

  Tokenize();
  context_.sorter->ExtractEventsForced();

  const auto& tracks = storage_->track_table();
  EXPECT_EQ(tracks.row_count(), 3u);

  EXPECT_EQ(tracks[0].name(), storage_->InternString("leader"));
  EXPECT_EQ(tracks[1].name(), storage_->InternString("cycle-follower"));
  EXPECT_EQ(tracks[2].name(), storage_->InternString("cache-follower"));

  Variadic cpu = Variadic::Null();
  ArgExtractor args_cursor(context_.storage->arg_table());
  auto get_cpu = [&, this](uint32_t i) {
    auto dim_set_id = tracks[i].dimension_arg_set_id();
    ASSERT_TRUE(dim_set_id.has_value());
    uint32_t row = args_cursor.Get(*dim_set_id, "cpu");
    ASSERT_NE(row, std::numeric_limits<uint32_t>::max());
    cpu = GetArgValue(*context_.storage, args_cursor.cursor());
  };
  get_cpu(0);
  EXPECT_EQ(cpu.int_value, 0u);
  get_cpu(1);
  EXPECT_EQ(cpu.int_value, 0u);
  get_cpu(2);
  EXPECT_EQ(cpu.int_value, 0u);
}

TEST_F(ProtoTraceParserTest, TraceAttributes) {
  auto container = trace_->add_packet()->set_trace_attributes();
  auto* attribute = container->add_attribute();
  attribute->set_key("string_key");
  attribute->set_string_value("string_value");
  attribute = container->add_attribute();
  attribute->set_key("int_key");
  attribute->set_long_value(42);
  attribute = container->add_attribute();
  ASSERT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();
  const auto& metadata_table = context_.storage->metadata_table();
  EXPECT_EQ(metadata_table.row_count(), 2u);
  EXPECT_STREQ(context_.storage->GetString(metadata_table[0].name()).c_str(),
               "trace_attribute.string_key");
  EXPECT_STREQ(context_.storage->GetString(metadata_table[1].name()).c_str(),
               "trace_attribute.int_key");
}

TEST_F(ProtoTraceParserTest, TraceAttributesLastValueWins) {
  auto* container = trace_->add_packet()->set_trace_attributes();
  auto* attribute = container->add_attribute();
  attribute->set_key("key");
  attribute->set_string_value("old_value");
  container = trace_->add_packet()->set_trace_attributes();
  attribute = container->add_attribute();
  attribute->set_key("key");
  attribute->set_long_value(42);
  ASSERT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();
  const auto& metadata_table = context_.storage->metadata_table();
  EXPECT_EQ(metadata_table.row_count(), 1u);
  EXPECT_STREQ(context_.storage->GetString(metadata_table[0].name()).c_str(),
               "trace_attribute.key");
  EXPECT_FALSE(metadata_table[0].str_value().has_value());
  EXPECT_EQ(metadata_table[0].int_value(), 42);
}

TEST_F(ProtoTraceParserTest, EmptyCpuInfo) {
  trace_->add_packet()->set_cpu_info();
  ASSERT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();
  EXPECT_EQ(context_.stats_tracker->GetStats(stats::cpu_info_empty), 1);
}

TEST_F(ProtoTraceParserTest, NonEmptyCpuInfo) {
  auto* cpu_info = trace_->add_packet()->set_cpu_info();
  auto* cpu = cpu_info->add_cpus();
  cpu->set_processor("ARMv8 Processor rev 0 (v8l)");
  cpu->set_capacity(1024);
  cpu->add_frequencies(1800000);

  ASSERT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();

  EXPECT_EQ(context_.stats_tracker->GetStats(stats::cpu_info_empty), 0);
  const auto& cpu_table = context_.storage->cpu_table();
  EXPECT_STREQ(context_.storage->GetString(cpu_table[0].processor()).c_str(),
               "ARMv8 Processor rev 0 (v8l)");
  EXPECT_EQ(cpu_table[0].capacity(), 1024u);
}

TEST_F(ProtoTraceParserTest, CpuInfoUniformCapacityFallsBackToFrequencies) {
  auto* cpu_info = trace_->add_packet()->set_cpu_info();
  auto* ecore = cpu_info->add_cpus();
  ecore->set_processor("12th Gen Intel(R) Core(TM) i5-1235U");
  ecore->set_capacity(1024);
  ecore->add_frequencies(3300000);
  auto* pcore = cpu_info->add_cpus();
  pcore->set_processor("12th Gen Intel(R) Core(TM) i5-1235U");
  pcore->set_capacity(1024);
  pcore->add_frequencies(4400000);

  ASSERT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();

  const auto& cpu_table = context_.storage->cpu_table();
  ASSERT_GE(cpu_table.row_count(), 2u);
  EXPECT_EQ(cpu_table[0].capacity(), 1024u);
  EXPECT_EQ(cpu_table[1].capacity(), 1024u);
  EXPECT_EQ(cpu_table[0].cluster_id(), 0u);
  EXPECT_EQ(cpu_table[1].cluster_id(), 1u);
}

TEST_F(ProtoTraceParserTest, SystemInfoDeviceTreeCompatible) {
  auto* packet = trace_->add_packet();
  packet->set_trusted_packet_sequence_id(1);
  packet->set_timestamp(1000);
  auto* sys_info = packet->set_system_info();
  sys_info->add_device_tree_compatibles("google,gs101-oriole");
  sys_info->add_device_tree_compatibles("google,gs101");

  ASSERT_TRUE(Tokenize().ok());
  context_.sorter->ExtractEventsForced();

  const auto& metadata_table = context_.storage->metadata_table();
  std::vector<std::string> compatibles;
  StringId key_id = context_.storage->InternString("device_tree_compatible");
  for (uint32_t i = 0; i < metadata_table.row_count(); ++i) {
    if (metadata_table[i].name() == key_id) {
      compatibles.push_back(
          context_.storage->GetString(*metadata_table[i].str_value()).c_str());
    }
  }
  EXPECT_THAT(compatibles,
              testing::ElementsAre("google,gs101-oriole", "google,gs101"));
}

}  // namespace
}  // namespace perfetto::trace_processor
