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

#include "src/traced/probes/ps/process_stats_data_source.h"

#include <dirent.h>
#include <unistd.h>

#include <memory>

#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/temp_file.h"
#include "perfetto/tracing/core/data_source_config.h"
#include "src/base/test/test_task_runner.h"
#include "src/tracing/core/trace_writer_for_testing.h"
#include "test/gtest_and_gmock.h"

#include "protos/perfetto/config/process_stats/process_stats_config.gen.h"
#include "protos/perfetto/trace/ps/process_stats.gen.h"
#include "protos/perfetto/trace/ps/process_tree.gen.h"

using ::perfetto::protos::gen::ProcessStatsConfig;
using ::testing::_;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::Mock;
using ::testing::Return;
using ::testing::Truly;

namespace perfetto {
namespace {

std::string ToProcStatString(uint64_t utime_ticks,
                             uint64_t stime_ticks,
                             uint64_t starttime_ticks) {
  return base::StackString<512>{
      "9346 (comm) S 9245 9245 9245 0 -1 4194304 1006608 10781 8130 5 %" PRIu64
      " %" PRIu64 " 115 25 20 0 15 0 %" PRIu64
      " 1206684979200 7065 18446744073709551615 94632071671808 94632198091600 "
      "140725574671488 0 0 0 0 2 4608 0 0 0 17 3 0 0 0 0 0 94632203476992 "
      "94632203968624 94632219561984 140725574677889 140725574678594 "
      "140725574678594 140725574680553 0",
      utime_ticks, stime_ticks, starttime_ticks}
      .ToStdString();
}

static constexpr char kKthreadStatus[] = R"(
Name:	kthreadd
Umask:	0000
State:	S (sleeping)
Tgid:	2
Ngid:	0
Pid:	2
PPid:	0
TracerPid:	0
Uid:	0	0	0	0
Gid:	0	0	0	0
FDSize:	64
Groups:	 
NStgid:	2
NSpid:	2
NSpgid:	0
NSsid:	0
Kthread:	1
Threads:	1
)";  // rest of the fields truncated

uint64_t NsPerClockTick() {
  int64_t tickrate = sysconf(_SC_CLK_TCK);
  PERFETTO_CHECK(tickrate > 0);
  return 1'000'000'000ULL / static_cast<uint64_t>(tickrate);
}

class TestProcessStatsDataSource : public ProcessStatsDataSource {
 public:
  TestProcessStatsDataSource(base::TaskRunner* task_runner,
                             TracingSessionID id,
                             std::unique_ptr<TraceWriter> writer,
                             const DataSourceConfig& config)
      : ProcessStatsDataSource(task_runner, id, std::move(writer), config) {}

  MOCK_METHOD(const char*, GetProcMountpoint, (), (override));
  MOCK_METHOD(base::ScopedDir, OpenProcDir, (), (override));
  MOCK_METHOD(std::string, ReadProcPidFile, (int32_t pid, const std::string&));

  void ReadProcPidFile(int32_t pid,
                       const char* file,
                       std::string* out) override {
    *out = ReadProcPidFile(pid, std::string(file));
  }
};

class ProcessStatsDataSourceTest : public ::testing::Test {
 protected:
  ProcessStatsDataSourceTest() {}

  std::unique_ptr<TestProcessStatsDataSource> GetProcessStatsDataSource(
      const DataSourceConfig& cfg) {
    auto writer = std::make_unique<TraceWriterForTesting>();
    writer_raw_ = writer.get();
    return std::make_unique<TestProcessStatsDataSource>(&task_runner_, 0,
                                                        std::move(writer), cfg);
  }

