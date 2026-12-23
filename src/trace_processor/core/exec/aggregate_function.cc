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

#include "src/trace_processor/core/exec/aggregate_function.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/utils.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/selection.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {
namespace {

double AsDouble(int64_t bits) {
  double value;
  memcpy(&value, &bits, sizeof(value));
  return value;
}

int64_t Bits(double value) {
  int64_t bits;
  memcpy(&bits, &value, sizeof(bits));
  return bits;
}

}  // namespace

void AggregateInputLoader::Load(const RowBatch& batch,
                                const AggregateCall& call,
                                const uint32_t* rows,
                                uint32_t count,
                                AggregateInput* out) {
  out->rows = count;
  for (uint32_t i = 0; i < call.function->columns().size(); ++i) {
    out->columns[i] = LoadColumn(batch.column(call.columns[i]),
                                 batch.selection(), rows, count, &copies_[i]);
  }
}

AggregateInput::Column AggregateInputLoader::LoadColumn(
    const ColumnView& column,
    const Selection& selection,
    const uint32_t* rows,
    uint32_t count,
    Copy* copy) {
  PERFETTO_DCHECK(IsFlat<Int64>(column) || IsFlat<Double>(column) ||
                  IsFlat<String>(column));
  // Where the `i`th row loaded is stored.
  auto index = [&](uint32_t i) {
    return column.Index(selection[rows ? rows[i] : i]);
  };
  FlexVector<int64_t>& values = copy->values;
  FlexVector<uint64_t>& valid = copy->valid;
  const BitVector* validity = column.validity();
  AggregateInput::Column out;
  if (validity) {
    valid.resize((count + 63) / 64);
    out.valid = valid.data();
  }
  if (count == 0) {
    return out;
  }
  if (!rows && selection.prefix()) {
    // The rows are a run: their validity is read a word at a time, and
    // integers in place.
    for (uint32_t row = 0; validity && row < count; row += 64) {
      uint32_t n = std::min(64u, count - row);
      valid[row / 64] = validity->ReadBits(column.Index(row), n);
    }
    if (column.type().Is<Int64>()) {
      out.values = static_cast<const int64_t*>(column.data()) + column.start();
      return out;
    }
    values.resize(count);
    if (column.type().Is<Double>()) {
      memcpy(values.data(),
             static_cast<const double*>(column.data()) + column.start(),
             count * sizeof(double));
    } else {
      const auto* ids =
          static_cast<const StringPool::Id*>(column.data()) + column.start();
      for (uint32_t row = 0; row < count; ++row) {
        values[row] = ids[row].raw_id();
      }
    }
    out.values = values.data();
    return out;
  }
  // Gathered, a word of rows at a time: each row's value and validity are read
  // from where it is stored, found once. Vector instructions do not speed up
  // gathers, and only add code.
  values.resize(count);
  auto gather = [&](auto value_at) {
    for (uint32_t row = 0; row < count; row += 64) {
      uint32_t n = std::min(64u, count - row);
      uint64_t word = 0;
      PERFETTO_NO_VECTORIZE_LOOP
      for (uint32_t i = 0; i < n; ++i) {
        uint32_t at = index(row + i);
        values[row + i] = value_at(at);
        word |= uint64_t{validity && validity->is_set(at)} << i;
      }
      if (validity) {
        valid[row / 64] = word;
      }
    }
  };
  if (column.type().Is<Int64>()) {
    const auto* data = static_cast<const int64_t*>(column.data());
    gather([data](uint32_t at) { return data[at]; });
  } else if (column.type().Is<Double>()) {
    const auto* data = static_cast<const double*>(column.data());
    gather([data](uint32_t at) { return Bits(data[at]); });
  } else {
    const auto* data = static_cast<const StringPool::Id*>(column.data());
    gather([data](uint32_t at) { return int64_t{data[at].raw_id()}; });
  }
  out.values = values.data();
  return out;
}

uint8_t* SeenBytes::For(uint32_t groups, bool nulls) {
  if (!tracking_ && !nulls) {
    groups_ = groups;
    return nullptr;
  }
  if (!tracking_) {
    // Every group so far added only values.
    tracking_ = true;
    bytes_.push_back_multiple(1, groups_);
  }
  bytes_.push_back_multiple(0, groups - bytes_.size());
  groups_ = groups;
  return bytes_.data();
}

void SeenBytes::EndRun(uint64_t kept) {
  Clear();
  Empty(&bytes_, kept);
}

void SeenBytes::Clear() {
  bytes_.clear();
  tracking_ = false;
  groups_ = 0;
}

base::Span<int64_t> ValueLists::Read(uint32_t list) {
  values_.clear();
  pending_.clear();
  pending_.push_back(list);
  while (!pending_.empty()) {
    uint32_t at = pending_.back();
    pending_.pop_back();
    while (at) {
      const Node& node = nodes_[at - 1];
      if (node.joined) {
        pending_.push_back(node.joined);
      } else {
        values_.push_back(node.value);
      }
      at = node.rest;
    }
  }
  return values_.mutable_span();
}

