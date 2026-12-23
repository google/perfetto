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
#include <numeric>
#include <optional>
#include <utility>

#include "perfetto/base/status.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/context.h"

namespace perfetto::trace_processor::core::exec {
namespace {

template <typename T>
void WriteValues(const GroupTable& groups,
                 uint32_t k,
                 uint32_t first,
                 uint32_t count,
                 T* out) {
  const int64_t* key = groups.group_row(first) + 1 + k;
  uint64_t stride = groups.row_stride();
  for (uint32_t i = 0; i < count; ++i) {
    out[i] = static_cast<T>(key[i * stride]);
  }
}

// Writes key `k` of groups [first, first + count) into `buffer` as `type`.
ColumnView WriteKeys(const GroupTable& groups,
                     uint32_t k,
                     uint32_t first,
                     uint32_t count,
                     StorageType type,
                     ColumnBuffer& buffer) {
  ColumnChunk& chunk = buffer.chunk();
  if (type.Is<Uint32>() || type.Is<String>()) {
    // Strings are stored as their interned id.
    WriteValues(groups, k, first, count, chunk.Values<uint32_t>());
  } else if (type.Is<Int32>()) {
    WriteValues(groups, k, first, count, chunk.Values<int32_t>());
  } else {
    // Int64 values are stored as is and doubles as their bits.
    WriteValues(groups, k, first, count, chunk.Values<int64_t>());
  }
  void* data = chunk.Values<uint8_t>();
  bool nulls = false;
  for (uint32_t i = 0; i < count && !nulls; ++i) {
    nulls = groups.IsNull(first + i, k);
  }
  if (!nulls) {
    return ColumnView::Reference(type, data);
  }
  chunk.SizeValidity();
  for (uint32_t i = 0; i < count; ++i) {
    chunk.validity.change(i, !groups.IsNull(first + i, k));
  }
  return ColumnView::Reference(type, data, &chunk.validity);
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
  if (!spec_.key_columns.empty()) {
    s.row_groups.resize(rows);
    row_groups = s.row_groups.data();
    if (std::optional<uint32_t> bad =
            s.groups.FindOrCreate(in, spec_.key_columns, row_groups)) {
      s.Fail(base::ErrStatus(
          "AGGREGATE: key %u must be a column holding one type", *bad + 1));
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
    s.Fail(base::ErrStatus("AGGREGATE: integer overflow"));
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
  for (uint32_t k = 0; k < spec_.key_columns.size(); ++k) {
    ColumnBuffer buffer = s.context().TakeBuffer(ValueWidth(s.key_types[k]));
    ColumnView view =
        WriteKeys(s.groups, k, s.emitted, count, s.key_types[k], buffer);
    out.AddColumn(view, std::move(buffer));
  }
  // Without keys there is always one group, even with no rows.
  s.aggregates.AddResults(s.served_rows.data(), groups,
                          /*no_rows=*/!s.consumed, s.context(), &out);
  s.emitted += count;
  return true;
}

}  // namespace perfetto::trace_processor::core::exec
