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

#include "src/trace_redaction/verify_integrity.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/ext/base/status_macros.h"
#include "src/base/test/status_matchers.h"
#include "test/gtest_and_gmock.h"

#include "protos/perfetto/common/trace_stats.gen.h"
#include "protos/perfetto/config/data_source_config.gen.h"
#include "protos/perfetto/config/ftrace/ftrace_config.gen.h"
#include "protos/perfetto/config/trace_config.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event_bundle.gen.h"
#include "protos/perfetto/trace/trace.gen.h"
#include "protos/perfetto/trace/trace_packet.gen.h"

namespace perfetto::trace_redaction {

namespace {
// The trace packet uid must be less than or equal to 9999 (nobody). If it is
// anything else, the packet is invalid.
int32_t kValid = 1000;
int32_t kLastValid = Context::kMaxTrustedUid;
int32_t kInvalidUid = 12000;

uint64_t kSomeTime = 1234;
uint32_t kSomePid = 7;

uint32_t kSomeCpu = 3;
}  // namespace

class VerifyIntegrityUnitTest : public testing::Test {
 protected:
  base::Status Verify(const protos::gen::TracePacket& packet) {
    auto packet_buffer = packet.SerializeAsString();
    protos::pbzero::TracePacket::Decoder packer_decoder(packet_buffer);

    VerifyIntegrity verify;
    Context context;
    RETURN_IF_ERROR(verify.Begin(&context));
    RETURN_IF_ERROR(verify.Collect(packer_decoder, &context));
    // Buffer loss is reported at the end (once the trace_config is known).
    return verify.End(&context);
  }
};

// Packets without a trusted_uid or written by an app uid are filtered/dropped
// during Transform rather than failing VerifyIntegrity.
TEST_F(VerifyIntegrityUnitTest, PacketWithoutUidAllowed) {
  protos::gen::TracePacket packet;
  ASSERT_OK(Verify(packet));
}

TEST_F(VerifyIntegrityUnitTest, AppUidPacketAllowed) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kInvalidUid);

  ASSERT_OK(Verify(packet));
}

TEST_F(VerifyIntegrityUnitTest, ValidPacketSystemUid) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  ASSERT_OK(Verify(packet));
}

TEST_F(VerifyIntegrityUnitTest, InclusiveEnd) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kLastValid);

  ASSERT_OK(Verify(packet));
}

TEST_F(VerifyIntegrityUnitTest, InvalidPacketFtraceBundleHasLostEvents) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  packet.mutable_ftrace_events()->set_lost_events(true);

  ASSERT_FALSE(Verify(packet).ok());
}

TEST_F(VerifyIntegrityUnitTest, ValidPacketFtraceBundleHasNoLostEvents) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  packet.mutable_ftrace_events()->set_lost_events(false);

  ASSERT_FALSE(Verify(packet).ok());
}

TEST_F(VerifyIntegrityUnitTest, InvalidPacketFtraceBundleMissingCpu) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  packet.mutable_ftrace_events();

  ASSERT_FALSE(Verify(packet).ok());
}

TEST_F(VerifyIntegrityUnitTest, InvalidPacketFtraceBundleHasErrors) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  packet.mutable_ftrace_events()->add_error();

  ASSERT_FALSE(Verify(packet).ok());
}

TEST_F(VerifyIntegrityUnitTest, ValidPacketFtraceBundle) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  // A bundle doesn't need to have anything in it (other than cpu).
  auto* ftrace_events = packet.mutable_ftrace_events();
  ftrace_events->set_cpu(kSomeCpu);

  ASSERT_OK(Verify(packet));
}

TEST_F(VerifyIntegrityUnitTest, InvalidPacketFtraceEventMissingPid) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  auto* ftrace_events = packet.mutable_ftrace_events();
  ftrace_events->set_cpu(kSomeCpu);

  // A valid event has a pid and timestamp. Add the time (but not the pid) to
  // ensure the pid caused the error.
  auto* event = ftrace_events->add_event();
  event->set_timestamp(kSomeTime);

  ASSERT_FALSE(Verify(packet).ok());
}

