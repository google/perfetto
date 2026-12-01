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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_INTERVAL_FLATTEN_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_INTERVAL_FLATTEN_H_

#include <cstdint>
#include <memory>
#include <vector>

#include "perfetto/base/status.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/interval_lanes.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/row_store.h"
#include "src/trace_processor/core/exec/run_held.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {

struct IntervalFlattenSpec {
  IntervalLaneSpec lanes;
  std::vector<AggregateCall> aggregates;
};

// INTERVAL FLATTEN. The input must be grouped by the keys and ordered by ts
// within each group; the output is too, followed by a group number column.
// A row of no width becomes a segment of no width which also counts the rows
// spanning it. Completed segments are emitted in bounded batches; only active
// intervals and the keys needed by the current call are retained.
//
// Aggregates are computed with the shared functions a batch of segments at a
// time: each interval's state is kept in a slot of its own, combined into a
// tree over the segments it was live in, so any function works.
class IntervalFlatten : public Operator {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    out->keeps = StepColumns::Keeps::kNone;
    DescribeLaneReads(spec_.lanes, out);
    DescribeAggregateReads(spec_.aggregates, out);
    // The bounds, the keys, the aggregates and each row's group number.
    out->added = static_cast<uint32_t>(2 + spec_.lanes.key_columns.size() +
                                       spec_.aggregates.size() + 1);
  }

  explicit IntervalFlatten(IntervalFlattenSpec);
  ~IntervalFlatten() override;

  OperatorState* MakeState(Context& context) const override;
  OpResult Execute(const RowBatch&, RowBatch&, OperatorState&) const override;
  OpResult Finish(RowBatch&, OperatorState&) const override;
  base::Status status(const OperatorState&) const override;

 private:
  friend class PipelineFormatter;

  // A live interval: when it ends, the slot holding its aggregates' states,
  // and the first segment of the output batch it's live in.
  struct Live {
    int64_t end;
    uint32_t slot;
    uint32_t first;
  };
  // An interval's slot and the segments of the batch it was live in.
  struct Range {
    uint32_t slot;
    uint32_t first;
    uint32_t end;
  };

  struct State : OperatorState {
    State(Context& c, const IntervalLaneSpec& lanes)
        : OperatorState(c), keys(NewForRun<LaneKeys>(lanes.key_columns)) {}

    // Every aggregate's states: the tree's first nodes are there from the
    // start of every run, and zeroed as used.
    struct TreeStates : FlexVector<int64_t> {
      uint64_t first = 0;
      void EndRun() {
        EndRunOf(static_cast<FlexVector<int64_t>*>(this));
        resize(first);
      }
    };

    // What output columns are copied out to.
    Context* context = nullptr;
    // Words of state a group.
    uint32_t stride = 0;

    base::Status& status = NewForRun<base::Status>();

    // Where the input is up to.
    // The first unconsumed row when Execute yields a full output batch.
    RunValue<uint32_t> input_row{this};
    // input_row can still be zero when draining the preceding group yields.
    RunValue<bool> input_pending{this, false};
    RunValue<uint32_t> input_group{this};
    RunValue<uint32_t> output_group{this};
    RunValue<bool> in_group{this, false};
    // The next segment starts at cursor. input_ts is the last accepted input
    // timestamp; its points remain pending until all rows at that time arrive.
    RunValue<int64_t> cursor{this};
    RunValue<int64_t> input_ts{this};
    // The keys of the input batch's lanes, and the current lane's handle.
    LaneKeys& keys;
    RunValue<uint32_t> key_row{this};

    // The live intervals.
    // How many intervals of width are live, and the points at input_ts.
    RunValue<int64_t> live{this};
    FlexVector<Live>& instants = NewForRun<FlexVector<Live>>();
    // A min-heap on end.
    FlexVector<Live>& ends = NewForRun<FlexVector<Live>>();

    // The aggregates' states.
    // `stride` words a group: the tree's nodes, then slots.
    TreeStates& states = NewForRun<TreeStates>();
    RunValue<uint32_t> slots{this};
    // Free slots, zeroed.
    FlexVector<uint32_t>& free_slots = NewForRun<FlexVector<uint32_t>>();
    // The intervals ended since the batch's last aggregation; then, while
    // aggregating, those still live.
    FlexVector<Range>& ranges = NewForRun<FlexVector<Range>>();
    // The slots merged into the tree's nodes, or into and out of deltas.
    FlexVector<GroupMerge>& merges = NewForRun<FlexVector<GroupMerge>>();
    FlexVector<GroupMerge>& subtracts = NewForRun<FlexVector<GroupMerge>>();
    // By aggregate.
    RunEach<SeenBytes>& seen_bytes = NewForRun<RunEach<SeenBytes>>();

    // The output segments.
    // At most kMaxBatchRows completed segments, reused after each yield.
    // Active intervals remain in the heap until their ends are reached.
    RunValue<uint32_t> segments{this};
    RunValue<uint32_t> segment_capacity{this};
    // The segments' columns, written straight into the buffers the batch
    // served holds: taken as its first segment is emitted.
    BoundsColumns& bounds = NewForRun<BoundsColumns>();
    ColumnBuffer& group_buffer = NewForRun<ColumnBuffer>();
    RunValue<uint32_t*> segment_groups{this, nullptr};
    FlexVector<uint32_t>& segment_key_rows = NewForRun<FlexVector<uint32_t>>();
    // By aggregate, the buffer the batch being served has its values in.
    RunEach<ColumnBuffer>& outputs = NewForRun<RunEach<ColumnBuffer>>();
    RowBatch& served_keys = NewForRun<RowBatch>();

    // The input rows added since the last aggregation (all from the input of
    // this call), and their slots. An error can leave them unaggregated.
    FlexVector<uint32_t>& rows = NewForRun<FlexVector<uint32_t>>();
    FlexVector<uint32_t>& row_slots = NewForRun<FlexVector<uint32_t>>();

    // Scratch for one call.
    AggregateInputLoader& input = NewScratch<AggregateInputLoader>();
    // The tree's pushes and the groups finalized, written by each call.
    FlexVector<GroupMerge>& pushes = NewScratch<FlexVector<GroupMerge>>();
    FlexVector<uint32_t>& groups = NewScratch<FlexVector<uint32_t>>();
  };

  void AddInterval(State&, uint32_t row, int64_t start, int64_t end) const;
  uint32_t TakeSlot(State&) const;
  // Aggregates the batch, publishes any completed segments, or
  // propagates an error. `in` is the input batch, if any.
  OpResult Yield(RowBatch&, State&, OpResult result, const RowBatch* in) const;
  bool Apply(State&, const RowBatch* in) const;
  GroupStates States(State&, uint32_t i, bool nulls) const;
  bool AggregateDeltas(State&) const;
  void AggregateTree(State&, bool* overflow) const;

  // Completes the last input timestamp and sweeps to time. Passing the maximum
  // timestamp drains a group. False means a full output batch; retrying
  // resumes at the first segment which has not yet been emitted.
  bool Advance(State&, int64_t time) const;
  void Expire(State&, int64_t end) const;
  void End(State&, const Live&) const;
  bool Emit(State&, int64_t ts, int64_t dur) const;
  void GrowSegments(State&) const;
  void TakeSegmentBuffers(State&) const;

  IntervalFlattenSpec spec_;
  // Whether the input has PER columns.
  bool keyed_;
  // By aggregate of the spec.
  std::vector<std::unique_ptr<AggregateFunction>> functions_;
  std::vector<uint32_t> offsets_;
  uint32_t stride_ = 0;
  // Whether every function can subtract, so AggregateDeltas may be used.
  bool subtract_ = false;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_INTERVAL_FLATTEN_H_
