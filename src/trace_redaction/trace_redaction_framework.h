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

#ifndef SRC_TRACE_REDACTION_TRACE_REDACTION_FRAMEWORK_H_
#define SRC_TRACE_REDACTION_TRACE_REDACTION_FRAMEWORK_H_

#include <bitset>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/flat_set.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/murmur_hash.h"
#include "src/trace_redaction/atrace_events.h"
#include "src/trace_redaction/frame_cookie.h"
#include "src/trace_redaction/process_thread_timeline.h"
#include "src/trace_redaction/redactor_clock_converter.h"

#include "protos/perfetto/trace/trace_packet.pbzero.h"

namespace perfetto::trace_redaction {

// Multiple package instances across Android user profiles share the same
// package name and normalized UID (uid % 100,000), while per-user process
// UIDs are encoded as `user_id * 100,000 + normalized_uid`.
constexpr uint64_t kAndroidPerUserRange = 100000;
constexpr uint64_t NormalizeUid(uint64_t uid) {
  return uid % kAndroidPerUserRange;
}

// TracePacket fields outside of the "oneof data" field (timestamps, trusted
// ids, sequence flags, interned data, ...). Keep in sync with
// protos/perfetto/trace/trace_packet.proto. Shared by the allow-lists and the
// heap dump primitives so they cannot disagree.
inline constexpr uint32_t kTracePacketNonDataFields[] = {
    protos::pbzero::TracePacket::kFirstPacketOnSequenceFieldNumber,
    protos::pbzero::TracePacket::kIncrementalStateClearedFieldNumber,
    protos::pbzero::TracePacket::kInternedDataFieldNumber,
    protos::pbzero::TracePacket::kMachineIdFieldNumber,
    protos::pbzero::TracePacket::kPreviousPacketDroppedFieldNumber,
    protos::pbzero::TracePacket::kSequenceFlagsFieldNumber,
    protos::pbzero::TracePacket::kTimestampClockIdFieldNumber,
    protos::pbzero::TracePacket::kTimestampFieldNumber,
    protos::pbzero::TracePacket::kTracePacketDefaultsFieldNumber,
    protos::pbzero::TracePacket::kTrustedPacketSequenceIdFieldNumber,
    protos::pbzero::TracePacket::kTrustedPidFieldNumber,
    protos::pbzero::TracePacket::kTrustedUidFieldNumber,
};

inline bool IsTracePacketNonDataField(uint32_t field_id) {
  for (uint32_t id : kTracePacketNonDataFields) {
    if (id == field_id) {
      return true;
    }
  }
  return false;
}

// TracePacket fields that only describe the packet itself: who wrote it and
// when. Unlike the rest of kTracePacketNonDataFields, none of them changes how
// other packets are decoded or adds to the trace (no incremental state, no data
// loss markers, no machine routing). A packet with only these fields is a
// "shell" and can be removed from any trace (see PruneShellPackets).
inline constexpr uint32_t kShellPacketFields[] = {
    protos::pbzero::TracePacket::kTrustedUidFieldNumber,
    protos::pbzero::TracePacket::kTrustedPidFieldNumber,
    protos::pbzero::TracePacket::kTrustedPacketSequenceIdFieldNumber,
    protos::pbzero::TracePacket::kTimestampFieldNumber,
    protos::pbzero::TracePacket::kTimestampClockIdFieldNumber,
};

inline bool IsShellPacketField(uint32_t field_id) {
  for (uint32_t id : kShellPacketFields) {
    if (id == field_id) {
      return true;
    }
  }
  return false;
}

// Returns true if the packet's trusted_uid (stamped by traced) equals `uid`.
inline bool IsWrittenBy(const protos::pbzero::TracePacket::Decoder& packet,
                        int32_t uid) {
  return packet.has_trusted_uid() && packet.trusted_uid() == uid;
}

// Classifies a packet by who wrote it, using the trusted_uid stamped by traced.
enum class WriterType {
  // trusted_uid <= Context::kMaxTrustedUid.
  kSystem,

