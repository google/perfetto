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

#ifndef SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_TRACK_TRACKER_H_
#define SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_TRACK_TRACKER_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/hash.h"
#include "perfetto/ext/base/murmur_hash.h"
#include "perfetto/ext/base/string_view.h"
#include "perfetto/public/compiler.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/packet_source.h"
#include "src/trace_processor/importers/common/tracks.h"
#include "src/trace_processor/importers/common/tracks_common.h"
#include "src/trace_processor/importers/common/tracks_internal.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/track_tables_py.h"
#include "src/trace_processor/types/per_machine.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/types/variadic.h"

namespace perfetto::trace_processor {

// Tracks and stores tracks based on track types, ids and scopes.
class TrackTracker {
 public:
  using SetArgsCallback = std::function<void(ArgsInserter&)>;

  // Owns fully keyed runtime dimensions and their canonical hash. Keys must
  // be distinct from the blueprint dimensions.
  class AdditionalDimensions {
   public:
    AdditionalDimensions() = default;

    bool empty() const { return args_.empty(); }
    const std::vector<ArgsTracker::CompactArg>& args() const { return args_; }
    uint64_t hash() const { return hash_; }

   private:
    friend class TrackTracker;
    AdditionalDimensions(std::vector<ArgsTracker::CompactArg> args,
                         uint64_t hash)
        : args_(std::move(args)), hash_(hash) {}

    std::vector<ArgsTracker::CompactArg> args_;
    uint64_t hash_ = 0;
  };

  static AdditionalDimensions MakeAdditionalDimensions(
      std::vector<ArgsTracker::CompactArg> args);

  static uint64_t HashWithAdditionalDimensions(
      uint64_t hash,
      const AdditionalDimensions* additional) {
    return !additional || additional->empty()
               ? hash
               : base::MurmurHashCombine(hash, additional->hash());
  }

  // A timestamp no event can have: marks an empty last_ts slot (nothing
  // tokenized for the source).
  static constexpr int64_t kNoWindow = std::numeric_limits<int64_t>::min();

  // This trace's first and last tokenized timestamp for one source on this
  // machine (OnPacketTokenized). last_ts is the source's claim window end;
  // the span for gaps is [min first_ts, max last_ts] over the slots.
  struct SourceTs {
    int64_t first_ts = std::numeric_limits<int64_t>::max();  // empty slot
    int64_t last_ts = kNoWindow;                             // empty slot
  };

  // Sets the source of the event being parsed for its lifetime. Used by
  // end-of-trace hooks; sorter sinks use ScopedSinkDispatch.
  class ScopedActiveSource {
   public:
    ScopedActiveSource(TrackTracker* track_tracker, PacketSource source)
        : track_tracker_(track_tracker),
          previous_(track_tracker->active_source()) {
      track_tracker_->SetActiveSource(source);
    }
    ~ScopedActiveSource() { track_tracker_->SetActiveSource(previous_); }

    ScopedActiveSource(const ScopedActiveSource&) = delete;
    ScopedActiveSource& operator=(const ScopedActiveSource&) = delete;
    ScopedActiveSource(ScopedActiveSource&&) = delete;
    ScopedActiveSource& operator=(ScopedActiveSource&&) = delete;

   private:
    TrackTracker* const track_tracker_;
    const PacketSource previous_;
  };

  // Owner of a claim that nobody holds.
  static constexpr TraceId kInvalidTraceId =
      TraceId(std::numeric_limits<uint32_t>::max());

  // What a claim is keyed on. Only slice tracks are claimed today (by
  // SliceTracker); TrackCompressor lane sets, counter tracks and thread
  // counters are not.
  struct ClaimKey {
    enum Kind : uint8_t { kTrack };
    Kind kind;
    uint64_t id;
    bool operator==(const ClaimKey& other) const {
      return kind == other.kind && id == other.id;
    }
  };
  struct ClaimKeyHash {
    size_t operator()(const ClaimKey& key) const {
      return static_cast<size_t>(
          base::MurmurHashCombine(static_cast<uint32_t>(key.kind), key.id));
    }
  };
  // One owner per key: the trace that last took it, the epoch of that taking
  // (1, 2, 3...) and the end of the owner's window (its last tokenized ts for
  // the source it claimed from).
  struct Claim {
    TraceId owner = kInvalidTraceId;
    ClaimEpoch epoch = 0;
    int64_t window_end_ts = kNoWindow;
  };

  explicit TrackTracker(TraceProcessorContext*);

