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

#include "src/trace_redaction/build_binder_transactions.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "src/trace_redaction/binder_transaction_index.h"

namespace perfetto::trace_redaction {
namespace {

// A non-reply binder receive event on a thread's timeline. `transaction` points
// into `all_transactions` for a received request (reply == 0), or is nullptr
// for an unpaired receive (which conservatively caps windows and invalidates
// the reply stack).
struct BinderReceive {
  // Timestamp of the `binder_transaction_received` event. Stored here (in
  // addition to `transaction->received_ts`) so unpaired receives with
  // `transaction == nullptr` can still be sorted chronologically, cap the
  // preceding transaction's `next_received_ts`, and invalidate the reply stack.
  uint64_t ts = 0;
  BinderTransaction* transaction = nullptr;
};

using ReceivesByTid = std::unordered_map<int32_t, std::vector<BinderReceive>>;
using RepliesByTid =
    std::unordered_map<int32_t, std::vector<BinderTransaction::Reply>>;

// Returns the alloc_buf timestamp if `msg` has a unique alloc on `send_tid`.
std::optional<uint64_t> AllocTsForSend(const RawBinderMessage& msg,
                                       int32_t send_tid) {
  if (msg.alloc.has_value() && msg.alloc->tid == send_tid) {
    return msg.alloc->ts;
  }
  return std::nullopt;
}

// Populates a BinderTransaction from a request message's send, receive, and
// optional alloc_buf events.
BinderTransaction BuildRequestTransaction(const RawBinderMessage& msg) {
  const RawBinderSend& send = *msg.send;
  const RawBinderReceive& receive = *msg.receive;

  BinderTransaction txn;
  txn.debug_id = send.debug_id;
  txn.sender_tid = send.tid;
  txn.sent_ts = send.ts;
  txn.code = send.code;
  txn.oneway = (send.flags & BuildBinderTransactions::kFlagOneway) != 0;
  txn.to_thread = send.to_thread;
  txn.alloc_ts = AllocTsForSend(msg, send.tid);
  txn.receiver_pid = send.to_proc;
  txn.receiver_tid = receive.tid;
  txn.received_ts = receive.ts;
  return txn;
}

// Populates a BinderTransaction::Reply from a reply message's send, optional
// receive, and optional alloc_buf events.
BinderTransaction::Reply BuildReply(const RawBinderMessage& msg) {
  const RawBinderSend& reply_send = *msg.send;

  BinderTransaction::Reply reply;
  reply.debug_id = reply_send.debug_id;
  reply.sent_ts = reply_send.ts;
  reply.to_proc = reply_send.to_proc;
  reply.to_thread = reply_send.to_thread;
  reply.alloc_ts = AllocTsForSend(msg, reply_send.tid);
  if (msg.receive.has_value()) {
    reply.received_tid = msg.receive->tid;
    reply.received_ts = msg.receive->ts;
  }
  return reply;
}

// Builds BinderTransaction and Reply objects from `raw` and buckets receives
// and replies by server thread (tid).
void CreateBinderReceivesAndReplies(
    const RawBinderRecords& raw,
    std::vector<BinderTransaction>* all_transactions,
    ReceivesByTid* receives_by_tid,
    RepliesByTid* replies_by_tid) {
  // Reserve upfront so pointers into `all_transactions` remain valid while
  // populating `receives_by_tid`.
  all_transactions->reserve(raw.messages_by_debug_id.size());

  for (const auto& [debug_id, msg] : raw.messages_by_debug_id) {
    if (msg.send.has_value() && msg.send->reply == 0) {
      if (!msg.receive.has_value()) {
        continue;
      }
      all_transactions->push_back(BuildRequestTransaction(msg));
      (*receives_by_tid)[msg.receive->tid].push_back(
          {msg.receive->ts, &all_transactions->back()});
    } else if (msg.send.has_value() && msg.send->reply != 0) {
      (*replies_by_tid)[msg.send->tid].push_back(BuildReply(msg));
    } else if (msg.receive.has_value()) {
      // Record unpaired receives with a null transaction pointer.
      (*receives_by_tid)[msg.receive->tid].push_back(
          {msg.receive->ts, nullptr});
    }
  }
}

// Sets each transaction's `next_received_ts` in-place from sorted `receives`.
void PopulateNextReceivedTs(const std::vector<BinderReceive>& receives) {
  uint64_t next_non_reply_ts = BinderTransaction::kNoTimestamp;
  for (size_t idx = receives.size(); idx-- > 0;) {
    if (receives[idx].transaction != nullptr) {
      receives[idx].transaction->next_received_ts = next_non_reply_ts;
    }
    next_non_reply_ts = receives[idx].ts;
  }
}

// LIFO stack of pending synchronous binder requests on a single server thread.
// Invariant: whenever `pending_requests_` is empty, `invalidated_` is false.
class ReplyMatchStack {
 public:
  // Called on an unpaired receive (missing send): we don't know if it is a
  // sync request that will later emit a reply, so invalidate open frames until
  // the stack drains to prevent mis-pairing a reply with a pending request.
  void Invalidate() {
    if (!pending_requests_.empty()) {
      invalidated_ = true;
    }
  }