  base::TestTaskRunner task_runner_;
  TraceWriterForTesting* writer_raw_;
};

TEST_F(ProcessStatsDataSourceTest, WriteOnceProcess) {
  auto data_source = GetProcessStatsDataSource(DataSourceConfig());
  EXPECT_CALL(*data_source, ReadProcPidFile(42, "status"))
      .WillOnce(Return(
          "Name: foo\nTgid:\t42\nPid:   42\nPPid:  17\nUid:  43 44 45 56\n"));
  EXPECT_CALL(*data_source, ReadProcPidFile(42, "cmdline"))
      .WillOnce(Return(std::string("foo\0bar\0baz\0", 12)));

  data_source->OnPids({42});

  auto trace = writer_raw_->GetAllTracePackets();
  ASSERT_EQ(trace.size(), 1u);
  auto ps_tree = trace[0].process_tree();
  ASSERT_EQ(ps_tree.processes_size(), 1);
  auto process = ps_tree.processes()[0];

  ASSERT_EQ(process.pid(), 42);
  ASSERT_EQ(process.ppid(), 17);
  ASSERT_EQ(process.uid(), 43);
  ASSERT_THAT(process.cmdline(), ElementsAreArray({"foo", "bar", "baz"}));

  // Added in perfetto v50:
  EXPECT_FALSE(process.is_kthread());
  EXPECT_FALSE(process.cmdline_is_comm());
}

// Regression test for b/147438623.
TEST_F(ProcessStatsDataSourceTest, NonNulTerminatedCmdline) {
  auto data_source = GetProcessStatsDataSource(DataSourceConfig());
  EXPECT_CALL(*data_source, ReadProcPidFile(42, "status"))
      .WillOnce(Return(
          "Name: foo\nTgid:\t42\nPid:   42\nPPid:  17\nUid:  43 44 45 56\n"));
  EXPECT_CALL(*data_source, ReadProcPidFile(42, "cmdline"))
      .WillOnce(Return(std::string("surfaceflinger", 14)));

  data_source->OnPids({42});

  auto trace = writer_raw_->GetAllTracePackets();
  ASSERT_EQ(trace.size(), 1u);
  auto ps_tree = trace[0].process_tree();
  ASSERT_EQ(ps_tree.processes_size(), 1);
  auto first_process = ps_tree.processes()[0];
  ASSERT_THAT(first_process.cmdline(), ElementsAreArray({"surfaceflinger"}));
}

TEST_F(ProcessStatsDataSourceTest, DontRescanCachedPIDsAndTIDs) {
  // assertion helpers
  auto expected_process = [](int pid) {
    return [pid](const protos::gen::ProcessTree::Process& process) {
      return process.pid() == pid && process.cmdline_size() > 0 &&
             process.cmdline()[0] == "proc_" + std::to_string(pid);
    };
  };
  auto expected_thread = [](int tid) {
    return [tid](const protos::gen::ProcessTree::Thread& thread) {
      return thread.tid() == tid && thread.tgid() == tid / 10 * 10 &&
             thread.name() == "thread_" + std::to_string(tid);
    };
  };

  DataSourceConfig ds_config;
  ProcessStatsConfig cfg;
  cfg.set_record_thread_names(true);
  ds_config.set_process_stats_config_raw(cfg.SerializeAsString());
  auto data_source = GetProcessStatsDataSource(ds_config);
  for (int p : {10, 11, 12, 20, 21, 22, 30, 31, 32}) {
    EXPECT_CALL(*data_source, ReadProcPidFile(p, "status"))
        .WillOnce([](int32_t pid, const std::string&) {
          int32_t tgid = (pid / 10) * 10;
          return "Name: \tthread_" + std::to_string(pid) +
                 "\nTgid:  " + std::to_string(tgid) +
                 "\nPid:   " + std::to_string(pid) + "\nPPid:  1\n";
        });
    if (p % 10 == 0) {
      std::string proc_name = "proc_" + std::to_string(p);
      proc_name.resize(proc_name.size() + 1);  // Add a trailing \0.
      EXPECT_CALL(*data_source, ReadProcPidFile(p, "cmdline"))
          .WillOnce(Return(proc_name));
    }
  }

  data_source->OnPids({10, 11, 12, 20, 21, 22, 10, 20, 11, 21});
  data_source->OnPids({30});
  data_source->OnPids({10, 30, 10, 31, 32});

  // check written contents
  auto trace = writer_raw_->GetAllTracePackets();
  EXPECT_EQ(trace.size(), 3u);

  // first packet - two unique processes, each with its main thread, plus four
  // non-main threads.
  auto ps_tree = trace[0].process_tree();
  EXPECT_THAT(ps_tree.processes(),
              UnorderedElementsAre(Truly(expected_process(10)),
                                   Truly(expected_process(20))));
  EXPECT_THAT(ps_tree.threads(),
              UnorderedElementsAre(
                  Truly(expected_thread(10)), Truly(expected_thread(11)),
                  Truly(expected_thread(12)), Truly(expected_thread(20)),
                  Truly(expected_thread(21)), Truly(expected_thread(22))));

  // second packet - one new process, plus its main thread
  ps_tree = trace[1].process_tree();
  EXPECT_THAT(ps_tree.processes(),
              UnorderedElementsAre(Truly(expected_process(30))));
  EXPECT_THAT(ps_tree.threads(),
              UnorderedElementsAre(Truly(expected_thread(30))));

  // third packet - two threads that haven't been seen before
  ps_tree = trace[2].process_tree();
  EXPECT_EQ(ps_tree.processes_size(), 0);
  EXPECT_THAT(ps_tree.threads(),
              UnorderedElementsAre(Truly(expected_thread(31)),
                                   Truly(expected_thread(32))));
}

TEST_F(ProcessStatsDataSourceTest, IncrementalStateClear) {
  auto data_source = GetProcessStatsDataSource(DataSourceConfig());
  EXPECT_CALL(*data_source, ReadProcPidFile(42, "status"))
      .WillOnce(Return("Name: foo\nTgid:\t42\nPid:   42\nPPid:  17\n"));
  EXPECT_CALL(*data_source, ReadProcPidFile(42, "cmdline"))
      .WillOnce(Return(std::string("first_cmdline\0", 14)));

  data_source->OnPids({42});

  {
    auto trace = writer_raw_->GetAllTracePackets();
    ASSERT_EQ(trace.size(), 1u);
    auto packet = trace[0];
    // First packet in the trace has no previous state, so the clear marker is
    // emitted.
    ASSERT_TRUE(packet.incremental_state_cleared());

    auto ps_tree = packet.process_tree();
    ASSERT_EQ(ps_tree.processes_size(), 1);
    ASSERT_EQ(ps_tree.processes()[0].pid(), 42);
    ASSERT_EQ(ps_tree.processes()[0].ppid(), 17);
    ASSERT_THAT(ps_tree.processes()[0].cmdline(),
                ElementsAreArray({"first_cmdline"}));
  }

  // Look up the same pid, which shouldn't be re-emitted.
  Mock::VerifyAndClearExpectations(data_source.get());
  EXPECT_CALL(*data_source, ReadProcPidFile(42, "status")).Times(0);
  EXPECT_CALL(*data_source, ReadProcPidFile(42, "cmdline")).Times(0);

  data_source->OnPids({42});

  {
    auto trace = writer_raw_->GetAllTracePackets();
    ASSERT_EQ(trace.size(), 1u);
  }

  // Invalidate incremental state, and look up the same pid again, which should
  // re-emit the proc tree info.
  Mock::VerifyAndClearExpectations(data_source.get());
  EXPECT_CALL(*data_source, ReadProcPidFile(42, "status"))
      .WillOnce(Return("Name: foo\nTgid:\t42\nPid:   42\nPPid:  18\n"));
  EXPECT_CALL(*data_source, ReadProcPidFile(42, "cmdline"))
      .WillOnce(Return(std::string("second_cmdline\0", 15)));

  data_source->ClearIncrementalState();
  data_source->OnPids({42});

  {
    // Second packet with new proc information.
    auto trace = writer_raw_->GetAllTracePackets();
    ASSERT_EQ(trace.size(), 2u);
    auto packet = trace[1];
    ASSERT_TRUE(packet.incremental_state_cleared());

    auto ps_tree = packet.process_tree();
    ASSERT_EQ(ps_tree.processes_size(), 1);
    ASSERT_EQ(ps_tree.processes()[0].pid(), 42);
    ASSERT_EQ(ps_tree.processes()[0].ppid(), 18);
    ASSERT_THAT(ps_tree.processes()[0].cmdline(),
                ElementsAreArray({"second_cmdline"}));
  }
}

TEST_F(ProcessStatsDataSourceTest, RenamePids) {
  // assertion helpers
  auto expected_old_process = [](int pid) {
    return [pid](protos::gen::ProcessTree::Process process) {
      return process.pid() == pid && process.cmdline_size() > 0 &&
             process.cmdline()[0] == "proc_" + std::to_string(pid);
    };
  };
  auto expected_new_process = [](int pid) {
    return [pid](protos::gen::ProcessTree::Process process) {
      return process.pid() == pid && process.cmdline_size() > 0 &&
             process.cmdline()[0] == "new_" + std::to_string(pid);
    };
  };
  // Without record_thread_names
  auto expected_main_thread = [](int pid) {
    return [pid](const protos::gen::ProcessTree::Thread& thread) {
      return thread.tid() == pid && thread.tgid() == pid && !thread.has_name();
    };
  };

  DataSourceConfig config;
  auto data_source = GetProcessStatsDataSource(config);
  for (int p : {10, 20}) {
    EXPECT_CALL(*data_source, ReadProcPidFile(p, "status"))
        .WillRepeatedly([](int32_t pid, const std::string&) {
          return "Name: \tthread_" + std::to_string(pid) +
                 "\nTgid:  " + std::to_string(pid) +
                 "\nPid:   " + std::to_string(pid) + "\nPPid:  1\n";
        });

    std::string old_proc_name = "proc_" + std::to_string(p);
    old_proc_name.resize(old_proc_name.size() + 1);  // Add a trailing \0.

    std::string new_proc_name = "new_" + std::to_string(p);
    new_proc_name.resize(new_proc_name.size() + 1);  // Add a trailing \0.
    EXPECT_CALL(*data_source, ReadProcPidFile(p, "cmdline"))
        .WillOnce(Return(old_proc_name))
        .WillOnce(Return(new_proc_name));
  }

  data_source->OnPids({10, 20});
  data_source->OnRenamePids({10});
  data_source->OnPids({10, 20});
  data_source->OnRenamePids({20});
  data_source->OnPids({10, 20});

  // check written contents
  auto trace = writer_raw_->GetAllTracePackets();
  EXPECT_EQ(trace.size(), 3u);

  // first packet - two unique processes, each with its main thread
  auto ps_tree = trace[0].process_tree();
  EXPECT_THAT(ps_tree.processes(),
              UnorderedElementsAre(Truly(expected_old_process(10)),
                                   Truly(expected_old_process(20))));
  EXPECT_THAT(ps_tree.threads(),
              UnorderedElementsAre(Truly(expected_main_thread(10)),
                                   Truly(expected_main_thread(20))));

  // second packet - one renamed process, plus its main thread
  ps_tree = trace[1].process_tree();
  EXPECT_THAT(ps_tree.processes(),
              UnorderedElementsAre(Truly(expected_new_process(10))));
  EXPECT_THAT(ps_tree.threads(),
              UnorderedElementsAre(Truly(expected_main_thread(10))));

  // third packet - one renamed process, plus its main thread
  ps_tree = trace[2].process_tree();
  EXPECT_THAT(ps_tree.processes(),
              UnorderedElementsAre(Truly(expected_new_process(20))));
  EXPECT_THAT(ps_tree.threads(),
              UnorderedElementsAre(Truly(expected_main_thread(20))));
}

TEST_F(ProcessStatsDataSourceTest, ProcessStats) {
  DataSourceConfig ds_config;
  ProcessStatsConfig cfg;
  cfg.set_proc_stats_poll_ms(1);
  cfg.set_resolve_process_fds(true);
  cfg.set_record_process_runtime(true);
  cfg.set_record_process_dmabuf_rss(true);
  cfg.add_quirks(ProcessStatsConfig::DISABLE_ON_DEMAND);
  ds_config.set_process_stats_config_raw(cfg.SerializeAsString());
  auto data_source = GetProcessStatsDataSource(ds_config);

  // Populate a fake /proc/ directory.
  auto fake_proc = base::TempDir::Create();
  const int kPids[] = {1, 2};
  const uint64_t kFds[] = {5u, 7u};
  const char kDevice[] = "/dev/dummy";
  std::vector<std::string> dirs_to_delete;
  std::vector<std::string> links_to_delete;
  for (int pid : kPids) {
    base::StackString<256> path("%s/%d", fake_proc.path().c_str(), pid);
    dirs_to_delete.push_back(path.ToStdString());
    EXPECT_EQ(mkdir(path.c_str(), 0755), 0)
        << "mkdir('" << path.c_str() << "') failed";

    base::StackString<256> path_fd("%s/fd", path.c_str());
    dirs_to_delete.push_back(path_fd.ToStdString());
    EXPECT_EQ(mkdir(path_fd.c_str(), 0755), 0)
        << "mkdir('" << path_fd.c_str() << "') failed";

    for (auto fd : kFds) {
      base::StackString<256> link("%s/%" PRIu64, path_fd.c_str(), fd);
      links_to_delete.push_back(link.ToStdString());
      EXPECT_EQ(symlink(kDevice, link.c_str()), 0)
          << "symlink('" << kDevice << "','" << link.c_str() << "') failed";
    }
  }

  auto checkpoint = task_runner_.CreateCheckpoint("all_done");

  const std::string& fake_proc_path = fake_proc.path();
  EXPECT_CALL(*data_source, OpenProcDir()).WillRepeatedly([&fake_proc_path] {
    return base::ScopedDir(opendir(fake_proc_path.c_str()));
  });
  EXPECT_CALL(*data_source, GetProcMountpoint())
      .WillRepeatedly([&fake_proc_path] { return fake_proc_path.c_str(); });

  const int kNumIters = 4;
  int iter = 0;
  for (int pid : kPids) {
    EXPECT_CALL(*data_source, ReadProcPidFile(pid, "status"))
        .WillRepeatedly([&iter](int32_t p, const std::string&) {
          return base::StackString<1024>{
              "Name:	pid_10\nVmSize:	 %d kB\nVmRSS:\t%d  kB\n",
              p * 100 + iter * 10 + 1, p * 100 + iter * 10 + 2}
              .ToStdString();
        });

    EXPECT_CALL(*data_source, ReadProcPidFile(pid, "dmabuf_rss"))
        .WillRepeatedly([](int32_t, const std::string&) {
          return base::StackString<1024>{"%d\n", getpagesize()}.ToStdString();
        });

    // By default scan_smaps_rollup is off and /proc/<pid>/smaps_rollup
    // shouldn't be read.
    EXPECT_CALL(*data_source, ReadProcPidFile(pid, "smaps_rollup")).Times(0);

    EXPECT_CALL(*data_source, ReadProcPidFile(pid, "stat"))
        .WillRepeatedly([&iter](int32_t p, const std::string&) {
          return ToProcStatString(static_cast<uint64_t>(p * 100 + iter * 10),
                                  static_cast<uint64_t>(p * 200 + iter * 20),
                                  /*starttime_ticks=*/0);
        });

    EXPECT_CALL(*data_source, ReadProcPidFile(pid, "oom_score_adj"))
        .WillRepeatedly(
            [checkpoint, kPids, &iter](int32_t inner_pid, const std::string&) {
              auto oom_score = inner_pid * 100 + iter * 10 + 3;
              if (inner_pid == kPids[base::ArraySize(kPids) - 1]) {
                if (++iter == kNumIters)
                  checkpoint();
              }
              return std::to_string(oom_score);
            });
  }

  data_source->Start();
  task_runner_.RunUntilCheckpoint("all_done");
  data_source->Flush(1 /* FlushRequestId */, []() {});

  std::vector<protos::gen::ProcessStats::Process> processes;
  auto trace = writer_raw_->GetAllTracePackets();
  for (const auto& packet : trace) {
    for (const auto& process : packet.process_stats().processes()) {
      processes.push_back(process);
    }
  }
  ASSERT_EQ(processes.size(), kNumIters * base::ArraySize(kPids));
  iter = 0;
  for (const auto& proc_counters : processes) {
    int32_t pid = proc_counters.pid();
    EXPECT_EQ(static_cast<int>(proc_counters.vm_size_kb()),
              pid * 100 + iter * 10 + 1);
    EXPECT_EQ(static_cast<int>(proc_counters.vm_rss_kb()),
              pid * 100 + iter * 10 + 2);
    EXPECT_EQ(static_cast<int>(proc_counters.oom_score_adj()),
              pid * 100 + iter * 10 + 3);
    EXPECT_EQ(proc_counters.fds().size(), base::ArraySize(kFds));
    for (const auto& fd_path : proc_counters.fds()) {
      EXPECT_THAT(kFds, Contains(fd_path.fd()));
      EXPECT_EQ(fd_path.path(), kDevice);
    }
    EXPECT_EQ(proc_counters.runtime_user_mode(),
              static_cast<uint64_t>(pid * 100 + iter * 10) * NsPerClockTick());
    EXPECT_EQ(proc_counters.runtime_kernel_mode(),
              static_cast<uint64_t>(pid * 200 + iter * 20) * NsPerClockTick());
    if (pid == kPids[base::ArraySize(kPids) - 1]) {
      iter++;
    }
  }

  // Cleanup |fake_proc|. TempDir checks that the directory is empty.
  for (auto path = links_to_delete.rbegin(); path != links_to_delete.rend();
       path++)
    unlink(path->c_str());
  for (auto path = dirs_to_delete.rbegin(); path != dirs_to_delete.rend();
       path++)
    base::Rmdir(*path);
}

TEST_F(ProcessStatsDataSourceTest, CacheProcessStats) {
  DataSourceConfig ds_config;
  ProcessStatsConfig cfg;
  cfg.set_proc_stats_poll_ms(105);
  cfg.set_proc_stats_cache_ttl_ms(220);
  cfg.add_quirks(ProcessStatsConfig::DISABLE_ON_DEMAND);
  ds_config.set_process_stats_config_raw(cfg.SerializeAsString());
  auto data_source = GetProcessStatsDataSource(ds_config);

  // Populate a fake /proc/ directory.
  auto fake_proc = base::TempDir::Create();
  const int kPid = 1;

  base::StackString<256> path("%s/%d", fake_proc.path().c_str(), kPid);
  mkdir(path.c_str(), 0755);

  auto checkpoint = task_runner_.CreateCheckpoint("all_done");

  EXPECT_CALL(*data_source, OpenProcDir()).WillRepeatedly([&fake_proc] {
    return base::ScopedDir(opendir(fake_proc.path().c_str()));
  });

  const int kNumIters = 4;
  int iter = 0;
  EXPECT_CALL(*data_source, ReadProcPidFile(kPid, "status"))
      .WillRepeatedly([checkpoint](int32_t p, const std::string&) {
        base::StackString<1024> ret(
            "Name:	pid_10\nVmSize:	 %d kB\nVmRSS:\t%d  kB\n", p * 100 + 1,
            p * 100 + 2);
        return ret.ToStdString();
      });

  EXPECT_CALL(*data_source, ReadProcPidFile(kPid, "dmabuf_rss"))
      .WillRepeatedly([checkpoint](int32_t, const std::string&) {
        return base::StackString<1024>{"%d\n", getpagesize()}.ToStdString();
      });

  EXPECT_CALL(*data_source, ReadProcPidFile(kPid, "oom_score_adj"))
      .WillRepeatedly(
          [checkpoint, &iter](int32_t inner_pid, const std::string&) {
            if (++iter == kNumIters)
              checkpoint();
            return std::to_string(inner_pid * 100);
          });

  data_source->Start();
  task_runner_.RunUntilCheckpoint("all_done");
  data_source->Flush(1 /* FlushRequestId */, []() {});

  std::vector<protos::gen::ProcessStats::Process> processes;
  auto trace = writer_raw_->GetAllTracePackets();
  for (const auto& packet : trace) {
    for (const auto& process : packet.process_stats().processes()) {
      processes.push_back(process);
    }
  }
  // We should get two counter events because:
  // a) emissions happen at 0ms, 105ms, 210ms, 315ms
  // b) clear events happen at 220ms, 440ms...
  // Therefore, we should see the emissions at 0ms and 315ms.
  ASSERT_EQ(processes.size(), 2u);
  for (const auto& proc_counters : processes) {
    ASSERT_EQ(proc_counters.pid(), kPid);
    ASSERT_EQ(static_cast<int>(proc_counters.vm_size_kb()), kPid * 100 + 1);
    ASSERT_EQ(static_cast<int>(proc_counters.vm_rss_kb()), kPid * 100 + 2);
    ASSERT_EQ(static_cast<int>(proc_counters.oom_score_adj()), kPid * 100);
  }

  // Cleanup |fake_proc|. TempDir checks that the directory is empty.
  base::Rmdir(path.ToStdString());
}

TEST_F(ProcessStatsDataSourceTest, NamespacedProcess) {
  auto data_source = GetProcessStatsDataSource(DataSourceConfig());
  EXPECT_CALL(*data_source, ReadProcPidFile(42, "status"))
      .WillOnce(Return(
          "Name: foo\nTgid:\t42\nPid:   42\nPPid:  17\nNSpid:\t42\t2\n"));
  EXPECT_CALL(*data_source, ReadProcPidFile(42, "cmdline"))
      .WillOnce(Return(std::string("foo\0bar\0baz\0", 12)));

  EXPECT_CALL(*data_source, ReadProcPidFile(43, "status"))
      .WillOnce(Return(
          "Name: foo\nTgid:\t42\nPid:   43\nPPid:  17\nNSpid:\t43\t3\n"));

  // It's possible that OnPids() is called with a non-main thread seen before
  // the main thread for a process. When this happens, the data source will
  // WriteProcess(42) first, then emit the main thread (42), then
  // WriteThread(43).
  data_source->OnPids({43});
  data_source->OnPids({42});  // This will be a no-op.

  auto trace = writer_raw_->GetAllTracePackets();
  ASSERT_EQ(trace.size(), 1u);
  auto ps_tree = trace[0].process_tree();
  ASSERT_EQ(ps_tree.processes_size(), 1);
  auto first_process = ps_tree.processes()[0];
  ASSERT_EQ(first_process.pid(), 42);
  ASSERT_EQ(first_process.ppid(), 17);
  auto nspid = first_process.nspid();
  EXPECT_THAT(nspid, ElementsAre(2));

  // Main thread (42), followed by secondary thread (43).
  ASSERT_EQ(ps_tree.threads_size(), 2);
  auto main_thread = ps_tree.threads()[0];
  EXPECT_EQ(main_thread.tid(), 42);
  EXPECT_EQ(main_thread.tgid(), 42);
  EXPECT_THAT(main_thread.nstid(), ElementsAre(2));
  auto child_thread = ps_tree.threads()[1];
  EXPECT_EQ(child_thread.tid(), 43);
  EXPECT_EQ(child_thread.tgid(), 42);
  EXPECT_THAT(child_thread.nstid(), ElementsAre(3));
}

TEST_F(ProcessStatsDataSourceTest, ScanSmapsRollupIsOn) {
  DataSourceConfig ds_config;
  ProcessStatsConfig cfg;
  cfg.set_proc_stats_poll_ms(1);
  cfg.set_resolve_process_fds(true);
  cfg.set_scan_smaps_rollup(true);
  cfg.add_quirks(ProcessStatsConfig::DISABLE_ON_DEMAND);
  ds_config.set_process_stats_config_raw(cfg.SerializeAsString());
  auto data_source = GetProcessStatsDataSource(ds_config);

  // Populate a fake /proc/ directory.
  auto fake_proc = base::TempDir::Create();
  const int kPids[] = {1, 2};
  std::vector<std::string> dirs_to_delete;
  for (int pid : kPids) {
    base::StackString<256> path("%s/%d", fake_proc.path().c_str(), pid);
    dirs_to_delete.push_back(path.ToStdString());
    EXPECT_EQ(mkdir(path.c_str(), 0755), 0)
        << "mkdir('" << path.c_str() << "') failed";
  }

  auto checkpoint = task_runner_.CreateCheckpoint("all_done");
  const auto fake_proc_path = fake_proc.path();
  EXPECT_CALL(*data_source, OpenProcDir()).WillRepeatedly([&fake_proc_path] {
    return base::ScopedDir(opendir(fake_proc_path.c_str()));
  });
  EXPECT_CALL(*data_source, GetProcMountpoint())
      .WillRepeatedly([&fake_proc_path] { return fake_proc_path.c_str(); });

  const int kNumIters = 4;
  int iter = 0;
  for (int pid : kPids) {
    EXPECT_CALL(*data_source, ReadProcPidFile(pid, "status"))
        .WillRepeatedly([checkpoint, &iter](int32_t p, const std::string&) {
          base::StackString<1024> ret(
              "Name:	pid_10\nVmSize:	 %d kB\nVmRSS:\t%d  kB\n",
              p * 100 + iter * 10 + 1, p * 100 + iter * 10 + 2);
          return ret.ToStdString();
        });
    EXPECT_CALL(*data_source, ReadProcPidFile(pid, "dmabuf_rss"))
        .WillRepeatedly([](int32_t, const std::string&) {
          return base::StackString<1024>{"%d\n", getpagesize()}.ToStdString();
        });
    EXPECT_CALL(*data_source, ReadProcPidFile(pid, "smaps_rollup"))
        .WillRepeatedly([checkpoint, &iter](int32_t p, const std::string&) {
          base::StackString<1024> ret(
              "Name:	pid_10\nRss:	 %d kB\nPss:\t%d  kB\n",
              p * 100 + iter * 10 + 4, p * 100 + iter * 10 + 5);
          return ret.ToStdString();
        });

    EXPECT_CALL(*data_source, ReadProcPidFile(pid, "oom_score_adj"))
        .WillRepeatedly(
            [checkpoint, kPids, &iter](int32_t inner_pid, const std::string&) {
              auto oom_score = inner_pid * 100 + iter * 10 + 3;
              if (inner_pid == kPids[base::ArraySize(kPids) - 1]) {
                if (++iter == kNumIters)
                  checkpoint();
              }
              return std::to_string(oom_score);
            });
  }

  data_source->Start();
  task_runner_.RunUntilCheckpoint("all_done");
  data_source->Flush(1 /* FlushRequestId */, []() {});

  std::vector<protos::gen::ProcessStats::Process> processes;
  auto trace = writer_raw_->GetAllTracePackets();
  for (const auto& packet : trace) {
    for (const auto& process : packet.process_stats().processes()) {
      processes.push_back(process);
    }
  }
  ASSERT_EQ(processes.size(), kNumIters * base::ArraySize(kPids));
  iter = 0;
  for (const auto& proc_counters : processes) {
    int32_t pid = proc_counters.pid();
    ASSERT_EQ(static_cast<int>(proc_counters.smr_rss_kb()),
              pid * 100 + iter * 10 + 4);
    ASSERT_EQ(static_cast<int>(proc_counters.smr_pss_kb()),
              pid * 100 + iter * 10 + 5);
    if (pid == kPids[base::ArraySize(kPids) - 1])
      iter++;
  }
  for (auto path = dirs_to_delete.rbegin(); path != dirs_to_delete.rend();
       path++)
    base::Rmdir(*path);
}

TEST_F(ProcessStatsDataSourceTest, WriteProcessStartFromBoot) {
  DataSourceConfig ds_config;
  ProcessStatsConfig cfg;
  cfg.set_record_process_age(true);
  ds_config.set_process_stats_config_raw(cfg.SerializeAsString());
  auto data_source = GetProcessStatsDataSource(ds_config);

  const char* status =
      "Name: foo\nTgid:\t42\nPid:   42\nPPid:  17\nUid:  43 44 45 56\n";

  EXPECT_CALL(*data_source, ReadProcPidFile(42, "status"))
      .WillOnce(Return(status));
  EXPECT_CALL(*data_source, ReadProcPidFile(42, "stat"))
      .WillOnce(Return(ToProcStatString(0, 0, 15842)));
  EXPECT_CALL(*data_source, ReadProcPidFile(42, "cmdline"))
      .WillOnce(Return(std::string("foo\0bar\0baz\0", 12)));

  data_source->OnPids({42});

  auto trace = writer_raw_->GetAllTracePackets();
  ASSERT_EQ(trace.size(), 1u);
  auto ps_tree = trace[0].process_tree();
  ASSERT_EQ(ps_tree.processes_size(), 1);
  auto first_process = ps_tree.processes()[0];
  ASSERT_EQ(first_process.pid(), 42);

  EXPECT_EQ(first_process.process_start_from_boot(), 15842 * NsPerClockTick());
}

TEST_F(ProcessStatsDataSourceTest, WriteKthread) {
  auto data_source = GetProcessStatsDataSource(DataSourceConfig());

  EXPECT_CALL(*data_source, ReadProcPidFile(2, "status"))
      .WillOnce(Return(kKthreadStatus));
  EXPECT_CALL(*data_source, ReadProcPidFile(2, "cmdline"))  // fmt hint
      .WillOnce(Return(""));

  data_source->OnPids({2});

  auto trace = writer_raw_->GetAllTracePackets();
  ASSERT_EQ(trace.size(), 1u);
  auto ps_tree = trace[0].process_tree();
  ASSERT_EQ(ps_tree.processes_size(), 1);
  auto process = ps_tree.processes()[0];

  ASSERT_EQ(process.pid(), 2);
  ASSERT_THAT(process.cmdline(), ElementsAreArray({"kthreadd"}));
  EXPECT_TRUE(process.is_kthread());
  EXPECT_TRUE(process.cmdline_is_comm());
}

TEST_F(ProcessStatsDataSourceTest, SkipMainThreadMessage) {
  {
    // Default behaviour.
    DataSourceConfig ds_config;
    ProcessStatsConfig cfg;
    cfg.set_record_thread_names(true);
    ds_config.set_process_stats_config_raw(cfg.SerializeAsString());
    auto data_source = GetProcessStatsDataSource(ds_config);

    EXPECT_CALL(*data_source, ReadProcPidFile(2, "status"))
        .WillOnce(Return(kKthreadStatus));
    EXPECT_CALL(*data_source, ReadProcPidFile(2, "cmdline"))  //
        .WillOnce(Return(""));

    data_source->OnPids({2});

    auto trace = writer_raw_->GetAllTracePackets();
    ASSERT_EQ(trace.size(), 1u);
    auto ps_tree = trace[0].process_tree();
    ASSERT_EQ(ps_tree.processes_size(), 1);
    auto process = ps_tree.processes()[0];
    ASSERT_EQ(process.pid(), 2);
    ASSERT_THAT(process.cmdline(), ElementsAreArray({"kthreadd"}));

    // Also explicit message for the main thread.
    ASSERT_EQ(ps_tree.threads_size(), 1);
    auto thread = ps_tree.threads()[0];
    ASSERT_EQ(thread.tid(), 2);
    ASSERT_EQ(thread.name(), "kthreadd");
  }

  {
    // Set option to omit primary thread messages as in perfetto <v58.
    DataSourceConfig ds_config;
    ProcessStatsConfig cfg;
    cfg.set_record_thread_names(true);
    cfg.set_skip_main_thread_message(true);
    ds_config.set_process_stats_config_raw(cfg.SerializeAsString());
    auto data_source = GetProcessStatsDataSource(ds_config);

    EXPECT_CALL(*data_source, ReadProcPidFile(2, "status"))
        .WillOnce(Return(kKthreadStatus));
    EXPECT_CALL(*data_source, ReadProcPidFile(2, "cmdline"))  //
        .WillOnce(Return(""));

    data_source->OnPids({2});

    auto trace = writer_raw_->GetAllTracePackets();
    ASSERT_EQ(trace.size(), 1u);
    auto ps_tree = trace[0].process_tree();
    ASSERT_EQ(ps_tree.processes_size(), 1);
    auto process = ps_tree.processes()[0];
    ASSERT_EQ(process.pid(), 2);
    ASSERT_THAT(process.cmdline(), ElementsAreArray({"kthreadd"}));

    // No thread messages.
    ASSERT_EQ(ps_tree.threads_size(), 0);
  }
}

TEST_F(ProcessStatsDataSourceTest, ScanProcStatusEdgeCases) {
  DataSourceConfig ds_config;
  ProcessStatsConfig cfg;
  cfg.set_record_thread_names(true);
  ds_config.set_process_stats_config_raw(cfg.SerializeAsString());
  auto data_source = GetProcessStatsDataSource(ds_config);

  // Empty Name:, PPid: before Pid:, missing trailing newline on Uid:,
  // invalid Kthread: value ("10"), and empty cmdline.
  EXPECT_CALL(*data_source, ReadProcPidFile(10, "status"))
      .WillOnce(Return(
          "Name:\nPPid:\t5\nTgid:\t10\nPid:\t10\nKthread:\t10\nUid:\t1000"));
  EXPECT_CALL(*data_source, ReadProcPidFile(10, "cmdline"))
      .WillOnce(Return(""));

  // Name: with colons, multi-level NSpid: after Kthread: (tests fallback
  // lookup), Kthread: 0, overflowing PPid:.
  EXPECT_CALL(*data_source, ReadProcPidFile(20, "status"))
      .WillOnce(Return("Name:\tBinder:1234_2\nTgid:\t20\nPid:\t20\n"
                       "PPid:\t99999999999999999999\nUid:\t42 43 44 45\n"
                       "Kthread:\t0\nVmPeak:\t100 kB\nNSpid:\t20\t10\t2\n"));
  EXPECT_CALL(*data_source, ReadProcPidFile(20, "cmdline"))
      .WillOnce(Return(""));

  data_source->OnPids({10, 20});

  auto trace = writer_raw_->GetAllTracePackets();
  ASSERT_EQ(trace.size(), 1u);
  auto ps_tree = trace[0].process_tree();
  ASSERT_EQ(ps_tree.processes_size(), 2);

  const auto& proc10 = ps_tree.processes()[0];
  EXPECT_EQ(proc10.pid(), 10);
  EXPECT_EQ(proc10.ppid(), 5);
  EXPECT_EQ(proc10.uid(), 1000);
  EXPECT_THAT(proc10.cmdline(), ElementsAre(""));
  EXPECT_TRUE(proc10.cmdline_is_comm());
  EXPECT_FALSE(proc10.has_is_kthread());

  const auto& proc20 = ps_tree.processes()[1];
  EXPECT_EQ(proc20.pid(), 20);
  EXPECT_EQ(proc20.ppid(), 0);
  EXPECT_EQ(proc20.uid(), 42);
  EXPECT_THAT(proc20.cmdline(), ElementsAre("Binder:1234_2"));
  EXPECT_TRUE(proc20.cmdline_is_comm());
  EXPECT_THAT(proc20.nspid(), ElementsAre(10, 2));
  EXPECT_TRUE(proc20.has_is_kthread());
  EXPECT_FALSE(proc20.is_kthread());

  ASSERT_EQ(ps_tree.threads_size(), 2);
  EXPECT_EQ(ps_tree.threads()[0].tid(), 10);
  EXPECT_EQ(ps_tree.threads()[0].name(), "");
  EXPECT_EQ(ps_tree.threads()[1].tid(), 20);
  EXPECT_EQ(ps_tree.threads()[1].name(), "Binder:1234_2");
  EXPECT_THAT(ps_tree.threads()[1].nstid(), ElementsAre(10, 2));
}

TEST_F(ProcessStatsDataSourceTest, WriteMemCountersAllFieldsAndEdgeCases) {
  DataSourceConfig ds_config;
  ProcessStatsConfig cfg;
  cfg.set_proc_stats_poll_ms(100);
  cfg.set_proc_stats_cache_ttl_ms(1000);
  cfg.set_scan_smaps_rollup(true);
  cfg.add_quirks(ProcessStatsConfig::DISABLE_ON_DEMAND);
  ds_config.set_process_stats_config_raw(cfg.SerializeAsString());
  auto data_source = GetProcessStatsDataSource(ds_config);

  auto fake_proc = base::TempDir::Create();
  std::vector<std::string> dirs_to_delete;
  for (int pid : {1, 2}) {
    base::StackString<256> path("%s/%d", fake_proc.path().c_str(), pid);
    dirs_to_delete.push_back(path.ToStdString());
    ASSERT_EQ(mkdir(path.c_str(), 0755), 0);
  }

  auto checkpoint = task_runner_.CreateCheckpoint("all_done");
  const std::string& fake_proc_path = fake_proc.path();
  EXPECT_CALL(*data_source, OpenProcDir()).WillRepeatedly([&fake_proc_path] {
    return base::ScopedDir(opendir(fake_proc_path.c_str()));
  });

  // PID 1: all 14 memory counters plus edge-case lines (short, no colon,
  // non-numeric, overflow, missing trailing newline on SwapPss).
  EXPECT_CALL(*data_source, ReadProcPidFile(1, "status"))
      .WillRepeatedly(Return("x\n"
                             "NoColonLine\n"
                             "VmPeak:\t9999 kB\n"
                             "VmSize:\t100 kB\n"
                             "VmLck:\t101 kB\n"
                             "VmHWM:\t102 kB\n"
                             "VmRSS:\t103 kB\n"
                             "RssAnon:\t104 kB\n"
                             "RssFile:\t105 kB\n"
                             "RssShmem:\t106 kB\n"
                             "VmSwap:\t99999999999999999999 kB\n"));
  EXPECT_CALL(*data_source, ReadProcPidFile(1, "smaps_rollup"))
      .WillRepeatedly(Return("Rss:\t201 kB\n"
                             "Pss:\t202 kB\n"
                             "Pss_Anon:\t203 kB\n"
                             "Pss_File:\t204 kB\n"
                             "Pss_Shmem:\t205 kB\n"
                             "SwapPss:\t206 kB"));
  int ticks = 0;
  EXPECT_CALL(*data_source, ReadProcPidFile(1, "oom_score_adj"))
      .WillRepeatedly([&ticks, checkpoint](int32_t, const std::string&) {
        if (++ticks == 2)
          checkpoint();
        return "-100\n";
      });

  // PID 2: kernel thread with no memory counters; polled only on tick 1.
  EXPECT_CALL(*data_source, ReadProcPidFile(2, "status"))
      .WillOnce(Return(kKthreadStatus));
  EXPECT_CALL(*data_source, ReadProcPidFile(2, "smaps_rollup"))
      .WillOnce(Return(""));

  data_source->Start();
  task_runner_.RunUntilCheckpoint("all_done");
  data_source->Flush(1 /* FlushRequestId */, []() {});

  for (auto it = dirs_to_delete.rbegin(); it != dirs_to_delete.rend(); ++it)
    base::Rmdir(*it);

  std::vector<protos::gen::ProcessStats::Process> processes;
  for (const auto& packet : writer_raw_->GetAllTracePackets()) {
    for (const auto& proc : packet.process_stats().processes()) {
      processes.push_back(proc);
    }
  }
  ASSERT_EQ(processes.size(), 1u);
  const auto& p = processes[0];
  EXPECT_EQ(p.pid(), 1);
  EXPECT_EQ(p.vm_size_kb(), 100u);
  EXPECT_EQ(p.vm_locked_kb(), 101u);
  EXPECT_EQ(p.vm_hwm_kb(), 102u);
  EXPECT_EQ(p.vm_rss_kb(), 103u);
  EXPECT_EQ(p.rss_anon_kb(), 104u);
  EXPECT_EQ(p.rss_file_kb(), 105u);
  EXPECT_EQ(p.rss_shmem_kb(), 106u);
  EXPECT_EQ(p.vm_swap_kb(), 0u);
  EXPECT_EQ(p.smr_rss_kb(), 201u);
  EXPECT_EQ(p.smr_pss_kb(), 202u);
  EXPECT_EQ(p.smr_pss_anon_kb(), 203u);
  EXPECT_EQ(p.smr_pss_file_kb(), 204u);
  EXPECT_EQ(p.smr_pss_shmem_kb(), 205u);
  EXPECT_EQ(p.smr_swap_pss_kb(), 206u);
  EXPECT_EQ(p.oom_score_adj(), -100);
}

TEST_F(ProcessStatsDataSourceTest, ReadProcPidFileFromFilesystem) {
  class RealReadProcessStatsDataSource : public ProcessStatsDataSource {
   public:
    RealReadProcessStatsDataSource(base::TaskRunner* task_runner,
                                   std::unique_ptr<TraceWriter> writer,
                                   std::string proc_root)
        : ProcessStatsDataSource(task_runner,
                                 0,
                                 std::move(writer),
                                 DataSourceConfig()),
          proc_root_(std::move(proc_root)) {}

    const char* GetProcMountpoint() override { return proc_root_.c_str(); }

   private:
    std::string proc_root_;
  };

  auto fake_proc = base::TempDir::Create();
  std::string pid_dir = fake_proc.path() + "/42";
  ASSERT_EQ(mkdir(pid_dir.c_str(), 0755), 0);

  std::string small_path = pid_dir + "/status";
  std::string large_path = pid_dir + "/cmdline";
  std::string huge_path = pid_dir + "/huge";
  const std::string small_contents = "Name:\tfoo\nPid:\t42\n";
  const std::string large_contents(9000, 'a');
  const std::string huge_contents(80000, 'b');

  auto write_all = [](const std::string& path, const std::string& content) {
    base::ScopedFile fd(
        base::OpenFile(path, O_CREAT | O_WRONLY | O_TRUNC, 0644));
    ASSERT_TRUE(fd);
    ASSERT_EQ(base::WriteAll(*fd, content.data(), content.size()),
              static_cast<ssize_t>(content.size()));
  };
  write_all(small_path, small_contents);
  write_all(large_path, large_contents);
  write_all(huge_path, huge_contents);

  RealReadProcessStatsDataSource ds(&task_runner_,
                                    std::make_unique<TraceWriterForTesting>(),
                                    fake_proc.path());

  std::string buf = "stale";
  ds.ReadProcPidFile(42, "status", &buf);
  EXPECT_EQ(buf, small_contents);

  ds.ReadProcPidFile(42, "cmdline", &buf);
  EXPECT_EQ(buf, large_contents);

  // Oversized reads (> 64 KiB) must release excess capacity on the next read.
  ds.ReadProcPidFile(42, "huge", &buf);
  EXPECT_EQ(buf, huge_contents);
  EXPECT_GT(buf.capacity(), 64u * 1024u);

  ds.ReadProcPidFile(42, "status", &buf);
  EXPECT_EQ(buf, small_contents);
  EXPECT_LE(buf.capacity(), 64u * 1024u);

  // Missing file must clear previously buffered contents.
  ds.ReadProcPidFile(42, "nonexistent", &buf);
  EXPECT_TRUE(buf.empty());

  base::Unlink(small_path.c_str());
  base::Unlink(large_path.c_str());
  base::Unlink(huge_path.c_str());
  base::Rmdir(pid_dir);
}

TEST_F(ProcessStatsDataSourceTest, WriteAllProcessesAndScanThreadStatus) {
  auto fake_proc = base::TempDir::Create();
  std::vector<std::string> dirs_to_delete;
  auto make_dir = [&](const std::string& p) {
    dirs_to_delete.push_back(p);
    ASSERT_EQ(mkdir(p.c_str(), 0755), 0);
  };
  // PID 10 (non-namespaced) with worker thread 11; PID 20 (namespaced) with
  // worker thread 21.
  make_dir(fake_proc.path() + "/10");
  make_dir(fake_proc.path() + "/10/task");
  make_dir(fake_proc.path() + "/10/task/10");
  make_dir(fake_proc.path() + "/10/task/11");
  make_dir(fake_proc.path() + "/20");
  make_dir(fake_proc.path() + "/20/task");
  make_dir(fake_proc.path() + "/20/task/20");
  make_dir(fake_proc.path() + "/20/task/21");

  const std::string& fake_proc_path = fake_proc.path();

  auto run_scan = [&](bool record_thread_names) {
    DataSourceConfig ds_config;
    ProcessStatsConfig cfg;
    cfg.set_scan_all_processes_on_start(true);
    cfg.set_record_thread_names(record_thread_names);
    ds_config.set_process_stats_config_raw(cfg.SerializeAsString());
    auto data_source = GetProcessStatsDataSource(ds_config);

    EXPECT_CALL(*data_source, OpenProcDir()).WillOnce([&fake_proc_path] {
      return base::ScopedDir(opendir(fake_proc_path.c_str()));
    });
    EXPECT_CALL(*data_source, GetProcMountpoint())
        .WillRepeatedly([&fake_proc_path] { return fake_proc_path.c_str(); });

    EXPECT_CALL(*data_source, ReadProcPidFile(10, "status"))
        .WillOnce(Return("Name:\tproc10\nTgid:\t10\nPid:\t10\nPPid:\t1\n"));
    EXPECT_CALL(*data_source, ReadProcPidFile(10, "cmdline"))
        .WillOnce(Return(std::string("proc10\0", 7)));
    if (record_thread_names) {
      // Non-namespaced process: ScanThreadStatus only needs Name:.
      EXPECT_CALL(*data_source, ReadProcPidFile(11, "status"))
          .WillOnce(Return("Name:\tworker11\nTgid:\t10\nPid:\t11\n"));
    }

    EXPECT_CALL(*data_source, ReadProcPidFile(20, "status"))
        .WillOnce(Return(
            "Name:\tproc20\nTgid:\t20\nPid:\t20\nPPid:\t1\nNSpid:\t20\t2\n"));
    EXPECT_CALL(*data_source, ReadProcPidFile(20, "cmdline"))
        .WillOnce(Return(std::string("proc20\0", 7)));
    // Namespaced process: ScanThreadStatus runs in nspid-only or both mode.
    EXPECT_CALL(*data_source, ReadProcPidFile(21, "status"))
        .WillOnce(
            Return("Name:\tworker21\nTgid:\t20\nPid:\t21\nNSpid:\t21\t5\t6\n"));

    data_source->Start();
    auto trace = writer_raw_->GetAllTracePackets();
    EXPECT_EQ(trace.size(), 1u);
    return trace[0].process_tree();
  };

  // Mode 1 & 3: record_thread_names=true (name-only for 11, name+nspid for 21).
  {
    auto ps_tree = run_scan(/*record_thread_names=*/true);
    ASSERT_EQ(ps_tree.processes_size(), 2);
    ASSERT_EQ(ps_tree.threads_size(), 4);
    auto find_thread = [&](int32_t tid) {
      for (const auto& t : ps_tree.threads()) {
        if (t.tid() == tid)
          return t;
      }
      ADD_FAILURE() << "missing tid " << tid;
      return protos::gen::ProcessTree::Thread{};
    };
    auto t11 = find_thread(11);
    EXPECT_EQ(t11.tgid(), 10);
    EXPECT_EQ(t11.name(), "worker11");
    EXPECT_TRUE(t11.nstid().empty());

    auto t21 = find_thread(21);
    EXPECT_EQ(t21.tgid(), 20);
    EXPECT_EQ(t21.name(), "worker21");
    EXPECT_THAT(t21.nstid(), ElementsAre(5, 6));
  }

  // Mode 2: record_thread_names=false (WriteThread for 11, nspid-only for 21).
  {
    auto ps_tree = run_scan(/*record_thread_names=*/false);
    ASSERT_EQ(ps_tree.processes_size(), 2);
    ASSERT_EQ(ps_tree.threads_size(), 4);
    auto find_thread = [&](int32_t tid) {
      for (const auto& t : ps_tree.threads()) {
        if (t.tid() == tid)
          return t;
      }
      ADD_FAILURE() << "missing tid " << tid;
      return protos::gen::ProcessTree::Thread{};
    };
    auto t11 = find_thread(11);
    EXPECT_EQ(t11.tgid(), 10);
    EXPECT_FALSE(t11.has_name());
    EXPECT_TRUE(t11.nstid().empty());

    auto t21 = find_thread(21);
    EXPECT_EQ(t21.tgid(), 20);
    EXPECT_FALSE(t21.has_name());
    EXPECT_THAT(t21.nstid(), ElementsAre(5, 6));
  }

  for (auto it = dirs_to_delete.rbegin(); it != dirs_to_delete.rend(); ++it)
    base::Rmdir(*it);
}

}  // namespace
}  // namespace perfetto
