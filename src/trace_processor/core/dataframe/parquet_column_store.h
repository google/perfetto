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

#ifndef SRC_TRACE_PROCESSOR_CORE_DATAFRAME_PARQUET_COLUMN_STORE_H_
#define SRC_TRACE_PROCESSOR_CORE_DATAFRAME_PARQUET_COLUMN_STORE_H_

#include <cstdint>
#include <functional>
#include <memory>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/trace_processor/io.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/specs.h"

namespace perfetto::trace_processor {
class StringPool;
namespace core::dataframe {

using ParquetErrorFn = std::function<void(base::Status)>;

// Opens a Parquet file slice `[base_offset, base_offset + file_size)` from
// `reader` by reading only its Thrift FileMetaData footer. Column chunks and
// validity bitmaps are fetched and decoded on demand through ColumnStore.
// `on_read_error` (optional) is invoked if a lazy read fails during query
// execution.
base::StatusOr<Dataframe> OpenParquetDataframe(
    std::shared_ptr<io::RandomAccessReader> reader,
    uint64_t base_offset,
    uint64_t file_size,
    StringPool* pool,
    const DataframeSpec& spec,
    ParquetErrorFn on_read_error);

}  // namespace core::dataframe
}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_CORE_DATAFRAME_PARQUET_COLUMN_STORE_H_
