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

#ifndef SRC_TRACE_REDACTION_BINDER_TRANSACTION_INDEX_H_
#define SRC_TRACE_REDACTION_BINDER_TRANSACTION_INDEX_H_

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace perfetto::trace_redaction {

class ProcessThreadTimeline;
class SyntheticProcess;

// Compact in-memory record of a kernel `binder_transaction` ftrace event (the
// sender side). Collected by CollectBinderTransactions and freed by
// BuildBinderTransactions.
//
// Example ftrace event represented:
//   event {
//     timestamp: 1000
//     pid: 101                  # -> tid (sending thread)
//     binder_transaction {
//       debug_id: 42            # -> debug_id
//       to_proc: 200            # -> to_proc
//       to_thread: 0            # -> to_thread (0 for normal pool dispatch)
//       reply: 0                # -> reply (0 = request, 1 = reply)
//       code: 7                 # -> code (AIDL transaction code)
//       flags: 16               # -> flags (bit 0 = TF_ONE_WAY)
//     }
//   }
struct RawBinderSend {
  int32_t debug_id = 0;   // Kernel-assigned transaction ID pairing send/recv.
  int32_t tid = 0;        // Sending thread ID (ftrace event pid).
  uint64_t ts = 0;        // Ftrace event timestamp in nanoseconds.
  int32_t reply = 0;      // Non-zero if this event is a synchronous reply.
  int32_t to_proc = 0;    // Target process ID (tgid) receiving the transaction.
  int32_t to_thread = 0;  // Target thread ID (0 if dispatched to thread pool).
  uint32_t code = 0;      // Transaction method code (from Parcel/AIDL).
  uint32_t flags = 0;     // Binder transaction flags (bit 0 = TF_ONE_WAY).
};

// Compact in-memory record of a kernel `binder_transaction_received` ftrace
// event (the receiver side).
//
// Example ftrace event represented:
//   event {
//     timestamp: 1010
//     pid: 201                  # -> tid (receiving thread)
//     binder_transaction_received {
//       debug_id: 42            # -> debug_id
//     }
//   }
struct RawBinderReceive {
  int32_t debug_id = 0;  // Kernel transaction ID matching RawBinderSend.
  int32_t tid = 0;       // Receiving thread ID (ftrace event pid).
  uint64_t ts = 0;       // Ftrace event timestamp in nanoseconds.
};

// Compact in-memory record of a kernel `binder_transaction_alloc_buf` ftrace
// event (emitted on the sending thread when allocating the parcel buffer).
//
// Example ftrace event represented:
//   event {
//     timestamp: 1001
//     pid: 101                  # -> tid (sending thread)
//     binder_transaction_alloc_buf {
//       debug_id: 42            # -> debug_id
//       data_size: 128          # (preserved in packet on rewrite)
//       offsets_size: 8         # (preserved in packet on rewrite)
//     }
//   }
struct RawBinderAlloc {
  int32_t debug_id = 0;  // Kernel transaction ID matching RawBinderSend.
  int32_t tid = 0;       // Sending thread ID (ftrace event pid).
  uint64_t ts = 0;       // Ftrace event timestamp in nanoseconds.
};

// Compact in-memory record of a binder-relevant ftrace `print` event.
//
// CollectBinderTransactions buffers B/E (and malformed B/E) records in
// RawBinderRecords::raw_atrace_prints_by_tid; non-B/E prints (counters C|,
// async S|/F|, free-form text) are ignored at collection time.
class RawBinderPrint {
 public:
  // Max length of a kept AIDL/HIDL server slice name.
  static constexpr size_t kMaxServerNameLength = 256;

  enum class Kind : uint8_t {
    kBegin,      // "B|<tgid>|<name>" (non-AIDL slice; tracks stack nesting).
    kAidlBegin,  // "B|<tgid>|<name>" matching IsAidlServerSlice(name).
    kEnd,        // "E|<tgid>" or "E".
    kOther,      // Non-B/E payload (C|, S|, F|, free-form, ...).
    kMalformed,  // Starts with 'B' or 'E' but does not match atrace grammar.
  };

  // True if `name` is a binder AIDL/HIDL server slice name matching trace
  // processor's android.binder module ("AIDL::*::server", "AIDL::*Server", or
  // "HIDL::*::server"), non-empty, at most kMaxServerNameLength bytes long,
  // and containing no '|'.
  static bool IsAidlServerSlice(std::string_view name);

  // Parses an atrace `print` buffer into its Kind and timestamp without
  // retaining the buffer text. Accepts the exact formats written by atrace
  // ("B|<digits>|<name>", "E|<digits>", "E|<digits>|*", or bare "E"),
  // optionally followed by a single trailing '\n'. Anything starting with 'B'
  // or 'E' that does not match is classified as kMalformed.
  static RawBinderPrint Parse(std::string_view buf, uint64_t ts = 0);

  // Validates `buf` as an expected binder slice edge (`kAidlBegin` when
  // `expect_begin` is true, `kEnd` when false) and returns the buffer with its
  // tgid rewritten to `tgid` ("B|<tgid>|<name>" or "E|<tgid>", preserving any
  // trailing '\n'). Returns std::nullopt if `buf` does not match the expected
  // edge kind.
  static std::optional<std::string> RewriteTgid(std::string_view buf,
                                                int32_t tgid,
                                                bool expect_begin);

  Kind kind() const { return kind_; }
  uint64_t ts() const { return ts_; }

 private:
  uint64_t ts_ = 0;
  Kind kind_ = Kind::kOther;
};

// Represents all raw kernel binder ftrace events (`binder_transaction`,
// `binder_transaction_received`, and `binder_transaction_alloc_buf`) for a
// specific `debug_id` — i.e., one directed binder message (either a request
// or a reply). If the same `debug_id` appears more than once for a given event
// kind, that slot is cleared and marked ambiguous so it will not be joined
// (fail closed).
struct RawBinderMessage {
  std::optional<RawBinderSend> send;
  std::optional<RawBinderReceive> receive;
  std::optional<RawBinderAlloc> alloc;

  bool send_ambiguous = false;
  bool receive_ambiguous = false;
  bool alloc_ambiguous = false;

  void RecordSend(const RawBinderSend& value) {
    if (send.has_value() || send_ambiguous) {
      send.reset();
      send_ambiguous = true;
    } else {
      send = value;
    }
  }

  void RecordReceive(const RawBinderReceive& value) {
    if (receive.has_value() || receive_ambiguous) {
      receive.reset();
      receive_ambiguous = true;
    } else {
      receive = value;
    }
  }

  void RecordAlloc(const RawBinderAlloc& value) {
    if (alloc.has_value() || alloc_ambiguous) {
      alloc.reset();
      alloc_ambiguous = true;
    } else {
      alloc = value;
    }
  }
};

// Raw kernel binder events and B/E atrace print records collected in pass 1.
// Only populated between CollectBinderTransactions and BuildBinderTransactions.
struct RawBinderRecords {
  // Set once CollectBinderTransactions inspects the first trusted system
  // trace_config packet, allowing subsequent ftrace bundles to be fast-skipped
  // when binder mode is disabled.
  bool config_seen = false;

  std::unordered_map<int32_t, RawBinderMessage> messages_by_debug_id;

  // B/E (and malformed B/E) ftrace `print` records bucketed by kernel tid.
  std::unordered_map<int32_t, std::vector<RawBinderPrint>>
      raw_atrace_prints_by_tid;

  void ClearData() {
    messages_by_debug_id.clear();
    raw_atrace_prints_by_tid.clear();
  }
};

// Identifies a kept foreign binder atrace `print` event by (kernel tid, ts).
struct AtraceEventKey {
  int32_t tid = 0;  // Kernel-stamped thread ID (ftrace event pid).
  uint64_t ts = 0;  // Ftrace event timestamp in nanoseconds.

  bool operator==(const AtraceEventKey& o) const {
    return tid == o.tid && ts == o.ts;
  }

  struct Hash {
    size_t operator()(const AtraceEventKey& k) const {
      uint64_t h = k.ts * 1000003u ^ static_cast<uint32_t>(k.tid);
      return static_cast<size_t>(h ^ (h >> 32));
    }
  };
};

// Rewritten identifiers for a kept BinderTransaction, populated by
// PopulateBinderAnonymization. When absent on a BinderTransaction,
// RedactBinderEvents drops all kernel events belonging to that transaction.
struct AnonymizedBinderFields {
  int32_t request_debug_id = 0;  // Densely renumbered request debug_id.
  int32_t sender_tid = 0;        // Rewritten sender ftrace pid.
  int32_t receiver_tid = 0;      // Rewritten receiver ftrace pid.
  int32_t to_proc = 0;           // Rewritten request to_proc.
  int32_t to_thread = 0;         // Rewritten request to_thread.

  // Populated iff BinderTransaction::reply is present.
  int32_t reply_debug_id = 0;      // Densely renumbered reply debug_id.
  int32_t reply_to_proc = 0;       // Rewritten reply to_proc.
  int32_t reply_to_thread = 0;     // Rewritten reply to_thread.
  int32_t reply_receiver_tid = 0;  // Rewritten reply receive ftrace pid.

  // Number of kept kernel binder ftrace events for this transaction, tracked
  // for summary stats.
  uint64_t kernel_events = 0;
};

// A binder transaction where a target process instance is the sender, the
// receiver, or both. Joined from the kernel events by debug_id. Kernel ids
// are kept here for matching only and are never written to the output.
struct BinderTransaction {
  static constexpr uint64_t kNoTimestamp = std::numeric_limits<uint64_t>::max();

  // Stable id: position in the by-sender vector.
  uint32_t index = 0;

  // Request (binder_transaction on the sender thread).
  int32_t debug_id = 0;
  int32_t sender_tid = 0;
  uint64_t sent_ts = 0;
  uint32_t code = 0;
  bool oneway = false;
  // to_thread of the request (usually 0).
  int32_t to_thread = 0;

  // binder_transaction_alloc_buf of the request, on sender_tid.
  std::optional<uint64_t> alloc_ts;

  // to_proc of the kernel send event.
  int32_t receiver_pid = 0;

  // From binder_transaction_received.
  int32_t receiver_tid = 0;
  uint64_t received_ts = 0;

  // Next non-reply binder_transaction_received on receiver_tid, or
  // kNoTimestamp if there is none.
  uint64_t next_received_ts = kNoTimestamp;

  bool sender_is_target = false;
  bool receiver_is_target = false;

  // For synchronous transactions: the reply matched on receiver_tid (see
  // BuildBinderTransactions).
  struct Reply {
    int32_t debug_id = 0;
    uint64_t sent_ts = 0;  // binder_transaction(reply=1) on receiver_tid.
    int32_t to_proc = 0;
    int32_t to_thread = 0;
    std::optional<uint64_t> alloc_ts;  // On receiver_tid.
    // binder_transaction_received of the reply (thread and timestamp).
    std::optional<int32_t> received_tid;
    uint64_t received_ts = 0;
  };
  std::optional<Reply> reply;

  // Kept foreign server AIDL atrace slice (BEGIN/END timestamps on
  // `receiver_tid`) verified for this transaction by BuildBinderTransactions,
  // if any.
  struct ServerAidlSlice {
    uint64_t begin_ts = 0;
    uint64_t end_ts = 0;
  };
  std::optional<ServerAidlSlice> server_aidl_slice;

  // Populated by PopulateBinderAnonymization when this transaction is kept;
  // unset if dropped (e.g. debug_id space exhausted).
  std::optional<AnonymizedBinderFields> anonymized;

  // Thread IDs resolved via SyntheticProcess before assigning debug_ids.
  struct ResolvedBinderTids {
    int32_t sender = 0;
    int32_t receiver = 0;
    int32_t to_thread = 0;
    int32_t reply_to_thread = 0;
    int32_t reply_receiver = 0;
  };

  // Resolves every real thread ID referenced by this transaction (and its
  // reply, if any) to either the original target TID or a synthetic TID under
  // `synth`.
  ResolvedBinderTids ResolveTransactionTids(
      const ProcessThreadTimeline& timeline,
      uint64_t target_uid,
      SyntheticProcess* synth) const;

  // Counts the kernel binder ftrace events belonging to this transaction (for
  // summary stats).
  uint64_t CountKernelEvents() const;

  // Populates `anonymized` in-place by resolving threads/processes via `synth`
  // and assigning densely renumbered debug_ids from `next_debug_id`.
  void PopulateAnonymization(const ProcessThreadTimeline& timeline,
                             uint64_t target_uid,
                             SyntheticProcess* synth,
                             int32_t* next_debug_id);

  // Upper bound for the end of the server-side slice handling this
  // transaction:
  // - Synchronous transactions: the matched reply send timestamp
  //   (`reply->sent_ts`), or std::nullopt if no reply was matched (fail-closed
  //   so a missing or ambiguous sync reply never opens an unbounded window).
  // - Oneway (async) transactions: `next_received_ts` (the next non-reply
  //   binder_transaction_received on `receiver_tid` from any process, or
  //   kNoTimestamp if none). Linux binder ftrace emits no completion event for
  //   oneway calls, so `next_received_ts` is the tightest kernel bound
  //   available; safety is preserved by requiring depth-0 direct children, the
  //   strict `AIDL::`/`HIDL::` server prefix, and at most one earliest slice.
  std::optional<uint64_t> server_end_cap() const {
    if (oneway) {
      return next_received_ts;
    }
    if (!reply.has_value()) {
      return std::nullopt;
    }
    return reply->sent_ts;
  }
};

// Index over target-involved binder transactions. Supports O(log N) lookup by
// receiver thread and timestamp (FindReceiverAt), O(1) lookup by raw kernel
// debug_id (FindByDebugId), O(1) lookup by kept foreign atrace event key
// (FindByAtraceEventKey), and iteration in (sender_tid, sent_ts) order.
class BinderTransactionIndex {
 public:
  // Renumbered debug ids start here. Never derived from kernel values.
  static constexpr int32_t kDebugIdBase = 1;

  struct Stats {
    uint64_t kept_transactions = 0;
    uint64_t kept_kernel_events = 0;
    uint64_t kept_aidl_slices = 0;
    uint64_t dropped_aidl_slices = 0;
    uint64_t debug_id_exhausted = 0;
  };

  BinderTransactionIndex() = default;

  // `transactions` must be sorted by (sender_tid, sent_ts). Each record's
  // `index` is (re)assigned to its position.
  explicit BinderTransactionIndex(std::vector<BinderTransaction> transactions);

  // Transaction delivered to (pid, tid) whose server receive window
  // `[received_ts, min(next_received_ts, *server_end_cap())]` contains `ts`
  // (exclusive of `next_received_ts`, and requiring `server_end_cap()` to be
  // populated: matched reply for sync, `next_received_ts` for oneway). Returns
  // nullptr if none.
  const BinderTransaction* FindReceiverAt(int32_t pid,
                                          int32_t tid,
                                          uint64_t ts) const;

  // Transaction whose request or reply carries raw kernel `debug_id`, or
  // nullptr if none.
  const BinderTransaction* FindByDebugId(int32_t debug_id) const;

  // Transaction owning a kept foreign AIDL atrace BEGIN/END event at `key`, or
  // nullptr if none.
  const BinderTransaction* FindByAtraceEventKey(AtraceEventKey key) const;

  // Stores `slice` on transaction `txn_index` and indexes its BEGIN and END
  // keys for O(1) lookup via FindByAtraceEventKey().
  void IndexServerAidlSlice(uint32_t txn_index,
                            BinderTransaction::ServerAidlSlice slice);

  // Returns the sorted set of unique non-target receiver thread IDs present in
  // this index.
  std::set<int32_t> GetForeignReceiverThreads() const;

  const BinderTransaction* Get(uint32_t index) const {
    return index < by_sender_.size() ? &by_sender_[index] : nullptr;
  }

  size_t size() const { return by_sender_.size(); }

  const std::vector<BinderTransaction>& transactions() const {
    return by_sender_;
  }

  // Mutable access to populate `BinderTransaction::anonymized` in-place (must
  // not reorder or resize).
  std::vector<BinderTransaction>& GetAllBinderTransactions() {
    return by_sender_;
  }

  const Stats& GetStats() const { return stats_; }
  Stats& GetStats() { return stats_; }

 private:
  struct ReceiverKey {
    int32_t pid = 0;
    int32_t tid = 0;

    bool operator==(const ReceiverKey& o) const {
      return pid == o.pid && tid == o.tid;
    }

    struct Hash {
      size_t operator()(const ReceiverKey& k) const {
        uint64_t v =
            (static_cast<uint64_t>(static_cast<uint32_t>(k.pid)) << 32) |
            static_cast<uint32_t>(k.tid);
        v ^= v >> 30;
        v *= 0xbf58476d1ce4e5b9ULL;
        v ^= v >> 27;
        v *= 0x94d049bb133111ebULL;
        v ^= v >> 31;
        return static_cast<size_t>(v);
      }
    };
  };

  std::vector<BinderTransaction> by_sender_;

  // Per-(receiver_pid, receiver_tid) indices into by_sender_, sorted by
  // received_ts.
  std::unordered_map<ReceiverKey, std::vector<uint32_t>, ReceiverKey::Hash>
      by_receiver_;

  // Raw kernel debug_id (request or reply) -> index into by_sender_.
  std::unordered_map<int32_t, uint32_t> by_debug_id_;

  // Kept foreign AIDL print {tid, begin_ts/end_ts} -> index into by_sender_.
  std::unordered_map<AtraceEventKey, uint32_t, AtraceEventKey::Hash>
      by_atrace_key_;

  Stats stats_;
};

}  // namespace perfetto::trace_redaction

#endif  // SRC_TRACE_REDACTION_BINDER_TRANSACTION_INDEX_H_