  // trusted_uid > Context::kMaxTrustedUid.
  kApp,

  // No trusted_uid (e.g. appended to the trace after collection).
  kMissingUid,
};

// GetWriterType() is defined after Context (it needs kMaxTrustedUid).

// Identifies one Java heap dump. ART writes each dump (HeapGraph packets plus
// its ArtProcessMetadata) from a single forked writer process, so one
// (writer uid, trusted_packet_sequence_id) pair corresponds to one dump.
struct HeapDumpKey {
  // The packet's trusted_uid as stamped by traced (not normalized).
  int32_t writer_uid = 0;
  uint32_t sequence_id = 0;

  // Returns the key of a packet with a trusted_uid, or nullopt otherwise.
  static std::optional<HeapDumpKey> Of(
      const protos::pbzero::TracePacket::Decoder& packet) {
    if (PERFETTO_UNLIKELY(!packet.has_trusted_uid())) {
      return std::nullopt;
    }
    HeapDumpKey key;
    key.writer_uid = packet.trusted_uid();
    key.sequence_id = packet.trusted_packet_sequence_id();
    return key;
  }

  bool operator==(const HeapDumpKey& o) const {
    return writer_uid == o.writer_uid && sequence_id == o.sequence_id;
  }

  struct Hasher {
    size_t operator()(const HeapDumpKey& key) const {
      return static_cast<size_t>(
          base::MurmurHashCombine(key.writer_uid, key.sequence_id));
    }
  };
};

// Per-dump bookkeeping collected by CollectHeapDumps.
struct HeapDumpSequence {
  uint32_t heap_graph_packets = 0;

  // True when at least one heap_graph packet was seen on the sequence and the
  // last one was not continued (`HeapGraph.continued == false`).
  bool is_complete = false;
};

class SystemInfo {
 public:
  static constexpr uint32_t kMaxCpus = 4096;

  uint32_t ReserveCpu(uint32_t cpu) {
    last_cpu_ = last_cpu_.has_value() ? std::max(*last_cpu_, cpu) : cpu;
    return *last_cpu_;
  }

  uint32_t cpu_count() const {
    return last_cpu_.has_value() ? *last_cpu_ + 1 : 0;
  }

 private:
  // The last CPU index seen in ftrace events, or nullopt if no ftrace events
  // were seen. If this value is 7, it means there are at least 8 CPUs.
  std::optional<uint32_t> last_cpu_;
};

class Context;

class SyntheticProcess {
 public:
  // The process name (cmdline) of the synthetic process in process trees.
  static constexpr char kName[] = "Other-Processes";

  // The synthetic tid range holds this many threads (including tgid).
  static constexpr int32_t kMaxSynthThreads = 512;

  // A thread belonging to the synthetic process: either a per-CPU thread
  // named "CPU <X>" (in cpu_synth_tids_) or a process synthetic thread
  // (in process_synth_tids_).
  struct SyntheticThread {
    int32_t tid = 0;
    std::string name;
  };

  explicit SyntheticProcess(const Context* context = nullptr)
      : context_(context), tgid_(AllocateSynthThread()) {}

  // Use the SYSTEM_UID (i.e. 1000) because it best represents this "type" of
  // process.
  int32_t uid() const { return 1000; }

  // Use ppid == 1 which is normally considered to be init on Linux?
  int32_t ppid() const { return 1; }

  int32_t tgid() const { return tgid_; }

  // Per-CPU synthetic threads ("CPU 0", "CPU 1", ...).
  const std::vector<SyntheticThread>& cpu_threads() const {
    return cpu_synth_tids_;
  }

  // Number of per-CPU synthetic threads.
  size_t cpu_count() const { return cpu_synth_tids_.size(); }

  // Number of process synthetic threads allocated.
  size_t process_thread_count() const { return process_synth_tids_.size(); }

  // Returns all process synthetic threads sorted by synthetic tid for
  // deterministic ProcessTree emission.
  std::vector<const SyntheticThread*> ProcessThreadsSortedByTid() const;

