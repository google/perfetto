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
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/exec/tree_accumulate.h"
#include "src/trace_processor/core/exec/tree_order.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

AggregateCall Sum(uint32_t column) {
  return test::IntAggregate("SUM", column);
}

// Emits id, parent id and a value, in whatever order the rows were given.
class RowSource final : public Source {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  // `order` is the order the rows are emitted in, which is not the order they
  // are numbered in.
  RowSource(std::vector<int64_t> parents,
            std::vector<int64_t> values,
            uint32_t chunk_rows,
            std::vector<uint32_t> order = {})
      : parents_(std::move(parents)),
        values_(std::move(values)),
        chunk_rows_(chunk_rows),
        order_(std::move(order)) {
    if (order_.empty()) {
      for (uint32_t i = 0; i < parents_.size(); ++i) {
        order_.push_back(i);
      }
    }
  }

  OperatorState* MakeState(Context& context) const override {
    auto state = context.NewState<State>();
    return state;
  }
  void Rewind(OperatorState& state) const override {
    state.Cast<State>().offset = 0;
  }

  bool GetData(RowBatch& out, OperatorState& state) const override {
    State& s = state.Cast<State>();
    auto total = static_cast<uint32_t>(parents_.size());
    if (s.offset == total) {
      return false;
    }
    uint32_t count = std::min(chunk_rows_, total - s.offset);
    s.ids.resize(count);
    s.parents.resize(count);
    s.values.resize(count);
    s.validity = BitVector::CreateWithSize(count);
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t row = order_[s.offset + i];
      s.ids[i] = row;
      s.values[i] = values_[row];
      s.parents[i] = parents_[row] < 0 ? 0 : parents_[row];
      if (parents_[row] >= 0) {
        s.validity.set(i);
      }
    }
    out.Reset();
    test::AddCopy(s.context(), base::MakeSpan(s.ids), nullptr, &out);
    test::AddCopy(s.context(), base::MakeSpan(s.parents), &s.validity, &out);
    test::AddCopy(s.context(), base::MakeSpan(s.values), nullptr, &out);
    out.SetRowCount(count);
    s.offset += count;
    return true;
  }

 private:
  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}
    uint32_t offset = 0;
    std::vector<int64_t>& ids = NewForState<std::vector<int64_t>>();
    std::vector<int64_t>& parents = NewForState<std::vector<int64_t>>();
    std::vector<int64_t>& values = NewForState<std::vector<int64_t>>();
    BitVector& validity = NewForState<BitVector>();
  };

  std::vector<int64_t> parents_;
  std::vector<int64_t> values_;
  uint32_t chunk_rows_;
  std::vector<uint32_t> order_;
};

// The two folds written out directly: up sums everything below a node, down
// sums everything above it.
std::vector<int64_t> ReferenceUp(base::Span<const int64_t> parent,
                                 base::Span<const int64_t> value) {
  std::vector<int64_t> totals(parent.size(), 0);
  for (size_t row = 0; row < parent.size(); ++row) {
    for (int64_t walk = static_cast<int64_t>(row); walk >= 0;
         walk = parent[static_cast<size_t>(walk)]) {
      totals[static_cast<size_t>(walk)] += value[row];
    }
  }
  return totals;
}

std::vector<int64_t> ReferenceDown(base::Span<const int64_t> parent,
                                   base::Span<const int64_t> value) {
  std::vector<int64_t> totals(parent.size(), 0);
  for (size_t row = 0; row < parent.size(); ++row) {
    for (int64_t walk = static_cast<int64_t>(row); walk >= 0;
         walk = parent[static_cast<size_t>(walk)]) {
      totals[row] += value[static_cast<size_t>(walk)];
    }
  }
  return totals;
}

// Runs the whole pipeline, returning the totals by id and the number of
// batches produced.
struct Result {
  std::vector<int64_t> totals;
  uint32_t batches = 0;
};

