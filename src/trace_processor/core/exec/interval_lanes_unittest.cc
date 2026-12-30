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

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/hash_aggregate.h"
#include "src/trace_processor/core/exec/interval_lanes.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

using Result = LaneBatch::Result;

// A batch of ts, dur, key and group number columns. A dur of `kNull` is null.
constexpr int64_t kNull = std::numeric_limits<int64_t>::min();
RowBatch Batch(Context& context,
               std::initializer_list<int64_t> ts,
               std::initializer_list<int64_t> dur,
               std::initializer_list<int64_t> keys,
               std::initializer_list<uint32_t> groups) {
  ChunkBits valid =
      ChunkBits::CreateWithSize(static_cast<uint32_t>(dur.size()), true);
  for (uint32_t i = 0; i < dur.size(); ++i) {
    if (dur.begin()[i] == kNull) {
      valid.clear(i);
    }
  }
  RowBatch batch;
  test::AddCopy<int64_t>(context, {ts.begin(), ts.end()}, nullptr, &batch);
  test::AddCopy<int64_t>(context, {dur.begin(), dur.end()}, &valid, &batch);
  test::AddCopy<int64_t>(context, {keys.begin(), keys.end()}, nullptr, &batch);
  test::AddCopy<uint32_t>(context, {groups.begin(), groups.end()}, nullptr,
                          &batch);
  batch.SetRowCount(static_cast<uint32_t>(ts.size()));
  return batch;
}

IntervalLaneSpec Spec() {
  IntervalLaneSpec spec;
  spec.ts_column = 0;
  spec.dur_column = 1;
  spec.key_columns = {2};
  spec.group_column = 3;
  return spec;
}

TEST(LaneBatchTest, ReadsEachKindOfRow) {
  IntervalLaneSpec spec = Spec();
  Context context;
  RowBatch batch =
      Batch(context, {10, 0, 5, 10, std::numeric_limits<int64_t>::max()},
            {5, 0, kNull, -1, 1}, {0, 0, 0, 0, 0}, {0, 0, 0, 0, 0});
  IntervalInputName name{"OP", "operand", 2};
  LaneBatch lanes(batch, spec, /*lanes=*/nullptr);
  int64_t start;
  int64_t end;
  ASSERT_EQ(lanes.Read(0, &start, &end), Result::kOk);
  EXPECT_EQ(start, 10);
  EXPECT_EQ(end, 15);
  ASSERT_EQ(lanes.Read(1, &start, &end), Result::kOk);
  EXPECT_EQ(end, 0);
  EXPECT_EQ(lanes.Read(2, &start, &end), Result::kSkip);
  EXPECT_EQ(lanes.Read(3, &start, &end), Result::kNegative);
  EXPECT_THAT(LaneBatch::ErrorOf(Result::kNegative, name).message(),
              testing::HasSubstr("OP: operand 2 has a row whose ts or dur"));
  EXPECT_EQ(lanes.Read(4, &start, &end), Result::kOverflow);
  EXPECT_THAT(LaneBatch::ErrorOf(Result::kOverflow, name).message(),
              testing::HasSubstr("integer overflow"));
}

std::vector<uint32_t> Lanes(LaneReader& reader,
                            const RowBatch& batch,
                            GroupTable* shared) {
  EXPECT_TRUE(reader.Start(batch, shared).ok());
  LaneBatch lanes = reader.batch();
  std::vector<uint32_t> out;
  for (uint32_t row = 0; row < batch.size(); ++row) {
    out.push_back(lanes.lane(row));
  }
  return out;
}

