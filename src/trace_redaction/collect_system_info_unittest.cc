/*
 * Copyright (C) 2024 The Android Open Source Project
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

#include "src/trace_redaction/collect_system_info.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "src/base/test/status_matchers.h"
#include "test/gtest_and_gmock.h"

#include "protos/perfetto/trace/ftrace/ftrace_event.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event_bundle.gen.h"
#include "protos/perfetto/trace/ftrace/sched.gen.h"
#include "protos/perfetto/trace/perfetto/tracing_service_event.gen.h"
#include "protos/perfetto/trace/trace_packet.gen.h"

namespace perfetto::trace_redaction {

class CollectSystemInfoTest : public testing::Test {
 protected:
  void SetUp() override { packet_.set_trusted_uid(Context::kTracedProbesUid); }

  base::Status Collect() {
    auto buffer = packet_.SerializeAsString();
    protos::pbzero::TracePacket::Decoder decoder(buffer);

    RETURN_IF_ERROR(collect_.Begin(&context_));
    RETURN_IF_ERROR(collect_.Collect(decoder, &context_));
    return collect_.End(&context_);
  }

  void AppendFtraceEvent(uint32_t event_cpu, uint32_t pid) {
    auto* events = packet_.mutable_ftrace_events();
    events->set_cpu(event_cpu);

    auto* event = events->add_event();
    event->set_pid(pid);
  }

  void AppendSchedSwitch(int32_t next_pid) {
    auto& event = packet_.mutable_ftrace_events()->mutable_event()->back();

    auto* sched_switch = event.mutable_sched_switch();
    sched_switch->set_prev_pid(static_cast<int32_t>(event.pid()));
    sched_switch->set_next_pid(next_pid);
  }

  protos::gen::TracePacket packet_;
  Context context_;
  CollectSystemInfo collect_;
};

TEST_F(CollectSystemInfoTest, UpdatesCpuCountUsingFtraceEvents) {
  AppendFtraceEvent(7, 8);
  AppendSchedSwitch(9);

  ASSERT_OK(Collect());
  ASSERT_EQ(context_.system_info->cpu_count(), 8u);

  AppendFtraceEvent(11, 8);
  AppendSchedSwitch(9);

  ASSERT_OK(Collect());
  ASSERT_EQ(context_.system_info->cpu_count(), 12u);
}

// The first synth thread pid should be beyond the range of valid pids.
TEST(SyntheticProcessTest, FirstSynthThreadPidIsNotAValidPid) {
  SyntheticProcess process;

  ASSERT_GT(process.tgid(), 1 << 22);
}

TEST(SyntheticProcessTest, AllocatesInHighPidSpaceWithout512Cap) {
  SyntheticProcess process;
  int32_t prev_tid = process.tgid();
  for (int i = 0; i < 1000; ++i) {
    int32_t tid = process.AddThread("t");
    EXPECT_GT(tid, prev_tid);
    EXPECT_TRUE(process.IsProcessSyntheticTid(tid));
    prev_tid = tid;
  }
  EXPECT_EQ(process.process_thread_count(), 1000u);
}

TEST(SyntheticProcessTest, ResolveOrCreateThreadAndResolveProcess) {
  using Event = ProcessThreadTimeline::Event;
  constexpr uint64_t kTargetUid = 10100;
  ProcessThreadTimeline timeline;
  timeline.AppendProcessRecord(Event::Open(0, 100, 1, kTargetUid),
                               "com.example.target");
  timeline.Append(Event::Open(0, 101, 100));
  timeline.AppendProcessRecord(Event::Open(0, 200, 1, 1000), "system_server");
  timeline.Append(Event::Open(0, 201, 200));
  timeline.Sort();

  SyntheticProcess synth;
  const int32_t cpu0 = synth.AddCpuThread();
  EXPECT_FALSE(synth.IsProcessSyntheticTid(cpu0));

  // Target thread and process are preserved unchanged.
  EXPECT_EQ(synth.ResolveOrCreateThread(timeline, kTargetUid, 101, 10), 101);
  EXPECT_EQ(synth.ResolveProcess(timeline, kTargetUid, 100, 10), 100);
  EXPECT_EQ(synth.process_thread_count(), 0u);

  // Foreign thread gets a deduplicated process synthetic tid named after its
  // owning process.
  int32_t server_tid =
      synth.ResolveOrCreateThread(timeline, kTargetUid, 201, 10);
  EXPECT_NE(server_tid, 201);
  EXPECT_TRUE(synth.IsProcessSyntheticTid(server_tid));
  EXPECT_EQ(synth.ResolveOrCreateThread(timeline, kTargetUid, 201, 20),
            server_tid);
  EXPECT_EQ(synth.ResolveProcess(timeline, kTargetUid, 200, 10), synth.tgid());

  // Unresolved thread falls back to "Unknown".
  int32_t unknown_tid =
      synth.ResolveOrCreateThread(timeline, kTargetUid, 999, 10);
  EXPECT_TRUE(synth.IsProcessSyntheticTid(unknown_tid));

  auto threads = synth.ProcessThreadsSortedByTid();
  ASSERT_EQ(threads.size(), 2u);
  EXPECT_EQ(threads[0]->tid, server_tid);
  EXPECT_EQ(threads[0]->name, "system_server");
  EXPECT_EQ(threads[1]->tid, unknown_tid);
  EXPECT_EQ(threads[1]->name, "Unknown");
}

TEST(BuildSyntheticProcessTest, CreatesThreadsPerCpu) {
  Context context;
  context.system_info.emplace();

  // The first CPU is always 0, so CPU 7 means there are 8 CPUs.
  context.system_info->ReserveCpu(7);

  BuildSyntheticThreads build;
  ASSERT_OK(build.Build(&context));

  const auto& synthetic_process = *context.synthetic_process;

  ASSERT_NE(synthetic_process.tgid(), 0);

  // There should be one thread per CPU. Because we reserved CPU 7, it implies
  // there are CPUs 0 to 7 (i.e. 8 CPUs).
  ASSERT_EQ(synthetic_process.cpu_threads().size(), 8u);
  ASSERT_EQ(synthetic_process.cpu_count(), 8u);
  for (size_t cpu = 0; cpu < 8u; ++cpu) {
    EXPECT_EQ(synthetic_process.cpu_threads()[cpu].name,
              "CPU " + std::to_string(cpu));
    EXPECT_FALSE(synthetic_process.IsProcessSyntheticTid(
        synthetic_process.cpu_threads()[cpu].tid));
  }
}

TEST_F(CollectSystemInfoTest, ExtractsTracingStartedTimestamp) {
  auto* service_event = packet_.mutable_service_event();
  service_event->set_tracing_started(true);
  packet_.set_timestamp(123456789u);

  ASSERT_OK(Collect());
  ASSERT_TRUE(context_.tracing_started_ts.has_value());
  ASSERT_EQ(*context_.tracing_started_ts, 123456789u);
}

TEST_F(CollectSystemInfoTest, IgnoresAppPackets) {
  packet_.set_trusted_uid(10146);
  AppendFtraceEvent(7, 8);

  ASSERT_OK(Collect());
  ASSERT_EQ(context_.system_info->cpu_count(), 0u);

  BuildSyntheticThreads build;
  EXPECT_FALSE(build.ShouldExecute(context_));
  ASSERT_EQ(context_.synthetic_process, nullptr);
}

TEST_F(CollectSystemInfoTest, RejectsOutOfRangeCpu) {
  packet_.mutable_ftrace_events()->set_cpu(SystemInfo::kMaxCpus);
  EXPECT_FALSE(Collect().ok());
}

TEST_F(CollectSystemInfoTest, RejectsWrongWireTypeCpuWithoutCrashing) {
  // Encode field 1 (FtraceEventBundle::kCpuFieldNumber) with wire type 2
  // (length-delimited) instead of kVarInt.
  constexpr char kWrongWireTypeCpu[] = "\x0a\x01x";
  protozero::HeapBuffered<protos::pbzero::TracePacket> raw;
  raw->set_trusted_uid(Context::kTracedProbesUid);
  raw->AppendBytes(protos::pbzero::TracePacket::kFtraceEventsFieldNumber,
                   kWrongWireTypeCpu, sizeof(kWrongWireTypeCpu) - 1);
  auto malformed = raw.SerializeAsString();
  protos::pbzero::TracePacket::Decoder decoder(malformed);

  CollectSystemInfo collect;
  ASSERT_OK(collect.Begin(&context_));
  EXPECT_FALSE(collect.Collect(decoder, &context_).ok());
}

}  // namespace perfetto::trace_redaction
