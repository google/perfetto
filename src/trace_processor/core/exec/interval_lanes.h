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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_INTERVAL_LANES_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_INTERVAL_LANES_H_

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/type_set.h"
#include "perfetto/ext/base/utils.h"
#include "src/trace_processor/containers/interval_tree.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/row_store.h"
#include "src/trace_processor/core/util/flex_vector.h"

// The input stage shared by the interval operators. Each reads one or more
// interval inputs: rows with a ts and dur, grouped into lanes by PER columns
// and sorted by ts within each lane.

namespace perfetto::trace_processor::core::exec {

class GroupTable;
// Where an interval input's columns are. ts and dur are flat Int64. Rows are
// grouped by `key_columns`, numbered by `group_column` if there are any, and
// sorted by ts within each group.
struct IntervalLaneSpec {
  uint32_t ts_column = 0;
  uint32_t dur_column = 0;
  FlexVector<uint32_t> key_columns;
  uint32_t group_column = 0;
};

// Adds the columns a LaneBatch reads to `out`. A stage which outputs the keys
// reads those too.
inline void DescribeLaneReads(const IntervalLaneSpec& lanes, StepColumns* out) {
  out->reads.push_back(lanes.ts_column);
  out->reads.push_back(lanes.dur_column);
  if (!lanes.key_columns.empty()) {
    out->reads.push_back(lanes.group_column);
  }
}

// An interval input read whole, keeping `retained_columns` of each row, in
// this order. Any other column is read only for the intervals and is never
// buffered.
struct CollectedInputSpec {
  // The plan pipeline streaming it in (see Pipelines).
  uint32_t pipeline = 0;
  IntervalLaneSpec lanes;
  FlexVector<uint32_t> retained_columns;
};

// An interval input, as named in error messages: "<op>: <input> has ...".
// A non-zero `number` follows the input's name, as in "operand 2".
struct IntervalInputName {
  std::string_view op;
  std::string_view input;
  uint32_t number = 0;
};

// One batch of an event input: each row's lane and ts. Without a LaneReader,
// lanes are numbered by `group_column`; with one, `lanes` holds each row's
// lane.
class EventBatch {
 public:
  EventBatch(const RowBatch& batch,
             uint32_t ts_column,
             std::optional<uint32_t> group_column,
             const uint32_t* lanes)
      : ts_(batch, ts_column),
        indices_(batch.selection().prefix() ? nullptr
                                            : batch.selection().indices()),
        lanes_(lanes),
        keyed_(group_column.has_value()) {
    if (keyed_) {
      group_ = batch.column(*group_column);
    }
  }

  PERFETTO_ALWAYS_INLINE uint32_t lane(uint32_t row) const {
    if (!keyed_) {
      return 0;
    }
    return lanes_ ? lanes_[row]
                  : group_.At<uint32_t>(indices_ ? indices_[row] : row);
  }

  // Reads row `row`'s ts. False if it has none.
  PERFETTO_ALWAYS_INLINE bool ReadTs(uint32_t row, int64_t* ts) const {
    return ts_.Read(row, ts);
  }

 protected:
  FlatColumnReader<int64_t> ts_;
  const uint16_t* indices_;
  // A copy, so that it is not reloaded for every row.
  ColumnView group_;
  // The shared number of each row's lane, if a LaneReader numbered them.
  const uint32_t* lanes_;
  bool keyed_;
};

// One batch of an interval input: each row's lane and interval. Small, so
// callers keep it in a local while they loop over the rows.
class LaneBatch : public EventBatch {
 public:
  enum class Result { kOk, kSkip, kNegative, kOverflow };

  LaneBatch(const RowBatch& batch,
            const IntervalLaneSpec& spec,
            const uint32_t* lanes)
      : EventBatch(batch,
                   spec.ts_column,
                   spec.key_columns.empty()
                       ? std::nullopt
                       : std::make_optional(spec.group_column),
                   lanes),
        dur_(batch, spec.dur_column) {}