// Without a LaneReader, lanes are the input's group numbers. With one,
// inputs sharing a table agree on each key's number, also for a lane spanning
// two batches.
TEST(LaneReaderTest, NumbersLanes) {
  IntervalLaneSpec spec = Spec();
  Context context;
  RowBatch own = Batch(context, {0, 0}, {1, 1}, {7, 3}, {0, 1});
  LaneBatch lanes(own, spec, /*lanes=*/nullptr);
  EXPECT_EQ(lanes.lane(0), 0u);
  EXPECT_EQ(lanes.lane(1), 1u);

  GroupTable table;
  LaneReader a(spec, {"OP", "a"});
  LaneReader b(spec, {"OP", "b"});
  EXPECT_THAT(
      Lanes(a, Batch(context, {0, 0, 0}, {1, 1, 1}, {7, 7, 3}, {0, 0, 1}),
            &table),
      testing::ElementsAre(0, 0, 1));
  EXPECT_THAT(Lanes(a, Batch(context, {0, 0}, {1, 1}, {3, 9}, {1, 2}), &table),
              testing::ElementsAre(1, 2));
  EXPECT_THAT(
      Lanes(b, Batch(context, {0, 0, 0}, {1, 1, 1}, {9, 4, 7}, {0, 1, 2}),
            &table),
      testing::ElementsAre(2, 3, 0));
}

// A lane's keys stay readable after the next batch is held if carried.
TEST(LaneKeysTest, CarriesTheOpenLane) {
  Context context;
  std::vector<uint32_t> key_columns = {2};
  LaneKeys keys(key_columns);
  RowBatch first = Batch(context, {0, 0}, {1, 1}, {7, 3}, {0, 1});
  ASSERT_TRUE(keys.Hold(first, context).ok());
  uint32_t open = keys.Of(1);
  keys.Carry(open);
  RowBatch second = Batch(context, {0}, {1}, {9}, {2});
  ASSERT_TRUE(keys.Hold(second, context).ok());
  std::vector<uint32_t> handles = {LaneKeys::kCarried, keys.Of(0)};
  RowBatch out;
  keys.Gather(&out, handles, context);
  EXPECT_THAT(test::ReadColumn<int64_t>(out, 0), testing::ElementsAre(3, 9));
}

}  // namespace

