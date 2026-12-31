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

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/string_utils.h"

namespace perfetto::trace_processor::pipeline {

std::string WritePipelineParams(const std::vector<PipelineParam>& params) {
  std::vector<std::string> written;
  for (const PipelineParam& param : params) {
    PERFETTO_CHECK(param.type);
    const char* type = param.type->Is<core::Double>()   ? "DOUBLE"
                       : param.type->Is<core::String>() ? "STRING"
                                                        : "INT64";
    written.push_back(param.name + ":" + type);
  }
  return base::Join(written, ",");
}

base::StatusOr<std::vector<PipelineParam>> ReadPipelineParams(
    std::string_view text) {
  std::vector<PipelineParam> params;
  for (const std::string& written : base::SplitString(std::string(text), ",")) {
    size_t colon = written.find(':');
    std::string type =
        colon == std::string::npos ? "" : written.substr(colon + 1);
    std::optional<core::StorageType> storage;
    if (type == "INT64") {
      storage = core::Int64{};
    } else if (type == "DOUBLE") {
      storage = core::Double{};
    } else if (type == "STRING") {
      storage = core::String{};
    }
    if (!storage) {
      return base::ErrStatus("expected a parameter and its type, not '%s'",
                             written.c_str());
    }
    params.push_back({written.substr(0, colon), storage});
  }
  return params;
}

base::StatusOr<std::string> NestedPipelineSql(
    std::string_view text,
    const std::vector<std::string>& outputs,
    const std::vector<std::string>& passed,
    const std::vector<PipelineParam>& params) {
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
  // A subquery, so SQLite builds the list once rather than on every filter.
  arguments += passed.empty()
                   ? ", NULL"
                   : ", (SELECT " + std::string(kDataframesFunction) + "(" +
                         base::Join(passed, ", ") + "))";
  // Not a subquery: their values can change on every filter.
  if (!params.empty()) {
    std::vector<std::string> names;
    for (const PipelineParam& param : params) {
      names.push_back(param.name);
    }
    arguments += ", " + std::string(kValuesFunction) + "(" +
                 base::Join(names, ", ") + "), " +
                 QuoteString(WritePipelineParams(params));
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
