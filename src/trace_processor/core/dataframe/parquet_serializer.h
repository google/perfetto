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

#ifndef SRC_TRACE_PROCESSOR_CORE_DATAFRAME_PARQUET_SERIALIZER_H_
#define SRC_TRACE_PROCESSOR_CORE_DATAFRAME_PARQUET_SERIALIZER_H_

#include <cstdint>
#include <vector>

#include "perfetto/base/status.h"
#include "src/trace_processor/core/dataframe/dataframe.h"

namespace perfetto::trace_processor {
class StringPool;
namespace core::dataframe {

// Serializes a finalized Dataframe as a minimal Apache Parquet 1.0 file,
// appending the bytes to `out`.
base::Status SerializeToParquet(const Dataframe& df,
                                const StringPool& pool,
                                std::vector<uint8_t>* out);

}  // namespace core::dataframe
}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_CORE_DATAFRAME_PARQUET_SERIALIZER_H_