namespace {

// An input row: ts, lane key and close value.
struct Event {
  std::optional<int64_t> ts;
  int64_t key = 0;
  std::optional<int64_t> close;
};

// An output row: ts, lane key and dur.
using Out = std::tuple<std::optional<int64_t>, int64_t, std::optional<int64_t>>;

// Input columns: ts, key, close, group number.
IntervalsFromEventsSpec MakeEventsSpec(bool keyed, bool closes) {
  IntervalsFromEventsSpec spec;
  spec.ts_column = 0;
  if (keyed) {
    spec.group_column = 3;
  }
  if (closes) {
    spec.close_column = 2;
  }
  return spec;
}

struct Output {
  std::vector<Out> rows;
  std::optional<std::string> error;
};

// Runs `op` over `input` in batches of `chunk` rows, each in buffers of its
// own. If `keep_odd`, each batch keeps only its odd rows.
Output RunOp(const IntervalsFromEvents& op,
             base::Span<const Event> input,
             uint32_t chunk,
             bool keep_odd) {
  Context context;
  OperatorState* state = op.MakeState(context);
  Output run;
  RowBatch in, out;
  auto collect = [&] {
    if (!out.size()) {
      return;
    }
    EXPECT_EQ(out.column_count(), 5u);
    auto ts = test::ReadNullableColumn<int64_t>(out, 0);
    auto keys = test::ReadColumn<int64_t>(out, 1);
    auto durs = test::ReadNullableColumn<int64_t>(out, 4);
    for (uint32_t row = 0; row < out.size(); ++row) {
      run.rows.emplace_back(ts[row], keys[row], durs[row]);
    }
  };
  uint32_t groups = 0;
  std::optional<int64_t> last_key;
  for (size_t at = 0; at < input.size(); at += chunk) {
    auto count =
        static_cast<uint32_t>(std::min<size_t>(chunk, input.size() - at));
    std::vector<int64_t> ts(count), key(count), close(count);
    std::vector<uint32_t> group(count);
    auto ts_valid = ChunkBits::CreateWithSize(count);
    auto close_valid = ChunkBits::CreateWithSize(count);
    for (uint32_t row = 0; row < count; ++row) {
      const Event& e = input[at + row];
      ts_valid.change(row, e.ts.has_value());
      ts[row] = e.ts.value_or(0);
      key[row] = e.key;
      close_valid.change(row, e.close.has_value());
      close[row] = e.close.value_or(0);
      if (key[row] != last_key) {
        last_key = key[row];
        ++groups;
      }
      group[row] = groups - 1;
    }
    in.Reset();
    test::AddCopy(context, base::MakeSpan(ts), &ts_valid, &in);
    test::AddCopy(context, base::MakeSpan(key), nullptr, &in);
    test::AddCopy(context, base::MakeSpan(close), &close_valid, &in);
    test::AddCopy(context, base::MakeSpan(group), nullptr, &in);
    in.SetRowCount(count);
    if (keep_odd) {
      std::vector<uint32_t> odd;
      for (uint32_t row = 1; row < count; row += 2) {
        odd.push_back(row);
      }
      in.mutable_selection().Keep({odd.data(), odd.data() + odd.size()});
    }
    OpResult result = op.Execute(in, out, *state);
    if (result == OpResult::kError) {
      run.error = context.error().message();
      return run;
    }
    EXPECT_EQ(result, OpResult::kNeedMoreInput);
    collect();
  }
  EXPECT_EQ(op.Finish(out, *state), OpResult::kNeedMoreInput);
  collect();
  return run;
}

TEST(IntervalsFromEventsTest, ReadsOnlyTheRowsKept) {
  IntervalsFromEvents op(MakeEventsSpec(/*keyed=*/true, /*closes=*/true));
  std::vector<Event> input;
  for (int64_t i = 0; i < 10; ++i) {
    input.push_back({i, i / 6, 100});
  }
  // Rows 1, 3, 5 of lane 0 and 7, 9 of lane 1, in batches of four.
  Output run = RunOp(op, input, 4, /*keep_odd=*/true);
  EXPECT_EQ(run.rows,
            (std::vector<Out>{
                {1, 0, 2}, {3, 0, 2}, {5, 0, 95}, {7, 1, 2}, {9, 1, 91}}));
}

TEST(IntervalsFromEventsTest, ARunStartsAfresh) {
  IntervalsFromEvents op(MakeEventsSpec(/*keyed=*/false, /*closes=*/false));
  Context context;
  OperatorState* state = op.MakeState(context);
  std::vector<int64_t> ts = {1, 3};
  for (int i = 0; i < 2; ++i) {
    test::NewRun(context);
    RowBatch in, out;
    test::AddCopy(context, base::MakeSpan(ts), nullptr, &in);
    in.SetRowCount(2);
    // The first run ends before its batch is output.
    EXPECT_EQ(op.Execute(in, out, *state), OpResult::kNeedMoreInput);
    EXPECT_EQ(out.size(), 0u);
  }
  RowBatch out;
  EXPECT_EQ(op.Finish(out, *state), OpResult::kNeedMoreInput);
  EXPECT_EQ(test::ReadColumn<int64_t>(out, 1), (std::vector<int64_t>{2, -1}));
}

}  // namespace

namespace {

struct OverlapRow {
  std::optional<int64_t> ts;
  std::optional<int64_t> dur;
  uint32_t lane = 0;
};

class IntervalKeyOverlappingTest : public ::testing::Test {
 protected:
  IntervalKeyOverlappingTest() : op_(Lanes()) {
    state_ = op_.MakeState(context_);
  }

  static IntervalLaneSpec Lanes() {
    IntervalLaneSpec lanes;
    lanes.ts_column = 0;
    lanes.dur_column = 1;
    lanes.key_columns = {2};
    lanes.group_column = 2;
    return lanes;
  }

  // The keys of `rows` in a new run, fed `chunk` rows at a time.
  std::vector<std::optional<int64_t>> Keys(std::vector<OverlapRow> rows,
                                           size_t chunk) {
    test::NewRun(context_);
    std::vector<std::optional<int64_t>> keys;
    for (size_t at = 0; at < rows.size(); at += chunk) {
      size_t count = std::min(chunk, rows.size() - at);
      std::vector<int64_t> ts;
      std::vector<int64_t> dur;
      std::vector<uint32_t> lanes;
      ChunkBits has_ts;
      ChunkBits has_dur;
      for (size_t i = at; i < at + count; ++i) {
        ts.push_back(rows[i].ts.value_or(0));
        dur.push_back(rows[i].dur.value_or(0));
        lanes.push_back(rows[i].lane);
        has_ts.set_if(i - at, rows[i].ts.has_value());
        has_dur.set_if(i - at, rows[i].dur.has_value());
      }
      RowBatch batch;
      test::AddCopy(context_, base::MakeSpan(ts), &has_ts, &batch);
      test::AddCopy(context_, base::MakeSpan(dur), &has_dur, &batch);
      test::AddCopy(context_, base::MakeSpan(lanes), nullptr, &batch);
      batch.SetRowCount(static_cast<uint32_t>(count));
      if (!op_.Process(batch, *state_)) {
        return {};
      }
      for (std::optional<int64_t> key :
           test::ReadNullableColumn<int64_t>(batch, 3)) {
        keys.push_back(key);
      }
    }
    return keys;
  }