TEST_F(VerifyIntegrityUnitTest, InvalidPacketFtraceEventMissingTime) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  auto* ftrace_events = packet.mutable_ftrace_events();
  ftrace_events->set_cpu(kSomeCpu);

  // A valid event has a pid and timestamp. Add the pid (but not the time) to
  // ensure the time caused the error.
  auto* event = ftrace_events->add_event();
  event->set_pid(kSomePid);

  ASSERT_FALSE(Verify(packet).ok());
}

TEST_F(VerifyIntegrityUnitTest, ValidPacketFtraceEvent) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  auto* ftrace_events = packet.mutable_ftrace_events();
  ftrace_events->set_cpu(kSomeCpu);

  auto* event = ftrace_events->add_event();
  event->set_pid(kSomePid);
  event->set_timestamp(kSomeTime);

  ASSERT_OK(Verify(packet));
}

TEST_F(VerifyIntegrityUnitTest, InvalidPacketProcessTreeMissingTime) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  // When the packet has a process tree, the packet must have a timestamp.
  packet.mutable_process_tree();

  ASSERT_FALSE(Verify(packet).ok());
}

TEST_F(VerifyIntegrityUnitTest, ValidPacketProcessTree) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  // When the packet has a process tree, the packet must have a timestamp.
  packet.mutable_process_tree();
  packet.set_timestamp(kSomeTime);

  ASSERT_OK(Verify(packet));
}

TEST_F(VerifyIntegrityUnitTest, InvalidPacketProcessStatsMissingTime) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  // When the packet has process stats, the packet must have a timestamp.
  packet.mutable_process_stats();

  ASSERT_FALSE(Verify(packet).ok());
}

TEST_F(VerifyIntegrityUnitTest, InvalidPacketTraceStatsFlushFailed) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  packet.mutable_trace_stats()->set_flushes_failed(true);

  ASSERT_FALSE(Verify(packet).ok());
}

TEST_F(VerifyIntegrityUnitTest, InvalidPacketTraceStatsNoFlushFailed) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  packet.mutable_trace_stats()->set_flushes_failed(false);

  ASSERT_OK(Verify(packet));
}

TEST_F(VerifyIntegrityUnitTest, ValidPacketFinalFlushSucceeded) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  packet.mutable_trace_stats()->set_final_flush_outcome(
      protos::gen::TraceStats::FINAL_FLUSH_SUCCEEDED);

  ASSERT_OK(Verify(packet));
}

TEST_F(VerifyIntegrityUnitTest, ValidPacketFinalFlushUnspecified) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  packet.mutable_trace_stats()->set_final_flush_outcome(
      protos::gen::TraceStats::FINAL_FLUSH_UNSPECIFIED);

  ASSERT_OK(Verify(packet));
}

TEST_F(VerifyIntegrityUnitTest, InvalidPacketFinalFlushFailed) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  packet.mutable_trace_stats()->set_final_flush_outcome(
      protos::gen::TraceStats::FINAL_FLUSH_FAILED);

  ASSERT_FALSE(Verify(packet).ok());
}

TEST_F(VerifyIntegrityUnitTest, InvalidPacketBufferStatsPatchesFailed) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  packet.mutable_trace_stats()->add_buffer_stats()->set_patches_failed(3);

  ASSERT_FALSE(Verify(packet).ok());
}

TEST_F(VerifyIntegrityUnitTest, ValidPacketBufferStatsNoPatchesFailed) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  packet.mutable_trace_stats()->add_buffer_stats()->set_patches_failed(0);

  ASSERT_OK(Verify(packet));
}

TEST_F(VerifyIntegrityUnitTest, InvalidPacketBufferStatsAbiViolation) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  packet.mutable_trace_stats()->add_buffer_stats()->set_abi_violations(3);

  ASSERT_FALSE(Verify(packet).ok());
}

TEST_F(VerifyIntegrityUnitTest, InvalidPacketBufferStatsNoAbiViolation) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  packet.mutable_trace_stats()->add_buffer_stats()->set_abi_violations(0);

  ASSERT_OK(Verify(packet));
}

TEST_F(VerifyIntegrityUnitTest, InvalidPacketBufferStatsTraceWriterPacketLoss) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  packet.mutable_trace_stats()
      ->add_buffer_stats()
      ->set_trace_writer_packet_loss(3);

  ASSERT_EQ(packet.trace_stats().buffer_stats_size(), 1);

  ASSERT_FALSE(Verify(packet).ok());
}

