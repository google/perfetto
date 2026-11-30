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
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

#include "perfetto/ext/base/murmur_hash.h"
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

  struct BlockKey {
    uint64_t device = 0;
    int64_t device_memory = 0;

    bool operator==(const BlockKey& other) const {
      return device == other.device && device_memory == other.device_memory;
    }
  };

  struct BlockKeyHasher {
    size_t operator()(const BlockKey& k) const {
      return static_cast<size_t>(
          base::MurmurHashCombine(k.device, k.device_memory));
    }
  };

  struct ResourceKey {
    uint64_t device = 0;
    int32_t source = 0;
    int64_t object_handle = 0;

    bool operator==(const ResourceKey& other) const {
      return device == other.device && source == other.source &&
             object_handle == other.object_handle;
    }
  };

  struct ResourceKeyHasher {
    size_t operator()(const ResourceKey& k) const {
      return static_cast<size_t>(
          base::MurmurHashCombine(k.device, k.source, k.object_handle));
    }
  };

  struct BindingKey {
    uint64_t device = 0;
    int32_t source = 0;
    int64_t object_handle = 0;
    int64_t device_memory = 0;
    int64_t offset = 0;
    bool has_offset = false;

    bool operator==(const BindingKey& other) const {
      return device == other.device && source == other.source &&
             object_handle == other.object_handle &&
             device_memory == other.device_memory && offset == other.offset &&
             has_offset == other.has_offset;
    }
  };

  struct BindingKeyHasher {
    size_t operator()(const BindingKey& k) const {
      return static_cast<size_t>(base::MurmurHashCombine(
          k.device, k.source, k.object_handle, k.device_memory, k.offset,
          static_cast<uint8_t>(k.has_offset)));
    }
  };

  struct DriverAllocKey {
    enum class Kind : uint8_t {
      kDeviceMemory = 0,
      kMemoryAddress = 1,
    };

    Kind kind = Kind::kDeviceMemory;
    uint64_t device = 0;
    int64_t id = 0;

    bool operator==(const DriverAllocKey& other) const {
      return kind == other.kind && device == other.device && id == other.id;
    }
  };

  struct DriverAllocKeyHasher {
    size_t operator()(const DriverAllocKey& k) const {
      return static_cast<size_t>(
          base::MurmurHashCombine(k.kind, k.device, k.id));
    }
  };

  struct BlockState {
    int64_t size = 0;
    uint32_t mem_flags = 0;
    uint32_t memory_type = 0;
    int64_t unbound_bytes = 0;
    int64_t covered_bytes = 0;
    uint64_t unpositioned_bytes = 0;
    // Piecewise-constant coverage depth over [pos, next_pos) within [0, size).
    std::map<int64_t, int32_t> coverage_depth;
  };

  struct BindingState {
    int64_t device_memory = 0;
    int64_t offset = 0;
    bool has_offset = false;
    int64_t size = 0;
    uint32_t memory_type = 0;
    StringId cluster = kNullStringId;
    size_t block_index = 0;
    size_t resource_index = 0;
  };

  struct HandlelessBindingState {
    int32_t source = 0;
    int64_t offset = 0;
    bool has_offset = false;
    int64_t size = 0;
    uint32_t memory_type = 0;
    bool has_memory_type = false;
    StringId cluster = kNullStringId;
    bool has_explicit_cluster = false;
  };

  struct DriverAllocState {
    int64_t size = 0;
    uint32_t allocation_scope = 0;
    StringId cluster = kNullStringId;
    DriverAllocKey secondary_key{};
    bool has_secondary_key = false;
  };

  struct ProcessState {
    std::unordered_map<BlockKey, BlockState, BlockKeyHasher> blocks;
    std::unordered_map<BindingKey, BindingState, BindingKeyHasher> bindings;
    std::unordered_map<BlockKey, std::vector<BindingKey>, BlockKeyHasher>
        block_bindings;
    std::unordered_map<BlockKey,
                       std::vector<HandlelessBindingState>,
                       BlockKeyHasher>
        block_handleless_bindings;
    std::unordered_map<ResourceKey, std::vector<BindingKey>, ResourceKeyHasher>
        resource_bindings;
    std::unordered_map<ResourceKey, uint64_t, ResourceKeyHasher>
        resource_usage_flags;
    std::unordered_map<DriverAllocKey, DriverAllocState, DriverAllocKeyHasher>
        driver_allocs;
    std::unordered_map<DriverAllocKey, DriverAllocKey, DriverAllocKeyHasher>
        driver_alloc_aliases;
    std::unordered_map<StringId, uint64_t> app_usage_totals;
    std::unordered_map<StringId, uint64_t> driver_usage_totals;
    std::unordered_map<StringId, uint64_t> driver_scope_counters;
    std::unordered_map<uint32_t, uint64_t> device_memory_alloc_counters;
    std::unordered_map<uint32_t, uint64_t> device_memory_bind_counters;
  };

  template <typename Key>
  using DirtySeries = base::SmallVector<std::pair<Key, uint64_t>, 4>;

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
  static void RecordBindDelta(ProcessState* proc,
                              DirtyCounters* dirty,
                              StringId cluster,
                              uint32_t memory_type,
                              int64_t delta);
  void RecordDriverDelta(ProcessState* proc,
                         DirtyCounters* dirty,
                         StringId cluster,
                         uint32_t allocation_scope,
                         int64_t delta) const;
  static void UpdateBlockCoverage(BlockState* block,
                                  int64_t offset,
                                  int64_t size,
                                  int32_t delta);
  static void AdjustBlockBindingCoverage(BlockState* block,
                                         bool has_offset,
                                         int64_t offset,
                                         int64_t size,
                                         int32_t delta);
  static void AttachBinding(ProcessState* proc,
                            const BindingKey& key,
                            BindingState state);
  static void DetachBinding(ProcessState* proc, const BindingKey& key);
  static void ReleaseBlockBindings(ProcessState* proc,
                                   const BlockKey& block_key,
                                   DirtyCounters* dirty);
  void RecomputeBlockUnbound(ProcessState* proc,
                             const BlockKey& block_key,
                             DirtyCounters* dirty) const;
  StringId RetireBindingKeys(ProcessState* proc,
                             const std::vector<BindingKey>& keys,
                             DirtyCounters* dirty) const;
  StringId RetireHandlelessBinding(ProcessState* proc,
                                   const BlockKey& block_key,
                                   const VulkanMemoryEvent::Decoder& event,
                                   int64_t offset,
                                   bool has_offset,
                                   int64_t size,
                                   bool has_valid_size,
                                   StringId explicit_cluster,
                                   DirtyCounters* dirty) const;
  bool RetireDriverAlloc(ProcessState* proc,
                         DirtyCounters* dirty,
                         const DriverAllocKey& key,
                         StringId* out_cluster) const;
  StringId ProcessDeviceMemoryEvent(ProcessState* proc,
                                    const VulkanMemoryEvent::Decoder& event,
                                    DirtyCounters* dirty) const;
  StringId ProcessHandlelessResourceEvent(
      ProcessState* proc,
      const VulkanMemoryEvent::Decoder& event,
      int64_t offset,
      bool has_offset,
      int64_t size,
      bool has_valid_size,
      uint32_t mem_flags,
      StringId explicit_cluster,
      DirtyCounters* dirty) const;
  StringId ProcessResourceEvent(ProcessState* proc,
                                const VulkanMemoryEvent::Decoder& event,
                                int64_t offset,
                                bool has_offset,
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
