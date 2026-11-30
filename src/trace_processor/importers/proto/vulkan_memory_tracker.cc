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
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#include "perfetto/ext/base/flat_hash_map.h"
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
    tracks::kBytesUnitBlueprint,
    tracks::DimensionBlueprints(
        tracks::kProcessDimensionBlueprint,
        tracks::StringDimensionBlueprint("vulkan_memory_cluster")),
    tracks::FnNameBlueprint([](UniquePid, base::StringView cluster) {
      return base::StackString<1024>("vulkan.mem.app.usage.%.*s",
                                     int(cluster.size()), cluster.data());
    }));

constexpr auto kDriverUsageBlueprint = tracks::CounterBlueprint(
    "vulkan_mem_driver_usage",
    tracks::kBytesUnitBlueprint,
    tracks::DimensionBlueprints(
        tracks::kProcessDimensionBlueprint,
        tracks::StringDimensionBlueprint("vulkan_memory_cluster")),
    tracks::FnNameBlueprint([](UniquePid, base::StringView cluster) {
      return base::StackString<1024>("vulkan.mem.driver.usage.%.*s",
                                     int(cluster.size()), cluster.data());
    }));

constexpr uint64_t kMaxSignedSize =
    static_cast<uint64_t>(std::numeric_limits<int64_t>::max());

std::optional<int64_t> ReadValidEventSize(
    const protos::pbzero::VulkanMemoryEvent::Decoder& event) {
  if (!event.has_memory_size()) {
    return 0;
  }
  uint64_t raw_size = event.memory_size();
  if (raw_size > kMaxSignedSize) {
    return std::nullopt;
  }
  return static_cast<int64_t>(raw_size);
}

template <typename Key, typename Uint128T, typename DirtyVec>
void RecordTotalDelta(base::FlatHashMap<Key, Uint128T>* totals,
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
  auto record_dirty = [dirty, series](const Uint128T& prev_val) {
    for (const auto& entry : *dirty) {
      if (entry.first == series) {
        return;
      }
    }
    dirty->emplace_back(series, prev_val);
  };
  if (delta < 0) {
    Uint128T* total = totals->Find(series);
    if (total == nullptr || total->IsZero()) {
      return;
    }
    record_dirty(*total);
    const uint64_t dec = static_cast<uint64_t>(-(delta + 1)) + 1;
    total->SubClamped(dec);
    return;
  }
  Uint128T& total = (*totals)[series];
  record_dirty(total);
  total.Add(static_cast<uint64_t>(delta));
}

template <typename Blueprint,
          typename Key,
          typename Uint128T,
          typename DirtyVec>
void PushCounterDeltas(TraceProcessorContext* context,
                       UniquePid upid,
                       int64_t ts,
                       const Blueprint& blueprint,
                       const base::FlatHashMap<Key, Uint128T>& totals,
                       const DirtyVec& dirty) {
  for (const auto& [series, prev_val] : dirty) {
    const Uint128T* total = totals.Find(series);
    Uint128T new_val = total != nullptr ? *total : Uint128T{};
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
      context->event_tracker->PushCounter(ts, new_val.ToDouble(), track);
    }
  }
}

template <typename Vec, typename UpdateMovedFn>
void SwapAndPopAt(Vec* vec, size_t idx, UpdateMovedFn update_moved) {
  if (idx + 1 < vec->size()) {
    (*vec)[idx] = vec->back();
    update_moved((*vec)[idx], idx);
  }
  vec->pop_back();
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
  const auto idx = static_cast<size_t>(source);
  return idx < source_strs_id_.size() ? source_strs_id_[idx]
                                      : source_strs_id_[0];
}

StringId VulkanMemoryTracker::FindOperationString(
    VulkanMemoryEvent::Operation operation) const {
  const auto idx = static_cast<size_t>(operation);
  return idx < operation_strs_id_.size() ? operation_strs_id_[idx]
                                         : operation_strs_id_[0];
}

StringId VulkanMemoryTracker::FindAllocationScopeString(
    VulkanMemoryEvent::AllocationScope scope) const {
  const auto idx = static_cast<size_t>(scope);
  return idx < scope_strs_id_.size() ? scope_strs_id_[idx] : scope_strs_id_[0];
}