TEST_F(VerifyIntegrityUnitTest,
       InvalidPacketBufferStatsNoTraceWriterPacketLoss) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  packet.mutable_trace_stats()
      ->add_buffer_stats()
      ->set_trace_writer_packet_loss(0);

  ASSERT_OK(Verify(packet));
}

TEST_F(VerifyIntegrityUnitTest, ValidPacketProcessStats) {
  protos::gen::TracePacket packet;

  packet.set_trusted_uid(kValid);

  // When the packet has a process tree, the packet must have a timestamp.
  packet.mutable_process_stats();
  packet.set_timestamp(kSomeTime);

  ASSERT_OK(Verify(packet));
}

// Payload checks only apply to system packets: a malformed packet written by an
// app must not fail the whole trace.
TEST_F(VerifyIntegrityUnitTest, SkipsChecksForAppPackets) {
  protos::gen::TracePacket packet;
  packet.set_trusted_uid(kInvalidUid);
  packet.mutable_process_tree();  // Missing timestamp.

  ASSERT_OK(Verify(packet));
}

TEST_F(VerifyIntegrityUnitTest, RejectsCompressedPackets) {
  protos::gen::TracePacket packet;
  packet.set_trusted_uid(kValid);
  packet.set_compressed_packets("xyz");

  ASSERT_FALSE(Verify(packet).ok());
}

TEST_F(VerifyIntegrityUnitTest, InvalidPacketFtraceBundleCpuOutOfRange) {
  protos::gen::TracePacket packet;
  packet.set_trusted_uid(kValid);
  packet.mutable_ftrace_events()->set_cpu(SystemInfo::kMaxCpus);

  ASSERT_FALSE(Verify(packet).ok());
}

// PER-BUFFER LENIENCY: buffers without process timeline / identity data
// tolerate Perfetto-level loss.

namespace {

struct TestDataSource {
  std::string name;
  uint32_t target_buffer = 0;
  std::vector<std::string> ftrace_events;
  std::vector<std::string> atrace_categories;
};

class IntegrityTestTrace {
 public:
  protos::gen::TracePacket* Packet(uint64_t ts, int32_t uid) {
    auto* p = trace_.add_packet();
    p->set_timestamp(ts);
    p->set_trusted_uid(uid);
    return p;
  }

  protos::gen::FtraceEventBundle* Ftrace(uint64_t ts, uint32_t cpu = 0) {
    auto* bundle = Packet(ts, kLastValid)->mutable_ftrace_events();
    bundle->set_cpu(cpu);
    return bundle;
  }

  static std::vector<TestDataSource> V2Layout(bool aidl = true) {
    std::vector<std::string> categories = {"binder_driver"};
    if (aidl) {
      categories.insert(categories.begin(), "aidl");
    }
    return {
        {"linux.process_stats", 0, {}, {}},
        {"android.packages_list", 0, {}, {}},
        {"linux.ftrace",
         1,
         {"sched/sched_switch", "sched/sched_waking",
          "binder/binder_transaction", "binder/binder_transaction_received",
          "binder/binder_transaction_alloc_buf"},
         categories},
        {"linux.ftrace",
         2,
         {"task/task_newtask", "task/task_rename", "sched/sched_process_free"},
         {}},
    };
  }

  void AddTraceConfig(const std::vector<TestDataSource>& data_sources) {
    auto* p = Packet(1, kLastValid);
    auto* config = p->mutable_trace_config();
    for (const auto& ds : data_sources) {
      auto* ds_config = config->add_data_sources()->mutable_config();
      ds_config->set_name(ds.name);
      ds_config->set_target_buffer(ds.target_buffer);
      if (ds.name == "linux.ftrace") {
        protos::gen::FtraceConfig ftrace;
        for (const auto& e : ds.ftrace_events) {
          ftrace.add_ftrace_events(e);
        }
        for (const auto& c : ds.atrace_categories) {
          ftrace.add_atrace_categories(c);
        }
        ds_config->set_ftrace_config_raw(ftrace.SerializeAsString());
      }
    }
  }

