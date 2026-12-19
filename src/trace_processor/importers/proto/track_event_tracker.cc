/*
 * Copyright (C) 2020 The Android Open Source Project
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

#include "src/trace_processor/importers/proto/track_event_tracker.h"

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/murmur_hash.h"
#include "perfetto/ext/base/string_utils.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/import_logs_tracker.h"
#include "src/trace_processor/importers/common/process_track_translation_table.h"
#include "src/trace_processor/importers/common/process_tracker.h"
#include "src/trace_processor/importers/common/synthetic_tid.h"
#include "src/trace_processor/importers/common/track_compressor.h"
#include "src/trace_processor/importers/common/track_tracker.h"
#include "src/trace_processor/importers/common/tracks.h"
#include "src/trace_processor/importers/common/tracks_common.h"
#include "src/trace_processor/importers/common/tracks_internal.h"
#include "src/trace_processor/importers/proto/packet_sequence_state_generation.h"
#include "src/trace_processor/importers/proto/track_event_sequence_state.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/counter_tables_py.h"
#include "src/trace_processor/tables/metadata_tables_py.h"
#include "src/trace_processor/tables/slice_tables_py.h"
#include "src/trace_processor/tables/state_tables_py.h"
#include "src/trace_processor/tables/track_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/types/variadic.h"

namespace perfetto::trace_processor {

namespace {

constexpr auto kThreadCounterTrackBlueprint = tracks::CounterBlueprint(
    "thread_counter_track_event",
    tracks::DynamicUnitBlueprint(),
    tracks::DimensionBlueprints(tracks::kThreadDimensionBlueprint,
                                tracks::LongDimensionBlueprint("track_uuid")),
    tracks::DynamicNameBlueprint());

constexpr auto kProcessCounterTrackBlueprint = tracks::CounterBlueprint(
    "process_counter_track_event",
    tracks::DynamicUnitBlueprint(),
    tracks::DimensionBlueprints(tracks::kProcessDimensionBlueprint,
                                tracks::LongDimensionBlueprint("track_uuid")),
    tracks::DynamicNameBlueprint());

constexpr auto kGlobalCounterTrackBlueprint = tracks::CounterBlueprint(
    "global_counter_track_event",
    tracks::DynamicUnitBlueprint(),
    tracks::DimensionBlueprints(tracks::LongDimensionBlueprint("track_uuid")),
    tracks::DynamicNameBlueprint());

constexpr auto kThreadTrackBlueprint = tracks::SliceBlueprint(
    "thread_track_event",
    tracks::DimensionBlueprints(tracks::kThreadDimensionBlueprint,
                                tracks::LongDimensionBlueprint("track_uuid")),
    tracks::DynamicNameBlueprint());

constexpr auto kProcessTrackBlueprint = tracks::SliceBlueprint(
    "process_track_event",
    tracks::DimensionBlueprints(tracks::kProcessDimensionBlueprint,
                                tracks::LongDimensionBlueprint("track_uuid")),
    tracks::DynamicNameBlueprint());

constexpr auto kGlobalTrackBlueprint = tracks::SliceBlueprint(
    "global_track_event",
    tracks::DimensionBlueprints(tracks::LongDimensionBlueprint("track_uuid")),
    tracks::DynamicNameBlueprint());

constexpr auto kThreadStateTrackBlueprint = tracks::StateBlueprint(
    "thread_state_track_event",
    tracks::DimensionBlueprints(tracks::kThreadDimensionBlueprint,
                                tracks::LongDimensionBlueprint("track_uuid")),
    tracks::DynamicNameBlueprint());

constexpr auto kProcessStateTrackBlueprint = tracks::StateBlueprint(
    "process_state_track_event",
    tracks::DimensionBlueprints(tracks::kProcessDimensionBlueprint,
                                tracks::LongDimensionBlueprint("track_uuid")),
    tracks::DynamicNameBlueprint());

constexpr auto kGlobalStateTrackBlueprint = tracks::StateBlueprint(
    "global_state_track_event",
    tracks::DimensionBlueprints(tracks::LongDimensionBlueprint("track_uuid")),
    tracks::DynamicNameBlueprint());

constexpr auto kThreadTrackMergedBlueprint = TrackCompressor::SliceBlueprint(
    "thread_merged_track_event",
    tracks::DimensionBlueprints(
        tracks::kThreadDimensionBlueprint,
        tracks::LongDimensionBlueprint("parent_track_uuid"),
        tracks::UintDimensionBlueprint("merge_key_type"),
        tracks::StringIdDimensionBlueprint("merge_key_value")),
    tracks::DynamicNameBlueprint());

constexpr auto kProcessTrackMergedBlueprint = TrackCompressor::SliceBlueprint(
    "process_merged_track_event",
    tracks::DimensionBlueprints(
        tracks::kProcessDimensionBlueprint,
        tracks::LongDimensionBlueprint("parent_track_uuid"),
        tracks::UintDimensionBlueprint("merge_key_type"),
        tracks::StringIdDimensionBlueprint("merge_key_value")),
    tracks::DynamicNameBlueprint());

constexpr auto kGlobalTrackMergedBlueprint = TrackCompressor::SliceBlueprint(
    "global_merged_track_event",
    tracks::DimensionBlueprints(
        tracks::LongDimensionBlueprint("parent_track_uuid"),
        tracks::UintDimensionBlueprint("merge_key_type"),
        tracks::StringIdDimensionBlueprint("merge_key_value")),
    tracks::DynamicNameBlueprint());

template <typename Blueprint, typename... Dims>
TrackCompressor::TrackFactory CreateMergedTrackFactory(
    TrackCompressor* compressor,
    const Blueprint& bp,
    const TrackTracker::AdditionalDimensions& dimensions,
    StringId name,
    TrackTracker::SetArgsCallback args,
    std::function<void(TrackId)> on_new_track,
    Dims... dims) {
  if (dimensions.empty()) {
    return compressor->CreateTrackFactory(
        bp, tracks::Dimensions(dims...), tracks::DynamicName(name),
        std::move(args), std::move(on_new_track));
  }
  return compressor->CreateTrackFactoryWithDimensions(
      bp, tracks::Dimensions(dims...), dimensions, tracks::DynamicName(name),
      std::move(args), std::move(on_new_track));
}

// Part of the hash of a dimension, so that e.g. the integer 5 doesn't collide
// with the string interned with id 5.
enum class DimensionValueType : uint8_t {
  kInt = 0,
  kString = 1,
};

std::pair<uint32_t, StringId> GetMergeKey(
    const TrackEventTracker::DescriptorTrackReservation& reservation,
    StringId name) {
  using S = TrackEventTracker::DescriptorTrackReservation::SiblingMergeBehavior;
  switch (reservation.sibling_merge_behavior) {
    case S::kByKey:
      return std::make_pair(
          static_cast<uint32_t>(reservation.sibling_merge_behavior),
          reservation.sibling_merge_key);
    case S::kByName:
      return std::make_pair(
          static_cast<uint32_t>(reservation.sibling_merge_behavior), name);
    case S::kNone:
      PERFETTO_FATAL("Unreachable");
  }
  PERFETTO_FATAL("For GCC");
}

}  // namespace

TrackEventTracker::TrackEventTracker(TraceProcessorContext* context)
    : source_key_(context->storage->InternString("source")),
      source_id_key_(context->storage->InternString("trace_id")),
      is_root_in_scope_key_(context->storage->InternString("is_root_in_scope")),
      category_key_(context->storage->InternString("category")),
      builtin_counter_type_key_(
          context->storage->InternString("builtin_counter_type")),
      has_first_packet_on_sequence_key_id_(
          context->storage->InternString("has_first_packet_on_sequence")),
      child_ordering_key_(context->storage->InternString("child_ordering")),
      explicit_id_(context->storage->InternString("explicit")),
      lexicographic_id_(context->storage->InternString("lexicographic")),
      chronological_id_(context->storage->InternString("chronological")),
      sibling_order_rank_key_(
          context->storage->InternString("sibling_order_rank")),
      descriptor_source_(context->storage->InternString("descriptor")),
      default_descriptor_track_name_(
          context->storage->InternString("Default Track")),
      description_key_(context->storage->InternString("description")),
      y_axis_share_key_(context->storage->InternString("y_axis_share_key")),
      track_uuid_key_id_(context->storage->InternString("track_uuid")),
      parent_uuid_key_id_(context->storage->InternString("parent_uuid")),
      context_(context) {}

// static
uint64_t TrackEventTracker::DescriptorTrackReservation::HashDimensions(
    const std::vector<Dimension>& dims) {
  base::MurmurHashCombiner hasher;
  for (const auto& dim : dims) {
    if (dim.int_value) {
      hasher.Combine(dim.name.raw_id(),
                     static_cast<uint8_t>(DimensionValueType::kInt),
                     *dim.int_value);
    } else {
      hasher.Combine(dim.name.raw_id(),
                     static_cast<uint8_t>(DimensionValueType::kString),
                     dim.string_value->raw_id());
    }
  }
  return hasher.digest();
}

bool TrackEventTracker::ReserveDescriptorTrack(
    uint64_t uuid,
    const DescriptorTrackReservation& reservation,
    std::optional<uint32_t> packet_sequence_id) {
  if (uuid == kDefaultDescriptorTrackUuid && reservation.parent_uuid) {
    context_->import_logs_tracker->RecordAnalysisLog(
        stats::track_descriptor_default_track_with_parent,
        [&](ArgsInserter& inserter) {
          inserter.AddArg(parent_uuid_key_id_,
                          Variadic::UnsignedInteger(reservation.parent_uuid));
        });
    return false;
  }

  auto [it, inserted] = descriptor_tracks_state_.Insert(uuid, {reservation});
  if (inserted) {
    has_dimensions_ |= !reservation.dimensions.empty();
    bool has_well_known_dimension = std::any_of(
        reservation.dimensions.begin(), reservation.dimensions.end(),
        [](const DescriptorTrackReservation::Dimension& d) {
          return d.arg_key == d.name;
        });
    if (has_well_known_dimension) {
      well_known_dimension_tracks_.push_back({uuid, packet_sequence_id});
    }
    return true;
  }
  if (!it->reservation.IsForSameTrack(reservation)) {
    RecordTrackError(stats::track_descriptor_conflicting_reservation, uuid);
    return false;
  }

  if (!reservation.name.is_null()) {
    bool is_non_mergable_track =
        reservation.sibling_merge_behavior ==
        DescriptorTrackReservation::SiblingMergeBehavior::kNone;
    // If the previous value was null or this is a non-mergable track, update
    // the reservation name.
    if (it->reservation.name.is_null() || is_non_mergable_track) {
      it->reservation.name = reservation.name;
    }
    // Furthermore, if it's a non-mergable track, also update the name in the
    // track table if it exists.
    if (is_non_mergable_track && it->track_id_or_factory) {
      TrackId* track_id = std::get_if<TrackId>(&*it->track_id_or_factory);
      PERFETTO_CHECK(track_id);

      // If the track was already resolved, update the name.
      auto* tracks = context_->storage->mutable_track_table();
      auto rr = (*tracks)[*track_id];
      rr.set_name(reservation.name);
    }
  }
  it->reservation.min_timestamp =
      std::min(it->reservation.min_timestamp, reservation.min_timestamp);
  return false;
}

std::optional<TrackEventTracker::ResolvedDescriptorTrack>
TrackEventTracker::ResolveDescriptorTrack(uint64_t uuid) {
  if (auto* ptr = descriptor_tracks_state_.Find(uuid); ptr && ptr->resolved) {
    return ptr->resolved;
  }
  auto resolved = ResolveDescriptorTrackImpl(uuid);
  auto* ptr = descriptor_tracks_state_.Find(uuid);
  PERFETTO_CHECK(ptr);
  ptr->resolved = std::move(resolved);
  return ptr->resolved;
}

std::optional<TrackEventTracker::ResolvedDescriptorTrack>
TrackEventTracker::ResolveDescriptorTrackImpl(uint64_t uuid) {
  State* state_ptr = descriptor_tracks_state_.Find(uuid);
  if (!state_ptr) {
    // If the track is not reserved, create a new reservation.
    // If the uuid is 0, it is the default descriptor track.
    // If the uuid is not 0, it is a user-defined descriptor track.
    DescriptorTrackReservation r;
    r.parent_uuid = 0;
    r.name = uuid == kDefaultDescriptorTrackUuid
                 ? default_descriptor_track_name_
                 : kNullStringId;
    ReserveDescriptorTrack(uuid, r);

    state_ptr = descriptor_tracks_state_.Find(uuid);
    PERFETTO_CHECK(state_ptr);
  }

  // Before trying to resolve anything, ensure that the hierarchy of tracks is
  // well defined.
  if (!IsTrackHierarchyValid(uuid)) {
    return std::nullopt;
  }

  // Resolve process and thread id for tracks produced from within a pid
  // namespace.
  //
  // Get the root-level trusted_pid for the process that produces the track
  // event.
  std::optional<uint32_t> trusted_pid =
      context_->process_tracker->GetTrustedPid(uuid);
  DescriptorTrackReservation& reservation = state_ptr->reservation;

  bool process_ordering_explicit = false;
  bool thread_ordering_explicit = false;
  if (State* root_state =
          descriptor_tracks_state_.Find(kDefaultDescriptorTrackUuid)) {
    process_ordering_explicit =
        (root_state->reservation.process_ordering ==
         DescriptorTrackReservation::ProcessOrdering::kExplicit);
    thread_ordering_explicit =
        (root_state->reservation.thread_ordering ==
         DescriptorTrackReservation::ThreadOrdering::kExplicit);
  }

  // Try to resolve to root-level pid and tid if the process is pid-namespaced.
  if (trusted_pid && reservation.pid) {
    std::optional<uint32_t> resolved_pid =
        context_->process_tracker->ResolveNamespacedTid(*trusted_pid,
                                                        *reservation.pid);
    if (resolved_pid) {
      reservation.pid = resolved_pid;
    }
  }
  std::optional<uint32_t> resolved_tid;
  if (trusted_pid && reservation.tid) {
    resolved_tid = context_->process_tracker->ResolveNamespacedTid(
        *trusted_pid, *reservation.tid);
  }
  if (resolved_tid) {
    reservation.tid = resolved_tid;
  } else if (reservation.use_synthetic_tid && reservation.tid &&
             reservation.pid) {
    reservation.tid = CreateSyntheticTid(*reservation.tid, *reservation.pid);
  }

  // Try to resolve any parent tracks recursively, too.
  std::optional<ResolvedDescriptorTrack> parent_resolved_track;
  if (reservation.parent_uuid != kDefaultDescriptorTrackUuid) {
    parent_resolved_track = ResolveDescriptorTrack(reservation.parent_uuid);
  }

  if (reservation.tid) {
    UniqueTid utid = context_->process_tracker->UpdateThread(*reservation.tid,
                                                             *reservation.pid);
    auto [it, inserted] = descriptor_uuids_by_utid_.Insert(utid, uuid);
    if (!inserted) {
      // We already saw a another track with a different uuid for this thread.
      // Since there should only be one descriptor track for each thread, we
      // assume that its tid was reused. So, start a new thread.
      uint64_t old_uuid = *it;
      PERFETTO_DCHECK(old_uuid != uuid);  // Every track is only resolved once.
      *it = uuid;

      PERFETTO_DLOG("Detected tid reuse (pid: %" PRId64 " tid: %" PRId64
                    ") from track descriptors (old uuid: %" PRIu64
                    " new uuid: %" PRIu64 " timestamp: %" PRId64 ")",
                    *reservation.pid, *reservation.tid, old_uuid, uuid,
                    reservation.min_timestamp);

      // Associate the new thread with its process.
      utid = context_->process_tracker->StartNewThread(std::nullopt,
                                                       *reservation.tid);
      UniqueTid updated_utid = context_->process_tracker->UpdateThread(
          *reservation.tid, *reservation.pid);
      PERFETTO_CHECK(updated_utid == utid);
    }
    if (thread_ordering_explicit && reservation.sibling_order_rank) {
      context_->process_tracker->SetThreadSortIndex(
          utid, *reservation.sibling_order_rank,
          SortIndexPriority::kTrackDescriptor);
    }
    return ResolvedDescriptorTrack::Thread(utid, reservation.is_counter,
                                           reservation.is_state, true);
  }

  if (reservation.pid) {
    UniquePid upid =
        context_->process_tracker->GetOrCreateProcess(*reservation.pid);
    auto [it, inserted] = descriptor_uuids_by_upid_.Insert(upid, uuid);
    if (!inserted) {
      // We already saw a another track with a different uuid for this process.
      // Since there should only be one descriptor track for each process,
      // we assume that its pid was reused. So, start a new process.
      uint64_t old_uuid = *it;
      PERFETTO_DCHECK(old_uuid != uuid);  // Every track is only resolved once.
      *it = uuid;

      PERFETTO_DLOG("Detected pid reuse (pid: %" PRId64
                    ") from track descriptors (old uuid: %" PRIu64
                    " new uuid: %" PRIu64 " timestamp: %" PRId64 ")",
                    *reservation.pid, old_uuid, uuid,
                    reservation.min_timestamp);

      upid = context_->process_tracker->StartNewProcess(
          std::nullopt, std::nullopt, *reservation.pid, kNullStringId,
          ThreadNamePriority::kTrackDescriptor);
    }
    if (process_ordering_explicit && reservation.sibling_order_rank) {
      context_->process_tracker->SetProcessSortIndex(
          upid, *reservation.sibling_order_rank,
          SortIndexPriority::kTrackDescriptor);
    }
    return ResolvedDescriptorTrack::Process(upid, reservation.is_counter,
                                            reservation.is_state, true);
  }

  if (parent_resolved_track) {
    switch (parent_resolved_track->scope()) {
      case ResolvedDescriptorTrack::Scope::kThread:
        return ResolvedDescriptorTrack::Thread(
            parent_resolved_track->utid(), reservation.is_counter,
            reservation.is_state, false /* is_root */);
      case ResolvedDescriptorTrack::Scope::kProcess:
        return ResolvedDescriptorTrack::Process(
            parent_resolved_track->upid(), reservation.is_counter,
            reservation.is_state, false /* is_root*/);
      case ResolvedDescriptorTrack::Scope::kGlobal:
        break;
    }
  }
  return ResolvedDescriptorTrack::Global(reservation.is_counter,
                                         reservation.is_state);
}

