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

#ifndef SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_VULKAN_MEMORY_TRACKER_H_
#define SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_VULKAN_MEMORY_TRACKER_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "perfetto/ext/base/small_vector.h"
#include "perfetto/protozero/field.h"
#include "protos/perfetto/trace/gpu/vulkan_memory_event.pbzero.h"
#include "src/trace_processor/storage/trace_storage.h"

namespace perfetto::trace_processor {

class PacketSequenceStateGeneration;
class TraceProcessorContext;

class VulkanMemoryTracker {
 public:
  explicit VulkanMemoryTracker(TraceProcessorContext* context);

  // Parses a VulkanMemoryEvent packet into `vulkan_memory_allocations`, records
  // annotations, classifies usage clusters, and pushes both legacy and
  // per-cluster Vulkan memory counter tracks.
  void ParseVulkanMemoryEvent(PacketSequenceStateGeneration* sequence_state,
                              protozero::ConstBytes blob);

 private:
  using VulkanMemoryEvent = protos::pbzero::VulkanMemoryEvent;

  enum class Cluster : size_t {
    kUnboundMemory = 0,
    kDriver,
    kStagingTransfer,
    kRayTracing,
    kIndirectGpuDriven,
    kComputeStorage,
    kUniformConstants,
    kGeometryMesh,
    kTransformFeedback,
    kGeneralBuffer,
    kTransientMemoryless,
    kStorageComputeImage,
    kDepthStencilTarget,
    kColorRenderTarget,
    kStaticTexture,
    kGeneralImage,
    kCount,
  };

  struct BindingKey {
    int32_t source;
    int64_t object_handle;

    bool operator==(const BindingKey& other) const {
      return source == other.source && object_handle == other.object_handle;
    }
  };

  struct BindingKeyHasher {
    size_t operator()(const BindingKey& k) const {
      return std::hash<int32_t>()(k.source) ^
             (std::hash<int64_t>()(k.object_handle) * 0x9e3779b97f4a7c15ULL);
    }
  };

  struct BlockState {
    int64_t size = 0;
    uint32_t mem_flags = 0;
    uint32_t memory_type = 0;
    int64_t unbound_bytes = 0;
  };

  struct BindingState {
    int64_t device_memory = 0;
    int64_t offset = 0;
    int64_t size = 0;
    uint32_t memory_type = 0;
    StringId cluster = kNullStringId;
  };

  struct DriverAllocState {
    int64_t size = 0;
    uint32_t allocation_scope = 0;
    StringId cluster = kNullStringId;
  };

  struct ProcessState {
    std::unordered_map<int64_t, BlockState> blocks;
    std::unordered_map<BindingKey, BindingState, BindingKeyHasher> bindings;
    std::unordered_map<int64_t, std::vector<BindingKey>> block_bindings;
    std::unordered_map<int64_t, DriverAllocState> driver_allocs;
    std::unordered_map<StringId, int64_t> app_usage_totals;
    std::unordered_map<StringId, int64_t> driver_usage_totals;
    std::unordered_map<StringId, int64_t> driver_scope_counters;
    std::unordered_map<uint32_t, int64_t> device_memory_alloc_counters;
    std::unordered_map<uint32_t, int64_t> device_memory_bind_counters;
  };

  template <typename Key>
  using DirtySeries = base::SmallVector<std::pair<Key, int64_t>, 4>;

  struct DirtyCounters {
    DirtySeries<StringId> app_usage;
    DirtySeries<StringId> driver_usage;
    DirtySeries<uint32_t> device_allocs;
    DirtySeries<uint32_t> device_binds;
    DirtySeries<StringId> driver_scopes;
  };

  template <int32_t FieldId>
  StringId GetInternedString(PacketSequenceStateGeneration* state,
                             uint64_t iid);

  StringId FindSourceString(VulkanMemoryEvent::Source) const;
  StringId FindOperationString(VulkanMemoryEvent::Operation) const;
  StringId FindAllocationScopeString(VulkanMemoryEvent::AllocationScope) const;
  StringId ScopeSeries(uint32_t scope) const {
    return (scope != VulkanMemoryEvent::SCOPE_UNSPECIFIED &&
            scope < scope_strs_id_.size())
               ? scope_strs_id_[scope]
               : kNullStringId;
  }
  StringId ClusterStringId(Cluster cluster) const {
    return cluster_strs_id_[static_cast<size_t>(cluster)];
  }

  static Cluster ClassifyBufferCluster(uint64_t usage_flags,
                                       uint32_t mem_flags);
  static Cluster ClassifyImageCluster(uint64_t usage_flags, uint32_t mem_flags);
  static void AttachBinding(ProcessState* proc,
                            const BindingKey& key,
                            const BindingState& state);
  static void DetachBinding(ProcessState* proc, const BindingKey& key);
  static void ReleaseBlockBindings(ProcessState* proc,
                                   int64_t device_memory,
                                   DirtyCounters* dirty);
  static int64_t CoveredBytes(const ProcessState& proc,
                              int64_t device_memory,
                              int64_t block_size);
  void RecomputeBlockUnbound(ProcessState* proc,
                             int64_t device_memory,
                             DirtyCounters* dirty) const;
  StringId ProcessDeviceMemoryEvent(ProcessState* proc,
                                    const VulkanMemoryEvent::Decoder& event,
                                    DirtyCounters* dirty) const;
  StringId ProcessResourceEvent(ProcessState* proc,
                                const VulkanMemoryEvent::Decoder& event,
                                int64_t offset,
                                StringId annotation_cluster,
                                DirtyCounters* dirty) const;
  StringId ProcessDriverEvent(ProcessState* proc,
                              const VulkanMemoryEvent::Decoder& event,
                              int64_t driver_object_type,
                              StringId annotation_cluster,
                              DirtyCounters* dirty) const;

  TraceProcessorContext* const context_;

  std::vector<StringId> source_strs_id_;
  std::vector<StringId> operation_strs_id_;
  std::vector<StringId> scope_strs_id_;
  std::array<StringId, static_cast<size_t>(Cluster::kCount)> cluster_strs_id_;

  const StringId offset_key_id_;
  const StringId object_type_key_id_;
  const StringId cluster_key_id_;

  std::unordered_map<UniquePid, ProcessState> process_states_;
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_VULKAN_MEMORY_TRACKER_H_