  // Claiming check, for SliceTracker's Begin, Scoped, End and
  // BeginLegacyUnnestable. Returns the claim's epoch if this trace owns the
  // track at |ts| (taking the claim if it is free or the previous owner's
  // window has ended), nullopt if the write must be dropped. 0 for a single
  // trace on the machine.
  std::optional<ClaimEpoch> ClaimTrack(TrackId track_id, int64_t ts) {
    if (PERFETTO_LIKELY(!multi_trace()))
      return 0;  // single-trace fast path, before any lookup
    return ClaimAt(KeyForTrack(track_id), ts);
  }

  // Non-claiming check, for SliceTracker::AddArgs and GetTopmostSliceOnTrack:
  // the epoch of this trace's claim on the track, or nullopt if there is no
  // claim or another trace holds it. Never creates a claim.
  std::optional<ClaimEpoch> GetOwnedTrackEpoch(TrackId track_id) const {
    if (PERFETTO_LIKELY(!multi_trace()))
      return 0;
    const Claim* claim = state_->claims.Find(KeyForTrack(track_id));
    if (claim && claim->owner == context_->trace_id())
      return claim->epoch;
    return std::nullopt;  // no claim, or another trace's: drop
  }

  const Claim* FindClaimForTesting(TrackId track_id) const {
    return state_->claims.Find(KeyForTrack(track_id));
  }

  // Called by the tokenizer for every event it pushes to the sorter, with the
  // pushed timestamp (never a placeholder). Negative timestamps are ignored:
  // the sorter drops those events. kUnknown is accepted and only counts toward
  // TokenizedSpan().
  PERFETTO_ALWAYS_INLINE void OnPacketTokenized(PacketSource source,
                                                int64_t ts) {
    if (PERFETTO_UNLIKELY(ts < 0))
      return;
    PERFETTO_DCHECK(source < PacketSource::kCount);
    SourceTs& slot = source_ts_[static_cast<size_t>(source)];
    slot.first_ts = std::min(slot.first_ts, ts);
    slot.last_ts = std::max(slot.last_ts, ts);
  }

  // The source of the event being parsed: set by the sorter sink around each
  // dispatched event, kUnknown outside dispatch.
  void SetActiveSource(PacketSource source) { active_source_ = source; }
  PacketSource active_source() const { return active_source_; }

  // [min first_ts, max last_ts] over all sources, or nullopt if nothing was
  // tokenized.
  std::optional<std::pair<int64_t, int64_t>> TokenizedSpan() const;

  // True when more than one trace on this machine tokenized events. Decided
  // once per machine at the tokenize->parse boundary, after every trace on it
  // was tokenized and before any event is extracted (see
  // TraceProcessorStorageImpl::OnPushDataToSorter). False until then, and
  // without a fork tree (unit tests, benchmarks).
  bool multi_trace() const { return multi_trace_; }
  void SetMultiTrace(bool multi_trace) { multi_trace_ = multi_trace; }

  // Given a blueprint (i.e. the schema of a track), and the dimensions checks
  // whether the track has been seen before and if so, returns the id of the
  // seen track.
  //
  // If the track was *not* seen before, creates an entry in the track table
  // and returns the id.
  //
  // Usage (for slice tracks):
  //   ```
  //   void ParseMySpecialThreadScopedSlice(UniqueTid utid, ...(other args)) {
  //     static constexpr auto kBlueprint = tracks::SliceBlueprint(
  //       // The type of the track.
  //       "my_special_thread_scoped_slice",
  //       // The dimensions of the track. Can be >1 if the track is broken down
  //       // by multiple fields.
  //       tracks::DimensionBlueprints(tracks::kThreadDimension)
  //     );
  //     TrackId track_id = track_tracker_->InternTrack(
  //         kBlueprint, tracks::Dimensions(utid));
  //
  //     ... add slices using SliceTracker
  //   }
  //   ```
  //
  // Usage (for counter tracks):
  //   ```
  //   void ParseMySpecialCustomScopedCounter(uint32_t custom_scope,
  //                                          ... other args) {
  //     static constexpr auto kBlueprint = tracks::CounterBlueprint(
  //       // The type of the track.
  //       "my_special_custom_scoped_counter",
  //       // The dimensions of the track. Can be >1 if the track is broken down
  //       // by multiple fields.
  //       tracks::DimensionBlueprints(
  //           tracks::UnitDimensionBlueprint("custom_scope"))
  //     );
  //     TrackId track_id = track_tracker_->InternTrack(
  //         kBlueprint, tracks::Dimensions(custom_scope));
  //
  //     ... add counters using EventTracker
  //   }
  //   ```
  //
  // Note: when using this function, always try and check the blueprints in
  // `tracks_common.h` to see if there is a blueprint there which already does
  // what you need.
  template <typename BlueprintT>
  PERFETTO_ALWAYS_INLINE TrackId InternTrack(
      const BlueprintT& bp,
      const typename BlueprintT::dimensions_t& dims = {},
      const typename BlueprintT::name_t& name = tracks::BlueprintName(),
      const SetArgsCallback& args = {},
      const typename BlueprintT::unit_t& unit = tracks::BlueprintUnit()) {
    return InternTrackInner(bp, dims, name, args, unit, nullptr);
  }

