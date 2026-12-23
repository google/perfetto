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

#include "src/trace_processor/core/exec/hash_aggregate.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <optional>
#include <type_traits>
#include <utility>

#include "perfetto/base/bits.h"
#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/murmur_hash.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/utils.h"
#include "perfetto/public/compiler.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {
namespace {

constexpr uint32_t kSaltShift = 48;
constexpr uint64_t kGroupMask = (uint64_t{1} << kSaltShift) - 1;
constexpr uint64_t kSaltMask = ~kGroupMask;

uint64_t Salt(uint64_t hash) {
  return hash & kSaltMask;
}

uint32_t GroupFromSlot(uint64_t slot) {
  return static_cast<uint32_t>(slot & kGroupMask) - 1;
}

// Calls `fn(row)` for each row in [0, count) that is null in `validity`,
// reading the bits from `start` 64 at a time.
template <typename Fn>
PERFETTO_ALWAYS_INLINE inline void ForEachNull(const BitVector& validity,
                                               uint32_t start,
                                               uint32_t count,
                                               Fn fn) {
  for (uint32_t row = 0; row < count; row += 64) {
    uint32_t n = std::min(64u, count - row);
    uint64_t nulls = ~validity.ReadBits(start + row, n) & LowBits(n);
    for (; nulls; nulls &= nulls - 1) {
      fn(row + base::CountTrailZeros64(nulls));
    }
  }
}

// Copies the column's values for the selected rows into `out` as int64.
template <typename T>
void Gather(const ColumnView& column,
            const Selection& selection,
            uint32_t count,
            int64_t* out) {
  const auto* data = column.Values<T>();
  if (selection.prefix()) {
    if constexpr (std::is_same_v<T, int64_t>) {
      memcpy(out, data, count * sizeof(int64_t));
    } else {
      for (uint32_t row = 0; row < count; ++row) {
        out[row] = data[row];
      }
    }
    return;
  }
  // A gather, which vector instructions do not speed up.
  PERFETTO_NO_VECTORIZE_LOOP
  for (uint32_t row = 0; row < count; ++row) {
    out[row] = data[selection[row]];
  }
}

}  // namespace

std::optional<ValueType> GroupTable::Load(const ColumnView& column,
                                          const Selection& selection,
                                          uint32_t k,
                                          uint32_t count) {
  int64_t* keys = Keys(k);
  std::optional<ValueType> kind;
  if (column.kind().Is<ColumnView::SequenceColumn>()) {
    kind = Int64{};
    if (selection.prefix()) {
      uint32_t start = column.start();
      for (uint32_t row = 0; row < count; ++row) {
        keys[row] = start + row;
      }
    } else {
      for (uint32_t row = 0; row < count; ++row) {
        keys[row] = column.Index(selection[row]);
      }
    }
  } else if (!column.kind().Is<ColumnView::FlatColumn>()) {
    return std::nullopt;
  } else if (column.type().Is<Uint32>()) {
    kind = Int64{};
    Gather<uint32_t>(column, selection, count, keys);
  } else if (column.type().Is<Int32>()) {
    kind = Int64{};
    Gather<int32_t>(column, selection, count, keys);
  } else if (column.type().Is<Int64>()) {
    kind = Int64{};
    Gather<int64_t>(column, selection, count, keys);
  } else if (column.type().Is<Double>()) {
    // A double is compared by its bits, made the same for equal values such
    // as 0.0 and -0.0.
    kind = Double{};
    const auto* data = static_cast<const double*>(column.data());
    if (selection.prefix()) {
      const auto* src = data + column.start();
      for (uint32_t row = 0; row < count; ++row) {
        keys[row] = static_cast<int64_t>(base::CanonicalFloatBits(src[row]));
      }
    } else {
      for (uint32_t row = 0; row < count; ++row) {
        keys[row] = static_cast<int64_t>(
            base::CanonicalFloatBits(data[column.Index(selection[row])]));
      }
    }
  } else if (column.type().Is<String>()) {
    // A string is compared by its interned id, and the null id is null.
    kind = String{};
    Gather<uint32_t>(column, selection, count, keys);
    uint64_t null_bit = uint64_t{1} << k;
    for (uint32_t row = 0; row < count; ++row) {
      nulls_[row] |= keys[row] == 0 ? null_bit : 0;
    }
  } else {
    return std::nullopt;
  }
  if (const BitVector* validity = column.validity()) {
    if (selection.prefix()) {
      uint64_t null_bit = uint64_t{1} << k;
      uint64_t* nulls = nulls_.data();
      ForEachNull(*validity, column.start(), count, [&](uint32_t row) {
        keys[row] = 0;
        nulls[row] |= null_bit;
      });
    } else {
      for (uint32_t row = 0; row < count; ++row) {
        bool valid = validity->is_set(column.Index(selection[row]));
        keys[row] = valid ? keys[row] : 0;
        nulls_[row] |= uint64_t{!valid} << k;
      }
    }
  }
  return kind;
}

