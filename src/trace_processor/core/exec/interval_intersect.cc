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

#include "src/trace_processor/core/exec/interval_intersect.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/small_vector.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/utils.h"
#include "src/trace_processor/containers/interval_intersector.h"
#include "src/trace_processor/containers/interval_tree.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/group_table.h"
#include "src/trace_processor/core/exec/interval_lanes.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/row_store.h"
#include "src/trace_processor/core/exec/selection.h"
#include "src/trace_processor/core/exec/sink.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/util/sort.h"

namespace perfetto::trace_processor::core::exec {
namespace {

// Regions and the row each came from in every operand: the bounds in one
// array and the rows in another, `operands` to a region, so narrowing copies
// a run of indices rather than reaching for the heap once a region.
struct Regions {
  uint32_t operands = 0;
  FlexVector<Ts> starts;
  FlexVector<Ts> ends;
  FlexVector<uint32_t> rows;

  uint32_t size() const { return static_cast<uint32_t>(starts.size()); }
  const uint32_t* RowsOf(uint32_t i) const {
    return rows.data() + static_cast<size_t>(i) * operands;
  }
  void Clear() {
    starts.clear();
    ends.clear();
    rows.clear();
  }
  void EndRun(uint64_t kept) {
    Empty(&starts, kept);
    Empty(&ends, kept);
    Empty(&rows, kept);
  }
  // Adds a region covering [start, end) whose rows are `from`, which may be
  // null when none are known yet.
  uint32_t* Push(Ts start, Ts end, const uint32_t* from) {
    starts.push_back(start);
    ends.push_back(end);
    size_t at = rows.size();
    rows.push_back_multiple(0, operands);
    uint32_t* to = rows.data() + at;
    if (from) {
      std::copy(from, from + operands, to);
    }
    return to;
  }
  // As Push(), with row `id` of operand `which` in place of from[which].
  void Add(Ts start,
           Ts end,
           const uint32_t* from,
           uint32_t which,
           uint32_t id) {
    Push(start, end, from)[which] = id;
  }
};

// The regions of the batch being served, written straight into the buffers
// the batch is made from.
struct BatchOut {
  int64_t* ts = nullptr;
  int64_t* dur = nullptr;
  // Per operand, where its rows go, or null if none of its columns are kept.
  uint32_t* const* rows = nullptr;
  // The operands whose rows are kept.
  const uint32_t* kept = nullptr;
  uint32_t kept_count = 0;
  uint32_t count = 0;

  uint32_t size() const { return count; }
  // Adds a region covering [start, end) whose rows are `from`.
  void Push(Ts start, Ts end, const uint32_t* from) {
    ts[count] = static_cast<int64_t>(start);
    dur[count] = static_cast<int64_t>(end - start);
    for (uint32_t k = 0; k < kept_count; ++k) {
      rows[kept[k]][count] = from[kept[k]];
    }
    ++count;
  }
  // As Push(), with row `id` of operand `which` in place of from[which].
  void Add(Ts start,
           Ts end,
           const uint32_t* from,
           uint32_t which,
           uint32_t id) {
    Push(start, end, from);
    if (rows[which]) {
      rows[which][count - 1] = id;
    }
  }
};

// Finds the intervals of one lane overlapping each of a series of regions in
// a single pass over the lane, which is sorted by start, so the regions'
// starts must never decrease. A region's overlaps are the intervals running
// at its start followed by those starting inside it. A lane which does not
// overlap itself also ends in order, so the sweep gallops past what ended
// before a region, and few regions cost little against a large lane.
class Sweep {
 public:
  void Reset(const CollectedLanes::Lane& lane) {
    lane_ = lane.intervals;
    ends_in_order_ = lane.nonoverlapping;
    next_ = 0;
    active_.clear();
  }

