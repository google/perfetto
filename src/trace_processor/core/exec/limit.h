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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_LIMIT_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_LIMIT_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/exec/hash_aggregate.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/sort.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {

// Drops the first `offset` rows, then keeps up to `limit` rows, in order: SQL's
// LIMIT and OFFSET. Rows are dropped by narrowing the selection, so nothing is
// copied.
//
// Once it has kept `limit` rows it takes no more input, so nothing before it
// reads further than the rows it needs.
class Limit final : public Operator {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns*) const override {}

  // No `limit` keeps every row after the offset.
  Limit(std::optional<uint64_t> limit, uint64_t offset);

  OperatorState* MakeState(Context& context) const override;
  OpResult Execute(const RowBatch& in,
                   RowBatch& out,
                   OperatorState& state) const override;

 private:
  friend class PipelineFormatter;

  struct State : OperatorState {
    explicit State(Context& c) : OperatorState(c) {}

    // How many rows of the offset are dropped, and how many are kept.
    uint64_t& skipped = NewValue<uint64_t>();
    uint64_t& kept = NewValue<uint64_t>();
  };

  std::optional<uint64_t> limit_;
  uint64_t offset_;
};

// Limit for each group of rows equal in `columns`: drops the first `offset`
// rows of each group, then keeps up to `limit` of them. Rows are compared as
// in GroupTable, and the rows kept stay in order.
//
// Rows are dropped by narrowing the selection, so nothing is copied. Each
// group stores its key and a count of its rows seen, so memory grows with the
// number of groups, not the number of rows. There can be at most
// GroupTable::kMaxKeys columns.
class LimitPer final : public Transform {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    out->reads = FlexVector<uint32_t>::CopyOf(columns_);
  }

  // No `limit` keeps every row of a group after the offset.
  LimitPer(FlexVector<uint32_t> columns,
           std::optional<uint32_t> limit,
           uint32_t offset);

  OperatorState* MakeState(Context& context) const override;
  bool Process(RowBatch&, OperatorState&) const override;

 private:
  friend class PipelineFormatter;

  struct State : OperatorState {
    explicit State(Context& c) : OperatorState(c) {}

    // Every group seen so far, with the number of its rows seen as payload.
    GroupTable& groups = NewForRun<GroupTable>();

    // Scratch for one call: the group of each row, and the positions of the
    // rows kept.
    FlexVector<uint32_t>& row_groups = NewScratch<FlexVector<uint32_t>>();
    FlexVector<uint32_t>& kept = NewScratch<FlexVector<uint32_t>>();
  };

  FlexVector<uint32_t> columns_;
  std::optional<uint32_t> limit_;
  uint32_t offset_;
};

struct TopKSpec {
  FlexVector<SortKey> keys;
  // Holds the strings of the string keys, as for SortSpec.
  const StringPool* pool = nullptr;
  // How many rows to output.
  uint32_t count = 0;
  const char* stage = "";
};

// Outputs the first `count` rows in the order Sort would put them: ORDER BY
// with LIMIT.
//
// Once it holds `count` rows plus `count` or a batch's worth more, whichever is
// larger, it sorts them and keeps only the first `count`, by appending them in
// order to rows held afresh. The last of those becomes the cutoff: from then
// on, rows which do not come before it are dropped as they arrive, so on most
// inputs pruning soon becomes rare.
class TopK final : public Breaker {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    for (const SortKey& key : spec_.keys) {
      out->reads.push_back(key.column);
      out->held_reads.push_back(key.column);
    }
  }
  void SetUnreadColumns(BitVector unread) override {
    unread_ = std::move(unread);
  }

  explicit TopK(TopKSpec);

 private:
  friend class PipelineFormatter;

  struct State : Breaker::State {
    explicit State(Context& context) : Breaker::State(context) {}

    // The rows held. Pruning appends the first of them to `spare`, which
    // then takes over. Either may hold the rows when a run starts, as both
    // are emptied when one ends.
    SortedRows* rows = &NewForRun<SortedRows>();
    SortedRows* spare = &NewForRun<SortedRows>();
    // The cutoff's keys, laid out, and the strings of its string keys, by
    // key. Set once the rows are first pruned, and only read after.
    bool& has_cutoff = NewValue<bool>();
    FlexVector<uint8_t>& cutoff = NewForRun<FlexVector<uint8_t>>();
    FlexVector<std::optional<StringPool::Id>>& cutoff_strings =
        NewForRun<FlexVector<std::optional<StringPool::Id>>>();

    // The keys of a batch, and the rows of it which come before the cutoff.
    FlexVector<uint8_t>& keys = NewScratch<FlexVector<uint8_t>>();
    FlexVector<uint32_t>& passing = NewScratch<FlexVector<uint32_t>>();
    RowBatch& passed = NewScratch<RowBatch>();
    FlexVector<FlatColumnReader<StringPool::Id>>& strings =
        NewScratch<FlexVector<FlatColumnReader<StringPool::Id>>>();

    uint32_t& emitted = NewValue<uint32_t>();
  };

  Breaker::State* CreateState(Context& context) const override;
  bool Consume(const RowBatch& in, Breaker::State& state) const override;
  bool Finalize(Breaker::State& state) const override;
  bool Serve(RowBatch& out, Breaker::State& state) const override;

  base::Status Add(const RowBatch& in, State& s) const;
  // The rows of `in` which come before the cutoff, their keys laid out in
  // `s.keys`.
  const RowBatch& BeforeCutoff(const RowBatch& in, State& s) const;
  // Compares the row `row`, its keys laid out at `keys`, to the cutoff.
  int CompareToCutoff(uint32_t row, const uint8_t* keys, const State& s) const;
  base::Status Prune(State& s) const;

  TopKSpec spec_;
  // Input columns no later step reads (see Operator::SetUnreadColumns).
  BitVector unread_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_LIMIT_H_