std::optional<std::variant<TrackId, TrackCompressor::TrackFactory>>
TrackEventTracker::InternDescriptorTrackImpl(
    uint64_t uuid,
    StringId event_name,
    std::optional<uint32_t> packet_sequence_id) {
  std::optional<ResolvedDescriptorTrack> resolved =
      ResolveDescriptorTrack(uuid);
  if (!resolved) {
    return std::nullopt;
  }
  State* state = descriptor_tracks_state_.Find(uuid);
  PERFETTO_CHECK(state);

  DescriptorTrackReservation* reservation = &state->reservation;

  // Try to resolve any parent tracks recursively, too.
  std::optional<TrackId> parent_track_id;
  std::optional<ResolvedDescriptorTrack> parent_resolved_track;
  if (reservation->parent_uuid != kDefaultDescriptorTrackUuid) {
    parent_track_id = InternDescriptorTrackForParent(
        reservation->parent_uuid, kNullStringId, packet_sequence_id);
    parent_resolved_track = ResolveDescriptorTrack(reservation->parent_uuid);
  }

  if (resolved->is_root() &&
      resolved->scope() == ResolvedDescriptorTrack::Scope::kThread &&
      !resolved->is_counter() && !reservation->use_separate_track) {
    // Only the shared system track omits dimensions; children still inherit.
    return context_->track_tracker->InternThreadTrack(resolved->utid());
  }

  DimensionArgs dimension_args = BuildDimensionArgs(uuid);
  const auto& additional = dimension_args.canonical;
  // root_in_scope only matters for legacy JSON export. This is somewhat related
  // but intentionally distinct from our handling of parent_id relationships.
  bool is_root_in_scope =
      resolved->is_root() || uuid == kDefaultDescriptorTrackUuid;
  // Don't capture anything by reference: merged tracks retain this callback.
  TrackTracker::SetArgsCallback args_fn =
      [this, uuid, packet_sequence_id, is_root_in_scope,
       display_args =
           std::move(dimension_args.display)](ArgsInserter& inserter) {
        State* state = descriptor_tracks_state_.Find(uuid);
        PERFETTO_CHECK(state);
        AddTrackArgs(uuid, packet_sequence_id, state->reservation,
                     is_root_in_scope, inserter);
        for (const auto& arg : display_args) {
          inserter.AddArg(arg.flat_key, arg.key, arg.value);
        }
      };
  if (resolved->is_root()) {
    switch (resolved->scope()) {
      case ResolvedDescriptorTrack::Scope::kThread: {
        if (resolved->is_counter()) {
          return context_->track_tracker->InternTrackWithDimensions(
              kThreadCounterTrackBlueprint,
              tracks::Dimensions(resolved->utid(), static_cast<int64_t>(uuid)),
              additional, tracks::DynamicName(reservation->name), args_fn,
              tracks::DynamicUnit(reservation->counter_details->unit));
        }
        return context_->track_tracker->InternTrackWithDimensions(
            resolved->is_state() ? kThreadStateTrackBlueprint
                                 : kThreadTrackBlueprint,
            tracks::Dimensions(resolved->utid(), static_cast<int64_t>(uuid)),
            additional, tracks::DynamicName(reservation->name), args_fn);
      }
      case ResolvedDescriptorTrack::Scope::kProcess: {
        StringId translated_name =
            context_->process_track_translation_table->TranslateName(
                reservation->name);
        if (reservation->is_counter) {
          return context_->track_tracker->InternTrackWithDimensions(
              kProcessCounterTrackBlueprint,
              tracks::Dimensions(resolved->upid(), static_cast<int64_t>(uuid)),
              additional, tracks::DynamicName(translated_name), args_fn,
              tracks::DynamicUnit(reservation->counter_details->unit));
        }
        return context_->track_tracker->InternTrackWithDimensions(
            resolved->is_state() ? kProcessStateTrackBlueprint
                                 : kProcessTrackBlueprint,
            tracks::Dimensions(resolved->upid(), static_cast<int64_t>(uuid)),
            additional, tracks::DynamicName(translated_name), args_fn);
      }
      case ResolvedDescriptorTrack::Scope::kGlobal:
        PERFETTO_FATAL("Should never happen");
    }
  }

  StringId name = reservation->name.is_null() ? event_name : reservation->name;
  // Don't capture anything by reference in these functions as they are
  // persisted in the case of merged tracks.
  auto set_parent_id = [this, parent_track_id](TrackId id) {
    if (parent_track_id) {
      auto rr = (*context_->storage->mutable_track_table())[id];
      rr.set_parent_id(parent_track_id);
    }
  };
  auto on_new_merged_track = [set_parent_id](bool set_parent) {
    return [set_parent_id, set_parent](TrackId id) {
      if (set_parent) {
        set_parent_id(id);
      }
    };
  };
  using M = TrackEventTracker::DescriptorTrackReservation::SiblingMergeBehavior;
  if (parent_track_id) {
    // If we have the track id, we should also always have the resolved track
    // too.
    PERFETTO_CHECK(parent_resolved_track);
    switch (parent_resolved_track->scope()) {
      case ResolvedDescriptorTrack::Scope::kThread: {
        // If parent is a thread track, create another thread-associated track.
        if (reservation->is_counter) {
          TrackId id = context_->track_tracker->InternTrackWithDimensions(
              kThreadCounterTrackBlueprint,
              tracks::Dimensions(parent_resolved_track->utid(),
                                 static_cast<int64_t>(uuid)),
              additional, tracks::DynamicName(reservation->name), args_fn,
              tracks::DynamicUnit(reservation->counter_details->unit));
          // If the parent has a process descriptor set, promote this track
          // to also be a root thread level track. This is necessary for
          // backcompat reasons: see the comment on parent_uuid in
          // TrackDescriptor.
          if (!parent_resolved_track->is_root()) {
            set_parent_id(id);
          }
          return id;
        }
        if (reservation->sibling_merge_behavior == M::kNone ||
            reservation->is_state) {
          TrackId id = context_->track_tracker->InternTrackWithDimensions(
              reservation->is_state ? kThreadStateTrackBlueprint
                                    : kThreadTrackBlueprint,
              tracks::Dimensions(parent_resolved_track->utid(),
                                 static_cast<int64_t>(uuid)),
              additional, tracks::DynamicName(name), args_fn);
          // If the parent has a process descriptor set, promote this track
          // to also be a root thread level track. This is necessary for
          // backcompat reasons: see the comment on parent_uuid in
          // TrackDescriptor.
          if (!parent_resolved_track->is_root()) {
            set_parent_id(id);
          }
          return id;
        }
        auto [type, key] = GetMergeKey(*reservation, name);
        return CreateMergedTrackFactory(
            context_->track_compressor.get(), kThreadTrackMergedBlueprint,
            additional, name, args_fn,
            on_new_merged_track(!parent_resolved_track->is_root()),
            parent_resolved_track->utid(),
            static_cast<int64_t>(reservation->parent_uuid), type, key);
      }
      case ResolvedDescriptorTrack::Scope::kProcess: {
        // If parent is a process track, create another process-associated
        // track.
        if (reservation->is_counter) {
          StringId translated_name =
              context_->process_track_translation_table->TranslateName(
                  reservation->name);
          TrackId id = context_->track_tracker->InternTrackWithDimensions(
              kProcessCounterTrackBlueprint,
              tracks::Dimensions(parent_resolved_track->upid(),
                                 static_cast<int64_t>(uuid)),
              additional, tracks::DynamicName(translated_name), args_fn,
              tracks::DynamicUnit(reservation->counter_details->unit));
          // If the parent has a thread descriptor set, promote this track
          // to also be a root thread level track. This is necessary for
          // backcompat reasons: see the comment on parent_uuid in
          // TrackDescriptor.
          if (!parent_resolved_track->is_root()) {
            set_parent_id(id);
          }
          return id;
        }
        StringId translated_name =
            context_->process_track_translation_table->TranslateName(name);
        if (reservation->sibling_merge_behavior == M::kNone ||
            reservation->is_state) {
          TrackId id = context_->track_tracker->InternTrackWithDimensions(
              reservation->is_state ? kProcessStateTrackBlueprint
                                    : kProcessTrackBlueprint,
              tracks::Dimensions(parent_resolved_track->upid(),
                                 static_cast<int64_t>(uuid)),
              additional, tracks::DynamicName(translated_name), args_fn);
          // If the parent has a thread descriptor set, promote this track
          // to also be a root thread level track. This is necessary for
          // backcompat reasons: see the comment on parent_uuid in
          // TrackDescriptor.
          if (!parent_resolved_track->is_root()) {
            set_parent_id(id);
          }
          return id;
        }
        auto [type, key] = GetMergeKey(*reservation, translated_name);
        return CreateMergedTrackFactory(
            context_->track_compressor.get(), kProcessTrackMergedBlueprint,
            additional, translated_name, args_fn,
            on_new_merged_track(!parent_resolved_track->is_root()),
            parent_resolved_track->upid(),
            static_cast<int64_t>(reservation->parent_uuid), type, key);
      }
      case ResolvedDescriptorTrack::Scope::kGlobal:
        break;
    }
  }

  if (reservation->is_counter) {
    TrackId id = context_->track_tracker->InternTrackWithDimensions(
        kGlobalCounterTrackBlueprint,
        tracks::Dimensions(static_cast<int64_t>(uuid)), additional,
        tracks::DynamicName(reservation->name), args_fn,
        tracks::DynamicUnit(reservation->counter_details->unit));
    set_parent_id(id);
    return id;
  }
  if (reservation->sibling_merge_behavior == M::kNone ||
      reservation->is_state) {
    TrackId id = context_->track_tracker->InternTrackWithDimensions(
        reservation->is_state ? kGlobalStateTrackBlueprint
                              : kGlobalTrackBlueprint,
        tracks::Dimensions(static_cast<int64_t>(uuid)), additional,
        tracks::DynamicName(name), args_fn);
    set_parent_id(id);
    return id;
  }
  auto [type, key] = GetMergeKey(*reservation, name);
  return CreateMergedTrackFactory(
      context_->track_compressor.get(), kGlobalTrackMergedBlueprint, additional,
      name, args_fn, on_new_merged_track(true),
      static_cast<int64_t>(reservation->parent_uuid), type, key);
}