  // Pushes a synchronous request. Oneway (TF_ONE_WAY) requests never emit a
  // reply (their server windows are bounded by `next_received_ts`), so callers
  // only push sync requests.
  void PushSyncRequest(BinderTransaction* txn) {
    pending_requests_.push_back(txn);
  }

  // Pops the innermost pending sync request and attaches `reply` if the stack
  // is healthy and `reply.to_thread` agrees with the caller. Clears
  // invalidation once the stack drains completely.
  void ApplyReply(const BinderTransaction::Reply& reply) {
    if (pending_requests_.empty()) {
      return;
    }
    BinderTransaction* top = pending_requests_.back();
    pending_requests_.pop_back();
    const bool target_matches =
        reply.to_thread == 0 || reply.to_thread == top->sender_tid;
    if (!invalidated_ && target_matches) {
      top->reply = reply;
    }
    if (pending_requests_.empty()) {
      invalidated_ = false;
    }
  }

  bool HasPendingRequests() const { return !pending_requests_.empty(); }

 private:
  std::vector<BinderTransaction*> pending_requests_;
  bool invalidated_ = false;
};

// Sorts `replies` chronologically and LIFO-matches them against one thread's
// sorted `receives`, populating `txn->reply` in-place.
void MatchReplies(const std::vector<BinderReceive>& receives,
                  std::vector<BinderTransaction::Reply>* replies) {
  std::sort(replies->begin(), replies->end(),
            [](const BinderTransaction::Reply& lhs,
               const BinderTransaction::Reply& rhs) {
              return lhs.sent_ts < rhs.sent_ts;
            });

  ReplyMatchStack stack;
  size_t recv_idx = 0;
  size_t reply_idx = 0;

  // Two-pointer chronological merge of this thread's sorted receives and reply
  // sends. On an exact timestamp tie, process the reply before the next
  // receive so a thread finishes replying before starting a new request.
  while (recv_idx < receives.size() && reply_idx < replies->size()) {
    if (receives[recv_idx].ts < (*replies)[reply_idx].sent_ts) {
      BinderTransaction* txn = receives[recv_idx++].transaction;
      if (txn == nullptr) {
        stack.Invalidate();
      } else if (!txn->oneway) {
        stack.PushSyncRequest(txn);
      }
      continue;
    }
    stack.ApplyReply((*replies)[reply_idx++]);
  }

  // Drain any remaining replies after the last receive on this thread.
  while (reply_idx < replies->size() && stack.HasPendingRequests()) {
    stack.ApplyReply((*replies)[reply_idx++]);
  }
}

// Sorts each thread's non-reply receives chronologically and populates
// `next_received_ts` in-place to define each transaction's receive window
// `[received_ts, next_received_ts)`.
void CreateBinderReceiveWindows(ReceivesByTid* receives_by_tid) {
  for (auto& [tid, receives] : *receives_by_tid) {
    std::sort(receives.begin(), receives.end(),
              [](const BinderReceive& lhs, const BinderReceive& rhs) {
                return lhs.ts < rhs.ts;
              });
    PopulateNextReceivedTs(receives);
  }
}

// Matches reply sends onto the already-sorted `receives_by_tid` for every
// thread, populating `txn->reply` in-place.
void MatchBinderRepliesForAllThreads(const ReceivesByTid& receives_by_tid,
                                     RepliesByTid* replies_by_tid) {
  for (const auto& [tid, receives] : receives_by_tid) {
    auto replies_for_tid_it = replies_by_tid->find(tid);
    if (replies_for_tid_it == replies_by_tid->end()) {
      continue;
    }
    MatchReplies(receives, &replies_for_tid_it->second);
  }
}

// Filters `all_transactions` to those involving a target process instance
// (sender, receiver, or kernel `to_proc`) and classifies sender/receiver flags.
std::vector<BinderTransaction> FilterTargetTransactions(
    const Context& context,
    std::vector<BinderTransaction>* all_transactions) {
  std::vector<BinderTransaction> target_transactions;
  for (BinderTransaction& txn : *all_transactions) {
    const bool sender_is_target =
        PidConnectsToTargetUid(context, txn.sender_tid, txn.sent_ts);
    // Both receiver_tid and the kernel's to_proc identify the receiving
    // process; combine them so receiver_is_target agrees with the keep check.
    const bool receiver_is_target =
        PidConnectsToTargetUid(context, txn.receiver_tid, txn.received_ts) ||
        PidConnectsToTargetUid(context, txn.receiver_pid, txn.received_ts);
    if (!sender_is_target && !receiver_is_target) {
      continue;
    }
    txn.sender_is_target = sender_is_target;
    txn.receiver_is_target = receiver_is_target;
    target_transactions.push_back(std::move(txn));
  }
  return target_transactions;
}

// Sorts transactions by (sender_tid, sent_ts).
void SortTransactionsBySender(std::vector<BinderTransaction>* transactions) {
  std::sort(transactions->begin(), transactions->end(),
            [](const BinderTransaction& lhs, const BinderTransaction& rhs) {
              return std::tie(lhs.sender_tid, lhs.sent_ts) <
                     std::tie(rhs.sender_tid, rhs.sent_ts);
            });
}

// A cleanly paired AIDL server atrace slice produced on a single thread.
struct PairedAidlSlice {
  int32_t tid = 0;
  uint64_t begin_ts = 0;
  uint64_t end_ts = 0;
  // Begin timestamp of the immediately enclosing open atrace frame when this
  // slice opened, or std::nullopt if opened at atrace stack depth 0.
  std::optional<uint64_t> enclosing_begin_ts;
};

// Returns true if `prints[at_index]` shares a timestamp with an immediate
// neighbor in the chronologically sorted per-thread B/E vector.
bool HasAdjacentDuplicateTsAtIndex(const std::vector<RawBinderPrint>& prints,
                                   size_t at_index) {
  const uint64_t ts = prints[at_index].ts();
  return (at_index > 0 && prints[at_index - 1].ts() == ts) ||
         (at_index + 1 < prints.size() && prints[at_index + 1].ts() == ts);
}

// Fail-closed per-thread atrace B/E stack for pairing binder AIDL server
// slices. Invariant: whenever `frames_` is empty, `poisoned_` is false.
class ThreadBinderAtraceStack {
 public:
  ThreadBinderAtraceStack(int32_t tid,
                          std::vector<PairedAidlSlice>* paired,
                          uint64_t* dropped)
      : tid_(tid), paired_(paired), dropped_(dropped) {}

