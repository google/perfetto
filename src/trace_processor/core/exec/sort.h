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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_SORT_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_SORT_H_

#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/filter_kernels.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/row_layout.h"
#include "src/trace_processor/core/common/string_ranks.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/hash_aggregate.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/row_store.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {

// Writes `column`'s value at each row `selection` keeps into `slot` of the
// rows laid out at `rows`, one per row kept. `value(index)` converts the value
// stored at `index` into a T: for a sparse column, `index` is where in its
// sparse storage the value is.
template <typename T, typename Value>
PERFETTO_ALWAYS_INLINE void WriteLayoutColumn(const ColumnView& column,
                                              const Selection& selection,
                                              RowLayout::Slot slot,
                                              uint8_t* rows,
                                              Value value) {
  uint32_t start = column.start();
  const ChunkBits* validity = column.validity();
  Selection::Local kept = selection.local();
  if (column.kind().Is<ColumnView::SparseColumn>()) {
    uint32_t popcount[kChunkSize / 64];
    validity->PrefixPopcountInto(popcount);
    RowLayout::Write<T>(
        slot, selection.size(),
        [start, validity, &popcount, kept, &value](uint32_t row, T* out) {
          uint32_t at =
              filter::SparseStorageIndex(start + kept[row], validity, popcount);
          if (at == std::numeric_limits<uint32_t>::max()) {
            return false;
          }
          *out = value(at);
          return true;
        },
        rows);
    return;
  }
  RowLayout::Write<T>(
      slot, selection.size(),
      [start, validity, kept, &value](uint32_t row, T* out) {
        uint32_t index = start + kept[row];
        if (validity && !validity->is_set(index)) {
          return false;
        }
        *out = value(index);
        return true;
      },
      rows);
}

// A column to sort by, and its direction.
struct SortKey {
  uint32_t column = 0;
  bool descending = false;
};

// Stores rows so a breaker can output them in a different order.
//
// Key values are stored as rows arrive. The output order is a list of row
// numbers. Sort() sorts it by the keys, and the owner can change it further.
// Rows are copied out once, in that order.
class SortedRows {
 public:
  // Stores the rows of `in` and their values for `keys`. Pass the same
  // `keys` and `pool` for every batch. A key can be a string column only if
  // `pool`, holding its strings, is given. Fails if a key is neither, or if
  // its type changes. Rows packed are copied into buffers from `context` (see
  // RowStore).
  base::Status Append(const RowBatch& in,
                      base::Span<const SortKey> keys,
                      const StringPool* pool,
                      Context& context);
  // As Append(), with the rows' keys at `laid_out` as LayOutKeys() lays them
  // out, which saves doing so again.
  base::Status AppendLaidOut(const RowBatch& in,
                             base::Span<const SortKey> keys,
                             const StringPool* pool,
                             Context& context,
                             const uint8_t* laid_out);
  uint32_t size() const { return rows_.size(); }

  // Checks the keys of `in` as Append() does. The first call fixes their
  // types and layout.
  base::Status CheckKeys(const RowBatch& in,
                         base::Span<const SortKey> keys,
                         const StringPool* pool);
  // Lays out at `rows` the keys of each row `in` keeps, except string keys,
  // which are laid out only by Sort(). The keys must have been checked.
  void LayOutKeys(const RowBatch& in,
                  base::Span<const SortKey> keys,
                  uint8_t* rows) const;

  // How keys are laid out, once checked.
  const RowLayout& layout() const { return layout_; }
  bool is_string(uint32_t key) const { return types_[key].string; }
  // The keys of the held row `row`, laid out.
  const uint8_t* keys(uint32_t row) const {
    return keys_.data() + uint64_t{row} * layout_.stride();
  }
  // The string of the string key `key` at the held row `row`, if not null.
  std::optional<StringPool::Id> string(uint32_t key, uint32_t row) const;

  // Resets the order to input order, then stably sorts it by the keys. Nulls
  // sort as in SQLite: first when ascending, last when descending. Strings
  // sort by their contents.
  void Sort();
  // The row numbers in output order.
  FlexVector<uint32_t>& order() { return order_; }

  // After Sort(), points every row, in output order, where it is held, so
  // the rows are read without being copied, unless they cannot be (see
  // RowStore::Place).
  void Place();
  // What Place() pointed at, or null if it did not.
  const RowsInPlace* placed() const { return placed_ ? &in_place_ : nullptr; }

  // Copies up to kMaxBatchRows rows into `out`, starting at position `at` in
  // the order, up to its end. Returns the number of rows copied.
  uint32_t Gather(RowBatch* out, uint32_t at, Context& context);
  // As Gather(), but rows held in one batch are viewed where they are held
  // (see RowStore::GatherInPlace).
  uint32_t GatherInPlace(RowBatch* out, uint32_t at, Context& context);
  void Clear();

  // Clear(), keeping at most `kept` bytes of each list for the next run.
  void EndRun(uint64_t kept);

  // Which columns are not held (see RowStore::SetUnread).
  void SetUnread(const BitVector* unread) { rows_.SetUnread(unread); }

 private:
  struct KeyType {
    RowLayout::Type layout;
    // Laid out as its rank among the strings of the rows, once all are in.
    bool string;
  };
  // For a string key: each row's string, and whether it has one.
  struct Strings {
    FlexVector<StringPool::Id> ids;
    BitVector present;
  };