  // Moves to the region [start, end).
  void Begin(Ts start, Ts end) {
    start_ = start;
    end_ = end;
    const Interval* lane = lane_.data();
    size_t size = lane_.size();
    if (ends_in_order_) {
      next_ = SkipEnded(lane, size, next_, start);
    }
    for (; next_ < size && lane[next_].start <= start; ++next_) {
      if (!Ended(lane[next_])) {
        active_.push_back(lane[next_]);
      }
    }
    active_at_ = 0;
    kept_ = 0;
    inside_at_ = next_;
  }

  // Adds the region's overlaps to `out`, with the rows `from` and the lane's
  // as operand `which`, until it holds `limit` regions. Returns whether the
  // region has none left.
  template <typename Out>
  bool Emit(const uint32_t* from, uint32_t which, uint32_t limit, Out& out) {
    uint32_t room = limit - out.size();
    Interval* active = active_.data();
    auto count = static_cast<uint32_t>(active_.size());
    uint32_t r = active_at_;
    uint32_t w = kept_;
    for (; r < count; ++r) {
      Interval interval = active[r];
      if (Ended(interval)) {
        continue;
      }
      if (room == 0) {
        std::copy(active + r, active + count, active + w);
        active_.resize(w + (count - r));
        active_at_ = kept_ = w;
        return false;
      }
      if (w != r) {
        active[w] = interval;
      }
      ++w;
      out.Add(start_, std::min(end_, interval.end), from, which, interval.id);
      --room;
    }
    active_.resize(w);
    active_at_ = kept_ = w;
    // A point meets nothing starting after it.
    if (start_ == end_) {
      return true;
    }
    for (; inside_at_ < lane_.size() && lane_[inside_at_].start < end_;
         ++inside_at_) {
      if (room == 0) {
        return false;
      }
      const Interval& interval = lane_[inside_at_];
      out.Add(interval.start, std::min(end_, interval.end), from, which,
              interval.id);
      --room;
    }
    return true;
  }

  void EndRun(uint64_t kept) {
    Empty(&active_, kept);
    lane_ = {};
    next_ = 0;
  }

 private:
  // Whether `interval` ended before the region, and so before every later
  // one too. A point still meets a region starting at its own instant.
  bool Ended(const Interval& interval) const {
    return interval.end <= start_ && interval.start != start_;
  }

  // The first of `lane` from `at` ending at or after `start`, found by
  // galloping, as the lane's ends are in order.
  static size_t SkipEnded(const Interval* lane,
                          size_t size,
                          size_t at,
                          Ts start) {
    if (at == size || lane[at].end >= start) {
      return at;
    }
    size_t lo = at;
    size_t hi = size;
    for (size_t step = 1; lo + step < size; step *= 2) {
      if (lane[lo + step].end >= start) {
        hi = lo + step;
        break;
      }
      lo += step;
    }
    return static_cast<size_t>(
        std::lower_bound(lane + lo + 1, lane + hi, start,
                         [](const Interval& i, Ts s) { return i.end < s; }) -
        lane);
  }

  base::Span<const Interval> lane_;
  bool ends_in_order_ = false;
  // The next interval of the lane not yet begun.
  size_t next_ = 0;
  // Intervals begun by the region's start, some of which may have ended.
  FlexVector<Interval> active_;
  Ts start_ = 0;
  Ts end_ = 0;
  // Where the region's overlaps are up to: `active_` from `active_at_`, of
  // which those before `kept_` are still running, then the lane from
  // `inside_at_`.
  uint32_t active_at_ = 0;
  uint32_t kept_ = 0;
  size_t inside_at_ = 0;
};

// Orders `regions` by start, as a Sweep needs.
void SortByStart(Regions& regions,
                 Regions& spare,
                 FlexVector<uint32_t>& order) {
  if (std::is_sorted(regions.starts.begin(), regions.starts.end())) {
    return;
  }
  order.resize(regions.size());
  std::iota(order.begin(), order.end(), 0u);
  const Ts* starts = regions.starts.data();
  SortByKey(order.begin(), order.end(), [&](uint32_t i) { return starts[i]; });
  spare.Clear();
  for (uint32_t i : order) {
    spare.Push(starts[i], regions.ends[i], regions.RowsOf(i));
  }
  std::swap(regions, spare);
}

class IntersectState : public OperatorState {
 public:
  explicit IntersectState(Context& context) : OperatorState(context) {}

