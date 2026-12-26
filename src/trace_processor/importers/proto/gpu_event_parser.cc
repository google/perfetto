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

#include "src/trace_processor/importers/proto/gpu_event_parser.h"

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/dynamic_string_writer.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/string_view.h"
#include "perfetto/protozero/field.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/event_tracker.h"
#include "src/trace_processor/importers/common/gpu_tracker.h"
#include "src/trace_processor/importers/common/import_logs_tracker.h"
#include "src/trace_processor/importers/common/process_tracker.h"
#include "src/trace_processor/importers/common/slice_tracker.h"
#include "src/trace_processor/importers/common/stats_tracker.h"
#include "src/trace_processor/importers/common/track_compressor.h"
#include "src/trace_processor/importers/common/track_tracker.h"
#include "src/trace_processor/importers/common/tracks.h"
#include "src/trace_processor/importers/common/tracks_common.h"
#include "src/trace_processor/importers/proto/gpu_counter_sequence_state.h"
#include "src/trace_processor/importers/proto/gpu_graph_sequence_state.h"
#include "src/trace_processor/importers/proto/packet_sequence_state_generation.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/profiler_tables_py.h"
#include "src/trace_processor/tables/track_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/types/variadic.h"

#include "protos/perfetto/common/gpu_counter_descriptor.pbzero.h"
#include "protos/perfetto/trace/gpu/gpu_counter_event.pbzero.h"
#include "protos/perfetto/trace/gpu/gpu_interned_data.pbzero.h"
#include "protos/perfetto/trace/gpu/gpu_log.pbzero.h"
#include "protos/perfetto/trace/gpu/gpu_mem_event.pbzero.h"
#include "protos/perfetto/trace/gpu/gpu_render_stage_event.pbzero.h"
#include "protos/perfetto/trace/gpu/vulkan_api_event.pbzero.h"
#include "protos/perfetto/trace/interned_data/interned_data.pbzero.h"