  static std::optional<KeyType> GetKeyType(const ColumnView& column,
                                           bool strings);

  // Append() and AppendLaidOut(): `laid_out` is null for Append().
  base::Status Store(const RowBatch& in,
                     base::Span<const SortKey> keys,
                     const StringPool* pool,
                     Context& context,
                     const uint8_t* laid_out);

  FlexVector<KeyType> types_;
  // By key; empty but for string keys.
  std::vector<Strings> strings_;
  StringRanks ranks_;
  const StringPool* pool_ = nullptr;
  RowLayout layout_;
  // What `layout_` is built from, kept for its capacity.
  FlexVector<RowLayout::Column> columns_;
  FlexVector<uint8_t> keys_;
  RowStore rows_;
  FlexVector<uint32_t> order_;
  RowsInPlace in_place_;
  bool placed_ = false;
};

struct SortSpec {
  using Key = SortKey;
  FlexVector<Key> keys;
  // Holds the strings of the string keys, which there can be only if it is
  // given. Must outlive the sort.
  const StringPool* pool = nullptr;
  // The stage its errors name.
  const char* stage = "";
};

// Stably sorts rows by their keys. Nulls sort as in SQLite: first ascending,
// last descending. Strings sort by their contents.
class Sort final : public Breaker {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    for (const SortKey& key : spec_.keys) {
      out->reads.push_back(key.column);
      if (in_place_) {
        out->reads_sparse.push_back(key.column);
      }
    }
    // Rows served in place are read where they are held, sparse or not.
    out->keeps_sparse = in_place_;
  }
  void SetUnreadColumns(BitVector unread) override {
    unread_ = std::move(unread);
  }

  explicit Sort(SortSpec);

  // Serves the rows in place, rather than copied into batches, unless they
  // were packed (see RowStore::Place). Only for a plan's last step, read by
  // a reader which reads rows in place (see Source::InPlace).
  void ServeInPlace() { in_place_ = true; }
  const RowsInPlace* InPlace(const OperatorState& state) const override;

 private:
  friend class PipelineFormatter;

  struct State : Breaker::State {
    explicit State(Context& context) : Breaker::State(context) {}

    SortedRows& rows = NewForRun<SortedRows>();
    uint32_t& emitted = NewValue<uint32_t>();
  };

  Breaker::State* CreateState(Context& context) const override;
  bool Consume(const RowBatch& in, Breaker::State& state) const override;
  bool Finalize(Breaker::State& state) const override;
  bool Serve(RowBatch& out, Breaker::State& state) const override;

  SortSpec spec_;
  // Input columns no later step reads (see Operator::SetUnreadColumns).
  BitVector unread_;
  bool in_place_ = false;
};

struct GroupedSortSpec {
  // The columns to group by, as in GROUP BY. Nulls are equal to each other.
  // Each column must be Uint32, Int32, Int64, Double or String. There must
  // be at least one.
  FlexVector<uint32_t> groups;
  // The keys to sort each group by. With no keys, each group keeps the input
  // order of its rows. The planner relies on this.
  FlexVector<SortKey> keys;
  // The stage its errors name.
  const char* stage = "";
};

// Groups rows by the group columns and stably sorts each group by the keys.
// Groups come out in the order they are first seen, not sorted.
//
// Also appends a Uint32 column with each row's group number. Later operators
// can use it to find group boundaries without comparing values.
//
// Group numbers come from a hash table. A counting sort by group number then
// brings each group's rows together. Rows are copied once, in the final
// order.
class GroupedSort final : public Breaker {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    out->reads = FlexVector<uint32_t>::CopyOf(spec_.groups);
    for (const SortKey& key : spec_.keys) {
      out->reads.push_back(key.column);
    }
    // Each row's group number.
    out->added = 1;
  }
  void SetUnreadColumns(BitVector unread) override {
    unread_ = std::move(unread);
  }

  explicit GroupedSort(GroupedSortSpec);

 private:
  friend class PipelineFormatter;

  struct State : Breaker::State {
    explicit State(Context& context) : Breaker::State(context) {}

    // The rows, as they arrive, and the group of each.
    SortedRows& rows = NewForRun<SortedRows>();
    GroupTable& group_table = NewForRun<GroupTable>();
    // The group of each row, in input order.
    FlexVector<uint32_t>& groups = NewForRun<FlexVector<uint32_t>>();

    // Grouping the sorted rows: where each group's rows go, and the rows in
    // group order.
    FlexVector<uint32_t>& next = NewForRun<FlexVector<uint32_t>>();
    FlexVector<uint32_t>& scratch = NewForRun<FlexVector<uint32_t>>();

    // The rows served, and the group of each, in output order.
    FlexVector<uint32_t>& ordered_groups = NewForRun<FlexVector<uint32_t>>();
    uint32_t& emitted = NewValue<uint32_t>();
  };

  Breaker::State* CreateState(Context& context) const override;
  bool Consume(const RowBatch& in, Breaker::State& state) const override;
  bool Finalize(Breaker::State& state) const override;
  bool Serve(RowBatch& out, Breaker::State& state) const override;

  GroupedSortSpec spec_;
  // Input columns no later step reads (see Operator::SetUnreadColumns).
  BitVector unread_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_SORT_H_