void ValueLists::EndRun(uint64_t kept) {
  Empty(&nodes_, kept);
  Empty(&values_, kept);
  Empty(&pending_, kept);
}

GroupStates AggregateStorage::States(const AggregateCall& call,
                                     int64_t* words,
                                     uint64_t stride,
                                     uint32_t groups,
                                     bool nulls) {
  GroupStates states{words, stride};
  if (call.function->tracks_seen()) {
    states.seen = seen_.For(groups, nulls);
  }
  states.pool = call.pool;
  states.lists = &lists_;
  return states;
}

void AggregateStorage::Clear() {
  seen_.Clear();
  lists_.Clear();
}

void AggregateStorage::EndRun(uint64_t kept) {
  seen_.EndRun(kept);
  lists_.EndRun(kept);
}

base::StatusOr<const AggregateFunction*> AggregateFunction::Bind(
    const FunctionConstant&,
    ObjectArena*) const {
  PERFETTO_FATAL("Takes no constant");
}

std::string AggregateFunction::ConstantToString() const {
  return std::string();
}

void AggregateFunction::Subtract(const GroupMerge*,
                                 uint32_t,
                                 GroupStates,
                                 bool*) const {
  PERFETTO_FATAL("Subtract on a function which can't");
}

void AggregateFunction::Prefix(uint32_t, GroupStates, bool*) const {
  PERFETTO_FATAL("Prefix on a function which can't subtract");
}