Result Accumulate(std::vector<int64_t> parent,
                  std::vector<int64_t> value,
                  uint32_t chunk_rows,
                  bool up,
                  std::vector<uint32_t> order = {},
                  bool already_ordered = false) {
  ObjectArena arena;
  size_t rows = parent.size();
  RowSource source(std::move(parent), std::move(value), chunk_rows,
                   std::move(order));
  // Ids become node numbers before anything else sees them.
  FlexVector<Pipeline::Step> number;
  number.push_back(arena.New<TreeNumberNodes>(0u, 1u, "TREE"));
  FlexVector<Pipeline::Step> accumulate;
  if (up) {
    accumulate.push_back(
        arena.New<TreeAccumulateUp>(TreeAccumulateSpec{3, 4, {Sum(2)}}));
  } else {
    accumulate.push_back(
        arena.New<TreeAccumulateDown>(TreeAccumulateSpec{3, 4, {Sum(2)}}));
  }
  Result result;
  result.totals.assign(rows, 0);
  auto read = [&result](const RowBatch& batch) {
    ++result.batches;
    std::vector<int64_t> ids = test::ReadColumn<int64_t>(batch, 0);
    std::vector<int64_t> totals = test::ReadColumn<int64_t>(batch, 5);
    for (uint32_t row = 0; row < batch.size(); ++row) {
      result.totals[static_cast<size_t>(ids[row])] = totals[row];
    }
  };
  base::Status status;
  if (up && !already_ordered) {
    // Child first holds every row, so ends the pipeline numbering them.
    test::AfterBreaker run(source, std::move(number),
                           arena.New<TreeChildFirst>(3u, 4u, "TREE"),
                           std::move(accumulate));
    status = run.Drain(read);
  } else {
    FlexVector<Pipeline::Step> ops = std::move(number);
    if (!already_ordered) {
      ops.push_back(arena.New<TreeParentFirst>(3u, 4u, "TREE"));
    }
    for (auto& step : accumulate) {
      ops.push_back(std::move(step));
    }
    Context context;
    Pipeline pipeline(source, std::move(ops));
    OperatorState* state = pipeline.MakeState(context);
    RowBatch batch;
    while (pipeline.GetData(batch, *state)) {
      read(batch);
    }
    status = state->context().error();
  }
  EXPECT_TRUE(status.ok()) << status.message();
  return result;
}

TEST(TreeAccumulateTest, ChildFirstDoesNotRequireDfsPostOrder) {
  // The two leaves arrive before either of their parents, interleaving the
  // subtrees. Run without an ordering step to preserve this exact order,
  // including when the pending totals must survive a batch boundary.
  for (uint32_t chunk : {1u, 2u, 5u}) {
    EXPECT_THAT(Accumulate({-1, 0, 0, 1, 2}, {1, 2, 3, 4, 5}, chunk,
                           /*up=*/true, {3, 4, 1, 2, 0},
                           /*already_ordered=*/true)
                    .totals,
                ::testing::ElementsAre(15, 6, 8, 4, 5))
        << "chunk " << chunk;
  }
}

// One batch of node, parent and value columns; `valid` null if no value is.
RowBatch Batch(base::Span<const uint32_t> nodes,
               base::Span<const uint32_t> parents,
               base::Span<const int64_t> values,
               const BitVector* valid = nullptr) {
  RowBatch in;
  in.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Uint32{}}, nodes.data()));
  in.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Uint32{}}, parents.data()));
  in.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Int64{}}, values.data(), valid));
  in.SetRowCount(static_cast<uint32_t>(nodes.size()));
  return in;
}

TEST(TreeAccumulateTest, IntegerOverflowIsReported) {
  // Rows are child first for up and parent first for down.
  std::vector<uint32_t> up_nodes = {1, 0};
  std::vector<uint32_t> up_parents = {0, kNoNode};
  std::vector<uint32_t> down_nodes = {0, 1};
  std::vector<uint32_t> down_parents = {kNoNode, 0};
  std::vector<int64_t> values = {std::numeric_limits<int64_t>::max(), 1};
  Context context;
  RowBatch out;

  TreeAccumulateDown down({0, 1, {Sum(2)}});
  OperatorState* down_state = down.MakeState(context);
  RowBatch in = Batch(down_nodes, down_parents, values);
  EXPECT_FALSE(test::ProcessCopy(down, in, out, *down_state));
  EXPECT_THAT(down_state->context().error().message(),
              testing::HasSubstr("overflow"));

  TreeAccumulateUp up({0, 1, {Sum(2)}});
  OperatorState* up_state = up.MakeState(context);
  in = Batch(up_nodes, up_parents, values);
  EXPECT_FALSE(test::ProcessCopy(up, in, out, *up_state));
  EXPECT_THAT(up_state->context().error().message(),
              testing::HasSubstr("overflow"));
  values[0] = 1;
  test::NewRun(up_state->context());
  EXPECT_TRUE(test::ProcessCopy(up, in, out, *up_state));
  EXPECT_TRUE(up_state->context().error().ok());
}