  void AddTraceStats(const std::vector<std::pair<bool, bool>>& buffers,
                     bool abi_violation_in_first = false) {
    auto* p = Packet(1000000, kLastValid);
    auto* stats = p->mutable_trace_stats();
    bool first = true;
    for (const auto& b : buffers) {
      auto* buffer = stats->add_buffer_stats();
      buffer->set_trace_writer_packet_loss(b.first ? 3 : 0);
      buffer->set_patches_failed(b.second ? 2 : 0);
      if (first && abi_violation_in_first) {
        buffer->set_abi_violations(1);
      }
      first = false;
    }
  }

  protos::gen::Trace* trace() { return &trace_; }

 private:
  protos::gen::Trace trace_;
};

}  // namespace

class VerifyIntegrityLenientTest : public testing::Test {
 protected:
  // Runs VerifyIntegrity (Begin / Collect / End) over all packets of `trace`.
  static base::Status Run(IntegrityTestTrace* trace) {
    VerifyIntegrity verify;
    Context context;
    RETURN_IF_ERROR(verify.Begin(&context));
    for (const auto& packet : trace->trace()->packet()) {
      auto bytes = packet.SerializeAsString();
      protos::pbzero::TracePacket::Decoder decoder(bytes);
      RETURN_IF_ERROR(verify.Collect(decoder, &context));
    }
    return verify.End(&context);
  }

  static base::Status RunWithConfig(
      const std::vector<TestDataSource>& config,
      const std::vector<std::pair<bool, bool>>& loss) {
    IntegrityTestTrace trace;
    trace.AddTraceConfig(config);
    trace.AddTraceStats(loss);
    return Run(&trace);
  }

  // Lifecycle instance in buffer 2.
  static TestDataSource Lifecycle(uint32_t buffer = 2) {
    return {
        "linux.ftrace",
        buffer,
        {"task/task_newtask", "task/task_rename", "sched/sched_process_free"},
        {}};
  }

  // Loss (packet loss + patches failed) in buffer `b` of 3.
  static std::vector<std::pair<bool, bool>> LossIn(size_t b) {
    std::vector<std::pair<bool, bool>> loss(3, {false, false});
    loss[b] = {true, true};
    return loss;
  }
};

TEST_F(VerifyIntegrityLenientTest, DataBufferLossAllowedWithLifecycleLayout) {
  ASSERT_OK(RunWithConfig(IntegrityTestTrace::V2Layout(), LossIn(1)));
}

TEST_F(VerifyIntegrityLenientTest, LenientWithoutAidl) {
  // Leniency depends on the buffer contents only, not on binder mode.
  ASSERT_OK(
      RunWithConfig(IntegrityTestTrace::V2Layout(/*aidl=*/false), LossIn(1)));
  // No binder at all (no BINDER_IPC).
  ASSERT_OK(RunWithConfig({{"linux.process_stats", 0, {}, {}},
                           {"android.packages_list", 0, {}, {}},
                           {"linux.ftrace", 1, {"sched/sched_switch"}, {"gfx"}},
                           Lifecycle()},
                          LossIn(1)));
}

TEST_F(VerifyIntegrityLenientTest, IdentityBuffersStayStrictWithoutAidl) {
  ASSERT_FALSE(
      RunWithConfig(IntegrityTestTrace::V2Layout(/*aidl=*/false), LossIn(0))
          .ok());
  ASSERT_FALSE(
      RunWithConfig(IntegrityTestTrace::V2Layout(/*aidl=*/false), LossIn(2))
          .ok());
}

TEST_F(VerifyIntegrityLenientTest, AidlDoesNotMatter) {
  // Lifecycle events in the binder data buffer: strict.
  ASSERT_FALSE(RunWithConfig({{"linux.process_stats", 0, {}, {}},
                              {"android.packages_list", 0, {}, {}},
                              {"linux.ftrace",
                               1,
                               {"sched/sched_switch", "task/task_newtask",
                                "task/task_rename", "sched/sched_process_free"},
                               {"aidl", "binder_driver"}}},
                             LossIn(1))
                   .ok());
  // No timeline data in the buffer: lenient, per buffer, with or without
  // aidl.
  ASSERT_OK(RunWithConfig(
      {{"linux.ftrace", 1, {"sched/sched_switch"}, {"aidl"}}}, LossIn(1)));
  ASSERT_OK(RunWithConfig({{"linux.ftrace", 1, {"sched/sched_switch"}, {}}},
                          LossIn(1)));
}