VulkanMemoryTracker::Cluster VulkanMemoryTracker::ClassifyBufferCluster(
    uint64_t usage_flags,
    uint32_t mem_flags) {
  constexpr uint64_t kTransferBufferUsageFlags =
      kVkBufferUsageTransferSrcBit | kVkBufferUsageTransferDstBit;

  if ((mem_flags & kVkMemoryPropertyHostVisibleBit) &&
      (usage_flags & kTransferBufferUsageFlags) != 0 &&
      (usage_flags & ~kTransferBufferUsageFlags) == 0) {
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

void VulkanMemoryTracker::RecordBindDelta(ProcessState* proc,
                                          DirtyCounters* dirty,
                                          StringId cluster,
                                          uint32_t memory_type,
                                          int64_t delta) {
  RecordTotalDelta(&proc->app_usage_totals, &dirty->app_usage, cluster, delta);
  RecordTotalDelta(&proc->device_memory_bind_counters, &dirty->device_binds,
                   memory_type, delta);
}

void VulkanMemoryTracker::RecordDriverDelta(ProcessState* proc,
                                            DirtyCounters* dirty,
                                            StringId cluster,
                                            uint32_t allocation_scope,
                                            int64_t delta) const {
  RecordTotalDelta(&proc->driver_usage_totals, &dirty->driver_usage, cluster,
                   delta);
  RecordTotalDelta(&proc->driver_scope_counters, &dirty->driver_scopes,
                   ScopeSeries(allocation_scope), delta);
}

uint32_t VulkanMemoryTracker::UpdateCoverageNode(BlockState* block,
                                                 uint32_t node_idx,
                                                 int64_t lo,
                                                 int64_t hi,
                                                 int64_t start,
                                                 int64_t end,
                                                 int32_t delta) {
  if (node_idx == kInvalidCoverageNode) {
    if (delta < 0) {
      return kInvalidCoverageNode;
    }
    if (block->coverage_free_head != kInvalidCoverageNode) {
      node_idx = block->coverage_free_head;
      block->coverage_free_head = block->coverage_nodes[node_idx].left;
      block->coverage_nodes[node_idx] = CoverageNode{};
    } else {
      node_idx = static_cast<uint32_t>(block->coverage_nodes.size());
      block->coverage_nodes.emplace_back();
    }
  }

  if (start <= lo && hi <= end) {
    block->coverage_nodes[node_idx].cover += delta;
  } else {
    const int64_t mid = lo + (hi - lo) / 2;
    if (start < mid) {
      const uint32_t left = block->coverage_nodes[node_idx].left;
      const uint32_t updated =
          UpdateCoverageNode(block, left, lo, mid, start, end, delta);
      block->coverage_nodes[node_idx].left = updated;
    }
    if (end > mid) {
      const uint32_t right = block->coverage_nodes[node_idx].right;
      const uint32_t updated =
          UpdateCoverageNode(block, right, mid, hi, start, end, delta);
      block->coverage_nodes[node_idx].right = updated;
    }
  }

  CoverageNode& node = block->coverage_nodes[node_idx];
  if (node.cover <= 0 && node.left == kInvalidCoverageNode &&
      node.right == kInvalidCoverageNode) {
    node.cover = 0;
    node.covered = 0;
    node.left = block->coverage_free_head;
    block->coverage_free_head = node_idx;
    return kInvalidCoverageNode;
  }
  if (node.cover > 0) {
    node.covered = hi - lo;
  } else {
    int64_t covered = 0;
    if (node.left != kInvalidCoverageNode) {
      covered += block->coverage_nodes[node.left].covered;
    }
    if (node.right != kInvalidCoverageNode) {
      covered += block->coverage_nodes[node.right].covered;
    }
    node.covered = covered;
  }
  return node_idx;
}

void VulkanMemoryTracker::UpdateBlockCoverage(BlockState* block,
                                              int64_t offset,
                                              int64_t size,
                                              int32_t delta) {
  if (delta == 0 || size <= 0 || block->size <= 0 || offset < 0 ||
      offset >= block->size) {
    return;
  }
  const int64_t start = offset;
  const int64_t end = offset + std::min(size, block->size - offset);
  block->coverage_root = UpdateCoverageNode(block, block->coverage_root, 0,
                                            block->size, start, end, delta);
}

void VulkanMemoryTracker::AdjustBlockBindingCoverage(BlockState* block,
                                                     bool has_offset,
                                                     int64_t offset,
                                                     int64_t size,
                                                     int32_t delta) {
  if (has_offset) {
    UpdateBlockCoverage(block, offset, size, delta);
    return;
  }
  if (size <= 0) {
    return;
  }
  const uint64_t u_size = static_cast<uint64_t>(size);
  if (delta > 0) {
    block->unpositioned_bytes.Add(u_size);
  } else if (delta < 0) {
    block->unpositioned_bytes.SubClamped(u_size);
  }
}

void VulkanMemoryTracker::AttachBinding(ProcessState* proc,
                                        const BindingKey& key,
                                        BindingState state) {
  if (state.device_memory != 0) {
    const BlockKey block_key{key.device, state.device_memory};
    auto& bvec = proc->block_bindings[block_key];
    state.block_index = bvec.size();
    bvec.push_back(key);
    if (BlockState* block = proc->blocks.Find(block_key)) {
      AdjustBlockBindingCoverage(block, state.has_offset, state.offset,
                                 state.size, +1);
    }
  }
  const ResourceKey rkey{key.device, key.source, key.object_handle};
  auto& rvec = proc->resource_bindings[rkey];
  state.resource_index = rvec.size();
  rvec.push_back(key);
  proc->bindings[key] = state;
}

void VulkanMemoryTracker::DetachFromResourceBindings(ProcessState* proc,
                                                     const ResourceKey& rkey,
                                                     size_t resource_index) {
  std::vector<BindingKey>* rvec = proc->resource_bindings.Find(rkey);
  if (rvec == nullptr) {
    return;
  }
  SwapAndPopAt(rvec, resource_index,
               [proc](const BindingKey& moved, size_t new_idx) {
                 proc->bindings[moved].resource_index = new_idx;
               });
  if (rvec->empty()) {
    proc->resource_bindings.Erase(rkey);
  }
}

void VulkanMemoryTracker::DetachBinding(ProcessState* proc,
                                        const BindingKey& key) {
  BindingState* binding = proc->bindings.Find(key);
  if (binding == nullptr) {
    return;
  }
  const BindingState state = *binding;
  if (state.device_memory != 0) {
    const BlockKey block_key{key.device, state.device_memory};
    if (BlockState* block = proc->blocks.Find(block_key)) {
      AdjustBlockBindingCoverage(block, state.has_offset, state.offset,
                                 state.size, -1);
    }
    if (std::vector<BindingKey>* bvec = proc->block_bindings.Find(block_key)) {
      SwapAndPopAt(bvec, state.block_index,
                   [proc](const BindingKey& moved, size_t new_idx) {
                     proc->bindings[moved].block_index = new_idx;
                   });
      if (bvec->empty()) {
        proc->block_bindings.Erase(block_key);
      }
    }
  }
  const ResourceKey rkey{key.device, key.source, key.object_handle};
  DetachFromResourceBindings(proc, rkey, state.resource_index);
  proc->bindings.Erase(key);
}

// Bindings still attached to a freed block no longer hold memory. Drops them so
// that they leave both app-usage and device-memory-bind totals and are not
// matched against a later block that reuses the same handle.
void VulkanMemoryTracker::ReleaseBlockBindings(ProcessState* proc,
                                               const BlockKey& block_key,
                                               DirtyCounters* dirty) {
  if (std::vector<BindingKey>* bvec = proc->block_bindings.Find(block_key)) {
    for (const BindingKey& key : *bvec) {
      BindingState* binding = proc->bindings.Find(key);
      if (binding == nullptr) {
        continue;
      }
      const BindingState state = *binding;
      RecordBindDelta(proc, dirty, state.cluster, state.memory_type,
                      -state.size);
      const ResourceKey rkey{key.device, key.source, key.object_handle};
      DetachFromResourceBindings(proc, rkey, state.resource_index);
      proc->bindings.Erase(key);
    }
    proc->block_bindings.Erase(block_key);
  }

  if (std::vector<HandlelessBindingState>* hvec =
          proc->block_handleless_bindings.Find(block_key)) {
    for (const HandlelessBindingState& entry : *hvec) {
      RecordBindDelta(proc, dirty, entry.cluster, entry.memory_type,
                      -entry.size);
    }
    proc->block_handleless_bindings.Erase(block_key);
  }

  if (BlockState* block = proc->blocks.Find(block_key)) {
    block->coverage_nodes.clear();
    block->coverage_root = kInvalidCoverageNode;
    block->coverage_free_head = kInvalidCoverageNode;
    block->unpositioned_bytes = Uint128{};
  }
}

void VulkanMemoryTracker::RecomputeBlockUnbound(ProcessState* proc,
                                                const BlockKey& block_key,
                                                DirtyCounters* dirty) const {
  BlockState* block = proc->blocks.Find(block_key);
  if (block == nullptr) {
    return;
  }
  int64_t new_unbound = 0;
  if (block->size > 0) {
    const int64_t covered_bytes =
        block->coverage_root != kInvalidCoverageNode
            ? block->coverage_nodes[block->coverage_root].covered
            : 0;
    int64_t remaining = block->size - covered_bytes;
    if (remaining > 0 && block->unpositioned_bytes.hi == 0 &&
        block->unpositioned_bytes.lo < static_cast<uint64_t>(remaining)) {
      new_unbound =
          remaining - static_cast<int64_t>(block->unpositioned_bytes.lo);
    }
  }
  int64_t delta = new_unbound - block->unbound_bytes;
  if (delta != 0) {
    block->unbound_bytes = new_unbound;
    RecordTotalDelta(&proc->app_usage_totals, &dirty->app_usage,
                     ClusterStringId(Cluster::kUnboundMemory), delta);
  }
}

StringId VulkanMemoryTracker::RetireBindingKeys(
    ProcessState* proc,
    const std::vector<BindingKey>& keys,
    DirtyCounters* dirty) const {
  StringId retired_cluster = kNullStringId;
  base::SmallVector<BlockKey, 4> affected_blocks;
  for (const BindingKey& key : keys) {
    BindingState* binding = proc->bindings.Find(key);
    if (binding == nullptr) {
      continue;
    }
    const BindingState state = *binding;
    if (retired_cluster.is_null()) {
      retired_cluster = state.cluster;
    }
    RecordBindDelta(proc, dirty, state.cluster, state.memory_type, -state.size);
    if (state.device_memory != 0) {
      const BlockKey bkey{key.device, state.device_memory};
      if (std::find(affected_blocks.begin(), affected_blocks.end(), bkey) ==
          affected_blocks.end()) {
        affected_blocks.emplace_back(bkey);
      }
    }
    DetachBinding(proc, key);
  }
  for (const BlockKey& bkey : affected_blocks) {
    RecomputeBlockUnbound(proc, bkey, dirty);
  }
  return retired_cluster;
}

StringId VulkanMemoryTracker::RetireHandlelessBinding(
    ProcessState* proc,
    const BlockKey& block_key,
    const VulkanMemoryEvent::Decoder& event,
    std::optional<int64_t> offset,
    std::optional<int64_t> valid_size,
    StringId explicit_cluster,
    DirtyCounters* dirty) const {
  const bool require_size = event.has_memory_size() && event.memory_size() != 0;
  if (require_size && !valid_size.has_value()) {
    return kNullStringId;
  }
  std::vector<HandlelessBindingState>* vec_ptr =
      proc->block_handleless_bindings.Find(block_key);
  if (vec_ptr == nullptr) {
    return kNullStringId;
  }
  auto& vec = *vec_ptr;
  const auto source = static_cast<int32_t>(event.source());
  const uint32_t memory_type = static_cast<uint32_t>(event.memory_type());
  const bool match_cluster = !explicit_cluster.is_null();
  const bool match_mem_type = event.has_memory_type();
  const int target_score = (match_cluster ? 4 : 0) + (match_mem_type ? 2 : 0) +
                           (!offset.has_value() ? 1 : 0);

  std::optional<size_t> best_idx;
  int best_score = -1;
  for (size_t i = vec.size(); i > 0; --i) {
    const HandlelessBindingState& entry = vec[i - 1];
    if (entry.source != source ||
        (offset.has_value() &&
         (!entry.has_offset || entry.offset != *offset)) ||
        (require_size && entry.size != *valid_size) ||
        (match_cluster && entry.has_explicit_cluster &&
         entry.cluster != explicit_cluster) ||
        (match_mem_type && entry.has_memory_type &&
         entry.memory_type != memory_type)) {
      continue;
    }
    int score = 0;
    if (match_cluster && entry.has_explicit_cluster &&
        entry.cluster == explicit_cluster) {
      score += 4;
    }
    if (match_mem_type && entry.has_memory_type &&
        entry.memory_type == memory_type) {
      score += 2;
    }
    if (!offset.has_value() && !entry.has_offset) {
      score += 1;
    }
    if (score > best_score) {
      best_score = score;
      best_idx = i - 1;
      if (score == target_score) {
        break;
      }
    }
  }
  if (!best_idx.has_value()) {
    return kNullStringId;
  }

  const HandlelessBindingState entry = vec[*best_idx];
  RecordBindDelta(proc, dirty, entry.cluster, entry.memory_type, -entry.size);
  if (BlockState* block = proc->blocks.Find(block_key)) {
    AdjustBlockBindingCoverage(block, entry.has_offset, entry.offset,
                               entry.size, -1);
    RecomputeBlockUnbound(proc, block_key, dirty);
  }
  vec.erase(vec.begin() + static_cast<std::ptrdiff_t>(*best_idx));
  if (vec.empty()) {
    proc->block_handleless_bindings.Erase(block_key);
  }
  return entry.cluster;
}

StringId VulkanMemoryTracker::ProcessDeviceMemoryEvent(
    ProcessState* proc,
    const VulkanMemoryEvent::Decoder& event,
    DirtyCounters* dirty) const {
  const StringId unbound_id = ClusterStringId(Cluster::kUnboundMemory);
  const auto op = static_cast<VulkanMemoryEvent::Operation>(event.operation());
  const bool is_lifecycle =
      op == VulkanMemoryEvent::OP_CREATE || op == VulkanMemoryEvent::OP_DESTROY;
  const StringId lifecycle_cluster = is_lifecycle ? unbound_id : kNullStringId;
  const uint64_t device = event.has_device() ? event.device() : 0;
  const int64_t device_memory =
      event.has_device_memory() ? static_cast<int64_t>(event.device_memory())
                                : 0;
  const std::optional<int64_t> valid_size = ReadValidEventSize(event);
  const uint32_t memory_type = static_cast<uint32_t>(event.memory_type());

  if (device_memory == 0) {
    if (!valid_size.has_value()) {
      return lifecycle_cluster;
    }
    const int64_t size = *valid_size;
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
    return lifecycle_cluster;
  }

  const BlockKey block_key{device, device_memory};
  if (op == VulkanMemoryEvent::OP_CREATE) {
    if (!valid_size.has_value()) {
      return lifecycle_cluster;
    }
    const int64_t size = *valid_size;
    auto [block, inserted] = proc->blocks.Insert(block_key, BlockState{});
    if (!inserted) {
      RecordTotalDelta(&proc->app_usage_totals, &dirty->app_usage, unbound_id,
                       -block->unbound_bytes);
      block->unbound_bytes = 0;
      RecordTotalDelta(&proc->device_memory_alloc_counters,
                       &dirty->device_allocs, block->memory_type, -block->size);
    }
    // Clear stale or mid-trace orphan bindings before computing unbound bytes
    // for the new allocation.
    ReleaseBlockBindings(proc, block_key, dirty);
    block->mem_flags =
        event.has_memory_property_flags() ? event.memory_property_flags() : 0;
    block->memory_type = memory_type;
    block->size = size;
    RecordTotalDelta(&proc->device_memory_alloc_counters, &dirty->device_allocs,
                     memory_type, size);
    RecomputeBlockUnbound(proc, block_key, dirty);
  } else if (op == VulkanMemoryEvent::OP_DESTROY) {
    if (BlockState* block = proc->blocks.Find(block_key)) {
      RecordTotalDelta(&proc->device_memory_alloc_counters,
                       &dirty->device_allocs, block->memory_type, -block->size);
      RecordTotalDelta(&proc->app_usage_totals, &dirty->app_usage, unbound_id,
                       -block->unbound_bytes);
      proc->blocks.Erase(block_key);
    }
    ReleaseBlockBindings(proc, block_key, dirty);
  }
  return lifecycle_cluster;
}

bool VulkanMemoryTracker::RetireDriverAlloc(ProcessState* proc,
                                            DirtyCounters* dirty,
                                            const DriverAllocKey& key,
                                            StringId* out_cluster) const {
  DriverAllocKey effective_key = key;
  DriverAllocState* alloc = proc->driver_allocs.Find(effective_key);
  if (alloc == nullptr) {
    DriverAllocKey* alias_target = proc->driver_alloc_aliases.Find(key);
    if (alias_target == nullptr) {
      return false;
    }
    effective_key = *alias_target;
    proc->driver_alloc_aliases.Erase(key);
    alloc = proc->driver_allocs.Find(effective_key);
    if (alloc == nullptr) {
      return false;
    }
  }
  const DriverAllocState state = *alloc;
  if (out_cluster != nullptr) {
    *out_cluster = state.cluster;
  }
  RecordDriverDelta(proc, dirty, state.cluster, state.allocation_scope,
                    -state.size);
  if (state.has_secondary_key) {
    if (DriverAllocKey* sec =
            proc->driver_alloc_aliases.Find(state.secondary_key);
        sec != nullptr && *sec == effective_key) {
      proc->driver_alloc_aliases.Erase(state.secondary_key);
    }
  }
  proc->driver_allocs.Erase(effective_key);
  return true;
}

StringId VulkanMemoryTracker::ProcessHandlelessResourceEvent(
    ProcessState* proc,
    const VulkanMemoryEvent::Decoder& event,
    std::optional<int64_t> offset,
    std::optional<int64_t> valid_size,
    uint32_t mem_flags,
    StringId explicit_cluster,
    DirtyCounters* dirty) const {
  const auto source = static_cast<VulkanMemoryEvent::Source>(event.source());
  const auto op = static_cast<VulkanMemoryEvent::Operation>(event.operation());
  const uint64_t device = event.has_device() ? event.device() : 0;
  const int64_t device_memory =
      event.has_device_memory() ? static_cast<int64_t>(event.device_memory())
                                : 0;
  const uint32_t memory_type = static_cast<uint32_t>(event.memory_type());
  const StringId fallback_cluster =
      !explicit_cluster.is_null()
          ? explicit_cluster
          : ClusterStringId((source == VulkanMemoryEvent::SOURCE_BUFFER)
                                ? ClassifyBufferCluster(0, mem_flags)
                                : ClassifyImageCluster(0, mem_flags));

  if (op == VulkanMemoryEvent::OP_BIND) {
    if (!valid_size.has_value() || *valid_size <= 0) {
      return fallback_cluster;
    }
    const int64_t size = *valid_size;
    RecordBindDelta(proc, dirty, fallback_cluster, memory_type, size);
    if (device_memory == 0) {
      return fallback_cluster;
    }
    const BlockKey block_key{device, device_memory};
    proc->block_handleless_bindings[block_key].push_back(HandlelessBindingState{
        static_cast<int32_t>(source), offset.value_or(0), offset.has_value(),
        size, memory_type, event.has_memory_type(), fallback_cluster,
        !explicit_cluster.is_null()});
    BlockState* block = proc->blocks.Find(block_key);
    if (block == nullptr) {
      return fallback_cluster;
    }
    AdjustBlockBindingCoverage(block, offset.has_value(), offset.value_or(0),
                               size, +1);
    RecomputeBlockUnbound(proc, block_key, dirty);
    return fallback_cluster;
  }

  if (op == VulkanMemoryEvent::OP_DESTROY_BOUND) {
    if (device_memory != 0) {
      StringId retired_cluster =
          RetireHandlelessBinding(proc, BlockKey{device, device_memory}, event,
                                  offset, valid_size, explicit_cluster, dirty);
      if (!retired_cluster.is_null()) {
        return retired_cluster;
      }
    } else if (valid_size.has_value()) {
      RecordBindDelta(proc, dirty, fallback_cluster, memory_type, -*valid_size);
    }
    return fallback_cluster;
  }

  if (op == VulkanMemoryEvent::OP_CREATE ||
      op == VulkanMemoryEvent::OP_DESTROY) {
    return fallback_cluster;
  }
  return explicit_cluster;
}

StringId VulkanMemoryTracker::ProcessResourceEvent(
    ProcessState* proc,
    const VulkanMemoryEvent::Decoder& event,
    std::optional<int64_t> offset,
    StringId annotation_cluster,
    DirtyCounters* dirty) const {
  const auto source = static_cast<VulkanMemoryEvent::Source>(event.source());
  const auto op = static_cast<VulkanMemoryEvent::Operation>(event.operation());
  const uint64_t device = event.has_device() ? event.device() : 0;
  const int64_t device_memory =
      event.has_device_memory() ? static_cast<int64_t>(event.device_memory())
                                : 0;
  const int64_t object_handle =
      event.has_object_handle() ? static_cast<int64_t>(event.object_handle())
                                : 0;
  const std::optional<int64_t> valid_size = ReadValidEventSize(event);
  const uint32_t memory_type = static_cast<uint32_t>(event.memory_type());
  const ResourceKey rkey{device, static_cast<int32_t>(source), object_handle};

  uint32_t mem_flags = 0;
  if (device_memory != 0) {
    if (const BlockState* block =
            proc->blocks.Find(BlockKey{device, device_memory})) {
      mem_flags = block->mem_flags;
    }
  }

  auto classify_with_flags = [&](uint64_t usage_flags) {
    return ClusterStringId((source == VulkanMemoryEvent::SOURCE_BUFFER)
                               ? ClassifyBufferCluster(usage_flags, mem_flags)
                               : ClassifyImageCluster(usage_flags, mem_flags));
  };

  const bool uses_cached_flags = op == VulkanMemoryEvent::OP_BIND ||
                                 op == VulkanMemoryEvent::OP_DESTROY_BOUND ||
                                 op == VulkanMemoryEvent::OP_DESTROY;
  uint64_t effective_usage_flags = event.usage_flags();
  if (effective_usage_flags == 0 && object_handle != 0 && uses_cached_flags) {
    if (const uint64_t* cached_flags = proc->resource_usage_flags.Find(rkey)) {
      effective_usage_flags = *cached_flags;
    }
  }

  StringId cluster = kNullStringId;
  if (effective_usage_flags != 0) {
    cluster = classify_with_flags(effective_usage_flags);
  } else if (!annotation_cluster.is_null() &&
             annotation_cluster != ClusterStringId(Cluster::kUnboundMemory)) {
    cluster = annotation_cluster;
  }
  const StringId explicit_cluster = cluster;

  if (object_handle == 0) {
    return ProcessHandlelessResourceEvent(proc, event, offset, valid_size,
                                          mem_flags, explicit_cluster, dirty);
  }

  if (op == VulkanMemoryEvent::OP_CREATE) {
    if (event.usage_flags() != 0) {
      proc->resource_usage_flags[rkey] = event.usage_flags();
    } else {
      proc->resource_usage_flags.Erase(rkey);
    }
    if (const std::vector<BindingKey>* stale =
            proc->resource_bindings.Find(rkey)) {
      std::vector<BindingKey> stale_keys = *stale;
      RetireBindingKeys(proc, stale_keys, dirty);
    }
    if (cluster.is_null()) {
      cluster = classify_with_flags(0);
    }
    return cluster;
  }

  if (op == VulkanMemoryEvent::OP_DESTROY) {
    proc->resource_usage_flags.Erase(rkey);
    if (cluster.is_null()) {
      cluster = classify_with_flags(0);
    }
    return cluster;
  }

  if (op == VulkanMemoryEvent::OP_BIND) {
    if (cluster.is_null()) {
      cluster = classify_with_flags(0);
    }
    if (!valid_size.has_value()) {
      return cluster;
    }
    const int64_t size = *valid_size;
    const BindingKey bkey{
        device,        static_cast<int32_t>(source), object_handle,
        device_memory, offset.value_or(0),           offset.has_value()};
    if (proc->bindings.Find(bkey) != nullptr) {
      RetireBindingKeys(proc, {bkey}, dirty);
    }
    if (size > 0) {
      AttachBinding(
          proc, bkey,
          BindingState{device_memory, offset.value_or(0), offset.has_value(),
                       size, memory_type, cluster, 0, 0});
      RecordBindDelta(proc, dirty, cluster, memory_type, size);
      if (device_memory != 0) {
        RecomputeBlockUnbound(proc, BlockKey{device, device_memory}, dirty);
      }
    }
  } else if (op == VulkanMemoryEvent::OP_DESTROY_BOUND) {
    std::vector<BindingKey> to_retire;
    if (device_memory != 0 && offset.has_value()) {
      const BindingKey exact{device,
                             static_cast<int32_t>(source),
                             object_handle,
                             device_memory,
                             *offset,
                             /*has_offset=*/true};
      if (proc->bindings.Find(exact) != nullptr) {
        to_retire.push_back(exact);
      }
    } else if (const std::vector<BindingKey>* candidates =
                   proc->resource_bindings.Find(rkey)) {
      for (const BindingKey& candidate : *candidates) {
        if ((device_memory == 0 || candidate.device_memory == device_memory) &&
            (!offset.has_value() ||
             (candidate.has_offset && candidate.offset == *offset))) {
          to_retire.push_back(candidate);
        }
      }
    }
    StringId retired_cluster = RetireBindingKeys(proc, to_retire, dirty);
    if (proc->resource_bindings.Find(rkey) == nullptr) {
      proc->resource_usage_flags.Erase(rkey);
    }
    if (!retired_cluster.is_null()) {
      // Label the row with the cluster whose total is decremented.
      cluster = retired_cluster;
    } else if (cluster.is_null()) {
      cluster = classify_with_flags(0);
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
  const uint64_t device = event.has_device() ? event.device() : 0;

  const bool has_addr =
      event.has_memory_address() && event.memory_address() != 0;
  const bool has_dm = event.has_device_memory() && event.device_memory() != 0;
  const DriverAllocKey addr_key{
      DriverAllocKey::Kind::kMemoryAddress, 0,
      has_addr ? static_cast<int64_t>(event.memory_address()) : 0};
  const DriverAllocKey dm_key{
      DriverAllocKey::Kind::kDeviceMemory, device,
      has_dm ? static_cast<int64_t>(event.device_memory()) : 0};
  const bool has_alloc_key = has_addr || has_dm;
  const DriverAllocKey primary_key = has_addr ? addr_key : dm_key;

  const std::optional<int64_t> valid_size = ReadValidEventSize(event);
  const auto allocation_scope = static_cast<uint32_t>(event.allocation_scope());

  StringId cluster = kNullStringId;
  if (event.usage_flags() != 0) {
    if (driver_object_type == kVkObjectTypeBuffer) {
      cluster = ClusterStringId(ClassifyBufferCluster(event.usage_flags(), 0));
    } else if (driver_object_type == kVkObjectTypeImage) {
      cluster = ClusterStringId(ClassifyImageCluster(event.usage_flags(), 0));
    }
  }
  if (cluster.is_null() && !annotation_cluster.is_null()) {
    cluster = annotation_cluster;
  }

  if (!has_alloc_key) {
    if (op == VulkanMemoryEvent::OP_CREATE ||
        op == VulkanMemoryEvent::OP_DESTROY) {
      if (cluster.is_null()) {
        cluster = driver_id;
      }
      if (valid_size.has_value()) {
        const int64_t signed_delta =
            op == VulkanMemoryEvent::OP_CREATE ? *valid_size : -*valid_size;
        RecordDriverDelta(proc, dirty, cluster, allocation_scope, signed_delta);
      }
    }
    return cluster;
  }

  if (op == VulkanMemoryEvent::OP_CREATE) {
    if (cluster.is_null()) {
      cluster = driver_id;
    }
    if (!valid_size.has_value()) {
      return cluster;
    }
    const int64_t size = *valid_size;
    RetireDriverAlloc(proc, dirty, primary_key, nullptr);
    if (has_addr && has_dm) {
      RetireDriverAlloc(proc, dirty, dm_key, nullptr);
    }
    if (size > 0) {
      const bool has_secondary = has_addr && has_dm;
      proc->driver_allocs[primary_key] = DriverAllocState{
          size, allocation_scope, cluster, dm_key, has_secondary};
      if (has_secondary) {
        proc->driver_alloc_aliases[dm_key] = primary_key;
      }
      RecordDriverDelta(proc, dirty, cluster, allocation_scope, size);
    }
  } else if (op == VulkanMemoryEvent::OP_DESTROY) {
    // Label the row with the cluster whose total is decremented.
    const bool retired =
        (has_addr && RetireDriverAlloc(proc, dirty, addr_key, &cluster)) ||
        (has_dm && RetireDriverAlloc(proc, dirty, dm_key, &cluster));
    if (!retired && cluster.is_null()) {
      cluster = driver_id;
    }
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
  bool has_annotation_offset = false;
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
          has_annotation_offset = true;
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
        if (key_id == cluster_key_id_ && !string_id.is_null() &&
            !context_->storage->GetString(string_id).empty()) {
          annotation_cluster = string_id;
        }
        inserter.AddArg(key_id, Variadic::String(string_id));
      }
    }
  }

  std::optional<int64_t> effective_offset;
  if (vulkan_memory_event.has_offset()) {
    effective_offset = static_cast<int64_t>(vulkan_memory_event.offset());
  } else if (has_annotation_offset) {
    effective_offset = annotation_offset;
  }

  ProcessState& proc = process_states_[upid];
  const int32_t source = vulkan_memory_event.source();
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
    default:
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