  template <typename BlueprintT>
  TrackId InternTrackWithDimensions(
      const BlueprintT& bp,
      const typename BlueprintT::dimensions_t& dims,
      const AdditionalDimensions& additional,
      const typename BlueprintT::name_t& name = tracks::BlueprintName(),
      const SetArgsCallback& args = {},
      const typename BlueprintT::unit_t& unit = tracks::BlueprintUnit()) {
    return InternTrackInner(bp, dims, name, args, unit, &additional);
  }

  // Wrapper function for `InternTrack` in cases where you want the "main"
  // slice track for the thread.
  //
  // This function should be used in situations where the thread cannot be
  // executing anything else while the slice is active. It should *not* be used
  // in cases where the function could overlap; use InternTrack directly with a
  // custom blueprint.
  TrackId InternThreadTrack(UniqueTid utid) {
    static constexpr auto kBlueprint = tracks::SliceBlueprint(
        "thread_execution",
        tracks::DimensionBlueprints(tracks::kThreadDimensionBlueprint));
    return InternTrack(kBlueprint, tracks::Dimensions(utid));
  }

  // Creates a track with the given blueprint and dimensions, bypassing the
  // interning logic.
  // This method should only be used when the caller is managing the interning
  // of tracks itself (e.g. in |TrackCompressor|). In almost all other cases,
  // |InternTrack| should be used.
  template <typename BlueprintT>
  TrackId CreateTrack(
      const BlueprintT& bp,
      const typename BlueprintT::dimensions_t& dims,
      const typename BlueprintT::name_t& name = tracks::BlueprintName(),
      const SetArgsCallback& args = {},
      const typename BlueprintT::unit_t& unit = tracks::BlueprintUnit(),
      const AdditionalDimensions* additional = nullptr) {
    std::array<ArgsTracker::CompactArg, 8> a;
    DimensionsToArgs<0>(dims, bp.dimension_blueprints.data(), a.data());
    StringId n;
    using NBT = tracks::NameBlueprintT;
    using name_blueprint_t = typename BlueprintT::name_blueprint_t;
    if constexpr (std::is_same_v<NBT::Auto, name_blueprint_t>) {
      n = kNullStringId;
    } else if constexpr (std::is_same_v<NBT::Static, name_blueprint_t>) {
      n = context_->storage->InternString(bp.name_blueprint.name);
    } else if constexpr (std::is_base_of_v<NBT::FnBase, name_blueprint_t>) {
      n = context_->storage->InternString(
          std::apply(bp.name_blueprint.fn, dims).string_view());
    } else {
      static_assert(std::is_same_v<NBT::Dynamic, name_blueprint_t>);
      n = name;
    }
    using UBT = tracks::UnitBlueprintT;
    using unit_blueprint_t = typename BlueprintT::unit_blueprint_t;
    StringId u;
    if constexpr (std::is_same_v<UBT::Unknown, unit_blueprint_t>) {
      u = kNullStringId;
    } else if constexpr (std::is_same_v<UBT::Static, unit_blueprint_t>) {
      u = context_->storage->InternString(bp.unit_blueprint.name);
    } else {
      static_assert(std::is_same_v<UBT::Dynamic, unit_blueprint_t>);
      u = unit;
    }
    // Compute description from blueprint.
    using DBT = tracks::DescriptionBlueprintT;
    using description_blueprint_t =
        typename BlueprintT::description_blueprint_t;
    StringId desc = kNullStringId;
    if constexpr (std::is_same_v<DBT::None, description_blueprint_t>) {
      // No description.
    } else if constexpr (std::is_same_v<DBT::Static, description_blueprint_t>) {
      desc =
          context_->storage->InternString(bp.description_blueprint.description);
    } else if constexpr (std::is_base_of_v<DBT::FnBase,
                                           description_blueprint_t>) {
      desc = context_->storage->InternString(
          std::apply(bp.description_blueprint.fn, dims).string_view());
    } else {
      static_assert(std::is_same_v<DBT::Dynamic, description_blueprint_t>);
      // Dynamic description not yet supported.
    }

    // GCC warns about the variables being unused even they are in certain
    // constexpr branches above. Just use them here to suppress the warning.
    base::ignore_result(name, unit);
    static constexpr uint32_t kDimensionCount =
        std::tuple_size_v<typename BlueprintT::dimensions_t>;
    return AddTrack(bp, n, u, desc, a.data(), kDimensionCount, args,
                    additional);
  }

