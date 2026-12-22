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

#ifndef SRC_TRACE_REDACTION_BINDER_TEST_TRACE_H_
#define SRC_TRACE_REDACTION_BINDER_TEST_TRACE_H_

// Test-only helper building synthetic traces with kernel binder ftrace events
// and atrace print events.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "protos/perfetto/common/trace_stats.gen.h"
#include "protos/perfetto/config/data_source_config.gen.h"
#include "protos/perfetto/config/ftrace/ftrace_config.gen.h"
#include "protos/perfetto/config/trace_config.gen.h"
#include "protos/perfetto/trace/android/packages_list.gen.h"
#include "protos/perfetto/trace/ftrace/binder.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event_bundle.gen.h"
#include "protos/perfetto/trace/ftrace/sched.gen.h"
#include "protos/perfetto/trace/ftrace/task.gen.h"
#include "protos/perfetto/trace/ps/process_tree.gen.h"
#include "protos/perfetto/trace/trace.gen.h"
#include "protos/perfetto/trace/trace_packet.gen.h"

namespace perfetto::trace_redaction::test {

constexpr int32_t kSystemProbesUid = 9999;

struct TestProcess {
  int32_t pid;
  int32_t ppid;
  int32_t uid;
  std::string name;
};

struct TestThread {
  int32_t tid;
  int32_t tgid;
};

// A data source entry of the trace config.
struct TestDataSource {
  std::string name;
  uint32_t target_buffer = 0;
  // linux.ftrace only.
  std::vector<std::string> ftrace_events;
  std::vector<std::string> atrace_categories;
};

class BinderTestTrace {
 public:
  protos::gen::TracePacket* Packet(uint64_t ts, int32_t uid) {
    auto* p = trace_.add_packet();
    p->set_timestamp(ts);
    p->set_trusted_uid(uid);
    return p;
  }

  // The V2 layout: process data in buffer 0, the data buffer 1 (ftrace with
  // binder + atrace + sched) and the lifecycle buffer 2. With `aidl`, the
  // "aidl" atrace category is enabled (binder mode); without it, only
  // "binder_driver" (today's BINDER_IPC config).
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

  // Today's layout: lifecycle events in the data buffer, no lifecycle buffer.
  static std::vector<TestDataSource> BaseLayout(bool aidl = true) {
    std::vector<std::string> categories = {"binder_driver"};
    if (aidl) {
      categories.insert(categories.begin(), "aidl");
    }
    return {
        {"linux.process_stats", 0, {}, {}},
        {"android.packages_list", 0, {}, {}},
        {"linux.ftrace",
         1,
         {"sched/sched_switch", "sched/sched_waking", "task/task_newtask",
          "task/task_rename", "sched/sched_process_free",
          "binder/binder_transaction", "binder/binder_transaction_received",
          "binder/binder_transaction_alloc_buf"},
         categories},
    };
  }