std::optional<uint32_t> GroupTable::FindOrCreate(
    const RowBatch& batch,
    base::Span<const uint32_t> columns,
    uint32_t* groups) {
  return Lookup<true>(batch, batch.selection(), columns, groups);
}

std::optional<uint32_t> GroupTable::FindOrCreate(
    const RowBatch& batch,
    const Selection& rows,
    base::Span<const uint32_t> columns,
    uint32_t* groups) {
  return Lookup<true>(batch, rows, columns, groups);
}

std::optional<uint32_t> GroupTable::Find(const RowBatch& batch,
                                         base::Span<const uint32_t> columns,
                                         uint32_t* groups) {
  PERFETTO_DCHECK(!slots_.empty());
  return Lookup<false>(batch, batch.selection(), columns, groups);
}

template <bool kCreate>
std::optional<uint32_t> GroupTable::Lookup(const RowBatch& batch,
                                           const Selection& rows,
                                           base::Span<const uint32_t> columns,
                                           uint32_t* groups) {
  PERFETTO_CHECK(columns.size() <= kMaxKeys);
  PERFETTO_DCHECK(kinds_.empty() || kinds_.size() == columns.size());
  uint32_t count = rows.size();
  PERFETTO_DCHECK(count <= kMaxBatchRows);
  key_count_ = static_cast<uint32_t>(columns.size());
  keys_.resize(uint64_t{key_count_} * kMaxBatchRows);
  nulls_.resize(count);
  memset(nulls_.data(), 0, count * sizeof(uint64_t));
  bool first = kinds_.empty();
  for (uint32_t k = 0; k < columns.size(); ++k) {
    std::optional<ValueType> kind =
        Load(batch.column(columns[k]), rows, k, count);
    if (!kind || (!first && kinds_[k] != *kind)) {
      // Only keep the first batch's kinds if every column is a valid key.
      if (first) {
        kinds_.clear();
      }
      return k;
    }
    if (first) {
      kinds_.push_back(*kind);
    }
  }
  stride_ = static_cast<uint32_t>(columns.size()) + 1 + payload_words_;

  if constexpr (kCreate) {
    Grow(size() + count);
  }
  bool any_null = false;
  for (uint32_t row = 0; row < count; ++row) {
    any_null |= nulls_[row] != 0;
  }
  if (key_count_ == 1 && !any_null) {
    FindValues<kCreate>(count, groups);
    return std::nullopt;
  }
  uint64_t mask = slots_.size() - 1;
  const int64_t* stored_base = group_rows_.data();
  for (uint32_t row = 0; row < count; ++row) {
    uint64_t hash = Hash(row);
    uint64_t salt = Salt(hash);
    for (uint64_t at = hash & mask;; at = (at + 1) & mask) {
      uint64_t slot = slots_[at];
      if (slot == 0) {
        if constexpr (!kCreate) {
          groups[row] = kNoGroup;
          break;
        }
        uint32_t group = Add(row, hash);
        slots_[at] = salt | (group + 1);
        groups[row] = group;
        stored_base = group_rows_.data();
        break;
      }
      if (Salt(slot) == salt) {
        uint32_t group = GroupFromSlot(slot);
        if (Equal(stored_base, group, row)) {
          groups[row] = group;
          break;
        }
      }
    }
  }
  return std::nullopt;
}