std::optional<double> TrackEventTracker::ConvertToAbsoluteCounterValue(
    PacketSequenceStateGeneration* packet_sequence_state,
    uint64_t counter_track_uuid,
    double value) {
  auto* state_ptr = descriptor_tracks_state_.Find(counter_track_uuid);
  if (!state_ptr) {
    PERFETTO_DLOG("Unknown counter track with uuid %" PRIu64,
                  counter_track_uuid);
    return std::nullopt;
  }

  DescriptorTrackReservation& reservation = state_ptr->reservation;
  if (!reservation.is_counter) {
    PERFETTO_DLOG("Track with uuid %" PRIu64 " is not a counter track",
                  counter_track_uuid);
    return std::nullopt;
  }
  if (!reservation.counter_details) {
    PERFETTO_FATAL("Counter tracks require `counter_details`.");
  }

  DescriptorTrackReservation::CounterDetails& c_details =
      *reservation.counter_details;
  if (c_details.unit_multiplier > 0) {
    value *= static_cast<double>(c_details.unit_multiplier);
  }
  if (c_details.is_incremental) {
    value = packet_sequence_state->GetCustomState<TrackEventSequenceState>()
                ->IncrementAndGetCounterValue(counter_track_uuid, value);
  }
  return value;
}

void TrackEventTracker::OnFirstPacketOnSequence(uint32_t packet_sequence_id) {
  sequences_with_first_packet_.insert(packet_sequence_id);
}