TEST_F(VerifyIntegrityLenientTest, TraceStatsBeforeTraceConfig) {
  IntegrityTestTrace trace;
  trace.AddTraceStats({{false, false}, {true, false}, {false, false}});
  trace.AddTraceConfig(IntegrityTestTrace::V2Layout());
  ASSERT_OK(Run(&trace));
}

TEST_F(VerifyIntegrityLenientTest, LifecycleBufferLossFails) {
  IntegrityTestTrace trace;
  trace.AddTraceConfig(IntegrityTestTrace::V2Layout());
  trace.AddTraceStats({{false, false}, {false, false}, {true, false}});
  ASSERT_FALSE(Run(&trace).ok());
}

TEST_F(VerifyIntegrityLenientTest, PersistentBufferLossFails) {
  IntegrityTestTrace trace;
  trace.AddTraceConfig(IntegrityTestTrace::V2Layout());
  trace.AddTraceStats({{false, true}, {false, false}, {false, false}});
  ASSERT_FALSE(Run(&trace).ok());
}

TEST_F(VerifyIntegrityLenientTest, AbiViolationAlwaysFails) {
  IntegrityTestTrace trace;
  trace.AddTraceConfig(IntegrityTestTrace::V2Layout());
  trace.AddTraceStats({{false, false}, {false, false}}, true);
  ASSERT_FALSE(Run(&trace).ok());
}

TEST_F(VerifyIntegrityLenientTest, BaseLayoutIsStrict) {
  // Today's config: lifecycle events in the data buffer.
  for (bool aidl : {false, true}) {
    std::vector<std::string> categories = {"gfx"};
    if (aidl) {
      categories.push_back("aidl");
    }
    EXPECT_FALSE(RunWithConfig({{"linux.process_stats", 0, {}, {}},
                                {"android.packages_list", 0, {}, {}},
                                {"linux.ftrace",
                                 1,
                                 {"sched/sched_switch", "task/task_newtask",
                                  "sched/sched_process_free"},
                                 categories}},
                               LossIn(1))
                     .ok())
        << aidl;
  }
}

TEST_F(VerifyIntegrityLenientTest, ProfilingManagerLayout) {
  // Persistent buffer 0, data buffer 1 (atrace + sched_switch), lifecycle
  // buffer 2.
  const std::vector<TestDataSource> config = {
      {"linux.process_stats", 0, {}, {}},
      {"android.packages_list", 0, {}, {}},
      {"linux.ftrace",
       1,
       {"sched/sched_switch", "sched/sched_waking", "sched/sched_wakeup_new",
        "power/suspend_resume"},
       {"am", "gfx", "view"}},
      {"android.surfaceflinger.frametimeline", 1, {}, {}},
      Lifecycle()};
  EXPECT_OK(RunWithConfig(config, LossIn(1)));
  EXPECT_FALSE(RunWithConfig(config, LossIn(0)).ok());
  EXPECT_FALSE(RunWithConfig(config, LossIn(2)).ok());
}

TEST_F(VerifyIntegrityLenientTest, ExtraEventsInLifecycleSourceAllowed) {
  for (const char* extra :
       {"sched/sched_process_exit", "oom/oom_score_adj_update", "task/*"}) {
    TestDataSource lifecycle = Lifecycle();
    lifecycle.ftrace_events.push_back(extra);
    auto config = IntegrityTestTrace::V2Layout(/*aidl=*/false);
    config.back() = lifecycle;
    EXPECT_OK(RunWithConfig(config, LossIn(1))) << extra;
    EXPECT_FALSE(RunWithConfig(config, LossIn(2)).ok()) << extra;
  }
}

TEST_F(VerifyIntegrityLenientTest, GroupLessLifecycleEventsAllowed) {
  auto config = IntegrityTestTrace::V2Layout(/*aidl=*/false);
  config.back() = {"linux.ftrace",
                   2,
                   {"task_newtask", "task_rename", "sched_process_free"},
                   {}};
  EXPECT_OK(RunWithConfig(config, LossIn(1)));
  EXPECT_FALSE(RunWithConfig(config, LossIn(2)).ok());
}

