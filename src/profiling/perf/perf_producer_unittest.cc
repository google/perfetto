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

#include "src/profiling/perf/perf_producer.h"

#include <stdint.h>
#include <memory>
#include <optional>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/tracing/core/trace_writer.h"
#include "src/base/test/test_task_runner.h"
#include "src/profiling/unwind/cpu_registers.h"
#include "src/profiling/unwind/unwind_types.h"
#include "src/tracing/core/trace_writer_for_testing.h"
#include "test/gtest_and_gmock.h"

#include "protos/perfetto/config/data_source_config.gen.h"
#include "protos/perfetto/config/profiling/perf_event_config.gen.h"
#include "protos/perfetto/trace/interned_data/interned_data.gen.h"
#include "protos/perfetto/trace/profiling/profile_common.gen.h"
#include "protos/perfetto/trace/profiling/profile_packet.gen.h"
#include "protos/perfetto/trace/trace_packet.gen.h"

namespace perfetto {
namespace profiling {

struct PerfProducerForTesting {
  static void AddDataSource(PerfProducer* producer,
                            DataSourceInstanceID ds_id,
                            const EventConfig& event_config,
                            std::unique_ptr<TraceWriter> trace_writer) {
    producer->data_sources_.emplace(
        std::piecewise_construct, std::forward_as_tuple(ds_id),
        std::forward_as_tuple(event_config, /*tracing_session_id=*/1,
                              std::move(trace_writer),
                              std::vector<EventReader>{}));
  }

  static void EmitSample(PerfProducer* producer,
                         DataSourceInstanceID ds_id,
                         CompletedSample sample) {
    producer->EmitSample(ds_id, std::move(sample));
  }

