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

#include "src/trace_processor/importers/proto/vulkan_memory_tracker.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>
#include <vector>

#include "perfetto/ext/base/small_vector.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/string_view.h"
#include "perfetto/protozero/field.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/event_tracker.h"
#include "src/trace_processor/importers/common/process_tracker.h"
#include "src/trace_processor/importers/common/track_tracker.h"
#include "src/trace_processor/importers/common/tracks.h"
#include "src/trace_processor/importers/common/tracks_common.h"
#include "src/trace_processor/importers/proto/packet_sequence_state_generation.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/profiler_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/types/variadic.h"

#include "protos/perfetto/trace/gpu/vulkan_memory_event.pbzero.h"
#include "protos/perfetto/trace/interned_data/interned_data.pbzero.h"
#include "protos/perfetto/trace/profiling/profile_common.pbzero.h"

namespace perfetto::trace_processor {

namespace {

// Vulkan flag bitmasks from the Khronos specification (vulkan_core.h) used to
// classify allocations into semantic usage clusters without depending on
// Vulkan headers.
constexpr uint32_t kVkMemoryPropertyHostVisibleBit = 0x00000002;
constexpr uint32_t kVkMemoryPropertyLazilyAllocatedBit = 0x00000010;

constexpr uint64_t kVkBufferUsageTransferSrcBit = 0x00000001;
constexpr uint64_t kVkBufferUsageTransferDstBit = 0x00000002;
constexpr uint64_t kVkBufferUsageUniformTexelBufferBit = 0x00000004;
constexpr uint64_t kVkBufferUsageStorageTexelBufferBit = 0x00000008;
constexpr uint64_t kVkBufferUsageUniformBufferBit = 0x00000010;
constexpr uint64_t kVkBufferUsageStorageBufferBit = 0x00000020;
constexpr uint64_t kVkBufferUsageIndexBufferBit = 0x00000040;
constexpr uint64_t kVkBufferUsageVertexBufferBit = 0x00000080;
constexpr uint64_t kVkBufferUsageIndirectBufferBit = 0x00000100;
constexpr uint64_t kVkBufferUsageConditionalRenderingBit = 0x00000200;
constexpr uint64_t kVkBufferUsageShaderBindingTableBit = 0x00000400;
constexpr uint64_t kVkBufferUsageTransformFeedbackBit = 0x00000800;
constexpr uint64_t kVkBufferUsageTransformFeedbackCounterBit = 0x00001000;
constexpr uint64_t kVkBufferUsageAccelStructBuildInputBit = 0x00080000;
constexpr uint64_t kVkBufferUsageAccelStructStorageBit = 0x00100000;

constexpr uint64_t kVkImageUsageSampledBit = 0x00000004;
constexpr uint64_t kVkImageUsageStorageBit = 0x00000008;
constexpr uint64_t kVkImageUsageColorAttachmentBit = 0x00000010;
constexpr uint64_t kVkImageUsageDepthStencilAttachmentBit = 0x00000020;
constexpr uint64_t kVkImageUsageTransientAttachmentBit = 0x00000040;

constexpr int64_t kVkObjectTypeBuffer = 9;
constexpr int64_t kVkObjectTypeImage = 10;

constexpr std::array<const char*, 16> kClusterNames = {
    "unbound_memory",       "driver",
    "staging_transfer",     "ray_tracing",
    "indirect_gpu_driven",  "compute_storage",
    "uniform_constants",    "geometry_mesh",
    "transform_feedback",   "general_buffer",
    "transient_memoryless", "storage_compute_image",
    "depth_stencil_target", "color_render_target",
    "static_texture",       "general_image",
};

constexpr auto kDriverScopeBlueprint = tracks::CounterBlueprint(
    "vulkan_driver_mem",
    tracks::UnknownUnitBlueprint(),
    tracks::DimensionBlueprints(
        tracks::kProcessDimensionBlueprint,
        tracks::StringDimensionBlueprint("vulkan_allocation_scope")),
    tracks::FnNameBlueprint([](UniquePid, base::StringView scope) {
      return base::StackString<1024>("vulkan.mem.driver.scope.%.*s",
                                     int(scope.size()), scope.data());
    }));

constexpr auto kDeviceMemoryAllocBlueprint = tracks::CounterBlueprint(
    "vulkan_device_mem_allocation",
    tracks::UnknownUnitBlueprint(),
    tracks::DimensionBlueprints(
        tracks::kProcessDimensionBlueprint,
        tracks::UintDimensionBlueprint("vulkan_memory_type")),
    tracks::FnNameBlueprint([](UniquePid, uint32_t type) {
      return base::StackString<1024>(
          "vulkan.mem.device.memory.type.%u.allocation", type);
    }));

constexpr auto kDeviceMemoryBindBlueprint = tracks::CounterBlueprint(
    "vulkan_device_mem_bind",
    tracks::UnknownUnitBlueprint(),
    tracks::DimensionBlueprints(
        tracks::kProcessDimensionBlueprint,
        tracks::UintDimensionBlueprint("vulkan_memory_type")),
    tracks::FnNameBlueprint([](UniquePid, uint32_t type) {
      return base::StackString<1024>("vulkan.mem.device.memory.type.%u.bind",
                                     type);
    }));

constexpr auto kAppUsageBlueprint = tracks::CounterBlueprint(
    "vulkan_mem_app_usage",
    tracks::UnknownUnitBlueprint(),
    tracks::DimensionBlueprints(
        tracks::kProcessDimensionBlueprint,
        tracks::StringDimensionBlueprint("vulkan_memory_cluster")),
    tracks::FnNameBlueprint([](UniquePid, base::StringView cluster) {
      return base::StackString<1024>("vulkan.mem.app.usage.%.*s",
                                     int(cluster.size()), cluster.data());
    }));

constexpr auto kDriverUsageBlueprint = tracks::CounterBlueprint(
    "vulkan_mem_driver_usage",
    tracks::UnknownUnitBlueprint(),
    tracks::DimensionBlueprints(
        tracks::kProcessDimensionBlueprint,
        tracks::StringDimensionBlueprint("vulkan_memory_cluster")),
    tracks::FnNameBlueprint([](UniquePid, base::StringView cluster) {
      return base::StackString<1024>("vulkan.mem.driver.usage.%.*s",
                                     int(cluster.size()), cluster.data());
    }));

template <typename Key, typename DirtyVec>
void RecordTotalDelta(std::unordered_map<Key, int64_t>* totals,
                      DirtyVec* dirty,
                      Key series,
                      int64_t delta) {
  if constexpr (std::is_same_v<Key, StringId>) {
    if (series.is_null()) {
      return;
    }
  }
  if (delta == 0) {
    return;
  }
  int64_t& total = (*totals)[series];
  bool seen = false;
  for (const auto& entry : *dirty) {
    if (entry.first == series) {
      seen = true;
      break;
    }
  }
  if (!seen) {
    dirty->emplace_back(series, total);
  }
  total += delta;
}

template <typename Blueprint, typename Key, typename DirtyVec>
void PushCounterDeltas(TraceProcessorContext* context,
                       UniquePid upid,
                       int64_t ts,
                       const Blueprint& blueprint,
                       const std::unordered_map<Key, int64_t>& totals,
                       const DirtyVec& dirty) {
  for (const auto& [series, prev_val] : dirty) {
    auto it = totals.find(series);
    int64_t new_val = it != totals.end() ? it->second : 0;
    if (new_val != prev_val) {
      TrackId track;
      if constexpr (std::is_same_v<Key, StringId>) {
        base::StringView name = context->storage->GetString(series);
        track = context->track_tracker->InternTrack(
            blueprint, tracks::Dimensions(upid, name));
      } else {
        track = context->track_tracker->InternTrack(
            blueprint, tracks::Dimensions(upid, series));
      }
      context->event_tracker->PushCounter(ts, static_cast<double>(new_val),
                                          track);
    }
  }
}

}  // namespace

VulkanMemoryTracker::VulkanMemoryTracker(TraceProcessorContext* context)
    : context_(context),
      offset_key_id_(context->storage->InternString("offset")),
      object_type_key_id_(context->storage->InternString("object_type")),
      cluster_key_id_(context->storage->InternString("cluster")) {
  static constexpr std::array kEventSources = {
      "UNSPECIFIED",       "DRIVER",     "DEVICE",
      "GPU_DEVICE_MEMORY", "GPU_BUFFER", "GPU_IMAGE",
  };
  for (const auto& event_source : kEventSources) {
    source_strs_id_.emplace_back(context_->storage->InternString(event_source));
  }

  static constexpr std::array kEventOperations = {
      "UNSPECIFIED", "CREATE",        "DESTROY",
      "BIND",        "DESTROY_BOUND", "ANNOTATIONS",
  };
  for (const auto& event_operation : kEventOperations) {
    operation_strs_id_.emplace_back(
        context_->storage->InternString(event_operation));
  }

  static constexpr std::array kEventScopes = {
      "UNSPECIFIED", "COMMAND", "OBJECT", "CACHE", "DEVICE", "INSTANCE",
  };
  for (const auto& event_scope : kEventScopes) {
    scope_strs_id_.emplace_back(context_->storage->InternString(event_scope));
  }

  static_assert(kClusterNames.size() == static_cast<size_t>(Cluster::kCount));
  for (size_t i = 0; i < kClusterNames.size(); ++i) {
    cluster_strs_id_[i] = context_->storage->InternString(kClusterNames[i]);
  }
}

template <int32_t FieldId>
StringId VulkanMemoryTracker::GetInternedString(
    PacketSequenceStateGeneration* state,
    uint64_t iid) {
  auto* decoder =
      state->LookupInternedMessage<FieldId, protos::pbzero::InternedString>(
          iid);
  if (!decoder)
    return kNullStringId;
  return context_->storage->InternString(base::StringView(
      reinterpret_cast<const char*>(decoder->str().data), decoder->str().size));
}

StringId VulkanMemoryTracker::FindSourceString(
    VulkanMemoryEvent::Source source) const {
  return source_strs_id_[static_cast<size_t>(source)];
}

StringId VulkanMemoryTracker::FindOperationString(
    VulkanMemoryEvent::Operation operation) const {
  return operation_strs_id_[static_cast<size_t>(operation)];
}

StringId VulkanMemoryTracker::FindAllocationScopeString(
    VulkanMemoryEvent::AllocationScope scope) const {
  return scope_strs_id_[static_cast<size_t>(scope)];
}

VulkanMemoryTracker::Cluster VulkanMemoryTracker::ClassifyBufferCluster(
    uint64_t usage_flags,
    uint32_t mem_flags) {
  constexpr uint64_t kFunctionalBufferUsageFlags =
      kVkBufferUsageVertexBufferBit | kVkBufferUsageIndexBufferBit |
      kVkBufferUsageUniformBufferBit | kVkBufferUsageStorageBufferBit |
      kVkBufferUsageUniformTexelBufferBit |
      kVkBufferUsageStorageTexelBufferBit | kVkBufferUsageIndirectBufferBit |
      kVkBufferUsageAccelStructStorageBit |
      kVkBufferUsageAccelStructBuildInputBit |
      kVkBufferUsageShaderBindingTableBit | kVkBufferUsageTransformFeedbackBit |
      kVkBufferUsageTransformFeedbackCounterBit |
      kVkBufferUsageConditionalRenderingBit;

  if ((mem_flags & kVkMemoryPropertyHostVisibleBit) &&
      (usage_flags &
       (kVkBufferUsageTransferSrcBit | kVkBufferUsageTransferDstBit)) &&
      !(usage_flags & kFunctionalBufferUsageFlags)) {
    return Cluster::kStagingTransfer;
  }
  if (usage_flags & (kVkBufferUsageAccelStructStorageBit |
                     kVkBufferUsageAccelStructBuildInputBit |
                     kVkBufferUsageShaderBindingTableBit)) {
    return Cluster::kRayTracing;
  }
  if (usage_flags & (kVkBufferUsageIndirectBufferBit |
                     kVkBufferUsageConditionalRenderingBit)) {
    return Cluster::kIndirectGpuDriven;
  }
  if (usage_flags &
      (kVkBufferUsageStorageBufferBit | kVkBufferUsageStorageTexelBufferBit)) {
    return Cluster::kComputeStorage;
  }
  if (usage_flags &
      (kVkBufferUsageUniformBufferBit | kVkBufferUsageUniformTexelBufferBit)) {
    return Cluster::kUniformConstants;
  }
  if (usage_flags &
      (kVkBufferUsageVertexBufferBit | kVkBufferUsageIndexBufferBit)) {
    return Cluster::kGeometryMesh;
  }
  if (usage_flags & (kVkBufferUsageTransformFeedbackBit |
                     kVkBufferUsageTransformFeedbackCounterBit)) {
    return Cluster::kTransformFeedback;
  }
  return Cluster::kGeneralBuffer;
}

VulkanMemoryTracker::Cluster VulkanMemoryTracker::ClassifyImageCluster(
    uint64_t usage_flags,
    uint32_t mem_flags) {
  if ((usage_flags & kVkImageUsageTransientAttachmentBit) ||
      (mem_flags & kVkMemoryPropertyLazilyAllocatedBit)) {
    return Cluster::kTransientMemoryless;
  }
  if (usage_flags & kVkImageUsageStorageBit) {
    return Cluster::kStorageComputeImage;
  }
  if (usage_flags & kVkImageUsageDepthStencilAttachmentBit) {
    return Cluster::kDepthStencilTarget;
  }
  if (usage_flags & kVkImageUsageColorAttachmentBit) {
    return Cluster::kColorRenderTarget;
  }
  if (usage_flags & kVkImageUsageSampledBit) {
    return Cluster::kStaticTexture;
  }
  return Cluster::kGeneralImage;
}

void VulkanMemoryTracker::AttachBinding(ProcessState* proc,
                                        const BindingKey& key,
                                        const BindingState& state) {
  proc->bindings[key] = state;
  if (state.device_memory != 0) {
    proc->block_bindings[state.device_memory].push_back(key);
  }
}

void VulkanMemoryTracker::DetachBinding(ProcessState* proc,
                                        const BindingKey& key) {
  auto it = proc->bindings.find(key);
  if (it == proc->bindings.end()) {
    return;
  }
  int64_t dm = it->second.device_memory;
  proc->bindings.erase(it);
  if (dm != 0) {
    if (auto bit = proc->block_bindings.find(dm);
        bit != proc->block_bindings.end()) {
      auto& vec = bit->second;
      for (size_t i = 0; i < vec.size(); ++i) {
        if (vec[i] == key) {
          vec[i] = vec.back();
          vec.pop_back();
          break;
        }
      }
      if (vec.empty()) {
        proc->block_bindings.erase(bit);
      }
    }
  }
}

// Bindings still attached to a freed block no longer hold memory. Drops them so
// that they leave both app-usage and device-memory-bind totals and are not
// matched against a later block that reuses the same handle.
void VulkanMemoryTracker::ReleaseBlockBindings(ProcessState* proc,
                                               int64_t device_memory,
                                               DirtyCounters* dirty) {
  auto it = proc->block_bindings.find(device_memory);
  if (it == proc->block_bindings.end()) {
    return;
  }
  for (const BindingKey& key : it->second) {
    auto bit = proc->bindings.find(key);
    if (bit == proc->bindings.end()) {
      continue;
    }
    RecordTotalDelta(&proc->app_usage_totals, &dirty->app_usage,
                     bit->second.cluster, -bit->second.size);
    RecordTotalDelta(&proc->device_memory_bind_counters, &dirty->device_binds,
                     bit->second.memory_type, -bit->second.size);
    proc->bindings.erase(bit);
  }
  proc->block_bindings.erase(it);
}

int64_t VulkanMemoryTracker::CoveredBytes(const ProcessState& proc,
                                          int64_t device_memory,
                                          int64_t block_size) {
  if (device_memory == 0 || block_size <= 0) {
    return 0;
  }
  auto bit = proc.block_bindings.find(device_memory);
  if (bit == proc.block_bindings.end() || bit->second.empty()) {
    return 0;
  }
  std::vector<std::pair<int64_t, int64_t>> ranges;
  ranges.reserve(bit->second.size());
  for (const BindingKey& key : bit->second) {
    auto it = proc.bindings.find(key);
    if (it == proc.bindings.end()) {
      continue;
    }
    const BindingState& binding = it->second;
    if (binding.size <= 0 || binding.offset < 0 ||
        binding.offset >= block_size) {
      continue;
    }
    int64_t end =
        binding.offset + std::min(binding.size, block_size - binding.offset);
    if (end > binding.offset) {
      ranges.emplace_back(binding.offset, end);
    }
  }
  if (ranges.empty()) {
    return 0;
  }
  std::sort(ranges.begin(), ranges.end());
  int64_t covered = 0;
  int64_t cur_start = ranges[0].first;
  int64_t cur_end = ranges[0].second;
  for (size_t i = 1; i < ranges.size(); ++i) {
    if (ranges[i].first <= cur_end) {
      cur_end = std::max(cur_end, ranges[i].second);
    } else {
      covered += cur_end - cur_start;
      cur_start = ranges[i].first;
      cur_end = ranges[i].second;
    }
  }
  covered += cur_end - cur_start;
  return covered;
}

void VulkanMemoryTracker::RecomputeBlockUnbound(ProcessState* proc,
                                                int64_t device_memory,
                                                DirtyCounters* dirty) const {
  auto it = proc->blocks.find(device_memory);
  if (it == proc->blocks.end()) {
    return;
  }
  BlockState& block = it->second;
  int64_t new_unbound =
      block.size > 0
          ? std::max<int64_t>(
                0, block.size - CoveredBytes(*proc, device_memory, block.size))
          : 0;
  int64_t delta = new_unbound - block.unbound_bytes;
  if (delta != 0) {
    block.unbound_bytes = new_unbound;
    RecordTotalDelta(&proc->app_usage_totals, &dirty->app_usage,
                     ClusterStringId(Cluster::kUnboundMemory), delta);
  }
}

StringId VulkanMemoryTracker::ProcessDeviceMemoryEvent(
    ProcessState* proc,
    const VulkanMemoryEvent::Decoder& event,
    DirtyCounters* dirty) const {
  const StringId unbound_id = ClusterStringId(Cluster::kUnboundMemory);
  const auto op = static_cast<VulkanMemoryEvent::Operation>(event.operation());
  const int64_t device_memory =
      event.has_device_memory() ? static_cast<int64_t>(event.device_memory())
                                : 0;
  const int64_t size =
      event.has_memory_size() ? static_cast<int64_t>(event.memory_size()) : 0;
  const uint32_t memory_type = static_cast<uint32_t>(event.memory_type());

  if (device_memory == 0) {
    if (op == VulkanMemoryEvent::OP_CREATE) {
      RecordTotalDelta(&proc->app_usage_totals, &dirty->app_usage, unbound_id,
                       size);
      RecordTotalDelta(&proc->device_memory_alloc_counters,
                       &dirty->device_allocs, memory_type, size);
    } else if (op == VulkanMemoryEvent::OP_DESTROY) {
      RecordTotalDelta(&proc->app_usage_totals, &dirty->app_usage, unbound_id,
                       -size);
      RecordTotalDelta(&proc->device_memory_alloc_counters,
                       &dirty->device_allocs, memory_type, -size);
    }
    return unbound_id;
  }

  if (op == VulkanMemoryEvent::OP_CREATE) {
    auto [it, inserted] = proc->blocks.try_emplace(device_memory);
    BlockState& block = it->second;
    if (!inserted) {
      RecordTotalDelta(&proc->app_usage_totals, &dirty->app_usage, unbound_id,
                       -block.unbound_bytes);
      block.unbound_bytes = 0;
      RecordTotalDelta(&proc->device_memory_alloc_counters,
                       &dirty->device_allocs, block.memory_type, -block.size);
    }
    // Clear stale or mid-trace orphan bindings before computing unbound bytes
    // for the new allocation.
    ReleaseBlockBindings(proc, device_memory, dirty);
    block.mem_flags =
        event.has_memory_property_flags() ? event.memory_property_flags() : 0;
    block.memory_type = memory_type;
    block.size = size;
    RecordTotalDelta(&proc->device_memory_alloc_counters, &dirty->device_allocs,
                     memory_type, size);
    RecomputeBlockUnbound(proc, device_memory, dirty);
  } else if (op == VulkanMemoryEvent::OP_DESTROY) {
    auto it = proc->blocks.find(device_memory);
    if (it != proc->blocks.end()) {
      RecordTotalDelta(&proc->device_memory_alloc_counters,
                       &dirty->device_allocs, it->second.memory_type,
                       -it->second.size);
      RecordTotalDelta(&proc->app_usage_totals, &dirty->app_usage, unbound_id,
                       -it->second.unbound_bytes);
      proc->blocks.erase(it);
    }
    ReleaseBlockBindings(proc, device_memory, dirty);
  }
  return unbound_id;
}

StringId VulkanMemoryTracker::ProcessResourceEvent(
    ProcessState* proc,
    const VulkanMemoryEvent::Decoder& event,
    int64_t offset,
    StringId annotation_cluster,
    DirtyCounters* dirty) const {
  const auto source = static_cast<VulkanMemoryEvent::Source>(event.source());
  const auto op = static_cast<VulkanMemoryEvent::Operation>(event.operation());
  const int64_t device_memory =
      event.has_device_memory() ? static_cast<int64_t>(event.device_memory())
                                : 0;
  const int64_t object_handle =
      event.has_object_handle() ? static_cast<int64_t>(event.object_handle())
                                : 0;
  const int64_t size =
      event.has_memory_size() ? static_cast<int64_t>(event.memory_size()) : 0;
  const uint32_t memory_type = static_cast<uint32_t>(event.memory_type());

  uint32_t mem_flags = 0;
  if (device_memory != 0) {
    if (auto bit = proc->blocks.find(device_memory);
        bit != proc->blocks.end()) {
      mem_flags = bit->second.mem_flags;
    }
  }

  auto default_cluster = [&]() {
    return ClusterStringId((source == VulkanMemoryEvent::SOURCE_BUFFER)
                               ? ClassifyBufferCluster(0, mem_flags)
                               : ClassifyImageCluster(0, mem_flags));
  };

  StringId cluster = kNullStringId;
  if (event.has_usage_flags()) {
    cluster = ClusterStringId(
        (source == VulkanMemoryEvent::SOURCE_BUFFER)
            ? ClassifyBufferCluster(event.usage_flags(), mem_flags)
            : ClassifyImageCluster(event.usage_flags(), mem_flags));
  } else if (!annotation_cluster.is_null()) {
    cluster = annotation_cluster;
  }

  if (object_handle == 0) {
    if (op == VulkanMemoryEvent::OP_BIND) {
      if (cluster.is_null()) {
        cluster = default_cluster();
      }
      RecordTotalDelta(&proc->app_usage_totals, &dirty->app_usage, cluster,
                       size);
      RecordTotalDelta(&proc->device_memory_bind_counters, &dirty->device_binds,
                       memory_type, size);
    } else if (op == VulkanMemoryEvent::OP_DESTROY_BOUND) {
      if (cluster.is_null()) {
        cluster = default_cluster();
      }
      RecordTotalDelta(&proc->app_usage_totals, &dirty->app_usage, cluster,
                       -size);
      RecordTotalDelta(&proc->device_memory_bind_counters, &dirty->device_binds,
                       memory_type, -size);
    }
    return cluster;
  }

  BindingKey bkey{static_cast<int32_t>(source), object_handle};
  if (op == VulkanMemoryEvent::OP_BIND) {
    if (cluster.is_null()) {
      cluster = default_cluster();
    }
    int64_t old_dm = 0;
    if (auto old_it = proc->bindings.find(bkey);
        old_it != proc->bindings.end()) {
      old_dm = old_it->second.device_memory;
      RecordTotalDelta(&proc->app_usage_totals, &dirty->app_usage,
                       old_it->second.cluster, -old_it->second.size);
      RecordTotalDelta(&proc->device_memory_bind_counters, &dirty->device_binds,
                       old_it->second.memory_type, -old_it->second.size);
      DetachBinding(proc, bkey);
    }
    if (size > 0) {
      AttachBinding(
          proc, bkey,
          BindingState{device_memory, offset, size, memory_type, cluster});
      RecordTotalDelta(&proc->app_usage_totals, &dirty->app_usage, cluster,
                       size);
      RecordTotalDelta(&proc->device_memory_bind_counters, &dirty->device_binds,
                       memory_type, size);
    }
    if (old_dm != 0 && old_dm != device_memory) {
      RecomputeBlockUnbound(proc, old_dm, dirty);
    }
    if (device_memory != 0) {
      RecomputeBlockUnbound(proc, device_memory, dirty);
    }
  } else if (op == VulkanMemoryEvent::OP_DESTROY_BOUND) {
    if (auto old_it = proc->bindings.find(bkey);
        old_it != proc->bindings.end()) {
      // Label the row with the cluster whose total is decremented.
      cluster = old_it->second.cluster;
      int64_t old_dm = old_it->second.device_memory;
      RecordTotalDelta(&proc->app_usage_totals, &dirty->app_usage,
                       old_it->second.cluster, -old_it->second.size);
      RecordTotalDelta(&proc->device_memory_bind_counters, &dirty->device_binds,
                       old_it->second.memory_type, -old_it->second.size);
      DetachBinding(proc, bkey);
      if (old_dm != 0) {
        RecomputeBlockUnbound(proc, old_dm, dirty);
      }
    } else if (cluster.is_null()) {
      cluster = default_cluster();
    }
  }
  return cluster;
}

StringId VulkanMemoryTracker::ProcessDriverEvent(
    ProcessState* proc,
    const VulkanMemoryEvent::Decoder& event,
    int64_t driver_object_type,
    StringId annotation_cluster,
    DirtyCounters* dirty) const {
  const StringId driver_id = ClusterStringId(Cluster::kDriver);
  const auto op = static_cast<VulkanMemoryEvent::Operation>(event.operation());
  const int64_t alloc_key =
      (event.has_device_memory() && event.device_memory() != 0)
          ? static_cast<int64_t>(event.device_memory())
          : (event.has_memory_address()
                 ? static_cast<int64_t>(event.memory_address())
                 : 0);
  const int64_t size =
      event.has_memory_size() ? static_cast<int64_t>(event.memory_size()) : 0;
  const auto allocation_scope = static_cast<uint32_t>(event.allocation_scope());

  StringId cluster = kNullStringId;
  if (event.has_usage_flags()) {
    if (driver_object_type == kVkObjectTypeBuffer) {
      cluster = ClusterStringId(ClassifyBufferCluster(event.usage_flags(), 0));
    } else if (driver_object_type == kVkObjectTypeImage) {
      cluster = ClusterStringId(ClassifyImageCluster(event.usage_flags(), 0));
    } else {
      cluster = driver_id;
    }
  } else if (!annotation_cluster.is_null()) {
    cluster = annotation_cluster;
  }

  if (alloc_key == 0) {
    if (cluster.is_null()) {
      cluster = driver_id;
    }
    if (op == VulkanMemoryEvent::OP_CREATE) {
      RecordTotalDelta(&proc->driver_usage_totals, &dirty->driver_usage,
                       cluster, size);
      RecordTotalDelta(&proc->driver_scope_counters, &dirty->driver_scopes,
                       ScopeSeries(allocation_scope), size);
    } else if (op == VulkanMemoryEvent::OP_DESTROY) {
      RecordTotalDelta(&proc->driver_usage_totals, &dirty->driver_usage,
                       cluster, -size);
      RecordTotalDelta(&proc->driver_scope_counters, &dirty->driver_scopes,
                       ScopeSeries(allocation_scope), -size);
    }
    return cluster;
  }

  if (op == VulkanMemoryEvent::OP_CREATE) {
    if (cluster.is_null()) {
      cluster = driver_id;
    }
    if (auto old_it = proc->driver_allocs.find(alloc_key);
        old_it != proc->driver_allocs.end()) {
      RecordTotalDelta(&proc->driver_usage_totals, &dirty->driver_usage,
                       old_it->second.cluster, -old_it->second.size);
      RecordTotalDelta(&proc->driver_scope_counters, &dirty->driver_scopes,
                       ScopeSeries(old_it->second.allocation_scope),
                       -old_it->second.size);
      proc->driver_allocs.erase(old_it);
    }
    if (size > 0) {
      proc->driver_allocs[alloc_key] =
          DriverAllocState{size, allocation_scope, cluster};
      RecordTotalDelta(&proc->driver_usage_totals, &dirty->driver_usage,
                       cluster, size);
      RecordTotalDelta(&proc->driver_scope_counters, &dirty->driver_scopes,
                       ScopeSeries(allocation_scope), size);
    }
  } else if (op == VulkanMemoryEvent::OP_DESTROY) {
    if (auto old_it = proc->driver_allocs.find(alloc_key);
        old_it != proc->driver_allocs.end()) {
      // Label the row with the cluster whose total is decremented.
      cluster = old_it->second.cluster;
      RecordTotalDelta(&proc->driver_usage_totals, &dirty->driver_usage,
                       old_it->second.cluster, -old_it->second.size);
      RecordTotalDelta(&proc->driver_scope_counters, &dirty->driver_scopes,
                       ScopeSeries(old_it->second.allocation_scope),
                       -old_it->second.size);
      proc->driver_allocs.erase(old_it);
    } else if (cluster.is_null()) {
      cluster = driver_id;
    }
  } else if (cluster.is_null()) {
    cluster = driver_id;
  }
  return cluster;
}

void VulkanMemoryTracker::ParseVulkanMemoryEvent(
    PacketSequenceStateGeneration* sequence_state,
    protozero::ConstBytes blob) {
  using protos::pbzero::InternedData;
  VulkanMemoryEvent::Decoder vulkan_memory_event(blob);
  tables::VulkanMemoryAllocationsTable::Row vulkan_memory_event_row;
  vulkan_memory_event_row.source = FindSourceString(
      static_cast<VulkanMemoryEvent::Source>(vulkan_memory_event.source()));
  vulkan_memory_event_row.operation =
      FindOperationString(static_cast<VulkanMemoryEvent::Operation>(
          vulkan_memory_event.operation()));
  vulkan_memory_event_row.timestamp = vulkan_memory_event.timestamp();
  UniquePid upid =
      context_->process_tracker->GetOrCreateProcess(vulkan_memory_event.pid());
  vulkan_memory_event_row.upid = upid;
  if (vulkan_memory_event.has_tid() && vulkan_memory_event.tid() != 0) {
    vulkan_memory_event_row.utid =
        vulkan_memory_event.has_pid() && vulkan_memory_event.pid() != 0
            ? context_->process_tracker->UpdateThread(vulkan_memory_event.tid(),
                                                      vulkan_memory_event.pid())
            : context_->process_tracker->GetOrCreateThread(
                  vulkan_memory_event.tid());
  }
  if (vulkan_memory_event.has_device()) {
    vulkan_memory_event_row.device =
        static_cast<int64_t>(vulkan_memory_event.device());
  }
  if (vulkan_memory_event.has_device_memory()) {
    vulkan_memory_event_row.device_memory =
        static_cast<int64_t>(vulkan_memory_event.device_memory());
  }
  if (vulkan_memory_event.has_heap()) {
    vulkan_memory_event_row.heap = vulkan_memory_event.heap();
  }
  if (vulkan_memory_event.has_memory_type()) {
    vulkan_memory_event_row.memory_type = vulkan_memory_event.memory_type();
  }
  if (vulkan_memory_event.has_caller_iid()) {
    vulkan_memory_event_row.function_name =
        GetInternedString<InternedData::kFunctionNamesFieldNumber>(
            sequence_state,
            static_cast<uint64_t>(vulkan_memory_event.caller_iid()));
  }
  if (vulkan_memory_event.has_object_handle()) {
    vulkan_memory_event_row.object_handle =
        static_cast<int64_t>(vulkan_memory_event.object_handle());
  }
  if (vulkan_memory_event.has_memory_address()) {
    vulkan_memory_event_row.memory_address =
        static_cast<int64_t>(vulkan_memory_event.memory_address());
  }
  if (vulkan_memory_event.has_memory_size()) {
    vulkan_memory_event_row.memory_size =
        static_cast<int64_t>(vulkan_memory_event.memory_size());
  }
  if (vulkan_memory_event.has_offset()) {
    vulkan_memory_event_row.offset =
        static_cast<int64_t>(vulkan_memory_event.offset());
  }
  if (vulkan_memory_event.has_allocation_scope()) {
    vulkan_memory_event_row.scope = FindAllocationScopeString(
        static_cast<VulkanMemoryEvent::AllocationScope>(
            vulkan_memory_event.allocation_scope()));
  }

  auto* allocs = context_->storage->mutable_vulkan_memory_allocations_table();
  auto row_and_id = allocs->Insert(vulkan_memory_event_row);

  int64_t annotation_offset = 0;
  int64_t driver_object_type = 0;
  StringId annotation_cluster = kNullStringId;

  if (vulkan_memory_event.has_annotations()) {
    auto inserter = context_->args_tracker->AddArgsTo(row_and_id.id);

    for (auto it = vulkan_memory_event.annotations(); it; ++it) {
      protos::pbzero::VulkanMemoryEventAnnotation::Decoder annotation(*it);

      auto key_id =
          GetInternedString<InternedData::kVulkanMemoryKeysFieldNumber>(
              sequence_state, static_cast<uint64_t>(annotation.key_iid()));

      if (annotation.has_int_value()) {
        int64_t val = annotation.int_value();
        if (key_id == offset_key_id_) {
          annotation_offset = val;
        } else if (key_id == object_type_key_id_) {
          driver_object_type = val;
        }
        inserter.AddArg(key_id, Variadic::Integer(val));
      } else if (annotation.has_double_value()) {
        inserter.AddArg(key_id, Variadic::Real(annotation.double_value()));
      } else if (annotation.has_string_iid()) {
        auto string_id =
            GetInternedString<InternedData::kVulkanMemoryKeysFieldNumber>(
                sequence_state, static_cast<uint64_t>(annotation.string_iid()));
        if (key_id == cluster_key_id_) {
          annotation_cluster = string_id;
        }
        inserter.AddArg(key_id, Variadic::String(string_id));
      }
    }
  }

  int64_t effective_offset =
      vulkan_memory_event.has_offset()
          ? static_cast<int64_t>(vulkan_memory_event.offset())
          : annotation_offset;

  ProcessState& proc = process_states_[upid];
  const auto source =
      static_cast<VulkanMemoryEvent::Source>(vulkan_memory_event.source());
  const int64_t ts = vulkan_memory_event.timestamp();
  DirtyCounters dirty;
  StringId cluster = kNullStringId;

  switch (source) {
    case VulkanMemoryEvent::SOURCE_DEVICE_MEMORY:
      cluster = ProcessDeviceMemoryEvent(&proc, vulkan_memory_event, &dirty);
      break;
    case VulkanMemoryEvent::SOURCE_BUFFER:
    case VulkanMemoryEvent::SOURCE_IMAGE:
      cluster =
          ProcessResourceEvent(&proc, vulkan_memory_event, effective_offset,
                               annotation_cluster, &dirty);
      break;
    case VulkanMemoryEvent::SOURCE_DRIVER:
      cluster =
          ProcessDriverEvent(&proc, vulkan_memory_event, driver_object_type,
                             annotation_cluster, &dirty);
      break;
    case VulkanMemoryEvent::SOURCE_UNSPECIFIED:
    case VulkanMemoryEvent::SOURCE_DEVICE:
      if (!annotation_cluster.is_null()) {
        cluster = annotation_cluster;
      }
      break;
  }

  if (!cluster.is_null()) {
    row_and_id.row_reference.set_cluster(cluster);
  }

  PushCounterDeltas(context_, upid, ts, kDeviceMemoryAllocBlueprint,
                    proc.device_memory_alloc_counters, dirty.device_allocs);
  PushCounterDeltas(context_, upid, ts, kDeviceMemoryBindBlueprint,
                    proc.device_memory_bind_counters, dirty.device_binds);
  PushCounterDeltas(context_, upid, ts, kDriverScopeBlueprint,
                    proc.driver_scope_counters, dirty.driver_scopes);
  PushCounterDeltas(context_, upid, ts, kAppUsageBlueprint,
                    proc.app_usage_totals, dirty.app_usage);
  PushCounterDeltas(context_, upid, ts, kDriverUsageBlueprint,
                    proc.driver_usage_totals, dirty.driver_usage);
}

}  // namespace perfetto::trace_processor
