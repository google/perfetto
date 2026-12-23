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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_TREE_ORDER_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_TREE_ORDER_H_

#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/murmur_hash.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/row_store.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {

// The parent of a root row.
inline constexpr uint32_t kNoNode = std::numeric_limits<uint32_t>::max();

// Appends node and parent-node Uint32 columns to a relation. Numbers are handed
// out densely from zero in order of first sighting.
//
// This is the only operator which has to know how a relation stores its ids:
// they can be of any width, and a filtered relation's ids are scattered over a
// wide range. Numbering them densely means an array indexed by node is the
// size of the input rather than of the table it was filtered from, and lets
// every operator downstream deal only in node numbers.
//
// A table scanned in row order with every parent an earlier row is the common
// case: the ids are the numbers, so nothing is looked up or checked.
class TreeNumberNodes final : public Transform {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    out->reads = {id_column_, parent_column_};
    out->added = 2;
  }

  TreeNumberNodes(uint32_t id_column,
                  uint32_t parent_column,
                  const char* stage);

  OperatorState* MakeState(Context& context) const override;
  bool Process(RowBatch&, OperatorState&) const override;

 private:
  friend class PipelineFormatter;

  struct Key {
    int64_t value;
    bool is_string;

    bool operator==(const Key& other) const {
      return value == other.value && is_string == other.is_string;
    }
  };
  struct KeyHash {
    size_t operator()(const Key& key) const {
      return static_cast<size_t>(
          base::MurmurHashCombine(key.value, key.is_string));
    }
  };
  // Where the two columns appended to the batch are written.
  struct Numbers {
    uint32_t* nodes;
    uint32_t* parent_nodes;
  };
  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}

    // The number of each id seen.
    // While the ids arriving are 0, 1, 2, ... they are already node numbers,
    // so both `id_to_node` and `numbers` stay empty. Once non-sequential
    // non-negative integer ids within kMaxDenseId arrive, `id_to_node` maps
    // each id to its first-sighting node number. Otherwise we fall back to
    // `numbers`.
    bool& dense = NewValue<bool>(true);
    bool& use_array = NewValue<bool>(true);
    uint32_t& numbered = NewValue<uint32_t>();
    FlexVector<uint32_t>& id_to_node = NewForRun<FlexVector<uint32_t>>();
    base::FlatHashMapV2<Key, uint32_t, KeyHash>& numbers =
        NewForRun<base::FlatHashMapV2<Key, uint32_t, KeyHash>>();
    // Which nodes have had a row of their own, to catch an id used twice.
    BitVector& has_row = NewForRun<BitVector>();

    // Scratch for one call: the batch's ids and parent ids, whatever type
    // they arrived as.
    FlexVector<Variant>& ids = NewScratch<FlexVector<Variant>>();
    FlexVector<Variant>& parents = NewScratch<FlexVector<Variant>>();
  };

  // Numbers a batch of a table scanned in row order whose parents all point
  // back, or returns false having changed nothing.
  bool NumberInOrder(const RowBatch&, uint32_t count, Numbers&, State&) const;
  // Fast path for flat integer ids/parents within kMaxDenseId, preserving
  // exact order of first sighting. Sets `*handled = true` if the batch was
  // processed (or failed).
  void NumberByIntArray(const RowBatch&,
                        uint32_t count,
                        Numbers&,
                        State&,
                        bool* handled) const;
  bool NumberByKey(const RowBatch&,
                   uint32_t count,
                   uint32_t first,
                   Numbers&,
                   State&) const;
  void MigrateToMap(State&) const;
  uint32_t Number(State&, const Variant& id) const;

  uint32_t id_column_;
  uint32_t parent_column_;
  const char* stage_;
};

