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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_TEST_CATALOG_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_TEST_CATALOG_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/variant.h"
#include "src/perfetto_sql/analysis/relation.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/dataframe/adhoc_dataframe_builder.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/dataframe_extensions.h"
#include "src/trace_processor/core/dataframe/runtime_dataframe_builder.h"
#include "src/trace_processor/core/exec/dataframe_scannable.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/perfetto_sql/engine/sqlite_dataframe_builder.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/scan.h"
#include "src/trace_processor/perfetto_sql/pipeline/prepared_statement.h"
#include "src/trace_processor/perfetto_sql/pipesql/translator.h"
#include "src/trace_processor/perfetto_sql/schema/type_mapping.h"
#include "src/trace_processor/sqlite/sql_source.h"
#include "src/trace_processor/sqlite/sqlite_connection.h"
#include "src/trace_processor/sqlite/sqlite_utils.h"

namespace perfetto::trace_processor::pipeline {

// Catalog over dataframes built by the test. SQLite does not know about them.
// Anything else is looked up in `connection` (if given) and is untyped.
class TestCatalog : public pipesql::Catalog {
 public:
  explicit TestCatalog(StringPool* pool, SqliteConnection* connection = nullptr)
      : pool_(pool), connection_(connection) {}

  // Adds a finalized table of int64 columns. nullopt is null.
  void AddTable(const std::string& name,
                std::vector<std::string> columns,
                const std::vector<std::vector<std::optional<int64_t>>>& rows) {
    dataframe::AdhocDataframeBuilder::Options options;
    options.types.assign(columns.size(),
                         dataframe::AdhocDataframeBuilder::ColumnType::kInt64);
    dataframe::AdhocDataframeBuilder builder(std::move(columns), pool_,
                                             options);
    for (const auto& row : rows) {
      for (uint32_t i = 0; i < row.size(); ++i) {
        if (row[i]) {
          PERFETTO_CHECK(builder.PushNonNull(i, *row[i]));
        } else {
          builder.PushNull(i);
        }
      }
    }
    auto df = std::move(builder).Build();
    PERFETTO_CHECK(df.ok());
    auto owned = std::make_unique<dataframe::Dataframe>(std::move(*df));
    auto wrapper =
        std::make_unique<core::exec::DataframeScannable>(owned.get());
    dataframes_[name] = std::move(owned);
    scannables_[name] = std::move(wrapper);
  }

  // Adds a custom Scannable table to the catalog.
  void AddScannable(const std::string& name,
                    std::unique_ptr<core::exec::Scannable> table) {
    scannables_[name] = std::move(table);
  }

  // Indexes `columns` of a table, as CREATE PERFETTO INDEX does.
  void AddIndex(const std::string& name, const std::vector<uint32_t>& columns) {
    auto* df = dataframes_.Find(name);
    PERFETTO_CHECK(df);
    if (!(*df)->finalized()) {
      (*df)->Finalize();
    }
    auto index = core::dataframe::BuildIndex(**df, columns.data(),
                                             columns.data() + columns.size());
    PERFETTO_CHECK(index.ok());
    *df = std::make_unique<dataframe::Dataframe>(
        (*df)->AddIndex(std::move(*index)));
    auto* scannable = scannables_.Find(name);
    PERFETTO_CHECK(scannable);
    static_cast<core::exec::DataframeScannable*>(scannable->get())
        ->SetDataframe(df->get());
  }

  // Drops a table, as if replaced.
  void RemoveTable(const std::string& name) {
    dataframes_.Erase(name);
    scannables_.Erase(name);
  }

  const core::exec::Scannable* FindScannable(
      std::string_view name) const override {
    auto* scannable = scannables_.Find(std::string(name));
    return scannable ? scannable->get() : nullptr;
  }

