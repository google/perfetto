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

#ifndef SRC_TRACE_REDACTION_PROCESS_THREAD_TIMELINE_H_
#define SRC_TRACE_REDACTION_PROCESS_THREAD_TIMELINE_H_

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace perfetto::trace_redaction {

class ProcessThreadTimeline {
 public:
  // Opened and closed events are used to mark the start and end of lifespans.
  struct Event {
   public:
    static constexpr auto kUnknownPid = std::numeric_limits<int32_t>::max();
    static constexpr auto kUnknownUid = std::numeric_limits<uint64_t>::max();

    enum class Type { kInvalid, kOpen, kClose };

    bool valid() const { return type != Type::kInvalid; }

    static Event Open(uint64_t ts, int32_t pid, int32_t ppid, uint64_t uid) {
      return {Type::kOpen, ts, pid, ppid, uid};
    }

    static Event Open(uint64_t ts, int32_t pid, int32_t ppid) {
      return {Type::kOpen, ts, pid, ppid, kUnknownUid};
    }

    static Event Close(uint64_t ts, int32_t pid) {
      return {Type::kClose, ts, pid, kUnknownPid, kUnknownUid};
    }

    Type type = Type::kInvalid;

    // The time when the event occurred. Undefined when type is kInvalid.
    uint64_t ts = 0;

    // The subject of the event. Undefined when type is kInvalid.
    int32_t pid = kUnknownPid;

    // The parent of the subject. kUnknownPid if the parent is unknown.
    // Undefined when type is kClose or kInvalid.
    int32_t ppid = kUnknownPid;

    // The package containing the subject. kUnknownUid if the package is
    // unknown. Undefined when type is kClose or kInvalid.
    uint64_t uid = kUnknownUid;

    // Where an open event originated.
    enum class Source : uint8_t {
      // Default for direct Event::Open() calls (e.g., unit tests).
      kUnknown,
      // A ProcessTree packet snapshot (ProcessTree::Process or Thread).
      kProcessTree,
      // ftrace task_newtask: marks a task birth and splits an active
      // TaskLifecycle on PID/TID reuse.
      kNewTask,
    };
    Source source = Source::kUnknown;

    // What kind of Linux task an open event describes (distinct from `type`,
    // which is kInvalid / kOpen / kClose).
    enum class TaskType : uint8_t {
      // Unknown (e.g., task_newtask does not distinguish fork vs thread).
      kUnknown,
      // A process (ProcessTree::Process): carries uid/cmdline and stops
      // ProcessOf().
      kProcess,
      // A thread (ProcessTree::Thread): carries tid -> tgid link only.
      kThread,
    };
    TaskType task_type = TaskType::kUnknown;

    // Process records only: index into the timeline's name table, or -1.
    int32_t name_id = -1;

    // Process records only: the record describes a pre-specialization zygote
    // or USAP process (matched by cmdline). Ignored for TaskLifecycle::Uid()
    // and TaskLifecycle::Name().
    bool is_zygote = false;
  };

  ProcessThreadTimeline() = default;

  ProcessThreadTimeline(const ProcessThreadTimeline&) = delete;
  ProcessThreadTimeline& operator=(const ProcessThreadTimeline&) = delete;
  ProcessThreadTimeline(ProcessThreadTimeline&&) = delete;
  ProcessThreadTimeline& operator=(ProcessThreadTimeline&&) = delete;

  void Append(const Event& event);

  // Appends a process record (from a process tree) with the process name
  // (first cmdline entry). Records that identify the pre-specialization zygote
  // are flagged and ignored by TaskLifecycle::Uid() / TaskLifecycle::Name().
  void AppendProcessRecord(const Event& event, std::string_view name);

  bool empty() const { return events_.empty(); }

  // Must be called before Sort(). For every pid, moves its earliest open event
  // back to `start_ts_by_pid[pid]` (if present and earlier), or to 0 when
  // `fallback_to_zero` is true (e.g. when the trace has no ftrace lifecycle
  // events). Later open events keep their timestamps.
  void BackdateFirstOpenEvents(
      const std::unordered_map<int32_t, uint64_t>& start_ts_by_pid,
      bool fallback_to_zero = true);

  // REQUIRED: Sorts collected events by pid and builds disjoint TaskLifecycles
  // indexed by pid (chronologically ordered per pid). Switches the timeline to
  // read mode.
  void Sort();

  // Returns true if a process/thread is connected to a package.
  bool PidConnectsToUid(uint64_t ts, int32_t pid, uint64_t uid) const;

  // Disjoint [start, end] lifetime interval for a single PID or TID. Process
  // records apply retroactively to the full interval; threads link via `ppid`
  // to their owning process.
  struct TaskLifecycle {
    // Tracks whether a single consistent non-zygote UID has been observed for
    // this lifecycle, none has been seen yet, or conflicting UIDs were seen.
    enum class UidState : uint8_t { kNone, kUid, kConflict };

    // Kernel task id (process PID or thread TID) this lifecycle describes.
    int32_t pid = 0;
    // Inclusive start timestamp of this task lifecycle (earliest open event).
    uint64_t start = 0;
    // Inclusive end timestamp of this task lifecycle (sched_process_free ts,
    // next_newtask_ts - 1 on PID reuse, or UINT64_MAX if still alive).
    uint64_t end = 0;
    // Parent task id (owning process PID or spawning thread TID), or
    // Event::kUnknownPid if unknown.
    int32_t ppid = Event::kUnknownPid;
    // Classification state of `uid` (kNone, kUid, or fail-closed kConflict).
    UidState uid_state = UidState::kNone;
    // True if at least one ProcessTree::Process record (zygote or non-zygote)
    // describes this task, distinguishing a process from a thread.
    bool has_process_record = false;
    // True if `ppid` currently holds a task_newtask spawner tid (alive at
    // `start`) rather than an authoritative ProcessTree::Thread tgid. Cleared
    // if a ProcessTree::Thread record later supplies the owning process tgid.
    bool ppid_is_spawner_tid = false;
    // Authoritative UID when uid_state == kUid; Event::kUnknownUid otherwise.
    uint64_t uid = Event::kUnknownUid;
    // First non-zygote process cmdline recorded for this lifecycle, or empty
    // if unnamed.
    std::string name;

    // Applies a process record's uid, name, and ppid to this lifecycle
    // (ignoring pre-specialization zygote records for uid/name).
    void ApplyProcessRecord(const Event& event,
                            const std::vector<std::string>& names);

    // Authoritative uid for this lifecycle, ignoring zygote records.
    // std::nullopt if no uid was recorded or if records disagree (conflict).
    std::optional<uint64_t> Uid() const {
      return uid_state == UidState::kUid ? std::optional<uint64_t>(uid)
                                         : std::nullopt;
    }

    // Process name (first cmdline entry) recorded for this lifecycle, ignoring
    // zygote records. Returns empty string_view if unnamed or if UID records
    // conflict.
    std::string_view Name() const {
      if (uid_state == UidState::kConflict) {
        return {};
      }
      return name;
    }

    bool HasUidConflict() const { return uid_state == UidState::kConflict; }
  };

  // Returns the TaskLifecycle of `pid` (process or thread) active at `ts`,
  // or nullptr if none.
  const TaskLifecycle* FindTaskLifecycle(int32_t pid, uint64_t ts) const;

  // Resolves a thread (or process) id to its owning process's TaskLifecycle at
  // `ts`: walks the parent chain from `tid` to the first TaskLifecycle
  // described by a process record (a process tree process entry). Returns
  // nullptr if the chain cannot be resolved.
  const TaskLifecycle* ProcessOf(int32_t tid, uint64_t ts) const;

 private:
  enum class Mode {
    // The timeline can safely be queried. If the timeline is in read mode, and
    // a user writes to the timeline, the timeline will change to write mode.
    kRead,

    // The timeline change be changed. If the timeline is not in write mode,
    // reading from the timeline will throw an error. Sort() must be called to
    // change the timeline from write to read mode.
    kWrite
  };

  // Iterates over every per-PID/per-TID island in the pid-sorted events_
  // vector and populates task_lifecycles_by_pid_.
  void BuildTaskLifecycles();

  // Collects valid events in [island_begin, island_end) (a single PID/TID
  // island) into `sorted_island` and stably sorts them chronologically,
  // ordering Close before Open on equal timestamps.
  void CollectSortedIsland(size_t island_begin,
                           size_t island_end,
                           std::vector<const Event*>* sorted_island) const;

  // Splits a single PID/TID's chronologically sorted events (`sorted_island`)
  // into disjoint TaskLifecycle [start, end] intervals and stores them in
  // task_lifecycles_by_pid_[pid].
  void BuildTaskLifecyclesForPid(
      int32_t pid,
      const std::vector<const Event*>& sorted_island);

  std::vector<Event> events_;

  // Disjoint TaskLifecycles keyed by kernel task id (PID or TID), ordered
  // chronologically by `start` within each vector.
  std::unordered_map<int32_t, std::vector<TaskLifecycle>>
      task_lifecycles_by_pid_;

  std::vector<std::string> names_;

  Mode mode_ = Mode::kRead;
};

}  // namespace perfetto::trace_redaction

#endif  // SRC_TRACE_REDACTION_PROCESS_THREAD_TIMELINE_H_
