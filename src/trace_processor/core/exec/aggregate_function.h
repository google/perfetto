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

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/selection.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {

class AggregateFunction;

// One aggregate an operator computes, as its spec names it.
struct AggregateCall {
  const AggregateFunction* function = nullptr;
  // The column aggregated, if `function` reads one.
  uint32_t column = 0;
  // The strings of a String column.
  const StringPool* pool = nullptr;
  // The column of values carried with the rows aggregated. Set exactly when
  // `function` reads one.
  std::optional<uint32_t> arg_column = std::nullopt;
};

// Adds the columns `aggregates` read to `out`.
void DescribeAggregateReads(base::Span<const AggregateCall> aggregates,
                            StepColumns* out);

// What an aggregate reads of one batch: a value a row, contiguous, and
// which rows hold one. A double is its bits, and a string its pool id.
struct AggregateInput {
  const int64_t* values = nullptr;
  // Bit r set if row r holds a value; null if every row does.
  const uint64_t* valid = nullptr;
  uint32_t rows = 0;
  // The values carried with each row, and which rows hold one, as above, for
  // a function which reads them.
  const int64_t* args = nullptr;
  const uint64_t* args_valid = nullptr;
};

// Loads a batch's column at the rows it keeps into the shape AggregateInput
// describes, pointing at the column's own values when they are the first
// rows and copying them otherwise.
class AggregateInputLoader {
 public:
  // Loads `count` selected rows. If `rows` is given, it lists which selected
  // rows to load. Otherwise the first `count` are loaded. The planner
  // guarantees the column is flat Int64, Double or String.
  void Load(const ColumnView& column,
            const Selection& selection,
            const uint32_t* rows,
            uint32_t count,
            AggregateInput* out);
  // As Load, into `out`'s args rather than its values.
  void LoadArgs(const ColumnView& column,
                const Selection& selection,
                const uint32_t* rows,
                uint32_t count,
                AggregateInput* out) {
    AggregateInput loaded;
    Load(column, selection, rows, count, &loaded);
    out->args = loaded.values;
    out->args_valid = loaded.valid;
  }

  // Ends a run (see NewForRun()).
  void EndRun(uint64_t kept) {
    Empty(&values_, kept);
    Empty(&valid_, kept);
  }

 private:
  FlexVector<int64_t> values_;
  FlexVector<uint64_t> valid_;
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
  void Clear();
  // Clear(), keeping at most `kept` bytes for the next run.
  void EndRun(uint64_t kept);

 private:
  FlexVector<uint8_t> bytes_;
  bool tracking_ = false;
  // How many groups the last batch had.
  uint32_t groups_ = 0;
};

// A merge of one group's state into another's.
struct GroupMerge {
  uint32_t into;
  uint32_t from;
};

// An aggregate function, e.g. SUM of doubles: one SQL name has a function for
// each type it reads. Functions hold nothing, so each is shared. Each operator
// keeps a state for each of its groups, starting zeroed, and the function says
// how many words it needs and how to update, merge and read it. Every method
// takes a whole batch, so a call costs once a batch rather than once a row.
class AggregateFunction {
 public:
  AggregateFunction(const AggregateFunction&) = delete;
  AggregateFunction& operator=(const AggregateFunction&) = delete;
  AggregateFunction(AggregateFunction&&) = delete;
  AggregateFunction& operator=(AggregateFunction&&) = delete;

  // As written in SQL, in upper case.
  std::string_view name() const { return name_; }
  // The type the column aggregated is read as, or none if Update reads no
  // column, as for COUNT(*). Every integer is read as an Int64.
  std::optional<StorageType> input() const { return input_; }
  // The type of the values carried with each row, which Update reads from
  // AggregateInput::args, or none if it reads none.
  std::optional<StorageType> arg() const { return arg_; }
  // The type of its results.
  StorageType output() const { return output_; }
  // A call as written in SQL, with only those of `column` and `arg` it reads.
  std::string ToString(std::string_view column, std::string_view arg) const;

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
                    std::optional<StorageType> arg,
                    std::optional<StorageType> input,
                    StorageType output)
      : name_(name), arg_(arg), input_(input), output_(output) {}
  ~AggregateFunction() = default;

 private:
  std::string_view name_;
  std::optional<StorageType> arg_;
  std::optional<StorageType> input_;
  StorageType output_;
};

// Every function.
base::Span<const AggregateFunction* const> AggregateFunctions();

// The first function called `name` (case-insensitive) which reads a column, or
// which reads none if not `reads_column`. Null if there is none. The others
// like it differ only in the types they read.
const AggregateFunction* FindAggregateFunction(std::string_view name,
                                               bool reads_column);

// The function called `name` (case-insensitive) which reads exactly these
// types, or null if there is none.
const AggregateFunction* FindAggregateOverload(
    std::string_view name,
    std::optional<StorageType> arg,
    std::optional<StorageType> input);

// Writes `function`'s result for each of `groups` into a buffer from
// `context` and returns it. Use ResultView to get a view of the buffer.
ColumnBuffer FinalizeToBuffer(Context& context,
                              const AggregateFunction& function,
                              GroupStates states,
                              const uint32_t* groups,
                              uint32_t count);
ColumnView ResultView(const AggregateFunction& function,
                      const ColumnBuffer& buffer);

// Rewrites `count` results Finalize wrote to `values` as values of the
// function's output type, in place.
void StoreResults(const AggregateFunction& function,
                  int64_t* values,
                  uint32_t count);

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_AGGREGATE_FUNCTION_H_