  // Marks all currently open frames ineligible for emission until the stack
  // drains completely.
  void Poison() {
    if (frames_.empty()) {
      return;
    }
    poisoned_ = true;
    for (auto& frame : frames_) {
      frame.eligible = false;
    }
  }

  // Pushes a BEGIN frame, recording any enclosing BEGIN timestamp for depth-0
  // verification. If `poison_frame` is true, poisons the stack so this frame
  // cannot be emitted.
  void Push(const RawBinderPrint& begin, bool poison_frame) {
    const bool is_aidl = begin.kind() == RawBinderPrint::Kind::kAidlBegin;
    std::optional<uint64_t> enclosing_begin_ts =
        frames_.empty() ? std::nullopt
                        : std::optional<uint64_t>(frames_.back().begin_ts);
    if (poison_frame) {
      poisoned_ = true;
    }
    frames_.push_back({begin.ts(), enclosing_begin_ts, is_aidl,
                       /*eligible=*/!poisoned_ && is_aidl});
  }

  // Pops the innermost BEGIN frame on END, emitting it if healthy and
  // AIDL-matched or counting it as dropped if poisoned. Clears poisoning once
  // the stack drains.
  void Pop(const RawBinderPrint& end) {
    if (frames_.empty()) {
      return;
    }
    Frame top = frames_.back();
    frames_.pop_back();
    if (!poisoned_ && top.eligible) {
      paired_->push_back(
          {tid_, top.begin_ts, end.ts(), top.enclosing_begin_ts});
    } else if (top.is_aidl) {
      (*dropped_)++;
    }
    if (frames_.empty()) {
      poisoned_ = false;
    }
  }

