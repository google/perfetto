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
#include "src/trace_processor/importers/common/track_tracker.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace perfetto::trace_processor {

// Run by every proto-pipeline sorter sink around the parsing of one sorted
// event. Sets the event's packet source on this (trace, machine)'s
// TrackTracker (for claims).
class ScopedSinkDispatch {
 public:
  PERFETTO_ALWAYS_INLINE ScopedSinkDispatch(TraceProcessorContext* ctx,
                                            PacketSource source,
                                            int64_t ts)
      : track_tracker_(ctx->track_tracker.get()) {
    PERFETTO_DCHECK(track_tracker_);
    base::ignore_result(ts);
    track_tracker_->SetActiveSource(source);
  }
  PERFETTO_ALWAYS_INLINE ~ScopedSinkDispatch() {
    track_tracker_->ResetActiveSource();
  }

  ScopedSinkDispatch(const ScopedSinkDispatch&) = delete;
  ScopedSinkDispatch& operator=(const ScopedSinkDispatch&) = delete;
  ScopedSinkDispatch(ScopedSinkDispatch&&) = delete;
  ScopedSinkDispatch& operator=(ScopedSinkDispatch&&) = delete;

 private:
  TrackTracker* const track_tracker_;
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_SCOPED_SINK_DISPATCH_H_