template <bool kCreate>
void GroupTable::FindValues(uint32_t count, uint32_t* groups) {
  const int64_t* keys = Keys(0);
  uint64_t mask = slots_.size() - 1;
  const int64_t* stored_base = group_rows_.data();
  uint32_t stride = stride_;
  uint64_t hashes[kMaxBatchRows];
  for (uint32_t row = 0; row < count; ++row) {
    hashes[row] = base::MurmurHashValue(keys[row]);
  }
  constexpr uint32_t kPrefetch = 16;
  for (uint32_t row = 0; row < count; ++row) {
#if defined(__GNUC__) || defined(__clang__)
    if (row + kPrefetch < count) {
      __builtin_prefetch(&slots_[hashes[row + kPrefetch] & mask], 0, 1);
    }
#endif
    int64_t key = keys[row];
    uint64_t hash = hashes[row];
    uint64_t salt = Salt(hash);
    uint32_t group;
    for (uint64_t at = hash & mask;; at = (at + 1) & mask) {
      uint64_t slot = slots_[at];
      if (slot == 0) {
        if constexpr (!kCreate) {
          group = kNoGroup;
          break;
        }
        group = Add(row, hash);
        slots_[at] = salt | (group + 1);
        stored_base = group_rows_.data();
        break;
      }
      if (Salt(slot) == salt) {
        uint32_t candidate = GroupFromSlot(slot);
        const int64_t* stored = stored_base + uint64_t{candidate} * stride;
        // A null group's salt never matches key 0's, the only key it stores.
        if (stored[1] == key) {
          group = candidate;
          break;
        }
      }
    }
    groups[row] = group;
  }
}

uint32_t GroupTable::Add(uint32_t row, uint64_t hash) {
  uint32_t group = size();
  hashes_.push_back(hash);
  group_rows_.push_back(static_cast<int64_t>(nulls_[row]));
  for (uint32_t k = 0; k < key_count_; ++k) {
    group_rows_.push_back(Keys(k)[row]);
  }
  group_rows_.push_back_multiple(0, payload_words_);
  return group;
}

uint64_t GroupTable::Hash(uint32_t row) const {
  if (key_count_ == 1 && !nulls_[row]) {
    return base::MurmurHashValue(Keys(0)[row]);
  }
  if (key_count_ == 2 && !nulls_[row]) {
    return base::MurmurHashCombine(Keys(0)[row], Keys(1)[row]);
  }
  base::MurmurHashCombiner hasher;
  for (uint32_t k = 0; k < key_count_; ++k) {
    hasher.Combine(Keys(k)[row]);
  }
  if (nulls_[row]) {
    hasher.Combine(nulls_[row]);
  }
  return hasher.digest();
}

bool GroupTable::Equal(const int64_t* stored_base,
                       uint32_t group,
                       uint32_t row) const {
  const int64_t* stored = stored_base + uint64_t{group} * stride_;
  if (static_cast<uint64_t>(stored[0]) != nulls_[row]) {
    return false;
  }
  switch (key_count_) {
    case 1:
      return stored[1] == Keys(0)[row];
    case 2:
      return stored[1] == Keys(0)[row] && stored[2] == Keys(1)[row];
    default:
      for (uint32_t k = 0; k < key_count_; ++k) {
        if (stored[k + 1] != Keys(k)[row]) {
          return false;
        }
      }
      return true;
  }
}

void GroupTable::Place(uint32_t group) {
  uint64_t mask = slots_.size() - 1;
  uint64_t hash = hashes_[group];
  uint64_t salt = Salt(hash);
  uint64_t at = hash & mask;
  while (slots_[at] != 0) {
    at = (at + 1) & mask;
  }
  slots_[at] = salt | (group + 1);
}

