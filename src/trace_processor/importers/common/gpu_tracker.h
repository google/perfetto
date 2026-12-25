/*
 * Copyright (C) 2024 The Android Open Source Project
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

#ifndef SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_GPU_TRACKER_H_
#define SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_GPU_TRACKER_H_

#include <cstdint>
#include <deque>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/ext/base/flat_hash_map.h"
#include "src/trace_processor/importers/common/track_compressor.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/metadata_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace perfetto::trace_processor {

class TraceProcessorContext;

class GpuTracker {
 public:
  explicit GpuTracker(TraceProcessorContext*);

  // Ensures the given gpu number exists in the GPU table for this machine,
  // creating a new row if this is the first time this gpu number has been seen.
  tables::GpuTable::Id GetOrCreateGpu(uint32_t gpu);

  // Sets or updates the metadata for the specified GPU in the GpuTable.
  tables::GpuTable::Id SetGpuInfo(uint32_t gpu,
                                  std::string_view name,
                                  std::string_view vendor,
                                  std::string_view model,
                                  std::string_view architecture,
                                  std::string_view uuid,
                                  std::string_view pci_bdf);

  // Interns a slice track for a sequence-independent GPU hardware queue
  // (InternedGpuRenderStageSpecification.hw_queue_id), splitting overlapping
  // slices across TrackCompressor lanes. If an earlier event for the queue had
  // no name or description and a later event supplies one, already-created
  // lane tracks are updated to match.
  TrackId InternGpuHwQueueTrack(uint32_t gpu_id,
                                uint64_t hw_queue_id,
                                int64_t ts,
                                int64_t duration,
                                StringId name = kNullStringId,
                                StringId description = kNullStringId);

  // Registers a GPU render stage slice. Correlates it with any pending
  // event_wait_ids that reference this event_id.
  void AddGpuRenderStageSlice(uint64_t event_id, SliceId slice_id);

  // Returns the most recently registered GPU render stage slice for event_id,
  // or std::nullopt if none has been registered.
  std::optional<SliceId> FindLatestGpuRenderStageSlice(
      uint64_t event_id) const {
    const auto* gpu_slices = event_id_to_gpu_slices_.Find(event_id);
    return gpu_slices ? std::optional<SliceId>(gpu_slices->back())
                      : std::nullopt;
  }

  // Registers a track event slice as a submission point. Correlates it with
  // all GPU render stage slices (past and future) that share the same
  // event_id.
  void AddRenderStageSubmission(uint64_t event_id, SliceId slice_id);

  // Registers a track event slice as waiting on a GPU render stage event
  // to complete. Correlates all GPU render stage slices (past and future)
  // that share the same event_id with this slice.
  void AddRenderStageWait(uint64_t event_id, SliceId slice_id);

  // Registers that a GPU render stage slice waited on another event.
  // Correlates the referenced event_id with this slice.
  void AddEventWait(uint64_t waited_event_id, SliceId slice_id);

  // Records non-TrackEvent activity for GPUs, process-GPU pairs, GPU domains,
  // and GPU hardware queues as events are parsed so matching GpuTrackDescriptor
  // tracks can be materialized at EOF without scanning storage tables.
  void MarkGpuActive(tables::GpuTable::Id ugpu);
  void MarkProcessGpuActive(UniquePid upid, tables::GpuTable::Id ugpu);
  void MarkGpuDomainActive(tables::GpuTable::Id ugpu, uint32_t gpu_domain_id);
  void MarkGpuHwQueueActive(tables::GpuTable::Id ugpu, uint64_t hw_queue_id);
  void MarkGpuLogicalQueueActive(UniquePid upid,
                                 tables::GpuTable::Id ugpu,
                                 uint64_t logical_queue_id);

  bool IsGpuActive(tables::GpuTable::Id ugpu) const;
  bool IsProcessGpuActive(UniquePid upid, tables::GpuTable::Id ugpu) const;
  bool IsGpuDomainActive(tables::GpuTable::Id ugpu,
                         uint32_t gpu_domain_id) const;
  bool IsGpuHwQueueActive(tables::GpuTable::Id ugpu,
                          uint64_t hw_queue_id) const;
  bool IsGpuLogicalQueueActive(UniquePid upid,
                               std::optional<tables::GpuTable::Id> ugpu,
                               uint64_t logical_queue_id) const;

 private:
  struct HwQueueKey {
    tables::GpuTable::Id ugpu;
    uint64_t hw_queue_id;

    bool operator==(const HwQueueKey& other) const {
      return ugpu == other.ugpu && hw_queue_id == other.hw_queue_id;
    }

    template <typename H>
    friend H PerfettoHashValue(H h, const HwQueueKey& k) {
      return H::Combine(std::move(h), k.ugpu, k.hw_queue_id);
    }
  };

  struct HwQueueInfo {
    StringId name = kNullStringId;
    StringId description = kNullStringId;
    std::optional<TrackCompressor::TrackFactory> factory;
    std::vector<TrackId> tracks;
  };

  TraceProcessorContext* const context_;
  const StringId description_id_;

  // Maps gpu number to GpuTable::Id for the current machine.
  base::FlatHashMap<uint32_t, tables::GpuTable::Id> gpu_ids_;

  // Sequence-independent hardware queues owned by core for the current machine.
  std::deque<HwQueueInfo> hw_queues_;
  base::FlatHashMap<HwQueueKey, HwQueueInfo*> hw_queues_by_key_;

  // Maps event_id to GPU render stage slice IDs.
  base::FlatHashMap<uint64_t, std::vector<SliceId>> event_id_to_gpu_slices_;

  // Maps event_id to the track event slice ID.
  base::FlatHashMap<uint64_t, SliceId> event_id_to_track_event_slice_;

  // Maps event_id to the terminating track event slice ID.
  base::FlatHashMap<uint64_t, SliceId> event_id_to_terminating_slice_;

  struct DomainKey {
    tables::GpuTable::Id ugpu;
    uint32_t gpu_domain_id;

    bool operator==(const DomainKey& other) const {
      return ugpu == other.ugpu && gpu_domain_id == other.gpu_domain_id;
    }

    template <typename H>
    friend H PerfettoHashValue(H h, const DomainKey& k) {
      return H::Combine(std::move(h), k.ugpu, k.gpu_domain_id);
    }
  };

  struct ProcessGpuKey {
    UniquePid upid;
    tables::GpuTable::Id ugpu;

    bool operator==(const ProcessGpuKey& other) const {
      return upid == other.upid && ugpu == other.ugpu;
    }

    template <typename H>
    friend H PerfettoHashValue(H h, const ProcessGpuKey& k) {
      return H::Combine(std::move(h), k.upid, k.ugpu);
    }
  };

  struct LogicalQueueKey {
    UniquePid upid;
    std::optional<tables::GpuTable::Id> ugpu;
    uint64_t logical_queue_id;

    bool operator==(const LogicalQueueKey& other) const {
      return upid == other.upid && ugpu == other.ugpu &&
             logical_queue_id == other.logical_queue_id;
    }

    template <typename H>
    friend H PerfettoHashValue(H h, const LogicalQueueKey& k) {
      return H::Combine(std::move(h), k.upid, k.ugpu, k.logical_queue_id);
    }
  };

  // Maps event_id to slice IDs that are waiting on it (via event_wait_ids).
  base::FlatHashMap<uint64_t, std::vector<SliceId>> event_id_to_waiting_slices_;

  std::vector<bool> active_ugpus_;
  base::FlatHashMap<ProcessGpuKey, bool> active_process_ugpus_;
  base::FlatHashMap<DomainKey, bool> active_domains_;
  base::FlatHashMap<HwQueueKey, bool> active_hw_queues_;
  base::FlatHashMap<LogicalQueueKey, bool> active_logical_queues_;
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_GPU_TRACKER_H_