// TREE ORDER CHILD FIRST: puts tree rows into an order where every child
// precedes its parent. A fold up a tree runs over this order.
//
// Subtrees may be interleaved: this does not guarantee DFS post-order, so a
// fold up keeps a value per node rather than a stack of the current path.
//
// A breaker: the first row out has to be a leaf, and no row is known to be a
// leaf until the input ends. Rows which arrived child first come back as they
// arrived; rows which arrived parent first are reversed; rows in neither
// order are sorted. Which of the three happens is found out from the rows,
// so the planner only needs to leave this out when it knows the input is
// already child first.
//
// The input columns are node numbers, which TreeNumberNodes produces. No
// column is added.
class TreeChildFirst final : public Breaker {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    out->reads = {node_column_, parent_column_};
  }
  void SetUnreadColumns(BitVector unread) override {
    unread_ = std::move(unread);
  }

  TreeChildFirst(uint32_t node_column,
                 uint32_t parent_column,
                 const char* stage);

 private:
  friend class PipelineFormatter;

  struct State : Breaker::State {
    explicit State(Context& context) : Breaker::State(context) {}

    // The rows, as they arrive.
    RowStore& rows = NewForRun<RowStore>();
    // The node and parent of each row in order of arrival: what a sort needs.
    FlexVector<uint32_t>& nodes = NewForRun<FlexVector<uint32_t>>();
    FlexVector<uint32_t>& parents = NewForRun<FlexVector<uint32_t>>();

    // What is known of the tree so far.
    // By node number.
    BitVector& has_row = NewForRun<BitVector>();
    uint32_t& nodes_seen = NewValue<uint32_t>();
    // Which orders the rows so far are still consistent with.
    bool& parent_first = NewValue<bool>(true);
    bool& child_first = NewValue<bool>(true);

    // The rows served.
    // The order to emit the rows in. Empty means in arrival order.
    FlexVector<uint32_t>& order = NewForRun<FlexVector<uint32_t>>();
    uint32_t& emitted = NewValue<uint32_t>();
  };

  Breaker::State* CreateState(Context& context) const override;
  bool Consume(const RowBatch& in, Breaker::State& state) const override;
  bool Finalize(Breaker::State& state) const override;
  bool Serve(RowBatch& out, Breaker::State& state) const override;

  bool Sort(State&) const;

  uint32_t node_column_;
  uint32_t parent_column_;
  const char* stage_;
  // Input columns no later step reads (see Operator::SetUnreadColumns).
  BitVector unread_;
};

// TREE ORDER PARENT FIRST: puts tree rows into an order where every parent
// precedes its children. A fold down a tree runs over this order.
//
// Not a breaker: a row can go out as soon as its parent has. Rows whose
// parent is already out stream straight through as views of their batch.
// Only a row arriving before its parent is held: retained and let go the
// moment the parent arrives, together with whatever is held under it. So the
// cost is proportional to how far out of order the input is, nothing for
// ordered input and everything for reversed input, and the planner never
// needs to know which. Rows once held stay retained until the next rewind.
//
// The order is parent first and nothing more: not a pre-order, so a fold
// down keeps a value per node rather than a path. The input columns are node
// numbers, which TreeNumberNodes produces. No column is added.
class TreeParentFirst final : public Operator {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    out->reads = {node_column_, parent_column_};
  }
  void SetUnreadColumns(BitVector unread) override {
    unread_ = std::move(unread);
  }

  TreeParentFirst(uint32_t node_column,
                  uint32_t parent_column,
                  const char* stage);

  OperatorState* MakeState(Context& context) const override;
  OpResult Execute(const RowBatch& in,
                   RowBatch& out,
                   OperatorState& state) const override;
  OpResult Finish(RowBatch& out, OperatorState& state) const override;

 private:
  friend class PipelineFormatter;

  struct State : OperatorState {
    explicit State(Context& c) : OperatorState(c) {}

    // What is known about each node number.
    struct Nodes {
      // The node's row is out, or is on its way out in `letting_go`.
      BitVector out;
      // The first row of `held` waiting on this node, or kNoNode.
      FlexVector<uint32_t> first_waiting;

      // Grows to at least `count` nodes, ahead of need.
      void Grow(uint32_t count);
      void Clear();
      void EndRun(uint64_t kept) {
        Empty(&out, kept);
        Empty(&first_waiting, kept);
      }
    };

    // Rows which arrived before their parent. Each knows its node and the
    // next row waiting on the same parent, which with `first_waiting` makes
    // a list per parent. A row let go stays here until none is waiting, or
    // the run ends.
    struct Waiting {
      RowStore rows;
      FlexVector<uint32_t> node;
      FlexVector<uint32_t> next_waiting;
      uint32_t let_go = 0;

      void Clear();
      void EndRun(uint64_t kept) {
        Empty(&rows, kept);
        Empty(&node, kept);
        Empty(&next_waiting, kept);
        let_go = 0;
      }
    };

    // The nodes, and the rows waiting on them.
    Nodes& nodes = NewForRun<Nodes>();
    Waiting& held = NewForRun<Waiting>();

    // Rows of `held` on their way out after the current batch, served a
    // batch at a time from `served`.
    FlexVector<uint32_t>& letting_go = NewForRun<FlexVector<uint32_t>>();
    uint32_t& served = NewValue<uint32_t>();

    // The batch's rows held, sliced out to be copied.
    RowBatch& held_batch = NewForRun<RowBatch>();

    // Scratch for one call: which of the batch's rows pass straight through,
    // and which are held.
    FlexVector<uint32_t>& passing = NewScratch<FlexVector<uint32_t>>();
    FlexVector<uint32_t>& holding = NewScratch<FlexVector<uint32_t>>();
  };

  // Moves every row waiting on `node` to `letting_go`.
  void Release(uint32_t node, State&) const;
  OpResult LetGo(RowBatch& out, State&) const;

  uint32_t node_column_;
  uint32_t parent_column_;
  const char* stage_;
  // Input columns no later step reads (see Operator::SetUnreadColumns).
  BitVector unread_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_TREE_ORDER_H_
