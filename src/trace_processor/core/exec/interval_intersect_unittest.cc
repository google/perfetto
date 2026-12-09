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
#include "src/trace_processor/core/exec/interval_lanes.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <random>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/selection.h"
#include "src/trace_processor/core/exec/sink.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

using Row = std::vector<int64_t>;
using Table = std::vector<Row>;

// Emits a table of Int64 columns, a fixed number of rows at a time.
class TableSource final : public Source {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  static constexpr uint32_t kNoGroup = std::numeric_limits<uint32_t>::max();

  // `group_column`, if given, is emitted as the Uint32 group of a lane.
  TableSource(Table rows,
              uint32_t chunk_rows,
              uint32_t columns = 0,
              uint32_t group_column = kNoGroup)
      : rows_(std::move(rows)),
        columns_(rows_.empty() ? columns
                               : static_cast<uint32_t>(rows_.front().size())),
        chunk_rows_(chunk_rows),
        group_column_(group_column) {}

  uint32_t columns() const { return columns_; }

  OperatorState* MakeState(Context& context) const override {
    auto state = context.NewState<State>();
    return state;
  }
  void Rewind(OperatorState& state) const override {
    state.Cast<State>().offset = 0;
  }

  bool GetData(RowBatch& out, OperatorState& state) const override {
    State& s = state.Cast<State>();
    auto total = static_cast<uint32_t>(rows_.size());
    if (s.offset == total) {
      return false;
    }
    uint32_t count = std::min(chunk_rows_, total - s.offset);
    s.columns.assign(columns_, std::vector<int64_t>(count));
    for (uint32_t row = 0; row < count; ++row) {
      for (uint32_t c = 0; c < columns_; ++c) {
        s.columns[c][row] = rows_[s.offset + row][c];
      }
    }
    out.Reset();
    for (uint32_t c = 0; c < columns_; ++c) {
      if (c == group_column_) {
        s.groups.assign(s.columns[c].begin(), s.columns[c].end());
        test::AddCopy(s.context(), base::MakeSpan(s.groups), nullptr, &out);
      } else {
        test::AddCopy(s.context(), base::MakeSpan(s.columns[c]), nullptr, &out);
      }
    }
    out.SetRowCount(count);
    s.offset += count;
    return true;
  }

 private:
  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}
    uint32_t offset = 0;
    std::vector<std::vector<int64_t>>& columns =
        NewForState<std::vector<std::vector<int64_t>>>();
    std::vector<uint32_t>& groups = NewForState<std::vector<uint32_t>>();
  };

  Table rows_;
  uint32_t columns_;
  uint32_t chunk_rows_;
  uint32_t group_column_;
};

// An operand whose ts and dur are its first two columns, the rest being
// whatever the table carries along. Every column is retained.
struct Operand {
  explicit Operand(const TableSource& table) : source(&table) {
    spec.lanes.ts_column = 0;
    spec.lanes.dur_column = 1;
    for (uint32_t c = 0; c < table.columns(); ++c) {
      spec.retained_columns.push_back(c);
    }
  }
  Operand(const Operand& other) : Operand(*other.source) {}
  const TableSource* source;
  CollectedInputSpec spec;
};

// Drains `intersect` into rows of `ts, dur` followed by every column of every
// operand, sorted so a test does not depend on the order keys are found in.
Table Collect(const IntervalIntersect& intersect,
              OperatorState& state,
              base::Status* status = nullptr) {
  Table rows;
  RowBatch batch;
  while (intersect.GetData(batch, state)) {
    for (uint32_t row = 0; row < batch.size(); ++row) {
      Row out;
      for (uint32_t c = 0; c < batch.column_count(); ++c) {
        out.push_back(batch.Value<int64_t>(c, row));
      }
      rows.push_back(std::move(out));
    }
  }
  if (status) {
    *status = state.context().error();
  } else {
    EXPECT_TRUE(state.context().error().ok())
        << state.context().error().message();
  }
  std::sort(rows.begin(), rows.end());
  return rows;
}

// Streams each operand in, as lowering plans them, and intersects them.
Table Intersect(std::vector<Operand> operands, base::Status* status) {
  ObjectArena arena;
  Pipelines pipelines;
  std::vector<CollectedInputSpec> specs;
  for (Operand& operand : operands) {
    specs.push_back(std::move(operand.spec));
    specs.back().pipeline = test::AddStream(arena, pipelines, *operand.source);
  }
  IntervalIntersect intersect(std::move(specs));
  Context context;
  context.SetPipelines(&pipelines);
  OperatorState* state = intersect.MakeState(context);
  return Collect(intersect, *state, status);
}

