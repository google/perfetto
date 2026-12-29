/*
 * Copyright (C) 2023 The Android Open Source Project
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

#include "src/trace_processor/importers/perf/record_parser.h"

#include <cinttypes>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/public/compiler.h"
#include "perfetto/trace_processor/ref_counted.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/cpu_tracker.h"
#include "src/trace_processor/importers/common/import_logs_tracker.h"
#include "src/trace_processor/importers/common/mapping_tracker.h"
#include "src/trace_processor/importers/common/process_tracker.h"
#include "src/trace_processor/importers/common/profiler_sample_tracker.h"
#include "src/trace_processor/importers/common/sched_event_tracker.h"
#include "src/trace_processor/importers/common/stack_profile_tracker.h"
#include "src/trace_processor/importers/common/stats_tracker.h"
#include "src/trace_processor/importers/common/thread_state_tracker.h"
#include "src/trace_processor/importers/common/virtual_memory_mapping.h"
#include "src/trace_processor/importers/perf/itrace_start_record.h"
#include "src/trace_processor/importers/perf/mmap_record.h"
#include "src/trace_processor/importers/perf/perf_counter.h"
#include "src/trace_processor/importers/perf/perf_event.h"
#include "src/trace_processor/importers/perf/perf_event_attr.h"
#include "src/trace_processor/importers/perf/perf_tracker.h"
#include "src/trace_processor/importers/perf/reader.h"
#include "src/trace_processor/importers/perf/record.h"
#include "src/trace_processor/importers/perf/sample.h"
#include "src/trace_processor/importers/perf/sample_id.h"
#include "src/trace_processor/importers/proto/profile_packet_utils.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/metadata_tables_py.h"
#include "src/trace_processor/tables/profiler_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/types/variadic.h"

#include "protos/perfetto/trace/profiling/profile_packet.pbzero.h"

namespace perfetto::trace_processor::perf_importer {
namespace {

bool IsInKernel(protos::pbzero::Profiling::CpuMode cpu_mode) {
  switch (cpu_mode) {
    case protos::pbzero::Profiling::MODE_GUEST_KERNEL:
    case protos::pbzero::Profiling::MODE_KERNEL:
      return true;
    case protos::pbzero::Profiling::MODE_USER:
    case protos::pbzero::Profiling::MODE_HYPERVISOR:
    case protos::pbzero::Profiling::MODE_GUEST_USER:
    case protos::pbzero::Profiling::MODE_UNKNOWN:
      return false;
  }
  PERFETTO_FATAL("For GCC.");
}

}  // namespace

using FramesTable = tables::StackProfileFrameTable;
using CallsitesTable = tables::StackProfileCallsiteTable;

RecordParser::RecordParser(TraceProcessorContext* context,
                           PerfTracker* perf_tracker)
    : context_(context),
      perf_tracker_(perf_tracker),
      mapping_tracker_(context->mapping_tracker.get()),
      linux_perf_source_id_(context->storage->InternString("linux.perf")),
      running_string_id_(context->storage->InternString("Running")),
      runnable_preempted_string_id_(context->storage->InternString("R+")),
      sleeping_string_id_(context->storage->InternString("S")) {}

RecordParser::~RecordParser() = default;

void RecordParser::Parse(int64_t ts, Record record) {
  const uint32_t type = record.header.type;
  if (base::Status status = ParseRecord(ts, std::move(record)); !status.ok()) {
    context_->import_logs_tracker->RecordParserLog(
        stats::perf_record_skipped, ts,
        [this, type, &status](ArgsInserter& inserter) {
          inserter.AddArg(context_->storage->InternString("record_type"),
                          Variadic::UnsignedInteger(type));
          inserter.AddArg(context_->storage->InternString("error"),
                          Variadic::String(context_->storage->InternString(
                              status.c_message())));
        });
  }
}

base::Status RecordParser::ParseRecord(int64_t ts, Record record) {
  switch (record.header.type) {
    case PERF_RECORD_COMM:
      return ParseComm(std::move(record));

    case PERF_RECORD_FORK:
      return ParseFork(ts, std::move(record));

    case PERF_RECORD_EXIT:
      return ParseExit(ts, std::move(record));

    case PERF_RECORD_SAMPLE:
      return ParseSample(ts, std::move(record));

    case PERF_RECORD_MMAP:
      return ParseMmap(ts, std::move(record));

    case PERF_RECORD_MMAP2:
      return ParseMmap2(ts, std::move(record));

    case PERF_RECORD_ITRACE_START:
      return ParseItraceStart(std::move(record));

    case PERF_RECORD_SWITCH:
    case PERF_RECORD_SWITCH_CPU_WIDE:
      return ParseSwitch(ts, std::move(record));

    case PERF_RECORD_LOST:
      return ParseLost(std::move(record));

    case PERF_RECORD_LOST_SAMPLES:
      return ParseLostSamples(std::move(record));

    case PERF_RECORD_AUX:
    case PERF_RECORD_AUXTRACE:
    case PERF_RECORD_AUXTRACE_INFO:
    default:
      // Unknown and tokenization-only record types are dealt with at
      // tokenization time.
      PERFETTO_FATAL("Unexpected record type at parsing time: %" PRIu32,
                     record.header.type);
  }
}

base::Status RecordParser::ParseSwitch(int64_t ts, Record record) {
  const bool cpu_wide = record.header.type == PERF_RECORD_SWITCH_CPU_WIDE;
  if (cpu_wide) {
    // The pid and tid of the task switched to (for a switch out) or from (for
    // a switch in). The sample_id of the record identifies the other task, so
    // the pair of records for each switch already covers both tasks.
    Reader reader(record.payload.copy(), record.session->byte_order());
    uint32_t next_prev_pid;
    uint32_t next_prev_tid;
    if (!reader.Read(next_prev_pid) || !reader.Read(next_prev_tid)) {
      return base::ErrStatus("Failed to parse PERF_RECORD_SWITCH_CPU_WIDE");
    }
  }

  SampleId sample_id;
  RETURN_IF_ERROR(sample_id.ParseFromRecord(record));
  if (!sample_id.time() || !sample_id.tid() || !sample_id.pid()) {
    return base::ErrStatus(
        "PERF_RECORD_SWITCH without time or tid: record with sample_id_all "
        "and PERF_SAMPLE_TID | PERF_SAMPLE_TIME");
  }
  const uint32_t tid = *sample_id.tid();
  const std::optional<uint32_t> cpu = sample_id.cpu();
  const bool out = record.header.misc & PERF_RECORD_MISC_SWITCH_OUT;
  const bool preempted =
      out && (record.header.misc & PERF_RECORD_MISC_SWITCH_OUT_PREEMPT);

  UniqueTid utid =
      context_->process_tracker->UpdateThread(tid, *sample_id.pid());
  // A task switched out without being preempted is no longer runnable, but
  // the record doesn't say in which state. It is shown as S, the common case,
  // even though it may be e.g. D (uninterruptible sleep) or exiting.
  StringId state = !out        ? running_string_id_
                   : preempted ? runnable_preempted_string_id_
                               : sleeping_string_id_;

  // Idle (tid 0) runs on every cpu at once, so it has no single state.
  if (tid != 0) {
    ThreadStateTracker::GetOrCreate(context_)->PushThreadState(
        ts, utid, state,
        !out && cpu ? std::optional<uint16_t>(static_cast<uint16_t>(*cpu))
                    : std::nullopt);
  }

  // Only cpu-wide records cover every task on a cpu, so only they describe
  // what each cpu ran.
  if (!cpu_wide || !cpu) {
    return base::OkStatus();
  }
  if (*cpu >= CpuTracker::kMaxCpusPerMachine) {
    return base::ErrStatus("PERF_RECORD_SWITCH_CPU_WIDE with invalid cpu %u",
                           *cpu);
  }
  if (*cpu >= pending_cpu_slices_.size()) {
    pending_cpu_slices_.resize(*cpu + 1);
  }
  std::optional<PendingCpuSlice>& pending = pending_cpu_slices_[*cpu];
  if (out) {
    if (pending && pending->utid == utid) {
      context_->sched_event_tracker->ClosePendingSlice(pending->row, ts, state);
      pending.reset();
    }
    return base::OkStatus();
  }
  if (pending) {
    // The switch out of the previous task is missing: end its slice here,
    // with an unknown end state.
    context_->sched_event_tracker->ClosePendingSlice(pending->row, ts,
                                                     kNullStringId);
  }
  // perf switch records don't carry the priority of the task.
  pending = PendingCpuSlice{
      context_->sched_event_tracker->AddStartSlice(*cpu, ts, utid, 0), utid};
  return base::OkStatus();
}

base::Status RecordParser::ParseLost(Record record) {
  Reader reader(record.payload.copy(), record.session->byte_order());
  uint64_t id;
  uint64_t lost;
  if (!reader.Read(id) || !reader.Read(lost)) {
    return base::ErrStatus("Failed to parse PERF_RECORD_LOST");
  }
  context_->stats_tracker->IncrementStats(stats::perf_records_lost,
                                          static_cast<int64_t>(lost));
  return base::OkStatus();
}

base::Status RecordParser::ParseLostSamples(Record record) {
  Reader reader(record.payload.copy(), record.session->byte_order());
  uint64_t lost;
  if (!reader.Read(lost)) {
    return base::ErrStatus("Failed to parse PERF_RECORD_LOST_SAMPLES");
  }
  context_->stats_tracker->IncrementStats(stats::perf_records_lost,
                                          static_cast<int64_t>(lost));
  return base::OkStatus();
}

base::Status RecordParser::ParseSample(int64_t ts, Record record) {
  Sample sample;
  RETURN_IF_ERROR(sample.Parse(ts, record));

  if (!sample.period.has_value() && record.attr != nullptr) {
    sample.period = record.attr->sample_period();
  }

  return InternSample(std::move(sample));
}

Sample::PidTid RecordParser::ResolveOffCpuTask(
    std::pair<uint32_t, uint32_t> ids) const {
  const auto [first, second] = ids;
  // A thread already known to belong to the other id's process settles it.
  auto belongs_to = [this](uint32_t tid, uint32_t pid) {
    std::optional<UniqueTid> utid =
        context_->process_tracker->GetThreadOrNull(tid);
    if (!utid) {
      return false;
    }
    std::optional<UniquePid> upid =
        context_->storage->thread_table()[tables::ThreadTable::Id(*utid)]
            .upid();
    return upid && context_->storage->process_table()
                           [tables::ProcessTable::Id(*upid)]
                               .pid() == pid;
  };
  if (belongs_to(second, first)) {
    return {first, second};
  }
  if (belongs_to(first, second)) {
    return {second, first};
  }
  // Failing that, an id which is a known process and one which isn't.
  auto* process_tracker = context_->process_tracker.get();
  const bool first_is_process =
      process_tracker->GetProcessOrNull(first).has_value();
  const bool second_is_process =
      process_tracker->GetProcessOrNull(second).has_value();
  if (first_is_process != second_is_process) {
    return first_is_process ? Sample::PidTid{first, second}
                            : Sample::PidTid{second, first};
  }
  // Otherwise use the order of the samples perf dumps directly, the only
  // off-cpu samples with a usable timestamp: thread id first.
  context_->stats_tracker->IncrementStats(stats::perf_off_cpu_task_guessed);
  return {second, first};
}

base::Status RecordParser::InternSample(Sample sample) {
  if (!sample.time.has_value()) {
    // We do not really use this TS as this is using the perf clock, but we need
    // it to be present so that we can compute the trace_ts done during
    // tokenization. (Actually at tokenization time we do estimate a trace_ts if
    // no perf ts is present, but for samples we want this to be as accurate as
    // possible)
    return base::ErrStatus(
        "Can not parse samples with no PERF_SAMPLE_TIME field");
  }

  if (!sample.pid_tid.has_value()) {
    return base::ErrStatus(
        "Can not parse samples with no PERF_SAMPLE_TID field");
  }

  if (sample.cpu_mode ==
      protos::pbzero::perfetto_pbzero_enum_Profiling::MODE_UNKNOWN) {
    context_->stats_tracker->IncrementStats(
        stats::perf_samples_cpu_mode_unknown);
  }

  if (sample.off_cpu_task_ids) {
    sample.pid_tid = ResolveOffCpuTask(*sample.off_cpu_task_ids);
  }

  UniqueTid utid = context_->process_tracker->UpdateThread(sample.pid_tid->tid,
                                                           sample.pid_tid->pid);
  const auto upid =
      *context_->storage->thread_table()[tables::ThreadTable::Id(utid)].upid();

  if (sample.callchain.empty() && sample.ip.has_value()) {
    sample.callchain.push_back(Sample::Frame{sample.cpu_mode, *sample.ip});
  }
  std::optional<CallsiteId> callsite_id = InternCallchain(
      upid, sample.callchain, sample.perf_invocation->needs_pc_adjustment());

  // Update counters and create counter set.
  ASSIGN_OR_RETURN(std::vector<CounterId> counter_ids,
                   UpdateCounters(sample, utid));

  tables::ProfilerSampleTable::Row row;
  row.ts = sample.trace_ts;
  row.source = linux_perf_source_id_;
  tables::ProfilerTaskContextTable::Row task_context;
  task_context.utid = utid;
  task_context.upid = upid;
  row.task_context_id =
      context_->profiler_sample_tracker->InternTaskContext(task_context);
  tables::ProfilerExecutionContextTable::Row execution_context;
  if (sample.cpu.has_value()) {
    execution_context.ucpu =
        context_->cpu_tracker->GetOrCreateCpu(*sample.cpu).value;
  }
  if (sample.cpu_mode !=
      protos::pbzero::perfetto_pbzero_enum_Profiling::MODE_UNKNOWN) {
    execution_context.cpu_mode = context_->storage->InternString(
        ProfilePacketUtils::StringifyCpuMode(sample.cpu_mode));
  }
  if (execution_context.ucpu || execution_context.cpu_mode) {
    row.execution_context_id =
        context_->profiler_sample_tracker->InternExecutionContext(
            execution_context);
  }
  row.callsite_id = callsite_id;
  row.session_id = sample.attr->perf_session_id();
  row.counter_set_id =
      context_->profiler_sample_tracker->AddCounterSet(counter_ids);
  context_->profiler_sample_tracker->AddSample(row);

  return base::OkStatus();
}

std::optional<CallsiteId> RecordParser::InternCallchain(
    UniquePid upid,
    const std::vector<Sample::Frame>& callchain,
    bool adjust_pc) {
  if (callchain.empty()) {
    return std::nullopt;
  }

  auto& stack_profile_tracker = *context_->stack_profile_tracker;

  std::optional<CallsiteId> parent;
  uint32_t depth = 0;
  // Note callchain is not empty so this is always valid.
  const auto leaf = --callchain.rend();
  for (auto it = callchain.rbegin(); it != callchain.rend(); ++it) {
    uint64_t ip = it->ip;

    // For non leaf frames the ip stored in the chain is the return address, but
    // what we really need is the address of the call instruction. For that we
    // just need to move the ip one instruction back. Instructions can be of
    // different sizes depending on the CPU arch (ARM, AARCH64, etc..). For
    // symbolization to work we don't really need to point at the first byte of
    // the instruction, any byte of the instruction seems to be enough, so use
    // -1.
    if (ip != 0 && it != leaf && adjust_pc) {
      --ip;
    }

    VirtualMemoryMapping* mapping;
    if (IsInKernel(it->cpu_mode)) {
      mapping = mapping_tracker_->FindKernelMappingForAddress(ip);
    } else {
      mapping = mapping_tracker_->FindUserMappingForAddress(upid, ip);
    }

    if (!mapping) {
      context_->stats_tracker->IncrementStats(stats::perf_dummy_mapping_used);
      // Simpleperf will not create mappings for anonymous executable mappings
      // which are used by JITted code (e.g. V8 JavaScript).
      mapping = GetDummyMapping(upid);
    }

    const FrameId frame_id =
        mapping->InternFrame(mapping->ToRelativePc(ip), "");

    parent = stack_profile_tracker.InternCallsite(parent, frame_id, depth);
    depth++;
  }
  return parent;
}

base::Status RecordParser::ParseComm(Record record) {
  CommRecord comm;
  RETURN_IF_ERROR(comm.Parse(record));
  perf_tracker_->AddCommRecord(comm);
  return base::OkStatus();
}

base::Status RecordParser::ParseFork(int64_t, Record record) {
  ForkRecord fork;
  RETURN_IF_ERROR(fork.Parse(record));
  perf_tracker_->AddForkRecord(fork);
  return base::OkStatus();
}

base::Status RecordParser::ParseExit(int64_t ts, Record record) {
  Reader reader(record.payload.copy(), record.session->byte_order());
  uint32_t pid;
  uint32_t ppid;
  uint32_t tid;
  uint32_t ptid;
  if (!reader.Read(pid) || !reader.Read(ppid) || !reader.Read(tid) ||
      !reader.Read(ptid)) {
    return base::ErrStatus("Failed to parse PERF_RECORD_EXIT");
  }

  context_->process_tracker->UpdateThread(tid, pid);
  context_->process_tracker->EndThread(ts, tid);
  return base::OkStatus();
}

base::Status RecordParser::ParseMmap(int64_t trace_ts, Record record) {
  MmapRecord mmap;
  RETURN_IF_ERROR(mmap.Parse(record));
  perf_tracker_->AddMmapRecord(trace_ts, *record.session, mmap);
  return base::OkStatus();
}

base::Status RecordParser::ParseMmap2(int64_t trace_ts, Record record) {
  Mmap2Record mmap2;
  RETURN_IF_ERROR(mmap2.Parse(record));
  perf_tracker_->AddMmap2Record(trace_ts, *record.session, mmap2);
  return base::OkStatus();
}

base::Status RecordParser::ParseItraceStart(Record record) {
  ItraceStartRecord start;
  RETURN_IF_ERROR(start.Parse(record));
  context_->process_tracker->UpdateThread(start.tid, start.pid);
  return base::OkStatus();
}

base::StatusOr<std::vector<CounterId>> RecordParser::UpdateCounters(
    const Sample& sample,
    UniqueTid utid) {
  if (!sample.read_groups.empty()) {
    return UpdateCountersInReadGroups(sample, utid);
  }

  if (!sample.period.has_value() && !sample.attr->sample_period().has_value()) {
    return base::ErrStatus("No period for sample");
  }

  uint64_t period = sample.period.has_value() ? *sample.period
                                              : *sample.attr->sample_period();
  CounterId counter_id =
      sample.attr->GetOrCreateCounter(sample.cpu, utid)
          .AddDelta(sample.trace_ts, static_cast<double>(period));
  return std::vector<CounterId>{counter_id};
}

base::StatusOr<std::vector<CounterId>> RecordParser::UpdateCountersInReadGroups(
    const Sample& sample,
    UniqueTid utid) {
  std::vector<CounterId> counter_ids;
  for (const auto& entry : sample.read_groups) {
    RefPtr<PerfEventAttr> attr =
        sample.perf_invocation->FindAttrForEventId(*entry.event_id);
    if (PERFETTO_UNLIKELY(!attr)) {
      return base::ErrStatus("No perf_event_attr for id %" PRIu64,
                             *entry.event_id);
    }
    CounterId counter_id =
        attr->GetOrCreateCounter(sample.cpu, utid)
            .AddCount(sample.trace_ts, static_cast<double>(entry.value));
    counter_ids.push_back(counter_id);
  }
  return counter_ids;
}

DummyMemoryMapping* RecordParser::GetDummyMapping(UniquePid upid) {
  if (auto* it = dummy_mappings_.Find(upid); it) {
    return *it;
  }

  DummyMemoryMapping* mapping = &mapping_tracker_->CreateDummyMapping("");
  dummy_mappings_.Insert(upid, mapping);
  return mapping;
}

}  // namespace perfetto::trace_processor::perf_importer
