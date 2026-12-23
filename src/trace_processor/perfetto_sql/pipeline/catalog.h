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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_CATALOG_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_CATALOG_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

#include "src/trace_processor/core/dataframe/dataframe.h"

namespace perfetto::trace_processor::core::exec {
class ChunkTable;
}  // namespace perfetto::trace_processor::core::exec

namespace perfetto::trace_processor::pipeline {

// Lookup interface for named dataframes referenced by Builder::ScanTable.
class Catalog {
 public:
  virtual ~Catalog();

  // Dataframe registered as `name`, or null.
  virtual const dataframe::Dataframe* FindDataframe(
      std::string_view name) const = 0;

  // ChunkTable registered as `name`, or null.
  virtual std::shared_ptr<const core::exec::ChunkTable> FindChunkTable(
      std::string_view) const {
    return nullptr;
  }
};

// Returns the index of the non-hidden column named `name` in `dataframe`, or
// nullopt if none matches.
std::optional<uint32_t> FindNonHiddenColumn(
    const dataframe::Dataframe& dataframe,
    std::string_view name);

}  // namespace perfetto::trace_processor::pipeline

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_CATALOG_H_
