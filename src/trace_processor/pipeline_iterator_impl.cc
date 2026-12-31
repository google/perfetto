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

#include "src/trace_processor/pipeline_iterator_impl.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

#include "perfetto/base/time.h"
#include "src/trace_processor/containers/null_term_string_view.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/trace_processor_impl.h"

namespace perfetto::trace_processor {
namespace {

struct SqlValueCallback {
  void OnCell(int64_t v) { value = SqlValue::Long(v); }
  void OnCell(uint32_t v) { value = SqlValue::Long(v); }
  void OnCell(int32_t v) { value = SqlValue::Long(v); }
  void OnCell(double v) { value = SqlValue::Double(v); }
  void OnCell(NullTermStringView v) { value = SqlValue::String(v.data()); }
  void OnCell(std::nullptr_t) { value = SqlValue(); }
  SqlValue value;
};

}  // namespace

PipelineIteratorImpl::PipelineIteratorImpl(
    TraceProcessorImpl* trace_processor,
    PerfettoSqlConnection::ExecutionResult result,
    uint32_t sql_stats_row)
    : trace_processor_(trace_processor),
      result_(std::move(result)),
      sql_stats_row_(sql_stats_row) {}

PipelineIteratorImpl::~PipelineIteratorImpl() {
  trace_processor_->context()->storage->mutable_sql_stats()->RecordQueryEnd(
      sql_stats_row_, base::GetWallTimeNs().count());
}

bool PipelineIteratorImpl::Next() {
  PerfettoSqlConnection::PipelineRows& rows = *result_.pipeline;
  // As for SQLite, the first row was read when the query ran.
  if (!called_next_) {
    called_next_ = true;
    trace_processor_->context()
        ->storage->mutable_sql_stats()
        ->RecordQueryFirstNext(sql_stats_row_, base::GetWallTimeNs().count());
    return rows.has_row;
  }
  rows.has_row = rows.has_row && rows.rows.Next();
  return rows.has_row;
}

SqlValue PipelineIteratorImpl::Get(uint32_t col) const {
  SqlValueCallback callback;
  result_.pipeline->rows.Cell(col, callback);
  return callback.value;
}

std::string PipelineIteratorImpl::GetColumnName(uint32_t col) const {
  return result_.pipeline->rows.column_name(col);
}

base::Status PipelineIteratorImpl::Status() const {
  return result_.pipeline->rows.status();
}

uint32_t PipelineIteratorImpl::ColumnCount() const {
  return result_.stats.column_count;
}

uint32_t PipelineIteratorImpl::StatementCount() const {
  return result_.stats.statement_count;
}

uint32_t PipelineIteratorImpl::StatementCountWithOutput() const {
  return result_.stats.statement_count_with_output;
}

std::string PipelineIteratorImpl::LastStatementSql() {
  return result_.stmt.original_sql();
}

}  // namespace perfetto::trace_processor
