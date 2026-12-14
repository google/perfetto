/*
 * Copyright (C) 2019 The Android Open Source Project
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

#include "src/trace_processor/importers/common/track_tracker.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/ext/base/string_view.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/cpu_tracker.h"
#include "src/trace_processor/importers/common/tracks_internal.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/track_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/types/variadic.h"

namespace perfetto::trace_processor {

TrackTracker::TrackTracker(TraceProcessorContext* context)
    : state_(context),
      context_(context),
      description_key_id_(context->storage->InternString("description")) {}

std::optional<std::pair<int64_t, int64_t>> TrackTracker::TokenizedSpan() const {
  int64_t first = std::numeric_limits<int64_t>::max();
  int64_t last = kNoWindow;
  for (const SourceTs& slot : source_ts_) {
    first = std::min(first, slot.first_ts);
    last = std::max(last, slot.last_ts);
  }
  if (last == kNoWindow)
    return std::nullopt;
  return std::make_pair(first, last);
}

std::optional<ClaimEpoch> TrackTracker::ClaimAt(ClaimKey key, int64_t ts) {
  const TraceId trace = context_->trace_id();
  // This trace's last tokenized timestamp for the active source. A write after
  // it is dropped: the trace has stopped recording that source. kNoWindow
  // fails closed: no source is set (a missed sink, a write outside sorter
  // dispatch and end-of-trace hooks, or a non-proto member), or nothing was
  // tokenized for the source (a missed or mismatched tokenizer, or a packet
  // without a timestamp).
  const int64_t trace_end = LastTs(active_source_);
  if (trace_end == kNoWindow || ts > trace_end) {
    return std::nullopt;
  }
  Claim& claim = state_->claims[key];
  // 1. Current owner's window is still active:
  if (claim.epoch != 0 && ts <= claim.window_end_ts) {
    if (claim.owner == trace) {
      // Same owner writing from another source with a later end: extend.
      claim.window_end_ts = std::max(claim.window_end_ts, trace_end);
      return claim.epoch;
    }
    return std::nullopt;
  }
  // 2. Unclaimed, or the previous window has ended (ts > claim.window_end_ts):
  // always a new epoch, even for the same owner (A -> gap -> A never stitches).
  ++claim.epoch;
  claim.owner = trace;
  claim.window_end_ts = trace_end;
  return claim.epoch;
}

TrackTracker::AdditionalDimensions TrackTracker::MakeAdditionalDimensions(
    std::vector<ArgsTracker::CompactArg> args) {
  std::sort(args.begin(), args.end(), [](const auto& a, const auto& b) {
    return a.key.raw_id() < b.key.raw_id();
  });
  for (size_t i = 1; i < args.size(); ++i) {
    PERFETTO_CHECK(args[i - 1].key != args[i].key);
  }
  uint64_t hash = ArgsTracker::ComputeArgSetHash(
      args.data(), static_cast<uint32_t>(args.size()));
  return AdditionalDimensions(std::move(args), hash);
}

TrackId TrackTracker::AddTrack(const tracks::BlueprintBase& blueprint,
                               StringId name,
                               StringId counter_unit,
                               StringId description,
                               ArgsTracker::CompactArg* d_args,
                               uint32_t d_size,
                               const SetArgsCallback& args,
                               const AdditionalDimensions* additional) {
  tables::TrackTable::Row row(name);
  const auto* dims = blueprint.dimension_blueprints.data();
  for (uint32_t i = 0; i < d_size; ++i) {
    base::StringView str(dims[i].name.data(), dims[i].name.size());
    if (str == "cpu" && d_args[i].value.type == Variadic::kInt) {
      context_->cpu_tracker->MarkCpuValid(
          static_cast<uint32_t>(d_args[i].value.int_value));
    } else if (str == "utid" && d_args[i].value.type == Variadic::kInt) {
      row.utid = static_cast<uint32_t>(d_args[i].value.int_value);
    } else if (str == "upid" && d_args[i].value.type == Variadic::kInt) {
      row.upid = static_cast<uint32_t>(d_args[i].value.int_value);
    }
    StringId key = context_->storage->InternString(str);
    d_args[i].key = key;
    d_args[i].flat_key = key;
  }

  row.machine_id = context_->machine_id();
  row.type = context_->storage->InternString(
      base::StringView(blueprint.type.data(), blueprint.type.size()));
  if (additional && !additional->empty()) {
    ArgsTracker::CompactArgSet dimensions;
    for (uint32_t i = 0; i < d_size; ++i) {
      dimensions.emplace_back(d_args[i]);
    }
    for (const auto& arg : additional->args()) {
      dimensions.emplace_back(arg);
    }
    row.dimension_arg_set_id = context_->args_tracker->AddArgSet(
        dimensions.data(), static_cast<uint32_t>(dimensions.size()));
  } else if (d_size > 0) {
    row.dimension_arg_set_id =
        context_->args_tracker->AddArgSet(d_args, d_size);
  }
  row.event_type = context_->storage->InternString(blueprint.event_type);
  row.counter_unit = counter_unit;
  TrackId id = context_->storage->mutable_track_table()->Insert(row).id;
  if (description != kNullStringId || args) {
    auto inserter = context_->args_tracker->AddArgsTo(id);
    if (description != kNullStringId) {
      inserter.AddArg(description_key_id_, Variadic::String(description));
    }
    if (args) {
      args(inserter);
    }
  }
  return id;
}

}  // namespace perfetto::trace_processor