  Context context_;
  IntervalKeyOverlapping op_;
  OperatorState* state_;
};

TEST_F(IntervalKeyOverlappingTest, OverlappingAndAbuttingShareAKey) {
  EXPECT_THAT(Keys({{0, 10}, {5, 2}, {10, 5}, {16, 1}}, kMaxBatchRows),
              testing::ElementsAre(0, 0, 0, 1));
}

TEST_F(IntervalKeyOverlappingTest, LongIntervalBridgesShorterOnes) {
  EXPECT_THAT(
      Keys({{0, 100}, {1, 1}, {50, 1}, {100, 0}, {101, 0}}, kMaxBatchRows),
      testing::ElementsAre(0, 0, 0, 0, 1));
}

TEST_F(IntervalKeyOverlappingTest, LanesNeverShareAKey) {
  EXPECT_THAT(Keys({{0, 10, 7}, {5, 10, 7}, {5, 10, 3}}, kMaxBatchRows),
              testing::ElementsAre(0, 0, 1));
}

TEST_F(IntervalKeyOverlappingTest, RowsWithoutBoundsHaveNoKey) {
  EXPECT_THAT(Keys({{std::nullopt, 5}, {0, 10}, {3, std::nullopt}, {10, 1}},
                   kMaxBatchRows),
              testing::ElementsAre(std::nullopt, 0, std::nullopt, 0));
}

TEST_F(IntervalKeyOverlappingTest, NegativeBoundsFail) {
  Keys({{0, -1}}, kMaxBatchRows);
  EXPECT_THAT(
      context_.error().message(),
      testing::HasSubstr("INTERVAL KEY OVERLAPPING: the input has a row whose "
                         "ts or dur is below zero"));
  EXPECT_THAT(Keys({{0, 1}}, kMaxBatchRows), testing::ElementsAre(0));
}

TEST_F(IntervalKeyOverlappingTest, MatchesTheDefinitionAcrossBatchSizes) {
  std::vector<OverlapRow> rows;
  uint64_t rand = 42;
  for (uint32_t lane = 0; lane < 20; ++lane) {
    int64_t ts = 0;
    for (uint32_t i = 0; i < 250; ++i) {
      rand = rand * 6364136223846793005u + 1442695040888963407u;
      ts += static_cast<int64_t>((rand >> 33) % 8);
      rows.push_back({ts, static_cast<int64_t>((rand >> 20) % 10), lane});
    }
  }
  // A row starts a span unless an earlier one of its lane reaches it.
  std::vector<std::optional<int64_t>> expected;
  int64_t key = -1;
  for (size_t i = 0; i < rows.size(); ++i) {
    bool reached = false;
    for (size_t j = 0; j < i && !reached; ++j) {
      reached = rows[j].lane == rows[i].lane &&
                *rows[j].ts + *rows[j].dur >= *rows[i].ts;
    }
    key += reached ? 0 : 1;
    expected.push_back(key);
  }
  for (size_t chunk : {size_t{1}, size_t{13}, size_t{kMaxBatchRows}}) {
    EXPECT_EQ(Keys(rows, chunk), expected) << chunk;
  }
}

}  // namespace

namespace {

// Rows of Int64 columns, served in batches of at most kMaxBatchRows.
class RowsSource final : public Source {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  explicit RowsSource(std::vector<std::vector<int64_t>> rows)
      : rows_(std::move(rows)) {
    columns_.resize(rows_.empty() ? 0 : rows_[0].size());
    for (const auto& row : rows_) {
      for (size_t c = 0; c < row.size(); ++c) {
        columns_[c].push_back(row[c]);
      }
    }
  }

