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

#ifndef SRC_TRACE_REDACTION_ATRACE_COLLECTOR_H_
#define SRC_TRACE_REDACTION_ATRACE_COLLECTOR_H_

#include <cstdint>
#include <string_view>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/protozero/field.h"
#include "src/trace_redaction/atrace_events.h"
#include "src/trace_redaction/trace_redaction_framework.h"

namespace perfetto::trace_redaction {

// Collects ftrace `print` events from trusted traced_probes packets and pairs
// atrace BEGIN/END slices per thread (fail-closed) into Context::atrace_events.
//
// Callers register slice-name filters via Includes():
//   auto* atrace = pass1->emplace_collect<AtraceCollector>();
//   atrace->Includes(&IsBinderAidlServerSlice, AtraceEventType::kBinder,
//                    [](const Context& ctx) { ... });
class AtraceCollector : public CollectPrimitive {
 public:
  // Dynamic enablement state of a registered filter during Pass 1 collection.
  enum class FilterState : uint8_t {
    // Enablement is not yet known (e.g. trace_config has not arrived yet):
    // Collect() scans defensively, and End() treats kUndecided as disabled.
    kUndecided,
    // Filter is enabled: Collect() scans and End() materializes matched slices.
    kEnabled,
    // Filter is known disabled for this trace: Collect() skips scanning ftrace
    // bundles once every registered filter reports kDisabled.
    kDisabled,
  };

  // Predicate evaluated on a parsed BEGIN slice name during Collect().
  using FilterFn = bool (*)(std::string_view name);

  // Optional predicate queried during Collect() (to fast-skip ftrace scanning
  // when all filters are kDisabled) and in End() (to materialize only kEnabled
  // event types). If null, the filter is always kEnabled.
  using StateFn = FilterState (*)(const Context& context);

  // Registers a filter that classifies matching BEGIN slices under `type`.
  void Includes(FilterFn filter, AtraceEventType type, StateFn state = nullptr);

  base::Status Begin(Context* context) const override;

  base::Status Collect(const protos::pbzero::TracePacket::Decoder& packet,
                       Context* context) const override;

  base::Status End(Context* context) const override;

 private:
  struct Filter {
    FilterFn match = nullptr;
    AtraceEventType type = AtraceEventType::kBinder;
    StateFn state = nullptr;
  };

  bool HasPotentiallyActiveFilter(const Context& context) const;
  uint32_t MatchFilters(std::string_view name, const Context& context) const;
  uint32_t ComputeEnabledMask(const Context& context) const;
  void OnFtraceEvents(protozero::ConstBytes bytes, Context* context) const;

  std::vector<Filter> filters_;
};

}  // namespace perfetto::trace_redaction

#endif  // SRC_TRACE_REDACTION_ATRACE_COLLECTOR_H_