namespace {

// Whether `row` holds a value, given AggregateInput::valid.
PERFETTO_ALWAYS_INLINE bool IsValid(const uint64_t* valid, uint32_t row) {
  return !valid || ((valid[row / 64] >> (row % 64)) & 1);
}

// How many rows of `in` hold a value.
uint32_t CountValid(const AggregateInput& in) {
  if (!in.columns[0].valid) {
    return in.rows;
  }
  uint32_t count = 0;
  for (uint32_t row = 0; row < in.rows; row += 64) {
    uint32_t n = std::min(64u, in.rows - row);
    count += static_cast<uint32_t>(
        PERFETTO_POPCOUNT(in.columns[0].valid[row / 64] & LowBits(n)));
  }
  return count;
}

// The double of `bits`' place in the order doubles compare in: -0 is 0, and
// every NaN is one NaN, above every other number.
int64_t DoubleKey(int64_t bits) {
  return base::OrderedFloatBits(
      static_cast<int64_t>(base::CanonicalFloatBits(AsDouble(bits))));
}

// Marks which of `groups` hold a value, for a function which tracks it.
void FinalizeSeen(GroupStates states,
                  const uint32_t* groups,
                  uint32_t count,
                  BitVector* valid) {
  if (!states.seen) {
    valid->FillBits(0, count, true);
    return;
  }
  for (uint32_t i = 0; i < count; ++i) {
    valid->change(i, states.seen[groups[i]]);
  }
}

// COUNT(*), how many rows a group holds, or COUNT(column), how many of them
// hold a value.
class Count final : public AggregateFunction {
 public:
  explicit Count(std::initializer_list<StorageType> columns)
      : AggregateFunction("COUNT", columns, Int64{}) {}
  uint32_t state_words() const override { return 1; }
  bool tracks_seen() const override { return false; }
  void Update(const AggregateInput& in,
              const uint32_t* groups,
              GroupStates states,
              bool*) const override {
    if (columns().empty() || !in.columns[0].valid) {
      for (uint32_t row = 0; row < in.rows; ++row) {
        ++states.words[groups[row] * states.stride];
      }
      return;
    }
    for (uint32_t row = 0; row < in.rows; ++row) {
      bool valid = IsValid(in.columns[0].valid, row);
      states.words[groups[row] * states.stride] += valid;
    }
  }
  void UpdateGroup(const AggregateInput& in,
                   uint32_t group,
                   GroupStates states,
                   bool*) const override {
    states.words[group * states.stride] +=
        columns().empty() ? in.rows : CountValid(in);
  }
  void Combine(const GroupMerge* merges,
               uint32_t count,
               GroupStates states,
               bool*) const override {
    for (uint32_t i = 0; i < count; ++i) {
      states.words[merges[i].into * states.stride] +=
          states.words[merges[i].from * states.stride];
    }
  }
  bool can_subtract() const override { return true; }
  void Subtract(const GroupMerge* merges,
                uint32_t count,
                GroupStates states,
                bool*) const override {
    for (uint32_t i = 0; i < count; ++i) {
      states.words[merges[i].into * states.stride] -=
          states.words[merges[i].from * states.stride];
    }
  }
  void Prefix(uint32_t count, GroupStates states, bool*) const override {
    // The total stays in a register rather than waiting on each store.
    int64_t total = 0;
    for (uint32_t g = 0; g < count; ++g) {
      total += states.words[g * states.stride];
      states.words[g * states.stride] = total;
    }
  }
  void Finalize(GroupStates states,
                const uint32_t* groups,
                uint32_t count,
                int64_t* values,
                BitVector* valid) const override {
    for (uint32_t i = 0; i < count; ++i) {
      values[i] = states.words[groups[i] * states.stride];
    }
    valid->FillBits(0, count, true);
  }
};

// SUM: the total of a group's values, null if it holds none. State: the
// total.
class Sum final : public AggregateFunction {
 public:
  Sum() : AggregateFunction("SUM", {Int64{}}, Int64{}) {}
  uint32_t state_words() const override { return 1; }
  bool tracks_seen() const override { return true; }
  void Update(const AggregateInput& in,
              const uint32_t* groups,
              GroupStates states,
              bool* overflow) const override {
    bool ovf = false;
    const int64_t* values = in.columns[0].values;
    const uint64_t* valids = in.columns[0].valid;
    uint32_t rows = in.rows;
    for (uint32_t row = 0; row < rows; ++row) {
      // A null row's value is stored too: masking it out avoids a branch.
      bool valid = IsValid(valids, row);
      uint32_t group = groups[row];
      int64_t& total = states.words[group * states.stride];
      ovf |= !base::CheckedAdd(total, values[row] & -int64_t{valid}, &total);
      if (states.seen) {
        states.seen[group] |= valid;
      }
    }
    *overflow |= ovf;
  }
  void UpdateGroup(const AggregateInput& in,
                   uint32_t group,
                   GroupStates states,
                   bool* overflow) const override {
    // The high and low 32 bits of the values are summed apart, which can't
    // overflow for a batch and vectorizes, unlike checking each addition.
    PERFETTO_DCHECK(in.rows <= kMaxBatchRows);
    int64_t high = 0;
    uint64_t low = 0;
    if (!in.columns[0].valid) {
      for (uint32_t row = 0; row < in.rows; ++row) {
        high += in.columns[0].values[row] >> 32;
        low += static_cast<uint32_t>(in.columns[0].values[row]);
      }
    } else {
      // A word of validity at a time, rather than a bit for each row.
      for (uint32_t row = 0; row < in.rows; row += 64) {
        uint32_t n = std::min(64u, in.rows - row);
        uint64_t valid = in.columns[0].valid[row / 64];
        for (uint32_t i = 0; i < n; ++i) {
          int64_t value = in.columns[0].values[row + i] &
                          -static_cast<int64_t>((valid >> i) & 1);
          high += value >> 32;
          low += static_cast<uint32_t>(value);
        }
      }
    }
    // The sum is high * 2^32 + low, which fits in 64 bits if, once low's
    // carry is in high, high fits in 32.
    high += static_cast<int64_t>(low >> 32);
    bool fits = high >= INT32_MIN && high <= INT32_MAX;
    auto sum = static_cast<int64_t>(static_cast<uint64_t>(high) << 32 |
                                    (low & 0xffffffff));
    int64_t& total = states.words[group * states.stride];
    *overflow |= !fits || !base::CheckedAdd(total, sum, &total);
    if (states.seen) {
      states.seen[group] |= CountValid(in) != 0;
    }
  }
  void Combine(const GroupMerge* merges,
               uint32_t count,
               GroupStates states,
               bool* overflow) const override {
    bool ovf = false;
    for (uint32_t i = 0; i < count; ++i) {
      int64_t& to = states.words[merges[i].into * states.stride];
      int64_t from = states.words[merges[i].from * states.stride];
      ovf |= !base::CheckedAdd(to, from, &to);
      if (states.seen) {
        states.seen[merges[i].into] |= states.seen[merges[i].from];
      }
    }
    *overflow |= ovf;
  }
  bool can_subtract() const override { return true; }
  void Subtract(const GroupMerge* merges,
                uint32_t count,
                GroupStates states,
                bool* overflow) const override {
    bool ovf = false;
    for (uint32_t i = 0; i < count; ++i) {
      int64_t& to = states.words[merges[i].into * states.stride];
      int64_t from = states.words[merges[i].from * states.stride];
      ovf |= !base::CheckedSub(to, from, &to);
    }
    *overflow |= ovf;
  }
  void Prefix(uint32_t count,
              GroupStates states,
              bool* overflow) const override {
    // The total stays in a register rather than waiting on each store.
    bool ovf = false;
    int64_t total = 0;
    for (uint32_t g = 0; g < count; ++g) {
      ovf |= !base::CheckedAdd(total, states.words[g * states.stride], &total);
      states.words[g * states.stride] = total;
    }
    *overflow |= ovf;
  }
  void Finalize(GroupStates states,
                const uint32_t* groups,
                uint32_t count,
                int64_t* values,
                BitVector* valid) const override {
    for (uint32_t i = 0; i < count; ++i) {
      values[i] = states.words[groups[i] * states.stride];
    }
    FinalizeSeen(states, groups, count, valid);
  }
};

// MIN or MAX of numbers, kept masked so a zeroed state is empty and the wanted
// value is the unsigned maximum. A double's bits are first made to order as
// integers do, with DoubleKey.
template <bool kDoubles>
class Extreme final : public AggregateFunction {
 public:
  Extreme(std::string_view name, uint64_t mask)
      : AggregateFunction(name, {Type()}, Type()), mask_(mask) {}
  uint32_t state_words() const override { return 1; }
  bool tracks_seen() const override { return true; }
  void Update(const AggregateInput& in,
              const uint32_t* groups,
              GroupStates states,
              bool*) const override {
    const int64_t* values = in.columns[0].values;
    const uint64_t* valids = in.columns[0].valid;
    uint32_t rows = in.rows;
    uint64_t mask = mask_;
    for (uint32_t row = 0; row < rows; ++row) {
      bool valid = IsValid(valids, row);
      uint32_t group = groups[row];
      auto& state =
          reinterpret_cast<uint64_t&>(states.words[group * states.stride]);
      uint64_t value = Encode(values[row], mask) & -uint64_t{valid};
      state = std::max(state, value);
      if (states.seen) {
        states.seen[group] |= valid;
      }
    }
  }
  void UpdateGroup(const AggregateInput& in,
                   uint32_t group,
                   GroupStates states,
                   bool*) const override {
    auto& state =
        reinterpret_cast<uint64_t&>(states.words[group * states.stride]);
    uint64_t best = state;
    for (uint32_t row = 0; row < in.rows; ++row) {
      bool valid = IsValid(in.columns[0].valid, row);
      uint64_t value =
          Encode(in.columns[0].values[row], mask_) & -uint64_t{valid};
      best = std::max(best, value);
    }
    state = best;
    if (states.seen) {
      states.seen[group] |= CountValid(in) != 0;
    }
  }
  void Combine(const GroupMerge* merges,
               uint32_t count,
               GroupStates states,
               bool*) const override {
    for (uint32_t i = 0; i < count; ++i) {
      auto& to = reinterpret_cast<uint64_t&>(
          states.words[merges[i].into * states.stride]);
      to = std::max(to, static_cast<uint64_t>(
                            states.words[merges[i].from * states.stride]));
      if (states.seen) {
        states.seen[merges[i].into] |= states.seen[merges[i].from];
      }
    }
  }
  void Finalize(GroupStates states,
                const uint32_t* groups,
                uint32_t count,
                int64_t* values,
                BitVector* valid) const override {
    uint64_t mask = mask_;
    for (uint32_t i = 0; i < count; ++i) {
      auto value = static_cast<int64_t>(
          static_cast<uint64_t>(states.words[groups[i] * states.stride]) ^
          mask);
      values[i] = kDoubles ? base::OrderedFloatBits(value) : value;
    }
    FinalizeSeen(states, groups, count, valid);
  }