  int32_t RunningOn(uint32_t cpu) const {
    PERFETTO_DCHECK(cpu < cpu_synth_tids_.size());
    return cpu_synth_tids_.at(cpu).tid;
  }

  int32_t RunningOn(int32_t cpu) const {
    return RunningOn(static_cast<uint32_t>(cpu));
  }

  // True if another synthetic thread can be allocated without leaving the
  // synthetic tid range.
  bool CanAllocateSynthThread() const {
    return SynthThreadsAllocated() < kMaxSynthThreads;
  }

  // Number of synthetic thread IDs allocated so far (including tgid).
  int32_t SynthThreadsAllocated() const {
    return next_synth_thread_ - kFirstSynthThread;
  }

  // Allocates and appends the next per-CPU synthetic thread ("CPU <index>"),
  // returning its tid. Must be called before any process synthetic threads are
  // added via AddThread() or ResolveOrCreateThread().
  int32_t AddCpuThread() {
    PERFETTO_DCHECK(process_synth_tids_.empty());
    int32_t tid = AllocateSynthThread();
    cpu_synth_tids_.push_back(
        {tid, "CPU " + std::to_string(cpu_synth_tids_.size())});
    return tid;
  }

  // Allocates and registers a process synthetic thread with the given name,
  // returning its tid, or std::nullopt if the synthetic thread pool is
  // exhausted (SynthThreadsAllocated() >= kMaxSynthThreads).
  std::optional<int32_t> AddThread(std::string name) {
    if (!CanAllocateSynthThread()) {
      return std::nullopt;
    }
    int32_t tid = AllocateSynthThread();
    process_synth_tids_.emplace(ProcessThreadKey{nullptr, tid},
                                SyntheticThread{tid, std::move(name)});
    return tid;
  }

  // Resolves real thread `tid` at `ts` using `context_`'s timeline and target
  // UID: returns `tid` unchanged if it belongs to the target package, otherwise
  // returns (creating on demand) a process synthetic thread for this
  // `(owning process TaskLifecycle, tid)` pair. Returns std::nullopt if the
  // synthetic thread pool is exhausted.
  std::optional<int32_t> ResolveOrCreateThread(int32_t tid, uint64_t ts);

  // Resolves real process `pid` at `ts` using `context_`: returns `pid`
  // unchanged if it belongs to the target package, otherwise returns the
  // synthetic process `tgid()`.
  int32_t ResolveProcess(int32_t pid, uint64_t ts) const;

  // True if `tid` is a process (non-CPU) synthetic thread allocated on this
  // SyntheticProcess. O(1) range check because per-CPU threads are always
  // allocated contiguously before process synthetic threads.
  bool IsProcessSyntheticTid(int32_t tid) const {
    const int32_t first_process_tid =
        tgid_ + static_cast<int32_t>(cpu_synth_tids_.size()) + 1;
    return tid >= first_process_tid && tid <= next_synth_thread_;
  }

 private:
  struct ProcessThreadKey {
    // Owning process's TaskLifecycle (not the thread's), or nullptr if
    // unresolved. Combined with `tid` to guard against PID/TID reuse.
    const ProcessThreadTimeline::TaskLifecycle* process = nullptr;
    int32_t tid = 0;

    bool operator==(const ProcessThreadKey& o) const {
      return process == o.process && tid == o.tid;
    }

    struct Hash {
      size_t operator()(const ProcessThreadKey& k) const {
        uint64_t h = reinterpret_cast<uintptr_t>(k.process) * 1000003u ^
                     static_cast<uint32_t>(k.tid);
        return static_cast<size_t>(h ^ (h >> 32));
      }
    };
  };

  // Computes the synthetic thread name from its owning process lifecycle.
  static std::string ComputeThreadName(
      const ProcessThreadTimeline::TaskLifecycle* process);

