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

#include "src/trace_processor/importers/common/gpu_tracker.h"

#include <cstdint>
#include <string_view>
#include <vector>

#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/flow_tracker.h"
#include "src/trace_processor/importers/common/machine_tracker.h"
#include "src/trace_processor/importers/common/track_compressor.h"
#include "src/trace_processor/importers/common/tracks.h"
#include "src/trace_processor/importers/common/tracks_common.h"
#include "src/trace_processor/tables/metadata_tables_py.h"
#include "src/trace_processor/tables/track_tables_py.h"
#include "src/trace_processor/types/variadic.h"

namespace perfetto::trace_processor {
namespace {

constexpr auto kGpuHwQueueBlueprint = TrackCompressor::SliceBlueprint(
    "gpu_render_stage",
    tracks::DimensionBlueprints(tracks::kUgpuDimensionBlueprint,
                                tracks::kGpuIdDimensionBlueprint,
                                tracks::kGpuHwQueueDimensionBlueprint),
    tracks::DynamicNameBlueprint());

}  // namespace

GpuTracker::GpuTracker(TraceProcessorContext* context)
    : context_(context),
      description_id_(context->storage->InternString("description")) {}

tables::GpuTable::Id GpuTracker::GetOrCreateGpu(uint32_t gpu) {
  auto it = gpu_ids_.Find(gpu);
  if (it) {
    return *it;
  }

  auto machine_id = context_->machine_tracker->machine_id();
  tables::GpuTable::Row row;
  row.gpu = gpu;
  row.machine_id = machine_id;
  auto id = context_->storage->mutable_gpu_table()->Insert(row).id;
  gpu_ids_.Insert(gpu, id);
  return id;
}

tables::GpuTable::Id GpuTracker::SetGpuInfo(uint32_t gpu,
                                            std::string_view name,
                                            std::string_view vendor,
                                            std::string_view model,
                                            std::string_view architecture,
                                            std::string_view uuid,
                                            std::string_view pci_bdf) {
  auto id = GetOrCreateGpu(gpu);
  auto gpu_row = (*context_->storage->mutable_gpu_table())[id];

  if (!name.empty()) {
    gpu_row.set_name(context_->storage->InternString(name));
  }
  if (!vendor.empty()) {
    gpu_row.set_vendor(context_->storage->InternString(vendor));
  }
  if (!model.empty()) {
    gpu_row.set_model(context_->storage->InternString(model));
  }
  if (!architecture.empty()) {
    gpu_row.set_architecture(context_->storage->InternString(architecture));
  }
  if (!uuid.empty()) {
    gpu_row.set_uuid(context_->storage->InternString(uuid));
  }
  if (!pci_bdf.empty()) {
    gpu_row.set_pci_bdf(context_->storage->InternString(pci_bdf));
  }
  return id;
}

TrackId GpuTracker::InternGpuHwQueueTrack(uint32_t gpu_id,
                                          uint64_t hw_queue_id,
                                          int64_t ts,
                                          int64_t duration,
                                          StringId name,
                                          StringId description) {
  auto ugpu = GetOrCreateGpu(gpu_id);
  HwQueueKey key{ugpu, hw_queue_id};
  HwQueueInfo* info = nullptr;
  if (auto* existing = hw_queues_by_key_.Find(key)) {
    info = *existing;
  } else {
    hw_queues_.emplace_back();
    info = &hw_queues_.back();
    hw_queues_by_key_.Insert(key, info);
  }

  if (info->name.is_null() && !name.is_null()) {
    info->name = name;
    for (TrackId track_id : info->tracks) {
      (*context_->storage->mutable_track_table())[track_id].set_name(name);
    }
  }
  if (info->description.is_null() && !description.is_null()) {
    info->description = description;
    for (TrackId track_id : info->tracks) {
      context_->args_tracker->AddArgsTo(track_id).AddArg(
          description_id_, Variadic::String(description));
    }
  }

  if (!info->factory) {
    info->factory = context_->track_compressor->CreateTrackFactory(
        kGpuHwQueueBlueprint,
        tracks::Dimensions(ugpu.value, gpu_id,
                           static_cast<int64_t>(hw_queue_id)),
        tracks::DynamicName(kNullStringId), {}, [this, info](TrackId track_id) {
          info->tracks.push_back(track_id);
          if (!info->name.is_null()) {
            (*context_->storage->mutable_track_table())[track_id].set_name(
                info->name);
          }
          if (!info->description.is_null()) {
            context_->args_tracker->AddArgsTo(track_id).AddArg(
                description_id_, Variadic::String(info->description));
          }
        });
  }
  return context_->track_compressor->Scoped(*info->factory, ts, duration);
}

void GpuTracker::AddGpuRenderStageSlice(uint64_t event_id, SliceId slice_id) {
  auto* gpu_slices = event_id_to_gpu_slices_.Find(event_id);
  if (!gpu_slices) {
    event_id_to_gpu_slices_.Insert(event_id, {slice_id});
  } else {
    gpu_slices->push_back(slice_id);
  }

  auto* te_slice = event_id_to_track_event_slice_.Find(event_id);
  if (te_slice) {
    context_->flow_tracker->InsertFlow(*te_slice, slice_id);
  }

  auto* term_slice = event_id_to_terminating_slice_.Find(event_id);
  if (term_slice) {
    context_->flow_tracker->InsertFlow(slice_id, *term_slice);
  }

  auto* waiting = event_id_to_waiting_slices_.Find(event_id);
  if (waiting) {
    for (SliceId wait_slice : *waiting) {
      context_->flow_tracker->InsertFlow(slice_id, wait_slice);
    }
  }
}

void GpuTracker::AddRenderStageSubmission(uint64_t event_id, SliceId slice_id) {
  auto* existing = event_id_to_track_event_slice_.Find(event_id);
  if (existing) {
    *existing = slice_id;
  } else {
    event_id_to_track_event_slice_.Insert(event_id, slice_id);
  }

  auto* gpu_slices = event_id_to_gpu_slices_.Find(event_id);
  if (gpu_slices) {
    for (SliceId gpu_slice : *gpu_slices) {
      context_->flow_tracker->InsertFlow(slice_id, gpu_slice);
    }
  }
}

void GpuTracker::AddRenderStageWait(uint64_t event_id, SliceId slice_id) {
  auto* existing = event_id_to_terminating_slice_.Find(event_id);
  if (existing) {
    *existing = slice_id;
  } else {
    event_id_to_terminating_slice_.Insert(event_id, slice_id);
  }

  auto* gpu_slices = event_id_to_gpu_slices_.Find(event_id);
  if (gpu_slices) {
    for (SliceId gpu_slice : *gpu_slices) {
      context_->flow_tracker->InsertFlow(gpu_slice, slice_id);
    }
  }
}

void GpuTracker::AddEventWait(uint64_t waited_event_id, SliceId slice_id) {
  auto* gpu_slices = event_id_to_gpu_slices_.Find(waited_event_id);
  if (gpu_slices) {
    for (SliceId src_slice : *gpu_slices) {
      context_->flow_tracker->InsertFlow(src_slice, slice_id);
    }
  }

  auto* waiting = event_id_to_waiting_slices_.Find(waited_event_id);
  if (!waiting) {
    event_id_to_waiting_slices_.Insert(waited_event_id, {slice_id});
  } else {
    waiting->push_back(slice_id);
  }
}

void GpuTracker::MarkGpuActive(tables::GpuTable::Id ugpu) {
  if (ugpu.value >= active_ugpus_.size()) {
    active_ugpus_.resize(ugpu.value + 1, false);
  }
  active_ugpus_[ugpu.value] = true;
}

void GpuTracker::MarkProcessGpuActive(UniquePid upid,
                                      tables::GpuTable::Id ugpu) {
  active_process_ugpus_.Insert(ProcessGpuKey{upid, ugpu}, true);
}

void GpuTracker::MarkGpuDomainActive(tables::GpuTable::Id ugpu,
                                     uint32_t gpu_domain_id) {
  MarkGpuActive(ugpu);
  active_domains_.Insert(DomainKey{ugpu, gpu_domain_id}, true);
}

void GpuTracker::MarkGpuHwQueueActive(tables::GpuTable::Id ugpu,
                                      uint64_t hw_queue_id) {
  MarkGpuActive(ugpu);
  active_hw_queues_.Insert(HwQueueKey{ugpu, hw_queue_id}, true);
}

void GpuTracker::MarkGpuLogicalQueueActive(UniquePid upid,
                                           tables::GpuTable::Id ugpu,
                                           uint64_t logical_queue_id) {
  MarkGpuActive(ugpu);
  active_logical_queues_.Insert(LogicalQueueKey{upid, ugpu, logical_queue_id},
                                true);
  active_logical_queues_.Insert(
      LogicalQueueKey{upid, std::nullopt, logical_queue_id}, true);
}

bool GpuTracker::IsGpuActive(tables::GpuTable::Id ugpu) const {
  return ugpu.value < active_ugpus_.size() && active_ugpus_[ugpu.value];
}

bool GpuTracker::IsProcessGpuActive(UniquePid upid,
                                    tables::GpuTable::Id ugpu) const {
  return active_process_ugpus_.Find(ProcessGpuKey{upid, ugpu}) != nullptr;
}

bool GpuTracker::IsGpuDomainActive(tables::GpuTable::Id ugpu,
                                   uint32_t gpu_domain_id) const {
  return active_domains_.Find(DomainKey{ugpu, gpu_domain_id}) != nullptr;
}

bool GpuTracker::IsGpuHwQueueActive(tables::GpuTable::Id ugpu,
                                    uint64_t hw_queue_id) const {
  return active_hw_queues_.Find(HwQueueKey{ugpu, hw_queue_id}) != nullptr;
}

bool GpuTracker::IsGpuLogicalQueueActive(
    UniquePid upid,
    std::optional<tables::GpuTable::Id> ugpu,
    uint64_t logical_queue_id) const {
  return active_logical_queues_.Find(
             LogicalQueueKey{upid, ugpu, logical_queue_id}) != nullptr;
}

}  // namespace perfetto::trace_processor