void TrackEventTracker::OnEventsFullyExtracted() {
  bool has_uninterned = false;
  for (const auto& entry : well_known_dimension_tracks_) {
    State* s = descriptor_tracks_state_.Find(entry.uuid);
    if (s && s->resolved && !s->track_id_or_factory) {
      has_uninterned = true;
      break;
    }
  }
  if (!has_uninterned) {
    return;
  }

  const auto& storage = *context_->storage;
  const auto& tracks = storage.track_table();
  std::vector<uint32_t> candidate_tracks;
  for (auto it = tracks.IterateRows(); it; ++it) {
    if (!it.dimension_arg_set_id()) {
      continue;
    }
    if (base::EndsWith(storage.GetString(it.type()).c_str(), "_track_event")) {
      continue;
    }
    candidate_tracks.push_back(it.id().value);
  }
  if (candidate_tracks.empty()) {
    return;
  }

  std::vector<bool> track_has_events(tracks.row_count(), false);
  for (auto it = storage.slice_table().IterateRows(); it; ++it) {
    if (it.track_id().value < track_has_events.size()) {
      track_has_events[it.track_id().value] = true;
    }
  }
  for (auto it = storage.counter_table().IterateRows(); it; ++it) {
    if (it.track_id().value < track_has_events.size()) {
      track_has_events[it.track_id().value] = true;
    }
  }
  for (auto it = storage.state_table().IterateRows(); it; ++it) {
    if (it.track_id().value < track_has_events.size()) {
      track_has_events[it.track_id().value] = true;
    }
  }

  std::unordered_set<uint32_t> seen_arg_sets;
  std::vector<DimensionVec> active_dim_sets;
  const auto& args = storage.arg_table();
  for (uint32_t track_row : candidate_tracks) {
    if (!track_has_events[track_row]) {
      continue;
    }
    uint32_t arg_set_id = *tracks[track_row].dimension_arg_set_id();
    if (!seen_arg_sets.insert(arg_set_id).second) {
      continue;
    }
    DimensionVec dims;
    for (uint32_t r = arg_set_id;
         r < args.row_count() && args[r].arg_set_id() == arg_set_id; ++r) {
      auto rr = args[r];
      DescriptorTrackReservation::Dimension d;
      d.name = rr.key();
      d.arg_key = rr.key();
      Variadic::Type type = *storage.GetVariadicTypeForId(rr.value_type());
      if (type == Variadic::kInt || type == Variadic::kUint) {
        d.int_value = rr.int_value();
      } else if (type == Variadic::kString) {
        d.string_value = rr.string_value();
      } else {
        continue;
      }
      dims.push_back(d);
    }
    active_dim_sets.push_back(std::move(dims));
  }
  if (active_dim_sets.empty()) {
    return;
  }

  auto is_well_known_subset = [](const DimensionVec& required,
                                 const DimensionVec& active) {
    return std::all_of(required.begin(), required.end(), [&](const auto& req) {
      if (req.arg_key != req.name) {
        return true;
      }
      return std::any_of(active.begin(), active.end(), [&](const auto& act) {
        return act.name == req.name && act.int_value == req.int_value &&
               act.string_value == req.string_value;
      });
    });
  };

  for (const auto& entry : well_known_dimension_tracks_) {
    State* s = descriptor_tracks_state_.Find(entry.uuid);
    if (!s || !s->resolved || s->track_id_or_factory) {
      continue;
    }
    const DimensionVec& resolved_dims = ResolveDimensions(entry.uuid);
    bool matches = std::any_of(
        active_dim_sets.begin(), active_dim_sets.end(),
        [&](const DimensionVec& active) {
          return is_well_known_subset(s->reservation.dimensions, active) &&
                 is_well_known_subset(resolved_dims, active);
        });
    if (matches) {
      InternDescriptorTrackForParent(entry.uuid, kNullStringId,
                                     entry.packet_sequence_id);
    }
  }
}