TEST(TreeAccumulateTest, SiblingsKeepTheirOwnValues) {
  // Down, both children of the root add its values to their own.
  ObjectArena arena;
  AggregateCall least = test::Percentile(2, 0, &arena);
  AggregateCall most = test::Percentile(2, 1, &arena);
  std::vector<uint32_t> nodes = {0, 1, 2, 3};
  std::vector<uint32_t> parents = {kNoNode, 0, 0, 1};
  std::vector<int64_t> values = {5, 9, 2, 7};
  Context context;
  TreeAccumulateDown down({0, 1, {least, most}});
  OperatorState* state = down.MakeState(context);
  RowBatch out;
  RowBatch in = Batch(nodes, parents, values, nullptr);
  ASSERT_TRUE(test::ProcessCopy(down, in, out, *state));
  EXPECT_THAT(test::ReadNullableColumn<int64_t>(out, 3),
              ::testing::ElementsAre(5, 5, 2, 5));
  EXPECT_THAT(test::ReadNullableColumn<int64_t>(out, 4),
              ::testing::ElementsAre(5, 9, 5, 9));
}

TEST(TreeAccumulateTest, NullsAreSkipped) {
  // A root with no value and two children, in both directions. An aggregate
  // over only nulls is null.
  AggregateCall min = test::IntAggregate("MIN", 2);
  AggregateCall max = test::IntAggregate("MAX", 2);
  std::vector<uint32_t> up_nodes = {1, 2, 0};
  std::vector<uint32_t> up_parents = {0, 0, kNoNode};
  std::vector<int64_t> up_values = {-3, 4, 0};
  BitVector up_valid = BitVector::CreateWithSize(3);
  up_valid.set(0);
  up_valid.set(1);
  Context context;
  TreeAccumulateUp up({0, 1, {min, max}});
  OperatorState* up_state = up.MakeState(context);
  RowBatch out;
  RowBatch in = Batch(up_nodes, up_parents, up_values, &up_valid);
  ASSERT_TRUE(test::ProcessCopy(up, in, out, *up_state));
  EXPECT_THAT(test::ReadNullableColumn<int64_t>(out, 3),
              ::testing::ElementsAre(-3, 4, -3));
  EXPECT_THAT(test::ReadNullableColumn<int64_t>(out, 4),
              ::testing::ElementsAre(-3, 4, 4));

  std::vector<uint32_t> down_nodes = {0, 1, 2};
  std::vector<uint32_t> down_parents = {kNoNode, 0, 0};
  std::vector<int64_t> down_values = {0, -3, 4};
  BitVector down_valid = BitVector::CreateWithSize(3);
  down_valid.set(1);
  down_valid.set(2);
  TreeAccumulateDown down({0, 1, {min, max, Sum(2)}});
  OperatorState* down_state = down.MakeState(context);
  in = Batch(down_nodes, down_parents, down_values, &down_valid);
  ASSERT_TRUE(test::ProcessCopy(down, in, out, *down_state));
  EXPECT_THAT(test::ReadNullableColumn<int64_t>(out, 3),
              ::testing::ElementsAre(std::nullopt, -3, 4));
  EXPECT_THAT(test::ReadNullableColumn<int64_t>(out, 4),
              ::testing::ElementsAre(std::nullopt, -3, 4));
  EXPECT_THAT(test::ReadNullableColumn<int64_t>(out, 5),
              ::testing::ElementsAre(std::nullopt, -3, 4));
}

TEST(TreeAccumulateTest, NullsFirstMetInALaterBatchKeepEarlierValues) {
  // Children with values, then a root with none.
  std::vector<uint32_t> children = {1, 2};
  std::vector<uint32_t> to_root = {0, 0};
  std::vector<int64_t> child_values = {3, 4};
  std::vector<uint32_t> root = {0};
  std::vector<uint32_t> no_parent = {kNoNode};
  std::vector<int64_t> root_value = {99};
  BitVector none = BitVector::CreateWithSize(1);
  Context context;
  TreeAccumulateUp op({0, 1, {Sum(2)}});
  OperatorState* state = op.MakeState(context);
  RowBatch out;
  RowBatch first = Batch(children, to_root, child_values);
  ASSERT_TRUE(test::ProcessCopy(op, first, out, *state));
  RowBatch second = Batch(root, no_parent, root_value, &none);
  ASSERT_TRUE(test::ProcessCopy(op, second, out, *state));
  EXPECT_THAT(test::ReadNullableColumn<int64_t>(out, 3),
              ::testing::ElementsAre(7));
}