TEST_F(VerifyIntegrityLenientTest, LifecycleEventsSplitAcrossSources) {
  auto config = IntegrityTestTrace::V2Layout(/*aidl=*/false);
  config.back() = {"linux.ftrace", 2, {"task/task_newtask"}, {}};
  config.push_back({"linux.ftrace",
                    3,
                    {"task/task_rename", "sched/sched_process_free"},
                    {}});
  EXPECT_OK(RunWithConfig(
      config, {{false, false}, {true, true}, {false, false}, {false, false}}));
  EXPECT_FALSE(
      RunWithConfig(
          config,
          {{false, false}, {false, false}, {false, false}, {true, false}})
          .ok());
}

TEST_F(VerifyIntegrityLenientTest, IncompleteLifecycleSourceIsStillTimeline) {
  // Any lifecycle event makes its buffer strict; other buffers stay lenient.
  for (const char* missing :
       {"task/task_newtask", "task/task_rename", "sched/sched_process_free"}) {
    TestDataSource lifecycle = Lifecycle();
    lifecycle.ftrace_events.erase(std::find(lifecycle.ftrace_events.begin(),
                                            lifecycle.ftrace_events.end(),
                                            missing));
    auto config = IntegrityTestTrace::V2Layout(/*aidl=*/false);
    config.back() = lifecycle;
    EXPECT_OK(RunWithConfig(config, LossIn(1))) << missing;
    EXPECT_FALSE(RunWithConfig(config, LossIn(2)).ok()) << missing;
  }
}

TEST_F(VerifyIntegrityLenientTest, AtraceOrSchedSwitchOnLifecycleSourceIsFine) {
  // atrace or sched_switch on the lifecycle source (or another source in the
  // lifecycle buffer): the lifecycle buffer is strict anyway.
  for (const auto& extra : std::vector<std::pair<std::string, std::string>>{
           {"", "gfx"},
           {"sched/sched_switch", ""},
           {"sched_switch", ""},
           {"sched/*", ""},
           {"*/*", ""},
           {"", "sched"}}) {
    TestDataSource lifecycle = Lifecycle();
    if (!extra.first.empty()) {
      lifecycle.ftrace_events.push_back(extra.first);
    }
    if (!extra.second.empty()) {
      lifecycle.atrace_categories.push_back(extra.second);
    }
    auto config = IntegrityTestTrace::V2Layout(/*aidl=*/false);
    config.back() = lifecycle;
    EXPECT_OK(RunWithConfig(config, LossIn(1)));
    EXPECT_FALSE(RunWithConfig(config, LossIn(2)).ok());
  }

  for (const auto& other : std::vector<TestDataSource>{
           {"linux.ftrace", 2, {"sched/sched_switch"}, {}},
           {"linux.ftrace", 2, {}, {"aidl"}}}) {
    auto config = IntegrityTestTrace::V2Layout(/*aidl=*/false);
    config.push_back(other);
    EXPECT_OK(RunWithConfig(config, LossIn(1)));
    EXPECT_FALSE(RunWithConfig(config, LossIn(2)).ok());
  }
}

TEST_F(VerifyIntegrityLenientTest, FtraceWithoutConfigIsTimeline) {
  // A linux.ftrace without ftrace_config (target buffer 0 by default) may
  // record anything: buffer 0 is strict, buffer 1 stays lenient.
  for (size_t buffer : {0u, 1u}) {
    IntegrityTestTrace trace;
    trace.AddTraceConfig(IntegrityTestTrace::V2Layout(/*aidl=*/false));
    trace.trace()
        ->mutable_packet()
        ->back()
        .mutable_trace_config()
        ->add_data_sources()
        ->mutable_config()
        ->set_name("linux.ftrace");
    trace.AddTraceStats(LossIn(buffer));
    EXPECT_EQ(Run(&trace).ok(), buffer == 1) << buffer;
  }
}

TEST_F(VerifyIntegrityLenientTest, DataSourceWithoutConfigIsAllStrict) {
  IntegrityTestTrace trace;
  trace.AddTraceConfig(IntegrityTestTrace::V2Layout(/*aidl=*/false));
  trace.trace()
      ->mutable_packet()
      ->back()
      .mutable_trace_config()
      ->add_data_sources();
  trace.AddTraceStats(LossIn(1));
  EXPECT_FALSE(Run(&trace).ok());
}