  // Counts any AIDL BEGIN frames still open at trace end as dropped and resets
  // the stack.
  void DropUnclosed() {
    for (const auto& frame : frames_) {
      if (frame.is_aidl) {
        (*dropped_)++;
      }
    }
    frames_.clear();
    poisoned_ = false;
  }

 private:
  struct Frame {
    uint64_t begin_ts = 0;
    std::optional<uint64_t> enclosing_begin_ts;
    bool is_aidl = false;
    bool eligible = false;
  };

  int32_t tid_;
  std::vector<PairedAidlSlice>* paired_;
  uint64_t* dropped_;
  std::vector<Frame> frames_;
  bool poisoned_ = false;
};

// Sorts one thread's raw B/E print records chronologically and pairs AIDL
// server BEGIN/END slices in a fail-closed stack.
void PairThreadBinderPrints(int32_t tid,
                            std::vector<RawBinderPrint>* prints,
                            std::vector<PairedAidlSlice>* paired,
                            uint64_t* dropped) {
  std::stable_sort(prints->begin(), prints->end(),
                   [](const RawBinderPrint& lhs, const RawBinderPrint& rhs) {
                     return lhs.ts() < rhs.ts();
                   });

  ThreadBinderAtraceStack stack(tid, paired, dropped);
  for (size_t at_index = 0; at_index < prints->size(); ++at_index) {
    const RawBinderPrint& p = (*prints)[at_index];
    const bool is_duplicate_ts =
        HasAdjacentDuplicateTsAtIndex(*prints, at_index);
    if (is_duplicate_ts) {
      stack.Poison();
    }
    switch (p.kind()) {
      case RawBinderPrint::Kind::kOther:
        break;
      case RawBinderPrint::Kind::kMalformed:
        stack.Poison();
        break;
      case RawBinderPrint::Kind::kBegin:
      case RawBinderPrint::Kind::kAidlBegin:
        stack.Push(p, /*poison_frame=*/is_duplicate_ts);
        break;
      case RawBinderPrint::Kind::kEnd:
        stack.Pop(p);
        break;
    }
  }
  stack.DropUnclosed();
}

// Attempts to attach `slice` to the matching foreign-receiver transaction in
// `index`, updating kept/dropped slice stats.
void TryAttachServerAidlSlice(const ProcessThreadTimeline& timeline,
                              const PairedAidlSlice& slice,
                              BinderTransactionIndex* index) {
  const ProcessThreadTimeline::TaskLifecycle* process =
      timeline.ProcessOf(slice.tid, slice.begin_ts);
  const BinderTransaction* txn =
      process ? index->FindReceiverAt(process->pid, slice.tid, slice.begin_ts)
              : nullptr;
  if (!txn || txn->receiver_is_target) {
    return;
  }

  auto& stats = index->GetStats();
  // Only keep slices that are direct children of the binder receive window
  // (depth 0 inside [received_ts, *server_end_cap()]): no atrace BEGIN opened
  // inside this receive window may enclose `slice`.
  const bool is_direct_child_of_receive =
      !slice.enclosing_begin_ts.has_value() ||
      *slice.enclosing_begin_ts < txn->received_ts;
  if (!is_direct_child_of_receive) {
    stats.dropped_aidl_slices++;
    return;
  }

  // At most one AIDL server slice (the earliest direct child) attaches per
  // transaction, and it must end within `server_end_cap()` (matched reply for
  // sync, or next non-reply receive for oneway).
  const std::optional<uint64_t> end_cap = txn->server_end_cap();
  if (txn->server_aidl_slice.has_value() || !end_cap.has_value() ||
      slice.end_ts > *end_cap) {
    stats.dropped_aidl_slices++;
    return;
  }

  index->IndexServerAidlSlice(txn->index, {slice.begin_ts, slice.end_ts});
  stats.kept_aidl_slices++;
}

// Pairs foreign server AIDL atrace slices from `raw` for threads serving
// target-involved transactions and attaches verified depth-0 direct children
// of `binder reply` / `binder async rcv` onto their matching
// BinderTransactions in `index`.
void AttachServerAidlSlices(const Context& context,
                            RawBinderRecords* raw,
                            BinderTransactionIndex* index) {
  if (raw->raw_atrace_prints_by_tid.empty() || index->size() == 0) {
    return;
  }

  auto& stats = index->GetStats();
  std::vector<PairedAidlSlice> paired_slices;
  for (int32_t tid : index->GetForeignReceiverThreads()) {
    auto it = raw->raw_atrace_prints_by_tid.find(tid);
    if (it == raw->raw_atrace_prints_by_tid.end()) {
      continue;
    }
    PairThreadBinderPrints(tid, &it->second, &paired_slices,
                           &stats.dropped_aidl_slices);
  }
  if (paired_slices.empty()) {
    return;
  }

  // Sort by (tid, begin_ts) so the earliest BEGIN claims each transaction.
  std::sort(paired_slices.begin(), paired_slices.end(),
            [](const PairedAidlSlice& lhs, const PairedAidlSlice& rhs) {
              return std::tie(lhs.tid, lhs.begin_ts) <
                     std::tie(rhs.tid, rhs.begin_ts);
            });

  for (const PairedAidlSlice& slice : paired_slices) {
    TryAttachServerAidlSlice(*context.timeline, slice, index);
  }
}

}  // namespace

base::Status BuildBinderTransactions::Build(Context* context) const {
  if (!context->binder_enabled || !context->raw_binder_records.has_value()) {
    // Binder mode is off (or CollectBinderTransactions is not part of the
    // pipeline): no transactions.
    context->raw_binder_records.reset();
    context->binder_transactions.emplace();
    return base::OkStatus();
  }

  if (!context->package_uid.has_value()) {
    return base::ErrStatus("BuildBinderTransactions: missing package uid.");
  }

  if (!context->timeline) {
    return base::ErrStatus("BuildBinderTransactions: missing timeline.");
  }

  std::vector<BinderTransaction> all_transactions;
  ReceivesByTid receives_by_tid;
  RepliesByTid replies_by_tid;
  CreateBinderReceivesAndReplies(*context->raw_binder_records,
                                 &all_transactions, &receives_by_tid,
                                 &replies_by_tid);
  // Sorts each thread's receives chronologically and computes receive windows
  // before reply matching (which requires sorted receives).
  CreateBinderReceiveWindows(&receives_by_tid);
  MatchBinderRepliesForAllThreads(receives_by_tid, &replies_by_tid);
  std::vector<BinderTransaction> target_transactions =
      FilterTargetTransactions(*context, &all_transactions);
  // BinderTransactionIndex requires its input vector to be sorted by
  // (sender_tid, sent_ts) so transaction indices and downstream debug_id
  // renumbering are deterministic (independent of unordered_map iteration
  // order in RawBinderRecords::messages_by_debug_id).
  SortTransactionsBySender(&target_transactions);

  context->binder_transactions.emplace(std::move(target_transactions));
  AttachServerAidlSlices(*context, &*context->raw_binder_records,
                         &*context->binder_transactions);
  context->raw_binder_records.reset();

  return base::OkStatus();
}

}  // namespace perfetto::trace_redaction
