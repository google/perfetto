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

#include "src/trace_processor/perfetto_sql/pipeline/catalog.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/exec/scannable.h"

namespace perfetto::trace_processor::pipeline {

Catalog::~Catalog() = default;

std::optional<uint32_t> FindNonHiddenColumn(
    const core::exec::Scannable& scannable,
    std::string_view name) {
  uint32_t count = scannable.column_count();
  for (uint32_t i = 0; i < count; ++i) {
    std::string_view col = scannable.column_name(i);
    if (col == name && !core::dataframe::IsHiddenColumn(col)) {
      return i;
    }
  }
  return std::nullopt;
}

}  // namespace perfetto::trace_processor::pipeline
