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
};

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
  // The regions of the batch being served: at most kMaxBatchRows, made as
  // they are asked for so the whole intersection is never held at once.
  Regions& regions = NewForRun<Regions>();
  // Where making regions is up to: the next lane of the operand with the
  // fewest, and whether a key's regions are still being made.
  uint32_t& fewest = NewValue<uint32_t>();
  uint32_t& next_lane = NewValue<uint32_t>();
  bool& key_open = NewValue<bool>(false);
  // One gathered batch per operand.
  FlexVector<RowBatch*>& gathered = NewForState<FlexVector<RowBatch*>>();
  // Per operand, the row indices a gather reads.
  FlexVector<FlexVector<uint32_t>*>& gather_rows =
      NewForState<FlexVector<FlexVector<uint32_t>*>>();

  // Buffers reused across calls to avoid allocating: nothing in them outlives
  // the call which fills them.
  struct Scratch {
    // The regions of one key while narrowing by an operand.
    Regions narrowed;
    // The order in which a key's operands narrow its regions.
    FlexVector<uint32_t> order;
    // The intervals of one operand overlapping a region. A std::vector, as
    // the interval tree fills one.
    std::vector<Interval> overlaps;
    // Per operand, its lane of the key being narrowed.
    FlexVector<CollectedLanes::Lane> key_lanes;

    void EndRun(uint64_t kept) {
      Empty(&narrowed, kept);
      Empty(&order, kept);
      Empty(&overlaps, kept);
      Empty(&key_lanes, kept);
    }
  };
  Scratch& scratch = NewForRun<Scratch>();

  // Where making the open key's regions is up to, kept across calls.
  struct Making {
    // When every operand is non-overlapping, the key's regions swept in full,
    // served from `swept_at`.
    Regions swept;
    uint32_t swept_at = 0;
    bool sweeping = false;
    // Otherwise the key's regions narrowed by every operand but `last`, which
    // narrows each as it is served: `running_at` is the next region, and
    // `overlaps` from `overlaps_at` the rest of the one before it.
    Regions running;
    std::optional<IntervalIntersector> last_intersector;
    uint32_t last = 0;
    uint32_t running_at = 0;
    std::vector<Interval> overlaps;
    uint32_t overlaps_at = 0;

    void EndRun(uint64_t kept) {
      Empty(&swept, kept);
      Empty(&running, kept);
      Empty(&overlaps, kept);
      last_intersector.reset();
      swept_at = last = running_at = overlaps_at = 0;
      sweeping = false;
    }
  };
  Making& making = NewForRun<Making>();
};

// Starts making the regions of one key. If every operand is non-overlapping,
// runs a fast k-pointer sweep over the whole key. Otherwise, narrows through
// operands pairwise, smallest first so the running set starts as small as it
// can, all but the last, which MakeRegions narrows by as regions are asked
// for.
void OpenKey(base::Span<const CollectedLanes::Lane> groups,
             IntersectState::Scratch& scratch,
             IntersectState::Making& making) {
  if (std::all_of(
          groups.begin(), groups.end(),
          [](const CollectedLanes::Lane& g) { return g.nonoverlapping; })) {
    base::SmallVector<const base::Span<const Interval>*, 16> tables;
    for (const CollectedLanes::Lane& group : groups) {
      tables.emplace_back(&group.intervals);
    }
    making.swept.Clear();
    making.swept_at = 0;
    making.sweeping = true;
    IntervalIntersector::IntersectNonOverlapping(
        tables, [&](uint64_t start, uint64_t end, const uint32_t* ids) {
          making.swept.Push(start, end, ids);
        });
    return;
  }
  making.sweeping = false;

  Regions& running = making.running;
  Regions& narrowed = scratch.narrowed;
  FlexVector<uint32_t>& order = scratch.order;
  std::vector<Interval>& overlaps = scratch.overlaps;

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
    const CollectedLanes::Lane& group = groups[which];
    IntervalIntersector intersector(
        group.intervals.data(), group.intervals.size(),
        IntervalIntersector::DecideMode(group.nonoverlapping, running.size()));
    narrowed.Clear();
    uint32_t n = running.size();
    const Ts* starts = running.starts.data();
    const Ts* ends = running.ends.data();
    const uint32_t* from = running.RowsOf(0);
    for (uint32_t r = 0; r < n; ++r, from += count) {
      overlaps.clear();
      intersector.FindOverlaps(starts[r], ends[r], overlaps);
      for (const Interval& overlap : overlaps) {
        narrowed.Push(overlap.start, overlap.end, from)[which] = overlap.id;
      }
    }
    std::swap(running, narrowed);
  }

  making.last = order[count - 1];
  const CollectedLanes::Lane& group = groups[making.last];
  making.last_intersector.emplace(
      group.intervals.data(), group.intervals.size(),
      IntervalIntersector::DecideMode(group.nonoverlapping, running.size()));
  making.running_at = 0;
  making.overlaps.clear();
  making.overlaps_at = 0;
}