std::vector<int64_t> RandomParents(std::mt19937& rng, uint32_t rows) {
  std::vector<int64_t> parent(rows, -1);
  for (uint32_t i = 1; i < rows; ++i) {
    if (std::uniform_int_distribution<int>(0, 3)(rng) == 0) {
      continue;
    }
    parent[i] = std::uniform_int_distribution<int64_t>(0, i - 1)(rng);
  }
  return parent;
}

// Compares against a direct implementation on random forests. Covers:
//  - Rows in order, and shuffled so the ordering operators have to buffer
//    them.
//  - Batches of one row and larger.
//  - Inputs larger than one row store chunk, so an output batch reads rows
//    from more than one chunk.
TEST(TreeAccumulateTest, MatchesTheDefinitions) {
  std::mt19937 rng(11);
  struct Case {
    uint32_t rows;
    uint32_t chunk_rows;
  };
  for (Case c : {Case{1, 1}, Case{300, 1}, Case{300, 7}, Case{300, 64},
                 Case{kMaxBatchRows * 2 + 137, 512}}) {
    std::vector<int64_t> parent = RandomParents(rng, c.rows);
    std::vector<int64_t> value(c.rows);
    for (uint32_t i = 0; i < c.rows; ++i) {
      value[i] = std::uniform_int_distribution<int64_t>(-50, 50)(rng);
    }
    std::vector<uint32_t> shuffled(c.rows);
    for (uint32_t i = 0; i < c.rows; ++i) {
      shuffled[i] = i;
    }
    std::shuffle(shuffled.begin(), shuffled.end(), rng);
    for (const std::vector<uint32_t>& order :
         {std::vector<uint32_t>{}, shuffled}) {
      EXPECT_EQ(
          Accumulate(parent, value, c.chunk_rows, /*up=*/true, order).totals,
          ReferenceUp(parent, value))
          << c.rows << " rows in " << c.chunk_rows;
      EXPECT_EQ(
          Accumulate(parent, value, c.chunk_rows, /*up=*/false, order).totals,
          ReferenceDown(parent, value))
          << c.rows << " rows in " << c.chunk_rows;
    }
  }
}

}  // namespace

namespace {

// Emits id, parent id and a key, `chunk_rows` rows at a time.
class KeyedRows final : public Source {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  KeyedRows(std::vector<int64_t> parents,
            std::vector<int64_t> keys,
            uint32_t chunk_rows)
      : parents_(std::move(parents)),
        keys_(std::move(keys)),
        chunk_rows_(chunk_rows) {}

  OperatorState* MakeState(Context& context) const override {
    auto state = context.NewState<State>();
    return state;
  }
  void Rewind(OperatorState& state) const override {
    state.Cast<State>().offset = 0;
  }

  bool GetData(RowBatch& out, OperatorState& state) const override {
    State& s = state.Cast<State>();
    auto total = static_cast<uint32_t>(parents_.size());
    if (s.offset == total) {
      return false;
    }
    uint32_t count = std::min(chunk_rows_, total - s.offset);
    s.ids.resize(count);
    s.parents.resize(count);
    s.keys.resize(count);
    s.validity = BitVector::CreateWithSize(count);
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t row = s.offset + i;
      s.ids[i] = row;
      s.keys[i] = keys_[row];
      s.parents[i] = std::max<int64_t>(parents_[row], 0);
      if (parents_[row] >= 0) {
        s.validity.set(i);
      }
    }
    out.Reset();
    test::AddCopy(s.context(), base::MakeSpan(s.ids), nullptr, &out);
    test::AddCopy(s.context(), base::MakeSpan(s.parents), &s.validity, &out);
    test::AddCopy(s.context(), base::MakeSpan(s.keys), nullptr, &out);
    out.SetRowCount(count);
    s.offset += count;
    return true;
  }