TEST(IntervalIntersectTest, TwoOperandsMeetOverTheirSharedSpan) {
  // a: [0, 30)        [40, 50)
  // b:    [10, 20) [35, 45)
  TableSource a({{0, 30, 0}, {40, 10, 1}}, 8);
  TableSource b({{10, 10, 0}, {35, 10, 1}}, 8);

  EXPECT_THAT(Intersect({Operand(a), Operand(b)}, nullptr),
              ::testing::ElementsAre(Row{10, 10, 0, 30, 0, 10, 10, 0},
                                     Row{40, 5, 40, 10, 1, 35, 10, 1}));
}

TEST(IntervalIntersectTest, MoreRegionsThanABatchHolds) {
  // Each operand is read in many chunks and the regions come back in more
  // batches than one.
  constexpr uint32_t kRows = kMaxBatchRows + 100;
  Table a;
  Table b;
  for (uint32_t i = 0; i < kRows; ++i) {
    a.push_back({i * 10, 10, i});
    b.push_back({i * 10 + 5, 10, i});
  }
  TableSource source_a(std::move(a), 64);
  TableSource source_b(std::move(b), 64);

  Table rows = Intersect({Operand(source_a), Operand(source_b)}, nullptr);
  // Every row of a but the last meets the row of b starting inside it, and
  // every row of b but the last meets the row of a which follows.
  ASSERT_EQ(rows.size(), 2 * kRows - 1);
  EXPECT_EQ(rows.front(), (Row{5, 5, 0, 10, 0, 5, 10, 0}));
  EXPECT_EQ(rows.back(), (Row{(kRows - 1) * 10 + 5, 5, (kRows - 1) * 10, 10,
                              kRows - 1, (kRows - 1) * 10 + 5, 10, kRows - 1}));
}

// Adds to `out` every region where the rows of `operands` from `i` meet
// [start, end), the region of the rows before them, which are `row`.
void BruteForce(base::Span<const Table> operands,
                size_t i,
                int64_t start,
                int64_t end,
                Row* row,
                Table* out) {
  if (i == operands.size()) {
    out->push_back({start, end - start});
    out->back().insert(out->back().end(), row->begin(), row->end());
    return;
  }
  for (const Row& from : operands[i]) {
    int64_t s = from[0];
    int64_t e = s + from[1];
    bool met =
        i == 0 || (start == end ? s == e ? s == start : s <= start && start < e
                   : s == e     ? start <= s && s < end
                                : s < end && start < e);
    if (met) {
      size_t size = row->size();
      row->insert(row->end(), from.begin(), from.end());
      BruteForce(operands, i + 1, i == 0 ? s : std::max(start, s),
                 i == 0 ? e : std::min(end, e), row, out);
      row->resize(size);
    }
  }
}

Table BruteForce(base::Span<const Table> operands) {
  Table rows;
  Row row;
  BruteForce(operands, 0, 0, 0, &row, &rows);
  std::sort(rows.begin(), rows.end());
  return rows;
}

Table IntersectTables(base::Span<const Table> tables) {
  std::vector<std::unique_ptr<TableSource>> sources;
  std::vector<Operand> operands;
  for (const Table& table : tables) {
    sources.push_back(std::make_unique<TableSource>(table, 64));
    operands.emplace_back(*sources.back());
  }
  return Intersect(std::move(operands), nullptr);
}

