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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_AGGREGATE_FUNCTION_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_AGGREGATE_FUNCTION_H_

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/buffer_pool.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/selection.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/object_arena.h"

namespace perfetto::trace_processor::core::exec {

class AggregateFunction;
class RowBatch;

// The most columns an aggregate reads.
inline constexpr uint32_t kMaxAggregateColumns = 2;

// One aggregate an operator computes, as its spec names it.
struct AggregateCall {
  // Bound, if it takes a constant (see AggregateFunction::Bind).
  const AggregateFunction* function = nullptr;
  // The columns read, as many as `function` has.
  std::array<uint32_t, kMaxAggregateColumns> columns = {};
  // The strings of its String columns.
  const StringPool* pool = nullptr;
};

// Adds the columns `aggregates` read to `out`.
void DescribeAggregateReads(base::Span<const AggregateCall> aggregates,
                            StepColumns* out);

// What an aggregate reads of one batch.
struct AggregateInput {
  // A value a row, contiguous, and which rows hold one. A double is its bits,
  // and a string its pool id.
  struct Column {
    const int64_t* values = nullptr;
    // Bit r set if row r holds a value; null if every row does.
    const uint64_t* valid = nullptr;
  };
  // Each column the function reads.
  std::array<Column, kMaxAggregateColumns> columns;
  uint32_t rows = 0;
};

// Loads a batch's columns at the rows it keeps into the shape AggregateInput
// describes, pointing at a column's own values when they are the first rows
// and copying them otherwise.
class AggregateInputLoader {
 public:
  // Loads the columns of `call` at `count` selected rows. If `rows` is given,
  // it lists which selected rows to load. Otherwise the first `count` are
  // loaded. The planner guarantees each is flat Int64, Double or String.
  void Load(const RowBatch& batch,
            const AggregateCall& call,
            const uint32_t* rows,
            uint32_t count,
            AggregateInput* out);

  // Ends a run (see NewForRun()).
  void EndRun(uint64_t kept) {
    for (Copy& copy : copies_) {
      Empty(&copy.values, kept);
      Empty(&copy.valid, kept);
    }
  }

 private:
  // A column's values where they are copied.
  struct Copy {
    FlexVector<int64_t> values;
    FlexVector<uint64_t> valid;
  };

  static AggregateInput::Column LoadColumn(const ColumnView& column,
                                           const Selection& selection,
                                           const uint32_t* rows,
                                           uint32_t count,
                                           Copy* copy);

  std::array<Copy, kMaxAggregateColumns> copies_;
};

// Lists of values, for a function which keeps every value of a group. A list is
// an id, 0 being the empty one, and never changes: adding to it makes another.
// So groups can share lists, however their states are merged.
class ValueLists {
 public:
  // `list` and `value`.
  uint32_t Append(uint32_t list, int64_t value) {
    return Add(Node{value, list, 0});
  }
  // The values of both lists.
  uint32_t Join(uint32_t a, uint32_t b) {
    return a && b ? Add(Node{0, a, b}) : a | b;
  }
  // The values of `list` in no given order, for the caller to reorder. Valid
  // until the next call.
  base::Span<int64_t> Read(uint32_t list);

  // Drops the lists made since size() was `size`.
  uint64_t size() const { return nodes_.size(); }
  void Truncate(uint64_t size) { nodes_.resize(size); }
  void Clear() { nodes_.clear(); }
  // Ends a run (see NewForRun()).
  void EndRun(uint64_t kept);

 private:
  // List i + 1 is node i: list `rest` and the values of list `joined`, or if
  // that is empty, `value`.
  struct Node {
    int64_t value;
    uint32_t rest;
    uint32_t joined;
  };

  uint32_t Add(Node node) {
    PERFETTO_CHECK(nodes_.size() < std::numeric_limits<uint32_t>::max());
    nodes_.push_back(node);
    return static_cast<uint32_t>(nodes_.size());
  }

  FlexVector<Node> nodes_;
  // Scratch for Read.
  FlexVector<int64_t> values_;
  FlexVector<uint32_t> pending_;
};

// Where each group's state for one aggregate is: group g's words start at
// `words + g * stride`. For a function which skips nulls, `seen[g]` is 1 once
// group g has added a value, or `seen` is null if every group has (see
// SeenBytes).
struct GroupStates {
  int64_t* words;
  uint64_t stride;
  uint8_t* seen = nullptr;
  // The strings of a function of strings.
  const StringPool* pool = nullptr;
  // Where a function which keeps every value keeps them.
  ValueLists* lists = nullptr;
};

// Keeps GroupStates::seen for one aggregate. A group exists only because a
// row of it arrived, so while no input row has been null every group has seen
// a value and nothing is kept. From the first null, a byte a group is: a byte
// rather than a bit, so neighbouring groups' updates don't wait on each other.
class SeenBytes {
 public:
  // Returns what to pass as GroupStates::seen for a batch with `groups`
  // groups in all, whose input holds nulls if `nulls`.
  uint8_t* For(uint32_t groups, bool nulls);
  // Whether any input has held nulls.
  bool tracking() const { return tracking_; }
  void Clear();
  // Clear(), keeping at most `kept` bytes for the next run.
  void EndRun(uint64_t kept);