// Doubles the slot count until at most two thirds of the slots are used.
void GroupTable::Grow(uint32_t groups) {
  uint64_t capacity = slots_.empty() ? 2 * kMaxBatchRows : slots_.size();
  while (uint64_t{groups} * 3 > capacity * 2) {
    capacity *= 2;
  }
  if (capacity == slots_.size()) {
    return;
  }
  slots_.clear();
  slots_.push_back_multiple(0, capacity);
  for (uint32_t group = 0; group < size(); ++group) {
    Place(group);
  }
}

void GroupTable::EndRun(uint64_t kept) {
  Clear();
  Empty(&slots_, kept);
  Empty(&hashes_, kept);
  Empty(&group_rows_, kept);
  Empty(&kinds_, kept);
  Empty(&keys_, kept);
  Empty(&nulls_, kept);
}

void GroupTable::Clear() {
  slots_.clear();
  hashes_.clear();
  group_rows_.clear();
  stride_ = 0;
  kinds_.clear();
}

Distinct::Distinct(FlexVector<uint32_t> columns)
    : columns_(std::move(columns)) {
  PERFETTO_CHECK(!columns_.empty() && columns_.size() <= GroupTable::kMaxKeys);
}

OperatorState* Distinct::MakeState(Context& context) const {
  return context.NewState<State>();
}

bool Distinct::Process(RowBatch& batch, OperatorState& state) const {
  State& s = state.Cast<State>();
  uint32_t count = batch.size();
  if (count == 0) {
    return true;
  }
  s.row_keys.resize(count);
  uint32_t next = s.keys.size();
  if (std::optional<uint32_t> bad =
          s.keys.FindOrCreate(batch, columns_, s.row_keys.data())) {
    s.Fail(KeyTypeError("DISTINCT", *bad));
    return false;
  }
  if (s.keys.size() == next + count) {
    return true;
  }
  // Keys are numbered in the order first seen, so a row is the first with
  // its key exactly when it got the next number.
  s.kept.resize(count);
  uint32_t* kept = s.kept.data();
  uint32_t n = 0;
  for (uint32_t i = 0; i < count; ++i) {
    kept[n] = i;
    bool first = s.row_keys[i] == next;
    n += first;
    next += first;
  }
  batch.mutable_selection().Keep(base::Span<const uint32_t>(kept, kept + n));
  return true;
}

namespace {

template <typename T>
void WriteValues(const int64_t* group_rows,
                 uint32_t stride,
                 uint32_t k,
                 uint32_t first,
                 uint32_t count,
                 T* out) {
  const int64_t* key = group_rows + uint64_t{first} * stride + 1 + k;
  for (uint32_t i = 0; i < count; ++i) {
    out[i] = static_cast<T>(key[uint64_t{i} * stride]);
  }
}

// Writes key `k` of groups [first, first + count) into `buffer` as `type`.
ColumnView WriteKeys(const int64_t* group_rows,
                     uint32_t stride,
                     uint32_t k,
                     uint32_t first,
                     uint32_t count,
                     StorageType type,
                     ColumnBuffer& buffer) {
  ColumnChunk& chunk = buffer.chunk();
  if (type.Is<Uint32>() || type.Is<String>()) {
    // Strings are stored as their interned id.
    WriteValues(group_rows, stride, k, first, count, chunk.Values<uint32_t>());
  } else if (type.Is<Int32>()) {
    WriteValues(group_rows, stride, k, first, count, chunk.Values<int32_t>());
  } else {
    // Int64 values are stored as is and doubles as their bits.
    WriteValues(group_rows, stride, k, first, count, chunk.Values<int64_t>());
  }
  void* data = chunk.Values<uint8_t>();
  bool nulls = false;
  for (uint32_t i = 0; i < count && !nulls; ++i) {
    auto bits = static_cast<uint64_t>(group_rows[uint64_t{first + i} * stride]);
    nulls = ((bits >> k) & 1) != 0;
  }
  if (!nulls) {
    return ColumnView::Reference(type, data);
  }
  chunk.SizeValidity();
  for (uint32_t i = 0; i < count; ++i) {
    auto bits = static_cast<uint64_t>(group_rows[uint64_t{first + i} * stride]);
    chunk.validity.change(i, ((bits >> k) & 1) == 0);
  }
  return ColumnView::Reference(type, data, &chunk.validity);
}

bool WriteKeyCell(const ColumnView& col,
                  uint32_t raw_row,
                  uint32_t k,
                  int64_t* dst_row) {
  if (const BitVector* validity = col.validity();
      validity && !validity->is_set(col.Index(raw_row))) {
    dst_row[0] |= static_cast<int64_t>(uint64_t{1} << k);
    dst_row[1 + k] = 0;
    return true;
  }
  if (col.kind().Is<ColumnView::SequenceColumn>()) {
    dst_row[1 + k] = col.Index(raw_row);
    return true;
  }
  if (!col.kind().Is<ColumnView::FlatColumn>()) {
    return false;
  }
  StorageType t = col.type();
  if (t.Is<Uint32>()) {
    dst_row[1 + k] = col.Values<uint32_t>()[raw_row];
  } else if (t.Is<Int32>()) {
    dst_row[1 + k] = col.Values<int32_t>()[raw_row];
  } else if (t.Is<Int64>()) {
    dst_row[1 + k] = col.Values<int64_t>()[raw_row];
  } else if (t.Is<Double>()) {
    const auto* data = static_cast<const double*>(col.data());
    dst_row[1 + k] = static_cast<int64_t>(
        base::CanonicalFloatBits(data[col.Index(raw_row)]));
  } else if (t.Is<String>()) {
    uint32_t id = col.Values<uint32_t>()[raw_row];
    dst_row[1 + k] = id;
    if (id == 0) {
      dst_row[0] |= static_cast<int64_t>(uint64_t{1} << k);
    }
  } else {
    return false;
  }
  return true;
}

}  // namespace