  // Reads row `row`'s interval [start, end). A row without a ts or dur is
  // kSkip. Error() describes the other failures.
  PERFETTO_ALWAYS_INLINE Result Read(uint32_t row,
                                     int64_t* start,
                                     int64_t* end) const {
    int64_t length;
    if (!ReadTs(row, start) || !dur_.Read(row, &length)) {
      return Result::kSkip;
    }
    if (PERFETTO_UNLIKELY(*start < 0 || length < 0)) {
      return Result::kNegative;
    }
    if (PERFETTO_UNLIKELY(!base::CheckedAdd(*start, length, end))) {
      return Result::kOverflow;
    }
    return Result::kOk;
  }

  // Why a row of input `name` could not be read. Static, so that callers'
  // LaneBatch locals do not escape into it.
  static base::Status ErrorOf(Result, const IntervalInputName& name);

 private:
  FlatColumnReader<int64_t> dur_;
};

// Numbers the lanes of an interval input's batches in a GroupTable, which
// several inputs can share so that they agree on each key's number.
class LaneReader {
 public:
  LaneReader(const IntervalLaneSpec& spec, IntervalInputName name)
      : spec_(&spec), name_(name) {}

  // Reads `in`, numbering its lanes in `shared` if given, and by group number
  // otherwise.
  base::Status Start(const RowBatch& in, GroupTable* shared);

  // The batch Start() was last given.
  LaneBatch batch() const {
    return LaneBatch(*batch_, *spec_, shared_ ? lanes_.data() : nullptr);
  }

  const IntervalInputName& name() const { return name_; }

  // Forgets the last lane read, for a new run.
  void Reset() { last_group_ = kNoGroup; }
  // Ends a run (see NewForRun()).
  void EndRun(uint64_t) { Reset(); }

 private:
  const IntervalLaneSpec* spec_;
  IntervalInputName name_;

  const RowBatch* batch_ = nullptr;
  bool shared_ = false;
  FlexVector<uint32_t> lanes_;
  // Group numbers count rows, so none is kNoGroup.
  static constexpr uint32_t kNoGroup = std::numeric_limits<uint32_t>::max();
  // The input's group number of the last row read, and its shared number.
  uint32_t last_group_ = kNoGroup;
  uint32_t last_lane_ = 0;

  // Scratch: the first row of each group in the batch, and their numbers.
  Selection firsts_;
  FlexVector<uint32_t> first_rows_;
  FlexVector<uint32_t> first_lanes_;
};

// An interval input read whole: its intervals in one vector, grouped by lane
// and sorted by start within each, and the rows they came from. Each
// interval's id is its row in rows(). Kept across runs to reuse memory.
class CollectedLanes {
 public:
  struct Lane {
    uint32_t number;
    base::Span<const Interval> intervals;
    // Whether no two intervals overlap. If so, they can be searched without
    // building a tree.
    bool nonoverlapping;
  };

  CollectedLanes(const CollectedInputSpec& input, IntervalInputName name)
      : input_(&input), reader_(input.lanes, name) {}

  // Reads every batch `input` streams in. Lanes are numbered in `shared` if
  // given, as LaneReader::Start() does, and by group number otherwise. Lanes
  // numbered at or above `limit` are dropped. The rows are held in buffers
  // from `context` where they are packed (see RowStore).
  base::Status Collect(PipelineUse& input,
                       Context& context,
                       GroupTable* shared,
                       uint32_t limit);

  uint32_t size() const { return static_cast<uint32_t>(ranges_.size()); }
  Lane lane(uint32_t i) const {
    const Range& range = ranges_[i];
    const Interval* data = intervals_.data();
    return {range.number,
            {data + range.begin, data + range.end},
            range.nonoverlapping};
  }
  // The index of the lane numbered `number`, if there is one.
  std::optional<uint32_t> Find(uint32_t number) const {
    auto it = std::lower_bound(
        by_number_.begin(), by_number_.end(), number,
        [](const NumberedRange& r, uint32_t n) { return r.number < n; });
    if (it == by_number_.end() || it->number != number) {
      return std::nullopt;
    }
    return it->index;
  }

  RowStore& rows() { return rows_; }
  const LaneReader& reader() const { return reader_; }

  void Clear();
  // Clear(), keeping at most `kept` bytes of each list for the next run.
  void EndRun(uint64_t kept);

 private:
  struct Range {
    uint32_t number;
    uint32_t begin;
    uint32_t end;
    bool nonoverlapping;
  };