void TrackEventTracker::AddTrackArgs(
    uint64_t uuid,
    std::optional<uint32_t> packet_sequence_id,
    const DescriptorTrackReservation& reservation,
    bool is_root_in_scope,
    ArgsInserter& args) {
  args.AddArg(source_key_, Variadic::String(descriptor_source_))
      .AddArg(source_id_key_, Variadic::Integer(static_cast<int64_t>(uuid)))
      .AddArg(is_root_in_scope_key_, Variadic::Boolean(is_root_in_scope));
  if (reservation.counter_details) {
    if (!reservation.counter_details->category.is_null()) {
      args.AddArg(category_key_,
                  Variadic::String(reservation.counter_details->category));
    }
    if (!reservation.counter_details->builtin_type_str.is_null()) {
      args.AddArg(
          builtin_counter_type_key_,
          Variadic::String(reservation.counter_details->builtin_type_str));
    }
    if (!reservation.counter_details->y_axis_share_key.is_null()) {
      args.AddArg(
          y_axis_share_key_,
          Variadic::String(reservation.counter_details->y_axis_share_key));
    }
  }
  if (packet_sequence_id &&
      sequences_with_first_packet_.find(*packet_sequence_id) !=
          sequences_with_first_packet_.end()) {
    args.AddArg(has_first_packet_on_sequence_key_id_, Variadic::Boolean(true));
  }

  switch (reservation.ordering) {
    case DescriptorTrackReservation::ChildTracksOrdering::kLexicographic:
      args.AddArg(child_ordering_key_, Variadic::String(lexicographic_id_));
      break;
    case DescriptorTrackReservation::ChildTracksOrdering::kChronological:
      args.AddArg(child_ordering_key_, Variadic::String(chronological_id_));
      break;
    case DescriptorTrackReservation::ChildTracksOrdering::kExplicit:
      args.AddArg(child_ordering_key_, Variadic::String(explicit_id_));
      break;
    case DescriptorTrackReservation::ChildTracksOrdering::kUnknown:
      break;
  }

  if (reservation.sibling_order_rank) {
    args.AddArg(sibling_order_rank_key_,
                Variadic::Integer(*reservation.sibling_order_rank));
  }

  if (!reservation.description.is_null()) {
    args.AddArg(description_key_, Variadic::String(reservation.description));
  }
}