 private:
  friend class TrackCompressor;
  friend class TrackEventTracker;

  TrackId AddTrack(const tracks::BlueprintBase&,
                   StringId,
                   StringId,
                   StringId,
                   ArgsTracker::CompactArg*,
                   uint32_t,
                   const SetArgsCallback&,
                   const AdditionalDimensions*);

  template <typename BlueprintT>
  PERFETTO_ALWAYS_INLINE TrackId
  InternTrackInner(const BlueprintT& bp,
                   const typename BlueprintT::dimensions_t& dims,
                   const typename BlueprintT::name_t& name,
                   const SetArgsCallback& args,
                   const typename BlueprintT::unit_t& unit,
                   const AdditionalDimensions* additional) {
    uint64_t hash = HashWithAdditionalDimensions(
        tracks::HashFromBlueprintAndDimensions(bp, dims), additional);
    auto [it, inserted] = state_->tracks.Insert(hash, {});
    if (inserted) {
      *it = CreateTrack(bp, dims, name, args, unit, additional);
    }
    return *it;
  }

  template <size_t i, typename TupleDimensions>
  void DimensionsToArgs(const TupleDimensions& dimensions,
                        const tracks::DimensionBlueprintBase* dimensions_schema,
                        ArgsTracker::CompactArg* a) {
    static constexpr size_t kTupleSize = std::tuple_size_v<TupleDimensions>;
    if constexpr (i < kTupleSize) {
      using elem_t = std::tuple_element_t<i, TupleDimensions>;
      if constexpr (std::is_same_v<elem_t, uint32_t>) {
        a[i].value = Variadic::Integer(std::get<i>(dimensions));
      } else if constexpr (std::is_integral_v<elem_t>) {
        a[i].value = Variadic::Integer(std::get<i>(dimensions));
      } else if constexpr (std::is_same_v<elem_t, StringPool::Id>) {
        a[i].value = Variadic::String(std::get<i>(dimensions));
      } else {
        static_assert(std::is_same_v<elem_t, base::StringView>,
                      "Unknown type for dimension");
        a[i].value = Variadic::String(
            context_->storage->InternString(std::get<i>(dimensions)));
      }
      DimensionsToArgs<i + 1>(dimensions, dimensions_schema, a);
    }
    // Required for GCC to not complain.
    base::ignore_result(dimensions_schema);
  }

  static ClaimKey KeyForTrack(TrackId track_id) {
    return ClaimKey{ClaimKey::kTrack, track_id.value};
  }

  // Takes or checks this trace's claim on |key| for a write at |ts| from the
  // active source (a free or expired claim goes to the writer). Multi-trace
  // only: ClaimTrack has already taken the single-trace fast path.
  std::optional<ClaimEpoch> ClaimAt(ClaimKey key, int64_t ts);

  // This trace's last tokenized timestamp for |source|: the end of the window
  // a claim taken from |source| gets. kNoWindow for kUnknown (no source set:
  // outside sorter dispatch) or if nothing was tokenized for |source|.
  int64_t LastTs(PacketSource source) const {
    if (source == PacketSource::kUnknown)
      return kNoWindow;
    return source_ts_[static_cast<size_t>(source)].last_ts;
  }

  // The machine-wide part of TrackTracker: one per machine, shared by every
  // trace's TrackTracker on it.
  struct State {
    // Interned tracks, keyed by blueprint + dimensions hash. Per machine, so
    // two traces on one machine intern one track for the same dimensions.
    base::FlatHashMap<uint64_t, TrackId, base::AlreadyHashed<uint64_t>> tracks;
    // One owner per claimed key.
    base::FlatHashMap<ClaimKey, Claim, ClaimKeyHash> claims;
  };
  PerMachine<State> state_;

  TraceProcessorContext* const context_;
  StringId description_key_id_;

  // Per (trace, machine): the two facts claims need about this trace.
  std::array<SourceTs, static_cast<size_t>(PacketSource::kCount)> source_ts_;
  PacketSource active_source_ = PacketSource::kUnknown;

  // See multi_trace().
  bool multi_trace_ = false;
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_TRACK_TRACKER_H_
