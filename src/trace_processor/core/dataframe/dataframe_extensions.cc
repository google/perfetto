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

#include "src/trace_processor/core/dataframe/dataframe_extensions.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/dataframe/typed_cursor.h"
#include "src/trace_processor/core/exec/dataframe_scannable.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/perfetto_sql/pipeline/builder.h"
#include "src/trace_processor/perfetto_sql/pipeline/expression.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"
#include "src/trace_processor/perfetto_sql/pipeline/prepared_statement.h"

namespace perfetto::trace_processor::core::dataframe {

pipeline::PreparedStatement BuildStatement(const core::exec::Scannable& table,
                                           const DataframeQuery& query) {
  uint32_t count = table.column_count();
  // By table column, whether the scan reads it.
  std::vector<uint8_t> read(count, 0);
  for (uint32_t col : query.outputs) {
    read[col] = true;
  }
  for (const FilterSpec& f : query.filters) {
    if (f.op.IsAnyOf<NullOp>() || f.value_index) {
      read[f.col] = true;
    }
  }
  for (const DistinctSpec& d : query.distinct) {
    read[d.col] = true;
  }
  for (const SortSpec& s : query.sorts) {
    read[s.col] = true;
  }

  std::vector<uint32_t> scan_cols;
  for (uint32_t i = 0; i < count; ++i) {
    if (read[i]) {
      scan_cols.push_back(i);
    }
  }

  pipeline::Builder b;
  auto [rel, scanned] = b.Scan(table, scan_cols);
  std::vector<pipeline::ColumnId> col(count, 0);
  for (size_t i = 0; i < scan_cols.size(); ++i) {
    col[scan_cols[i]] = scanned[i].id;
  }

  std::vector<pipeline::Expr> conditions;
  conditions.reserve(query.filters.size());
  for (const FilterSpec& f : query.filters) {
    bool null_op = f.op.IsAnyOf<NullOp>();
    if (!null_op && !f.value_index) {
      continue;
    }
    std::vector<pipeline::Literal> values;
    if (!null_op) {
      values.push_back(query.constant[f.source_index]
                           ? pipeline::Literal::External(*f.value_index)
                           : pipeline::Literal::Bound(*f.value_index));
    }
    conditions.push_back(
        pipeline::MakePredicate(col[f.col], f.op, std::move(values)));
  }
  if (!conditions.empty()) {
    rel = b.Where(rel, std::move(conditions));
  }

  if (!query.distinct.empty()) {
    std::vector<pipeline::ColumnId> keys;
    keys.reserve(query.distinct.size());
    for (const DistinctSpec& d : query.distinct) {
      keys.push_back(col[d.col]);
    }
    base::StatusOr<pipeline::Builder::Relation> distinct_rel =
        b.Distinct(rel, keys);
    // Callers push down no more keys than a distinct can have.
    PERFETTO_CHECK(distinct_rel.ok());
    rel = *distinct_rel;
  }

  if (!query.sorts.empty()) {
    std::vector<pipeline::SortKey> order_keys;
    order_keys.reserve(query.sorts.size());
    for (const SortSpec& s : query.sorts) {
      order_keys.push_back(
          {col[s.col], s.direction == SortDirection::kDescending});
    }
    rel = b.OrderBy(rel, std::move(order_keys));
  }

  const LimitSpec& limit = query.limit;
  int64_t limit_val = limit.limit ? static_cast<int64_t>(*limit.limit) : -1;
  int64_t offset_val = limit.offset ? static_cast<int64_t>(*limit.offset) : 0;
  if (limit_val >= 0 || offset_val > 0) {
    rel = b.Limit(rel, limit_val, offset_val);
  }

  std::vector<pipeline::ColumnId> outputs;
  outputs.reserve(query.outputs.size());
  for (uint32_t c : query.outputs) {
    outputs.push_back(col[c]);
  }
  return b.Finish(rel, outputs);
}

base::StatusOr<Index> BuildIndex(const Dataframe& dataframe,
                                 const uint32_t* columns_start,
                                 const uint32_t* columns_end) {
  std::vector<uint32_t> cols(columns_start, columns_end);
  std::vector<SortSpec> sorts;
  sorts.reserve(cols.size());
  for (const auto& col : cols) {
    sorts.push_back(SortSpec{col, SortDirection::kAscending});
  }

  std::optional<uint32_t> id_col;
  for (uint32_t i = 0; i < dataframe.column_count(); ++i) {
    if (dataframe.column(i).storage.type().Is<Id>()) {
      id_col = i;
      break;
    }
  }
  PERFETTO_CHECK(id_col);
  core::exec::DataframeScannable scannable(&dataframe);
  // Heap allocate to avoid potential stack overflows due to large cursor
  // object.
  auto c = std::make_unique<TypedCursor>(&scannable, std::vector<FilterSpec>(),
                                         std::move(sorts),
                                         std::vector<uint32_t>{*id_col});
  c->ExecuteUnchecked();

  std::vector<uint32_t> permutation;
  permutation.reserve(dataframe.row_count());
  for (; !c->Eof(); c->Next()) {
    permutation.push_back(c->RowIndex());
  }
  return Index(std::move(cols),
               std::make_shared<std::vector<uint32_t>>(std::move(permutation)));
}

}  // namespace perfetto::trace_processor::core::dataframe
