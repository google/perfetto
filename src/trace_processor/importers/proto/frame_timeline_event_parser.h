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

#ifndef SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_FRAME_TIMELINE_EVENT_PARSER_H_
#define SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_FRAME_TIMELINE_EVENT_PARSER_H_

#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/protozero/field.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/track_compressor.h"
#include "src/trace_processor/storage/trace_storage.h"

#include "protos/third_party/android/frameworks/native/tracing/frameworks_native_trace_packet.pbzero.h"

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace perfetto {

namespace trace_processor {

using FrameTimelineEvent = com::android::internal::pbzero::FrameTimelineEvent;
using FrameTimelineEventDecoder =
    com::android::internal::pbzero::FrameTimelineEvent_Decoder;

class TraceProcessorContext;

// Class for parsing graphics frame related events.
class FrameTimelineEventParser {
 public:
  using ConstBytes = protozero::ConstBytes;
  explicit FrameTimelineEventParser(TraceProcessorContext*);

  void ParseFrameTimelineEvent(int64_t timestamp, ConstBytes);

 private:
  enum class TrackType : uint8_t {
    kExpected,
    kActual,
    kInput,
  };

  void ParseExpectedDisplayFrameStart(int64_t timestamp, ConstBytes);
  void ParseActualDisplayFrameStart(int64_t timestamp, ConstBytes);
  StringId CalculateDisplayFrameJankTag(int32_t jank_type);

  void ParseExpectedSurfaceFrameStart(int64_t timestamp, ConstBytes);
  void ParseActualSurfaceFrameStart(int64_t timestamp, ConstBytes);
  void ParseInputTimelineStart(int64_t timestamp, ConstBytes);
  StringId CalculateSurfaceFrameJankTag(
      int32_t jank_type,
      std::optional<int32_t> present_type_opt);

  void ParseFrameEnd(int64_t timestamp, ConstBytes);

  TraceProcessorContext* const context_;

  // Cookie -> TrackType map. Since cookies are globally unique per slice, this
  // helps in allowing the producer to send only the cookie as the End marker
  // without the need for any other fields.
  base::FlatHashMap<int64_t, std::pair<UniquePid, TrackType>> cookie_map_;

  std::array<StringId, 6> present_type_ids_;
  std::array<StringId, 6> present_type_experimental_ids_;
  std::array<StringId, 4> prediction_type_ids_;
  std::array<StringId, 4> jank_severity_type_ids_;
  std::array<StringId, 4> latched_fence_state_ids_;

  const StringId surface_frame_token_id_;
  const StringId display_frame_token_id_;
  const StringId animation_time_millis_id_;
  const StringId input_latency_millis_id_;
  const StringId present_delay_millis_id_;
  const StringId vsync_resynced_jitter_millis_id_;
  const StringId present_type_id_;
  const StringId present_type_experimental_id_;
  const StringId on_time_finish_id_;
  const StringId gpu_composition_id_;
  const StringId jank_type_id_;
  const StringId jank_type_experimental_id_;
  const StringId jank_severity_type_id_;
  const StringId jank_severity_score_id_;
  const StringId jank_debug_metadata_id_;
  const StringId layer_name_id_;
  const StringId prediction_type_id_;
  const StringId jank_tag_id_;
  const StringId jank_tag_experimental_id_;
  const StringId is_buffer_id_;
  const StringId latched_unsignaled_count_id_;
  const StringId addressable_unsignaled_latch_count_id_;
  const StringId latched_fence_state_id_;
  const StringId input_event_id_id_;
  const StringId input_expected_deadline_nanos_id_;
  const StringId input_expected_surface_frame_token_id_;
  const StringId input_timeline_event_id_flat_key_id_;
  const StringId input_timeline_event_time_flat_key_id_;
  const StringId input_timeline_expected_deadline_flat_key_id_;
  const StringId input_timeline_is_janky_flat_key_id_;
  const StringId input_timeline_expected_token_flat_key_id_;

  const StringId jank_tag_unspecified_id_;
  const StringId jank_tag_none_id_;
  const StringId jank_tag_self_id_;
  const StringId jank_tag_other_id_;
  const StringId jank_tag_dropped_id_;
  const StringId jank_tag_buffer_stuffing_id_;
  const StringId jank_tag_sf_stuffing_id_;
  const StringId jank_tag_none_perceivable_id_;

  // Maps (upid, SurfaceFrame token) -> optional SliceId of its Expected
  // Timeline slice. The expected timeline is the same for a given token no
  // matter how many times it's seen, so presence in this map deduplicates
  // duplicate expected timeline slices per process while also storing the
  // SliceId so janky Input Timeline slices can emit flow arrows to the
  // expected frame they missed.
  // This map is used only for SurfaceFrames because there is no way two
  // DisplayFrames use the same token unless there is something wrong with
  // SurfaceFlinger.
  base::FlatHashMap<std::pair<UniquePid, int64_t>, std::optional<SliceId>>
      expected_timeline_token_to_slice_;
  // Maps (upid, SurfaceFrame token) -> SliceId so Input Timeline slices can
  // connect flow arrows to their Actual Timeline frame slices.
  base::FlatHashMap<std::pair<UniquePid, int64_t>, SliceId>
      actual_timeline_token_to_slice_;
  // Maps (upid, actual_token) -> Input Timeline slices waiting for their
  // enclosing ActualSurfaceFrameStart slice to be parsed so flow arrows can be
  // connected.
  base::FlatHashMap<std::pair<UniquePid, int64_t>, std::vector<SliceId>>
      pending_input_flows_;
  // Maps (upid, expected_token) -> janky Input Timeline slices waiting for
  // their missed ExpectedSurfaceFrameStart slice to be parsed so flow arrows
  // can be connected.
  base::FlatHashMap<std::pair<UniquePid, int64_t>, std::vector<SliceId>>
      pending_expected_input_flows_;

  std::multimap<int64_t, SliceId> display_token_to_surface_slice_;
};
}  // namespace trace_processor
}  // namespace perfetto

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_FRAME_TIMELINE_EVENT_PARSER_H_
