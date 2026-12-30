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

#include "src/trace_processor/core/exec/sort.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numeric>
#include <optional>
#include <utility>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_macros.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/filter_kernels.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/row_layout.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/common/string_ranks.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/ops.h"

namespace perfetto::trace_processor::core::exec {
namespace {

// Records `column`'s string at each row `selection` keeps, and whether it has
// one, adding each string to those to rank.
void AppendStrings(const ColumnView& column,
                   const Selection& selection,
                   FlexVector<StringPool::Id>* ids,
                   BitVector* present,
                   StringRanks* ranks) {
  bool sparse = column.kind().Is<ColumnView::SparseColumn>();
  const auto* data = static_cast<const StringPool::Id*>(
      sparse ? column.sparse_data() : column.data());
  const ChunkBits* validity = column.validity();
  uint32_t popcount[kChunkSize / 64];
  if (sparse) {
    validity->PrefixPopcountInto(popcount);
  }
  uint32_t start = column.start();
  uint32_t count = selection.size();
  Selection::Local rows = selection.local();
  for (uint32_t row = 0; row < count; ++row) {
    uint32_t index = start + rows[row];
    bool valid = !validity || validity->is_set(index);
    if (valid && sparse) {
      index = filter::SparseStorageIndex(index, validity, popcount);
    }
    ids->push_back(valid ? data[index] : StringPool::Id::Null());
    present->push_back(valid);
    if (valid) {
      ranks->Add(data[index]);
    }
  }
}

}  // namespace

std::optional<SortedRows::KeyType> SortedRows::GetKeyType(
    const ColumnView& column,
    bool strings) {
  switch (column.kind().index()) {
    case ColumnView::Kind::GetTypeIndex<ColumnView::SequenceColumn>():
      return KeyType{RowLayout::Type::kUint32, false};
    case ColumnView::Kind::GetTypeIndex<ColumnView::FlatColumn>():
    case ColumnView::Kind::GetTypeIndex<ColumnView::SparseColumn>():
      switch (column.type().index()) {
        case StorageType::GetTypeIndex<Id>():
          // Only a sparse column stores ids: as their positions in storage.
          return KeyType{RowLayout::Type::kUint32, false};
        case StorageType::GetTypeIndex<Uint32>():
          return KeyType{RowLayout::Type::kUint32, false};
        case StorageType::GetTypeIndex<Int32>():
          return KeyType{RowLayout::Type::kInt32, false};
        case StorageType::GetTypeIndex<Int64>():
          return KeyType{RowLayout::Type::kInt64, false};
        case StorageType::GetTypeIndex<Double>():
          return KeyType{RowLayout::Type::kDouble, false};
        case StorageType::GetTypeIndex<String>():
          if (strings) {
            return KeyType{RowLayout::Type::kUint32, true};
          }
          return std::nullopt;
        default:
          return std::nullopt;
      }
    case ColumnView::Kind::GetTypeIndex<ColumnView::VariantColumn>():
      return std::nullopt;
    default:
      PERFETTO_FATAL("Unreachable");
  }
  PERFETTO_FATAL("Unknown column kind");
}

base::Status SortedRows::Append(const RowBatch& in,
                                base::Span<const SortKey> keys,
                                const StringPool* pool,
                                Context& context) {
  return Store(in, keys, pool, context, nullptr);
}

base::Status SortedRows::AppendLaidOut(const RowBatch& in,
                                       base::Span<const SortKey> keys,
                                       const StringPool* pool,
                                       Context& context,
                                       const uint8_t* laid_out) {
  return Store(in, keys, pool, context, laid_out);
}

base::Status SortedRows::Store(const RowBatch& in,
                               base::Span<const SortKey> keys,
                               const StringPool* pool,
                               Context& context,
                               const uint8_t* laid_out) {
  if (in.size() == 0) {
    return base::OkStatus();
  }
  RETURN_IF_ERROR(CheckKeys(in, keys, pool));
  uint64_t at = uint64_t{rows_.size()} * layout_.stride();
  keys_.resize(at + uint64_t{in.size()} * layout_.stride());
  if (laid_out) {
    memcpy(keys_.data() + at, laid_out, uint64_t{in.size()} * layout_.stride());
  } else {
    LayOutKeys(in, keys, keys_.data() + at);
  }
  for (uint32_t k = 0; k < keys.size(); ++k) {
    if (types_[k].string) {
      // Laid out by Sort(), once every string is in and ranked.
      AppendStrings(in.column(keys[k].column), in.selection(), &strings_[k].ids,
                    &strings_[k].present, &ranks_);
    }
  }
  return rows_.Append(in, context);
}

base::Status SortedRows::CheckKeys(const RowBatch& in,
                                   base::Span<const SortKey> keys,
                                   const StringPool* pool) {
  bool first = types_.empty() && !keys.empty();
  for (uint32_t k = 0; k < keys.size(); ++k) {
    std::optional<KeyType> type =
        GetKeyType(in.column(keys[k].column), pool != nullptr);
    if (!type || (!first && (types_[k].layout != type->layout ||
                             types_[k].string != type->string))) {
      return base::ErrStatus(
          "key %u must be a column of numbers, or of strings, of one type",
          k + 1);
    }
  }
  if (first) {
    // Record the types only after every key is checked. Otherwise an error
    // could leave types set with no matching row layout. Every key is laid
    // out as nullable, because nullability can change from batch to batch.
    columns_.clear();
    for (uint32_t k = 0; k < keys.size(); ++k) {
      types_.push_back(*GetKeyType(in.column(keys[k].column), true));
      columns_.push_back({types_[k].layout, true, keys[k].descending});
    }
    layout_.Assign(columns_.span());
    strings_.resize(keys.size());
    pool_ = pool;
  }
  return base::OkStatus();
}

void SortedRows::LayOutKeys(const RowBatch& in,
                            base::Span<const SortKey> keys,
                            uint8_t* rows) const {
  for (uint32_t k = 0; k < keys.size(); ++k) {
    const ColumnView& column = in.column(keys[k].column);
    const RowLayout::Slot& slot = layout_.slot(k);
    bool sparse = column.kind().Is<ColumnView::SparseColumn>();
    if (column.kind().Is<ColumnView::SequenceColumn>() ||
        (sparse && column.type().Is<Id>())) {
      WriteLayoutColumn<uint32_t>(column, in.selection(), slot, rows,
                                  [](uint32_t index) { return index; });
      continue;
    }
    if (types_[k].string) {
      continue;
    }
    const void* data = sparse ? column.sparse_data() : column.data();
    switch (types_[k].layout) {
      case RowLayout::Type::kUint32:
        WriteLayoutColumn<uint32_t>(
            column, in.selection(), slot, rows, [data](uint32_t index) {
              return static_cast<const uint32_t*>(data)[index];
            });
        break;
      case RowLayout::Type::kInt32:
        WriteLayoutColumn<int32_t>(
            column, in.selection(), slot, rows, [data](uint32_t index) {
              return static_cast<const int32_t*>(data)[index];
            });
        break;
      case RowLayout::Type::kInt64:
        WriteLayoutColumn<int64_t>(
            column, in.selection(), slot, rows, [data](uint32_t index) {
              return static_cast<const int64_t*>(data)[index];
            });
        break;
      case RowLayout::Type::kDouble:
        WriteLayoutColumn<double>(
            column, in.selection(), slot, rows, [data](uint32_t index) {
              return static_cast<const double*>(data)[index];
            });
        break;
    }
  }
}

std::optional<StringPool::Id> SortedRows::string(uint32_t key,
                                                 uint32_t row) const {
  const Strings& strings = strings_[key];
  if (!strings.present.is_set(row)) {
    return std::nullopt;
  }
  return strings.ids[row];
}

void SortedRows::Sort() {
  uint32_t rows = rows_.size();
  if (ranks_.size()) {
    ranks_.Rank(*pool_);
  }
  for (uint32_t k = 0; k < types_.size(); ++k) {
    if (!types_[k].string) {
      continue;
    }
    const Strings& strings = strings_[k];
    RowLayout::Write<uint32_t>(
        layout_.slot(k), rows,
        [&](uint32_t row, uint32_t* out) {
          if (!strings.present.is_set(row)) {
            return false;
          }
          *out = *ranks_.Find(strings.ids[row]);
          return true;
        },
        keys_.data());
  }
  order_.resize(rows);
  std::iota(order_.data(), order_.data() + rows, 0u);
  if (layout_.stride()) {
    base::Span<uint32_t> order(order_.data(), order_.data() + rows);
    core::ops::SortRowLayout(
        base::Span<const uint8_t>(keys_.data(), keys_.data() + keys_.size()),
        layout_.stride(), &order);
  }
}

uint32_t SortedRows::Gather(RowBatch* out, uint32_t at, Context& context) {
  auto count =
      std::min(kMaxBatchRows, static_cast<uint32_t>(order_.size()) - at);
  const uint32_t* begin = order_.data() + at;
  return rows_.Gather(out, base::Span<const uint32_t>(begin, begin + count),
                      context);
}

uint32_t SortedRows::GatherInPlace(RowBatch* out,
                                   uint32_t at,
                                   Context& context) {
  auto count =
      std::min(kMaxBatchRows, static_cast<uint32_t>(order_.size()) - at);
  const uint32_t* begin = order_.data() + at;
  return rows_.GatherInPlace(
      out, base::Span<const uint32_t>(begin, begin + count), context);
}

void SortedRows::Place() {
  base::Span<const uint32_t> order(order_.data(), order_.data() + size());
  placed_ = rows_.Place(order, &in_place_);
}

void SortedRows::EndRun(uint64_t kept) {
  types_.clear();
  strings_.clear();
  ranks_.Clear();
  pool_ = nullptr;
  Empty(&keys_, kept);
  Empty(&rows_, kept);
  Empty(&order_, kept);
  in_place_.batches.clear();
  placed_ = false;
  Empty(&in_place_.batch, kept);
  Empty(&in_place_.row, kept);
}

void SortedRows::Clear() {
  EndRun(std::numeric_limits<uint64_t>::max());
}

Sort::Sort(SortSpec spec) : spec_(std::move(spec)) {}

Breaker::State* Sort::CreateState(Context& context) const {
  auto state = context.NewState<State>();
  state->rows.SetUnread(&unread_);
  return state;
}

bool Sort::Consume(const RowBatch& in, Breaker::State& state) const {
  auto& s = static_cast<State&>(state);
  base::Status status = s.rows.Append(in, spec_.keys, spec_.pool, s.context());
  if (!status.ok()) {
    s.Fail(base::ErrStatus("%s: %s", spec_.stage, status.c_message()));
    return false;
  }
  return true;
}

bool Sort::Finalize(Breaker::State& state) const {
  auto& s = static_cast<State&>(state);
  s.rows.Sort();
  if (in_place_) {
    s.rows.Place();
  }
  return true;
}

const RowsInPlace* Sort::InPlace(const OperatorState& state) const {
  return state.Cast<State>().rows.placed();
}

bool Sort::Serve(RowBatch& out, Breaker::State& state) const {
  auto& s = static_cast<State&>(state);
  if (s.emitted == s.rows.size()) {
    return false;
  }
  if (s.rows.placed()) {
    uint32_t count = std::min(kMaxBatchRows, s.rows.size() - s.emitted);
    out.SetRowCount(count);
    s.emitted += count;
    return true;
  }
  s.emitted += s.rows.GatherInPlace(&out, s.emitted, s.context());
  return true;
}

GroupedSort::GroupedSort(GroupedSortSpec spec) : spec_(std::move(spec)) {}

Breaker::State* GroupedSort::CreateState(Context& context) const {
  auto state = context.NewState<State>();
  state->rows.SetUnread(&unread_);
  return state;
}

bool GroupedSort::Consume(const RowBatch& in, Breaker::State& state) const {
  auto& s = static_cast<State&>(state);
  uint32_t count = in.size();
  if (count == 0) {
    return true;
  }
  uint64_t at = s.groups.size();
  s.groups.resize(at + count);
  if (std::optional<uint32_t> bad =
          s.group_table.FindOrCreate(in, spec_.groups, s.groups.data() + at)) {
    s.groups.resize(at);
    s.Fail(KeyTypeError(spec_.stage, *bad));
    return false;
  }
  base::Status status = s.rows.Append(in, spec_.keys, nullptr, s.context());
  if (!status.ok()) {
    s.Fail(base::ErrStatus("%s: %s", spec_.stage, status.c_message()));
    return false;
  }
  return true;
}

// Sorts by the keys, if any, then does a stable counting sort by group, so
// each group's rows end up together and keep their sorted order.
bool GroupedSort::Finalize(Breaker::State& state) const {
  auto& s = static_cast<State&>(state);
  bool sorted = !spec_.keys.empty();
  if (sorted) {
    s.rows.Sort();
  }
  FlexVector<uint32_t>& order = s.rows.order();
  uint32_t rows = s.rows.size();
  uint32_t groups = s.group_table.size();
  const uint32_t* group_of_row = s.groups.data();
  s.next.clear();
  s.next.push_back_multiple(0, groups);
  uint32_t* PERFETTO_RESTRICT next = s.next.data();
  for (uint32_t row = 0; row < rows; ++row) {
    ++next[group_of_row[row]];
  }
  s.ordered_groups.resize(rows);
  uint32_t* PERFETTO_RESTRICT ordered_groups = s.ordered_groups.data();
  uint32_t start = 0;
  for (uint32_t group = 0; group < groups; ++group) {
    uint32_t end = start + next[group];
    std::fill(ordered_groups + start, ordered_groups + end, group);
    next[group] = start;
    start = end;
  }
  if (!sorted) {
    // With no keys, rows are placed in their group in input order.
    order.resize(rows);
    uint32_t* PERFETTO_RESTRICT grouped = order.data();
    for (uint32_t row = 0; row < rows; ++row) {
      grouped[next[group_of_row[row]]++] = row;
    }
    return true;
  }
  s.scratch.resize(rows);
  uint32_t* PERFETTO_RESTRICT grouped = s.scratch.data();
  for (uint32_t i = 0; i < rows; ++i) {
    uint32_t row = order[i];
    grouped[next[group_of_row[row]]++] = row;
  }
  std::swap(order, static_cast<FlexVector<uint32_t>&>(s.scratch));
  return true;
}

bool GroupedSort::Serve(RowBatch& out, Breaker::State& state) const {
  auto& s = static_cast<State&>(state);
  if (s.emitted == s.rows.size()) {
    return false;
  }
  uint32_t count = s.rows.Gather(&out, s.emitted, s.context());
  // In a buffer of its own, as the state can go before the batch does.
  ColumnBuffer buffer = s.context().TakeBuffer(sizeof(uint32_t));
  auto* groups = buffer.chunk().Values<uint32_t>();
  memcpy(groups, s.ordered_groups.data() + s.emitted,
         uint64_t{count} * sizeof(uint32_t));
  out.AddColumn(ColumnView::Reference(StorageType{Uint32{}}, groups),
                std::move(buffer));
  s.emitted += count;
  return true;
}

}  // namespace perfetto::trace_processor::core::exec
