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

#include "src/trace_redaction/collect_binder_transactions.h"

#include <string_view>

#include "perfetto/base/compiler.h"
#include "src/trace_redaction/binder_transaction_index.h"

#include "protos/perfetto/config/data_source_config.pbzero.h"
#include "protos/perfetto/config/ftrace/ftrace_config.pbzero.h"
#include "protos/perfetto/config/trace_config.pbzero.h"
#include "protos/perfetto/trace/ftrace/binder.pbzero.h"
#include "protos/perfetto/trace/ftrace/ftrace.pbzero.h"
#include "protos/perfetto/trace/ftrace/ftrace_event.pbzero.h"
#include "protos/perfetto/trace/ftrace/ftrace_event_bundle.pbzero.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"

namespace perfetto::trace_redaction {

using FtraceEvent = protos::pbzero::FtraceEvent;
using FtraceEventBundle = protos::pbzero::FtraceEventBundle;
using PrintFtraceEvent = protos::pbzero::PrintFtraceEvent;
using BinderTransactionAllocBufFtraceEvent =
    protos::pbzero::BinderTransactionAllocBufFtraceEvent;
using BinderTransactionFtraceEvent =
    protos::pbzero::BinderTransactionFtraceEvent;
using BinderTransactionReceivedFtraceEvent =
    protos::pbzero::BinderTransactionReceivedFtraceEvent;

namespace {

void RecordBinderSend(protozero::ConstBytes bytes,
                      int32_t tid,
                      uint64_t ts,
                      RawBinderRecords* records) {
  BinderTransactionFtraceEvent::Decoder txn(bytes);
  if (!txn.has_debug_id()) {
    return;
  }
  RawBinderSend send;
  send.debug_id = txn.debug_id();
  send.tid = tid;
  send.ts = ts;
  send.reply = txn.reply();
  send.to_proc = txn.to_proc();
  send.to_thread = txn.to_thread();
  send.code = txn.code();
  send.flags = txn.flags();
  records->messages_by_debug_id[send.debug_id].RecordSend(send);
}

void RecordBinderReceive(protozero::ConstBytes bytes,
                         int32_t tid,
                         uint64_t ts,
                         RawBinderRecords* records) {
  BinderTransactionReceivedFtraceEvent::Decoder recv(bytes);
  if (!recv.has_debug_id()) {
    return;
  }
  RawBinderReceive receive;
  receive.debug_id = recv.debug_id();
  receive.tid = tid;
  receive.ts = ts;
  records->messages_by_debug_id[receive.debug_id].RecordReceive(receive);
}

void RecordBinderAlloc(protozero::ConstBytes bytes,
                       int32_t tid,
                       uint64_t ts,
                       RawBinderRecords* records) {
  BinderTransactionAllocBufFtraceEvent::Decoder alloc(bytes);
  if (!alloc.has_debug_id()) {
    return;
  }
  RawBinderAlloc record;
  record.debug_id = alloc.debug_id();
  record.tid = tid;
  record.ts = ts;
  records->messages_by_debug_id[record.debug_id].RecordAlloc(record);
}

void RecordBinderPrint(protozero::ConstBytes bytes,
                       int32_t tid,
                       uint64_t ts,
                       RawBinderRecords* records) {
  PrintFtraceEvent::Decoder print(bytes);
  if (!print.has_buf()) {
    return;
  }
  auto buf = print.buf();
  RawBinderPrint parsed =
      RawBinderPrint::Parse(std::string_view(buf.data, buf.size), ts);
  if (parsed.kind() == RawBinderPrint::Kind::kOther) {
    // Ignore non-B/E prints (counters C|, async S|/F|, free-form text).
    return;
  }
  records->raw_atrace_prints_by_tid[tid].push_back(parsed);
}

}  // namespace

bool TraceConfigRequestsAidl(protozero::ConstBytes trace_config) {
  protos::pbzero::TraceConfig::Decoder config(trace_config);
  for (auto it = config.data_sources(); it; ++it) {
    protos::pbzero::TraceConfig::DataSource::Decoder data_source(*it);
    if (!data_source.has_config()) {
      continue;
    }
    protos::pbzero::DataSourceConfig::Decoder ds_config(data_source.config());
    if (ds_config.name().ToStdStringView() != "linux.ftrace" ||
        !ds_config.has_ftrace_config()) {
      continue;
    }
    protos::pbzero::FtraceConfig::Decoder ftrace(ds_config.ftrace_config());
    for (auto cat = ftrace.atrace_categories(); cat; ++cat) {
      if ((*cat).ToStdStringView() == "aidl") {
        return true;
      }
    }
  }
  return false;
}

bool TraceConfigUsesPreferSdk(protozero::ConstBytes trace_config) {
  protos::pbzero::TraceConfig::Decoder config(trace_config);
  for (auto it = config.data_sources(); it; ++it) {
    protos::pbzero::TraceConfig::DataSource::Decoder data_source(*it);
    if (!data_source.has_config()) {
      continue;
    }
    protos::pbzero::DataSourceConfig::Decoder ds_config(data_source.config());
    if (ds_config.name().ToStdStringView() != "linux.ftrace" ||
        !ds_config.has_ftrace_config()) {
      continue;
    }
    protos::pbzero::FtraceConfig::Decoder ftrace(ds_config.ftrace_config());
    if (ftrace.has_atrace_categories_prefer_sdk()) {
      return true;
    }
  }
  return false;
}

base::Status CollectBinderTransactions::Begin(Context* context) const {
  context->binder_enabled = false;
  if (!context->raw_binder_records.has_value()) {
    context->raw_binder_records.emplace();
  }
  return base::OkStatus();
}

base::Status CollectBinderTransactions::Collect(
    const protos::pbzero::TracePacket::Decoder& packet,
    Context* context) const {
  PERFETTO_DCHECK(context->raw_binder_records.has_value());
  auto& records = *context->raw_binder_records;

  // Like the other system collectors, only system-written packets are read so
  // an app (or uid-less) packet cannot enable or disable binder mode. The first
  // system trace_config decides binder mode (real traces emit one config in the
  // initial preamble before any ftrace buffers).
  if (PERFETTO_UNLIKELY(packet.has_trace_config()) &&
      GetWriterType(packet) == WriterType::kSystem) {
    if (TraceConfigUsesPreferSdk(packet.trace_config())) {
      return base::ErrStatus(
          "CollectBinderTransactions: atrace_categories_prefer_sdk is not "
          "supported.");
    }
    if (!records.config_seen) {
      records.config_seen = true;
      context->binder_enabled = TraceConfigRequestsAidl(packet.trace_config());
      if (!context->binder_enabled) {
        // Drop any pre-config records and skip all subsequent ftrace bundles.
        records.ClearData();
      }
    }
  }

  // Fast-skip ftrace scanning once a system trace_config without "aidl" has
  // been observed.
  if (records.config_seen && !context->binder_enabled) {
    return base::OkStatus();
  }

  // Kernel binder events and atrace prints are only trusted from traced_probes
  // (the same writer the timeline trusts), so no other writer can create or
  // shape binder windows.
  if (packet.has_ftrace_events() &&
      IsWrittenBy(packet, Context::kTracedProbesUid)) {
    OnFtraceEvents(packet.ftrace_events(), &records);
  }
  return base::OkStatus();
}

base::Status CollectBinderTransactions::End(Context* context) const {
  if (!context->binder_enabled) {
    // Base behavior: nothing binder-related is kept.
    context->raw_binder_records.reset();
  }
  return base::OkStatus();
}

void CollectBinderTransactions::OnFtraceEvents(
    protozero::ConstBytes bytes,
    RawBinderRecords* records) const {
  FtraceEventBundle::Decoder bundle(bytes);
  for (auto it = bundle.event(); it; ++it) {
    FtraceEvent::Decoder event(*it);

    // Events without a thread or timestamp cannot be paired.
    if (!event.has_pid() || !event.has_timestamp()) {
      continue;
    }
    const auto tid = static_cast<int32_t>(event.pid());
    const uint64_t ts = event.timestamp();

    if (event.has_binder_transaction()) {
      RecordBinderSend(event.binder_transaction(), tid, ts, records);
    } else if (event.has_binder_transaction_received()) {
      RecordBinderReceive(event.binder_transaction_received(), tid, ts,
                          records);
    } else if (event.has_binder_transaction_alloc_buf()) {
      RecordBinderAlloc(event.binder_transaction_alloc_buf(), tid, ts, records);
    } else if (event.has_print()) {
      RecordBinderPrint(event.print(), tid, ts, records);
    }
  }
}

}  // namespace perfetto::trace_redaction