 private:
  static StorageType Type() {
    return kDoubles ? StorageType{Double{}} : StorageType{Int64{}};
  }
  static uint64_t Encode(int64_t value, uint64_t mask) {
    return static_cast<uint64_t>(kDoubles ? DoubleKey(value) : value) ^ mask;
  }

  const uint64_t mask_;
};

// SUM of doubles, added in arrival order, so it cannot subtract exactly.
class DoubleSum final : public AggregateFunction {
 public:
  DoubleSum() : AggregateFunction("SUM", {Double{}}, Double{}) {}
  uint32_t state_words() const override { return 2; }
  bool tracks_seen() const override { return false; }
  void Update(const AggregateInput& in,
              const uint32_t* groups,
              GroupStates states,
              bool*) const override {
    for (uint32_t row = 0; row < in.rows; ++row) {
      bool valid = IsValid(in.columns[0].valid, row);
      int64_t* state = &states.words[groups[row] * states.stride];
      Add(state, AsDouble(in.columns[0].values[row] & -int64_t{valid}), valid);
    }
  }
  void UpdateGroup(const AggregateInput& in,
                   uint32_t group,
                   GroupStates states,
                   bool*) const override {
    int64_t* state = &states.words[group * states.stride];
    double total = AsDouble(state[0]);
    for (uint32_t row = 0; row < in.rows; ++row) {
      bool valid = IsValid(in.columns[0].valid, row);
      total += AsDouble(in.columns[0].values[row] & -int64_t{valid});
    }
    state[0] = Bits(total);
    state[1] += CountValid(in);
  }
  void Combine(const GroupMerge* merges,
               uint32_t count,
               GroupStates states,
               bool*) const override {
    for (uint32_t i = 0; i < count; ++i) {
      int64_t* to = &states.words[merges[i].into * states.stride];
      const int64_t* from = &states.words[merges[i].from * states.stride];
      to[0] = Bits(AsDouble(to[0]) + AsDouble(from[0]));
      to[1] += from[1];
    }
  }
  void Finalize(GroupStates states,
                const uint32_t* groups,
                uint32_t count,
                int64_t* values,
                BitVector* valid) const override {
    for (uint32_t i = 0; i < count; ++i) {
      const int64_t* state = &states.words[groups[i] * states.stride];
      values[i] = state[0];
      valid->change(i, state[1] != 0);
    }
  }