 private:
  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}
    uint32_t offset = 0;
    std::vector<int64_t>& ids = NewForState<std::vector<int64_t>>();
    std::vector<int64_t>& parents = NewForState<std::vector<int64_t>>();
    std::vector<int64_t>& keys = NewForState<std::vector<int64_t>>();
    BitVector& validity = NewForState<BitVector>();
  };

  std::vector<int64_t> parents_;
  std::vector<int64_t> keys_;
  uint32_t chunk_rows_;
};

struct Paths {
  std::vector<int64_t> keys;
  std::vector<std::optional<int64_t>> parent_keys;
};

Paths KeyPaths(std::vector<int64_t> parents,
               std::vector<int64_t> keys,
               uint32_t chunk_rows) {
  ObjectArena arena;
  size_t rows = parents.size();
  KeyedRows source(std::move(parents), std::move(keys), chunk_rows);
  FlexVector<Pipeline::Step> ops;
  ops.push_back(arena.New<TreeNumberNodes>(0u, 1u, "TREE"));
  ops.push_back(arena.New<TreeParentFirst>(3u, 4u, "TREE"));
  ops.push_back(arena.New<TreeKeyPaths>(TreeKeyPathsSpec{3, 4, {2}}));
  Pipeline pipeline(source, std::move(ops));

  Context context;
  OperatorState* state = pipeline.MakeState(context);
  RowBatch batch;
  Paths result;
  result.keys.assign(rows, -1);
  result.parent_keys.assign(rows, std::nullopt);
  while (pipeline.GetData(batch, *state)) {
    FlatColumnReader<int64_t> ids(batch, 0);
    FlatColumnReader<int64_t> path(batch, 5);
    FlatColumnReader<int64_t> parent_path(batch, 6);
    for (uint32_t row = 0; row < batch.size(); ++row) {
      int64_t id = 0;
      int64_t value = 0;
      EXPECT_TRUE(ids.Read(row, &id));
      EXPECT_TRUE(path.Read(row, &value));
      result.keys[static_cast<size_t>(id)] = value;
      if (parent_path.Read(row, &value)) {
        result.parent_keys[static_cast<size_t>(id)] = value;
      }
    }
  }
  EXPECT_TRUE(state->context().error().ok())
      << state->context().error().message();
  return result;
}

constexpr int64_t kRoot = -1;

TEST(TreeKeyPathsTest, CousinsWithSamePathShareAKey) {
  // Two 1 nodes under the root, and a 2 under each.
  Paths paths = KeyPaths({kRoot, 0, 0, 1, 2}, {0, 1, 1, 2, 2}, 2048);
  EXPECT_THAT(paths.keys, ::testing::ElementsAre(0, 1, 1, 2, 2));
  EXPECT_THAT(paths.parent_keys,
              ::testing::ElementsAre(std::nullopt, 0, 0, 1, 1));
}

TEST(TreeKeyPathsTest, SameKeyUnderDifferentPathsDiffers) {
  // 7 under 1 and 7 under 2.
  Paths paths = KeyPaths({kRoot, 0, 0, 1, 2}, {0, 1, 2, 7, 7}, 2048);
  EXPECT_NE(paths.keys[3], paths.keys[4]);
  EXPECT_THAT(paths.parent_keys,
              ::testing::ElementsAre(std::nullopt, paths.keys[0], paths.keys[0],
                                     paths.keys[1], paths.keys[2]));
}

TEST(TreeKeyPathsTest, RootsAreKeyedByTheirColumns) {
  Paths paths = KeyPaths({kRoot, kRoot, kRoot}, {5, 6, 5}, 2048);
  EXPECT_THAT(paths.keys, ::testing::ElementsAre(0, 1, 0));
  EXPECT_THAT(paths.parent_keys,
              ::testing::ElementsAre(std::nullopt, std::nullopt, std::nullopt));
}

TEST(TreeKeyPathsTest, ChainWithinABatchAndAcrossBatches) {
  // Every row's parent is the row before, so each must wait for the last.
  std::vector<int64_t> parents{kRoot};
  std::vector<int64_t> keys{0};
  for (int64_t i = 1; i < 5000; ++i) {
    parents.push_back(i - 1);
    keys.push_back(i % 3);
  }
  for (uint32_t chunk_rows : {1u, 7u, 2048u}) {
    Paths paths = KeyPaths(parents, keys, chunk_rows);
    for (uint32_t i = 0; i < keys.size(); ++i) {
      ASSERT_EQ(paths.keys[i], i);
      if (i > 0) {
        ASSERT_EQ(paths.parent_keys[i], i - 1);
      }
    }
  }
}