  void AddTraceConfig(const std::vector<TestDataSource>& data_sources) {
    auto* p = Packet(1, kSystemProbesUid);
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

  // trace_stats with one BufferStats per entry: {packet loss, patches
  // failed}.
  void AddTraceStats(const std::vector<std::pair<bool, bool>>& buffers,
                     bool abi_violation_in_first = false) {
    auto* p = Packet(1000000, kSystemProbesUid);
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

  void AddPackages(const std::vector<std::pair<std::string, uint64_t>>& pkgs) {
    auto* p = Packet(1, kSystemProbesUid);
    auto* list = p->mutable_packages_list();
    for (const auto& pkg : pkgs) {
      auto* info = list->add_packages();
      info->set_name(pkg.first);
      info->set_uid(pkg.second);
    }
  }

  void AddProcessTree(uint64_t ts,
                      const std::vector<TestProcess>& processes,
                      const std::vector<TestThread>& threads) {
    auto* p = Packet(ts, kSystemProbesUid);
    auto* tree = p->mutable_process_tree();
    for (const auto& proc : processes) {
      auto* process = tree->add_processes();
      process->set_pid(proc.pid);
      process->set_ppid(proc.ppid);
      process->set_uid(proc.uid);
      process->add_cmdline(proc.name);
    }
    for (const auto& t : threads) {
      auto* thread = tree->add_threads();
      thread->set_tid(t.tid);
      thread->set_tgid(t.tgid);
    }
  }

  protos::gen::FtraceEventBundle* Ftrace(uint64_t ts, uint32_t cpu = 0) {
    auto* p = Packet(ts, kSystemProbesUid);
    auto* bundle = p->mutable_ftrace_events();
    bundle->set_cpu(cpu);
    return bundle;
  }

  static void Send(protos::gen::FtraceEventBundle* bundle,
                   uint64_t ts,
                   int32_t tid,
                   int32_t debug_id,
                   int32_t to_proc,
                   int32_t to_thread,
                   bool reply,
                   uint32_t code,
                   uint32_t flags = 0,
                   int32_t target_node = 0) {
    auto* e = bundle->add_event();
    e->set_timestamp(ts);
    e->set_pid(static_cast<uint32_t>(tid));
    auto* txn = e->mutable_binder_transaction();
    txn->set_debug_id(debug_id);
    txn->set_target_node(target_node);
    txn->set_to_proc(to_proc);
    txn->set_to_thread(to_thread);
    txn->set_reply(reply ? 1 : 0);
    txn->set_code(code);
    txn->set_flags(flags);
  }

  static void Recv(protos::gen::FtraceEventBundle* bundle,
                   uint64_t ts,
                   int32_t tid,
                   int32_t debug_id) {
    auto* e = bundle->add_event();
    e->set_timestamp(ts);
    e->set_pid(static_cast<uint32_t>(tid));
    e->mutable_binder_transaction_received()->set_debug_id(debug_id);
  }

  static void Alloc(protos::gen::FtraceEventBundle* bundle,
                    uint64_t ts,
                    int32_t tid,
                    int32_t debug_id,
                    uint64_t data_size = 100) {
    auto* e = bundle->add_event();
    e->set_timestamp(ts);
    e->set_pid(static_cast<uint32_t>(tid));
    auto* alloc = e->mutable_binder_transaction_alloc_buf();
    alloc->set_debug_id(debug_id);
    alloc->set_data_size(data_size);
    alloc->set_offsets_size(8);
    alloc->set_extra_buffers_size(0);
  }

  static void SetPriority(protos::gen::FtraceEventBundle* bundle,
                          uint64_t ts,
                          int32_t tid) {
    auto* e = bundle->add_event();
    e->set_timestamp(ts);
    e->set_pid(static_cast<uint32_t>(tid));
    auto* prio = e->mutable_binder_set_priority();
    prio->set_proc(tid);
    prio->set_thread(tid);
  }

  static void Print(protos::gen::FtraceEventBundle* bundle,
                    uint64_t ts,
                    int32_t tid,
                    const std::string& buf) {
    auto* e = bundle->add_event();
    e->set_timestamp(ts);
    e->set_pid(static_cast<uint32_t>(tid));
    e->mutable_print()->set_buf(buf);
  }

  static void Begin(protos::gen::FtraceEventBundle* bundle,
                    uint64_t ts,
                    int32_t tid,
                    int32_t text_tgid,
                    const std::string& name) {
    Print(bundle, ts, tid, "B|" + std::to_string(text_tgid) + "|" + name);
  }

  static void End(protos::gen::FtraceEventBundle* bundle,
                  uint64_t ts,
                  int32_t tid,
                  int32_t text_tgid) {
    Print(bundle, ts, tid, "E|" + std::to_string(text_tgid));
  }

  static void NewTask(protos::gen::FtraceEventBundle* bundle,
                      uint64_t ts,
                      int32_t parent_tid,
                      int32_t new_pid) {
    auto* e = bundle->add_event();
    e->set_timestamp(ts);
    e->set_pid(static_cast<uint32_t>(parent_tid));
    auto* task = e->mutable_task_newtask();
    task->set_pid(new_pid);
    task->set_comm("new");
    task->set_clone_flags(0);
    task->set_oom_score_adj(0);
  }

  static void ProcessFree(protos::gen::FtraceEventBundle* bundle,
                          uint64_t ts,
                          int32_t pid) {
    auto* e = bundle->add_event();
    e->set_timestamp(ts);
    e->set_pid(0);
    auto* free_event = e->mutable_sched_process_free();
    free_event->set_pid(pid);
    free_event->set_comm("gone");
    free_event->set_prio(120);
  }

  std::string Serialize() const { return trace_.SerializeAsString(); }

  protos::gen::Trace* trace() { return &trace_; }

 private:
  protos::gen::Trace trace_;
};

}  // namespace perfetto::trace_redaction::test

#endif  // SRC_TRACE_REDACTION_BINDER_TEST_TRACE_H_