TrackEventTracker::DimensionArgs TrackEventTracker::BuildDimensionArgs(
    uint64_t uuid) {
  if (!has_dimensions_) {
    return {};
  }
  std::vector<ArgsTracker::CompactArg> canonical;
  std::vector<ArgsTracker::CompactArg> display;
  const DimensionVec& dimensions = ResolveDimensions(uuid);
  canonical.reserve(dimensions.size());
  for (const auto& dim : dimensions) {
    canonical.emplace_back(ArgsTracker::CompactArg{
        dim.arg_key, dim.arg_key,
        dim.int_value ? Variadic::Integer(*dim.int_value)
                      : Variadic::String(*dim.string_value)});
    if (dim.display_name) {
      display.emplace_back(
          ArgsTracker::CompactArg{dim.display_arg_key, dim.display_arg_key,
                                  Variadic::String(*dim.display_name)});
    }
  }
  return {TrackTracker::MakeAdditionalDimensions(std::move(canonical)),
          std::move(display)};
}

const TrackEventTracker::DimensionVec& TrackEventTracker::ResolveDimensions(
    uint64_t uuid) {
  State* state = descriptor_tracks_state_.Find(uuid);
  PERFETTO_CHECK(state);
  if (state->dimensions) {
    return *state->dimensions;
  }
  DimensionVec dims;
  if (uint64_t parent = state->reservation.parent_uuid;
      parent != kDefaultDescriptorTrackUuid) {
    dims = ResolveDimensions(parent);
  }
  bool conflicting = false;
  for (const auto& dim : state->reservation.dimensions) {
    auto existing =
        std::find_if(dims.begin(), dims.end(),
                     [&dim](const auto& d) { return d.name == dim.name; });
    if (existing == dims.end()) {
      dims.push_back(dim);
    } else if (existing->int_value != dim.int_value ||
               existing->string_value != dim.string_value) {
      // The value which is already there, i.e. the inherited one or the first
      // one declared, wins.
      conflicting = true;
    }
  }
  // Once per descriptor: a TrackDescriptor extension can contribute several
  // dimensions for one value (e.g. both the gpu and its ugpu).
  if (conflicting) {
    RecordTrackError(stats::track_dimension_conflicting_value, uuid);
  }
  std::sort(dims.begin(), dims.end(), [](const auto& a, const auto& b) {
    return a.name.raw_id() < b.name.raw_id();
  });
  state->dimensions = std::move(dims);
  return *state->dimensions;
}