 private:
  FlexVector<uint8_t> bytes_;
  bool tracking_ = false;
  // How many groups the last batch had.
  uint32_t groups_ = 0;
};

// What an operator keeps for one aggregate besides its groups' states.
class AggregateStorage {
 public:
  // The states of `call` at `words`, given the number of groups in all and
  // whether the input since the last call holds nulls.
  GroupStates States(const AggregateCall& call,
                     int64_t* words,
                     uint64_t stride,
                     uint32_t groups,
                     bool nulls);
  // Whether the function skips nulls and has been given one.
  bool given_nulls() const { return seen_.tracking(); }
  void Clear();
  // Ends a run (see NewForRun()).
  void EndRun(uint64_t kept);

 private:
  SeenBytes seen_;
  ValueLists lists_;
};

// A merge of one group's state into another's.
struct GroupMerge {
  uint32_t into;
  uint32_t from;
};

// An aggregate function, e.g. SUM of doubles: one SQL name has a function for
// each type it reads. Functions hold nothing but the constant they are bound
// to, so each is shared. Each operator keeps a state for each of its groups,
// starting zeroed, and the function says how many words it needs and how to
// update, merge and read it. Every method takes a whole batch, so a call costs
// once a batch rather than once a row.
class AggregateFunction {
 public:
  AggregateFunction(const AggregateFunction&) = delete;
  AggregateFunction& operator=(const AggregateFunction&) = delete;
  AggregateFunction(AggregateFunction&&) = delete;
  AggregateFunction& operator=(AggregateFunction&&) = delete;

  // As written in SQL, in upper case.
  std::string_view name() const { return name_; }
  // The type each column is read as, in the order a call lists them. None for
  // COUNT(*). Every integer is read as an Int64.
  base::Span<const StorageType> columns() const {
    return {columns_.data(), columns_.data() + column_count_};
  }
  FunctionArguments arguments() const {
    if (takes_constant()) {
      return {column_count_ + 1, column_count_ + 1, column_count_};
    }
    return {column_count_, column_count_, std::nullopt};
  }
  // The type of its results.
  StorageType output() const { return output_; }
  // A call reading `columns`, as written in SQL.
  std::string ToString(base::Span<const std::string> columns) const;

  // Whether a call ends with a constant, after the columns it reads.
  virtual bool takes_constant() const { return false; }
  // As WindowFunction::Bind.
  virtual base::StatusOr<const AggregateFunction*> Bind(
      const FunctionConstant& constant,
      ObjectArena* arena) const;

  // How many words of state each group keeps.
  virtual uint32_t state_words() const = 0;
  // Whether the function needs GroupStates::seen.
  virtual bool tracks_seen() const = 0;
  // Adds each row of `in` into the state of its group `groups[row]`.
  virtual void Update(const AggregateInput& in,
                      const uint32_t* groups,
                      GroupStates states,
                      bool* overflow) const = 0;
  // As Update, with every row of `in` in group `group`, as without keys. A
  // function can then fold the batch before touching the state.
  virtual void UpdateGroup(const AggregateInput& in,
                           uint32_t group,
                           GroupStates states,
                           bool* overflow) const = 0;
  // In order, for each of the `count` merges, adds the state of group
  // `from` into that of group `into`.
  virtual void Combine(const GroupMerge* merges,
                       uint32_t count,
                       GroupStates states,
                       bool* overflow) const = 0;
  // Whether states can be taken back out of one another, as for counts and
  // sums but not for, say, a maximum: Subtract and Prefix are then supported.
  virtual bool can_subtract() const { return false; }
  // As Combine, but takes each `from` state back out of `into`.
  virtual void Subtract(const GroupMerge* merges,
                        uint32_t count,
                        GroupStates states,
                        bool* overflow) const;
  // Running totals over groups [0, count): adds each group's state into the
  // next's, in order. Leaves `seen` alone.
  virtual void Prefix(uint32_t count, GroupStates states, bool* overflow) const;
  // Writes the result of each of `groups` to `values`, and to `valid`
  // whether it holds one. A double is written as its bits, and a string as
  // its pool id.
  virtual void Finalize(GroupStates states,
                        const uint32_t* groups,
                        uint32_t count,
                        int64_t* values,
                        BitVector* valid) const = 0;

 protected:
  AggregateFunction(std::string_view name,
                    std::initializer_list<StorageType> columns,
                    StorageType output)
      : name_(name),
        columns_{Int64{}, Int64{}},
        column_count_(static_cast<uint32_t>(columns.size())),
        output_(output) {
    PERFETTO_CHECK(columns.size() <= columns_.size());
    std::copy(columns.begin(), columns.end(), columns_.begin());
  }
  ~AggregateFunction() = default;