  // This is the last allocated tid. Using a tid equal to or less than this tid
  // risks a collision with another tid. If a tid is ever created (by a
  // primitive) this should be advanced to the max between this value and the
  // new tid.
  //
  // On a 64 bit machine, the max pid limit is 2^22 (approximately 4 million).
  // Perfetto uses a 32 (signed) int for the pid. Even in this case, there is
  // room for 2^9 synthetic threads (2 ^ (31 - 22) = 2 ^ 9).
  //
  // Furthermore, ther Android source code return 4194304 (2 ^ 22) on 64 bit
  // devices.
  //
  //  /proc/sys/kernel/pid_max (since Linux 2.5.34)
  //      This file specifies the value at which PIDs wrap around
  //      (i.e., the value in this file is one greater than the
  //      maximum PID).  PIDs greater than this value are not
  //      allocated; thus, the value in this file also acts as a
  //      system-wide limit on the total number of processes and
  //      threads.  The default value for this file, 32768, results
  //      in the same range of PIDs as on earlier kernels.  On
  //      32-bit platforms, 32768 is the maximum value for pid_max.
  //      On 64-bit systems, pid_max can be set to any value up to
  //      2^22 (PID_MAX_LIMIT, approximately 4 million).
  //
  // SOURCE: https://man7.org/linux/man-pages/man5/proc.5.html
  static constexpr int32_t kFirstSynthThread = 1 << 22;

  int32_t AllocateSynthThread() { return ++next_synth_thread_; }

  const Context* context_ = nullptr;
  int32_t next_synth_thread_ = kFirstSynthThread;
  int32_t tgid_;

  // Per-CPU synthetic threads ("CPU 0", "CPU 1", ...).
  std::vector<SyntheticThread> cpu_synth_tids_;

  // Process synthetic threads keyed by (owning process TaskLifecycle, real tid)
  // for O(1) lookup and deduplication.
  std::unordered_map<ProcessThreadKey, SyntheticThread, ProcessThreadKey::Hash>
      process_synth_tids_;
};

// Primitives should be stateless. All state should be stored in the context.
// Primitives should depend on data in the context, not the origin of the data.
// This allows primitives to be swapped out or work together to populate data
// needed by another primitive.
//
// For this to work, primitives are divided into three types:
//
//  `CollectPrimitive` :  Reads data from trace packets and saves low-level data
//                        in the context.
//
//  `BuildPrimitive` :    Reads low-level data from the context and builds
//                        high-level (read-optimized) data structures.
//
//  `TransformPrimitive`: Reads high-level data from the context and modifies
//                        trace packets.
class Context {
 public:
  // Each packet will have a trusted uid. This is the package emitting the
  // event. In production we only expect to see system uids. 9999 is the
  // last allowed uid (allow all uids less than or equal to 9999).
  static constexpr int32_t kMaxTrustedUid = 9999;

  // The uid of traced_probes (AID_NOBODY), the producer that writes the
  // package list, process trees and process stats.
  static constexpr int32_t kTracedProbesUid = 9999;

  // The package that should not be redacted. This must be populated before
  // running any primitives.
  std::string package_name;

  // The package list maps a package name to a uid. It is possible for multiple
  // package names to map to the same uid, for example:
  //
  //    packages {
  //      name: "com.google.android.gms"
  //      uid: 10113
  //      debuggable: false
  //      profileable_from_shell: false
  //      version_code: 235013038
  //    }
  //
  // Processes reference their package using a uid:
  //
  //    processes {
  //      pid: 18176
  //      ppid: 904
  //      cmdline: "com.google.android.gms.persistent"
  //      uid: 10113
  //    }
  //
  // An oddity within Android is that two or more processes can reference the
  // same package using different uids:
  //
  //    A = package(M * 100000 + X)
  //    B = package(N * 100000 + X)
  //
  // A and B map to the same package. This happens when there are two or more
  // profiles on the device (e.g. a work profile and a personal profile).
  //
  // From the example above:
  //
  //  uid = package_uid_for("com.google.android.gms")
  //  pid = main_thread_for(uid)
  //  ASSERT(pid == 18176)
  //
  // However, if there is another profile:
  //
  //    processes {
  //      pid: 18176
  //      ppid: 904
  //      cmdline: "com.google.android.gms.persistent"
  //      uid: 10113 (User 0)
  //    }
  //    processes {
  //      pid: 21388
  //      ppid: 904
  //      cmdline: "com.google.android.gms.persistent"
  //      uid: 1010113 (User 10)
  //    }
  //
  // The logic from before still hold, however, if the traced process was pid
  // 21388, it will be merged with the other threads.
  //
  // Holds the full per-user UID (e.g. 1010113) when an explicit target UID is
  // passed to trace_redactor (with `normalize_uid == false`), or the normalized
  // UID (e.g. 10113) extracted from `PackagesList` when no target UID is passed
  // (with `normalize_uid == true`).
  std::optional<uint64_t> package_uid;