 private:
  static void Add(int64_t* state, double value, bool valid) {
    state[0] = Bits(AsDouble(state[0]) + value);
    state[1] += valid;
  }
};

// MIN or MAX of strings: a group's extreme string, compared by bytes, null
// if it holds none. State: the string's pool id, 0 for none.
class StringExtreme final : public AggregateFunction {
 public:
  StringExtreme(std::string_view name, bool max)
      : AggregateFunction(name, {String{}}, String{}), max_(max) {}
  uint32_t state_words() const override { return 1; }
  bool tracks_seen() const override { return false; }
  void Update(const AggregateInput& in,
              const uint32_t* groups,
              GroupStates states,
              bool*) const override {
    for (uint32_t row = 0; row < in.rows; ++row) {
      bool valid = IsValid(in.columns[0].valid, row);
      if (valid) {
        Keep(states, groups[row], in.columns[0].values[row]);
      }
    }
  }
  void UpdateGroup(const AggregateInput& in,
                   uint32_t group,
                   GroupStates states,
                   bool*) const override {
    for (uint32_t row = 0; row < in.rows; ++row) {
      bool valid = IsValid(in.columns[0].valid, row);
      if (valid) {
        Keep(states, group, in.columns[0].values[row]);
      }
    }
  }
  void Combine(const GroupMerge* merges,
               uint32_t count,
               GroupStates states,
               bool*) const override {
    for (uint32_t i = 0; i < count; ++i) {
      Keep(states, merges[i].into,
           states.words[merges[i].from * states.stride]);
    }
  }
  void Finalize(GroupStates states,
                const uint32_t* groups,
                uint32_t count,
                int64_t* values,
                BitVector* valid) const override {
    for (uint32_t i = 0; i < count; ++i) {
      values[i] = states.words[groups[i] * states.stride];
      valid->change(i, values[i] != 0);
    }
  }

 private:
  // Makes `id` group `group`'s string if it beats the one it has.
  void Keep(GroupStates states, uint32_t group, int64_t id) const {
    int64_t& best = states.words[group * states.stride];
    if (id == 0 || id == best) {
      return;
    }
    if (best != 0) {
      auto get = [&](int64_t raw) {
        return states.pool->Get(
            StringPool::Id::Raw(static_cast<uint32_t>(raw)));
      };
      base::StringView candidate = get(id);
      base::StringView current = get(best);
      if (max_ ? !(candidate > current) : !(candidate < current)) {
        return;
      }
    }
    best = id;
  }

  const bool max_;
};

// ARG_MAX(arg, value): the arg of the row with a group's largest value, null
// if no row holds a value. Rows whose value is null are skipped, and of rows
// tied for the largest, the first to be added wins. The state is a 3-state
// tag (empty, seen with null arg, or seen with valid arg), the largest value,
// and its arg. A double value is kept as its DoubleKey, so all values compare
// as integers.
template <bool kDoubles>
class ArgMax final : public AggregateFunction {
 public:
  ArgMax(StorageType arg, StorageType value)
      : AggregateFunction("ARG_MAX", {arg, value}, arg) {
    PERFETTO_DCHECK(value.Is<Double>() == kDoubles);
  }
  uint32_t state_words() const override { return 3; }
  bool tracks_seen() const override { return false; }
  void Update(const AggregateInput& in,
              const uint32_t* groups,
              GroupStates states,
              bool*) const override {
    for (uint32_t row = 0; row < in.rows; ++row) {
      Add(in, row, states.words + groups[row] * states.stride);
    }
  }
  void UpdateGroup(const AggregateInput& in,
                   uint32_t group,
                   GroupStates states,
                   bool*) const override {
    int64_t* state = states.words + group * states.stride;
    for (uint32_t row = 0; row < in.rows; ++row) {
      Add(in, row, state);
    }
  }
  void Combine(const GroupMerge* merges,
               uint32_t count,
               GroupStates states,
               bool*) const override {
    for (uint32_t i = 0; i < count; ++i) {
      int64_t* into = states.words + merges[i].into * states.stride;
      const int64_t* from = states.words + merges[i].from * states.stride;
      if (from[kState] != kEmpty &&
          (into[kState] == kEmpty || from[kValue] > into[kValue])) {
        std::copy(from, from + 3, into);
      }
    }
  }
  void Finalize(GroupStates states,
                const uint32_t* groups,
                uint32_t count,
                int64_t* values,
                BitVector* valid) const override {
    for (uint32_t i = 0; i < count; ++i) {
      const int64_t* state = states.words + groups[i] * states.stride;
      values[i] = state[kArg];
      valid->change(i, state[kState] == kValidArg);
    }
  }

 private:
  enum Word : uint32_t { kState, kValue, kArg };
  enum State : int64_t { kEmpty = 0, kNullArg = 1, kValidArg = 2 };