TEST(TreeKeyPathsTest, MatchesTheDefinitionAcrossBatchSizes) {
  std::vector<int64_t> parents{kRoot, kRoot};
  std::vector<int64_t> keys{0, 1};
  uint64_t rand = 42;
  for (uint32_t i = 2; i < 6000; ++i) {
    rand = rand * 6364136223846793005u + 1442695040888963407u;
    parents.push_back(static_cast<int64_t>((rand >> 33) % i));
    keys.push_back(static_cast<int64_t>((rand >> 20) % 3));
  }

  base::FlatHashMapV2<std::pair<int64_t, int64_t>, int64_t> numbers;
  std::vector<int64_t> expected;
  for (size_t i = 0; i < parents.size(); ++i) {
    int64_t parent = parents[i] < 0 ? -1 : expected[size_t(parents[i])];
    auto [number, inserted] = numbers.Insert(std::make_pair(parent, keys[i]),
                                             int64_t(numbers.size()));
    expected.push_back(*number);
  }

  for (uint32_t chunk_rows : {1u, 13u, 2048u}) {
    EXPECT_EQ(KeyPaths(parents, keys, chunk_rows).keys, expected);
  }
}

}  // namespace

namespace {

using Kind = GraphTreeSpec::Kind;
using Column = std::vector<std::optional<int64_t>>;

// Emits nullable Int64 columns, a fixed number of rows at a time.
class ColumnsSource final : public Source {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  explicit ColumnsSource(std::vector<Column> columns, uint32_t chunk_rows = 3)
      : columns_(std::move(columns)), chunk_rows_(chunk_rows) {}

  OperatorState* MakeState(Context& context) const override {
    auto state = context.NewState<State>();
    return state;
  }
  void Rewind(OperatorState& state) const override {
    state.Cast<State>().offset = 0;
  }

  bool GetData(RowBatch& out, OperatorState& state) const override {
    State& s = state.Cast<State>();
    auto total = static_cast<uint32_t>(columns_.front().size());
    if (s.offset == total) {
      return false;
    }
    uint32_t count = std::min(chunk_rows_, total - s.offset);
    out.Reset();
    for (const Column& column : columns_) {
      std::vector<int64_t> values(count);
      BitVector present = BitVector::CreateWithSize(count, true);
      for (uint32_t row = 0; row < count; ++row) {
        const std::optional<int64_t>& value = column[s.offset + row];
        values[row] = value.value_or(0);
        present.change(row, value.has_value());
      }
      test::AddCopy(s.context(), base::MakeSpan(values), &present, &out);
    }
    out.SetRowCount(count);
    s.offset += count;
    return true;
  }

 private:
  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}
    uint32_t offset = 0;
  };

  std::vector<Column> columns_;
  uint32_t chunk_rows_;
};

// A row out: the node's id and payload, its parent's id, and the row numbers.
struct Row {
  int64_t id;
  int64_t payload;
  std::optional<int64_t> parent;
  uint32_t number;
  uint32_t parent_number;

  bool operator==(const Row& o) const {
    return id == o.id && payload == o.payload && parent == o.parent &&
           number == o.number && parent_number == o.parent_number;
  }
};

std::ostream& operator<<(std::ostream& os, const Row& r) {
  os << "{" << r.id << ", " << r.payload << ", ";
  if (r.parent) {
    os << *r.parent;
  } else {
    os << "null";
  }
  return os << ", " << r.number << ", " << r.parent_number << "}";
}

class GraphTreeTest : public ::testing::Test {
 protected:
  // Nodes are (id, payload) and edges are (source, target).
  void SetGraph(Column ids,
                Column payloads,
                Column sources,
                Column targets,
                Column seeds) {
    nodes_ = arena_.New<ColumnsSource>(
        std::vector<Column>{std::move(ids), std::move(payloads)});
    edges_ = arena_.New<ColumnsSource>(
        std::vector<Column>{std::move(sources), std::move(targets)});
    seeds_ = arena_.New<ColumnsSource>(std::vector<Column>{std::move(seeds)});
  }