namespace perfetto::trace_processor {

namespace {

// https://www.khronos.org/registry/vulkan/specs/1.1-extensions/man/html/VkObjectType.html
enum VkObjectType {
  VK_OBJECT_TYPE_UNKNOWN = 0,
  VK_OBJECT_TYPE_INSTANCE = 1,
  VK_OBJECT_TYPE_PHYSICAL_DEVICE = 2,
  VK_OBJECT_TYPE_DEVICE = 3,
  VK_OBJECT_TYPE_QUEUE = 4,
  VK_OBJECT_TYPE_SEMAPHORE = 5,
  VK_OBJECT_TYPE_COMMAND_BUFFER = 6,
  VK_OBJECT_TYPE_FENCE = 7,
  VK_OBJECT_TYPE_DEVICE_MEMORY = 8,
  VK_OBJECT_TYPE_BUFFER = 9,
  VK_OBJECT_TYPE_IMAGE = 10,
  VK_OBJECT_TYPE_EVENT = 11,
  VK_OBJECT_TYPE_QUERY_POOL = 12,
  VK_OBJECT_TYPE_BUFFER_VIEW = 13,
  VK_OBJECT_TYPE_IMAGE_VIEW = 14,
  VK_OBJECT_TYPE_SHADER_MODULE = 15,
  VK_OBJECT_TYPE_PIPELINE_CACHE = 16,
  VK_OBJECT_TYPE_PIPELINE_LAYOUT = 17,
  VK_OBJECT_TYPE_RENDER_PASS = 18,
  VK_OBJECT_TYPE_PIPELINE = 19,
  VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT = 20,
  VK_OBJECT_TYPE_SAMPLER = 21,
  VK_OBJECT_TYPE_DESCRIPTOR_POOL = 22,
  VK_OBJECT_TYPE_DESCRIPTOR_SET = 23,
  VK_OBJECT_TYPE_FRAMEBUFFER = 24,
  VK_OBJECT_TYPE_COMMAND_POOL = 25,
  VK_OBJECT_TYPE_SAMPLER_YCBCR_CONVERSION = 1000156000,
  VK_OBJECT_TYPE_DESCRIPTOR_UPDATE_TEMPLATE = 1000085000,
  VK_OBJECT_TYPE_SURFACE_KHR = 1000000000,
  VK_OBJECT_TYPE_SWAPCHAIN_KHR = 1000001000,
  VK_OBJECT_TYPE_DISPLAY_KHR = 1000002000,
  VK_OBJECT_TYPE_DISPLAY_MODE_KHR = 1000002001,
  VK_OBJECT_TYPE_DEBUG_REPORT_CALLBACK_EXT = 1000011000,
  VK_OBJECT_TYPE_OBJECT_TABLE_NVX = 1000086000,
  VK_OBJECT_TYPE_INDIRECT_COMMANDS_LAYOUT_NVX = 1000086001,
  VK_OBJECT_TYPE_DEBUG_UTILS_MESSENGER_EXT = 1000128000,
  VK_OBJECT_TYPE_VALIDATION_CACHE_EXT = 1000160000,
  VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_NV = 1000165000,
  VK_OBJECT_TYPE_PERFORMANCE_CONFIGURATION_INTEL = 1000210000,
  VK_OBJECT_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_KHR =
      VK_OBJECT_TYPE_DESCRIPTOR_UPDATE_TEMPLATE,
  VK_OBJECT_TYPE_SAMPLER_YCBCR_CONVERSION_KHR =
      VK_OBJECT_TYPE_SAMPLER_YCBCR_CONVERSION,
  VK_OBJECT_TYPE_MAX_ENUM = 0x7FFFFFFF
};

using protos::pbzero::GpuCounterDescriptor;
using protos::pbzero::GpuCounterEvent;
using protos::pbzero::GpuRenderStageEvent;
using protos::pbzero::InternedGpuCounterDescriptor;

constexpr auto kRenderStageBlueprint = TrackCompressor::SliceBlueprint(
    "gpu_render_stage",
    tracks::DimensionBlueprints(
        tracks::kUgpuDimensionBlueprint,
        tracks::kGpuIdDimensionBlueprint,
        tracks::StringDimensionBlueprint("render_stage_source"),
        tracks::UintDimensionBlueprint("hwqueue_id"),
        tracks::StringIdDimensionBlueprint("hwqueue_name")),
    tracks::DynamicNameBlueprint());

}  // anonymous namespace

GpuEventParser::GpuEventParser(TraceProcessorContext* context)
    : context_(context),
      context_id_id_(context->storage->InternString("context_id")),
      render_target_id_(context->storage->InternString("render_target")),
      render_target_name_id_(
          context->storage->InternString("render_target_name")),
      render_pass_id_(context->storage->InternString("render_pass")),
      render_pass_name_id_(context->storage->InternString("render_pass_name")),
      render_subpasses_id_(context->storage->InternString("render_subpasses")),
      command_buffer_id_(context->storage->InternString("command_buffer")),
      command_buffers_id_(context->storage->InternString("command_buffers")),
      command_buffer_name_id_(
          context->storage->InternString("command_buffer_name")),
      frame_id_id_(context->storage->InternString("frame_id")),
      submission_id_id_(context->storage->InternString("submission_id")),
      hw_queue_id_id_(context->storage->InternString("hw_queue_id")),
      logical_queue_id_id_(context->storage->InternString("logical_queue_id")),
      upid_id_(context->storage->InternString("upid")),
      pid_id_(context_->storage->InternString("pid")),
      tid_id_(context_->storage->InternString("tid")),
      counter_id_id_(context->storage->InternString("counter_id")),
      short_description_id_(
          context->storage->InternString("short_description")),
      value_type_id_(context->storage->InternString("value_type")),
      standard_counter_id_(context->storage->InternString("standard_counter")),
      category_id_(context->storage->InternString("render_stage_category")),
      stage_name_id_(context->storage->InternString("render_stage_name")),
      kernel_name_id_(context->storage->InternString("kernel_name")),
      kernel_demangled_name_id_(
          context->storage->InternString("kernel_demangled_name")),
      arch_id_(context->storage->InternString("arch")),
      grid_x_id_(context->storage->InternString("launch.grid_size.x")),
      grid_y_id_(context->storage->InternString("launch.grid_size.y")),
      grid_z_id_(context->storage->InternString("launch.grid_size.z")),
      workgroup_x_id_(
          context->storage->InternString("launch.workgroup_size.x")),
      workgroup_y_id_(
          context->storage->InternString("launch.workgroup_size.y")),
      workgroup_z_id_(
          context->storage->InternString("launch.workgroup_size.z")),
      description_id_(context->storage->InternString("description")),
      correlation_id_(context->storage->InternString("correlation_id")),
      standard_stage_id_(context->storage->InternString("standard_stage")),
      parent_stage_id_id_(context->storage->InternString("parent_stage_id")),
      render_pass_instance_id_id_(
          context->storage->InternString("render_pass_instance_id")),
      command_instance_ids_id_(
          context->storage->InternString("command_instance_ids")),
      graph_node_id_id_(context->storage->InternString("graph_node_id")),
      tag_id_(context_->storage->InternString("tag")),
      log_message_id_(context->storage->InternString("message")),
      log_severity_ids_{{context_->storage->InternString("UNSPECIFIED"),
                         context_->storage->InternString("VERBOSE"),
                         context_->storage->InternString("DEBUG"),
                         context_->storage->InternString("INFO"),
                         context_->storage->InternString("WARNING"),
                         context_->storage->InternString("ERROR"),
                         context_->storage->InternString(
                             "UNKNOWN_SEVERITY") /* must be last */}},
      vk_queue_submit_id_(context->storage->InternString("vkQueueSubmit")) {}

namespace {

const char* MeasureUnitToString(int32_t unit) {
  using MU = GpuCounterDescriptor::MeasureUnit;
  switch (unit) {
    case MU::NONE:
      return "";
    case MU::BIT:
      return "bit";
    case MU::KILOBIT:
      return "Kb";
    case MU::MEGABIT:
      return "Mb";
    case MU::GIGABIT:
      return "Gb";
    case MU::TERABIT:
      return "Tb";
    case MU::PETABIT:
      return "Pb";
    case MU::BYTE:
      return "B";
    case MU::KILOBYTE:
      return "KB";
    case MU::MEGABYTE:
      return "MB";
    case MU::GIGABYTE:
      return "GB";
    case MU::TERABYTE:
      return "TB";
    case MU::PETABYTE:
      return "PB";
    case MU::HERTZ:
      return "Hz";
    case MU::KILOHERTZ:
      return "KHz";
    case MU::MEGAHERTZ:
      return "MHz";
    case MU::GIGAHERTZ:
      return "GHz";
    case MU::TERAHERTZ:
      return "THz";
    case MU::PETAHERTZ:
      return "PHz";
    case MU::NANOSECOND:
      return "ns";
    case MU::MICROSECOND:
      return "us";
    case MU::MILLISECOND:
      return "ms";
    case MU::SECOND:
      return "s";
    case MU::MINUTE:
      return "min";
    case MU::HOUR:
      return "h";
    case MU::VERTEX:
      return "Vertex";
    case MU::PIXEL:
      return "Pixel";
    case MU::TRIANGLE:
      return "Triangle";
    case MU::PRIMITIVE:
      return "Primitive";
    case MU::FRAGMENT:
      return "Fragment";
    case MU::MILLIWATT:
      return "mW";
    case MU::WATT:
      return "W";
    case MU::KILOWATT:
      return "kW";
    case MU::JOULE:
      return "J";
    case MU::VOLT:
      return "V";
    case MU::AMPERE:
      return "A";
    case MU::CELSIUS:
      return "C";
    case MU::FAHRENHEIT:
      return "F";
    case MU::KELVIN:
      return "K";
    case MU::PERCENT:
      return "%";
    case MU::INSTRUCTION:
      return "Instruction";
    case MU::CYCLE:
      return "Cycle";
    default:
      return "Unknown";
  }
}

const char* GraphicsApiToString(int32_t api) {
  using Api = protos::pbzero::InternedGraphicsContext::Api;
  switch (api) {
    case Api::OPEN_GL:
      return "OPEN_GL";
    case Api::VULKAN:
      return "VULKAN";
    case Api::OPEN_CL:
      return "OPEN_CL";
    case Api::CUDA:
      return "CUDA";
    case Api::HIP:
      return "HIP";
    default:
      return "UNDEFINED";
  }
}

void AddProtoEnumArg(TraceStorage* storage,
                     ArgsInserter& inserter,
                     StringId key,
                     const char* name) {
  std::string_view enum_name(name);
  if (enum_name == "PBZERO_UNKNOWN_ENUM_VALUE") {
    return;
  }
  inserter.AddArg(key, Variadic::String(storage->InternString(enum_name)));
}

}  // namespace

StringId GpuEventParser::FormatCounterUnit(
    const GpuCounterDescriptor::GpuCounterSpec::Decoder& spec) {
  if (!spec.has_numerator_units() && !spec.has_denominator_units()) {
    return kNullStringId;
  }
  base::DynamicStringWriter unit;
  for (auto number = spec.numerator_units(); number; ++number) {
    if (unit.pos()) {
      unit.AppendChar(':');
    }
    unit.AppendString(base::StringView(MeasureUnitToString(*number)));
  }
  char sep = '/';
  for (auto denom = spec.denominator_units(); denom; ++denom) {
    std::string_view str = MeasureUnitToString(*denom);
    if (str == "") {
      continue;
    }
    unit.AppendChar(sep);
    unit.AppendString(str);
    sep = ':';
  }
  return context_->storage->InternString(unit.GetStringView());
}

TrackId GpuEventParser::InternGpuCounterTrack(
    int32_t gpu_id,
    const GpuCounterDescriptor::GpuCounterSpec::Decoder& spec,
    std::optional<uint32_t> gpu_domain_id) {
  auto name = spec.name();
  auto name_id = context_->storage->InternString(name);
  auto desc_id = context_->storage->InternString(spec.description());
  auto unit_id = FormatCounterUnit(spec);

  auto gpu = static_cast<uint32_t>(gpu_id);
  auto ugpu = context_->gpu_tracker->GetOrCreateGpu(gpu);
  auto args = [&](ArgsInserter& inserter) {
    inserter.AddArg(description_id_, Variadic::String(desc_id));
    inserter.AddArg(counter_id_id_,
                    Variadic::UnsignedInteger(spec.counter_id()));
    if (spec.has_short_description()) {
      inserter.AddArg(short_description_id_,
                      Variadic::String(context_->storage->InternString(
                          spec.short_description())));
    }
    if (spec.has_value_type() &&
        spec.value_type() !=
            GpuCounterDescriptor::GpuCounterSpec::VALUE_TYPE_UNSPECIFIED) {
      using ValueType = GpuCounterDescriptor::GpuCounterSpec::ValueType;
      AddProtoEnumArg(context_->storage.get(), inserter, value_type_id_,
                      GpuCounterDescriptor::GpuCounterSpec::ValueType_Name(
                          static_cast<ValueType>(spec.value_type())));
    }
    if (spec.has_standard_counter() &&
        spec.standard_counter() !=
            GpuCounterDescriptor::STANDARD_COUNTER_UNSPECIFIED) {
      using StandardCounter = GpuCounterDescriptor::StandardCounter;
      AddProtoEnumArg(
          context_->storage.get(), inserter, standard_counter_id_,
          GpuCounterDescriptor::StandardCounter_Name(
              static_cast<StandardCounter>(spec.standard_counter())));
    }
  };
  TrackId track_id =
      gpu_domain_id
          ? context_->track_tracker->InternTrack(
                tracks::kGpuDomainCounterBlueprint,
                tracks::Dimensions(ugpu.value, gpu, *gpu_domain_id, name),
                tracks::DynamicName(name_id), args,
                tracks::DynamicUnit(unit_id))
          : context_->track_tracker->InternTrack(
                tracks::kGpuCounterBlueprint,
                tracks::Dimensions(ugpu.value, gpu, name),
                tracks::DynamicName(name_id), args,
                tracks::DynamicUnit(unit_id));
  gpu_counter_scopes_.Insert(track_id, CounterScope{ugpu, gpu_domain_id});
  return track_id;
}

GpuEventParser::GroupMetadataMap GpuEventParser::BuildGroupMetadata(
    const GpuCounterDescriptor::Decoder& desc) {
  GroupMetadataMap metadata;
  for (auto group_it = desc.counter_groups(); group_it; ++group_it) {
    GpuCounterDescriptor::GpuCounterGroupSpec::Decoder group(*group_it);
    if (!group.has_group_id()) {
      continue;
    }
    auto group_id = static_cast<int32_t>(group.group_id());
    auto name_id = group.has_name()
                       ? context_->storage->InternString(group.name())
                       : kNullStringId;
    auto desc_id = group.has_description()
                       ? context_->storage->InternString(group.description())
                       : kNullStringId;
    metadata.Insert(group_id, GroupMetadata{name_id, desc_id});
  }
  return metadata;
}

void GpuEventParser::InsertCounterGroups(
    TrackId track_id,
    const GpuCounterDescriptor::GpuCounterSpec::Decoder& spec,
    const GroupMetadataMap& group_metadata) {
  if (spec.has_groups()) {
    for (auto group = spec.groups(); group; ++group) {
      tables::GpuCounterGroupTable::Row row;
      row.group_id = *group;
      row.track_id = track_id;
      auto* meta = group_metadata.Find(*group);
      if (meta) {
        row.name = meta->name;
        row.description = meta->description;
      }
      context_->storage->mutable_gpu_counter_group_table()->Insert(row);
    }
  } else {
    tables::GpuCounterGroupTable::Row row;
    row.group_id = protos::pbzero::GpuCounterDescriptor::UNCLASSIFIED;
    row.track_id = track_id;
    context_->storage->mutable_gpu_counter_group_table()->Insert(row);
  }
}

void GpuEventParser::InsertCustomCounterGroups(
    const GpuCounterDescriptor::Decoder& desc,
    const base::FlatHashMap<uint32_t, TrackId>& counter_id_to_track) {
  for (auto group_it = desc.counter_groups(); group_it; ++group_it) {
    GpuCounterDescriptor::GpuCounterGroupSpec::Decoder group(*group_it);
    if (!group.has_group_id()) {
      continue;
    }
    auto group_id = static_cast<int32_t>(group.group_id());
    auto name_id = group.has_name()
                       ? context_->storage->InternString(group.name())
                       : kNullStringId;
    auto desc_id = group.has_description()
                       ? context_->storage->InternString(group.description())
                       : kNullStringId;

    for (auto cid_it = group.counter_ids(); cid_it; ++cid_it) {
      uint32_t counter_id = *cid_it;
      auto* track_id_ptr = counter_id_to_track.Find(counter_id);
      if (!track_id_ptr) {
        continue;
      }
      tables::GpuCounterGroupTable::Row row;
      row.group_id = group_id;
      row.track_id = *track_id_ptr;
      row.name = name_id;
      row.description = desc_id;
      context_->storage->mutable_gpu_counter_group_table()->Insert(row);
    }
  }
}

void GpuEventParser::PushGpuCounterValue(
    int64_t ts,
    double value,
    std::optional<double> weight,
    TrackId track_id,
    bool forwards_looking,
    std::optional<tables::CounterTable::Id>* last_id) {
  // Forwards-looking values and weights apply to the interval starting at
  // `ts`; backwards-looking ones apply to the interval ending at `ts`, so push
  // a placeholder (0) at `ts` and retroactively attach them to `*last_id`.
  auto counter_id = context_->event_tracker->PushCounter(
      ts, forwards_looking ? value : 0.0, track_id);
  std::optional<tables::CounterTable::Id> sample_id =
      forwards_looking ? counter_id : *last_id;
  if (sample_id && !forwards_looking) {
    auto row = (*context_->storage->mutable_counter_table())[*sample_id];
    row.set_value(value);
  }
  if (sample_id && weight) {
    context_->storage->mutable_gpu_counter_weight_table()->Insert(
        {*sample_id, *weight});
  }
  *last_id = counter_id;
}

void GpuEventParser::PushGpuCounterValues(
    int64_t ts,
    const CounterTrackMap& counter_map,
    bool report_missing,
    const GpuCounterEvent::Decoder& event) {
  // The descriptor (interned or inline) was parsed at tokenization time by
  // GraphicsEventModule, which resolved the counter_id -> track mapping passed
  // in `counter_map`. Here we just look up each sample and push its value.
  for (auto it = event.counters(); it; ++it) {
    GpuCounterEvent::GpuCounter::Decoder counter(*it);
    if (!counter.has_counter_id() ||
        !(counter.has_int_value() || counter.has_double_value())) {
      continue;
    }
    const auto* info = counter_map.Find(counter.counter_id());
    if (!info) {
      // Unknown counter_id (no matching spec). For the interned path this is a
      // genuine mismatch; for the legacy path it just means no descriptor has
      // defined this counter yet.
      if (report_missing) {
        context_->stats_tracker->IncrementStats(
            stats::gpu_counters_invalid_spec);
      }
      continue;
    }
    double counter_val = counter.has_int_value()
                             ? static_cast<double>(counter.int_value())
                             : counter.double_value();
    std::optional<double> sample_weight;
    if (counter.has_weight()) {
      double candidate_weight = counter.weight();
      if (std::isfinite(candidate_weight) && candidate_weight >= 0.0) {
        sample_weight = candidate_weight;
      } else {
        context_->stats_tracker->IncrementStats(
            stats::gpu_counters_invalid_weight);
      }
    }
    auto [last_it, inserted] =
        gpu_counter_last_id_.Insert(info->track_id, std::nullopt);
    if (inserted) {
      if (const auto* scope = gpu_counter_scopes_.Find(info->track_id)) {
        if (scope->gpu_domain_id) {
          context_->gpu_tracker->MarkGpuDomainActive(scope->ugpu,
                                                     *scope->gpu_domain_id);
        } else {
          context_->gpu_tracker->MarkGpuActive(scope->ugpu);
        }
      }
    }
    PushGpuCounterValue(ts, counter_val, sample_weight, info->track_id,
                        info->forwards_looking, &*last_it);
  }
}

StringId GpuEventParser::GetFullStageName(
    PacketSequenceStateGeneration* sequence_state,
    const protos::pbzero::GpuRenderStageEvent_Decoder& event) const {
  StringId stage_name;
  if (event.has_stage_iid()) {
    auto stage_iid = event.stage_iid();
    auto* decoder = sequence_state->LookupInternedMessage<
        protos::pbzero::InternedData::kGpuSpecificationsFieldNumber,
        protos::pbzero::InternedGpuRenderStageSpecification>(stage_iid);
    if (!decoder) {
      return kNullStringId;
    }
    stage_name = context_->storage->InternString(decoder->name());
  } else {
    auto stage_id = static_cast<uint64_t>(event.stage_id());
    if (stage_id < gpu_render_stage_ids_.size()) {
      stage_name = gpu_render_stage_ids_[static_cast<size_t>(stage_id)].first;
    } else {
      base::StackString<64> name("render stage(%" PRIu64 ")", stage_id);
      stage_name = context_->storage->InternString(name.string_view());
    }
  }
  return stage_name;
}

void GpuEventParser::InsertTrackForUninternedRenderStage(
    uint32_t gpu_id,
    uint32_t hw_queue_id,
    const GpuRenderStageEvent::Specifications::Description::Decoder& hw_queue) {
  if (!hw_queue.has_name()) {
    return;
  }
  if (hw_queue_id >= gpu_hw_queue_ids_.size()) {
    gpu_hw_queue_ids_.resize(hw_queue_id + 1);
  }

  StringId name = context_->storage->InternString(hw_queue.name());
  StringId description =
      context_->storage->InternString(hw_queue.description());
  gpu_hw_queue_ids_[hw_queue_id] = HwQueueInfo{name, description};

  // Most weell behaved traces will not have to set the name.
  if (gpu_hw_queue_ids_name_to_set_.size() == 0) {
    return;
  }

  // The track might have been created before with a placeholder name.
  // We need to update it if `gpu_hw_queue_ids_name_to_set_` says so.
  auto* it = gpu_hw_queue_ids_name_to_set_.Find(hw_queue_id);
  if (!it || !*it) {
    return;
  }

  // Mark this as handled.
  *it = false;

  auto ugpu = context_->gpu_tracker->GetOrCreateGpu(gpu_id);
  auto factory = context_->track_compressor->CreateTrackFactory(
      kRenderStageBlueprint,
      tracks::Dimensions(ugpu.value, gpu_id, "id", hw_queue_id, kNullStringId),
      tracks::DynamicName(name), [&, this](ArgsInserter& inserter) {
        inserter.AddArg(description_id_, Variadic::String(description));
      });
  TrackId track_id = context_->track_compressor->DefaultTrack(factory);
  auto rr = (*context_->storage->mutable_track_table())[track_id];
  rr.set_name(name);

  PERFETTO_DCHECK(!rr.source_arg_set_id());
  auto inserter = context_->args_tracker->AddArgsTo(track_id);
  inserter.AddArg(description_id_, Variadic::String(description));
}

StringId GpuEventParser::FindDebugName(int32_t vk_object_type,
                                       uint64_t vk_handle) const {
  auto map = debug_marker_names_.find(vk_object_type);
  if (map == debug_marker_names_.end()) {
    return kNullStringId;
  }

  auto name = map->second.find(vk_handle);
  return name == map->second.end() ? kNullStringId : name->second;
}

StringId GpuEventParser::ParseRenderSubpasses(
    const protos::pbzero::GpuRenderStageEvent_Decoder& event) const {
  if (!event.has_render_subpass_index_mask()) {
    return kNullStringId;
  }
  base::DynamicStringWriter writer;
  uint32_t bit_index = 0;
  bool first = true;
  for (auto it = event.render_subpass_index_mask(); it; ++it) {
    auto subpasses_bits = *it;
    do {
      if ((subpasses_bits & 1) != 0) {
        if (!first) {
          writer.AppendChar(',');
        }
        first = false;
        writer.AppendUnsignedInt(bit_index);
      }
      subpasses_bits >>= 1;
      ++bit_index;
    } while (subpasses_bits != 0);
    // Round up to the next multiple of 64.
    bit_index = ((bit_index - 1) / 64 + 1) * 64;
  }
  return context_->storage->InternString(writer.GetStringView());
}

void GpuEventParser::InternGpuContext(
    uint64_t context_id,
    const protos::pbzero::InternedGraphicsContext::Decoder& ctx) {
  if (gpu_contexts_inserted_.Find(context_id)) {
    return;
  }
  gpu_contexts_inserted_[context_id] = true;

  tables::GpuContextTable::Row row;
  row.context_id = static_cast<uint32_t>(context_id);
  if (ctx.has_pid()) {
    row.pid = static_cast<uint32_t>(ctx.pid());
  }
  if (ctx.has_api()) {
    row.api = context_->storage->InternString(
        base::StringView(GraphicsApiToString(ctx.api())));
  }
  context_->storage->mutable_gpu_context_table()->Insert(row);
}

void GpuEventParser::ParseExtraComputeArg(
    PacketSequenceStateGeneration* sequence_state,
    protozero::ConstBytes bytes,
    ArgsInserter* inserter) {
  protos::pbzero::GpuRenderStageEvent_ExtraComputeArg::Decoder arg(bytes);

  StringId name_id = kNullStringId;
  if (arg.has_name_iid()) {
    auto* interned = sequence_state->LookupInternedMessage<
        protos::pbzero::GpuInternedData::kComputeArgNamesFieldNumber,
        protos::pbzero::InternedComputeArgName>(
        static_cast<size_t>(arg.name_iid()));
    if (interned) {
      name_id = context_->storage->InternString(interned->name());
    }
  } else if (arg.has_name()) {
    name_id = context_->storage->InternString(arg.name());
  }

  if (name_id == kNullStringId) {
    return;
  }

  if (arg.has_int_value()) {
    inserter->AddArg(name_id, Variadic::Integer(arg.int_value()));
  } else if (arg.has_uint_value()) {
    inserter->AddArg(name_id, Variadic::UnsignedInteger(arg.uint_value()));
  } else if (arg.has_double_value()) {
    inserter->AddArg(name_id, Variadic::Real(arg.double_value()));
  } else if (arg.has_string_value_iid()) {
    if (auto id = sequence_state->InternedStringId(
            protos::pbzero::InternedData::
                kDebugAnnotationStringValuesFieldNumber,
            arg.string_value_iid())) {
      inserter->AddArg(name_id, Variadic::String(*id));
    }
  } else if (arg.has_string_value()) {
    inserter->AddArg(
        name_id,
        Variadic::String(context_->storage->InternString(arg.string_value())));
  }
}

void GpuEventParser::ParseComputeKernel(
    PacketSequenceStateGeneration* sequence_state,
    uint64_t kernel_iid,
    ArgsInserter* inserter) {
  auto* kernel = sequence_state->LookupInternedMessage<
      protos::pbzero::GpuInternedData::kComputeKernelsFieldNumber,
      protos::pbzero::InternedComputeKernel>(static_cast<size_t>(kernel_iid));
  if (!kernel) {
    return;
  }
  if (kernel->has_name()) {
    inserter->AddArg(
        kernel_name_id_,
        Variadic::String(context_->storage->InternString(kernel->name())));
  }
  if (kernel->has_demangled_name()) {
    inserter->AddArg(kernel_demangled_name_id_,
                     Variadic::String(context_->storage->InternString(
                         kernel->demangled_name())));
  }
  if (kernel->has_arch()) {
    inserter->AddArg(
        arch_id_,
        Variadic::String(context_->storage->InternString(kernel->arch())));
  }
  for (auto it = kernel->args(); it; ++it) {
    ParseExtraComputeArg(sequence_state, *it, inserter);
  }
}

void GpuEventParser::ParseComputeKernelLaunch(
    PacketSequenceStateGeneration* sequence_state,
    protozero::ConstBytes bytes,
    ArgsInserter* inserter) {
  protos::pbzero::GpuRenderStageEvent_ComputeKernelLaunch::Decoder launch(
      bytes);
  if (launch.has_grid_size()) {
    protos::pbzero::GpuRenderStageEvent_Dim3::Decoder grid(launch.grid_size());
    if (grid.has_x()) {
      inserter->AddArg(grid_x_id_, Variadic::UnsignedInteger(grid.x()));
    }
    if (grid.has_y()) {
      inserter->AddArg(grid_y_id_, Variadic::UnsignedInteger(grid.y()));
    }
    if (grid.has_z()) {
      inserter->AddArg(grid_z_id_, Variadic::UnsignedInteger(grid.z()));
    }
  }
  if (launch.has_workgroup_size()) {
    protos::pbzero::GpuRenderStageEvent_Dim3::Decoder wg(
        launch.workgroup_size());
    if (wg.has_x()) {
      inserter->AddArg(workgroup_x_id_, Variadic::UnsignedInteger(wg.x()));
    }
    if (wg.has_y()) {
      inserter->AddArg(workgroup_y_id_, Variadic::UnsignedInteger(wg.y()));
    }
    if (wg.has_z()) {
      inserter->AddArg(workgroup_z_id_, Variadic::UnsignedInteger(wg.z()));
    }
  }
  for (auto it = launch.args(); it; ++it) {
    ParseExtraComputeArg(sequence_state, *it, inserter);
  }
}

std::optional<tables::GpuGraphTable::Id> GpuEventParser::InternGpuGraph(
    PacketSequenceStateGeneration* sequence_state,
    uint64_t graph_iid) {
  auto* graph_state = sequence_state->GetCustomState<GpuGraphSequenceState>();
  if (auto* existing = graph_state->graphs.Find(graph_iid); existing) {
    return *existing;
  }

  auto* graph = sequence_state->LookupInternedMessage<
      protos::pbzero::GpuInternedData::kGpuGraphsFieldNumber,
      protos::pbzero::InternedGpuGraph>(graph_iid);
  if (!graph) {
    return std::nullopt;
  }

  tables::GpuGraphTable::Row row;
  if (graph->has_name()) {
    row.name = context_->storage->InternString(graph->name());
  }
  auto graph_id = context_->storage->mutable_gpu_graph_table()->Insert(row).id;
  graph_state->graphs.Insert(graph_iid, graph_id);

  if (graph->has_args()) {
    auto inserter = context_->args_tracker->AddArgsTo(graph_id);
    for (auto it = graph->args(); it; ++it) {
      ParseExtraComputeArg(sequence_state, *it, &inserter);
    }
  }
  return graph_id;
}

std::optional<tables::GpuGraphNodeTable::Id> GpuEventParser::InternGpuGraphNode(
    PacketSequenceStateGeneration* sequence_state,
    uint64_t root_node_iid) {
  auto* graph_state = sequence_state->GetCustomState<GpuGraphSequenceState>();
  if (auto* existing = graph_state->nodes.Find(root_node_iid); existing) {
    return *existing;
  }

  struct PendingNodeEdges {
    const protos::pbzero::InternedGpuGraphNode::Decoder* decoder;
    tables::GpuGraphNodeTable::Id dest_node_id;
  };
  std::vector<PendingNodeEdges> pending_edges;

  auto ensure_node_row =
      [&](uint64_t node_iid) -> std::optional<tables::GpuGraphNodeTable::Id> {
    if (auto* existing = graph_state->nodes.Find(node_iid); existing) {
      return *existing;
    }

    auto* node = sequence_state->LookupInternedMessage<
        protos::pbzero::GpuInternedData::kGpuGraphNodesFieldNumber,
        protos::pbzero::InternedGpuGraphNode>(node_iid);
    if (!node) {
      return std::nullopt;
    }

    tables::GpuGraphNodeTable::Row row;
    if (node->has_graph_iid()) {
      row.graph_id = InternGpuGraph(sequence_state, node->graph_iid());
    }
    if (node->has_name()) {
      row.name = context_->storage->InternString(node->name());
    }
    if (node->has_subgraph_iid()) {
      row.subgraph_id = InternGpuGraph(sequence_state, node->subgraph_iid());
    }
    // Insert into the map before expanding dependency edges so cycles terminate
    // immediately and each node's edges are emitted at most once.
    auto node_id =
        context_->storage->mutable_gpu_graph_node_table()->Insert(row).id;
    graph_state->nodes.Insert(node_iid, node_id);

    if (node->has_args()) {
      auto inserter = context_->args_tracker->AddArgsTo(node_id);
      for (auto it = node->args(); it; ++it) {
        ParseExtraComputeArg(sequence_state, *it, &inserter);
      }
    }
    if (node->has_dependency_edges()) {
      pending_edges.push_back({node, node_id});
    }
    return node_id;
  };

  auto root_id = ensure_node_row(root_node_iid);
  while (!pending_edges.empty()) {
    PendingNodeEdges current = pending_edges.back();
    pending_edges.pop_back();

    for (auto it = current.decoder->dependency_edges(); it; ++it) {
      protos::pbzero::InternedGpuGraphNode::DependencyEdge::Decoder edge(*it);
      if (!edge.has_node_iid()) {
        continue;
      }
      auto src_node_id = ensure_node_row(edge.node_iid());
      if (!src_node_id) {
        continue;
      }
      tables::GpuGraphEdgeTable::Row edge_row;
      edge_row.source_node_id = *src_node_id;
      edge_row.dest_node_id = current.dest_node_id;
      auto edge_id = context_->storage->mutable_gpu_graph_edge_table()
                         ->Insert(edge_row)
                         .id;
      if (edge.has_args()) {
        auto inserter = context_->args_tracker->AddArgsTo(edge_id);
        for (auto arg_it = edge.args(); arg_it; ++arg_it) {
          ParseExtraComputeArg(sequence_state, *arg_it, &inserter);
        }
      }
    }
  }
  return root_id;
}

void GpuEventParser::FlushGpuGraphs(
    PacketSequenceStateGeneration* sequence_state) {
  std::vector<uint64_t> graph_iids;
  sequence_state->ForEachInternedMessageId(
      protos::pbzero::GpuInternedData::kGpuGraphsFieldNumber,
      [&](uint64_t iid) { graph_iids.push_back(iid); });
  std::sort(graph_iids.begin(), graph_iids.end());
  for (uint64_t iid : graph_iids) {
    InternGpuGraph(sequence_state, iid);
  }

  std::vector<uint64_t> node_iids;
  sequence_state->ForEachInternedMessageId(
      protos::pbzero::GpuInternedData::kGpuGraphNodesFieldNumber,
      [&](uint64_t iid) { node_iids.push_back(iid); });
  std::sort(node_iids.begin(), node_iids.end());
  for (uint64_t iid : node_iids) {
    InternGpuGraphNode(sequence_state, iid);
  }
}

void GpuEventParser::ParseGpuRenderStageEvent(
    int64_t ts,
    PacketSequenceStateGeneration* sequence_state,
    ConstBytes blob) {
  GpuRenderStageEvent::Decoder event(blob);

  int32_t pid = 0;
  uint32_t gpu_id =
      event.has_gpu_id() ? static_cast<uint32_t>(event.gpu_id()) : 0;
  if (event.has_specifications()) {
    GpuRenderStageEvent::Specifications::Decoder spec(event.specifications());
    uint32_t hw_queue_id = 0;
    for (auto it = spec.hw_queue(); it; ++it) {
      GpuRenderStageEvent::Specifications::Description::Decoder hw_queue(*it);
      InsertTrackForUninternedRenderStage(gpu_id, hw_queue_id++, hw_queue);
    }
    for (auto it = spec.stage(); it; ++it) {
      GpuRenderStageEvent::Specifications::Description::Decoder stage(*it);
      if (stage.has_name()) {
        gpu_render_stage_ids_.emplace_back(
            context_->storage->InternString(stage.name()),
            context_->storage->InternString(stage.description()));
      }
    }
    if (spec.has_context_spec()) {
      GpuRenderStageEvent::Specifications::ContextSpec::Decoder context_spec(
          spec.context_spec());
      if (context_spec.has_pid()) {
        pid = context_spec.pid();
      }
    }
  }

  if (event.has_context()) {
    uint64_t context_id = event.context();
    auto* decoder = sequence_state->LookupInternedMessage<
        protos::pbzero::InternedData::kGraphicsContextsFieldNumber,
        protos::pbzero::InternedGraphicsContext>(context_id);
    if (decoder) {
      pid = decoder->pid();
      InternGpuContext(context_id, *decoder);
    }
  }

  if (event.has_event_id()) {
    std::optional<TrackId> track_id;
    StringId track_name = kNullStringId;
    StringId track_description = kNullStringId;
    StringId dimension_name = kNullStringId;
    uint64_t hw_queue_id = 0;
    bool has_explicit_hw_queue_id = false;
    const char* source = nullptr;

    if (event.has_hw_queue_iid()) {
      source = "iid";
      hw_queue_id = event.hw_queue_iid();
      auto* decoder = sequence_state->LookupInternedMessage<
          protos::pbzero::InternedData::kGpuSpecificationsFieldNumber,
          protos::pbzero::InternedGpuRenderStageSpecification>(hw_queue_id);
      if (!decoder) {
        return;
      }
      if (decoder->description().size > 0) {
        track_description =
            context_->storage->InternString(decoder->description());
      }
      if (decoder->has_hw_queue_id()) {
        hw_queue_id = decoder->hw_queue_id();
        has_explicit_hw_queue_id = true;
        if (decoder->name().size > 0) {
          track_name = context_->storage->InternString(decoder->name());
        }
        track_id = context_->gpu_tracker->InternGpuHwQueueTrack(
            gpu_id, hw_queue_id, ts, static_cast<int64_t>(event.duration()),
            track_name, track_description);
      } else {
        track_name = context_->storage->InternString(decoder->name());
        dimension_name = track_name;
      }
    } else {
      source = "id";
      hw_queue_id = static_cast<uint32_t>(event.hw_queue_id());
      if (hw_queue_id < gpu_hw_queue_ids_.size() &&
          gpu_hw_queue_ids_[hw_queue_id].has_value()) {
        track_name = gpu_hw_queue_ids_[hw_queue_id]->name;
        track_description = gpu_hw_queue_ids_[hw_queue_id]->description;
        dimension_name = track_name;
      } else {
        // If the event has a hw_queue_id that does not have a Specification,
        // create a new track for it. Use kNullStringId as dimension to keep it
        // stable.
        base::StackString<64> placeholder_name("Unknown GPU Queue %" PRIu64,
                                               hw_queue_id);
        track_name =
            context_->storage->InternString(placeholder_name.string_view());
        dimension_name = kNullStringId;
        gpu_hw_queue_ids_name_to_set_.Insert(hw_queue_id, true);
      }
    }

    if (!track_id) {
      auto ugpu = context_->gpu_tracker->GetOrCreateGpu(gpu_id);
      track_id = context_->track_compressor->InternScoped(
          kRenderStageBlueprint,
          tracks::Dimensions(ugpu.value, gpu_id, base::StringView(source),
                             static_cast<uint32_t>(hw_queue_id),
                             dimension_name),
          ts, static_cast<int64_t>(event.duration()),
          tracks::DynamicName(track_name), [&](ArgsInserter& inserter) {
            if (track_description != kNullStringId) {
              inserter.AddArg(description_id_,
                              Variadic::String(track_description));
            }
          });
    }

    StringId name_id = kNullStringId;
    if (event.has_name_iid()) {
      auto* event_name = sequence_state->LookupInternedMessage<
          protos::pbzero::InternedData::kEventNamesFieldNumber,
          protos::pbzero::InternedComputeArgName>(
          static_cast<size_t>(event.name_iid()));
      if (event_name) {
        name_id = context_->storage->InternString(event_name->name());
      }
    } else if (event.has_name()) {
      name_id = context_->storage->InternString(event.name());
    } else {
      name_id = GetFullStageName(sequence_state, event);
    }
    std::optional<UniquePid> upid;
    auto get_upid = [&]() {
      if (!upid) {
        upid = context_->process_tracker->GetOrCreateProcess(
            static_cast<uint32_t>(pid));
      }
      return *upid;
    };
    const bool has_parent = event.has_parent_event_id() &&
                            event.parent_event_id() != event.event_id();
    std::optional<SliceId> parent_slice_id;
    if (has_parent) {
      parent_slice_id = context_->gpu_tracker->FindLatestGpuRenderStageSlice(
          event.parent_event_id());
    }
    std::optional<tables::GpuGraphNodeTable::Id> graph_node_id;
    if (event.has_graph_node_iid()) {
      graph_node_id =
          InternGpuGraphNode(sequence_state, event.graph_node_iid());
    }
    auto populate_args = [&](ArgsInserter& inserter) {
      if (event.has_stage_iid()) {
        auto stage_iid = static_cast<size_t>(event.stage_iid());
        auto* decoder = sequence_state->LookupInternedMessage<
            protos::pbzero::InternedData::kGpuSpecificationsFieldNumber,
            protos::pbzero::InternedGpuRenderStageSpecification>(stage_iid);
        if (decoder) {
          inserter.AddArg(
              category_id_,
              Variadic::Integer(static_cast<int64_t>(decoder->category())));
          inserter.AddArg(description_id_,
                          Variadic::String(context_->storage->InternString(
                              decoder->description())));
          // A named event's slice takes the event's name, so the stage
          // (kernel, memory transfer, ...) survives only here.
          inserter.AddArg(stage_name_id_,
                          Variadic::String(context_->storage->InternString(
                              decoder->name())));
          if (decoder->has_standard_stage() &&
              decoder->standard_stage() !=
                  protos::pbzero::InternedGpuRenderStageSpecification::
                      STANDARD_STAGE_UNSPECIFIED) {
            using StandardStage = protos::pbzero::
                InternedGpuRenderStageSpecification::StandardStage;
            AddProtoEnumArg(
                context_->storage.get(), inserter, standard_stage_id_,
                protos::pbzero::InternedGpuRenderStageSpecification::
                    StandardStage_Name(
                        static_cast<StandardStage>(decoder->standard_stage())));
          }
        }
      } else if (event.has_stage_id()) {
        size_t stage_id = static_cast<size_t>(event.stage_id());
        if (stage_id < gpu_render_stage_ids_.size()) {
          inserter.AddArg(
              stage_name_id_,
              Variadic::String(gpu_render_stage_ids_[stage_id].first));
          auto description = gpu_render_stage_ids_[stage_id].second;
          if (description != kNullStringId) {
            inserter.AddArg(description_id_, Variadic::String(description));
          }
        }
      }

      if (event.has_kernel_iid()) {
        ParseComputeKernel(sequence_state, event.kernel_iid(), &inserter);
      }

      if (event.has_launch()) {
        ParseComputeKernelLaunch(sequence_state, event.launch(), &inserter);
      }

      if (event.render_pass_instance_id()) {
        base::StackString<512> id_str("rp:#%" PRIu64,
                                      event.render_pass_instance_id());
        inserter.AddArg(correlation_id_,
                        Variadic::String(context_->storage->InternString(
                            id_str.string_view())));
        inserter.AddArg(
            render_pass_instance_id_id_,
            Variadic::UnsignedInteger(event.render_pass_instance_id()));
      }

      uint32_t command_instance_index = 0;
      for (auto it = event.command_instance_ids(); it; ++it) {
        base::StackString<64> array_key("command_instance_ids[%u]",
                                        command_instance_index++);
        inserter.AddArg(
            command_instance_ids_id_,
            context_->storage->InternString(array_key.string_view()),
            Variadic::UnsignedInteger(*it));
      }

      for (auto it = event.extra_data(); it; ++it) {
        protos::pbzero::GpuRenderStageEvent_ExtraData_Decoder datum(*it);
        StringId name_id = context_->storage->InternString(datum.name());
        StringId value = context_->storage->InternString(
            datum.has_value() ? datum.value() : base::StringView());
        inserter.AddArg(name_id, Variadic::String(value));
      }

      inserter.AddArg(context_id_id_,
                      Variadic::UnsignedInteger(event.context()));
      inserter.AddArg(render_target_id_,
                      Variadic::UnsignedInteger(event.render_target_handle()));
      inserter.AddArg(
          render_target_name_id_,
          Variadic::String(FindDebugName(VK_OBJECT_TYPE_FRAMEBUFFER,
                                         event.render_target_handle())));
      inserter.AddArg(render_pass_id_,
                      Variadic::UnsignedInteger(event.render_pass_handle()));
      inserter.AddArg(render_pass_name_id_, Variadic::String(FindDebugName(
                                                VK_OBJECT_TYPE_RENDER_PASS,
                                                event.render_pass_handle())));
      inserter.AddArg(render_subpasses_id_,
                      Variadic::String(ParseRenderSubpasses(event)));
      inserter.AddArg(command_buffer_id_,
                      Variadic::UnsignedInteger(event.command_buffer_handle()));
      inserter.AddArg(
          command_buffer_name_id_,
          Variadic::String(FindDebugName(VK_OBJECT_TYPE_COMMAND_BUFFER,
                                         event.command_buffer_handle())));
      inserter.AddArg(submission_id_id_,
                      Variadic::Integer(event.submission_id()));
      inserter.AddArg(hw_queue_id_id_, Variadic::UnsignedInteger(hw_queue_id));
      if (event.has_logical_queue_id()) {
        inserter.AddArg(logical_queue_id_id_,
                        Variadic::UnsignedInteger(event.logical_queue_id()));
      }
      inserter.AddArg(upid_id_, Variadic::Integer(get_upid()));
      if (parent_slice_id) {
        inserter.AddArg(parent_stage_id_id_,
                        Variadic::Integer(parent_slice_id->value));
      }
      if (graph_node_id) {
        inserter.AddArg(graph_node_id_id_,
                        Variadic::Integer(graph_node_id->value));
      }
    };

    std::optional<SliceId> opt_slice_id;
    if (has_parent && !parent_slice_id) {
      // Defer arg insertion until OnEventsFullyExtracted only when the parent
      // has not been seen yet (e.g. equal timestamps ordered child before
      // parent), so parent_stage_id is added to the same ArgSet.
      opt_slice_id = context_->slice_tracker->Scoped(
          ts, *track_id, kNullStringId, name_id,
          static_cast<int64_t>(event.duration()));
      if (opt_slice_id) {
        auto inserter = context_->args_tracker->AddArgsTo(*opt_slice_id);
        populate_args(inserter);
        pending_parent_stages_.push_back(
            PendingParentStage{*opt_slice_id, event.parent_event_id(),
                               std::move(inserter).ToCompactArgSet()});
      }
    } else {
      opt_slice_id = context_->slice_tracker->Scoped(
          ts, *track_id, kNullStringId, name_id,
          static_cast<int64_t>(event.duration()), populate_args);
    }

    if (opt_slice_id) {
      SliceId slice_id = *opt_slice_id;
      auto ugpu = context_->gpu_tracker->GetOrCreateGpu(gpu_id);
      if (has_explicit_hw_queue_id) {
        context_->gpu_tracker->MarkGpuHwQueueActive(ugpu, hw_queue_id);
      } else {
        context_->gpu_tracker->MarkGpuActive(ugpu);
      }
      if (event.has_logical_queue_id() && pid != 0) {
        context_->gpu_tracker->MarkGpuLogicalQueueActive(
            get_upid(), ugpu, event.logical_queue_id());
      }

      if (event.has_event_id()) {
        context_->gpu_tracker->AddGpuRenderStageSlice(event.event_id(),
                                                      slice_id);
      }

      for (auto it = event.event_wait_ids(); it; ++it) {
        context_->gpu_tracker->AddEventWait(*it, slice_id);
      }
    }
  }
}

void GpuEventParser::ParseGpuLog(int64_t ts, ConstBytes blob) {
  protos::pbzero::GpuLog::Decoder event(blob);

  static constexpr auto kGpuLogBlueprint =
      tracks::SliceBlueprint("gpu_log", tracks::DimensionBlueprints(),
                             tracks::StaticNameBlueprint("GPU Log"));
  TrackId track_id = context_->track_tracker->InternTrack(kGpuLogBlueprint);
  auto severity = static_cast<size_t>(event.severity());
  StringId severity_id =
      severity < log_severity_ids_.size()
          ? log_severity_ids_[static_cast<size_t>(event.severity())]
          : log_severity_ids_[log_severity_ids_.size() - 1];
  context_->slice_tracker->Scoped(
      ts, track_id, kNullStringId, severity_id, 0,
      [this, &event](ArgsInserter& inserter) {
        if (event.has_tag()) {
          inserter.AddArg(
              tag_id_,
              Variadic::String(context_->storage->InternString(event.tag())));
        }
        if (event.has_log_message()) {
          inserter.AddArg(log_message_id_,
                          Variadic::String(context_->storage->InternString(
                              event.log_message())));
        }
      });
}

void GpuEventParser::ParseVulkanApiEvent(int64_t ts, ConstBytes blob) {
  protos::pbzero::VulkanApiEvent::Decoder vk_event(blob);
  if (vk_event.has_vk_debug_utils_object_name()) {
    ParseVkDebugUtilsObjectName(ts, vk_event.vk_debug_utils_object_name());
  }
  if (!vk_event.has_vk_queue_submit()) {
    return;
  }
  protos::pbzero::VulkanApiEvent_VkQueueSubmit::Decoder event(
      vk_event.vk_queue_submit());
  // Once flow table is implemented, we can create a nice UI that link the
  // vkQueueSubmit to GpuRenderStageEvent.  For now, just add it as in a GPU
  // track so that they can appear close to the render stage slices.
  static constexpr auto kVulkanEventsBlueprint =
      tracks::SliceBlueprint("vulkan_events", tracks::DimensionBlueprints(),
                             tracks::StaticNameBlueprint("Vulkan Events"));
  TrackId track_id =
      context_->track_tracker->InternTrack(kVulkanEventsBlueprint);
  context_->slice_tracker->Scoped(
      ts, track_id, kNullStringId, vk_queue_submit_id_,
      static_cast<int64_t>(event.duration_ns()),
      [this, &event](ArgsInserter& inserter) {
        inserter.AddArg(pid_id_, Variadic::Integer(event.pid()));
        inserter.AddArg(tid_id_, Variadic::Integer(event.tid()));
        if (event.has_vk_command_buffers()) {
          uint32_t count = 0;
          for (auto it = event.vk_command_buffers(); it; ++it, ++count) {
            if (count == 0) {
              // Compatibility: first buffer as a flat "command_buffer"
              inserter.AddArg(command_buffer_id_,
                              Variadic::UnsignedInteger(*it));
            }
            size_t array_index =
                inserter.GetNextArrayEntryIndex(command_buffers_id_);
            std::string child_key =
                "command_buffers[" + std::to_string(array_index) + "]";
            inserter.AddArg(command_buffers_id_,
                            context_->storage->InternString(child_key),
                            Variadic::UnsignedInteger(*it));
            inserter.IncrementArrayEntryIndex(command_buffers_id_);
          }
        }
        inserter.AddArg(submission_id_id_,
                        Variadic::Integer(event.submission_id()));
      });
}

void GpuEventParser::ParseVkDebugUtilsObjectName(int64_t ts, ConstBytes blob) {
  protos::pbzero::VulkanApiEvent_VkDebugUtilsObjectName::Decoder event(blob);
  if (!event.has_object() || event.object() == 0) {
    return;
  }
  // An empty or omitted object_name means the producer cleared the name
  // (pObjectName == NULL in vkSetDebugUtilsObjectNameEXT; producers typically
  // send this when the object is destroyed). It is stored as a NULL tombstone
  // so that point-in-time lookups and later render stages stop resolving the
  // previous name.
  const bool has_name = event.has_object_name() && event.object_name().size > 0;

  tables::VulkanDebugNamesTable::Row row;
  row.ts = ts;
  if (event.has_pid() && event.pid() != 0) {
    row.upid = context_->process_tracker->GetOrCreateProcess(event.pid());
  }
  if (event.has_vk_device() && event.vk_device() != 0) {
    row.vk_device = static_cast<int64_t>(event.vk_device());
  }
  row.object_type = event.object_type();
  row.object = static_cast<int64_t>(event.object());
  if (has_name) {
    StringId name_id = context_->storage->InternString(event.object_name());
    row.name = name_id;
    debug_marker_names_[event.object_type()][event.object()] = name_id;
  } else {
    auto it = debug_marker_names_.find(event.object_type());
    if (it != debug_marker_names_.end()) {
      it->second.erase(event.object());
    }
  }
  context_->storage->mutable_vulkan_debug_names_table()->Insert(row);
}

void GpuEventParser::ParseGpuMemTotalEvent(int64_t ts, ConstBytes blob) {
  protos::pbzero::GpuMemTotalEvent::Decoder gpu_mem_total(blob);

  const uint32_t gpu_id = gpu_mem_total.gpu_id();
  auto ugpu = context_->gpu_tracker->GetOrCreateGpu(gpu_id);

  TrackId track = kInvalidTrackId;
  const uint32_t pid = gpu_mem_total.pid();
  if (pid == 0) {
    // Pid 0 is used to indicate the global total
    track = context_->track_tracker->InternTrack(
        tracks::kGlobalGpuMemoryBlueprint,
        tracks::Dimensions(ugpu.value, gpu_id));
    context_->gpu_tracker->MarkGpuActive(ugpu);
  } else {
    // Process emitting the packet can be different from the pid in the event.
    UniqueTid utid = context_->process_tracker->UpdateThread(pid, pid);
    UniquePid upid = context_->storage->thread_table()[utid].upid().value_or(0);
    track = context_->track_tracker->InternTrack(
        tracks::kProcessGpuMemoryBlueprint,
        tracks::Dimensions(ugpu.value, gpu_id, upid));
    context_->gpu_tracker->MarkProcessGpuActive(upid, ugpu);
  }
  context_->event_tracker->PushCounter(
      ts, static_cast<double>(gpu_mem_total.size()), track);
}

void GpuEventParser::OnGpuGraphInternedData(
    uint32_t packet_sequence_id,
    const RefPtr<PacketSequenceStateGeneration>& state) {
  // Eagerly allocate GpuGraphSequenceState so CreateAfterPacketLoss shares the
  // same state instance with post-loss generations and FlushGpuGraphs does not
  // emit duplicate rows.
  state->GetCustomState<GpuGraphSequenceState>();
  gpu_graph_generations_[packet_sequence_id] = state;
}

void GpuEventParser::OnIncrementalStateCleared(uint32_t packet_sequence_id) {
  if (auto* state = gpu_graph_generations_.Find(packet_sequence_id); state) {
    FlushGpuGraphs(state->get());
    gpu_graph_generations_.Erase(packet_sequence_id);
  }
}

void GpuEventParser::OnEventsFullyExtracted() {
  for (const auto& pending : pending_parent_stages_) {
    auto inserter = context_->args_tracker->AddArgsTo(pending.slice_id);
    for (const auto& arg : pending.args) {
      inserter.AddArg(arg.flat_key, arg.key, arg.value, arg.update_policy);
    }
    if (auto parent_slice_id =
            context_->gpu_tracker->FindLatestGpuRenderStageSlice(
                pending.parent_event_id);
        parent_slice_id && *parent_slice_id != pending.slice_id) {
      inserter.AddArg(parent_stage_id_id_,
                      Variadic::Integer(parent_slice_id->value));
    }
  }
  pending_parent_stages_.clear();

  std::vector<uint32_t> seq_ids;
  seq_ids.reserve(gpu_graph_generations_.size());
  for (auto it = gpu_graph_generations_.GetIterator(); it; ++it) {
    seq_ids.push_back(it.key());
  }
  std::sort(seq_ids.begin(), seq_ids.end());
  for (uint32_t seq_id : seq_ids) {
    FlushGpuGraphs(gpu_graph_generations_[seq_id].get());
  }
  gpu_graph_generations_.Clear();
}

}  // namespace perfetto::trace_processor
