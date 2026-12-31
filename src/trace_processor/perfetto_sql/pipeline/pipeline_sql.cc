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

#include "src/trace_processor/perfetto_sql/pipeline/pipeline_sql.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/ext/base/string_utils.h"

namespace perfetto::trace_processor::pipeline {

base::StatusOr<std::string> NestedPipelineSql(
    std::string_view text,
    const std::vector<std::string>& outputs,
    const std::vector<std::string>& passed) {
  if (outputs.size() > kMaxPipelineColumns) {
    return base::ErrStatus("A pipeline can output at most %u columns, not %zu",
                           kMaxPipelineColumns, outputs.size());
  }
  std::vector<std::string> columns;
  for (uint32_t i = 0; i < outputs.size(); ++i) {
    columns.push_back("c" + std::to_string(i) + " AS " +
                      QuoteIdentifier(outputs[i]));
  }
  std::string arguments = QuoteString(std::string(text)) + ", " +
                          QuoteString(base::Join(outputs, ","));
  if (!passed.empty()) {
    // A subquery, so SQLite builds the list once rather than on every filter.
    arguments += ", (SELECT " + std::string(kDataframesFunction) + "(" +
                 base::Join(passed, ", ") + "))";
  }
  return "SELECT " + base::Join(columns, ", ") + " FROM " + kPipelineFunction +
         "(" + arguments + ")";
}

std::string QuoteIdentifier(const std::string& name) {
  return "\"" + base::ReplaceAll(name, "\"", "\"\"") + "\"";
}

std::string QuoteString(const std::string& text) {
  return "'" + base::ReplaceAll(text, "'", "''") + "'";
}

}  // namespace perfetto::trace_processor::pipeline