  // Each operand, streamed in through the run's Context.
  FlexVector<PipelineUse*>& operand_inputs =
      NewForState<FlexVector<PipelineUse*>>();

  // The operands' intervals, read in full.
  // Shared by all operands, so a key has the same number in each of them.
  // This only works if their key types match.
  GroupTable& group_table = NewForRun<GroupTable>();
  // Per operand, its intervals by lane. A key with no lane in some operand
  // covers nothing, so only keys every operand has produce regions.
  FlexVector<CollectedLanes*>& lanes =
      NewForState<FlexVector<CollectedLanes*>>();

  // Whether every operand has been read.
  bool& collected = NewValue<bool>(false);
  // Where making regions is up to: the next lane of the operand with the
  // fewest, and whether a key's regions are still being made.
  uint32_t& fewest = NewValue<uint32_t>();
  uint32_t& next_lane = NewValue<uint32_t>();
  bool& key_open = NewValue<bool>(false);
  // One gathered batch per operand.
  FlexVector<RowBatch*>& gathered = NewForState<FlexVector<RowBatch*>>();
  // Per operand, the row indices a gather reads, kMaxBatchRows of them, or
  // null if it keeps no columns.
  FlexVector<uint32_t*>& gather_rows = NewForState<FlexVector<uint32_t*>>();
  // The operands which keep columns.
  FlexVector<uint32_t>& keeping = NewForState<FlexVector<uint32_t>>();

  // Buffers reused across calls to avoid allocating: nothing in them outlives
  // the call which fills them.
  struct Scratch {
    // The regions of one key while narrowing by an operand.
    Regions narrowed;
    // The order in which a key's operands narrow its regions.
    FlexVector<uint32_t> order;
    // The regions by start, while sorting them.
    FlexVector<uint32_t> by_start;
    // The operand narrowing the key's regions.
    Sweep sweep;
    // Per operand, its lane of the key being narrowed.
    FlexVector<CollectedLanes::Lane> key_lanes;

    void EndRun(uint64_t kept) {
      Empty(&narrowed, kept);
      Empty(&order, kept);
      Empty(&by_start, kept);
      Empty(&sweep, kept);
      Empty(&key_lanes, kept);
    }
  };
  Scratch& scratch = NewForRun<Scratch>();

  // Where making the open key's regions is up to, kept across calls.
  struct Making {
    // When the key's operands are merged, its regions in full, served from
    // `merged_at`.
    Regions merged;
    uint32_t merged_at = 0;
    bool merging = false;
    // Otherwise the key's regions narrowed by every operand but `last`, which
    // narrows each as it is served: `running_at` is the region being
    // narrowed, already begun in `last_sweep` if `region_open`.
    Regions running;
    Sweep last_sweep;
    uint32_t last = 0;
    uint32_t running_at = 0;
    bool region_open = false;