  OperatorState* MakeState(Context& context) const override {
    return context.NewState<State>();
  }
  void Rewind(OperatorState& state) const override {
    state.Cast<State>().emitted = 0;
  }
  bool GetData(RowBatch& out, OperatorState& state) const override {
    State& s = state.Cast<State>();
    auto total = static_cast<uint32_t>(rows_.size());
    if (s.emitted == total) {
      return false;
    }
    uint32_t count = std::min(kMaxBatchRows, total - s.emitted);
    out.Reset();
    for (const auto& column : columns_) {
      out.AddBorrowedColumn(ColumnView::Reference(
          StorageType{Int64{}}, column.data(), nullptr, s.emitted));
    }
    out.SetRowCount(count);
    s.emitted += count;
    return true;
  }

 private:
  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}
    uint32_t emitted = 0;
  };
  std::vector<std::vector<int64_t>> rows_;
  std::vector<std::vector<int64_t>> columns_;
};

// ts, dur, key, value.
using Row = std::
    tuple<int64_t, int64_t, std::optional<int64_t>, std::optional<int64_t>>;

// Input columns: ts, dur, key, value, group number. Background columns: ts,
// dur, value.
IntervalFillGapsSpec MakeFillGapsSpec(uint32_t background, bool keyed) {
  IntervalFillGapsSpec spec;
  spec.input.ts_column = 0;
  spec.input.dur_column = 1;
  if (keyed) {
    spec.input.key_columns = {2};
    spec.input.group_column = 4;
  }
  spec.background.pipeline = background;
  spec.background.lanes.ts_column = 0;
  spec.background.lanes.dur_column = 1;
  spec.background.retained_columns = {2};
  constexpr uint32_t kNone = IntervalFillGapsSpec::Output::kNone;
  spec.outputs = {{0, kNone, StorageType{Int64{}}, "ts"},
                  {1, kNone, StorageType{Int64{}}, "dur"},
                  {2, kNone, StorageType{Int64{}}, "key"},
                  {3, 0, StorageType{Int64{}}, "value"}};
  return spec;
}

// The operator, streaming its background in as lowering plans it, and the
// Context it runs in.
class Fill {
 public:
  Fill(const Source& background, bool keyed)
      : op_(MakeFillGapsSpec(test::AddStream(arena_, pipelines_, background),
                             keyed)) {
    context_.SetPipelines(&pipelines_);
  }

  const IntervalFillGaps& op() const { return op_; }
  Context& context() { return context_; }

 private:
  ObjectArena arena_;
  Pipelines pipelines_;
  IntervalFillGaps op_;
  Context context_;
};

// Runs `op` over `input` split into batches of `chunk` rows, and returns every
// output row. Each batch is copied into its own buffers. The input must be
// grouped by key and sorted by ts within each key.
std::vector<Row> RunFill(
    Context& context,
    const IntervalFillGaps& op,
    OperatorState& state,
    base::Span<const std::vector<std::optional<int64_t>>> input,
    uint32_t chunk) {
  RowBatch in, out;
  std::vector<Row> rows;
  uint32_t groups = 0;
  std::optional<int64_t> last_key;
  auto collect = [&] {
    EXPECT_LE(out.size(), kMaxBatchRows);
    auto keys = test::ReadNullableColumn<int64_t>(out, 2);
    auto values = test::ReadNullableColumn<int64_t>(out, 3);
    auto starts = test::ReadNullableColumn<int64_t>(out, 0);
    for (uint32_t row = 0; row < out.size(); ++row) {
      rows.emplace_back(starts[row].value_or(-100), out.Value<int64_t>(1, row),
                        keys[row], values[row]);
    }
  };
  for (size_t at = 0; at < input.size(); at += chunk) {
    auto count =
        static_cast<uint32_t>(std::min<size_t>(chunk, input.size() - at));
    std::vector<int64_t> ts(count), dur(count), key(count), value(count);
    std::vector<uint32_t> group(count);
    auto ts_valid = ChunkBits::CreateWithSize(count);
    for (uint32_t row = 0; row < count; ++row) {
      const auto& r = input[at + row];
      ts_valid.change(row, r[0].has_value());
      ts[row] = r[0].value_or(0);
      dur[row] = *r[1];
      key[row] = *r[2];
      value[row] = *r[3];
      if (key[row] != last_key) {
        last_key = key[row];
        ++groups;
      }
      group[row] = groups - 1;
    }
    in.Reset();
    test::AddCopy(context, base::MakeSpan(ts), &ts_valid, &in);
    test::AddCopy(context, base::MakeSpan(dur), nullptr, &in);
    test::AddCopy(context, base::MakeSpan(key), nullptr, &in);
    test::AddCopy(context, base::MakeSpan(value), nullptr, &in);
    test::AddCopy(context, base::MakeSpan(group), nullptr, &in);
    in.SetRowCount(count);
    OpResult result;
    do {
      result = op.Execute(in, out, state);
      EXPECT_NE(result, OpResult::kError) << state.context().error().message();
      collect();
    } while (result == OpResult::kHaveMoreOutput);
  }
  OpResult result;
  do {
    result = op.Finish(out, state);
    EXPECT_NE(result, OpResult::kError) << state.context().error().message();
    collect();
  } while (result == OpResult::kHaveMoreOutput);
  std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
    return std::tie(std::get<0>(a), std::get<2>(a), std::get<1>(a)) <
           std::tie(std::get<0>(b), std::get<2>(b), std::get<1>(b));
  });
  return rows;
}

