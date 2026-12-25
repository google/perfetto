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

#ifndef SRC_TRACE_PROCESSOR_CORE_DATAFRAME_DATAFRAME_EXTENSIONS_H_
#define SRC_TRACE_PROCESSOR_CORE_DATAFRAME_DATAFRAME_EXTENSIONS_H_

#include <cstdint>

#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/perfetto_sql/pipeline/prepared_statement.h"

// Operations on a Dataframe which run as pipeline queries.
//
// They are free functions rather than members of Dataframe because the
// pipeline depends on the dataframe's storage: a member could not call the
// pipeline without a dependency cycle. TypedCursor is built on them in the
// same way.

namespace perfetto::trace_processor::core::dataframe {

// A query of a single dataframe, in the dataframe's own specs.
struct DataframeQuery {
  // A filter is applied if it has a `value_index`, the literal it compares
  // with, or tests for null; others are left to the caller.
  base::Span<const FilterSpec> filters;
  // By filter `source_index`, whether its value is the same on every run.
  base::Span<const uint8_t> constant;
  base::Span<const DistinctSpec> distinct;
  base::Span<const SortSpec> sorts;
  LimitSpec limit;
  // The dataframe columns output, in order.
  base::Span<const uint32_t> outputs;
};

// Builds the statement answering `query` on `table`, which it reads as
// `ExecutionContext::args[0]`.
pipeline::PreparedStatement BuildStatement(const core::exec::Scannable& table,
                                           const DataframeQuery& query);

// Makes an index which can speed up operations on `dataframe`. Note that this
// function does *not* actually cause the index to be added or used, it just
// returns it. Use `Dataframe::AddIndex` to add the index to the dataframe.
//
// Note that this index can be added to any dataframe with the same contents
// (i.e. copies of this dataframe) not just the one it was created from.
base::StatusOr<Index> BuildIndex(const Dataframe& dataframe,
                                 const uint32_t* columns_start,
                                 const uint32_t* columns_end);

}  // namespace perfetto::trace_processor::core::dataframe

#endif  // SRC_TRACE_PROCESSOR_CORE_DATAFRAME_DATAFRAME_EXTENSIONS_H_
