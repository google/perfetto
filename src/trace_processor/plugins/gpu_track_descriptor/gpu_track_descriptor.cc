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
#include <optional>

#include "perfetto/base/compiler.h"
#include "protos/perfetto/trace/gpu/gpu_track_event.pbzero.h"
#include "src/trace_processor/core/plugin/plugin.h"
#include "src/trace_processor/importers/common/gpu_tracker.h"
#include "src/trace_processor/importers/proto/proto_importer_module.h"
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
        ugpu_dim_(RegisterWellKnownDimension(context->storage.get(), "ugpu")),
        gpu_dim_(RegisterWellKnownDimension(context->storage.get(), "gpu")),
        gpu_domain_dim_(
            RegisterWellKnownDimension(context->storage.get(), "gpu_domain")),
        gpu_hw_queue_dim_(
            RegisterWellKnownDimension(context->storage.get(), "gpu_hw_queue")),
        gpu_logical_queue_dim_(
            RegisterWellKnownDimension(context->storage.get(),
                                       "gpu_logical_queue")) {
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
        descriptor->dimensions.push_back({ugpu_dim_, ugpu.value});
        descriptor->dimensions.push_back({gpu_dim_, gpu_id});
      }
    }
    if (gpu.has_gpu_domain_id()) {
      descriptor->dimensions.push_back({gpu_domain_dim_, gpu.gpu_domain_id()});
    }
    if (gpu.has_hw_queue_id()) {
      descriptor->dimensions.push_back(
          {gpu_hw_queue_dim_, static_cast<int64_t>(gpu.hw_queue_id())});
    } else if (gpu.has_logical_queue_id()) {
      descriptor->dimensions.push_back(
          {gpu_logical_queue_dim_,
           static_cast<int64_t>(gpu.logical_queue_id())});
    }
  }

  bool ShouldMaterializeDescriptor(
      const TrackDescriptorMaterializationContext& desc) override {
    if (desc.utid()) {
      return false;
    }
    const auto& gpu_tracker = *trace_context_->gpu_tracker;
    std::optional<tables::GpuTable::Id> ugpu;
    if (auto ugpu_val = desc.GetDimension(ugpu_dim_)) {
      ugpu = tables::GpuTable::Id(static_cast<uint32_t>(*ugpu_val));
    }
    if (auto lq = desc.GetDimension(gpu_logical_queue_dim_)) {
      auto upid = desc.upid();
      return upid && !desc.GetDimension(gpu_hw_queue_dim_) &&
             !desc.GetDimension(gpu_domain_dim_) &&
             gpu_tracker.IsGpuLogicalQueueActive(*upid, ugpu,
                                                 static_cast<uint64_t>(*lq));
    }
    if (!ugpu) {
      return false;
    }
    if (auto upid = desc.upid()) {
      return !desc.GetDimension(gpu_hw_queue_dim_) &&
             !desc.GetDimension(gpu_domain_dim_) &&
             gpu_tracker.IsProcessGpuActive(*upid, *ugpu);
    }
    if (auto hw_queue = desc.GetDimension(gpu_hw_queue_dim_)) {
      return !desc.GetDimension(gpu_domain_dim_) &&
             gpu_tracker.IsGpuHwQueueActive(*ugpu,
                                            static_cast<uint64_t>(*hw_queue));
    }
    if (auto domain = desc.GetDimension(gpu_domain_dim_)) {
      return gpu_tracker.IsGpuDomainActive(*ugpu,
                                           static_cast<uint32_t>(*domain));
    }
    return gpu_tracker.IsGpuActive(*ugpu);
  }

 private:
  TraceProcessorContext* const trace_context_;
  const WellKnownDimensionId ugpu_dim_;
  const WellKnownDimensionId gpu_dim_;
  const WellKnownDimensionId gpu_domain_dim_;
  const WellKnownDimensionId gpu_hw_queue_dim_;
  const WellKnownDimensionId gpu_logical_queue_dim_;
};

class GpuTrackDescriptorPlugin : public Plugin<GpuTrackDescriptorPlugin> {
 public:
  ~GpuTrackDescriptorPlugin() override;

  void RegisterProtoImporterModules(
      ProtoImporterModuleContext* module_context,
      TraceProcessorContext* trace_context) override {
    if (auto* ext_ctx = module_context->track_event_extension_parser_context) {
      ext_ctx->parsers.emplace_back(
          std::make_unique<GpuTrackDescriptorParser>(ext_ctx, trace_context));
    }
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
