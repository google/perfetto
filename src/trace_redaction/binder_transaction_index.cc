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

#include "src/trace_redaction/binder_transaction_index.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include "perfetto/ext/base/string_utils.h"
#include "src/trace_redaction/trace_redaction_framework.h"

namespace perfetto::trace_redaction {
namespace {

bool IsAllDigits(std::string_view s) {
  return !s.empty() && std::all_of(s.begin(), s.end(),
                                   [](char c) { return c >= '0' && c <= '9'; });
}

// Strips a single trailing '\n' from `buf`, returning true if one was present.
bool StripTrailingNewline(std::string_view* buf) {
  if (!buf->empty() && buf->back() == '\n') {
    buf->remove_suffix(1);
    return true;
  }
  return false;
}

// Classifies an atrace END buffer starting with 'E' (newline stripped).
// Valid formats: "E", "E|<tgid>", or "E|<tgid>|...".
RawBinderPrint::Kind ClassifyEndPrint(std::string_view buf) {
  if (buf == "E") {
    return RawBinderPrint::Kind::kEnd;
  }
  if (!base::StartsWith(buf, "E|")) {
    return RawBinderPrint::Kind::kMalformed;
  }
  std::string_view after_type = buf.substr(2);
  std::string_view tgid = after_type.substr(0, after_type.find('|'));
  return IsAllDigits(tgid) ? RawBinderPrint::Kind::kEnd
                           : RawBinderPrint::Kind::kMalformed;
}

// Classifies an atrace BEGIN buffer starting with 'B' (newline stripped).
// Valid format: "B|<tgid>|<name>".
RawBinderPrint::Kind ClassifyBeginPrint(std::string_view buf) {
  if (!base::StartsWith(buf, "B|")) {
    return RawBinderPrint::Kind::kMalformed;
  }
  std::string_view after_type = buf.substr(2);
  size_t pipe = after_type.find('|');
  if (pipe == std::string_view::npos) {
    return RawBinderPrint::Kind::kMalformed;
  }
  std::string_view tgid = after_type.substr(0, pipe);
  if (!IsAllDigits(tgid)) {
    return RawBinderPrint::Kind::kMalformed;
  }
  std::string_view name = after_type.substr(pipe + 1);
  return RawBinderPrint::IsAidlServerSlice(name)
             ? RawBinderPrint::Kind::kAidlBegin
             : RawBinderPrint::Kind::kBegin;
}

}  // namespace

bool RawBinderPrint::IsAidlServerSlice(std::string_view name) {
  if (name.empty() || name.size() > kMaxServerNameLength ||
      name.find('|') != std::string_view::npos) {
    return false;
  }
  if (base::StartsWith(name, "AIDL::")) {
    return base::EndsWith(name, "::server") || base::EndsWith(name, "Server");
  }
  return base::StartsWith(name, "HIDL::") && base::EndsWith(name, "::server");
}

RawBinderPrint RawBinderPrint::Parse(std::string_view buf, uint64_t ts) {
  StripTrailingNewline(&buf);
  RawBinderPrint result;
  result.ts_ = ts;
  if (buf.empty()) {
    result.kind_ = Kind::kOther;
    return result;
  }
  // Anything starting with 'B' or 'E' that fails exact atrace grammar is
  // classified as kMalformed so the thread's B/E stack fails closed.
  switch (buf[0]) {
    case 'B':
      result.kind_ = ClassifyBeginPrint(buf);
      break;
    case 'E':
      result.kind_ = ClassifyEndPrint(buf);
      break;
    default:
      result.kind_ = Kind::kOther;
      break;
  }
  return result;
}

std::optional<std::string> RawBinderPrint::RewriteTgid(std::string_view buf,
                                                       int32_t tgid,
                                                       bool expect_begin) {
  const Kind kind = Parse(buf).kind();
  const bool has_newline = StripTrailingNewline(&buf);

  std::string out;
  if (expect_begin) {
    if (kind != Kind::kAidlBegin) {
      return std::nullopt;
    }
    // Validated kAidlBegin has the form "B|<tgid>|<name>".
    size_t second_pipe = buf.find('|', 2);
    std::string_view name = buf.substr(second_pipe + 1);
    out = "B|" + std::to_string(tgid) + "|" + std::string(name);
  } else {
    if (kind != Kind::kEnd) {
      return std::nullopt;
    }
    out = "E|" + std::to_string(tgid);
  }
  if (has_newline) {
    out.push_back('\n');
  }
  return out;
}

BinderTransaction::ResolvedBinderTids BinderTransaction::ResolveTransactionTids(
    const ProcessThreadTimeline& timeline,
    uint64_t target_uid,
    SyntheticProcess* synth) const {
  ResolvedBinderTids tids;
  tids.sender = sender_is_target
                    ? sender_tid
                    : synth->ResolveOrCreateThread(timeline, target_uid,
                                                   sender_tid, sent_ts);
  tids.receiver = receiver_is_target
                      ? receiver_tid
                      : synth->ResolveOrCreateThread(timeline, target_uid,
                                                     receiver_tid, received_ts);

  if (to_thread != 0) {
    tids.to_thread = (to_thread == receiver_tid)
                         ? tids.receiver
                         : synth->ResolveOrCreateThread(timeline, target_uid,
                                                        to_thread, sent_ts);
  }

  if (!reply.has_value()) {
    return tids;
  }

  auto resolve_or_reuse_sender = [&](int32_t tid, uint64_t ts) -> int32_t {
    return tid == sender_tid
               ? tids.sender
               : synth->ResolveOrCreateThread(timeline, target_uid, tid, ts);
  };

  const auto& r = *reply;
  if (r.to_thread != 0) {
    tids.reply_to_thread = resolve_or_reuse_sender(r.to_thread, r.sent_ts);
  }
  if (r.received_tid.has_value()) {
    tids.reply_receiver =
        resolve_or_reuse_sender(*r.received_tid, r.received_ts);
  }
  return tids;
}

uint64_t BinderTransaction::CountKernelEvents() const {
  uint64_t events = 2;  // request send + receive.
  if (alloc_ts.has_value()) {
    events++;
  }
  if (reply.has_value()) {
    events++;  // reply send.
    if (reply->alloc_ts.has_value()) {
      events++;
    }
    if (reply->received_tid.has_value()) {
      events++;
    }
  }
  return events;
}

void BinderTransaction::PopulateAnonymization(
    const ProcessThreadTimeline& timeline,
    uint64_t target_uid,
    SyntheticProcess* synth,
    int32_t* next_debug_id) {
  ResolvedBinderTids tids = ResolveTransactionTids(timeline, target_uid, synth);

  AnonymizedBinderFields anon;
  anon.request_debug_id = (*next_debug_id)++;
  anon.sender_tid = tids.sender;
  anon.receiver_tid = tids.receiver;
  anon.to_proc =
      synth->ResolveProcess(timeline, target_uid, receiver_pid, sent_ts);
  anon.to_thread = tids.to_thread;
  anon.kernel_events = CountKernelEvents();

  if (reply.has_value()) {
    const auto& r = *reply;
    anon.reply_debug_id = (*next_debug_id)++;
    anon.reply_to_proc =
        synth->ResolveProcess(timeline, target_uid, r.to_proc, r.sent_ts);
    anon.reply_to_thread = tids.reply_to_thread;
    if (r.received_tid.has_value()) {
      anon.reply_receiver_tid = tids.reply_receiver;
    }
  }

  anonymized = anon;
}

BinderTransactionIndex::BinderTransactionIndex(
    std::vector<BinderTransaction> transactions)
    : by_sender_(std::move(transactions)) {
  by_debug_id_.reserve(by_sender_.size() * 2);
  for (uint32_t i = 0; i < by_sender_.size(); ++i) {
    by_sender_[i].index = i;
    by_receiver_[{by_sender_[i].receiver_pid, by_sender_[i].receiver_tid}]
        .push_back(i);
    by_debug_id_.emplace(by_sender_[i].debug_id, i);
    if (by_sender_[i].reply.has_value()) {
      by_debug_id_.emplace(by_sender_[i].reply->debug_id, i);
    }
  }
  for (auto& [key, indices] : by_receiver_) {
    std::sort(indices.begin(), indices.end(), [this](uint32_t l, uint32_t r) {
      return by_sender_[l].received_ts < by_sender_[r].received_ts;
    });
  }
}

const BinderTransaction* BinderTransactionIndex::FindReceiverAt(
    int32_t pid,
    int32_t tid,
    uint64_t ts) const {
  auto map_it = by_receiver_.find({pid, tid});
  if (map_it == by_receiver_.end()) {
    return nullptr;
  }
  const auto& indices = map_it->second;
  // First transaction on (pid, tid) with received_ts strictly after ts; the
  // candidate is the one immediately before it.
  auto it = std::upper_bound(indices.begin(), indices.end(), ts,
                             [this](uint64_t key, uint32_t idx) {
                               return key < by_sender_[idx].received_ts;
                             });
  if (it == indices.begin()) {
    return nullptr;
  }
  const auto& txn = by_sender_[*std::prev(it)];
  std::optional<uint64_t> end_cap = txn.server_end_cap();
  if (!end_cap.has_value() || ts < txn.received_ts ||
      ts >= txn.next_received_ts || ts > *end_cap) {
    return nullptr;
  }
  return &txn;
}

const BinderTransaction* BinderTransactionIndex::FindByDebugId(
    int32_t debug_id) const {
  auto it = by_debug_id_.find(debug_id);
  return it == by_debug_id_.end() ? nullptr : &by_sender_[it->second];
}

const BinderTransaction* BinderTransactionIndex::FindByAtraceEventKey(
    AtraceEventKey key) const {
  auto it = by_atrace_key_.find(key);
  return it == by_atrace_key_.end() ? nullptr : &by_sender_[it->second];
}

void BinderTransactionIndex::IndexServerAidlSlice(
    uint32_t txn_index,
    BinderTransaction::ServerAidlSlice slice) {
  if (txn_index >= by_sender_.size()) {
    return;
  }
  auto& txn = by_sender_[txn_index];
  txn.server_aidl_slice = slice;
  by_atrace_key_[{txn.receiver_tid, slice.begin_ts}] = txn_index;
  by_atrace_key_[{txn.receiver_tid, slice.end_ts}] = txn_index;
}

std::set<int32_t> BinderTransactionIndex::GetForeignReceiverThreads() const {
  std::set<int32_t> tids;
  for (const BinderTransaction& txn : by_sender_) {
    if (!txn.receiver_is_target) {
      tids.insert(txn.receiver_tid);
    }
  }
  return tids;
}

}  // namespace perfetto::trace_redaction