  void Add(const AggregateInput& in, uint32_t row, int64_t* state) const {
    if (!IsValid(in.columns[1].valid, row)) {
      return;
    }
    int64_t value = kDoubles ? DoubleKey(in.columns[1].values[row])
                             : in.columns[1].values[row];
    if (state[kState] != kEmpty && value <= state[kValue]) {
      return;
    }
    state[kState] = IsValid(in.columns[0].valid, row) ? kValidArg : kNullArg;
    state[kValue] = value;
    state[kArg] = in.columns[0].values[row];
  }
};

// PERCENTILE_DISC(value, fraction): the value that fraction of the way through
// a group's values in order, rounded down to one of them as in SQLite. Null if
// no row holds a value. The state is the list of the values, then the list last
// read and its result, as rows sharing a state each ask for it.
class PercentileDisc final : public AggregateFunction {
 public:
  // Without a `fraction` until it is bound.
  PercentileDisc(StorageType value, std::optional<double> fraction)
      : AggregateFunction("PERCENTILE_DISC",
                          {value},
                          value,
                          FunctionArguments{2, 2, 1}),
        doubles_(value.Is<Double>()),
        fraction_(fraction) {}
  base::StatusOr<const AggregateFunction*> Bind(
      const FunctionConstant& constant,
      ObjectArena* arena) const override {
    double fraction = -1;
    if (const auto* real = std::get_if<double>(&constant)) {
      fraction = *real;
    } else if (const auto* integer = std::get_if<int64_t>(&constant)) {
      fraction = static_cast<double>(*integer);
    }
    if (!(fraction >= 0 && fraction <= 1)) {
      return base::ErrStatus("a fraction from 0 to 1");
    }
    const AggregateFunction* bound =
        arena->New<PercentileDisc>(output(), fraction);
    return bound;
  }
  uint32_t state_words() const override { return 3; }
  bool tracks_seen() const override { return false; }
  void Update(const AggregateInput& in,
              const uint32_t* groups,
              GroupStates states,
              bool*) const override {
    for (uint32_t row = 0; row < in.rows; ++row) {
      Add(in, row, states, groups[row]);
    }
  }
  void UpdateGroup(const AggregateInput& in,
                   uint32_t group,
                   GroupStates states,
                   bool*) const override {
    for (uint32_t row = 0; row < in.rows; ++row) {
      Add(in, row, states, group);
    }
  }
  void Combine(const GroupMerge* merges,
               uint32_t count,
               GroupStates states,
               bool*) const override {
    for (uint32_t i = 0; i < count; ++i) {
      int64_t* into = states.words + merges[i].into * states.stride;
      const int64_t* from = states.words + merges[i].from * states.stride;
      into[kList] = states.lists->Join(static_cast<uint32_t>(into[kList]),
                                       static_cast<uint32_t>(from[kList]));
    }
  }
  void Finalize(GroupStates states,
                const uint32_t* groups,
                uint32_t count,
                int64_t* values,
                BitVector* valid) const override {
    for (uint32_t i = 0; i < count; ++i) {
      int64_t* state = states.words + groups[i] * states.stride;
      if (state[kRead] != state[kList]) {
        state[kResult] =
            Pick(states.lists->Read(static_cast<uint32_t>(state[kList])));
        state[kRead] = state[kList];
      }
      values[i] = state[kResult];
      valid->change(i, state[kList] != 0);
    }
  }

 private:
  enum Word : uint32_t { kList, kRead, kResult };

  std::string ConstantToString() const override {
    return fraction_ ? base::StackString<32>("%g", *fraction_).ToStdString()
                     : "?";
  }

  static void Add(const AggregateInput& in,
                  uint32_t row,
                  GroupStates states,
                  uint32_t group) {
    if (IsValid(in.columns[0].valid, row)) {
      int64_t* state = states.words + group * states.stride;
      state[kList] = states.lists->Append(static_cast<uint32_t>(state[kList]),
                                          in.columns[0].values[row]);
    }
  }

  int64_t Pick(base::Span<int64_t> values) const {
    PERFETTO_CHECK(fraction_);
    auto place = static_cast<uint64_t>(*fraction_ *
                                       static_cast<double>(values.size() - 1));
    int64_t* at = values.begin() + place;
    if (doubles_) {
      std::nth_element(
          values.begin(), at, values.end(),
          [](int64_t a, int64_t b) { return DoubleKey(a) < DoubleKey(b); });
    } else {
      std::nth_element(values.begin(), at, values.end());
    }
    return *at;
  }

  const bool doubles_;
  const std::optional<double> fraction_;
};

}  // namespace

void DescribeAggregateReads(base::Span<const AggregateCall> aggregates,
                            StepColumns* out) {
  for (const AggregateCall& call : aggregates) {
    for (uint32_t i = 0; i < call.function->columns().size(); ++i) {
      out->reads.push_back(call.columns[i]);
    }
  }
}