  // A tree streaming its inputs in, as lowering plans them, and the Context
  // it runs in.
  struct Planned {
    std::unique_ptr<Pipelines> pipelines;
    std::unique_ptr<Context> context;
    const GraphTree* tree = nullptr;

    const GraphTree* operator->() const { return tree; }
    const GraphTree& operator*() const { return *tree; }
  };

  Planned Make(Kind kind,
               GraphTreeSpec::TargetOrder target_order =
                   GraphTreeSpec::TargetOrder::kNone) const {
    Planned planned;
    planned.pipelines = std::make_unique<Pipelines>();
    GraphTreeSpec spec;
    spec.kind = kind;
    spec.nodes = test::AddStream(arena_, *planned.pipelines, *nodes_);
    spec.node_column = 0;
    spec.retained_columns = {0, 1};
    spec.edges = test::AddStream(arena_, *planned.pipelines, *edges_);
    spec.source_column = 0;
    spec.target_column = 1;
    spec.target_order = target_order;
    spec.seeds = test::AddStream(arena_, *planned.pipelines, *seeds_);
    spec.seed_column = 0;
    planned.context = std::make_unique<Context>();
    planned.context->SetPipelines(planned.pipelines.get());
    planned.tree = arena_.New<GraphTree>(std::move(spec));
    return planned;
  }

  static std::vector<Row> Drain(const GraphTree& tree,
                                OperatorState& state,
                                base::Status* status = nullptr) {
    std::vector<Row> rows;
    RowBatch batch;
    while (tree.GetData(batch, state)) {
      EXPECT_EQ(batch.column_count(), 5u);
      for (uint32_t row = 0; row < batch.size(); ++row) {
        Row r;
        r.id = batch.Value<int64_t>(0, row);
        r.payload = batch.Value<int64_t>(1, row);
        if (batch.IsValid(2, row)) {
          r.parent = batch.Value<int64_t>(2, row);
        }
        r.number = batch.Value<uint32_t>(3, row);
        r.parent_number = batch.Value<uint32_t>(4, row);
        rows.push_back(r);
      }
    }
    if (status) {
      *status = state.context().error();
    } else {
      EXPECT_TRUE(state.context().error().ok())
          << state.context().error().message();
    }
    return rows;
  }

  std::vector<Row> Run(Kind kind,
                       base::Status* status = nullptr,
                       GraphTreeSpec::TargetOrder target_order =
                           GraphTreeSpec::TargetOrder::kNone) const {
    auto tree = Make(kind, target_order);
    auto state = tree->MakeState(*tree.context);
    return Drain(*tree, *state, status);
  }

  // 3 -> 7, 1 -> 5, 9 -> 1, 7 -> 1, 5 -> 7, 1 -> 3, in that order, with the
  // nodes not in order of id.
  void SetExample(Column seeds) {
    SetGraph({7, 1, 9, 5, 3}, {70, 10, 90, 50, 30}, {3, 1, 9, 7, 5, 1},
             {7, 5, 1, 1, 7, 3}, std::move(seeds));
  }

  // Owns the sources, pipelines and trees, so is declared first.
  mutable ObjectArena arena_;
  const ColumnsSource* nodes_ = nullptr;
  const ColumnsSource* edges_ = nullptr;
  const ColumnsSource* seeds_ = nullptr;
};

// 1 -> 5 arrives before 1 -> 3, so 5 is searched first and is 7's parent.
TEST_F(GraphTreeTest, BfsFollowsEdgesInTheOrderTheyArrive) {
  SetExample({1});
  EXPECT_THAT(Run(GraphTreeSpec::Bfs{}),
              ::testing::ElementsAre(Row{1, 10, std::nullopt, 0, kNoNode},
                                     Row{5, 50, 1, 1, 0}, Row{3, 30, 1, 2, 0},
                                     Row{7, 70, 5, 3, 1}));
}

TEST_F(GraphTreeTest, DominatorEverySeedIsARoot) {
  SetExample({9, 1});
  EXPECT_THAT(Run(GraphTreeSpec::Dominator{}),
              ::testing::ElementsAre(Row{9, 90, std::nullopt, 0, kNoNode},
                                     Row{1, 10, std::nullopt, 1, kNoNode},
                                     Row{5, 50, 1, 2, 1}, Row{7, 70, 1, 3, 1},
                                     Row{3, 30, 1, 4, 1}));
}