HashAggregate::HashAggregate(HashAggregateSpec spec)
    : spec_(std::move(spec)), aggregates_(spec_.aggregates) {}

Breaker::State* HashAggregate::CreateState(Context& context) const {
  auto state = context.NewState<State>(aggregates_);
  state->groups.set_payload_words(aggregates_.state_words());
  state->total.push_back_multiple(0, aggregates_.state_words());
  return state;
}

GroupWords HashAggregate::Groups(State& s) const {
  if (spec_.key_columns.empty()) {
    return {s.total.data(), aggregates_.state_words(), 1};
  }
  if (spec_.dense_key_index) {
    uint32_t groups = s.dense_group_count;
    uint32_t payload_offset =
        1 + static_cast<uint32_t>(spec_.key_columns.size());
    return {groups ? s.dense_rows.data() + payload_offset : nullptr,
            DenseStride(), groups};
  }
  uint32_t groups = s.groups.size();
  return {groups ? s.groups.payload(0) : nullptr, s.groups.row_stride(),
          groups};
}

bool HashAggregate::Consume(const RowBatch& in, Breaker::State& state) const {
  auto& s = static_cast<State&>(state);
  uint32_t rows = in.size();
  if (rows == 0) {
    return true;
  }
  // Find each row's group. Groups are numbered in the order first seen, so a
  // row starts a new group when its number equals the group count. With no
  // keys, every row is in the one group.
  s.consumed = true;
  uint32_t* row_groups = nullptr;
  if (spec_.dense_key_index) {
    const ColumnView& dense_col =
        in.column(spec_.key_columns[*spec_.dense_key_index]);
    PERFETTO_DCHECK(dense_col.kind().Is<ColumnView::FlatColumn>() &&
                    !dense_col.validity());
    const Selection& selection = in.selection();
    s.row_groups.resize(rows);
    row_groups = s.row_groups.data();
    uint32_t max_group = s.dense_group_count ? s.dense_group_count - 1 : 0;
    bool has_group = s.dense_group_count > 0;
    if (dense_col.type().Is<Int64>()) {
      const auto* vals = dense_col.Values<int64_t>();
      for (uint32_t i = 0; i < rows; ++i) {
        int64_t v = vals[selection[i]];
        PERFETTO_DCHECK(v >= 0 && static_cast<uint64_t>(v) < UINT32_MAX);
        auto g = static_cast<uint32_t>(v);
        row_groups[i] = g;
        if (!has_group || g > max_group) {
          max_group = g;
          has_group = true;
        }
      }
    } else if (dense_col.type().Is<Uint32>()) {
      const auto* vals = dense_col.Values<uint32_t>();
      for (uint32_t i = 0; i < rows; ++i) {
        uint32_t g = vals[selection[i]];
        row_groups[i] = g;
        if (!has_group || g > max_group) {
          max_group = g;
          has_group = true;
        }
      }
    } else {
      s.Fail(KeyTypeError("AGGREGATE", *spec_.dense_key_index));
      return false;
    }

    uint32_t stride = DenseStride();
    if (has_group && max_group >= s.dense_group_count) {
      uint32_t new_count = max_group + 1;
      s.dense_rows.push_back_multiple(
          0, uint64_t{new_count - s.dense_group_count} * stride);
      s.dense_seen.resize(new_count);
      s.dense_group_count = new_count;
    }

    auto key_count = static_cast<uint32_t>(spec_.key_columns.size());
    int64_t* base = s.dense_rows.data();
    for (uint32_t i = 0; i < rows; ++i) {
      uint32_t g = row_groups[i];
      if (s.dense_seen.is_set(g)) {
        continue;
      }
      s.dense_seen.set(g);
      uint32_t raw_row = selection[i];
      int64_t* dst_row = base + uint64_t{g} * stride;
      for (uint32_t k = 0; k < key_count; ++k) {
        if (!WriteKeyCell(in.column(spec_.key_columns[k]), raw_row, k,
                          dst_row)) {
          s.Fail(KeyTypeError("AGGREGATE", k));
          return false;
        }
      }
    }
    if (s.key_types.empty()) {
      for (uint32_t column : spec_.key_columns) {
        s.key_types.push_back(in.column(column).type());
      }
    }
  } else if (!spec_.key_columns.empty()) {
    s.row_groups.resize(rows);
    row_groups = s.row_groups.data();
    if (std::optional<uint32_t> bad =
            s.groups.FindOrCreate(in, spec_.key_columns, row_groups)) {
      s.Fail(KeyTypeError("AGGREGATE", *bad));
      return false;
    }
    if (s.key_types.empty()) {
      for (uint32_t column : spec_.key_columns) {
        s.key_types.push_back(in.column(column).type());
      }
    }
  }

  bool overflow = false;
  s.aggregates.Update(in, /*rows=*/nullptr, rows, row_groups, Groups(s),
                      /*reused=*/false, &overflow);
  if (overflow) {
    s.Fail(OverflowError("AGGREGATE"));
    return false;
  }

  return true;
}