  // When true (no explicit target UID was provided), process UIDs in the
  // timeline are normalized via `NormalizeUid` so secondary user / Work Profile
  // processes match the normalized UID from `PackagesList`. When false (an
  // explicit `--uid` was provided), full per-user UIDs are preserved in the
  // timeline for strict multi-user isolation.
  bool normalize_uid = false;

  // Returns true if `uid` (e.g. a packet's trusted_uid) belongs to the target
  // package: a normalized comparison when `normalize_uid` is true, an exact one
  // otherwise. This is the same rule the timeline applies (it stores
  // normalized uids when `normalize_uid` is true). Not for PackagesList uids,
  // which never carry a user id (PrunePackageList always normalizes).
  bool IsTargetUid(int32_t uid) const {
    PERFETTO_DCHECK(package_uid.has_value());
    if (PERFETTO_UNLIKELY(uid < 0)) {
      return false;
    }
    auto u = static_cast<uint64_t>(uid);
    return normalize_uid ? NormalizeUid(u) == NormalizeUid(*package_uid)
                         : u == *package_uid;
  }

  // Returns true if the packet was written by an app uid other than the
  // target.
  bool IsOtherAppPacket(
      const protos::pbzero::TracePacket::Decoder& packet) const {
    return packet.has_trusted_uid() && packet.trusted_uid() > kMaxTrustedUid &&
           !IsTargetUid(packet.trusted_uid());
  }

  // The timestamp when tracing started, collected from TracingServiceEvent.
  // This is used to avoid merging events across the start of tracing, which
  // can result in events being dropped during parsing.
  std::optional<uint64_t> tracing_started_ts;

  // Trace packets contain a "one of" entry called "data". This field can be
  // thought of as the message. A track packet with have other fields along
  // side "data" (e.g. "timestamp"). These fields can be thought of as metadata.
  //
  // A message should be removed if:
  //
  //  ...we know it contains too much sensitive information
  //
  //  ...we know it contains sensitive information and we know how to remove
  //        the sensitive information, but don't have the resources to do it
  //        right now
  //
  //  ...we know it provide little value
  //
  // "trace_packet_allow_list" contains the field ids of trace packets we want
  // to pass onto later transformations. Examples are:
  //
  //    - protos::pbzero::TracePacket::kProcessTreeFieldNumber
  //    - protos::pbzero::TracePacket::kProcessStatsFieldNumber
  //    - protos::pbzero::TracePacket::kClockSnapshotFieldNumber
  //
  // If the mask is set to 0x00, all fields would be removed. This should not
  // happen as some metadata provides context between packets.
  //
  // TracePacket has kForTestingFieldNumber which is set to 900.
  using TracePacketMask = std::bitset<1024>;
  TracePacketMask packet_mask;

  // Subset of `packet_mask` allowed on packets written by app UIDs
  // (`WriterType::kApp`), preventing a target app from injecting spoofed system
  // payloads (e.g. ftrace_events or process_tree).
  TracePacketMask app_packet_mask;

