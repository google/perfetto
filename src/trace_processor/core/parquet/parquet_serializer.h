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

#ifndef SRC_TRACE_PROCESSOR_CORE_PARQUET_PARQUET_SERIALIZER_H_
#define SRC_TRACE_PROCESSOR_CORE_PARQUET_PARQUET_SERIALIZER_H_

#include <cstdint>
#include <vector>

#include "perfetto/base/status.h"
#include "src/trace_processor/core/exec/scannable.h"

namespace perfetto::trace_processor::core::parquet {

// Serializes a Scannable table as a Parquet 1.0 file with Zstd compression and
// row-group min/max statistics, appending the bytes to `out`. Virtual `Id`
// columns are omitted (reconstructed from row position on read).
base::Status SerializeToParquet(const exec::Scannable& scannable,
                                std::vector<uint8_t>* out);

}  // namespace perfetto::trace_processor::core::parquet

#endif  // SRC_TRACE_PROCESSOR_CORE_PARQUET_PARQUET_SERIALIZER_H_
