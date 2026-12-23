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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_HASH_AGGREGATE_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_HASH_AGGREGATE_H_

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {

// Hash table that assigns a number to each distinct key, in the order keys
// are first seen. As in DuckDB's aggregate hash table, each slot stores the
// top bits of the group's hash, so keys are only compared when those match.
// A group's keys are stored next to each other.
//
// Integers of any width compare equal if their values are equal. Doubles are
// compared by their bits, with 0.0 and -0.0 equal, and strings by their
// interned id. Nulls are equal to each other and to nothing else. A column
// must hold the same kind of key in every batch.
class GroupTable {
 public:
  // Nulls are stored as one bit per key column in a 64-bit word.
  static constexpr uint32_t kMaxKeys = 64;

  // The group Find() gives a key the table doesn't hold.
  static constexpr uint32_t kNoGroup = UINT32_MAX;

  // Writes the group number of each row of `batch` to `groups`, with
  // `columns` as the key. New keys get new groups. On error, returns the
  // index in `columns` of the bad column. A column is bad if it cannot be a
  // key, or if its kind changed since an earlier batch.
  std::optional<uint32_t> FindOrCreate(const RowBatch& batch,
                                       base::Span<const uint32_t> columns,
                                       uint32_t* groups);
  // As above, for the rows of `batch` which `rows` keeps rather than those
  // its own selection does.
  std::optional<uint32_t> FindOrCreate(const RowBatch& batch,
                                       const Selection& rows,
                                       base::Span<const uint32_t> columns,
                                       uint32_t* groups);

  // As FindOrCreate(), but adds no group: a key the table doesn't hold gets
  // kNoGroup. The table must hold a group.
  std::optional<uint32_t> Find(const RowBatch& batch,
                               base::Span<const uint32_t> columns,
                               uint32_t* groups);

  uint32_t size() const { return static_cast<uint32_t>(hashes_.size()); }

  void Clear();
  // Clear(), keeping at most `kept` bytes of each list for the next run.
  void EndRun(uint64_t kept);

  // Reserves `words` zeroed words after each group's keys for the caller to
  // store per-group data. Must be called before the first batch.
  void set_payload_words(uint32_t words) { payload_words_ = words; }
  // The payload of `group`. Consecutive groups' payloads are `row_stride()`
  // words apart.
  int64_t* payload(uint32_t group) {
    return group_rows_.data() + uint64_t{group} * stride_ + stride_ -
           payload_words_;
  }
  uint32_t row_stride() const { return stride_; }

  // Key `k` of `group` as stored: integers as int64, doubles as their bits
  // and strings as their interned id.
  int64_t Key(uint32_t group, uint32_t k) const {
    return group_row(group)[1 + k];
  }

  // The null bits then keys of `group`. Consecutive groups' rows are
  // `row_stride()` words apart.
  const int64_t* group_row(uint32_t group) const {
    return group_rows_.data() + uint64_t{group} * stride_;
  }

  // Whether key `k` of `group` is null. A null string is null.
  bool IsNull(uint32_t group, uint32_t k) const {
    return (NullBits(group) >> k) & 1;
  }
  bool HasNull(uint32_t group) const { return NullBits(group) != 0; }

 private:
  uint64_t NullBits(uint32_t group) const {
    return static_cast<uint64_t>(group_rows_.data()[uint64_t{group} * stride_]);
  }
  template <bool kCreate>
  std::optional<uint32_t> Lookup(const RowBatch& batch,
                                 const Selection& rows,
                                 base::Span<const uint32_t> columns,
                                 uint32_t* groups);

  // Reads key column `k` into `Keys(k)` and sets its null bits in `nulls_`.
  std::optional<ValueType> Load(const ColumnView& column,
                                const Selection& selection,
                                uint32_t k,
                                uint32_t count);
  // Fast path for a single key column with no nulls. It compares the key
  // values directly.
  template <bool kCreate>
  void FindValues(uint32_t count, uint32_t* groups);
  // Adds a group for the key of `row` and returns its number.
  uint32_t Add(uint32_t row, uint64_t hash);
  uint64_t Hash(uint32_t row) const;
  bool Equal(const int64_t* stored_base, uint32_t group, uint32_t row) const;
  // Puts `group` in the first free slot at or after its hash's slot.
  void Place(uint32_t group);
  void Grow(uint32_t groups);

  // The hash table. An empty slot is 0. A used slot holds the top 16 bits of
  // the group's hash and the group number plus one.
  FlexVector<uint64_t> slots_;

  // The hash of each group.
  FlexVector<uint64_t> hashes_;

  // Each group's null bits, then its keys, then its payload. Each group takes
  // `stride_` words. Keeping them together means comparing a group reads one
  // cache line.
  FlexVector<int64_t> group_rows_;
  uint32_t stride_ = 0;

  // The number of payload words per group.
  uint32_t payload_words_ = 0;

  // The current batch's keys of column `k`.
  int64_t* Keys(uint32_t k) {
    return keys_.data() + uint64_t{k} * kMaxBatchRows;
  }
  const int64_t* Keys(uint32_t k) const {
    return keys_.data() + uint64_t{k} * kMaxBatchRows;
  }

  // The type of each key column. Integers of every width are Int64.
  FlexVector<ValueType> kinds_;

  // The current batch's keys: kMaxBatchRows for each key column in turn.
  FlexVector<int64_t> keys_;
  uint32_t key_count_ = 0;

  // The current batch's null bits, one word per row.
  FlexVector<uint64_t> nulls_;
};

// Keeps the first row of each set of rows equal in `columns` and drops the
// rest. Rows are compared as in GroupTable, and the rows kept stay in order.
//
// Rows are dropped by narrowing the selection, so nothing is copied. Only
// the keys of the rows kept are stored, so memory grows with the number of
// distinct rows, not the number of input rows. There can be at most
// GroupTable::kMaxKeys columns.
class Distinct final : public Transform {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    out->reads = FlexVector<uint32_t>::CopyOf(columns_);
  }

  explicit Distinct(FlexVector<uint32_t> columns);

  OperatorState* MakeState(Context& context) const override;
  bool Process(RowBatch&, OperatorState&) const override;

 private:
  friend class PipelineFormatter;

  struct State : OperatorState {
    explicit State(Context& c) : OperatorState(c) {}

    // Every key seen so far, numbered in the order first seen.
    GroupTable& keys = NewForRun<GroupTable>();

    // Scratch for one call: the key number of each row, and the positions
    // of the rows kept.
    FlexVector<uint32_t>& row_keys = NewScratch<FlexVector<uint32_t>>();
    FlexVector<uint32_t>& kept = NewScratch<FlexVector<uint32_t>>();
  };

  FlexVector<uint32_t> columns_;
};

