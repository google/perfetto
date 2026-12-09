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
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/utils.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"

namespace perfetto::trace_processor::core::exec {

void AggregateInputLoader::Load(const ColumnView& column,
                                const Selection& selection,
                                const uint32_t* rows,
                                uint32_t count,
                                AggregateInput* out) {
  PERFETTO_DCHECK(IsFlat<Int64>(column) || IsFlat<Double>(column) ||
                  IsFlat<String>(column));
  // Where the `i`th row loaded is stored.
  auto index = [&](uint32_t i) {
    return column.Index(selection[rows ? rows[i] : i]);
  };
  const BitVector* validity = column.validity();
  out->rows = count;
  out->valid = nullptr;
  if (validity) {
    valid_.resize((count + 63) / 64);
    out->valid = valid_.data();
  }
  if (!rows && selection.prefix()) {
    // The rows are a run: their validity is read a word at a time, and
    // integers in place.
    for (uint32_t row = 0; validity && row < count; row += 64) {
      uint32_t n = std::min(64u, count - row);
      valid_[row / 64] = validity->ReadBits(column.Index(row), n);
    }
    if (column.type().Is<Int64>()) {
      out->values = static_cast<const int64_t*>(column.data()) + column.start();
      return;
    }
    values_.resize(count);
    if (column.type().Is<Double>()) {
      memcpy(values_.data(),
             static_cast<const double*>(column.data()) + column.start(),
             count * sizeof(double));
    } else {
      const auto* ids =
          static_cast<const StringPool::Id*>(column.data()) + column.start();
      for (uint32_t row = 0; row < count; ++row) {
        values_[row] = ids[row].raw_id();
      }
    }
    out->values = values_.data();
    return;
  }
  // Gathered, a word of rows at a time: each row's value and validity are read
  // from where it is stored, found once. Vector instructions do not speed up
  // gathers, and only add code.
  values_.resize(count);
  auto gather = [&](auto value_at) {
    for (uint32_t row = 0; row < count; row += 64) {
      uint32_t n = std::min(64u, count - row);
      uint64_t word = 0;
      PERFETTO_NO_VECTORIZE_LOOP
      for (uint32_t i = 0; i < n; ++i) {
        uint32_t at = index(row + i);
        values_[row + i] = value_at(at);
        word |= uint64_t{validity && validity->is_set(at)} << i;
      }
      if (validity) {
        valid_[row / 64] = word;
      }
    }
  };
  if (column.type().Is<Int64>()) {
    const auto* data = static_cast<const int64_t*>(column.data());
    gather([data](uint32_t at) { return data[at]; });
  } else if (column.type().Is<Double>()) {
    const auto* data = static_cast<const double*>(column.data());
    gather([data](uint32_t at) {
      int64_t bits;
      memcpy(&bits, &data[at], sizeof(bits));
      return bits;
    });
  } else {
    const auto* data = static_cast<const StringPool::Id*>(column.data());
    gather([data](uint32_t at) { return int64_t{data[at].raw_id()}; });
  }
  out->values = values_.data();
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

// How many rows of `in` hold a value.
uint32_t CountValid(const AggregateInput& in) {
  if (!in.valid) {
    return in.rows;
  }
  uint32_t count = 0;
  for (uint32_t row = 0; row < in.rows; row += 64) {
    uint32_t n = std::min(64u, in.rows - row);
    uint64_t mask = n == 64 ? ~uint64_t{0} : (uint64_t{1} << n) - 1;
    count +=
        static_cast<uint32_t>(PERFETTO_POPCOUNT(in.valid[row / 64] & mask));
  }
  return count;
}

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

// A double's bits, with a negative's flipped but its sign, so they order as
// integers as the doubles do. Undoes itself.
int64_t Ordered(int64_t bits) {
  return bits ^ static_cast<int64_t>(static_cast<uint64_t>(bits >> 63) >> 1);
}

// The double of `bits`' place in the order doubles compare in: -0 is 0, and
// every NaN is one NaN, above every other number.
int64_t DoubleKey(int64_t bits) {
  double value = AsDouble(bits);
  // Adding 0 turns -0 into 0.
  value = std::isnan(value) ? std::numeric_limits<double>::quiet_NaN()
                            : value + 0.0;
  return Ordered(Bits(value));
}

// COUNT(*), how many rows a group holds, or COUNT(column), how many of them
// hold a value.
class Count final : public AggregateFunction {
 public:
  explicit Count(bool star) : star_(star) {}
  StorageType output() const override { return Int64{}; }
  uint32_t state_words() const override { return 1; }
  bool reads_input() const override { return !star_; }
  bool tracks_seen() const override { return false; }
  void Update(const AggregateInput& in,
              const uint32_t* groups,
              GroupStates states,
              bool*) const override {
    if (star_ || !in.valid) {
      for (uint32_t row = 0; row < in.rows; ++row) {
        ++states.words[groups[row] * states.stride];
      }
      return;
    }
    for (uint32_t row = 0; row < in.rows; ++row) {
      bool valid = (in.valid[row / 64] >> (row % 64)) & 1;
      states.words[groups[row] * states.stride] += valid;
    }
  }
  void UpdateGroup(const AggregateInput& in,
                   uint32_t group,
                   GroupStates states,
                   bool*) const override {
    states.words[group * states.stride] += star_ ? in.rows : CountValid(in);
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

 private:
  const bool star_;
};

// SUM: the total of a group's values, null if it holds none. State: the
// total.
class Sum final : public AggregateFunction {
 public:
  StorageType output() const override { return Int64{}; }
  uint32_t state_words() const override { return 1; }
  bool reads_input() const override { return true; }
  bool tracks_seen() const override { return true; }
  void Update(const AggregateInput& in,
              const uint32_t* groups,
              GroupStates states,
              bool* overflow) const override {
    bool ovf = false;
    const int64_t* values = in.values;
    const uint64_t* valids = in.valid;
    uint32_t rows = in.rows;
    for (uint32_t row = 0; row < rows; ++row) {
      // A null row's value is stored too: masking it out avoids a branch.
      bool valid = !valids || ((valids[row / 64] >> (row % 64)) & 1);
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
    if (!in.valid) {
      for (uint32_t row = 0; row < in.rows; ++row) {
        high += in.values[row] >> 32;
        low += static_cast<uint32_t>(in.values[row]);
      }
    } else {
      // A word of validity at a time, rather than a bit for each row.
      for (uint32_t row = 0; row < in.rows; row += 64) {
        uint32_t n = std::min(64u, in.rows - row);
        uint64_t valid = in.valid[row / 64];
        for (uint32_t i = 0; i < n; ++i) {
          int64_t value =
              in.values[row + i] & -static_cast<int64_t>((valid >> i) & 1);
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
    if (!states.seen) {
      valid->FillBits(0, count, true);
      return;
    }
    for (uint32_t i = 0; i < count; ++i) {
      valid->change(i, states.seen[groups[i]]);
    }
  }
};

// MIN or MAX of numbers, kept masked so a zeroed state is empty and the wanted
// value is the unsigned maximum. A double's bits
// are first made to order as integers do, with DoubleKey.
class Extreme final : public AggregateFunction {
 public:
  Extreme(uint64_t mask, bool doubles) : mask_(mask), doubles_(doubles) {}
  StorageType output() const override {
    return doubles_ ? StorageType{Double{}} : StorageType{Int64{}};
  }
  uint32_t state_words() const override { return 1; }
  bool reads_input() const override { return true; }
  bool tracks_seen() const override { return true; }
  void Update(const AggregateInput& in,
              const uint32_t* groups,
              GroupStates states,
              bool*) const override {
    const int64_t* values = in.values;
    const uint64_t* valids = in.valid;
    uint32_t rows = in.rows;
    uint64_t mask = mask_;
    for (uint32_t row = 0; row < rows; ++row) {
      bool valid = !valids || ((valids[row / 64] >> (row % 64)) & 1);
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
      bool valid = !in.valid || ((in.valid[row / 64] >> (row % 64)) & 1);
      uint64_t value = Encode(in.values[row], mask_) & -uint64_t{valid};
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
      values[i] = doubles_ ? Ordered(value) : value;
    }
    if (!states.seen) {
      valid->FillBits(0, count, true);
      return;
    }
    for (uint32_t i = 0; i < count; ++i) {
      valid->change(i, states.seen[groups[i]]);
    }
  }

 private:
  uint64_t Encode(int64_t value, uint64_t mask) const {
    return static_cast<uint64_t>(doubles_ ? DoubleKey(value) : value) ^ mask;
  }

  const uint64_t mask_;
  const bool doubles_;
};

// SUM of doubles, added in arrival order, so it cannot subtract exactly.
class DoubleSum final : public AggregateFunction {
 public:
  StorageType output() const override { return Double{}; }
  uint32_t state_words() const override { return 2; }
  bool reads_input() const override { return true; }
  bool tracks_seen() const override { return false; }
  void Update(const AggregateInput& in,
              const uint32_t* groups,
              GroupStates states,
              bool*) const override {
    for (uint32_t row = 0; row < in.rows; ++row) {
      bool valid = !in.valid || ((in.valid[row / 64] >> (row % 64)) & 1);
      int64_t* state = &states.words[groups[row] * states.stride];
      Add(state, AsDouble(in.values[row] & -int64_t{valid}), valid);
    }
  }
  void UpdateGroup(const AggregateInput& in,
                   uint32_t group,
                   GroupStates states,
                   bool*) const override {
    int64_t* state = &states.words[group * states.stride];
    double total = AsDouble(state[0]);
    for (uint32_t row = 0; row < in.rows; ++row) {
      bool valid = !in.valid || ((in.valid[row / 64] >> (row % 64)) & 1);
      total += AsDouble(in.values[row] & -int64_t{valid});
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
  explicit StringExtreme(bool max) : max_(max) {}
  StorageType output() const override { return String{}; }
  uint32_t state_words() const override { return 1; }
  bool reads_input() const override { return true; }
  bool tracks_seen() const override { return false; }
  void Update(const AggregateInput& in,
              const uint32_t* groups,
              GroupStates states,
              bool*) const override {
    for (uint32_t row = 0; row < in.rows; ++row) {
      bool valid = !in.valid || ((in.valid[row / 64] >> (row % 64)) & 1);
      if (valid) {
        Keep(states, groups[row], in.values[row]);
      }
    }
  }
  void UpdateGroup(const AggregateInput& in,
                   uint32_t group,
                   GroupStates states,
                   bool*) const override {
    for (uint32_t row = 0; row < in.rows; ++row) {
      bool valid = !in.valid || ((in.valid[row / 64] >> (row % 64)) & 1);
      if (valid) {
        Keep(states, group, in.values[row]);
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

}  // namespace

const AggregateFunction& GetAggregateFunction(const AggregateCall& call) {
  using Input = AggregateCall::Input;
  // Flips every bit but the sign: the smallest value is the largest word.
  static constexpr uint64_t kMinMask = ~(uint64_t{1} << 63);
  // Flips the sign: words order as the values do, the least being zero.
  static constexpr uint64_t kMaxMask = uint64_t{1} << 63;
  PERFETTO_DCHECK(CanAggregate(call.function, call.input));
  switch (call.function) {
    case AggregateCall::Function::kCountStar: {
      static const Count kCountStar(/*star=*/true);
      return kCountStar;
    }
    case AggregateCall::Function::kSum: {
      static const Sum kSum{};
      static const DoubleSum kDoubleSum{};
      return call.input == Input::kDouble
                 ? static_cast<const AggregateFunction&>(kDoubleSum)
                 : kSum;
    }
    case AggregateCall::Function::kCount: {
      static const Count kCount(/*star=*/false);
      return kCount;
    }
    case AggregateCall::Function::kMin: {
      static const Extreme kMin(kMinMask, /*doubles=*/false);
      static const Extreme kDoubleMin(kMinMask, /*doubles=*/true);
      static const StringExtreme kStringMin(/*max=*/false);
      if (call.input == Input::kString) {
        return kStringMin;
      }
      return call.input == Input::kDouble ? kDoubleMin : kMin;
    }
    case AggregateCall::Function::kMax: {
      static const Extreme kMax(kMaxMask, /*doubles=*/false);
      static const Extreme kDoubleMax(kMaxMask, /*doubles=*/true);
      static const StringExtreme kStringMax(/*max=*/true);
      if (call.input == Input::kString) {
        return kStringMax;
      }
      return call.input == Input::kDouble ? kDoubleMax : kMax;
    }
  }
  PERFETTO_FATAL("For GCC");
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

ColumnView ResultView(const AggregateFunction& function,
                      const ColumnBuffer& buffer) {
  ColumnChunk& chunk = buffer.chunk();
  return ColumnView::Reference(function.output(), chunk.Values<uint8_t>(),
                               &chunk.validity);
}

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

}  // namespace perfetto::trace_processor::core::exec