  std::optional<perfetto_sql::analysis::LeafRelation> FindLeafRelation(
      std::string_view name) const override {
    const core::exec::Scannable* table = FindScannable(name);
    if (!table) {
      if (!connection_) {
        return std::nullopt;
      }
      perfetto_sql::analysis::LeafRelation relation{std::string(name), {}};
      for (const auto& column :
           sqlite::utils::GetColumns(connection_->db(), relation.name)) {
        relation.columns.push_back({column.name, std::nullopt, column.hidden});
      }
      if (relation.columns.empty()) {
        return std::nullopt;
      }
      return relation;
    }
    perfetto_sql::analysis::LeafRelation relation;
    relation.name = std::string(name);
    uint32_t col_count = table->column_count();
    for (uint32_t i = 0; i < col_count; ++i) {
      std::string_view col_name = table->column_name(i);
      relation.columns.push_back(
          {std::string(col_name),
           sql_schema::ToAnalysisType(table->column_info(i).type),
           dataframe::IsHiddenColumn(col_name)});
    }
    return relation;
  }
  std::optional<std::string> FindViewSql(std::string_view) const override {
    return std::nullopt;
  }

  // Materializes SQL inputs for execution tests, in dataframe argument order.
  static base::StatusOr<std::vector<std::unique_ptr<dataframe::Dataframe>>>
  BuildSqlSources(SqliteConnection*, StringPool*, const LogicalPlan&);

  // Test-only access to the internal LogicalPlan for internal pipeline tests.
  static LogicalPlan ExtractPlan(PreparedStatement stmt) {
    return std::move(*stmt.plan_);
  }

 private:
  StringPool* pool_;
  SqliteConnection* connection_;
  base::FlatHashMap<std::string, std::unique_ptr<dataframe::Dataframe>>
      dataframes_;
  base::FlatHashMap<std::string, std::unique_ptr<core::exec::Scannable>>
      scannables_;
};

// A dataframe of each of `plan`'s SQL sources, built from `connection` as
// SQLite builds them where the pipeline is written. Once the SQL sources are
// moved out, the plan reads the i-th as dataframe argument i.
inline base::StatusOr<std::vector<std::unique_ptr<dataframe::Dataframe>>>
TestCatalog::BuildSqlSources(SqliteConnection* connection,
                             StringPool* pool,
                             const LogicalPlan& plan) {
  std::vector<std::unique_ptr<dataframe::Dataframe>> out;
  for (const PlanNode& node : plan.nodes()) {
    if (!node.Is<Scan>()) {
      continue;
    }
    const auto& scan = node.Cast<Scan>();
    if (!std::holds_alternative<std::string>(scan.source_)) {
      continue;
    }
    std::vector<std::string> names;
    std::vector<std::string> references;
    for (const NamedColumn& column : scan.columns_) {
      const std::string& name = plan.names().text(column.name);
      names.push_back(name);
      references.push_back("\"" + name + "\"");
    }
    auto statement = connection->PrepareStatement(SqlSource::FromExecuteQuery(
        "SELECT " + base::Join(references, ", ") + " FROM " +
        base::unchecked_get<std::string>(scan.source_)));
    statement.Step();
    RETURN_IF_ERROR(statement.status());
    ASSIGN_OR_RETURN(dataframe::RuntimeDataframeBuilder builder,
                     BuildRuntimeDataframeFromSqliteStatement(
                         pool, std::move(names), &statement, "SQL source"));
    ASSIGN_OR_RETURN(dataframe::Dataframe dataframe,
                     std::move(builder).Build());
    out.push_back(std::make_unique<dataframe::Dataframe>(std::move(dataframe)));
  }
  return std::move(out);
}

// Wraps owned dataframes as Scannable positional arguments for a plan.
struct ScannableArgs {
  std::vector<std::unique_ptr<core::exec::DataframeScannable>> wrappers;
  std::vector<const core::exec::Scannable*> ptrs;

  base::Span<const core::exec::Scannable* const> span() const { return ptrs; }
};

inline ScannableArgs DataframeArgs(
    const std::vector<std::unique_ptr<dataframe::Dataframe>>& dataframes) {
  ScannableArgs out;
  out.wrappers.reserve(dataframes.size());
  out.ptrs.reserve(dataframes.size());
  for (const auto& dataframe : dataframes) {
    if (dataframe) {
      out.wrappers.push_back(
          std::make_unique<core::exec::DataframeScannable>(dataframe.get()));
      out.ptrs.push_back(out.wrappers.back().get());
    } else {
      out.ptrs.push_back(nullptr);
    }
  }
  return out;
}

}  // namespace perfetto::trace_processor::pipeline

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_TEST_CATALOG_H_
