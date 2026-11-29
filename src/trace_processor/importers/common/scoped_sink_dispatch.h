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

#ifndef SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_SCOPED_SINK_DISPATCH_H_
#define SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_SCOPED_SINK_DISPATCH_H_

#include <cstdint>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "src/trace_processor/importers/common/packet_source.h"
#include "src/trace_processor/importers/common/process_tracker.h"
#include "src/trace_processor/importers/common/track_tracker.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace perfetto::trace_processor {

// Run by every proto-pipeline sorter sink around the parsing of one sorted
// event. Only on a machine with several traces (decided before extraction,
// see TrackTracker::multi_trace()): sets the event's packet source on this
// (trace, machine)'s TrackTracker (for claims), and lets the machine's
// ProcessTracker clear identities if `ts` is the first event after a
// machine-wide gap. With one trace on the machine it does nothing: claims are
// never checked and there are no gaps.
class ScopedSinkDispatch {
 public:
  PERFETTO_ALWAYS_INLINE ScopedSinkDispatch(TraceProcessorContext* ctx,
                                            PacketSource source,
                                            int64_t ts) {
    TrackTracker* track_tracker = ctx->track_tracker.get();
    if (PERFETTO_LIKELY(!track_tracker->multi_trace()))
      return;
    PERFETTO_DCHECK(ctx->process_tracker);
    ctx->process_tracker->MaybeSplitIdentitiesAtGap(ts);
    track_tracker_ = track_tracker;
    previous_ = track_tracker->active_source();
    track_tracker->SetActiveSource(source);
  }
  PERFETTO_ALWAYS_INLINE ~ScopedSinkDispatch() {
    if (PERFETTO_UNLIKELY(track_tracker_))
      track_tracker_->SetActiveSource(previous_);
  }

  ScopedSinkDispatch(const ScopedSinkDispatch&) = delete;
  ScopedSinkDispatch& operator=(const ScopedSinkDispatch&) = delete;
  ScopedSinkDispatch(ScopedSinkDispatch&&) = delete;
  ScopedSinkDispatch& operator=(ScopedSinkDispatch&&) = delete;

 private:
  // Null with one trace on the machine: nothing to restore.
  TrackTracker* track_tracker_ = nullptr;
  PacketSource previous_ = PacketSource::kUnknown;
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_SCOPED_SINK_DISPATCH_H_