 private:
  // The constant it holds, for ToString.
  virtual std::string ConstantToString() const;

  std::string_view name_;
  std::array<StorageType, kMaxAggregateColumns> columns_;
  uint32_t column_count_;
  StorageType output_;
};

// Every function.
base::Span<const AggregateFunction* const> AggregateFunctions();

// The first function called `name`, in upper case, which reads columns, or
// which reads none if not `reads_columns`. Null if there is none. The others
// like it differ only in the types they read.
const AggregateFunction* FindAggregateFunction(std::string_view name,
                                               bool reads_columns);

// The function called `name`, in upper case, which reads exactly `columns`, or
// null if there is none.
const AggregateFunction* FindAggregateOverload(
    std::string_view name,
    base::Span<const StorageType> columns);

// The aggregates an operator computes, and how each group's states are laid
// out: a run of words holding each aggregate's in turn. Part of the plan.
class AggregateSet {
 public:
  // `calls` must outlive this.
  explicit AggregateSet(base::Span<const AggregateCall> calls);
  AggregateSet(const AggregateSet&) = delete;
  AggregateSet& operator=(const AggregateSet&) = delete;
  AggregateSet(AggregateSet&&) = delete;
  AggregateSet& operator=(AggregateSet&&) = delete;

  uint32_t size() const { return static_cast<uint32_t>(calls_.size()); }
  const AggregateCall& call(uint32_t a) const { return calls_[a]; }
  const AggregateFunction& function(uint32_t a) const {
    return *calls_[a].function;
  }
  // Where aggregate `a`'s words are in a group's.
  uint32_t offset(uint32_t a) const { return offsets_[a]; }
  // How many words of state each group keeps.
  uint32_t state_words() const { return state_words_; }
  // Whether every function can subtract.
  bool can_subtract() const { return can_subtract_; }

 private:
  base::Span<const AggregateCall> calls_;
  FlexVector<uint32_t> offsets_;
  uint32_t state_words_ = 0;
  bool can_subtract_ = true;
};

// The words an operator keeps for its groups: group g's start at
// `words + g * stride`, zeroed when it is made.
struct GroupWords {
  int64_t* words;
  uint64_t stride;
  uint32_t groups;
};

// What a run of an operator keeps for an AggregateSet besides its groups'
// words, held in the operator's state. Each method does every aggregate.
class AggregateStates {
 public:
  AggregateStates(OperatorState& state, const AggregateSet& set);
  AggregateStates(const AggregateStates&) = delete;
  AggregateStates& operator=(const AggregateStates&) = delete;
  AggregateStates(AggregateStates&&) = delete;
  AggregateStates& operator=(AggregateStates&&) = delete;

  // Adds `count` rows of those `batch` keeps: those `rows` lists, or the
  // first if it is null. The `i`th goes in group `groups[i]`, or in group 0
  // if `groups` is null. `reused` says those groups may have been others
  // before, whose words were zeroed.
  void Update(const RowBatch& batch,
              const uint32_t* rows,
              uint32_t count,
              const uint32_t* groups,
              const GroupWords& to,
              bool reused,
              bool* overflow);
  // As the methods of AggregateFunction.
  void Combine(base::Span<const GroupMerge> merges,
               const GroupWords& to,
               bool* overflow);
  void Subtract(base::Span<const GroupMerge> merges,
                const GroupWords& to,
                bool* overflow);
  void Prefix(uint32_t count, const GroupWords& to, bool* overflow);

  // Adds a column to `batch` for each aggregate, with the result of group
  // `groups[i]` for the `i`th row it keeps. `no_rows` says no row was ever
  // added to the groups.
  void AddResults(const uint32_t* groups,
                  const GroupWords& from,
                  bool no_rows,
                  Context& context,
                  RowBatch* batch);

  // Aggregate `a`'s states, for its function's own methods. `nulls` says the
  // rows about to be added to them hold nulls.
  GroupStates Of(uint32_t a, const GroupWords& words, bool nulls);
  // Whether any function which skips nulls has been given one.
  bool given_nulls() const;

  // Forgets every group.
  void Clear();

 private:
  const AggregateSet* set_;
  // By aggregate.
  FlexVector<AggregateStorage*>& storage_;
  AggregateInputLoader& input_;
  // The rows kept's results, before they are written at the batch's rows.
  FlexVector<int64_t>& values_;
  BitVector& valid_;
};

// Writes `function`'s result for each of `groups` into a buffer from
// `context`, for AddResultColumn().
ColumnBuffer FinalizeToBuffer(Context& context,
                              const AggregateFunction& function,
                              GroupStates states,
                              const uint32_t* groups,
                              uint32_t count);
// Adds the results of `function` in `buffer` to `batch` as a column.
void AddResultColumn(const AggregateFunction& function,
                     ColumnBuffer buffer,
                     RowBatch* batch);

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_AGGREGATE_FUNCTION_H_