std::string AggregateFunction::ToString(
    base::Span<const std::string> columns) const {
  return CallToString(name_, arguments(), columns, ConstantToString());
}

base::Span<const AggregateFunction* const> AggregateFunctions() {
  // Flips every bit but the sign: the smallest value is the largest word.
  static constexpr uint64_t kMinMask = ~(uint64_t{1} << 63);
  // Flips the sign: words order as the values do, the least being zero.
  static constexpr uint64_t kMaxMask = uint64_t{1} << 63;
  static const Count kCountStar{};
  static const Count kCount{Int64{}};
  static const Count kDoubleCount{Double{}};
  static const Count kStringCount{String{}};
  static const Sum kSum{};
  static const DoubleSum kDoubleSum{};
  static const Extreme</*kDoubles=*/false> kMin("MIN", kMinMask);
  static const Extreme</*kDoubles=*/true> kDoubleMin("MIN", kMinMask);
  static const StringExtreme kStringMin("MIN", /*max=*/false);
  static const Extreme</*kDoubles=*/false> kMax("MAX", kMaxMask);
  static const Extreme</*kDoubles=*/true> kDoubleMax("MAX", kMaxMask);
  static const StringExtreme kStringMax("MAX", /*max=*/true);
  static const ArgMax</*kDoubles=*/false> kArgMaxInt[] = {
      {Int64{}, Int64{}},
      {Double{}, Int64{}},
      {String{}, Int64{}},
  };
  static const ArgMax</*kDoubles=*/true> kArgMaxDouble[] = {
      {Int64{}, Double{}},
      {Double{}, Double{}},
      {String{}, Double{}},
  };
  static const PercentileDisc kPercentileDisc(Int64{}, std::nullopt);
  static const PercentileDisc kDoublePercentileDisc(Double{}, std::nullopt);
  static const AggregateFunction* const kAll[] = {
      &kCountStar,
      &kCount,
      &kDoubleCount,
      &kStringCount,
      &kSum,
      &kDoubleSum,
      &kMin,
      &kDoubleMin,
      &kStringMin,
      &kMax,
      &kDoubleMax,
      &kStringMax,
      &kArgMaxInt[0],
      &kArgMaxInt[1],
      &kArgMaxInt[2],
      &kArgMaxDouble[0],
      &kArgMaxDouble[1],
      &kArgMaxDouble[2],
      &kPercentileDisc,
      &kDoublePercentileDisc,
  };
  return kAll;
}

const AggregateFunction* FindAggregateFunction(std::string_view name,
                                               bool reads_columns) {
  for (const AggregateFunction* function : AggregateFunctions()) {
    if (base::CaseInsensitiveEqual(function->name(), name) &&
        function->columns().empty() != reads_columns) {
      return function;
    }
  }
  return nullptr;
}

const AggregateFunction* FindAggregateOverload(
    std::string_view name,
    base::Span<const StorageType> columns) {
  for (const AggregateFunction* function : AggregateFunctions()) {
    if (base::CaseInsensitiveEqual(function->name(), name) &&
        std::equal(columns.begin(), columns.end(), function->columns().begin(),
                   function->columns().end())) {
      return function;
    }
  }
  return nullptr;
}

namespace {

// Rewrites `count` results Finalize wrote to `values` as values of the
// function's output type, in place.
void StoreResults(const AggregateFunction& function,
                  int64_t* values,
                  uint32_t count) {
  if (!function.output().Is<String>()) {
    return;
  }
  // Narrowed in place: each id is written no later than its word is read.
  auto* bytes = reinterpret_cast<uint8_t*>(values);
  for (uint32_t i = 0; i < count; ++i) {
    int64_t value;
    memcpy(&value, bytes + i * sizeof(int64_t), sizeof(value));
    auto id = static_cast<uint32_t>(value);
    memcpy(bytes + i * sizeof(id), &id, sizeof(id));
  }
}

bool HoldsNulls(const AggregateFunction& function, const AggregateInput& in) {
  for (uint32_t i = 0; i < function.columns().size(); ++i) {
    if (in.columns[i].valid) {
      return true;
    }
  }
  return false;
}

}  // namespace

AggregateSet::AggregateSet(base::Span<const AggregateCall> calls)
    : calls_(calls) {
  for (const AggregateCall& call : calls_) {
    offsets_.push_back(state_words_);
    state_words_ += call.function->state_words();
    can_subtract_ &= call.function->can_subtract();
  }
}

AggregateStates::AggregateStates(OperatorState& state, const AggregateSet& set)
    : set_(&set),
      storage_(state.NewForState<FlexVector<AggregateStorage*>>()),
      input_(state.NewScratch<AggregateInputLoader>()),
      values_(state.NewScratch<FlexVector<int64_t>>()),
      valid_(state.NewScratch<BitVector>()) {
  for (uint32_t a = 0; a < set.size(); ++a) {
    storage_.push_back(&state.NewForRun<AggregateStorage>());
  }
}