TEST_F(VerifyIntegrityLenientTest, LifecycleEventsInMainSourceMakeItStrict) {
  // Lifecycle events also in the main (sched_switch + atrace) source.
  auto config = IntegrityTestTrace::V2Layout(/*aidl=*/false);
  config[2].ftrace_events.push_back("task/task_newtask");
  EXPECT_FALSE(RunWithConfig(config, LossIn(1)).ok());
}

TEST_F(VerifyIntegrityLenientTest, IdentitySourcesMayShareLifecycleBuffer) {
  // process_stats in the lifecycle buffer: buffer 2 is strict, buffer 1 is
  // still lenient.
  auto config = IntegrityTestTrace::V2Layout(/*aidl=*/false);
  config.push_back({"linux.process_stats", 2, {}, {}});
  EXPECT_OK(RunWithConfig(config, LossIn(1)));
  EXPECT_FALSE(RunWithConfig(config, LossIn(2)).ok());
}

TEST_F(VerifyIntegrityLenientTest, LifecycleEventsElsewhereAreStrict) {
  for (const auto& ds :
       std::vector<TestDataSource>{{"linux.ftrace", 1, {"sched/*"}, {}},
                                   {"linux.ftrace", 1, {"*/*"}, {}},
                                   {"linux.ftrace", 1, {"task_rename"}, {}},
                                   {"linux.ftrace", 1, {}, {"sched"}},
                                   {"linux.process_stats", 1, {}, {}},
                                   {"android.packages_list", 1, {}, {}}}) {
    auto config = IntegrityTestTrace::V2Layout(/*aidl=*/false);
    config.push_back(ds);
    EXPECT_FALSE(RunWithConfig(config, LossIn(1)).ok()) << ds.name;
  }
}

TEST_F(VerifyIntegrityLenientTest, NoTraceConfigIsStrict) {
  IntegrityTestTrace trace;
  trace.AddTraceStats({{false, false}, {true, false}, {false, false}});
  ASSERT_FALSE(Run(&trace).ok());
}

TEST_F(VerifyIntegrityLenientTest, TwoTraceConfigsAreStrict) {
  IntegrityTestTrace trace;
  trace.AddTraceConfig(IntegrityTestTrace::V2Layout());
  trace.AddTraceConfig(IntegrityTestTrace::V2Layout());
  trace.AddTraceStats({{false, false}, {true, false}, {false, false}});
  ASSERT_FALSE(Run(&trace).ok());
}

TEST_F(VerifyIntegrityLenientTest, UntargetedBufferIsLenient) {
  IntegrityTestTrace trace;
  trace.AddTraceConfig(IntegrityTestTrace::V2Layout());
  trace.AddTraceStats(
      {{false, false}, {false, false}, {false, false}, {true, false}});
  ASSERT_OK(Run(&trace));
}

TEST_F(VerifyIntegrityLenientTest, FlushFailuresStayFatal) {
  IntegrityTestTrace trace;
  trace.AddTraceConfig(IntegrityTestTrace::V2Layout());
  auto* p = trace.Packet(5, kLastValid);
  p->mutable_trace_stats()->set_flushes_failed(1);
  ASSERT_FALSE(Run(&trace).ok());
}

TEST_F(VerifyIntegrityLenientTest, LostEventsStayFatal) {
  IntegrityTestTrace trace;
  trace.AddTraceConfig(IntegrityTestTrace::V2Layout());
  trace.Ftrace(5)->set_lost_events(true);
  ASSERT_FALSE(Run(&trace).ok());
}

TEST_F(VerifyIntegrityLenientTest, AppWrittenConfigAndStatsAreIgnored) {
  // Like the other checks, only system-written packets count: an app cannot
  // add a second trace_config (to make every buffer strict) nor report loss.
  IntegrityTestTrace trace;
  trace.AddTraceConfig(IntegrityTestTrace::V2Layout());
  trace.AddTraceConfig({{"linux.process_stats", 1, {}, {}}});
  trace.trace()->mutable_packet()->back().set_trusted_uid(10100);
  trace.AddTraceStats(LossIn(1));
  ASSERT_OK(Run(&trace));

  IntegrityTestTrace app_stats;
  app_stats.AddTraceConfig(IntegrityTestTrace::V2Layout());
  app_stats.AddTraceStats(LossIn(0));
  app_stats.trace()->mutable_packet()->back().set_trusted_uid(10100);
  ASSERT_OK(Run(&app_stats));
}

}  // namespace perfetto::trace_redaction