bool HashAggregate::Finalize(Breaker::State&) const {
  return true;
}

bool HashAggregate::Serve(RowBatch& out, Breaker::State& state) const {
  auto& s = static_cast<State&>(state);
  GroupWords groups = Groups(s);
  if (s.emitted == groups.groups) {
    return false;
  }
  // Output up to a full batch of groups.
  uint32_t count = std::min(kMaxBatchRows, groups.groups - s.emitted);
  s.served_rows.resize(count);
  std::iota(s.served_rows.begin(), s.served_rows.end(), s.emitted);
  out.SetRowCount(count);
  if (!spec_.key_columns.empty()) {
    const int64_t* group_rows =
        spec_.dense_key_index ? s.dense_rows.data() : s.groups.group_row(0);
    uint32_t stride =
        spec_.dense_key_index ? DenseStride() : s.groups.row_stride();
    for (uint32_t k = 0; k < spec_.key_columns.size(); ++k) {
      ColumnBuffer buffer = s.context().TakeBuffer(ValueWidth(s.key_types[k]));
      ColumnView view = WriteKeys(group_rows, stride, k, s.emitted, count,
                                  s.key_types[k], buffer);
      out.AddColumn(view, std::move(buffer));
    }
  }
  // Without keys there is always one group, even with no rows.
  s.aggregates.AddResults(s.served_rows.data(), groups,
                          /*no_rows=*/!s.consumed, s.context(), &out);
  s.emitted += count;
  return true;
}

}  // namespace perfetto::trace_processor::core::exec