  // Ftrace packets contain a "one of" entry called "event". Within the scope of
  // a ftrace event, the event can be considered the payload and other other
  // values can be considered metadata (e.g. timestamp and pid).
  //
  // A ftrace event should be removed if:
  //
  //  ... we know it contains too much sensitive information
  //
  //  ... we know it contains sensitive information and we have some ideas on
  //      to remove it, but don't have the resources to do it right now (e.g.
  //      print).
  //
  //  ... we don't see value in including it
  //
  // "ftrace_packet_allow_list" contains field ids of ftrace packets that we
  // want to pass onto later transformations. An example would be:
  //
  //  ... kSchedWakingFieldNumber because it contains cpu activity information
  //
  // Compared against track days, the rules around removing ftrace packets are
  // complicated because...
  //
  //  packet {
  //    ftrace_packets {  <-- ONE-OF    (1)
  //      event {         <-- REPEATED  (2)
  //        cpu_idle { }  <-- ONE-OF    (3)
  //      }
  //      event { ... }
  //    }
  //  }
  //
  //  1.  A ftrace packet will populate the one-of slot in the trace packet.
  //
  //  2.  A ftrace packet can have multiple events
  //
  //  3.  In this example, a cpu_idle event populates the one-of slot in the
  //      ftrace event
  //
  // Ftrace event has kMaliMaliPMMCURESETWAITFieldNumber which is set to 532.
  using FtraceEventMask = std::bitset<1024>;
  FtraceEventMask ftrace_mask;

  //  message SuspendResumeFtraceEvent {
  //    optional string action = 1 [(datapol.semantic_type) = ST_NOT_REQUIRED];
  //    optional int32 val = 2;
  //    optional uint32 start = 3 [(datapol.semantic_type) = ST_NOT_REQUIRED];
  //  }
  //
  // The "action" in SuspendResumeFtraceEvent is a free-form string. There are
  // some know and expected values. Those values are stored here and all events
  // who's action value is not found here, the ftrace event will be dropped.
  base::FlatSet<std::string> suspend_result_allow_list;

  // The timeline is a query-focused data structure that connects a pid to a
  // uid at specific point in time.
  //
  // A timeline has two modes:
  //
  //    1. write-only
  //    2. read-only
  //
  // Attempting to use the timeline incorrectly results in undefined behaviour.
  //
  // To use a timeline, the primitive needs to be "built" (add events) and then
  // "sealed" (transition to read-only).
  //
  // A timeline must have Sort() called to change from write-only to read-only.
  // After Sort(), Flatten() and Reduce() can be called (optional) to improve
  // the practical look-up times (compared to theoretical look-up times).
  std::unique_ptr<ProcessThreadTimeline> timeline;

  // All frame events:
  //
  //  - ActualDisplayFrame
  //  - ActualSurfaceFrame
  //  - ExpectedDisplayFrame
  //  - ExpectedSurfaceFrame
  //
  // Connect a time, a pid, and a cookie value. Cookies are unique within a
  // trace, so if a cookie was connected to the target package, it can always be
  // used.
  //
  // End events (i.e. FrameEnd) only have a time and cookie value. The cookie
  // value connects it to its start time.
  //
  // In the collect phase, all start events are collected and converted to a
  // simpler structure.
  //
  // In the build phase, the cookies are filtered to only include the ones that
  // belong to the target package. This is down in the build phase, and not the
  // collect phase, because the timeline is needed to determine if the cookie
  // belongs to the target package.
  std::vector<FrameCookie> global_frame_cookies;

  // The collect of cookies that belong to the target package. Because cookie
  // values are unique within the scope of the trace, pid and time are no longer
  // needed and a set can be used for faster queries.
  std::unordered_set<int64_t> package_frame_cookies;

  std::optional<SystemInfo> system_info;

  std::unique_ptr<SyntheticProcess> synthetic_process;

  RedactorClockConverter clock_converter;

  struct ProcessTreeProcess {
    std::vector<std::string> cmdline;
    bool is_kthread = false;
    int32_t pid = 0;
    int32_t ppid = 0;
    int32_t uid = 0;
    std::optional<uint64_t> process_start_from_boot;
  };

