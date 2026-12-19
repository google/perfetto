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

#ifndef SRC_TRACE_REDACTION_COLLECT_BINDER_TRANSACTIONS_H_
#define SRC_TRACE_REDACTION_COLLECT_BINDER_TRANSACTIONS_H_

#include "perfetto/base/status.h"
#include "perfetto/protozero/field.h"
#include "src/trace_redaction/trace_redaction_framework.h"

namespace perfetto::trace_redaction {

// True if a trace_config enables the "aidl" atrace category in a linux.ftrace
// data source.
bool TraceConfigRequestsAidl(protozero::ConstBytes trace_config);

// True if any linux.ftrace data source in `trace_config` sets
// `atrace_categories_prefer_sdk` (explicitly unsupported by trace redaction).
bool TraceConfigUsesPreferSdk(protozero::ConstBytes trace_config);

// Enables Context::binder_enabled iff the first system-written trace_config
// requests the "aidl" ftrace atrace category, rejects configs using
// `atrace_categories_prefer_sdk`, and collects raw kernel binder events plus
// B/E atrace print events (from traced_probes packets) into
// Context::raw_binder_records. Fast-skips ftrace bundles once a system
// trace_config without "aidl" is seen, and fails closed in End() if no
// enabling config arrived.
class CollectBinderTransactions : public CollectPrimitive {
 public:
  base::Status Begin(Context* context) const override;

  base::Status Collect(const protos::pbzero::TracePacket::Decoder& packet,
                       Context* context) const override;

  base::Status End(Context* context) const override;

 private:
  void OnFtraceEvents(protozero::ConstBytes bytes,
                      RawBinderRecords* records) const;
};

}  // namespace perfetto::trace_redaction

#endif  // SRC_TRACE_REDACTION_COLLECT_BINDER_TRANSACTIONS_H_