bool TrackEventTracker::IsTrackHierarchyValid(uint64_t uuid) {
  // Do a basic tree walking algorithm to find if there are duplicate ids or
  // the path to the root is longer than kMaxAncestors.
  static constexpr size_t kMaxAncestors = 100;
  std::array<uint64_t, kMaxAncestors> seen;
  uint64_t current_uuid = uuid;
  for (uint32_t i = 0; i < kMaxAncestors; ++i) {
    if (current_uuid == 0) {
      return true;
    }
    for (uint32_t j = 0; j < i; ++j) {
      if (current_uuid == seen[j]) {
        RecordTrackError(stats::track_event_track_hierarchy_loop, uuid);
        return false;
      }
    }
    auto* state_ptr = descriptor_tracks_state_.Find(current_uuid);
    if (!state_ptr) {
      RecordTrackError(stats::track_hierarchy_missing_uuid, uuid);
      return false;
    }
    seen[i] = current_uuid;
    current_uuid = state_ptr->reservation.parent_uuid;
  }
  RecordTrackError(stats::track_event_track_hierarchy_too_deep, uuid);
  return false;
}

void TrackEventTracker::RecordTrackError(size_t stat_key, uint64_t track_uuid) {
  context_->import_logs_tracker->RecordAnalysisLog(
      stat_key, [this, track_uuid](ArgsInserter& inserter) {
        inserter.AddArg(track_uuid_key_id_,
                        Variadic::UnsignedInteger(track_uuid));
      });
}