  struct ProcessTreeThread {
    int32_t tid = 0;
    int32_t tgid = 0;
    std::string name;
  };

  struct MergedProcessTree {
    std::unordered_map<int32_t, ProcessTreeProcess> processes_by_pid;
    std::unordered_map<int32_t, ProcessTreeThread> threads_by_tid;
    uint64_t timestamp = 0;
    int32_t trusted_uid = 0;
    bool collected_global_packet_fields = false;
  };

  // Deduplicated representation of all processes and threads in the trace.
  // Used to produce the final process tree packets.
  std::optional<MergedProcessTree> merged_process_tree;

  // Number of ProcessTree packets seen in Pass 1 (used by dynamic Pass 2 to
  // skip merging when <= 1 snapshot exists).
  uint32_t process_tree_packets = 0;

  // Scratch state owned by CollectTimelineEvents when back-dating is enabled
  // (see CollectTimelineEvents::set_backdate_first_open). Cleared in End().
  struct TimelineBackdating {
    // Per pid: (timestamp of its earliest process snapshot, process start
    // from that snapshot), so a start is only paired with the open event it
    // came from.
    std::unordered_map<int32_t, std::pair<uint64_t, uint64_t>>
        first_snapshot_start;
  };
  TimelineBackdating timeline_backdating;

  // Heap dump redaction state (see CollectHeapDumps). Independent of the target
  // package so it does not depend on the order of packets in the trace.
  base::FlatHashMap<HeapDumpKey, HeapDumpSequence, HeapDumpKey::Hasher>
      heap_dump_sequences;

  // Returns true if `key` is recorded in `heap_dump_sequences` as a complete
  // heap dump.
  bool IsHeapDumpComplete(const HeapDumpKey& key) const {
    const HeapDumpSequence* seq = heap_dump_sequences.Find(key);
    return seq != nullptr && seq->is_complete;
  }

  // Transform-phase counters updated directly by FilterUntrustedAppPackets,
  // PruneMissingUidPackets, AllowTargetDeobfuscationMapping and PruneHeapDumps
  // (`mutable` on Context because TransformPrimitive::Transform takes
  // `const Context&`).
  struct Stats {
    uint32_t untrusted_app_packets_dropped = 0;
    uint32_t missing_uid_packets_dropped = 0;
    uint32_t deobfuscation_mappings_kept = 0;
  };
  mutable Stats stats;

  // Paired atrace BEGIN/END slices collected in pass 1 by AtraceCollector,
  // grouped by AtraceEventType.
  std::optional<AtraceEvents> atrace_events;

  // Pass 1: facts gathered by VerifyIntegrity from system-written packets and
  // evaluated in its End(): the trace_config and the trace_stats can come in
  // any order.
  struct IntegrityState {
    // Number of system-written trace_config packets seen.
    uint32_t trace_config_count = 0;
    // A data source entry without a config (unknown target buffer).
    bool unknown_data_source = false;
    // "Timeline" buffers: targeted by a data source that may produce process
    // timeline / identity data (linux.process_stats, android.packages_list,
    // an unnamed data source, or a linux.ftrace data source that may enable
    // task_newtask, task_rename or sched_process_free). Never lenient.
    std::set<uint32_t> timeline_buffers;
    // Buffers (position in TraceStats::buffer_stats) with Perfetto-level loss.
    std::set<uint32_t> buffers_with_patch_failures;
    std::set<uint32_t> buffers_with_packet_loss;
  };
  std::optional<IntegrityState> integrity;
};

// True if `tid` is a process (non-CPU) synthetic thread on SyntheticProcess.
// These threads must not be merged into the per-CPU synthetic threads
// (MergeThreadsPids) and their print events are kept (RedactProcessEvents).
inline bool IsProcessSyntheticTid(const Context& context, int32_t tid) {
  return context.synthetic_process &&
         context.synthetic_process->IsProcessSyntheticTid(tid);
}

// The one "is this the target?" rule for kernel threads and processes.
// Delegates to ProcessThreadTimeline::PidConnectsToUid() (which resolves
// `pid_or_tid` to its TaskLifecycle and checks its authoritative uid, ignoring
// zygote records and failing closed on conflicts).
inline bool PidConnectsToTargetUid(const Context& context,
                                   int32_t pid_or_tid,
                                   uint64_t ts) {
  return context.timeline && context.package_uid.has_value() &&
         context.timeline->PidConnectsToUid(ts, pid_or_tid,
                                            *context.package_uid);
}

// True if the synthetic process holds process (non-CPU) synthetic threads.
// When a trace has <= 1 ProcessTree packet, Pass 2 must still run
// AugmentProcessTrees so these threads are emitted.
inline bool HasProcessSyntheticThreads(const Context& context) {
  return context.synthetic_process &&
         context.synthetic_process->process_thread_count() > 0;
}

// Common base class for all redaction primitives. Primitives may override
// ShouldExecute() to opt out of running for a pass based on `Context`.
class RedactionPrimitive {
 public:
  virtual ~RedactionPrimitive();