TEST_F(GraphTreeTest, IgnoresEdgesAndSeedsNamingNoNode) {
  SetGraph({1, 2}, {10, 20}, {1, std::nullopt, 1, 4}, {4, 2, 2, 2},
           {std::nullopt, 8, 1, 1});
  EXPECT_THAT(Run(GraphTreeSpec::Bfs{}),
              ::testing::ElementsAre(Row{1, 10, std::nullopt, 0, kNoNode},
                                     Row{2, 20, 1, 1, 0}));
}

TEST_F(GraphTreeTest, TwoNodesWithOneIdFail) {
  SetGraph({1, 2, 1}, {10, 20, 30}, {1}, {2}, {1});
  base::Status status;
  EXPECT_TRUE(Run(GraphTreeSpec::Dominator{}, &status).empty());
  EXPECT_THAT(
      status.message(),
      ::testing::HasSubstr("GRAPH DOMINATOR TREE: two nodes have the id 1"));
}

TEST_F(GraphTreeTest, ManyBatchesAndRewind) {
  constexpr int64_t kNodes = 5000;
  Column ids;
  Column payloads;
  Column sources;
  Column targets;
  for (int64_t i = kNodes; i-- > 0;) {
    ids.emplace_back(i);
    payloads.emplace_back(i * 10);
    if (i > 0) {
      sources.emplace_back(i - 1);
      targets.emplace_back(i);
    }
  }
  SetGraph(std::move(ids), std::move(payloads), std::move(sources),
           std::move(targets), {0});
  auto tree = Make(GraphTreeSpec::Dfs{});
  auto state = tree->MakeState(*tree.context);
  for (int run = 0; run < 2; ++run) {
    std::vector<Row> rows = Drain(*tree, *state);
    ASSERT_EQ(rows.size(), static_cast<size_t>(kNodes));
    for (uint32_t i = 1; i < kNodes; ++i) {
      ASSERT_EQ(rows[i], (Row{i, i * 10, i - 1, i, i - 1}));
    }
    Restart(*tree, *state);
  }
}

TEST_F(GraphTreeTest, TargetOrderSortsOutgoingEdgesForContiguousAndSparseIds) {
  // Non-contiguous IDs: 1 -> 5 arrives before 1 -> 3.
  SetExample({1});
  EXPECT_THAT(Run(GraphTreeSpec::Bfs{}, nullptr,
                  GraphTreeSpec::TargetOrder::kAscending),
              ::testing::ElementsAre(Row{1, 10, std::nullopt, 0, kNoNode},
                                     Row{3, 30, 1, 1, 0}, Row{5, 50, 1, 2, 0},
                                     Row{7, 70, 3, 3, 1}));
  EXPECT_THAT(Run(GraphTreeSpec::Bfs{}, nullptr,
                  GraphTreeSpec::TargetOrder::kDescending),
              ::testing::ElementsAre(Row{1, 10, std::nullopt, 0, kNoNode},
                                     Row{5, 50, 1, 1, 0}, Row{3, 30, 1, 2, 0},
                                     Row{7, 70, 5, 3, 1}));

  // Contiguous IDs: 0 -> 2 arrives before 0 -> 1.
  SetGraph({0, 1, 2, 3}, {0, 10, 20, 30}, {0, 0, 1, 2}, {2, 1, 3, 3}, {0});
  EXPECT_THAT(Run(GraphTreeSpec::Bfs{}, nullptr,
                  GraphTreeSpec::TargetOrder::kAscending),
              ::testing::ElementsAre(Row{0, 0, std::nullopt, 0, kNoNode},
                                     Row{1, 10, 0, 1, 0}, Row{2, 20, 0, 2, 0},
                                     Row{3, 30, 1, 3, 1}));
  EXPECT_THAT(Run(GraphTreeSpec::Bfs{}, nullptr,
                  GraphTreeSpec::TargetOrder::kDescending),
              ::testing::ElementsAre(Row{0, 0, std::nullopt, 0, kNoNode},
                                     Row{2, 20, 0, 1, 0}, Row{1, 10, 0, 2, 0},
                                     Row{3, 30, 2, 3, 1}));
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