GroupStates AggregateStates::Of(uint32_t a,
                                const GroupWords& words,
                                bool nulls) {
  return storage_[a]->States(set_->call(a), words.words + set_->offset(a),
                             words.stride, words.groups, nulls);
}

bool AggregateStates::given_nulls() const {
  for (const AggregateStorage* storage : storage_) {
    if (storage->given_nulls()) {
      return true;
    }
  }
  return false;
}

void AggregateStates::Update(const RowBatch& batch,
                             const uint32_t* rows,
                             uint32_t count,
                             const uint32_t* groups,
                             const GroupWords& to,
                             bool reused,
                             bool* overflow) {
  for (uint32_t a = 0; a < set_->size(); ++a) {
    const AggregateFunction& function = set_->function(a);
    AggregateInput in;
    input_.Load(batch, set_->call(a), rows, count, &in);
    GroupStates states = Of(a, to, HoldsNulls(function, in));
    if (!groups) {
      function.UpdateGroup(in, 0, states, overflow);
      continue;
    }
    if (reused && states.seen) {
      for (uint32_t i = 0; i < count; ++i) {
        states.seen[groups[i]] = 0;
      }
    }
    function.Update(in, groups, states, overflow);
  }
}

void AggregateStates::Combine(base::Span<const GroupMerge> merges,
                              const GroupWords& to,
                              bool* overflow) {
  for (uint32_t a = 0; a < set_->size(); ++a) {
    set_->function(a).Combine(merges.data(),
                              static_cast<uint32_t>(merges.size()),
                              Of(a, to, /*nulls=*/false), overflow);
  }
}

void AggregateStates::Subtract(base::Span<const GroupMerge> merges,
                               const GroupWords& to,
                               bool* overflow) {
  for (uint32_t a = 0; a < set_->size(); ++a) {
    set_->function(a).Subtract(merges.data(),
                               static_cast<uint32_t>(merges.size()),
                               Of(a, to, /*nulls=*/false), overflow);
  }
}

void AggregateStates::Prefix(uint32_t count,
                             const GroupWords& to,
                             bool* overflow) {
  for (uint32_t a = 0; a < set_->size(); ++a) {
    set_->function(a).Prefix(count, Of(a, to, /*nulls=*/false), overflow);
  }
}

void AggregateStates::AddResults(const uint32_t* groups,
                                 const GroupWords& from,
                                 bool no_rows,
                                 Context& context,
                                 RowBatch* batch) {
  const Selection& selection = batch->selection();
  uint32_t count = batch->size();
  for (uint32_t a = 0; a < set_->size(); ++a) {
    const AggregateFunction& function = set_->function(a);
    GroupStates states = Of(a, from, /*nulls=*/no_rows);
    if (selection.prefix()) {
      AddResultColumn(
          function, FinalizeToBuffer(context, function, states, groups, count),
          batch);
      continue;
    }
    // Written at the batch's rows, as every column of it is.
    ColumnBuffer buffer = context.TakeBuffer(sizeof(int64_t));
    ColumnChunk& chunk = buffer.chunk();
    chunk.SizeValidity();
    chunk.validity.ClearAllBits();
    values_.resize(count);
    valid_.resize(count);
    function.Finalize(states, groups, count, values_.data(), &valid_);
    StoreResults(function, values_.data(), count);
    const uint16_t* indices = selection.indices();
    const auto* kept = reinterpret_cast<const uint8_t*>(values_.data());
    auto* to = chunk.Values<uint8_t>();
    size_t width = ValueWidth(function.output());
    for (uint32_t row = 0; row < count; ++row) {
      memcpy(to + indices[row] * width, kept + row * width, width);
      chunk.validity.change(indices[row], valid_.is_set(row));
    }
    AddResultColumn(function, std::move(buffer), batch);
  }
}

void AggregateStates::Clear() {
  for (AggregateStorage* storage : storage_) {
    storage->Clear();
  }
}

ColumnBuffer FinalizeToBuffer(Context& context,
                              const AggregateFunction& function,
                              GroupStates states,
                              const uint32_t* groups,
                              uint32_t count) {
  ColumnBuffer buffer = context.TakeBuffer(sizeof(int64_t));
  ColumnChunk& chunk = buffer.chunk();
  chunk.SizeValidity();
  function.Finalize(states, groups, count, chunk.Values<int64_t>(),
                    &chunk.validity);
  StoreResults(function, chunk.Values<int64_t>(), count);
  return buffer;
}

void AddResultColumn(const AggregateFunction& function,
                     ColumnBuffer buffer,
                     RowBatch* batch) {
  ColumnChunk& chunk = buffer.chunk();
  // Taken before moving the buffer, as arguments are evaluated in any order.
  ColumnView view = ColumnView::Reference(
      function.output(), chunk.Values<uint8_t>(), &chunk.validity);
  batch->AddColumn(view, std::move(buffer));
}

}  // namespace perfetto::trace_processor::core::exec