  void Add(uint32_t number, const Interval& interval);

  const CollectedInputSpec* input_;
  LaneReader reader_;
  struct NumberedRange {
    uint32_t number;
    uint32_t index;
  };

  FlexVector<Interval> intervals_;
  FlexVector<Range> ranges_;
  // Each range's number and index, sorted by number.
  FlexVector<NumberedRange> by_number_;
  RowStore rows_;

  // Scratch: the part of a batch kept.
  RowBatch retained_;
};

// The PER values of the lanes of one input batch, for rows an operator makes
// for those lanes. Only one batch's keys are held, plus those of a lane still
// open from the batch before, so memory does not grow with the input.
class LaneKeys {
 public:
  // The handle of the open lane's keys after Hold().
  static constexpr uint32_t kCarried = 0;

  // `key_columns` must outlive this.
  explicit LaneKeys(base::Span<const uint32_t> key_columns)
      : key_columns_(key_columns) {}

  // Holds the keys of every row of `in`, after those carried by Carry().
  // Handles from before are invalid. Keys packed are held in buffers from
  // `context` (see RowStore).
  base::Status Hold(const RowBatch& in, Context& context);

  // The handle of the keys of row `row` of the batch held.
  uint32_t Of(uint32_t row) const { return first_ + row; }

  // Keeps the keys of `handle` through the next Hold(), as kCarried: a lane
  // still open at the end of a batch continues into the next.
  void Carry(uint32_t handle);

  // Copies the keys of `handles`, in order, into `out`.
  void Gather(RowBatch* out, base::Span<const uint32_t> handles, Context&);

  void Clear();
  // Clear(), keeping at most `kept` bytes of each list for the next run.
  void EndRun(uint64_t kept);

 private:
  base::Span<const uint32_t> key_columns_;
  RowStore rows_;
  RowBatch retained_;
  RowBatch carried_;
  uint32_t first_ = 0;
};

// The ts and dur columns of rows an interval operator makes, written straight
// into buffers taken from a Context.
class BoundsColumns {
 public:
  bool taken() const { return ts != nullptr; }
  void Take(Context&);
  // Adds the columns to `out` and gives it the buffers.
  void AddTo(RowBatch* out);
  // Adds one column to `out`, sharing its buffer, so it can be added again.
  void AddTsTo(RowBatch* out) const;
  void AddDurTo(RowBatch* out) const;
  void Clear();
  // Clear(), keeping at most `kept` bytes of each list for the next run.
  void EndRun(uint64_t kept);

  int64_t* ts = nullptr;
  int64_t* dur = nullptr;

 private:
  ColumnBuffer ts_buffer_;
  ColumnBuffer dur_buffer_;
};

struct IntervalsFromEventsSpec {
  // Flat Int64, sorted within each lane.
  uint32_t ts_column = 0;
  // Numbers each row's lane. Without one, all rows are in one lane.
  std::optional<uint32_t> group_column;
  // Flat Int64: where a lane's last event ends. Without one, it never ends.
  std::optional<uint32_t> close_column;
};

// Every input row with a dur to the next event in its lane. Each batch is held
// until the next row shows whether its last event is its lane's last.
class IntervalsFromEvents final : public Operator {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    out->keeps = StepColumns::KeepAll{};
    out->added = 1;
    out->reads.push_back(spec_.ts_column);
    if (spec_.group_column) {
      out->reads.push_back(*spec_.group_column);
    }
    if (spec_.close_column) {
      out->reads.push_back(*spec_.close_column);
    }
  }

  explicit IntervalsFromEvents(IntervalsFromEventsSpec spec)
      : spec_(std::move(spec)) {}

  OperatorState* MakeState(Context& context) const override;
  OpResult Execute(const RowBatch&, RowBatch&, OperatorState&) const override;
  OpResult Finish(RowBatch&, OperatorState&) const override;

 private:
  friend class PipelineFormatter;

  struct State;

  // The dur of the last event seen, as its lane's last.
  int64_t LastDur(const State&) const;

  // Outputs the batch held, with its dur column.
  void OutputHeld(RowBatch& out, State&) const;

  IntervalsFromEventsSpec spec_;
};