TEST(IntervalIntersectTest, MatchesEveryCombination) {
  // Two to four operands, PER key or not, some keeping no columns, each lane
  // empty or of one shape: points, deep overlap, shallow overlap, or none
  // with ends touching or apart, with points and very long intervals among
  // them. One round in three has an operand large enough that a batch fills
  // midway through a region's overlaps.
  // Per shape, how far each start moves on and how long an interval is.
  constexpr uint32_t kStep[] = {3, 4, 12};
  constexpr uint32_t kWidth[] = {1, 400, 60, 21};
  std::minstd_rand rng(9);
  auto random = [&rng](uint32_t n) { return static_cast<int64_t>(rng() % n); };
  for (uint32_t round = 0; round < 300; ++round) {
    uint32_t count = 2 + round % 3;
    bool keyed = round % 2 == 1;
    int64_t keys = keyed ? 1 + random(3) : 1;
    std::vector<Table> tables(count);
    for (uint32_t i = 0; i < count; ++i) {
      bool large = round % 3 == 0 && i == 0;
      for (int64_t key = 0; key < keys; ++key) {
        int64_t size = large            ? kMaxBatchRows + 500
                       : random(4) == 0 ? 0
                                        : 1 + random(60);
        int64_t shape = random(4);
        int64_t ts = random(50);
        int64_t dur = 0;
        for (int64_t j = 0; j < size; ++j) {
          ts += shape == 3 ? dur + random(3) + (dur == 0 ? 1 : 0)
                           : random(kStep[shape]);
          dur = j == 0 && random(4) == 0 ? 100000
                : random(6) == 0         ? 0
                                         : random(kWidth[shape]);
          auto id = static_cast<int64_t>(tables[i].size());
          tables[i].push_back({ts, dur, key, id, key});
        }
      }
    }

    std::vector<std::unique_ptr<TableSource>> sources;
    std::vector<Operand> operands;
    operands.reserve(count);
    std::vector<bool> keeps;
    for (const Table& table : tables) {
      sources.push_back(std::make_unique<TableSource>(
          table, static_cast<uint32_t>(1 + random(100)), 5, 4));
      CollectedInputSpec& spec = operands.emplace_back(*sources.back()).spec;
      keeps.push_back(random(3) != 0);
      spec.retained_columns.clear();
      if (keeps.back()) {
        spec.retained_columns = {0, 1, 2, 3};
      }
      if (keyed) {
        spec.lanes.key_columns = {2};
        spec.lanes.group_column = 4;
      }
    }
    Table expected;
    for (int64_t key = 0; key < keys; ++key) {
      std::vector<Table> lanes(count);
      for (uint32_t i = 0; i < count; ++i) {
        for (const Row& row : tables[i]) {
          if (row[2] == key) {
            lanes[i].push_back({row.begin(), row.begin() + 4});
          }
        }
      }
      for (const Row& row : BruteForce(lanes)) {
        Row kept{row[0], row[1]};
        for (uint32_t i = 0; i < count; ++i) {
          if (keeps[i]) {
            kept.insert(kept.end(), row.begin() + 2 + i * 4,
                        row.begin() + 6 + i * 4);
          }
        }
        expected.push_back(std::move(kept));
      }
    }
    std::sort(expected.begin(), expected.end());
    ASSERT_EQ(Intersect(std::move(operands), nullptr), expected) << round;
  }
}

TEST(IntervalIntersectTest, GallopsToFewRegionsInALargeOperand) {
  // The large operand does not overlap itself, so it is swept rather than
  // merged, galloping to each region's start: onto its points, its touching
  // ends and its gaps.
  Table large;
  for (int64_t i = 0; i < 5000; ++i) {
    large.push_back({i * 10, i % 3 == 0 ? 0 : 10, i});
  }
  Table few;
  for (int64_t i = 0; i < 40; ++i) {
    few.push_back({i * 1230 + (i % 3 == 2 ? 5 : 0), i % 2 == 0 ? 0 : 15, i});
  }
  const Table operands[] = {few, large};
  EXPECT_EQ(IntersectTables(operands), BruteForce(operands));
}

TEST(IntervalIntersectTest, BatchFillsMidRegion) {
  // Each row of a meets more rows of b than a batch holds, both begun before
  // its start and starting inside it, so batches fill in both.
  constexpr int64_t kRows = kMaxBatchRows + 100;
  Table a = {{100, 100, 0}, {150, 100, 1}};
  Table b;
  for (int64_t i = 0; i < 2 * kRows; ++i) {
    b.push_back({(i < kRows ? 0 : 100) + i % 100, 1000, i});
  }
  std::sort(b.begin(), b.end());
  const Table operands[] = {a, b};
  EXPECT_EQ(IntersectTables(operands), BruteForce(operands));
}

TEST(IntervalIntersectTest, NonOverlappingOperandsMergedOrSwept) {
  // Operands which do not overlap themselves are merged when of a similar
  // size, and the larger swept when it is much larger.
  Table a;
  Table b;
  for (int64_t i = 0; i < 400; ++i) {
    a.push_back({i * 7, i % 5 == 0 ? 0 : 3, i});
    b.push_back({i * 5, i % 4 == 0 ? 0 : 5, i});
  }
  Table few(a.begin(), a.begin() + 20);
  const Table similar[] = {a, b};
  EXPECT_EQ(IntersectTables(similar), BruteForce(similar));
  const Table smaller[] = {few, b};
  EXPECT_EQ(IntersectTables(smaller), BruteForce(smaller));
  const Table three[] = {few, a, b};
  EXPECT_EQ(IntersectTables(three), BruteForce(three));
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
