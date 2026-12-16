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
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace perfetto::trace_redaction {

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

}  // namespace perfetto::trace_redaction

#endif  // SRC_TRACE_REDACTION_BINDER_TRANSACTION_INDEX_H_