// Numbers each interval by the unbroken span of time it is part of: two
// intervals of a lane get the same number when they overlap or abut, directly
// or through others. Numbers are dense and given out in row order.
//
// The input must be grouped by the lane's keys and ordered by ts within each
// group. Input columns are preserved and one Int64 column is appended: the
// span's number, null for a row without a ts or dur.
class IntervalKeyOverlapping final : public Transform {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    DescribeLaneReads(lanes_, out);
    out->added = 1;
  }

  explicit IntervalKeyOverlapping(IntervalLaneSpec);

  OperatorState* MakeState(Context& context) const override;
  bool Process(RowBatch&, OperatorState&) const override;

 private:
  friend class PipelineFormatter;

  IntervalLaneSpec lanes_;
};

struct IntervalFillGapsSpec {
  // An output column. Input rows take its value from the input. Filler rows
  // take it from the first of these that applies:
  //  - the background column with the same name;
  //  - the lane's PER value, if it is a PER column;
  //  - null.
  struct Output {
    static constexpr uint32_t kNone = std::numeric_limits<uint32_t>::max();

    // Column index in the input.
    uint32_t input = 0;
    // Index in the background's retained columns, or kNone if it does not have
    // this column.
    uint32_t background = kNone;
    // Type of the null column used if no input batch was seen.
    StorageType fallback{Int64{}};
    // Column name, used in error messages.
    std::string name;
  };

  // The input.
  IntervalLaneSpec input;

  // The background, read whole before the input. Its key columns are either
  // none or those matching the input's, in the same order.
  CollectedInputSpec background;

  std::vector<Output> outputs;
};

// INTERVAL FILL GAPS. Outputs every input row unchanged. Also outputs a
// filler row for each part of the background that no input row in the same
// lane covers.
//
// A lane is the set of rows with the same PER values. There are two modes:
//  - The background has the PER columns, or there are no PER columns. Each
//    background row belongs to one lane. A lane with no input is filled
//    completely. Input in a lane the background does not have gets no
//    fillers.
//  - The background has no PER columns but the input does. Every input lane
//    is filled against the whole background. Fillers get the lane's PER
//    values.
//
// Background rows in the same lane may not overlap. Fillers never have zero
// duration. Output rows are in no particular order.
class IntervalFillGaps final : public Operator {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    out->keeps = StepColumns::KeepNone{};
    DescribeLaneReads(spec_.input, out);
    out->reads.append(spec_.input.key_columns);
    out->reads.append(input_columns_);
    out->added = static_cast<uint32_t>(spec_.outputs.size());
  }

  explicit IntervalFillGaps(IntervalFillGapsSpec);

  OperatorState* MakeState(Context& context) const override;
  OpResult Execute(const RowBatch&, RowBatch&, OperatorState&) const override;
  OpResult Finish(RowBatch&, OperatorState&) const override;

 private:
  friend class PipelineFormatter;

  struct State;

  // Where a filler takes an output column from.
  struct FillTs {};
  struct FillDur {};
  struct FillBackground {};
  struct FillLaneKey {};
  struct FillNull {};
  using FillerSource =
      base::TypeSet<FillTs, FillDur, FillBackground, FillLaneKey, FillNull>;
  struct FillerColumn {
    FillerSource source;
    // The background's retained column, or the index of the PER column.
    uint32_t index;
  };

  // Reads the background on first call. Returns false on error.
  bool EnsureBackgroundRead(State&) const;
  base::Status ReadBackground(State&) const;

  // Finds the gaps left by the rows of one input batch.
  base::Status Cover(const RowBatch&, State&) const;

  // Starts lane `lane`, whose first row is row `row` of the input batch.
  void StartLane(uint32_t lane, uint32_t row, State&) const;

  // Writes the next batch of filler rows to `out`.
  OpResult ServeFillers(RowBatch& out, State&) const;

  IntervalFillGapsSpec spec_;

  // Whether the input's lanes are filled against the whole background, and
  // so fillers take their PER values from the input.
  bool broadcast_;

  // Whether lanes are matched across the input and background by key.
  bool shared_;

  // The input column of each output, and where fillers take it from.
  FlexVector<uint32_t> input_columns_;
  FlexVector<FillerColumn> filler_columns_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_INTERVAL_LANES_H_