  static size_t RetainedSampledMappingCount(const PerfProducer& producer,
                                            DataSourceInstanceID ds_id) {
    auto it = producer.data_sources_.find(ds_id);
    PERFETTO_CHECK(it != producer.data_sources_.end());
    return it->second.retained_sampled_mappings.size();
  }
};

namespace {

EventConfig CreateSampleAddressEventConfig(
    protos::gen::PerfEventConfig::UnwindMode user_frames,
    bool kernel_frames,
    bool sample_address) {
  protos::gen::PerfEventConfig cfg;
  auto* cs = cfg.mutable_callstack_sampling();
  cs->set_user_frames(user_frames);
  cs->set_kernel_frames(kernel_frames);
  cs->set_sample_address(sample_address);
  protos::gen::DataSourceConfig ds_cfg;
  ds_cfg.set_perf_event_config_raw(cfg.SerializeAsString());
  std::optional<EventConfig> event_config = EventConfig::Create(
      cfg, ds_cfg, /*process_sharding=*/std::nullopt,
      [](const std::string&, const std::string&) { return 0; });
  PERFETTO_CHECK(event_config.has_value());
  return std::move(*event_config);
}

bool ShouldReject(pid_t pid,
                  std::string cmdline,
                  const TargetFilter& filter,
                  bool skip_cmd,
                  base::FlatSet<std::string>* additional_cmdlines) {
  return PerfProducer::ShouldRejectDueToFilter(
      pid, filter, skip_cmd, additional_cmdlines, [cmdline](std::string* out) {
        *out = cmdline;
        return true;
      });
}

TEST(TargetFilterTest, EmptyFilter) {
  {
    bool skip_cmd = false;
    base::FlatSet<std::string> extra_cmds;
    TargetFilter filter;

    // empty filter allows everything
    EXPECT_FALSE(ShouldReject(42, "/bin/echo", filter, skip_cmd, &extra_cmds));
    EXPECT_FALSE(ShouldReject(77, "/bin/echo", filter, skip_cmd, &extra_cmds));
  }
  {
    bool skip_cmd = false;
    base::FlatSet<std::string> extra_cmds;
    TargetFilter filter;
    filter.exclude_pids.insert(1);

    // allow everything besides the explicit exclusions
    EXPECT_FALSE(ShouldReject(42, "/bin/echo", filter, skip_cmd, &extra_cmds));
    EXPECT_FALSE(ShouldReject(77, "/bin/echo", filter, skip_cmd, &extra_cmds));

    EXPECT_TRUE(ShouldReject(1, "/sbin/init", filter, skip_cmd, &extra_cmds));
  }
}

TEST(TargetFilterTest, TargetPids) {
  bool skip_cmd = false;
  base::FlatSet<std::string> extra_cmds;
  TargetFilter filter;
  filter.pids.insert(32);
  filter.pids.insert(42);

  EXPECT_FALSE(ShouldReject(32, "/bin/echo", filter, skip_cmd, &extra_cmds));
  EXPECT_FALSE(ShouldReject(42, "/bin/echo", filter, skip_cmd, &extra_cmds));

  EXPECT_TRUE(ShouldReject(77, "/bin/echo", filter, skip_cmd, &extra_cmds));
}

TEST(TargetFilterTest, ExcludePids) {
  bool skip_cmd = false;
  base::FlatSet<std::string> extra_cmds;
  TargetFilter filter;
  filter.exclude_pids.insert(32);
  filter.exclude_pids.insert(42);

  EXPECT_FALSE(ShouldReject(77, "/bin/echo", filter, skip_cmd, &extra_cmds));

  EXPECT_TRUE(ShouldReject(32, "/bin/echo", filter, skip_cmd, &extra_cmds));
  EXPECT_TRUE(ShouldReject(42, "/bin/echo", filter, skip_cmd, &extra_cmds));
}

TEST(TargetFilterTest, TargetCmdlines) {
  {
    bool skip_cmd = false;
    base::FlatSet<std::string> extra_cmds;
    TargetFilter filter;
    filter.cmdlines.emplace_back("echo");
    filter.cmdlines.emplace_back("/bin/cat");

    EXPECT_FALSE(ShouldReject(42, "/bin/echo", filter, skip_cmd, &extra_cmds));
    EXPECT_FALSE(ShouldReject(42, "/bin/cat", filter, skip_cmd, &extra_cmds));

    EXPECT_TRUE(ShouldReject(42, "/bin/top", filter, skip_cmd, &extra_cmds));
  }
  {
    bool skip_cmd = true;
    base::FlatSet<std::string> extra_cmds;
    TargetFilter filter;
    filter.cmdlines.emplace_back("echo");
    filter.cmdlines.emplace_back("/bin/cat");

    // As above but with |skip_cmd| making none of the cmdline checks apply.
    // Therefore everything gets rejected because it's still considered to be a
    // filter that only requested specific targets (and none of these match).
    EXPECT_TRUE(ShouldReject(42, "/bin/echo", filter, skip_cmd, &extra_cmds));
    EXPECT_TRUE(ShouldReject(42, "/bin/cat", filter, skip_cmd, &extra_cmds));
    EXPECT_TRUE(ShouldReject(42, "/bin/top", filter, skip_cmd, &extra_cmds));
  }
}

TEST(TargetFilterTest, ExcludeCmdlines) {
  bool skip_cmd = false;
  base::FlatSet<std::string> extra_cmds;
  TargetFilter filter;
  filter.exclude_cmdlines.emplace_back("echo");
  filter.exclude_cmdlines.emplace_back("/bin/cat");

  EXPECT_FALSE(ShouldReject(42, "/bin/top", filter, skip_cmd, &extra_cmds));

  EXPECT_TRUE(ShouldReject(42, "/bin/echo", filter, skip_cmd, &extra_cmds));
  EXPECT_TRUE(ShouldReject(42, "/bin/cat", filter, skip_cmd, &extra_cmds));
}

TEST(TargetFilterTest, ExclusionPrioritised) {
  bool skip_cmd = false;
  base::FlatSet<std::string> extra_cmds;
  TargetFilter filter;
  filter.pids.insert(42);
  filter.exclude_pids.insert(42);
  filter.cmdlines.push_back("echo");
  filter.exclude_cmdlines.push_back("echo");

  EXPECT_TRUE(ShouldReject(42, "/bin/cat", filter, skip_cmd, &extra_cmds));
  EXPECT_TRUE(ShouldReject(100, "/bin/echo", filter, skip_cmd, &extra_cmds));
}

TEST(TargetFilterTest, ProcessSharding) {
  {
    bool skip_cmd = false;
    base::FlatSet<std::string> extra_cmds;
    TargetFilter filter;
    filter.process_sharding =
        ProcessSharding{/*shard_count=*/4, /*chosen_shard=*/1};

    EXPECT_FALSE(ShouldReject(1, "/bin/echo", filter, skip_cmd, &extra_cmds));
    EXPECT_FALSE(ShouldReject(41, "/bin/echo", filter, skip_cmd, &extra_cmds));

    EXPECT_TRUE(ShouldReject(0, "/bin/echo", filter, skip_cmd, &extra_cmds));
    EXPECT_TRUE(ShouldReject(42, "/bin/echo", filter, skip_cmd, &extra_cmds));
  }
  {
    // as above but with an explicit exclude_pid
    bool skip_cmd = false;
    base::FlatSet<std::string> extra_cmds;
    TargetFilter filter;
    filter.exclude_pids.insert(41);
    filter.process_sharding =
        ProcessSharding{/*shard_count=*/4, /*chosen_shard=*/1};

    EXPECT_FALSE(ShouldReject(1, "/bin/echo", filter, skip_cmd, &extra_cmds));

    // explicit exclusion applies even if pid is in the accepted shard
    EXPECT_TRUE(ShouldReject(41, "/bin/echo", filter, skip_cmd, &extra_cmds));
    EXPECT_TRUE(ShouldReject(42, "/bin/echo", filter, skip_cmd, &extra_cmds));
  }
}

TEST(TargetFilterTest, AdditionalCmdlines) {
  bool skip_cmd = false;
  base::FlatSet<std::string> extra_cmds;
  TargetFilter filter;
  filter.additional_cmdline_count = 2;

  // first two distinct cmdlines remembered and allowed:
  EXPECT_FALSE(ShouldReject(42, "/bin/echo", filter, skip_cmd, &extra_cmds));
  EXPECT_FALSE(ShouldReject(43, "/bin/echo", filter, skip_cmd, &extra_cmds));
  EXPECT_FALSE(ShouldReject(44, "/bin/cat", filter, skip_cmd, &extra_cmds));

  // further cmdlines rejected:
  EXPECT_TRUE(ShouldReject(45, "/bin/top", filter, skip_cmd, &extra_cmds));

  // remembered cmdlines still allowed:
  EXPECT_FALSE(ShouldReject(46, "/bin/echo", filter, skip_cmd, &extra_cmds));

  EXPECT_EQ(extra_cmds.size(), 2u);
  EXPECT_EQ(extra_cmds.count("/bin/echo"), 1u);
  EXPECT_EQ(extra_cmds.count("/bin/cat"), 1u);
  EXPECT_EQ(extra_cmds.count("/bin/top"), 0u);
}

TEST(SampledAddressMappingTest, InternUnwoundMappingPreservesLoadBias) {
  GlobalCallstackTrie trie;
  UnwoundMapping m1;
  m1.map_name = "/data/app/base.vdex";
  m1.map_offset = 0x2000;
  m1.map_start = 0x7000100000ULL;
  m1.map_end = 0x7000110000ULL;
  m1.map_load_bias = 0x1000;

  UnwoundMapping m2 = m1;
  m2.map_load_bias = 0;

  Interned<Mapping> i1 = trie.InternMapping(m1);
  Interned<Mapping> i2 = trie.InternMapping(m2);
  EXPECT_NE(i1.id(), i2.id());
  EXPECT_EQ(i1.data().load_bias, 0x1000u);
  EXPECT_EQ(i2.data().load_bias, 0u);
  ASSERT_EQ(i1.data().path_components.size(), 3u);
  EXPECT_EQ(i1.data().path_components[0].data(), "data");
  EXPECT_EQ(i1.data().path_components[1].data(), "app");
  EXPECT_EQ(i1.data().path_components[2].data(), "base.vdex");
}

TEST(LooksLikeKernelThreadTest, UnwindSkipWithSampleAddress) {
  EventConfig cfg = CreateSampleAddressEventConfig(
      protos::gen::PerfEventConfig::UNWIND_SKIP,
      /*kernel_frames=*/false, /*sample_address=*/true);

  auto check = [&](pid_t pid, uint16_t cpu_mode, uint64_t addr, bool cmdline_ok,
                   const std::string& cmdline_val, bool* cmdline_called) {
    ParsedSample sample;
    sample.common.pid = pid;
    sample.common.cpu_mode = cpu_mode;
    sample.common.addr = addr;
    *cmdline_called = false;
    return PerfProducer::LooksLikeKernelThread(sample, cfg,
                                               [&](pid_t, std::string* out) {
                                                 *cmdline_called = true;
                                                 *out = cmdline_val;
                                                 return cmdline_ok;
                                               });
  };

  bool cmdline_called = false;
  // pid <= 0 (swapper) is always a kernel thread.
  EXPECT_TRUE(check(0, PERF_RECORD_MISC_KERNEL, 0, true, "", &cmdline_called));
  EXPECT_FALSE(cmdline_called);

  // MODE_USER or a userspace VA proves userspace without reading cmdline.
  EXPECT_FALSE(check(42, PERF_RECORD_MISC_USER, 0, false, "", &cmdline_called));
  EXPECT_FALSE(cmdline_called);

  const CpuArch arch = CurrentCpuArch();
  const uint64_t kUserVa =
      arch == CpuArch::ARM64 ? ((0xb4ULL << 56) | 0x7000101000ULL)
      : (arch == CpuArch::ARM || arch == CpuArch::X86) ? 0x70101000ULL
                                                       : 0x00007000101000ULL;
  EXPECT_FALSE(
      check(42, PERF_RECORD_MISC_KERNEL, kUserVa, false, "", &cmdline_called));
  EXPECT_FALSE(cmdline_called);

  // Otherwise fall back to /proc/<pid>/cmdline.
  EXPECT_FALSE(check(42, PERF_RECORD_MISC_KERNEL, 0, true, "/system/bin/app",
                     &cmdline_called));
  EXPECT_TRUE(cmdline_called);
  EXPECT_TRUE(check(42, PERF_RECORD_MISC_KERNEL, 0xffffffff80001000ULL, false,
                    "", &cmdline_called));
  EXPECT_TRUE(cmdline_called);
  EXPECT_TRUE(check(42, PERF_RECORD_MISC_KERNEL, 0, true, "", &cmdline_called));
  EXPECT_TRUE(cmdline_called);
}

TEST(LooksLikeKernelThreadTest, CallstackModesUnchanged) {
  auto noop_cmdline = [](pid_t, std::string*) { return false; };
  {
    EventConfig cfg = CreateSampleAddressEventConfig(
        protos::gen::PerfEventConfig::UNWIND_DWARF,
        /*kernel_frames=*/false, /*sample_address=*/true);
    ParsedSample sample;
    sample.common.pid = 42;
    sample.common.cpu_mode = PERF_RECORD_MISC_USER;
    EXPECT_TRUE(PerfProducer::LooksLikeKernelThread(sample, cfg, noop_cmdline));
    sample.regs.emplace(CurrentCpuArch());
    EXPECT_FALSE(
        PerfProducer::LooksLikeKernelThread(sample, cfg, noop_cmdline));
  }
  {
    EventConfig cfg = CreateSampleAddressEventConfig(
        protos::gen::PerfEventConfig::UNWIND_KERNEL_FRAME_POINTER,
        /*kernel_frames=*/true, /*sample_address=*/true);
    ParsedSample sample;
    sample.common.pid = 42;
    sample.kernel_ips = {PERF_CONTEXT_KERNEL, 0xffffffc010001000ULL};
    EXPECT_TRUE(PerfProducer::LooksLikeKernelThread(sample, cfg, noop_cmdline));
    sample.kernel_ips.push_back(PERF_CONTEXT_USER);
    EXPECT_FALSE(
        PerfProducer::LooksLikeKernelThread(sample, cfg, noop_cmdline));
  }
}

TEST(PerfProducerEmitSampleTest, SampledAddressAndCallstackGating) {
  base::TestTaskRunner task_runner;
  DirectDescriptorGetter proc_fd_getter;
  PerfProducer producer(&proc_fd_getter, &task_runner);

  auto writer1 = std::make_unique<TraceWriterForTesting>();
  TraceWriterForTesting* tw1 = writer1.get();
  constexpr DataSourceInstanceID kDsAddressOnly = 1;
  PerfProducerForTesting::AddDataSource(
      &producer, kDsAddressOnly,
      CreateSampleAddressEventConfig(protos::gen::PerfEventConfig::UNWIND_SKIP,
                                     /*kernel_frames=*/false,
                                     /*sample_address=*/true),
      std::move(writer1));

  auto writer2 = std::make_unique<TraceWriterForTesting>();
  TraceWriterForTesting* tw2 = writer2.get();
  constexpr DataSourceInstanceID kDsDwarf = 2;
  PerfProducerForTesting::AddDataSource(
      &producer, kDsDwarf,
      CreateSampleAddressEventConfig(protos::gen::PerfEventConfig::UNWIND_DWARF,
                                     /*kernel_frames=*/false,
                                     /*sample_address=*/false),
      std::move(writer2));

  auto shared_mapping = std::make_shared<UnwoundMapping>();
  shared_mapping->map_name = "/data/app/base.vdex";
  shared_mapping->map_offset = 0x2000;
  shared_mapping->map_start = 0x7000100000ULL;
  shared_mapping->map_end = 0x7000110000ULL;

  auto emit_addr_sample = [&](uint64_t ts, uint64_t offset) {
    CompletedSample sample;
    sample.common.cpu = 0;
    sample.common.pid = 100;
    sample.common.tid = 100;
    sample.common.cpu_mode = PERF_RECORD_MISC_KERNEL;
    sample.common.timestamp = ts;
    sample.common.timebase_count = 1;
    sample.sampled_address = ResolvedAddress{shared_mapping, offset};
    PerfProducerForTesting::EmitSample(&producer, kDsAddressOnly,
                                       std::move(sample));
  };

  // Sample 1 emits the mapping and pins it; sample 2 reuses the IID.
  emit_addr_sample(1000, 0x1000);
  emit_addr_sample(2000, 0x3000);
  EXPECT_EQ(PerfProducerForTesting::RetainedSampledMappingCount(producer,
                                                                kDsAddressOnly),
            1u);

  // ClearIncrementalState drops the pin so sample 3 emits a fresh IID.
  producer.ClearIncrementalState(&kDsAddressOnly, 1);
  EXPECT_EQ(PerfProducerForTesting::RetainedSampledMappingCount(producer,
                                                                kDsAddressOnly),
            0u);
  emit_addr_sample(3000, 0x5000);
  EXPECT_EQ(PerfProducerForTesting::RetainedSampledMappingCount(producer,
                                                                kDsAddressOnly),
            1u);

  std::vector<protos::gen::TracePacket> packets1 = tw1->GetAllTracePackets();
  // [0]=s1, [1]=s2, [2]=defaults, [3]=fixed internings, [4]=s3.
  ASSERT_EQ(packets1.size(), 5u);
  const auto& p0 = packets1[0];
  const auto& p1 = packets1[1];
  const auto& p4 = packets1[4];
  EXPECT_FALSE(p0.perf_sample().has_callstack_iid());
  EXPECT_GT(p0.perf_sample().sampled_address_mapping_iid(), 0u);
  EXPECT_EQ(p0.perf_sample().sampled_address_mapping_offset(), 0x1000u);
  ASSERT_EQ(p0.interned_data().mappings_size(), 1);
  EXPECT_EQ(p0.interned_data().mappings()[0].iid(),
            p0.perf_sample().sampled_address_mapping_iid());

  EXPECT_FALSE(p1.perf_sample().has_callstack_iid());
  EXPECT_EQ(p1.perf_sample().sampled_address_mapping_iid(),
            p0.perf_sample().sampled_address_mapping_iid());
  EXPECT_EQ(p1.perf_sample().sampled_address_mapping_offset(), 0x3000u);
  EXPECT_EQ(p1.interned_data().mappings_size(), 0);

  EXPECT_NE(p4.perf_sample().sampled_address_mapping_iid(),
            p0.perf_sample().sampled_address_mapping_iid());
  ASSERT_EQ(p4.interned_data().mappings_size(), 1);
  EXPECT_EQ(p4.interned_data().mappings()[0].iid(),
            p4.perf_sample().sampled_address_mapping_iid());

  // With callstacks enabled, empty frames still emit root callstack_iid == 1,
  // and frame + sampled_address on the same mapping share one interned entry.
  CompletedSample empty_sample;
  empty_sample.common.cpu_mode = PERF_RECORD_MISC_USER;
  empty_sample.common.timestamp = 4000;
  PerfProducerForTesting::EmitSample(&producer, kDsDwarf,
                                     std::move(empty_sample));

  CompletedSample joint_sample;
  joint_sample.common.cpu_mode = PERF_RECORD_MISC_KERNEL;
  joint_sample.common.timestamp = 5000;
  FrameData frame{};
  frame.rel_pc = 0x400;
  frame.function_name = "FaultingFunc";
  frame.map_info = shared_mapping;
  joint_sample.frames.push_back(std::move(frame));
  joint_sample.build_ids.push_back("");
  joint_sample.sampled_address = ResolvedAddress{shared_mapping, 0x2000};
  PerfProducerForTesting::EmitSample(&producer, kDsDwarf,
                                     std::move(joint_sample));

  std::vector<protos::gen::TracePacket> packets2 = tw2->GetAllTracePackets();
  ASSERT_EQ(packets2.size(), 2u);
  EXPECT_TRUE(packets2[0].perf_sample().has_callstack_iid());
  EXPECT_EQ(packets2[0].perf_sample().callstack_iid(), 1u);
  ASSERT_EQ(packets2[1].interned_data().mappings_size(), 1);
  EXPECT_EQ(packets2[1].perf_sample().sampled_address_mapping_iid(),
            packets2[1].interned_data().mappings()[0].iid());
  EXPECT_GT(packets2[1].perf_sample().callstack_iid(), 1u);
  EXPECT_EQ(packets2[1].perf_sample().sampled_address_mapping_offset(),
            0x2000u);
}

}  // namespace
}  // namespace profiling
}  // namespace perfetto