struct HashAggregateSpec {
  // With no key columns, all rows are in one group, and that group is output
  // as a row even if there are no input rows.
  FlexVector<uint32_t> key_columns;
  FlexVector<AggregateCall> aggregates;
  // If set, key_columns[*dense_key_index] holds dense non-null 0..M-1 integers
  // that functionally determine all other key columns, bypassing GroupTable.
  std::optional<uint32_t> dense_key_index = std::nullopt;
};

// Groups rows by their keys and outputs one row per group. Each output row has
// the keys, then one column per aggregate. Groups are output in the order
// they were first seen.
//
// Input rows are not stored. Each row is added to its group's aggregate
// state, which is stored next to the group's keys. Memory use grows with the
// number of groups, not the number of rows.
class HashAggregate final : public Breaker {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    out->keeps = StepColumns::KeepNone{};
    out->reads = FlexVector<uint32_t>::CopyOf(spec_.key_columns);
    DescribeAggregateReads(spec_.aggregates, out);
    out->added = static_cast<uint32_t>(spec_.key_columns.size() +
                                       spec_.aggregates.size());
  }

  explicit HashAggregate(HashAggregateSpec);

 private:
  friend class PipelineFormatter;

  struct State : Breaker::State {
    State(Context& context, const AggregateSet& set)
        : Breaker::State(context), aggregates(*this, set) {}

    // With no keys, the aggregate state of the single group: zero again once
    // a run ends.
    struct Total : FlexVector<int64_t> {
      void EndRun(uint64_t) { std::fill(begin(), end(), 0); }
    };

    // The groups, and each one's aggregate states.
    GroupTable& groups = NewForRun<GroupTable>();
    // Used instead of `groups` when spec_.dense_key_index is set. Same row
    // layout: null bits, then keys, then payload words.
    FlexVector<int64_t>& dense_rows = NewForRun<FlexVector<int64_t>>();
    BitVector& dense_seen = NewForRun<BitVector>();
    uint32_t& dense_group_count = NewValue<uint32_t>(0);
    Total& total = NewForRun<Total>();
    // The type of each key column, taken from the first batch. The plan's, so
    // the same in every run. The key values are stored in the group table.
    FlexVector<StorageType>& key_types = NewForState<FlexVector<StorageType>>();
    AggregateStates aggregates;
    // Whether any input row was read.
    bool& consumed = NewValue<bool>(false);

    // The groups served.
    uint32_t& emitted = NewValue<uint32_t>();

    // Scratch for one call: each input row's group, and the groups served.
    FlexVector<uint32_t>& row_groups = NewScratch<FlexVector<uint32_t>>();
    FlexVector<uint32_t>& served_rows = NewScratch<FlexVector<uint32_t>>();
  };

  Breaker::State* CreateState(Context& context) const override;
  bool Consume(const RowBatch& in, Breaker::State& state) const override;
  bool Finalize(Breaker::State& state) const override;
  bool Serve(RowBatch& out, Breaker::State& state) const override;
  // Where the groups' states are.
  GroupWords Groups(State&) const;
  uint32_t DenseStride() const {
    return 1 + static_cast<uint32_t>(spec_.key_columns.size()) +
           aggregates_.state_words();
  }

  HashAggregateSpec spec_;
  AggregateSet aggregates_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_HASH_AGGREGATE_H_