    void EndRun(uint64_t kept) {
      Empty(&merged, kept);
      Empty(&running, kept);
      Empty(&last_sweep, kept);
      merged_at = last = running_at = 0;
      merging = region_open = false;
    }
  };
  Making& making = NewForRun<Making>();
};

// Past this ratio between two non-overlapping operands, galloping through the
// larger for each interval of the smaller beats merging the two.
constexpr size_t kMergeRatio = 16;

// Whether to make a key's regions by merging its operands, which needs every
// one of them non-overlapping and none much larger than the rest.
bool ShouldMerge(base::Span<const CollectedLanes::Lane> groups) {
  size_t smallest = std::numeric_limits<size_t>::max();
  size_t largest = 0;
  for (const CollectedLanes::Lane& group : groups) {
    if (!group.nonoverlapping) {
      return false;
    }
    smallest = std::min(smallest, group.intervals.size());
    largest = std::max(largest, group.intervals.size());
  }
  return groups.size() > 2 || largest / kMergeRatio <= smallest;
}

// Starts making the regions of one key. If every operand is non-overlapping
// and of a similar size, merges them with a k-pointer sweep over the whole
// key. Otherwise, narrows through operands pairwise, smallest first so the
// running set starts as small as it can, by sweeping each in turn, all but
// the last, which MakeRegions narrows by as regions are asked for.
void OpenKey(base::Span<const CollectedLanes::Lane> groups,
             IntersectState::Scratch& scratch,
             IntersectState::Making& making) {
  if (ShouldMerge(groups)) {
    base::SmallVector<const base::Span<const Interval>*, 16> tables;
    for (const CollectedLanes::Lane& group : groups) {
      tables.emplace_back(&group.intervals);
    }
    making.merged.Clear();
    making.merged_at = 0;
    making.merging = true;
    IntervalIntersector::IntersectNonOverlapping(
        tables, [&](uint64_t start, uint64_t end, const uint32_t* ids) {
          making.merged.Push(start, end, ids);
        });
    return;
  }
  making.merging = false;

  Regions& running = making.running;
  Regions& narrowed = scratch.narrowed;
  FlexVector<uint32_t>& order = scratch.order;

  auto count = static_cast<uint32_t>(groups.size());
  order.resize(count);
  std::iota(order.begin(), order.end(), 0u);
  SortByKey(order.begin(), order.end(),
            [&](uint32_t i) { return groups[i].intervals.size(); });

  running.Clear();
  for (const Interval& interval : groups[order[0]].intervals) {
    running.Push(interval.start, interval.end, nullptr)[order[0]] = interval.id;
  }

  for (uint32_t i = 1; i + 1 < count && running.size() > 0; ++i) {
    uint32_t which = order[i];
    SortByStart(running, narrowed, scratch.by_start);
    scratch.sweep.Reset(groups[which]);
    narrowed.Clear();
    uint32_t n = running.size();
    for (uint32_t r = 0; r < n; ++r) {
      scratch.sweep.Begin(running.starts[r], running.ends[r]);
      scratch.sweep.Emit(running.RowsOf(r), which,
                         std::numeric_limits<uint32_t>::max(), narrowed);
    }
    std::swap(running, narrowed);
  }

  SortByStart(running, narrowed, scratch.by_start);
  making.last = order[count - 1];
  making.last_sweep.Reset(groups[making.last]);
  making.running_at = 0;
  making.region_open = false;
}

// Adds the open key's next regions to `out` until it holds `limit` of them.
// Returns whether the key has none left.
bool MakeRegions(IntersectState::Making& making,
                 uint32_t limit,
                 BatchOut& out) {
  if (making.merging) {
    const Regions& merged = making.merged;
    for (; making.merged_at < merged.size() && out.size() < limit;
         ++making.merged_at) {
      uint32_t r = making.merged_at;
      out.Push(merged.starts[r], merged.ends[r], merged.RowsOf(r));
    }
    return making.merged_at == merged.size();
  }
  const Regions& running = making.running;
  Sweep& sweep = making.last_sweep;
  for (;; ++making.running_at) {
    uint32_t r = making.running_at;
    if (!making.region_open) {
      if (r == running.size()) {
        return true;
      }
      sweep.Begin(running.starts[r], running.ends[r]);
      making.region_open = true;
    }
    if (!sweep.Emit(running.RowsOf(r), making.last, limit, out)) {
      return false;
    }
    making.region_open = false;
  }
}

}  // namespace

IntervalIntersect::IntervalIntersect(std::vector<CollectedInputSpec> operands)
    : operands_(std::move(operands)) {
  PERFETTO_CHECK(operands_.size() >= 2);
}

OperatorState* IntervalIntersect::MakeState(Context& context) const {
  auto state = context.NewState<IntersectState>();
  auto count = static_cast<uint32_t>(operands_.size());
  for (uint32_t i = 0; i < count; ++i) {
    state->lanes.push_back(&state->NewForRun<CollectedLanes>(
        operands_[i],
        IntervalInputName{"INTERVAL INTERSECTION", "operand", i + 1}));
    state->gathered.push_back(&state->NewForRun<RowBatch>());
    uint32_t* rows = nullptr;
    if (!operands_[i].retained_columns.empty()) {
      rows = state
                 ->NewForState<FlexVector<uint32_t>>(
                     FlexVector<uint32_t>::CreateWithSize(kMaxBatchRows))
                 .data();
      state->keeping.push_back(i);
    }
    state->gather_rows.push_back(rows);
  }
  for (const CollectedInputSpec& operand : operands_) {
    state->operand_inputs.push_back(
        &state->NewForState<PipelineUse>(*state, operand.pipeline));
  }
  return state;
}

void IntervalIntersect::Rewind(OperatorState&) const {}

bool IntervalIntersect::GetData(RowBatch& out, OperatorState& state) const {
  IntersectState& s = state.Cast<IntersectState>();
  auto count = static_cast<uint32_t>(operands_.size());
  if (!s.collected) {
    s.making.merged.operands = count;
    s.making.running.operands = count;
    s.scratch.narrowed.operands = count;
    for (uint32_t i = 0; i < count; ++i) {
      // A key no earlier operand has can produce no region, so is skipped.
      uint32_t limit = i == 0 || operands_[i].lanes.key_columns.empty()
                           ? std::numeric_limits<uint32_t>::max()
                           : s.group_table.size();
      s.Fail(s.lanes[i]->Collect(*s.operand_inputs[i], s.context(),
                                 &s.group_table, limit));
      if (s.failed()) {
        return false;
      }
    }
    // A region needs every operand, so only the keys of the operand with the
    // fewest of them can start one.
    s.fewest = 0;
    for (uint32_t i = 1; i < count; ++i) {
      if (s.lanes[i]->size() < s.lanes[s.fewest]->size()) {
        s.fewest = i;
      }
    }
    s.collected = true;
  }

  BoundsColumns bounds;
  bounds.Take(s.context());
  BatchOut served;
  served.ts = bounds.ts;
  served.dur = bounds.dur;
  served.rows = s.gather_rows.data();
  served.kept = s.keeping.data();
  served.kept_count = static_cast<uint32_t>(s.keeping.size());
  FlexVector<CollectedLanes::Lane>& lanes = s.scratch.key_lanes;
  lanes.resize(count);
  const CollectedLanes& smallest = *s.lanes[s.fewest];
  while (served.size() < kMaxBatchRows) {
    if (!s.key_open) {
      if (s.next_lane == smallest.size()) {
        break;
      }
      uint32_t l = s.next_lane++;
      uint32_t number = smallest.lane(l).number;
      bool everywhere = true;
      for (uint32_t i = 0; i < count && everywhere; ++i) {
        if (i == s.fewest) {
          lanes[i] = s.lanes[i]->lane(l);
          continue;
        }
        std::optional<uint32_t> found = s.lanes[i]->Find(number);
        everywhere = found.has_value();
        if (everywhere) {
          lanes[i] = s.lanes[i]->lane(*found);
        }
      }
      if (!everywhere) {
        continue;
      }
      OpenKey(lanes.span(), s.scratch, s.making);
      s.key_open = true;
    }
    s.key_open = !MakeRegions(s.making, kMaxBatchRows, served);
  }

  uint32_t serving = served.size();
  out.Reset();
  if (serving == 0) {
    return false;
  }
  bounds.AddTo(&out);
  for (uint32_t i : s.keeping) {
    const uint32_t* rows = s.gather_rows[i];
    RowBatch& gathered = *s.gathered[i];
    s.lanes[i]->rows().Gather(&gathered, {rows, rows + serving}, s.context());
    for (uint32_t c = 0; c < gathered.column_count(); ++c) {
      out.AddColumn(gathered.column(c), gathered.buffer(c));
    }
  }
  out.SetRowCount(serving);
  return true;
}

}  // namespace perfetto::trace_processor::core::exec