  // Returns false to skip this primitive for the current pass based on
  // `context`. Evaluated before the primitive's phase executes.
  virtual bool ShouldExecute(const Context& context) const;
};

// Extracts low-level data from the trace and writes it into the context. The
// life cycle of a collect primitive is:
//
//  primitive.Begin(&context);
//
//  for (auto& packet : packets) {
//    primitive.Collect(packet, &context);
//  }
//
//  primitive.End(&context);
class CollectPrimitive : public RedactionPrimitive {
 public:
  ~CollectPrimitive() override;

  // Called once before the first call to Collect(...).
  virtual base::Status Begin(Context*) const;

  // Reads a trace packet and updates the context.
  virtual base::Status Collect(const protos::pbzero::TracePacket::Decoder&,
                               Context*) const = 0;

  // Called once after the last call to Collect(...).
  virtual base::Status End(Context*) const;
};

// Responsible for converting low-level data from the context and storing it in
// the context (high-level data).
class BuildPrimitive : public RedactionPrimitive {
 public:
  ~BuildPrimitive() override;

  // Reads low-level data from the context and writes high-level data to the
  // context.
  virtual base::Status Build(Context* context) const = 0;
};

// Responsible for modifying trace packets using data from the context.
class TransformPrimitive : public RedactionPrimitive {
 public:
  ~TransformPrimitive() override;

  // Modifies a packet using data from the context.
  virtual base::Status Transform(const Context& context,
                                 std::string* packet) const = 0;
};

// Responsible for producing new trace packets using data from the context.
// Augment primitives are executed after the Transform phase, and all generated
// packets are appended to the end of the trace.
class AugmentPrimitive : public RedactionPrimitive {
 public:
  ~AugmentPrimitive() override;

  // Generates a trace packet using data from the context and writes it into
  // `packet`. Returns base::OkStatus() on success.
  // When no more packets are available to generate, `packet` is left empty.
  virtual base::Status Augment(const Context& context, std::string* packet) = 0;
};

// Responsible for validating data from the context, returning an error if
// validation fails.
class ValidatorPrimitive : public RedactionPrimitive {
 public:
  ~ValidatorPrimitive() override;

  // Checks the context and returns an error status if validation fails.
  virtual base::Status Validate(const Context& context) const = 0;
};

inline WriterType GetWriterType(
    const protos::pbzero::TracePacket::Decoder& packet) {
  if (PERFETTO_UNLIKELY(!packet.has_trusted_uid())) {
    return WriterType::kMissingUid;
  }
  return packet.trusted_uid() > Context::kMaxTrustedUid ? WriterType::kApp
                                                        : WriterType::kSystem;
}

}  // namespace perfetto::trace_redaction

#endif  // SRC_TRACE_REDACTION_TRACE_REDACTION_FRAMEWORK_H_
