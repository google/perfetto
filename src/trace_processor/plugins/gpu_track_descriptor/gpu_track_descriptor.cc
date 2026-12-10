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

#include "src/trace_processor/plugins/gpu_track_descriptor/gpu_track_descriptor.h"

#include <cstdint>
#include <memory>

#include "perfetto/base/compiler.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "protos/perfetto/trace/gpu/gpu_track_event.pbzero.h"
#include "src/trace_processor/core/plugin/plugin.h"
#include "src/trace_processor/importers/common/gpu_tracker.h"
#include "src/trace_processor/importers/common/stats_tracker.h"
#include "src/trace_processor/importers/proto/packet_sequence_state_generation.h"
#include "src/trace_processor/importers/proto/track_event_extension_parser.h"
#include "src/trace_processor/importers/proto/typed_proto_field.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace perfetto::trace_processor::gpu_track_descriptor {
namespace {

using protos::pbzero::GpuTrackDescriptor;
using protos::pbzero::GpuTrackDescriptorExtension;

// Parses the GpuTrackDescriptor extension of TrackDescriptors into dimensions
// of their tracks.
class GpuTrackDescriptorParser : public TrackEventExtensionParser {
 public:
  GpuTrackDescriptorParser(TrackEventExtensionParserContext* parser_context,
                           TraceProcessorContext* context)
      : TrackEventExtensionParser(parser_context),
        trace_context_(context),
        ugpu_key_(context->storage->InternString("ugpu")),
        gpu_key_(context->storage->InternString("gpu")),
        gpu_domain_key_(context->storage->InternString("gpu_domain")) {
    RegisterTrackDescriptorExtension(
        GpuTrackDescriptorExtension::kGpuTrackFieldNumber);
  }

  void OnTrackDescriptorField(
      const TypedProtoField& field,
      TrackDescriptorFieldContext* descriptor) override {
    GpuTrackDescriptor::Decoder gpu(
        field.Cast<GpuTrackDescriptorExtension::kGpuTrack>());
    if (gpu.has_gpu_id()) {
      if (gpu.gpu_id() < 0) {
        descriptor->errors.push_back(stats::track_descriptor_invalid_gpu_id);
      } else {
        // The well-known gpu dimension, with the same args as the tracks of
        // GPU data sources, so that they can be joined with the gpu table and
        // with each other.
        auto gpu_id = static_cast<uint32_t>(gpu.gpu_id());
        auto ugpu = trace_context_->gpu_tracker->GetOrCreateGpu(gpu_id);
        descriptor->dimensions.push_back({ugpu_key_, ugpu.value});
        descriptor->dimensions.push_back({gpu_key_, gpu_id});
      }
    }
    if (gpu.has_gpu_domain_id()) {
      descriptor->dimensions.push_back({gpu_domain_key_, gpu.gpu_domain_id()});
    }
    if (gpu.has_hw_queue_iid()) {
      BindHwQueue(gpu.hw_queue_iid(), descriptor);
    }
  }

 private:
  // Binds the GPU hardware queue |hw_queue_iid| of the descriptor's packet
  // sequence to its track, which then takes the queue's render stage events.
  void BindHwQueue(uint64_t hw_queue_iid,
                   TrackDescriptorFieldContext* descriptor) {
    // The queue of a track is the one of its first descriptor.
    auto [first_hw_queue_iid, inserted] =
        hw_queue_iid_by_uuid_.Insert(descriptor->uuid, hw_queue_iid);
    if (!inserted) {
      if (*first_hw_queue_iid != hw_queue_iid) {
        trace_context_->stats_tracker->IncrementStats(
            stats::track_descriptor_gpu_queue_conflict);
      }
      return;
    }
    if (!trace_context_->gpu_tracker->BindHwQueueToTrackDescriptor(
            trace_context_->trace_id().value,
            descriptor->sequence_state->trusted_packet_sequence_id(),
            hw_queue_iid, descriptor->uuid)) {
      descriptor->errors.push_back(stats::track_descriptor_gpu_queue_conflict);
    }
  }

  TraceProcessorContext* const trace_context_;
  const StringId ugpu_key_;
  const StringId gpu_key_;
  const StringId gpu_domain_key_;

  // The hw_queue_iid of the first descriptor of each track which binds one.
  base::FlatHashMap<uint64_t, uint64_t> hw_queue_iid_by_uuid_;
};

class GpuTrackDescriptorPlugin : public Plugin<GpuTrackDescriptorPlugin> {
 public:
  ~GpuTrackDescriptorPlugin() override;

  void RegisterTrackEventExtensions(
      TrackEventExtensionParserContext* ctx,
      TraceProcessorContext* trace_context) override {
    ctx->parsers.emplace_back(
        std::make_unique<GpuTrackDescriptorParser>(ctx, trace_context));
  }
};

GpuTrackDescriptorPlugin::~GpuTrackDescriptorPlugin() = default;

}  // namespace

void RegisterPlugin() {
  static PluginRegistration reg(
      []() -> std::unique_ptr<PluginBase> {
        return std::make_unique<GpuTrackDescriptorPlugin>();
      },
      GpuTrackDescriptorPlugin::kPluginId,
      GpuTrackDescriptorPlugin::kDepIds.data(),
      GpuTrackDescriptorPlugin::kDepIds.size());
  base::ignore_result(reg);
}

}  // namespace perfetto::trace_processor::gpu_track_descriptor
