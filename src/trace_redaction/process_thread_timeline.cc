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

#include "src/trace_redaction/process_thread_timeline.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

#include "perfetto/base/logging.h"

namespace perfetto::trace_redaction {
namespace {
// Limit the number of iterations to avoid an infinite loop. 10 is a generous
// number of iterations.
constexpr size_t kMaxSearchDepth = 10;

bool OrderByPid(const ProcessThreadTimeline::Event& left,
                const ProcessThreadTimeline::Event& right) {
  return left.pid < right.pid;
}

bool IsPreSpecializationZygoteName(std::string_view name) {
  return name == "zygote" || name == "zygote64" || name == "usap32" ||
         name == "usap64" || name == "webview_zygote" ||
         name == "<pre-initialized>";
}

}  // namespace

void ProcessThreadTimeline::Append(const Event& event) {
  events_.push_back(event);
  mode_ = Mode::kWrite;
}

void ProcessThreadTimeline::BackdateFirstOpenEvents(
    const std::unordered_map<int32_t, uint64_t>& start_ts_by_pid,
    bool fallback_to_zero) {
  PERFETTO_DCHECK(mode_ == Mode::kWrite || events_.empty());

  std::unordered_map<int32_t, Event*> earliest_open;
  for (auto& event : events_) {
    if (event.type != Event::Type::kOpen) {
      continue;
    }
    auto [it, inserted] = earliest_open.emplace(event.pid, &event);
    if (!inserted && event.ts < it->second->ts) {
      it->second = &event;
    }
  }

  for (auto& [pid, event] : earliest_open) {
    auto start = start_ts_by_pid.find(pid);
    if (start == start_ts_by_pid.end() && !fallback_to_zero) {
      continue;
    }
    uint64_t ts = start == start_ts_by_pid.end() ? 0 : start->second;
    if (ts < event->ts) {
      event->ts = ts;
    }
  }
}

void ProcessThreadTimeline::AppendProcessRecord(const Event& event,
                                                std::string_view name) {
  Event e = event;
  e.source = Event::Source::kProcessTree;
  e.task_type = Event::TaskType::kProcess;
  if (!name.empty()) {
    e.name_id = static_cast<int32_t>(names_.size());
    names_.emplace_back(name);
  }
  // Records with a pre-specialization zygote or USAP cmdline. A freshly forked
  // app process is reported with one of these names until it specializes to
  // its final uid and name.
  e.is_zygote = IsPreSpecializationZygoteName(name);
  Append(e);
}

void ProcessThreadTimeline::Sort() {
  std::sort(events_.begin(), events_.end(), OrderByPid);
  BuildTaskLifecycles();
  mode_ = Mode::kRead;
}

void ProcessThreadTimeline::TaskLifecycle::ApplyProcessRecord(
    const Event& event,
    const std::vector<std::string>& names) {
  // Set before the zygote early-out: even a zygote-only task (e.g., zygote64
  // itself, or a forked child before specialization) is a process boundary, so
  // ProcessOf() must stop here instead of walking up to its parent.
  has_process_record = true;
  // Ignore pre-specialization zygote records for uid/name/ppid to avoid false
  // UID conflicts or inheriting zygote names.
  if (event.is_zygote) {
    return;
  }

  if (event.uid != Event::kUnknownUid) {
    switch (uid_state) {
      case UidState::kNone:
        uid_state = UidState::kUid;
        uid = event.uid;
        break;
      case UidState::kUid:
        if (uid != event.uid) {
          uid_state = UidState::kConflict;
        }
        break;
      case UidState::kConflict:
        break;
    }
  }

  if (name.empty() && event.name_id >= 0) {
    name = names[static_cast<size_t>(event.name_id)];
  }

  // Prefer the parent from a (non-zygote) process record.
  if (event.ppid != Event::kUnknownPid) {
    ppid = event.ppid;
  }
}

void ProcessThreadTimeline::CollectSortedIsland(
    size_t island_begin,
    size_t island_end,
    std::vector<const Event*>* sorted_island) const {
  sorted_island->clear();
  for (size_t idx = island_begin; idx < island_end; ++idx) {
    if (events_[idx].valid()) {
      sorted_island->push_back(&events_[idx]);
    }
  }
  // Order events chronologically within a PID/TID island. When a Close and an
  // Open share the exact same timestamp (e.g., PID freed and immediately reused
  // at the same ns), sort Close before Open so the old TaskLifecycle ends
  // cleanly before the new TaskLifecycle starts.
  std::stable_sort(sorted_island->begin(), sorted_island->end(),
                   [](const Event* lhs, const Event* rhs) {
                     if (lhs->ts != rhs->ts) {
                       return lhs->ts < rhs->ts;
                     }
                     return lhs->type == Event::Type::kClose &&
                            rhs->type != Event::Type::kClose;
                   });
}

void ProcessThreadTimeline::BuildTaskLifecyclesForPid(
    int32_t pid,
    const std::vector<const Event*>& sorted_island) {
  constexpr uint64_t kMaxTs = std::numeric_limits<uint64_t>::max();

  std::vector<TaskLifecycle> lifecycles;
  TaskLifecycle current_lifecycle;
  current_lifecycle.pid = pid;
  bool has_open_events = false;

  // Resets the in-progress lifecycle scratch state so subsequent open events
  // start a fresh TaskLifecycle for `pid`.
  auto reset_lifecycle = [&]() {
    current_lifecycle = TaskLifecycle{};
    current_lifecycle.pid = pid;
    has_open_events = false;
  };
  // Finalizes the active TaskLifecycle with inclusive end timestamp `end_ts`,
  // appends it to `lifecycles`, and resets scratch state for any later reuse.
  auto close_lifecycle = [&](uint64_t end_ts) {
    current_lifecycle.end = end_ts;
    lifecycles.push_back(std::move(current_lifecycle));
    reset_lifecycle();
  };

  for (const Event* event : sorted_island) {
    // A Close event (sched_process_free) terminates the active TaskLifecycle
    // inclusively at event->ts; stray closes with no prior open are ignored.
    if (event->type == Event::Type::kClose) {
      if (has_open_events) {
        close_lifecycle(event->ts);
      }
      continue;
    }

    PERFETTO_DCHECK(event->type == Event::Type::kOpen);

    // A task_newtask while a lifecycle is already open indicates PID/TID reuse
    // without an observed Close: terminate the previous lifecycle just before
    // event->ts so the reused task starts a fresh TaskLifecycle with its own
    // UID and name.
    if (event->source == Event::Source::kNewTask && has_open_events) {
      if (event->ts > current_lifecycle.start) {
        close_lifecycle(event->ts - 1);
      } else {
        reset_lifecycle();
      }
    }

    // First open event of this lifecycle establishes its inclusive start
    // timestamp (e.g., task_newtask or earliest backdated ProcessTree record).
    if (!has_open_events) {
      current_lifecycle.start = event->ts;
      has_open_events = true;
    }

    // Record the parent task id. A ProcessTree::Thread record carries the
    // authoritative owning process tgid and overrides any earlier task_newtask
    // spawner tid so ProcessOf() stays valid after the spawner exits.
    if (event->ppid != Event::kUnknownPid) {
      if (event->task_type == Event::TaskType::kThread) {
        current_lifecycle.ppid = event->ppid;
        current_lifecycle.ppid_is_spawner_tid = false;
      } else if (current_lifecycle.ppid == Event::kUnknownPid) {
        current_lifecycle.ppid = event->ppid;
        current_lifecycle.ppid_is_spawner_tid =
            event->source == Event::Source::kNewTask;
      }
    }

    // Apply process-level identity (uid, name, ppid) retroactively to the whole
    // lifecycle. Process records come from ProcessTree::Process
    // (AppendProcessRecord), or direct Event::Open(..., uid) in unit tests.
    if (event->task_type == Event::TaskType::kProcess ||
        event->uid != Event::kUnknownUid) {
      current_lifecycle.ApplyProcessRecord(*event, names_);
    }
  }

  // Any lifecycle still open at the end of the island remained alive through
  // the end of the trace.
  if (has_open_events) {
    close_lifecycle(kMaxTs);
  }

  if (!lifecycles.empty()) {
    task_lifecycles_by_pid_.emplace(pid, std::move(lifecycles));
  }
}

void ProcessThreadTimeline::BuildTaskLifecycles() {
  task_lifecycles_by_pid_.clear();

  // Reused buffer holding one PID/TID island's events sorted chronologically.
  std::vector<const Event*> sorted_island;
  for (size_t island_begin = 0; island_begin < events_.size();) {
    const int32_t pid = events_[island_begin].pid;
    size_t island_end = island_begin;
    while (island_end < events_.size() && events_[island_end].pid == pid) {
      ++island_end;
    }

    CollectSortedIsland(island_begin, island_end, &sorted_island);
    BuildTaskLifecyclesForPid(pid, sorted_island);
    island_begin = island_end;
  }
}

const ProcessThreadTimeline::TaskLifecycle*
ProcessThreadTimeline::FindTaskLifecycle(int32_t pid, uint64_t ts) const {
  PERFETTO_DCHECK(mode_ == Mode::kRead);
  auto map_it = task_lifecycles_by_pid_.find(pid);
  if (map_it == task_lifecycles_by_pid_.end()) {
    return nullptr;
  }
  const auto& lifecycles = map_it->second;
  // Common case: PID/TID was never reused, so check the single lifecycle
  // directly without binary search.
  if (lifecycles.size() == 1) {
    const auto& lc = lifecycles[0];
    return (ts >= lc.start && ts <= lc.end) ? &lc : nullptr;
  }
  // Lifecycles for `pid` are disjoint and sorted by `start`. Find the first
  // entry with start > ts; the only possible match is the one immediately
  // before it.
  auto it =
      std::upper_bound(lifecycles.begin(), lifecycles.end(), ts,
                       [](uint64_t key, const TaskLifecycle& task_lifecycle) {
                         return key < task_lifecycle.start;
                       });
  if (it == lifecycles.begin()) {
    // Every recorded TaskLifecycle for `pid` starts strictly after `ts`.
    return nullptr;
  }
  --it;
  if (ts < it->start || ts > it->end) {
    return nullptr;
  }
  return &*it;
}

const ProcessThreadTimeline::TaskLifecycle* ProcessThreadTimeline::ProcessOf(
    int32_t tid,
    uint64_t ts) const {
  int32_t current_tid = tid;
  uint64_t lookup_ts = ts;
  for (size_t depth = 0; depth < kMaxSearchDepth; ++depth) {
    const TaskLifecycle* task_lifecycle =
        FindTaskLifecycle(current_tid, lookup_ts);
    if (!task_lifecycle) {
      return nullptr;
    }
    if (task_lifecycle->has_process_record) {
      // When walking a task_newtask spawner chain at creation time, confirm
      // the resolved process is still active at the original query timestamp.
      return (ts >= task_lifecycle->start && ts <= task_lifecycle->end)
                 ? task_lifecycle
                 : nullptr;
    }
    // Cannot walk further if the parent is unknown or self-referential (cycle).
    if (task_lifecycle->ppid == Event::kUnknownPid ||
        task_lifecycle->ppid == current_tid) {
      return nullptr;
    }
    // A task_newtask ppid identifies the spawning thread alive at `start`
    // (which may exit or have its tid reused before `ts`). Step `lookup_ts`
    // back to `start` on spawner hops, and never advance it forward again so a
    // subsequent tgid hop cannot land on a later PID-reused process.
    if (task_lifecycle->ppid_is_spawner_tid) {
      lookup_ts = task_lifecycle->start;
    }
    current_tid = task_lifecycle->ppid;
  }
  return nullptr;
}

bool ProcessThreadTimeline::PidConnectsToUid(uint64_t ts,
                                             int32_t pid,
                                             uint64_t uid) const {
  PERFETTO_DCHECK(mode_ == Mode::kRead);
  const TaskLifecycle* process = ProcessOf(pid, ts);
  if (!process) {
    return false;
  }
  std::optional<uint64_t> instance_uid = process->Uid();
  return instance_uid.has_value() && *instance_uid == uid;
}

}  // namespace perfetto::trace_redaction
