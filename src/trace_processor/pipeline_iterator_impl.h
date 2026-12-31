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

#ifndef SRC_TRACE_PROCESSOR_PIPELINE_ITERATOR_IMPL_H_
#define SRC_TRACE_PROCESSOR_PIPELINE_ITERATOR_IMPL_H_

#include <cstdint>
#include <string>

#include "perfetto/base/status.h"
#include "perfetto/trace_processor/basic_types.h"
#include "src/trace_processor/iterator_impl.h"
#include "src/trace_processor/perfetto_sql/engine/perfetto_sql_connection.h"

namespace perfetto::trace_processor {

class TraceProcessorImpl;

// The iterator over a query whose last statement is a pipeline: its rows are
// read from the pipeline, with no SQLite statement between.
class PipelineIteratorImpl final : public IteratorImpl {
 public:
  PipelineIteratorImpl(TraceProcessorImpl*,
                       PerfettoSqlConnection::ExecutionResult,
                       uint32_t sql_stats_row);
  ~PipelineIteratorImpl() override;

  PipelineIteratorImpl(const PipelineIteratorImpl&) = delete;
  PipelineIteratorImpl& operator=(const PipelineIteratorImpl&) = delete;

  bool Next() override;
  SqlValue Get(uint32_t col) const override;
  std::string GetColumnName(uint32_t col) const override;
  base::Status Status() const override;
  uint32_t ColumnCount() const override;
  uint32_t StatementCount() const override;
  uint32_t StatementCountWithOutput() const override;
  std::string LastStatementSql() override;

 private:
  TraceProcessorImpl* trace_processor_;
  PerfettoSqlConnection::ExecutionResult result_;
  uint32_t sql_stats_row_ = 0;
  bool called_next_ = false;
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_PIPELINE_ITERATOR_IMPL_H_