// Adds the open key's next regions to `out` until it holds `limit` of them.
// Returns whether the key has none left.
bool MakeRegions(IntersectState::Making& making, uint32_t limit, Regions& out) {
  if (making.sweeping) {
    const Regions& swept = making.swept;
    for (; making.swept_at < swept.size() && out.size() < limit;
         ++making.swept_at) {
      uint32_t r = making.swept_at;
      out.Push(swept.starts[r], swept.ends[r], swept.RowsOf(r));
    }
    return making.swept_at == swept.size();
  }
  const Regions& running = making.running;
  std::vector<Interval>& overlaps = making.overlaps;
  uint32_t which = making.last;
  while (out.size() < limit) {
    if (making.overlaps_at == overlaps.size()) {
      if (making.running_at == running.size()) {
        return true;
      }
      uint32_t r = making.running_at;
      overlaps.clear();
      making.last_intersector->FindOverlaps(running.starts[r], running.ends[r],
                                            overlaps);
      making.overlaps_at = 0;
      ++making.running_at;
      continue;
    }
    const Interval& overlap = overlaps[making.overlaps_at++];
    out.Push(overlap.start, overlap.end,
             running.RowsOf(making.running_at - 1))[which] = overlap.id;
  }
  return making.overlaps_at == overlaps.size() &&
         making.running_at == running.size();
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
    state->gather_rows.push_back(&state->NewScratch<FlexVector<uint32_t>>());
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
    s.regions.operands = count;
    s.making.swept.operands = count;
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

  s.regions.Clear();
  FlexVector<CollectedLanes::Lane>& lanes = s.scratch.key_lanes;
  lanes.resize(count);
  const CollectedLanes& smallest = *s.lanes[s.fewest];
  while (s.regions.size() < kMaxBatchRows) {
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
    s.key_open = !MakeRegions(s.making, kMaxBatchRows, s.regions);
  }

  uint32_t serving = s.regions.size();
  if (serving == 0) {
    out.Reset();
    return false;
  }

  BoundsColumns bounds;
  bounds.Take(s.context());
  for (uint32_t i = 0; i < count; ++i) {
    s.gather_rows[i]->resize(serving);
  }
  const Ts* starts = s.regions.starts.data();
  const Ts* ends = s.regions.ends.data();
  const uint32_t* from = s.regions.RowsOf(0);
  for (uint32_t row = 0; row < serving; ++row, from += count) {
    bounds.ts[row] = static_cast<int64_t>(starts[row]);
    bounds.dur[row] = static_cast<int64_t>(ends[row] - starts[row]);
    for (uint32_t i = 0; i < count; ++i) {
      (*s.gather_rows[i])[row] = from[i];
    }
  }

  out.Reset();
  bounds.AddTo(&out);
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t* rows = s.gather_rows[i]->data();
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