TEST(IntervalFillGapsTest, FillsEveryLaneAcrossBatches) {
  // More gaps per lane than fit in one output batch, so the operator has to
  // output them over several calls. Lane keys must survive the input buffers
  // being refilled.
  constexpr int64_t kSpans = kMaxBatchRows + 3;
  RowsSource background({{0, 4 * kSpans, 7}});
  Fill fill(background, /*keyed=*/true);
  const IntervalFillGaps& op = fill.op();

  std::vector<std::vector<std::optional<int64_t>>> input;
  std::vector<Row> expected;
  for (int64_t lane : {10, 11}) {
    for (int64_t i = 0; i < kSpans; ++i) {
      input.push_back({4 * i, 1, lane, i});
      expected.emplace_back(4 * i, 1, lane, i);
      expected.emplace_back(4 * i + 1, 3, lane, 7);
    }
  }
  // A lane whose only row has no bounds covers nothing, so it is filled whole.
  input.push_back({std::nullopt, 5, 12, 0});
  expected.emplace_back(-100, 5, 12, 0);
  expected.emplace_back(0, 4 * kSpans, 12, 7);
  std::sort(expected.begin(), expected.end(), [](const Row& a, const Row& b) {
    return std::tie(std::get<0>(a), std::get<2>(a), std::get<1>(a)) <
           std::tie(std::get<0>(b), std::get<2>(b), std::get<1>(b));
  });

  auto state = op.MakeState(fill.context());
  for (uint32_t chunk : {1u, 17u, kMaxBatchRows}) {
    SCOPED_TRACE(chunk);
    test::NewRun(state->context());
    EXPECT_EQ(RunFill(fill.context(), op, *state, input, chunk), expected);
  }
}

TEST(IntervalFillGapsTest, OverlappingRowsCoverTheirUnion) {
  RowsSource background({{0, 100, 7}});
  Fill fill(background, /*keyed=*/false);
  const IntervalFillGaps& op = fill.op();
  auto state = op.MakeState(fill.context());
  // Some rows overlap and some touch. Together they cover [10, 30) and
  // [50, 60).
  std::vector<std::vector<std::optional<int64_t>>> input = {
      {10, 10, 0, 3}, {12, 3, 0, 4}, {20, 10, 0, 2}, {50, 10, 0, 1}};
  std::vector<Row> rows = RunFill(fill.context(), op, *state, input, 2);
  EXPECT_EQ(rows, (std::vector<Row>{{0, 10, std::nullopt, 7},
                                    {10, 10, 0, 3},
                                    {12, 3, 0, 4},
                                    {20, 10, 0, 2},
                                    {30, 20, std::nullopt, 7},
                                    {50, 10, 0, 1},
                                    {60, 40, std::nullopt, 7}}));
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