TrackEventTracker::ResolvedDescriptorTrack
TrackEventTracker::ResolvedDescriptorTrack::Process(UniquePid upid,
                                                    bool is_counter,
                                                    bool is_state,
                                                    bool is_root) {
  ResolvedDescriptorTrack track;
  track.scope_ = Scope::kProcess;
  track.is_counter_ = is_counter;
  track.is_state_ = is_state;
  track.upid_ = upid;
  track.is_root_ = is_root;
  return track;
}

TrackEventTracker::ResolvedDescriptorTrack
TrackEventTracker::ResolvedDescriptorTrack::Thread(UniqueTid utid,
                                                   bool is_counter,
                                                   bool is_state,
                                                   bool is_root) {
  ResolvedDescriptorTrack track;
  track.scope_ = Scope::kThread;
  track.is_counter_ = is_counter;
  track.is_state_ = is_state;
  track.utid_ = utid;
  track.is_root_ = is_root;
  return track;
}

TrackEventTracker::ResolvedDescriptorTrack
TrackEventTracker::ResolvedDescriptorTrack::Global(bool is_counter,
                                                   bool is_state) {
  ResolvedDescriptorTrack track;
  track.scope_ = Scope::kGlobal;
  track.is_counter_ = is_counter;
  track.is_state_ = is_state;
  track.is_root_ = false;
  return track;
}

}  // namespace perfetto::trace_processor
