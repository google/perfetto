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

#include "src/trace_redaction/redact_binder_events.h"

#include <string_view>

#include "perfetto/base/logging.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "src/trace_redaction/binder_transaction_index.h"
#include "src/trace_redaction/proto_util.h"

#include "protos/perfetto/trace/ftrace/binder.pbzero.h"
#include "protos/perfetto/trace/ftrace/ftrace.pbzero.h"
#include "protos/perfetto/trace/ftrace/ftrace_event.pbzero.h"
#include "protos/perfetto/trace/ftrace/ftrace_event_bundle.pbzero.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"

namespace perfetto::trace_redaction {
namespace {

using FtraceEvent = protos::pbzero::FtraceEvent;
using FtraceEventBundle = protos::pbzero::FtraceEventBundle;
using BinderTransactionFtraceEvent =
    protos::pbzero::BinderTransactionFtraceEvent;
using BinderTransactionReceivedFtraceEvent =
    protos::pbzero::BinderTransactionReceivedFtraceEvent;
using BinderTransactionAllocBufFtraceEvent =
    protos::pbzero::BinderTransactionAllocBufFtraceEvent;
using PrintFtraceEvent = protos::pbzero::PrintFtraceEvent;

// Copies all fields of `event` into `message` except `exclude_field_id`,
// rewriting `pid` to `new_pid` so the caller can write the redacted payload.
void RewriteEventPidExcludingField(const protozero::ConstBytes& event,
                                   uint32_t exclude_field_id,
                                   int32_t new_pid,
                                   FtraceEvent* message) {
  protozero::ProtoDecoder decoder(event);
  for (auto it = decoder.ReadField(); it.valid(); it = decoder.ReadField()) {
    if (it.id() == FtraceEvent::kPidFieldNumber) {
      message->set_pid(static_cast<uint32_t>(new_pid));
    } else if (it.id() != exclude_field_id) {
      proto_util::AppendField(it, message);
    }
  }
}

bool IsBinderEvent(const FtraceEvent::Decoder& event) {
  return event.has_binder_transaction() ||
         event.has_binder_transaction_received() ||
         event.has_binder_transaction_alloc_buf();
}

// True if the bundle has an event RedactBinderEvents must drop or rewrite: any
// kernel binder event, or an indexed foreign AIDL print event.
bool NeedsRewrite(const BinderTransactionIndex& binder_txns,
                  protozero::ConstBytes bundle) {
  FtraceEventBundle::Decoder decoder(bundle);
  for (auto it = decoder.event(); it; ++it) {
    FtraceEvent::Decoder event(*it);
    if (IsBinderEvent(event)) {
      return true;
    }
    if (event.has_print() && event.has_pid()) {
      const BinderTransaction* txn = binder_txns.FindByAtraceEventKey(
          {static_cast<int32_t>(event.pid()), event.timestamp()});
      if (txn && txn->anonymized.has_value() &&
          txn->server_aidl_slice.has_value()) {
        return true;
      }
    }
  }
  return false;
}

// Looks up the anonymized BinderTransaction for `debug_id`, or returns nullptr
// if the event lacks pid/debug_id, is unlisted, or failed anonymization (e.g.
// debug_id space exhausted).
const BinderTransaction* FindAnonymizedTransaction(
    const BinderTransactionIndex& binder_txns,
    const FtraceEvent::Decoder& event,
    bool has_debug_id,
    int32_t debug_id) {
  if (!event.has_pid() || !has_debug_id) {
    return nullptr;
  }
  const BinderTransaction* txn = binder_txns.FindByDebugId(debug_id);
  return (txn && txn->anonymized.has_value()) ? txn : nullptr;
}

// Rewrites a `binder_transaction` send event (request or reply) onto `message`
// if it matches an anonymized transaction in `binder_txns`; otherwise drops it.
void RedactBinderTransactionSendEvent(const BinderTransactionIndex& binder_txns,
                                      const FtraceEvent::Decoder& event,
                                      protozero::ConstBytes bytes,
                                      int32_t tid,
                                      uint64_t ts,
                                      FtraceEventBundle* message) {
  BinderTransactionFtraceEvent::Decoder txn_event(event.binder_transaction());
  const BinderTransaction* txn = FindAnonymizedTransaction(
      binder_txns, event, txn_event.has_debug_id(), txn_event.debug_id());
  if (!txn) {
    return;
  }

  const auto& anon = *txn->anonymized;
  int32_t new_pid = 0;
  int32_t new_debug_id = 0;
  int32_t new_to_proc = 0;
  int32_t new_to_thread = 0;
  // FindByDebugId() maps both request and reply debug_ids to the same
  // BinderTransaction. Check exact (debug_id, tid, ts) to distinguish request
  // vs reply and fail closed on any spoofed or mismatched event.
  if (txn->debug_id == txn_event.debug_id() && txn->sender_tid == tid &&
      txn->sent_ts == ts) {
    // Request send: rewrite to the anonymized caller tid, request debug_id,
    // and target/synthetic destination process and thread.
    new_pid = anon.sender_tid;
    new_debug_id = anon.request_debug_id;
    new_to_proc = anon.to_proc;
    new_to_thread = anon.to_thread;
  } else if (txn->reply.has_value() &&
             txn->reply->debug_id == txn_event.debug_id() &&
             txn->receiver_tid == tid && txn->reply->sent_ts == ts) {
    // Reply send: rewrite to the anonymized server tid, reply debug_id, and
    // anonymized reply destination process and thread.
    new_pid = anon.receiver_tid;
    new_debug_id = anon.reply_debug_id;
    new_to_proc = anon.reply_to_proc;
    new_to_thread = anon.reply_to_thread;
  } else {
    return;
  }

  auto* out = message->add_event();
  RewriteEventPidExcludingField(
      bytes, FtraceEvent::kBinderTransactionFieldNumber, new_pid, out);
  auto* out_txn = out->set_binder_transaction();
  out_txn->set_debug_id(new_debug_id);
  out_txn->set_target_node(0);
  out_txn->set_to_proc(new_to_proc);
  out_txn->set_to_thread(new_to_thread);
  out_txn->set_reply(txn_event.reply());
  out_txn->set_code(txn_event.code());
  out_txn->set_flags(txn_event.flags());
}

// Rewrites a `binder_transaction_received` event (request or reply) onto
// `message` if it matches an anonymized transaction in `binder_txns`;
// otherwise drops it.
void RedactBinderTransactionReceivedEvent(
    const BinderTransactionIndex& binder_txns,
    const FtraceEvent::Decoder& event,
    protozero::ConstBytes bytes,
    int32_t tid,
    uint64_t ts,
    FtraceEventBundle* message) {
  BinderTransactionReceivedFtraceEvent::Decoder recv(
      event.binder_transaction_received());
  const BinderTransaction* txn = FindAnonymizedTransaction(
      binder_txns, event, recv.has_debug_id(), recv.debug_id());
  if (!txn) {
    return;
  }

  const auto& anon = *txn->anonymized;
  int32_t new_pid = 0;
  int32_t new_debug_id = 0;
  // Disambiguate request receive vs reply receive and require an exact
  // (debug_id, tid, ts) match so spoofed/mismatched receives are dropped.
  if (txn->debug_id == recv.debug_id() && txn->receiver_tid == tid &&
      txn->received_ts == ts) {
    // Request receive: rewrite to the anonymized server tid and request
    // debug_id.
    new_pid = anon.receiver_tid;
    new_debug_id = anon.request_debug_id;
  } else if (txn->reply.has_value() &&
             txn->reply->debug_id == recv.debug_id() &&
             txn->reply->received_tid == tid && txn->reply->received_ts == ts) {
    // Reply receive: rewrite to the anonymized caller tid and reply debug_id.
    new_pid = anon.reply_receiver_tid;
    new_debug_id = anon.reply_debug_id;
  } else {
    return;
  }

  auto* out = message->add_event();
  RewriteEventPidExcludingField(
      bytes, FtraceEvent::kBinderTransactionReceivedFieldNumber, new_pid, out);
  out->set_binder_transaction_received()->set_debug_id(new_debug_id);
}

// Rewrites a `binder_transaction_alloc_buf` event (request or reply) onto
// `message` if it matches an anonymized transaction in `binder_txns`;
// otherwise drops it.
void RedactBinderTransactionAllocBufEvent(
    const BinderTransactionIndex& binder_txns,
    const FtraceEvent::Decoder& event,
    protozero::ConstBytes bytes,
    int32_t tid,
    uint64_t ts,
    FtraceEventBundle* message) {
  BinderTransactionAllocBufFtraceEvent::Decoder alloc(
      event.binder_transaction_alloc_buf());
  const BinderTransaction* txn = FindAnonymizedTransaction(
      binder_txns, event, alloc.has_debug_id(), alloc.debug_id());
  if (!txn) {
    return;
  }

  const auto& anon = *txn->anonymized;
  int32_t new_pid = 0;
  int32_t new_debug_id = 0;
  // Disambiguate request alloc_buf vs reply alloc_buf and require an exact
  // (debug_id, tid, ts) match against the verified sending thread.
  if (txn->debug_id == alloc.debug_id() && txn->sender_tid == tid &&
      txn->alloc_ts == ts) {
    // Request alloc_buf: rewrite to the anonymized caller tid and request
    // debug_id.
    new_pid = anon.sender_tid;
    new_debug_id = anon.request_debug_id;
  } else if (txn->reply.has_value() &&
             txn->reply->debug_id == alloc.debug_id() &&
             txn->receiver_tid == tid && txn->reply->alloc_ts == ts) {
    // Reply alloc_buf: rewrite to the anonymized server tid and reply debug_id.
    new_pid = anon.receiver_tid;
    new_debug_id = anon.reply_debug_id;
  } else {
    return;
  }

  auto* out = message->add_event();
  RewriteEventPidExcludingField(
      bytes, FtraceEvent::kBinderTransactionAllocBufFieldNumber, new_pid, out);
  auto* out_alloc = out->set_binder_transaction_alloc_buf();
  out_alloc->set_data_size(alloc.data_size());
  out_alloc->set_debug_id(new_debug_id);
  out_alloc->set_offsets_size(alloc.offsets_size());
  out_alloc->set_extra_buffers_size(alloc.extra_buffers_size());
}

// Rewrites an indexed foreign AIDL BEGIN/END `print` event onto its synthetic
// thread and process in `message`. Returns true if the event was rewritten, or
// false if it should be left unchanged for downstream filters.
bool TryRedactBinderAtracePrintEvent(const Context& context,
                                     const BinderTransactionIndex& binder_txns,
                                     const FtraceEvent::Decoder& event,
                                     protozero::ConstBytes bytes,
                                     int32_t tid,
                                     uint64_t ts,
                                     FtraceEventBundle* message) {
  if (!event.has_pid() || !context.synthetic_process) {
    return false;
  }
  const BinderTransaction* txn = binder_txns.FindByAtraceEventKey({tid, ts});
  // Only rewrite slices attached to an anonymized transaction; slices for
  // dropped transactions stay untouched so RedactProcessEvents drops them.
  if (!txn || !txn->anonymized.has_value() ||
      !txn->server_aidl_slice.has_value()) {
    return false;
  }

  // `by_atrace_key_` indexes both BEGIN and END timestamps of the slice; check
  // `begin_ts` so RewriteTgid enforces the expected B/E kind.
  const bool is_begin = (ts == txn->server_aidl_slice->begin_ts);
  PrintFtraceEvent::Decoder print(event.print());
  auto buf = print.buf();
  std::optional<std::string> rewritten =
      RawBinderPrint::RewriteTgid(std::string_view(buf.data, buf.size),
                                  context.synthetic_process->tgid(), is_begin);
  if (!rewritten.has_value()) {
    // Unexpected content: leave unchanged so the print filter drops it.
    return false;
  }

  auto* out = message->add_event();
  RewriteEventPidExcludingField(bytes, FtraceEvent::kPrintFieldNumber,
                                txn->anonymized->receiver_tid, out);
  auto* out_print = out->set_print();
  if (print.has_ip()) {
    out_print->set_ip(print.ip());
  }
  out_print->set_buf(*rewritten);
  return true;
}

}  // namespace

base::Status RedactBinderEvents::Transform(const Context& context,
                                           std::string* packet) const {
  PERFETTO_DCHECK(packet);

  protozero::ProtoDecoder packet_decoder(*packet);
  auto ftrace_events = packet_decoder.FindField(
      protos::pbzero::TracePacket::kFtraceEventsFieldNumber);
  if (!ftrace_events.valid()) {
    return base::OkStatus();
  }

  // Zero-copy fast path: nothing to drop or rewrite.
  if (!NeedsRewrite(*context.binder_transactions, ftrace_events.as_bytes())) {
    return base::OkStatus();
  }

  protozero::HeapBuffered<protos::pbzero::TracePacket> message;
  for (auto it = packet_decoder.ReadField(); it.valid();
       it = packet_decoder.ReadField()) {
    if (it.id() == protos::pbzero::TracePacket::kFtraceEventsFieldNumber) {
      OnFtraceEvents(context, it.as_bytes(), message->set_ftrace_events());
    } else {
      proto_util::AppendField(it, message.get());
    }
  }

  packet->assign(message.SerializeAsString());
  return base::OkStatus();
}

void RedactBinderEvents::OnFtraceEvents(const Context& context,
                                        protozero::ConstBytes bytes,
                                        FtraceEventBundle* message) const {
  protozero::ProtoDecoder decoder(bytes);
  for (auto it = decoder.ReadField(); it.valid(); it = decoder.ReadField()) {
    if (it.id() == FtraceEventBundle::kEventFieldNumber) {
      OnFtraceEvent(context, it, message);
    } else {
      proto_util::AppendField(it, message);
    }
  }
}

void RedactBinderEvents::OnFtraceEvent(const Context& context,
                                       const protozero::Field& field,
                                       FtraceEventBundle* message) const {
  const auto& binder_txns = *context.binder_transactions;
  const protozero::ConstBytes bytes = field.as_bytes();
  FtraceEvent::Decoder event(bytes);
  const auto tid = static_cast<int32_t>(event.pid());
  const uint64_t ts = event.timestamp();

  if (event.has_binder_transaction()) {
    RedactBinderTransactionSendEvent(binder_txns, event, bytes, tid, ts,
                                     message);
    return;
  }

  if (event.has_binder_transaction_received()) {
    RedactBinderTransactionReceivedEvent(binder_txns, event, bytes, tid, ts,
                                         message);
    return;
  }

  if (event.has_binder_transaction_alloc_buf()) {
    RedactBinderTransactionAllocBufEvent(binder_txns, event, bytes, tid, ts,
                                         message);
    return;
  }

  if (event.has_print() &&
      TryRedactBinderAtracePrintEvent(context, binder_txns, event, bytes, tid,
                                      ts, message)) {
    return;
  }

  proto_util::AppendField(field, message);
}

}  // namespace perfetto::trace_redaction
