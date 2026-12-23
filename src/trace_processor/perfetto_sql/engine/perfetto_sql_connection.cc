/*
 * Copyright (C) 2023 The Android Open Source Project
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

#include "src/trace_processor/perfetto_sql/engine/perfetto_sql_connection.h"

#include <sqlite3.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iterator>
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
#include "perfetto/ext/base/string_view.h"
#include "perfetto/public/compiler.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/dataframe/adhoc_dataframe_builder.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/exec/chunk_table.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/plugin/registration.h"
#include "src/trace_processor/perfetto_sql/engine/chunk_table_module.h"
#include "src/trace_processor/perfetto_sql/engine/connection_catalog.h"
#include "src/trace_processor/perfetto_sql/engine/created_function.h"
#include "src/trace_processor/perfetto_sql/engine/dataframe_module.h"
#include "src/trace_processor/perfetto_sql/engine/perfetto_sql_database.h"
#include "src/trace_processor/perfetto_sql/engine/pipeline_module.h"
#include "src/trace_processor/perfetto_sql/engine/runtime_table_function.h"
#include "src/trace_processor/perfetto_sql/engine/sqlite_dataframe_builder.h"
#include "src/trace_processor/perfetto_sql/engine/static_table_function_module.h"
#include "src/trace_processor/perfetto_sql/parser/function_util.h"
#include "src/trace_processor/perfetto_sql/parser/perfetto_sql_parser.h"
#include "src/trace_processor/perfetto_sql/pipeline/iterator.h"
#include "src/trace_processor/perfetto_sql/pipeline/pipeline_sql.h"
#include "src/trace_processor/perfetto_sql/pipeline/prepared_statement.h"
#include "src/trace_processor/sqlite/bindings/sqlite_column.h"
#include "src/trace_processor/sqlite/bindings/sqlite_db.h"
#include "src/trace_processor/sqlite/bindings/sqlite_type.h"
#include "src/trace_processor/sqlite/bindings/sqlite_value.h"
#include "src/trace_processor/sqlite/sql_source.h"
#include "src/trace_processor/sqlite/sqlite_connection.h"
#include "src/trace_processor/tp_metatrace.h"
#include "src/trace_processor/util/sql_argument.h"
#include "src/trace_processor/util/sql_modules.h"

#include "protos/perfetto/trace_processor/metatrace_categories.pbzero.h"  // IWYU pragma: keep

// Implementation details
// ----------------------
//
// The execution of PerfettoSQL statements is the joint responsibility of
// the PerfettoSqlConnection and PerfettoSqlParser classes:
//
// * PerfettoSqlConnection: this class is responsible for the end-to-end
// processing
//   of statements. It calls into PerfettoSqlParser to incrementally receive
//   parsed SQL statements and then executes them. If the statement is a
//   PerfettoSQL-only statement, the execution happens entirely in this class.
//   Otherwise, if the statement is a valid SQLite statement, SQLite is called
//   into to perform the execution.
// * PerfettoSqlParser: this class is responsible for taking a chunk of SQL and
//   incrementally converting them into parsed SQL statements. The underlying
//   tokenization, statement splitting and macro expansion are performed by
//   the vendored syntaqlite parser.
namespace perfetto::trace_processor {
namespace {

// How often, in SQLite virtual machine steps, a running statement checks the
// interrupt flag: about every 0.1-1 ms on most queries.
constexpr int kInterruptCheckSteps = 10000;

void IncrementCountForStmt(const SqliteConnection::PreparedStatement& p_stmt,
                           PerfettoSqlConnection::ExecutionStats* res) {
  res->statement_count++;

  // If the stmt is already done, it clearly didn't have any output.
  if (p_stmt.IsDone())
    return;

  sqlite3_stmt* stmt = p_stmt.sqlite_stmt();
  if (sqlite3_column_count(stmt) == 1) {
    sqlite3_value* value = sqlite3_column_value(stmt, 0);

    // If the "VOID" pointer associated to the return value is not null,
    // that means this is a function which is forced to return a value
    // (because all functions in SQLite have to) but doesn't actually
    // wait to (i.e. it wants to be treated like CREATE TABLE or similar).
    // Because of this, ignore the return value of this function.
    // See |WrapSqlFunction| for where this is set.
    if (sqlite3_value_pointer(value, "VOID") != nullptr) {
      return;
    }

    // If the statement only has a single column and that column is named
    // "suppress_query_output", treat it as a statement without output for
    // accounting purposes. This allows an escape hatch for cases where the
    // user explicitly wants to ignore functions as having output.
    if (strcmp(sqlite3_column_name(stmt, 0), "suppress_query_output") == 0) {
      return;
    }
  }

  // Otherwise, the statement has output and so increment the count.
  res->statement_count_with_output++;
}

base::Status AddTracebackIfNeeded(base::Status status,
                                  const SqlSource& source) {
  if (status.ok()) {
    return status;
  }
  if (status.GetPayload("perfetto.dev/has_traceback") == "true") {
    return status;
  }
  // Since the error is with the statement as a whole, just pass zero so the
  // traceback points to the start of the statement.
  status = source.AddTraceback(0, status);
  status.SetPayload("perfetto.dev/has_traceback", "true");
  return status;
}

// Fails if a pipeline nested in SQL no longer outputs what it did when the SQL
// was written.
base::Status CheckOutputs(const pipeline::RowIterator& rows,
                          std::string_view outputs) {
  std::vector<std::string> names;
  for (uint32_t i = 0; i < rows.column_count(); ++i) {
    names.push_back(rows.column_name(i));
  }
  if (base::Join(names, ",") != outputs) {
    return base::ErrStatus(
        "Pipeline: its outputs have changed from (%s) to (%s): create what "
        "contains it again",
        std::string(outputs).c_str(), base::Join(names, ",").c_str());
  }
  return base::OkStatus();
}

// Reads the rest of a pipeline's rows, as a statement is stepped to its end.
base::Status Drain(PerfettoSqlConnection::PipelineRows* rows) {
  while (rows->has_row) {
    rows->has_row = rows->rows.Next();
  }
  return rows->rows.status();
}

base::Status CheckPipelineRead(const PerfettoSqlConnection::ExecutionResult& r,
                               bool read_pipelines) {
  if (r.pipeline && !read_pipelines) {
    return base::ErrStatus(
        "A pipeline cannot be read here: read it from SQL, as "
        "SELECT * FROM (<pipeline>)");
  }
  return base::OkStatus();
}

// This function is used when the PerfettoSQL has been fully executed by the
// PerfettoSqlConnection and a SqlSoruce is needed for SQLite to execute.
SqlSource RewriteToDummySql(const SqlSource& source) {
  return source.RewriteAllIgnoreExisting(
      SqlSource::FromTraceProcessorImplementation("SELECT 0 WHERE 0"));
}

base::StatusOr<std::vector<sql_argument::ArgumentDefinition>>
ValidateAndGetEffectiveSchema(
    const std::vector<std::string>& column_names,
    const std::vector<sql_argument::ArgumentDefinition>& schema,
    const char* tag) {
  std::vector<std::string> duplicate_columns;
  for (auto it = column_names.begin(); it != column_names.end(); ++it) {
    if (std::count(it + 1, column_names.end(), *it) > 0) {
      duplicate_columns.push_back(*it);
    }
  }
  if (!duplicate_columns.empty()) {
    return base::ErrStatus("%s: multiple columns are named: %s", tag,
                           base::Join(duplicate_columns, ", ").c_str());
  }

  // If the user has not provided a schema, we have nothing further to validate.
  if (schema.empty()) {
    return schema;
  }

  std::vector<std::string> columns_missing_from_query;
  std::vector<std::string> columns_missing_from_schema;

  std::vector<sql_argument::ArgumentDefinition> effective_schema;

  for (const std::string& name : column_names) {
    auto it =
        std::find_if(schema.begin(), schema.end(), [&name](const auto& arg) {
          return arg.name() == base::StringView(name);
        });
    bool present = it != schema.end();
    if (present) {
      effective_schema.push_back(*it);
    } else {
      columns_missing_from_schema.push_back(name);
    }
  }

  for (const auto& arg : schema) {
    bool present = std::find_if(column_names.begin(), column_names.end(),
                                [&arg](const std::string& name) {
                                  return arg.name() == base::StringView(name);
                                }) != column_names.end();
    if (!present) {
      columns_missing_from_query.push_back(arg.name().ToStdString());
    }
  }

  if (!columns_missing_from_query.empty() &&
      !columns_missing_from_schema.empty()) {
    return base::ErrStatus(
        "%s: the following columns are declared in the schema, but do not "
        "exist: "
        "%s; and the following columns exist, but are not declared: %s",
        tag, base::Join(columns_missing_from_query, ", ").c_str(),
        base::Join(columns_missing_from_schema, ", ").c_str());
  }

  if (!columns_missing_from_schema.empty()) {
    return base::ErrStatus(
        "%s: the following columns are missing from the schema: %s", tag,
        base::Join(columns_missing_from_schema, ", ").c_str());
  }

  if (!columns_missing_from_query.empty()) {
    return base::ErrStatus(
        "%s: the following columns are declared in the schema, but do not "
        "exist: %s",
        tag, base::Join(columns_missing_from_query, ", ").c_str());
  }

  return effective_schema;
}

base::Status CheckColumnNames(const std::vector<std::string>& column_names,
                              const char* tag) {
  for (uint32_t i = 0; i < column_names.size(); ++i) {
    const std::string& col_name = column_names[i];
    if (col_name.empty()) {
      return base::ErrStatus("%s: column %u: name must not be empty", tag, i);
    }
    if (!sql_argument::IsValidColumnName(base::StringView(col_name))) {
      if (!std::isalpha(col_name.front()) && col_name.front() != '_') {
        return base::ErrStatus(
            "%s: Column %u: name '%s' has to start with a letter or "
            "underscore.",
            tag, i, col_name.c_str());
      }
      return base::ErrStatus(
          "%s: Column %u: name '%s' has to contain only alphanumeric "
          "characters and underscores.",
          tag, i, col_name.c_str());
    }
  }
  return base::OkStatus();
}

base::StatusOr<std::vector<std::string>> GetColumnNamesFromSelectStatement(
    const SqliteConnection::PreparedStatement& stmt,
    const char* tag) {
  auto columns =
      static_cast<uint32_t>(sqlite3_column_count(stmt.sqlite_stmt()));
  std::vector<std::string> column_names;
  for (uint32_t i = 0; i < columns; ++i) {
    column_names.emplace_back(
        sqlite3_column_name(stmt.sqlite_stmt(), static_cast<int>(i)));
  }
  RETURN_IF_ERROR(CheckColumnNames(column_names, tag));
  return column_names;
}

constexpr std::array<std::string_view, 8> kTokensAllowedInMacro{
    "ColumnNameList", "_ProjectionFragment", "_TableNameList",  "ColumnName",
    "Expr",           "TableOrSubquery",     "UnparenExprList", "ExprList",
};

bool IsTokenAllowedInMacro(const std::string& str) {
  base::StringView view = base::StringView{str};
  return std::any_of(
      kTokensAllowedInMacro.begin(), kTokensAllowedInMacro.end(),
      [&view](const auto& allowed_token) {
        return base::CaseInsensitiveEqual(
            view, base::StringView{allowed_token.data(), allowed_token.size()});
      });
}

std::string GetTokenNamesAllowedInMacro() {
  std::vector<std::string> result;
  result.reserve(kTokensAllowedInMacro.size());
  for (auto token : kTokensAllowedInMacro) {
    result.emplace_back(token);
  }
  return base::Join(result, ", ");
}

base::StatusOr<dataframe::AdhocDataframeBuilder::ColumnType>
ArgumentTypeToDataframeType(sql_argument::Type type, bool bytes_as_int64) {
  switch (type) {
    case sql_argument::Type::kLong:
    case sql_argument::Type::kBool:
      return dataframe::AdhocDataframeBuilder::ColumnType::kInt64;
    case sql_argument::Type::kDouble:
      return dataframe::AdhocDataframeBuilder::ColumnType::kDouble;
    case sql_argument::Type::kString:
      return dataframe::AdhocDataframeBuilder::ColumnType::kString;
    case sql_argument::Type::kBytes:
      return bytes_as_int64
                 ? base::StatusOr<dataframe::AdhocDataframeBuilder::ColumnType>(
                       dataframe::AdhocDataframeBuilder::ColumnType::kInt64)
                 : base::ErrStatus("Bytes type is not supported");
    case sql_argument::Type::kAny:
      return base::ErrStatus("ANY type cannot be used in table columns");
  }
  PERFETTO_FATAL("For GCC");
}

base::StatusOr<std::vector<dataframe::AdhocDataframeBuilder::ColumnType>>
GetTypesFromSelectStatement(
    bool bytes_as_int64,
    const std::vector<sql_argument::ArgumentDefinition>& schema,
    const std::vector<std::string>& column_names,
    const std::string& name,
    const char* tag) {
  // Should have been checked in ValidateAndGetEffectiveSchema.
  PERFETTO_DCHECK(schema.empty() || schema.size() == column_names.size());
  std::vector<dataframe::AdhocDataframeBuilder::ColumnType> types;
  for (const auto& col : schema) {
    auto type_or = ArgumentTypeToDataframeType(col.type(), bytes_as_int64);
    if (!type_or.ok()) {
      return base::ErrStatus("%s(%s): %s", tag, name.c_str(),
                             type_or.status().c_message());
    }
    types.push_back(*type_or);
  }
  return types;
}

base::Status ValidateChunkTableTypes(
    const core::exec::ChunkTable& table,
    const std::vector<dataframe::AdhocDataframeBuilder::ColumnType>& types,
    const std::string& table_name) {
  if (types.empty()) {
    return base::OkStatus();
  }
  using ColumnType = dataframe::AdhocDataframeBuilder::ColumnType;
  base::Span<const core::exec::ChunkTableColumnSpec> cols = table.columns();
  PERFETTO_DCHECK(cols.size() == types.size());
  for (uint32_t c = 0; c < cols.size(); ++c) {
    if (cols[c].is_null_only) {
      continue;
    }
    if (cols[c].kind.Is<core::exec::ColumnView::VariantColumn>()) {
      for (uint32_t ch = 0; ch < table.chunk_count(); ++ch) {
        const core::exec::Chunk& chunk = table.chunk(ch);
        const auto* vals = reinterpret_cast<const core::exec::Variant*>(
            chunk.columns[c].data.data());
        for (uint32_t r = 0; r < chunk.row_count; ++r) {
          const core::ValueType& vt = vals[r].type;
          if (vt.Is<core::Null>()) {
            continue;
          }
          bool ok =
              (types[c] == ColumnType::kInt64 && vt.Is<core::Int64>()) ||
              (types[c] == ColumnType::kDouble && vt.Is<core::Double>()) ||
              (types[c] == ColumnType::kString && vt.Is<core::String>());
          if (!ok) {
            return base::ErrStatus(
                "CREATE PERFETTO TABLE(%s): column '%s' has unexpected type",
                table_name.c_str(), cols[c].name.c_str());
          }
        }
      }
      continue;
    }
    const core::StorageType& st = cols[c].type;
    bool is_int = st.Is<core::Id>() || st.Is<core::Uint32>() ||
                  st.Is<core::Int32>() || st.Is<core::Int64>();
    bool ok = (types[c] == ColumnType::kInt64 && is_int) ||
              (types[c] == ColumnType::kDouble && st.Is<core::Double>()) ||
              (types[c] == ColumnType::kString && st.Is<core::String>());
    if (!ok) {
      return base::ErrStatus(
          "CREATE PERFETTO TABLE(%s): column '%s' has unexpected type",
          table_name.c_str(), cols[c].name.c_str());
    }
  }
  return base::OkStatus();
}

}  // namespace

std::unique_ptr<PerfettoSqlConnection>
PerfettoSqlConnection::CreateConnectionToNewDatabase(StringPool* pool,
                                                     bool enable_extra_checks) {
  return std::unique_ptr<PerfettoSqlConnection>(new PerfettoSqlConnection(
      std::make_shared<PerfettoSqlDatabase>(pool), enable_extra_checks));
}

std::unique_ptr<PerfettoSqlConnection> PerfettoSqlConnection::Fork() {
  auto fork = std::unique_ptr<PerfettoSqlConnection>(
      new PerfettoSqlConnection(database_, enable_extra_checks_));
  // A fork carries on with the settings of the connection it came from.
  fork->pipelines_enabled_ = pipelines_enabled_;
  fork->interrupt_includes_ = interrupt_includes_;
  fork->connection_->SetAttachReadEnabled(connection_->attach_read_enabled());
  return fork;
}

PerfettoSqlConnection::~PerfettoSqlConnection() {
  // Scalar function contexts can hold prepared statements (e.g.
  // CreatedFunction::State::stmt_) that must be finalized before the
  // underlying sqlite3* is closed. Explicitly unregister every entry now so
  // SQLite invokes each function's FnCtxDestructor while the database is
  // still alive; |connection_| is destroyed below.
  for (auto it = fn_registry_.GetIterator(); it; ++it) {
    base::Status s = connection_->UnregisterFunction(it.key().first.c_str(),
                                                     it.key().second);
    if (PERFETTO_UNLIKELY(!s.ok())) {
      PERFETTO_FATAL("Failed to drop function: '%s'", it.key().first.c_str());
    }
  }
  fn_registry_.Clear();
}

PerfettoSqlConnection::PerfettoSqlConnection(
    std::shared_ptr<PerfettoSqlDatabase> database,
    bool enable_extra_checks)
    : database_(std::move(database)),
      pool_(database_->pool()),
      enable_extra_checks_(enable_extra_checks),
      connection_(new SqliteConnection(database_->sqlite_database())),
      catalog_(std::make_unique<ConnectionCatalog>(this)) {
  {
    auto ctx = std::make_unique<PipelineModule::Context>();
    ctx->connection = this;
    RegisterVirtualTableModule<PipelineModule>(pipeline::kPipelineFunction,
                                               std::move(ctx));
    base::Status status = RegisterAggregateFunction<DataframeAgg>(pool_);
    PERFETTO_CHECK(status.ok());
    // Not deterministic: each call makes a new list.
    status = RegisterFunction<DataframesFunction>(
        nullptr, RegisterFunctionArgs(nullptr, /*deterministic=*/false));
    PERFETTO_CHECK(status.ok());
    status = RegisterFunction<ValuesFunction>(
        nullptr, RegisterFunctionArgs(nullptr, /*deterministic=*/false));
    PERFETTO_CHECK(status.ok());
  }
  database_->InitializeSharedSchema(connection_.get());

  // Register callbacks for transaction management.
  connection_->SetCommitCallback(
      [](void* ctx) {
        return static_cast<PerfettoSqlConnection*>(ctx)->OnCommit();
      },
      this);
  connection_->SetRollbackCallback(
      [](void* ctx) { static_cast<PerfettoSqlConnection*>(ctx)->OnRollback(); },
      this);

  // Lets Interrupt() stop running statements. A running INCLUDE finishes
  // first, unless SetInterruptIncludes(true) (see OnProgress()).
  connection_->SetProgressCallback(
      kInterruptCheckSteps,
      [](void* ctx) {
        return static_cast<PerfettoSqlConnection*>(ctx)->OnProgress();
      },
      this);

  {
    auto ctx = std::make_unique<RuntimeTableFunctionModule::Context>(
        database_->committed_runtime_table_functions());
    runtime_table_fn_context_ = ctx.get();
    RegisterVirtualTableModule<RuntimeTableFunctionModule>(
        "runtime_table_function", std::move(ctx));
  }
  {
    auto ctx = std::make_unique<StaticTableFunctionModule::Context>(
        database_->committed_static_table_functions());
    static_table_fn_context_ = ctx.get();
    RegisterVirtualTableModule<StaticTableFunctionModule>(
        "__intrinsic_static_table_function", std::move(ctx));
  }
  {
    auto ctx = std::make_unique<DataframeModule::Context>(
        database_->committed_dataframes());
    dataframe_context_ = ctx.get();
    RegisterVirtualTableModule<DataframeModule>("__intrinsic_dataframe",
                                                std::move(ctx));
  }
  {
    auto ctx = std::make_unique<ChunkTableModule::Context>(
        database_->committed_chunk_tables());
    chunk_table_context_ = ctx.get();
    RegisterVirtualTableModule<ChunkTableModule>("__intrinsic_chunk_table",
                                                 std::move(ctx));
  }
}

base::StatusOr<SqliteConnection::PreparedStatement>
PerfettoSqlConnection::PrepareSqliteStatement(SqlSource sql_source) {
  // SQL prepared through here is generated by the engine rather than written
  // by a user, so it is allowed a pipeline for the same reason the standard
  // library is.
  PerfettoSqlParser parser(database_->macros(), *catalog_,
                           /*pipelines_allowed=*/true);
  parser.Reset(std::move(sql_source));
  if (!parser.Next()) {
    return base::ErrStatus("No statement found to prepare");
  }
  const auto* sqlite =
      std::get_if<PerfettoSqlParser::SqliteSql>(&parser.statement());
  if (!sqlite) {
    return base::ErrStatus("Statement was not a valid SQLite statement");
  }
  SqliteConnection::PreparedStatement stmt =
      connection_->PrepareStatement(parser.statement_sql());
  if (parser.Next()) {
    return base::ErrStatus("Too many statements found to prepare");
  }
  return std::move(stmt);
}

void PerfettoSqlConnection::Initialize(Initializer init) {
  // Wrap the ~100 static-table CREATEs in one transaction; otherwise SQLite
  // implicitly commits after each statement.
  {
    Transaction txn(this);
    for (const auto& info : init.static_tables) {
      RegisterStaticTable(info.dataframe, info.name);
    }
    for (auto& info : init.static_table_functions) {
      RegisterStaticTableFunction(std::move(info));
    }
  }
  for (const auto& mod : init.sqlite_modules) {
    if (mod.is_state_manager) {
      virtual_module_state_managers_.push_back(
          static_cast<sqlite::ModuleStateManagerBase*>(mod.context));
    }
    connection_->RegisterVirtualTableModule(mod.name, mod.module, mod.context,
                                            mod.destructor);
  }
  for (auto& fn : init.functions) {
    function_count_++;
    base::Status s = RegisterFunctionAndAddToRegistry(
        fn.name.c_str(), fn.argc, fn.step, fn.ctx, fn.ctx_destructor,
        fn.deterministic);
    if (!s.ok()) {
      PERFETTO_FATAL("Failed to register %s: %s", fn.name.c_str(),
                     s.c_message());
    }
  }
  for (auto& fn : init.aggregate_functions) {
    aggregate_function_count_++;
    base::Status s = connection_->RegisterAggregateFunction(
        fn.name.c_str(), fn.argc, fn.step, fn.final_fn, fn.ctx,
        fn.ctx_destructor, fn.deterministic);
    if (!s.ok()) {
      PERFETTO_FATAL("Failed to register aggregate %s: %s", fn.name.c_str(),
                     s.c_message());
    }
  }
  for (auto& fn : init.window_functions) {
    window_function_count_++;
    base::Status s = connection_->RegisterWindowFunction(
        fn.name.c_str(), fn.argc, fn.step, fn.inverse, fn.value, fn.final_fn,
        fn.ctx, fn.ctx_destructor, fn.deterministic);
    if (!s.ok()) {
      PERFETTO_FATAL("Failed to register window %s: %s", fn.name.c_str(),
                     s.c_message());
    }
  }
}

void PerfettoSqlConnection::RegisterStaticTable(dataframe::Dataframe* df,
                                                const std::string& table_name) {
  PERFETTO_CHECK(!dataframe_context_->temporary_create_state);
  dataframe_context_->temporary_create_state =
      std::make_unique<DataframeModule::State>(df);
  base::StackString<1024> sql(
      "CREATE VIRTUAL TABLE %s USING __intrinsic_dataframe;"
      "INSERT INTO perfetto_tables(name) VALUES('%s');",
      table_name.c_str(), table_name.c_str());
  auto s =
      Execute(SqlSource::FromTraceProcessorImplementation(sql.ToStdString()));
  if (!s.ok()) {
    PERFETTO_FATAL("%s", s.status().c_message());
  }
  PERFETTO_CHECK(!dataframe_context_->temporary_create_state);
}

void PerfettoSqlConnection::RegisterStaticTableFunction(
    std::unique_ptr<StaticTableFunction> fn) {
  std::string name = fn->TableName();

  // Make sure we didn't accidentally leak a state from a previous table
  // creation.
  PERFETTO_CHECK(!static_table_fn_context_->temporary_create_state);
  static_table_fn_context_->temporary_create_state =
      std::make_unique<StaticTableFunctionModule::State>(std::move(fn));

  base::StackString<1024> sql(
      "CREATE VIRTUAL TABLE %s USING __intrinsic_static_table_function;",
      name.c_str());
  auto status =
      Execute(SqlSource::FromTraceProcessorImplementation(sql.ToStdString()));
  if (!status.ok()) {
    PERFETTO_FATAL("%s", status.status().c_message());
  }
  PERFETTO_CHECK(!static_table_fn_context_->temporary_create_state);
}

std::unique_ptr<PerfettoSqlParser> PerfettoSqlConnection::AcquireParser(
    bool allow_pipelines) {
  std::unique_ptr<PerfettoSqlParser> parser =
      cached_parser_ ? std::move(cached_parser_)
                     : std::make_unique<PerfettoSqlParser>(
                           database_->macros(), *catalog_, allow_pipelines);
  parser->SetPipelinesAllowed(allow_pipelines);
  return parser;
}

base::StatusOr<PerfettoSqlConnection::ExecutionStats>
PerfettoSqlConnection::Execute(SqlSource sql) {
  auto res = ExecuteUntilLastStatement(std::move(sql), /*interruptible=*/false,
                                       /*read_pipelines=*/true);
  RETURN_IF_ERROR(res.status());
  if (res->pipeline) {
    RETURN_IF_ERROR(Drain(&*res->pipeline));
    return res->stats;
  }
  if (res->stmt.IsDone()) {
    return res->stats;
  }
  while (res->stmt.Step()) {
  }
  RETURN_IF_ERROR(res->stmt.status());
  return res->stats;
}

base::Status PerfettoSqlConnection::Execute(
    SqlSource sql,
    std::initializer_list<std::string_view> binds) {
  // Bypass the PerfettoSQL frontend: this overload is for hot internal loops
  // running plain SQLite, where the parser/frame setup would dominate.
  sqlite3* db = connection_->db();
  sqlite3_stmt* stmt = nullptr;
  int rc = sqlite3_prepare_v2(db, sql.sql().c_str(),
                              static_cast<int>(sql.sql().size()), &stmt,
                              /*pzTail=*/nullptr);
  if (rc != SQLITE_OK) {
    return base::ErrStatus("Prepare failed: %s", sqlite3_errmsg(db));
  }
  int idx = 1;
  for (const auto& b : binds) {
    // |b.data()| must outlive the step+finalize below; SQLITE_STATIC (passed
    // as nullptr destructor) tells SQLite not to copy.
    sqlite3_bind_text(stmt, idx++, b.data(), static_cast<int>(b.size()),
                      /*destructor=*/nullptr);
  }
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
  }
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) {
    return base::ErrStatus("Step failed: %s", sqlite3_errmsg(db));
  }
  return base::OkStatus();
}

PerfettoSqlConnection::Transaction::Transaction(PerfettoSqlConnection* conn)
    : conn_(conn) {
  auto s = conn_->Execute(
      SqlSource::FromTraceProcessorImplementation("BEGIN TRANSACTION"));
  PERFETTO_CHECK(s.ok());
}

PerfettoSqlConnection::Transaction::~Transaction() {
  auto s =
      conn_->Execute(SqlSource::FromTraceProcessorImplementation("COMMIT"));
  PERFETTO_CHECK(s.ok());
}

base::StatusOr<PerfettoSqlConnection::ExecutionResult>
PerfettoSqlConnection::ExecuteUntilLastStatement(SqlSource sql_source,
                                                 bool interruptible,
                                                 bool read_pipelines) {
  auto result = ExecuteStatements(std::move(sql_source),
                                  /*end_offset=*/nullptr, interruptible);
  RETURN_IF_ERROR(result.status());
  PERFETTO_CHECK(result->has_value());
  RETURN_IF_ERROR(CheckPipelineRead(**result, read_pipelines));
  return std::move(**result);
}

base::StatusOr<std::optional<PerfettoSqlConnection::ExecutionResult>>
PerfettoSqlConnection::ExecuteNextStatement(SqlSource sql_source,
                                            uint32_t* end_offset,
                                            bool interruptible,
                                            bool read_pipelines) {
  PERFETTO_DCHECK(end_offset);
  auto result =
      ExecuteStatements(std::move(sql_source), end_offset, interruptible);
  if (result.ok() && result->has_value()) {
    RETURN_IF_ERROR(CheckPipelineRead(**result, read_pipelines));
  }
  return result;
}

base::StatusOr<std::optional<PerfettoSqlConnection::ExecutionResult>>
PerfettoSqlConnection::ExecuteStatements(SqlSource sql_source,
                                         uint32_t* end_offset,
                                         bool interruptible) {
  // Save the current stack size to handle re-entrant Execute() calls.
  // Statement handlers like ExecuteCreateFunction may call Execute()
  // recursively, which would otherwise corrupt our stack state.
  size_t stack_base = execution_stack_.size();

  auto result =
      ExecuteStatementsImpl(std::move(sql_source), end_offset, interruptible);

  // Unwind back to our entry point. For include frames on the error path,
  // poison the module so future INCLUDEs of the same key short-circuit, and
  // prepend the include's traceback to the result.
  while (execution_stack_.size() > stack_base) {
    auto& frame = execution_stack_.back();
    if (frame.type == FrameType::kInclude && !result.ok()) {
      PERFETTO_DCHECK(frame.aux);
      frame.aux->include_claim.ReleasePoisoned(result.status().message());
      PERFETTO_DCHECK(frame.aux->traceback_sql);
      result = frame.aux->traceback_sql->AddTraceback(0, result.status());
    }
    execution_stack_.pop_back();
  }
  return result;
}

base::StatusOr<PerfettoSqlConnection::FrameResult>
PerfettoSqlConnection::ProcessFrame(size_t frame_idx) {
  // Handle wildcard frames specially - they just push include frames
  if (execution_stack_[frame_idx].type == FrameType::kWildcard) {
    auto& frame = execution_stack_[frame_idx];
    PERFETTO_DCHECK(frame.aux);
    auto& wc_aux = *frame.aux;
    while (wc_aux.wildcard_index < wc_aux.wildcard_modules.size()) {
      auto& slot = wc_aux.wildcard_modules[wc_aux.wildcard_index++];
      std::string key = std::move(slot.first);
      std::string sql = std::move(slot.second);

      PERFETTO_TP_TRACE(
          metatrace::Category::QUERY_TIMELINE,
          "Include (expanded from wildcard)",
          [&key](metatrace::Record* r) { r->AddArg("Module", key); });

      PERFETTO_DCHECK(wc_aux.wildcard_traceback_sql);
      if (IsKeyOnIncludeStack(key)) {
        return wc_aux.wildcard_traceback_sql->AddTraceback(
            0, base::ErrStatus("INCLUDE: cycle detected — module '%s' is "
                               "already mid-import in this execution.",
                               key.c_str()));
      }
      auto res = database_->TryClaimInclude(key);
      if (res.already_included) {
        continue;
      }
      if (res.poisoned) {
        return wc_aux.wildcard_traceback_sql->AddTraceback(
            0, base::ErrStatus(
                   "INCLUDE: module '%s' poisoned by earlier failure: %s",
                   key.c_str(), res.poison_reason.c_str()));
      }

      // Copy traceback before PushIncludeFrame, which may invalidate frame ref.
      SqlSource traceback = *wc_aux.wildcard_traceback_sql;
      PushIncludeFrame(key, sql, std::move(traceback), std::move(res.claim),
                       wc_aux.wildcard_builtin);
      return FrameResult::kContinue;
    }
    // No more modules to process
    return FrameResult::kFrameDone;
  }

  PERFETTO_DCHECK(execution_stack_[frame_idx].parser);

  // Loop until the parser is exhausted or a child frame is pushed. Hoisting
  // |current| and |parser| out of the frame keeps the hot loop body free of
  // re-indexing into execution_stack_.
  std::optional<SqliteConnection::PreparedStatement> current =
      std::move(execution_stack_[frame_idx].current_stmt);
  execution_stack_[frame_idx].current_stmt.reset();
  const bool stop_after_statement =
      execution_stack_[frame_idx].stop_after_statement;
  const bool interruptible = execution_stack_[frame_idx].interruptible;
  PerfettoSqlParser* const parser = execution_stack_[frame_idx].parser.get();
  // In stop-after-statement mode, an engaged |current| means the frame's
  // single statement already executed (it pushed child frames and we are
  // resuming after they completed): skip straight to frame completion.
  const bool builtin = execution_stack_[frame_idx].aux &&
                       execution_stack_[frame_idx].aux->builtin;
  while (!(stop_after_statement && current)) {
    // A pragma may change the setting in this frame or in an included module.
    parser->SetPipelinesAllowed(builtin || pipelines_enabled_);
    if (!parser->Next()) {
      break;
    }

    // An interrupt stops each statement of a query before it starts, even one
    // too short for the progress handler to run. Only a query's own frame is
    // interruptible: trace processor's own SQL (e.g. a savepoint and its
    // rollback) and the statements of an INCLUDE run in frames of their own,
    // so they always run together.
    if (interruptible && interrupted_.load(std::memory_order_relaxed)) {
      return parser->statement_sql().AddTraceback(
          0, base::ErrStatus("interrupted"));
    }
    const auto& stmt = parser->statement();

    // Finish the previous statement if it was a pipeline.
    if (auto& rows = execution_stack_[frame_idx].current_pipeline) {
      RETURN_IF_ERROR(Drain(&*rows));
      rows.reset();
    }

    // Vanilla SQLite is inlined; PerfettoSQL extensions detour through
    // ResolveExtensionStatement, which executes them and returns a dummy
    // statement to prepare.
    std::optional<SqlSource> source_to_prepare;
    bool is_dummy = false;
    if (const auto* sql = std::get_if<PerfettoSqlParser::SqliteSql>(&stmt);
        PERFETTO_LIKELY(sql)) {
      if (PERFETTO_UNLIKELY(sql->dropped_view)) {
        pipeline_views_.Erase(base::ToLower(*sql->dropped_view));
      }
      source_to_prepare = parser->TakeStatementSql();
    } else {
      is_dummy = true;
      ASSIGN_OR_RETURN(source_to_prepare, ResolveExtensionStatement(frame_idx));
    }

    std::optional<SqliteConnection::PreparedStatement> next_stmt;
    {
      PERFETTO_TP_TRACE(metatrace::Category::QUERY_TIMELINE, "QUERY_PREPARE");
      auto stmt_result =
          connection_->PrepareStatement(std::move(*source_to_prepare));
      RETURN_IF_ERROR(stmt_result.status());
      next_stmt = std::move(stmt_result);
    }
    PERFETTO_DCHECK(next_stmt->sqlite_stmt());

    // Finish the previous statement before replacing it.
    if (current && !current->IsDone()) {
      PERFETTO_TP_TRACE(metatrace::Category::QUERY_TIMELINE,
                        "STMT_STEP_UNTIL_DONE", [&](metatrace::Record* record) {
                          record->AddArg("Original SQL",
                                         current->original_sql());
                          record->AddArg("Executed SQL", current->sql());
                        });
      while (current->Step()) {
      }
      RETURN_IF_ERROR(current->status());
    }
    current = std::move(*next_stmt);
    execution_stack_[frame_idx].current_stmt_is_dummy = is_dummy;

    {
      PERFETTO_TP_TRACE(metatrace::Category::QUERY_TIMELINE, "STMT_FIRST_STEP",
                        [&](metatrace::Record* record) {
                          record->AddArg("Original SQL",
                                         current->original_sql());
                          record->AddArg("Executed SQL", current->sql());
                        });
      current->Step();
      RETURN_IF_ERROR(current->status());
    }

    IncrementCountForStmt(*current,
                          &execution_stack_[frame_idx].accumulated_stats);
    if (const auto& rows = execution_stack_[frame_idx].current_pipeline;
        rows && rows->has_row) {
      execution_stack_[frame_idx]
          .accumulated_stats.statement_count_with_output++;
    }

    // Yield if a child frame was pushed.
    if (execution_stack_.size() > frame_idx + 1) {
      execution_stack_[frame_idx].current_stmt = std::move(current);
      return FrameResult::kContinue;
    }
  }
  execution_stack_[frame_idx].current_stmt = std::move(current);

  // No more statements in this frame - check parser status
  auto& frame = execution_stack_[frame_idx];
  RETURN_IF_ERROR(frame.parser->status());

  // Handle frame completion based on frame type
  if (frame.type == FrameType::kRoot) {
    // Root frame completion - return result
    if (!frame.current_stmt) {
      if (frame.stop_after_statement) {
        return FrameResult::kNoStatement;
      }
      return base::ErrStatus("No valid SQL to run");
    }
    // Dummy statements of transpiled PerfettoSQL statements have no result
    // set: don't leak the dummy's phantom column.
    if (frame.current_pipeline) {
      frame.accumulated_stats.column_count =
          frame.current_pipeline->rows.column_count();
    } else {
      frame.accumulated_stats.column_count =
          frame.current_stmt_is_dummy
              ? 0u
              : static_cast<uint32_t>(
                    sqlite3_column_count(frame.current_stmt->sqlite_stmt()));
    }
    return FrameResult::kReturnResult;
  }

  // Include frame completion
  PERFETTO_DCHECK(frame.type == FrameType::kInclude);
  PERFETTO_DCHECK(frame.aux);
  if (frame.accumulated_stats.statement_count_with_output > 0) {
    return base::ErrStatus("INCLUDE: Included module returning values.");
  }
  frame.aux->include_claim.ReleaseSuccess();
  return FrameResult::kFrameDone;
}

base::StatusOr<SqlSource> PerfettoSqlConnection::ResolveExtensionStatement(
    size_t frame_idx) {
  // Own the statement so its plan can be consumed. |stmt_sql| remains in
  // parser-owned heap storage across calls that reallocate |execution_stack_|.
  auto stmt = execution_stack_[frame_idx].parser->TakeStatement();
  const auto& stmt_sql = execution_stack_[frame_idx].parser->statement_sql();
  if (auto* pipe = std::get_if<PerfettoSqlParser::Pipeline>(&stmt)) {
    auto rows = RunPipeline(std::move(pipe->statement));
    RETURN_IF_ERROR(AddTracebackIfNeeded(rows.status(), stmt_sql));
    bool has_row = rows->Open();
    RETURN_IF_ERROR(AddTracebackIfNeeded(rows->status(), stmt_sql));
    execution_stack_[frame_idx].current_pipeline =
        PipelineRows{std::move(*rows), has_row};
  } else if (const auto* cf =
                 std::get_if<PerfettoSqlParser::CreateFunction>(&stmt)) {
    RETURN_IF_ERROR(AddTracebackIfNeeded(ExecuteCreateFunction(*cf), stmt_sql));
  } else if (auto* cst = std::get_if<PerfettoSqlParser::CreateTable>(&stmt)) {
    RETURN_IF_ERROR(
        AddTracebackIfNeeded(ExecuteCreateTable(std::move(*cst)), stmt_sql));
  } else if (const auto* create_view =
                 std::get_if<PerfettoSqlParser::CreateView>(&stmt)) {
    RETURN_IF_ERROR(
        AddTracebackIfNeeded(ExecuteCreateView(*create_view), stmt_sql));
  } else if (const auto* include =
                 std::get_if<PerfettoSqlParser::Include>(&stmt)) {
    // ExecuteInclude may push new frames onto the stack.
    RETURN_IF_ERROR(
        ExecuteInclude(*include, *execution_stack_[frame_idx].parser));
  } else if (const auto* macro =
                 std::get_if<PerfettoSqlParser::CreateMacro>(&stmt)) {
    // Capture macro->sql before ExecuteCreateMacro consumes it.
    auto sql = macro->sql;
    RETURN_IF_ERROR(ExecuteCreateMacro(*macro));
    return RewriteToDummySql(sql);
  } else if (const auto* create_index =
                 std::get_if<PerfettoSqlParser::CreateIndex>(&stmt)) {
    RETURN_IF_ERROR(ExecuteCreateIndex(*create_index));
  } else if (const auto* drop_index =
                 std::get_if<PerfettoSqlParser::DropIndex>(&stmt)) {
    RETURN_IF_ERROR(ExecuteDropIndex(*drop_index));
  } else if (const auto* pragma =
                 std::get_if<PerfettoSqlParser::Pragma>(&stmt)) {
    RETURN_IF_ERROR(ExecutePragma(*pragma));
  } else {
    // SqliteSql and Pipeline are handled in ProcessFrame.
    PERFETTO_FATAL("Unexpected statement variant");
  }
  return RewriteToDummySql(stmt_sql);
}

base::StatusOr<std::optional<PerfettoSqlConnection::ExecutionResult>>
PerfettoSqlConnection::ExecuteStatementsImpl(SqlSource sql_source,
                                             uint32_t* end_offset,
                                             bool interruptible) {
  // A SQL string can contain several statements. Some of them might be
  // comment only, e.g. "SELECT 1; /* comment */; SELECT 2;". Some statements
  // can also be PerfettoSQL statements which we need to transpile before
  // execution or execute without delegating to SQLite.
  //
  // The logic here is the following:
  //  - We parse the statement as a PerfettoSQL statement.
  //  - If the statement is something we can execute, execute it instantly and
  //    prepare a dummy SQLite statement so the rest of the code continues to
  //    work correctly.
  //  - If the statement is actually an SQLite statement, we invoke PrepareStmt.
  //  - We step once to make sure side effects take effect (e.g. for CREATE
  //    TABLE statements, tables are created).
  //  - If we encounter a valid statement afterwards, we step internally through
  //    all rows of the previous one. This ensures that any further side
  //    effects take hold *before* we step into the next statement.
  //  - Once no further statements are encountered, we return the prepared
  //    statement for the last valid statement.
  //
  // When |end_offset| is non-null, the root frame instead stops after the
  // first statement (ExecuteNextStatement).
  //
  // When an INCLUDE statement is encountered, the included module's SQL is
  // pushed onto the execution stack and processed before continuing with the
  // current SQL. This uses an explicit stack to avoid deep recursion.

  auto source_size = static_cast<uint32_t>(sql_source.sql().size());
  auto root_parser = AcquireParser(pipelines_enabled_);
  root_parser->Reset(std::move(sql_source));
  execution_stack_.emplace_back(
      ExecutionFrame{FrameType::kRoot, std::move(root_parser),
                     /*accumulated_stats=*/{},
                     /*current_stmt=*/std::nullopt,
                     /*aux=*/nullptr,
                     /*stop_after_statement=*/end_offset != nullptr,
                     /*interruptible=*/interruptible});

  while (!execution_stack_.empty()) {
    size_t frame_idx = execution_stack_.size() - 1;
    auto result = ProcessFrame(frame_idx);
    RETURN_IF_ERROR(result.status());

    switch (*result) {
      case FrameResult::kContinue:
        continue;
      case FrameResult::kFrameDone:
        execution_stack_.pop_back();
        continue;
      case FrameResult::kReturnResult: {
        auto& frame = execution_stack_.back();
        if (end_offset) {
          *end_offset = frame.parser->statement_end_offset();
        }
        ExecutionResult res{std::move(*frame.current_stmt),
                            frame.accumulated_stats,
                            std::move(frame.current_pipeline)};
        if (!cached_parser_) {
          cached_parser_ = std::move(frame.parser);
        }
        execution_stack_.pop_back();
        return std::optional<ExecutionResult>(std::move(res));
      }
      case FrameResult::kNoStatement: {
        auto& frame = execution_stack_.back();
        PERFETTO_DCHECK(end_offset && frame.stop_after_statement);
        *end_offset = source_size;
        if (!cached_parser_) {
          cached_parser_ = std::move(frame.parser);
        }
        execution_stack_.pop_back();
        return std::optional<ExecutionResult>();
      }
    }
  }
  PERFETTO_FATAL("Unexpected empty execution stack");
}

const dataframe::Dataframe* PerfettoSqlConnection::GetDataframeOrNull(
    std::string_view name) const {
  auto* state = dataframe_context_->GetStateByName(name);
  return state ? state->dataframe : nullptr;
}

std::shared_ptr<const core::exec::ChunkTable>
PerfettoSqlConnection::GetChunkTableOrNull(std::string_view name) const {
  auto* state = chunk_table_context_->GetStateByName(name);
  return state ? state->table : nullptr;
}

void PerfettoSqlConnection::Interrupt() {
  // Without progress handlers nothing could stop a running statement, so
  // interrupts are not supported there (see TraceProcessor::InterruptQuery()).
  if constexpr (sqlite::db::kHasProgressHandler) {
    interrupted_.store(true, std::memory_order_relaxed);
  }
}

void PerfettoSqlConnection::ClearInterrupt() {
  interrupted_.store(false, std::memory_order_relaxed);
}

base::Status PerfettoSqlConnection::RegisterLegacyRuntimeFunction(
    bool replace,
    const FunctionPrototype& prototype,
    SqlSource sql) {
  int created_argc = static_cast<int>(prototype.arguments.size());
  // Refuse to clobber a C++ intrinsic. The reused-ctx fast path below ends in
  // CreatedFunction::Reset(), which destroys and placement-news a
  // CreatedFunction::State over the existing object; if the existing function
  // were an intrinsic (e.g. import, which registers a raw
  // PerfettoSqlConnection*), the destructor call would dereference a
  // non-existent vtable and the placement-new would corrupt the intrinsic's
  // state -- type-confusion bug previously exploitable via
  // CREATE OR REPLACE PERFETTO FUNCTION import(...).
  if (IsIntrinsicFunction(prototype.function_name, created_argc)) {
    return base::ErrStatus(
        "CREATE PERFETTO FUNCTION[prototype=%s]: cannot redefine built-in "
        "function with the same name and argument count",
        prototype.ToString().c_str());
  }
  auto* ctx = static_cast<CreatedFunction::UserData*>(
      GetFunctionContextOrNull(prototype.function_name, created_argc));
  if (ctx) {
    if (CreatedFunction::IsValid(ctx) && !replace) {
      return base::ErrStatus(
          "CREATE PERFETTO FUNCTION[prototype=%s]: function already exists",
          prototype.ToString().c_str());
    }
    if (CreatedFunction::IsExecuting(ctx)) {
      return base::ErrStatus(
          "CREATE PERFETTO FUNCTION[prototype=%s]: cannot redefine a function "
          "while it is executing",
          prototype.ToString().c_str());
    }
    CreatedFunction::Reset(ctx, this);
  } else {
    // Register before preparing so a failed definition retains a context that
    // can be replaced by a later valid definition.
    std::unique_ptr<CreatedFunction::UserData> created_fn_ctx =
        CreatedFunction::MakeContext(this);
    ctx = created_fn_ctx.get();
    RegisterFunctionArgs args(prototype.function_name.c_str(), true,
                              static_cast<int>(prototype.arguments.size()));
    args.is_intrinsic = false;
    RETURN_IF_ERROR(
        RegisterFunction<CreatedFunction>(std::move(created_fn_ctx), args));
  }
  return CreatedFunction::Prepare(ctx, prototype, std::move(sql));
}

base::Status PerfettoSqlConnection::ExecuteCreateTable(
    PerfettoSqlParser::CreateTable create_table) {
  PERFETTO_TP_TRACE(metatrace::Category::QUERY_TIMELINE,
                    "CREATE PERFETTO TABLE",
                    [&create_table](metatrace::Record* record) {
                      record->AddArg("table_name", create_table.name);
                    });
  // A body which is a pipeline is materialized directly into a ChunkTable
  // without SQLite or row-by-row dataframe building.
  if (auto* pipe_stmt =
          std::get_if<pipeline::PreparedStatement>(&create_table.body)) {
    ASSIGN_OR_RETURN(pipeline::BatchIterator batches,
                     RunPipelineBatches(std::move(*pipe_stmt)));
    std::vector<std::string> column_names;
    column_names.reserve(batches.column_count());
    for (uint32_t i = 0; i < batches.column_count(); ++i) {
      column_names.push_back(batches.column_name(i));
    }
    RETURN_IF_ERROR(CheckColumnNames(column_names, "CREATE PERFETTO TABLE"));
    ASSIGN_OR_RETURN(auto schema, ValidateAndGetEffectiveSchema(
                                      column_names, create_table.schema,
                                      "CREATE PERFETTO TABLE"));
    ASSIGN_OR_RETURN(auto types,
                     GetTypesFromSelectStatement(false, schema, column_names,
                                                 create_table.name,
                                                 "CREATE PERFETTO TABLE"));

    core::exec::ChunkTableBuilder chunk_builder(std::move(column_names), pool_);
    std::vector<core::exec::ColumnView> views(batches.column_count());
    while (std::optional<pipeline::Batch> batch = batches.Next()) {
      for (uint32_t i = 0; i < views.size(); ++i) {
        views[i] = batch->column(i);
      }
      chunk_builder.Append(views, batch->selection());
    }
    RETURN_IF_ERROR(batches.status());
    std::shared_ptr<const core::exec::ChunkTable> chunk_table =
        chunk_builder.Build();
    RETURN_IF_ERROR(
        ValidateChunkTableTypes(*chunk_table, types, create_table.name));

    base::StackString<1024> drop("DROP TABLE IF EXISTS %s;",
                                 create_table.name.c_str());
    base::StackString<1024> sql_str(
        R"(
        SAVEPOINT create_table_using_chunk_table;
        %s
        CREATE VIRTUAL TABLE %s USING __intrinsic_chunk_table;
        RELEASE SAVEPOINT create_table_using_chunk_table;
        )",
        create_table.replace ? drop.c_str() : "", create_table.name.c_str());

    PERFETTO_CHECK(!chunk_table_context_->temporary_create_state);
    chunk_table_context_->temporary_create_state =
        std::make_unique<ChunkTableModule::State>(std::move(chunk_table));

    auto exec_res = Execute(
        SqlSource::FromTraceProcessorImplementation(sql_str.ToStdString()));
    if (exec_res.ok()) {
      PERFETTO_CHECK(!chunk_table_context_->temporary_create_state);
    } else {
      chunk_table_context_->temporary_create_state.reset();
      auto rollback_res = Execute(SqlSource::FromTraceProcessorImplementation(
          "ROLLBACK TO create_table_using_chunk_table; "
          "RELEASE create_table_using_chunk_table;"));
      if (!rollback_res.ok()) {
        PERFETTO_LOG(
            "Failed to rollback after CREATE PERFETTO TABLE(%s): %s. Original "
            "error: %s",
            create_table.name.c_str(), rollback_res.status().c_message(),
            exec_res.status().c_message());
      }
    }
    return exec_res.status();
  }

  SqliteConnection::PreparedStatement stmt = connection_->PrepareStatement(
      std::move(std::get<SqlSource>(create_table.body)));
  RETURN_IF_ERROR(stmt.status());
  ASSIGN_OR_RETURN(
      std::vector<std::string> column_names,
      GetColumnNamesFromSelectStatement(stmt, "CREATE PERFETTO TABLE"));
  ASSIGN_OR_RETURN(auto schema, ValidateAndGetEffectiveSchema(
                                    column_names, create_table.schema,
                                    "CREATE PERFETTO TABLE"));
  ASSIGN_OR_RETURN(auto types, GetTypesFromSelectStatement(
                                   false, schema, column_names,
                                   create_table.name, "CREATE PERFETTO TABLE"));
  const std::string error_context =
      "CREATE PERFETTO TABLE(" + create_table.name + ")";
  stmt.Step();
  RETURN_IF_ERROR(stmt.status());
  SqliteDataframeBuilderOptions options;
  options.column_types = std::move(types);
  ASSIGN_OR_RETURN(dataframe::RuntimeDataframeBuilder builder,
                   BuildRuntimeDataframeFromSqliteStatement(
                       pool_, std::move(column_names), &stmt, error_context,
                       std::move(options)));
  ASSIGN_OR_RETURN(auto dataframe, std::move(builder).Build());

  base::StackString<1024> drop("DROP TABLE IF EXISTS %s;",
                               create_table.name.c_str());
  base::StackString<1024> sql_str(
      R"(
      SAVEPOINT create_table_using_dataframe;
      %s
      CREATE VIRTUAL TABLE %s USING __intrinsic_dataframe;
      RELEASE SAVEPOINT create_table_using_dataframe;
      )",
      create_table.replace ? drop.c_str() : "", create_table.name.c_str());

  // Make sure we didn't accidentally leak a state from a previous function
  // creation.
  PERFETTO_CHECK(!dataframe_context_->temporary_create_state);
  dataframe_context_->temporary_create_state =
      std::make_unique<DataframeModule::State>(
          std::make_unique<dataframe::Dataframe>(std::move(dataframe)));

  auto exec_res = Execute(
      SqlSource::FromTraceProcessorImplementation(sql_str.ToStdString()));
  if (exec_res.ok()) {
    PERFETTO_CHECK(!dataframe_context_->temporary_create_state);
  } else {
    dataframe_context_->temporary_create_state.reset();

    auto rollback_res = Execute(SqlSource::FromTraceProcessorImplementation(
        "ROLLBACK TO create_table_using_dataframe; "
        "RELEASE create_table_using_dataframe;"));
    // Failing a rollback/release is pretty catastrophic as we have no idea
    // what state the database is in anymore.
    // TODO(lalitm): turn this into a fatal error once we understand why
    // this is happening in Google3.
    if (!rollback_res.ok()) {
      PERFETTO_LOG(
          "Failed to rollback after CREATE PERFETTO TABLE(%s): %s. Original "
          "error: %s",
          create_table.name.c_str(), rollback_res.status().c_message(),
          exec_res.status().c_message());
    }
  }
  return exec_res.status();
}

base::StatusOr<pipeline::RowIterator> PerfettoSqlConnection::LoadPipeline(
    std::string_view text,
    std::string_view outputs,
    const std::vector<uint32_t>& passed,
    base::Span<const dataframe::Dataframe* const> args,
    const std::vector<pipeline::PipelineParam>& params,
    const pipesql::PushedFilters& pushed) {
  PERFETTO_TP_TRACE(metatrace::Category::QUERY_TIMELINE, "PIPELINE_LOAD");
  std::vector<std::string> tags;
  for (uint32_t tag : passed) {
    tags.push_back(std::to_string(tag));
  }
  size_t output_count = base::SplitString(std::string(outputs), ",").size();
  std::vector<std::string> conditions;
  for (const pipesql::PushedFilters::Condition& c : pushed.conditions) {
    if (c.output >= output_count) {
      return base::ErrStatus("__intrinsic_pipeline: no such column");
    }
    conditions.push_back(std::to_string(c.output) + ":" +
                         std::to_string(c.op.index()));
  }
  // The same text passed relations in another order reads them as other
  // arguments, its parameters as other values, and is compiled with what is
  // pushed on top.
  std::string key = std::string(text) + '\0' + base::Join(tags, ",") + '\0' +
                    pipeline::WritePipelineParams(params) + '\0' +
                    base::Join(conditions, ",") + '\0' +
                    std::to_string(pushed.limit) + "," +
                    std::to_string(pushed.offset);
  if (const auto* cached = compiled_pipelines_.Find(key)) {
    // A table it reads may have changed since: it is compiled again then.
    auto rows = RunPipeline(**cached, args);
    if (rows.ok()) {
      RETURN_IF_ERROR(CheckOutputs(*rows, outputs));
      return rows;
    }
    compiled_pipelines_.Erase(key);
  }
  PERFETTO_TP_TRACE(metatrace::Category::QUERY_TIMELINE, "PIPELINE_COMPILE");
  SqlSource sql =
      SqlSource::FromTraceProcessorImplementation(std::string(text));
  auto statement = PerfettoSqlParser::TranslatePipelineText(
      sql, *catalog_, passed, params, pushed);
  if (!statement.ok()) {
    return sql.AddTraceback(0, statement.status());
  }
  auto compiled = std::make_unique<CompiledPipeline>(
      CompiledPipeline{std::move(*statement), {}});
  // Relations read from SQL which the SQL around the pipeline did not pass,
  // as views, are read when it runs.
  compiled->sql_args = compiled->statement.MoveSqlSourcesToArgs(
      static_cast<uint32_t>(passed.size()));
  auto rows = RunPipeline(*compiled, args);
  if (!rows.ok()) {
    return sql.AddTraceback(0, rows.status());
  }
  if (base::Status status = CheckOutputs(*rows, outputs); !status.ok()) {
    return sql.AddTraceback(0, status);
  }
  if (compiled_pipelines_.size() >= kMaxCompiledPipelines) {
    compiled_pipelines_.Clear();
  }
  compiled_pipelines_.Insert(std::move(key), std::move(compiled));
  return rows;
}

base::StatusOr<pipeline::RowIterator> PerfettoSqlConnection::RunPipeline(
    const CompiledPipeline& compiled,
    base::Span<const dataframe::Dataframe* const> args) {
  std::vector<const dataframe::Dataframe*> inputs(args.begin(), args.end());
  std::vector<std::shared_ptr<const dataframe::Dataframe>> read;
  for (const std::string& arg : compiled.sql_args) {
    auto stmt = connection_->PrepareStatement(
        SqlSource::FromTraceProcessorImplementation(arg));
    RETURN_IF_ERROR(stmt.status());
    stmt.Step();
    RETURN_IF_ERROR(stmt.status());
    read.push_back(DataframeOfArg(stmt.sqlite_stmt()));
    inputs.push_back(read.back().get());
  }
  return compiled.statement.ExecuteRows(
      pipeline::ExecutionContext{pool_, catalog_.get(), inputs});
}

base::StatusOr<pipeline::RowIterator> PerfettoSqlConnection::RunPipeline(
    pipeline::PreparedStatement statement) {
  CompiledPipeline compiled{std::move(statement), {}};
  compiled.sql_args = compiled.statement.MoveSqlSourcesToArgs(0);
  return RunPipeline(compiled, {});
}

base::StatusOr<pipeline::BatchIterator>
PerfettoSqlConnection::RunPipelineBatches(
    pipeline::PreparedStatement statement) {
  CompiledPipeline compiled{std::move(statement), {}};
  compiled.sql_args = compiled.statement.MoveSqlSourcesToArgs(0);
  std::vector<const dataframe::Dataframe*> inputs;
  std::vector<std::shared_ptr<const dataframe::Dataframe>> read;
  for (const std::string& arg : compiled.sql_args) {
    auto stmt = connection_->PrepareStatement(
        SqlSource::FromTraceProcessorImplementation(arg));
    RETURN_IF_ERROR(stmt.status());
    stmt.Step();
    RETURN_IF_ERROR(stmt.status());
    read.push_back(DataframeOfArg(stmt.sqlite_stmt()));
    inputs.push_back(read.back().get());
  }
  return compiled.statement.Execute(
      pipeline::ExecutionContext{pool_, catalog_.get(), inputs});
}

std::optional<std::string> PerfettoSqlConnection::FindPipelineView(
    std::string_view name) const {
  const std::string* pipeline =
      pipeline_views_.Find(base::ToLower(std::string(name)));
  return pipeline ? std::make_optional(*pipeline) : std::nullopt;
}

base::Status PerfettoSqlConnection::ExecuteCreateView(
    const PerfettoSqlParser::CreateView& create_view) {
  PERFETTO_TP_TRACE(metatrace::Category::QUERY_TIMELINE, "CREATE PERFETTO VIEW",
                    [&create_view](metatrace::Record* record) {
                      record->AddArg("view_name", create_view.name);
                    });

  // Verify that the underlying SQL statement is valid.
  auto stmt = sqlite_connection()->PrepareStatement(create_view.sql);
  RETURN_IF_ERROR(stmt.status());

  if (create_view.replace) {
    base::StackString<1024> drop_if_exists("DROP VIEW IF EXISTS %s",
                                           create_view.name.c_str());
    RETURN_IF_ERROR(Execute(SqlSource::FromTraceProcessorImplementation(
                                drop_if_exists.ToStdString()))
                        .status());
  }

  // If the schema is specified, verify that the column names match it.
  if (!create_view.schema.empty()) {
    base::StatusOr<std::vector<std::string>> maybe_column_names =
        GetColumnNamesFromSelectStatement(stmt, "CREATE PERFETTO VIEW");
    RETURN_IF_ERROR(maybe_column_names.status());
    const std::vector<std::string>& column_names = *maybe_column_names;

    ASSIGN_OR_RETURN(
        auto effective_schema,
        ValidateAndGetEffectiveSchema(column_names, create_view.schema,
                                      "CREATE PERFETTO VIEW"));
    if (enable_extra_checks_) {
      // If extra checks are enabled, materialize the view to ensure that its
      // values are correct.
      ASSIGN_OR_RETURN(auto types,
                       GetTypesFromSelectStatement(
                           true, effective_schema, column_names,
                           create_view.name, "CREATE PERFETTO VIEW"));
      stmt.Step();
      RETURN_IF_ERROR(stmt.status());
      SqliteDataframeBuilderOptions options;
      options.column_types = std::move(types);
      options.blobs_as_null = true;
      const std::string error_context =
          "CREATE PERFETTO VIEW(" + create_view.name + ")";
      ASSIGN_OR_RETURN(auto builder, BuildRuntimeDataframeFromSqliteStatement(
                                         pool_, std::move(column_names), &stmt,
                                         error_context, std::move(options)));
      base::StatusOr<dataframe::Dataframe> materialized =
          std::move(builder).Build();
      RETURN_IF_ERROR(materialized.status());
    }
  }
  RETURN_IF_ERROR(Execute(create_view.create_view_sql).status());
  // Pipelines reading a view which is a pipeline compile it in.
  std::string key = base::ToLower(create_view.name);
  pipeline_views_.Erase(key);
  if (create_view.pipeline) {
    pipeline_views_.Insert(key, *create_view.pipeline);
  }
  return base::OkStatus();
}

base::Status PerfettoSqlConnection::ExecuteInclude(
    const PerfettoSqlParser::Include& include,
    const PerfettoSqlParser& parser) {
  PERFETTO_TP_TRACE(
      metatrace::Category::QUERY_TIMELINE, "INCLUDE PERFETTO MODULE",
      [&](metatrace::Record* r) { r->AddArg("include", include.key); });

  const std::string& key = include.key;
  if (key == "*") {
    for (auto package = database_->packages().GetIterator(); package;
         ++package) {
      RETURN_IF_ERROR(IncludePackageImpl(package.value(), key, parser));
    }
    return base::OkStatus();
  }

  // Find the package that owns this module by looking for a package whose
  // name is a prefix of the key. Multi-level package names are supported
  // (e.g., package "android.camera" owns module "android.camera.jank").
  auto* package = FindPackageForModule(key);
  if (!package) {
    std::string first_component = sql_modules::GetPackageName(key);
    if (first_component == "common") {
      return base::ErrStatus(
          "INCLUDE: Package `common` has been removed and most of the "
          "functionality has been moved to other packages. Check "
          "`slices.with_context` for replacement for `common.slices` and "
          "`time.conversion` for replacement for `common.timestamps`. The "
          "documentation for Perfetto standard library can be found at "
          "https://perfetto.dev/docs/analysis/stdlib-docs.");
    }
    return base::ErrStatus("INCLUDE: Package '%s' not found", key.c_str());
  }
  return IncludePackageImpl(*package, key, parser);
}

base::Status PerfettoSqlConnection::ExecutePragma(
    const PerfettoSqlParser::Pragma& pragma) {
  if (pragma.name == "pipelines") {
    pipelines_enabled_ = pragma.value != 0;
    return base::OkStatus();
  }
  return base::ErrStatus("PERFETTO PRAGMA: there is no setting '%s'",
                         pragma.name.c_str());
}

base::Status PerfettoSqlConnection::ExecuteCreateIndex(
    const PerfettoSqlParser::CreateIndex& create_index) {
  PERFETTO_TP_TRACE(
      metatrace::Category::QUERY_TIMELINE, "CREATE PERFETTO INDEX",
      [&create_index](metatrace::Record* record) {
        record->AddArg("index_name", create_index.name);
        record->AddArg("table_name", create_index.table_name);
        record->AddArg("cols", base::Join(create_index.col_names, ", "));
      });
  DataframeModule::State* state =
      dataframe_context_->GetStateByName(create_index.table_name);
  if (!state) {
    return base::ErrStatus("CREATE PERFETTO INDEX: table '%s' does not exist",
                           create_index.table_name.c_str());
  }
  if (!state->owned_dataframe) {
    return base::ErrStatus(
        "CREATE PERFETTO INDEX: indexes on intrinsic table '%s' must be "
        "declared at compile time, not via SQL",
        create_index.table_name.c_str());
  }
  RETURN_IF_ERROR(DropIndexBeforeCreate(create_index));

  const auto& df = *state->dataframe;
  std::vector<uint32_t> col_idxs;
  for (const std::string& col_name : create_index.col_names) {
    auto it =
        std::find(df.column_names().begin(), df.column_names().end(), col_name);
    if (it == df.column_names().end()) {
      return base::ErrStatus(
          "CREATE PERFETTO INDEX: Column '%s' not found in table '%s'",
          col_name.c_str(), create_index.table_name.c_str());
    }
    col_idxs.push_back(
        static_cast<uint32_t>(std::distance(df.column_names().begin(), it)));
  }
  ASSIGN_OR_RETURN(auto index,
                   state->dataframe->BuildIndex(
                       col_idxs.data(), col_idxs.data() + col_idxs.size()));
  state->owned_dataframe = std::make_unique<dataframe::Dataframe>(
      state->dataframe->AddIndex(std::move(index)));
  state->dataframe = state->owned_dataframe.get();
  state->named_indexes.push_back(create_index.name);
  return base::OkStatus();
}

base::Status PerfettoSqlConnection::DropIndexBeforeCreate(
    const PerfettoSqlParser::CreateIndex& create_index) {
  for (const auto& [name, state] : dataframe_context_->GetAllStates()) {
    for (uint32_t i = 0; i < state->named_indexes.size(); ++i) {
      if (state->named_indexes[i] == create_index.name) {
        if (!create_index.replace) {
          return base::ErrStatus(
              "CREATE PERFETTO INDEX: Index '%s' already exists",
              create_index.name.c_str());
        }
        state->owned_dataframe = std::make_unique<dataframe::Dataframe>(
            state->dataframe->RemoveIndexAt(i));
        state->dataframe = state->owned_dataframe.get();
        state->named_indexes.erase(state->named_indexes.begin() +
                                   static_cast<std::ptrdiff_t>(i));
        return base::OkStatus();
      }
    }
  }
  return base::OkStatus();
}

base::Status PerfettoSqlConnection::ExecuteDropIndex(
    const PerfettoSqlParser::DropIndex& index) {
  PERFETTO_TP_TRACE(metatrace::Category::QUERY_TIMELINE, "DROP PERFETTO INDEX",
                    [&index](metatrace::Record* record) {
                      record->AddArg("index_name", index.name);
                      record->AddArg("table_name", index.table_name);
                    });
  for (const auto& [name, state] : dataframe_context_->GetAllStates()) {
    PERFETTO_CHECK(state->named_indexes.empty() ||
                   state->dataframe->finalized());
    for (uint32_t i = 0; i < state->named_indexes.size(); ++i) {
      if (state->named_indexes[i] == index.name) {
        state->owned_dataframe = std::make_unique<dataframe::Dataframe>(
            state->dataframe->RemoveIndexAt(i));
        state->dataframe = state->owned_dataframe.get();
        state->named_indexes.erase(state->named_indexes.begin() +
                                   static_cast<std::ptrdiff_t>(i));
        return base::OkStatus();
      }
    }
  }
  return base::ErrStatus("DROP PERFETTO INDEX: Index '%s' not found",
                         index.name.c_str());
}

base::Status PerfettoSqlConnection::IncludePackageImpl(
    sql_modules::RegisteredPackage& package,
    const std::string& include_key,
    const PerfettoSqlParser& parser) {
  if (!include_key.empty() && include_key.back() == '*') {
    // If the key ends with a wildcard, collect all matching (key, sql) pairs
    // and push a wildcard frame that will process them one at a time. The
    // expander goes through |TryClaimInclude| per module; already-included
    // modules are skipped silently and poisoned modules surface their
    // recorded reason.
    std::string prefix = include_key.substr(0, include_key.size() - 1);
    std::vector<std::pair<std::string, std::string>> matching_modules;
    for (auto module = package.modules.GetIterator(); module; ++module) {
      if (!base::StartsWith(module.key(), prefix))
        continue;
      matching_modules.emplace_back(module.key(), module.value());
    }

    if (matching_modules.empty()) {
      return base::OkStatus();
    }

    auto aux = std::make_unique<ExecutionFrameAux>();
    aux->wildcard_modules = std::move(matching_modules);
    aux->wildcard_traceback_sql = parser.statement_sql();
    aux->wildcard_builtin = package.builtin;
    execution_stack_.emplace_back(ExecutionFrame{FrameType::kWildcard,
                                                 /*parser=*/nullptr,
                                                 /*accumulated_stats=*/{},
                                                 /*current_stmt=*/std::nullopt,
                                                 std::move(aux)});
    return base::OkStatus();
  }
  auto* module_sql = package.modules.Find(include_key);
  if (!module_sql) {
    return base::ErrStatus("INCLUDE: unknown module '%s'", include_key.c_str());
  }
  return IncludeModuleImpl(package.builtin, include_key, *module_sql, parser);
}

bool PerfettoSqlConnection::IsKeyOnIncludeStack(const std::string& key) const {
  for (const auto& f : execution_stack_) {
    if (f.type == FrameType::kInclude && f.aux && f.aux->include_key == key) {
      return true;
    }
  }
  return false;
}

bool PerfettoSqlConnection::IsIncludeRunning() const {
  return std::any_of(
      execution_stack_.begin(), execution_stack_.end(),
      [](const ExecutionFrame& f) { return f.type == FrameType::kInclude; });
}

base::Status PerfettoSqlConnection::IncludeModuleImpl(
    bool builtin,
    const std::string& key,
    std::string_view sql,
    const PerfettoSqlParser& parser) {
  if (IsKeyOnIncludeStack(key)) {
    return parser.statement_sql().AddTraceback(
        0, base::ErrStatus("INCLUDE: cycle detected — module '%s' is already "
                           "mid-import in this execution.",
                           key.c_str()));
  }
  auto res = database_->TryClaimInclude(key);
  if (res.already_included) {
    return base::OkStatus();
  }
  if (res.poisoned) {
    return parser.statement_sql().AddTraceback(
        0,
        base::ErrStatus("INCLUDE: module '%s' poisoned by earlier failure: %s",
                        key.c_str(), res.poison_reason.c_str()));
  }
  PushIncludeFrame(key, sql, parser.statement_sql(), std::move(res.claim),
                   builtin);
  return base::OkStatus();
}

void PerfettoSqlConnection::PushIncludeFrame(
    const std::string& key,
    std::string_view sql,
    SqlSource traceback_sql,
    PerfettoSqlDatabase::IncludeClaim claim,
    bool builtin) {
  auto aux = std::make_unique<ExecutionFrameAux>();
  aux->include_key = key;
  aux->builtin = builtin;
  aux->traceback_sql = std::move(traceback_sql);
  aux->include_claim = std::move(claim);
  auto inc_parser = AcquireParser(builtin || pipelines_enabled_);
  inc_parser->Reset(SqlSource::FromModuleInclude(std::string(sql), key));
  execution_stack_.emplace_back(
      ExecutionFrame{FrameType::kInclude, std::move(inc_parser),
                     /*accumulated_stats=*/{},
                     /*current_stmt=*/std::nullopt, std::move(aux)});
}

base::Status PerfettoSqlConnection::ExecuteCreateFunction(
    const PerfettoSqlParser::CreateFunction& cf) {
  PERFETTO_TP_TRACE(metatrace::Category::QUERY_TIMELINE,
                    "CREATE PERFETTO FUNCTION",
                    [&cf](metatrace::Record* record) {
                      record->AddArg("name", cf.prototype.function_name);
                      record->AddArg("prototype", cf.prototype.ToString());
                    });

  // Handle delegating function creation
  if (cf.target_function.has_value()) {
    return RegisterDelegatingFunction(cf);
  }

  if (!cf.returns.is_table) {
    return RegisterLegacyRuntimeFunction(cf.replace, cf.prototype, cf.sql);
  }

  auto state = std::make_unique<RuntimeTableFunctionModule::State>(
      RuntimeTableFunctionModule::State{
          this,
          cf.sql,
          cf.prototype,
          cf.returns.table_columns,
          std::nullopt,
      });

  // Verify that the provided SQL prepares to a statement correctly.
  auto stmt = sqlite_connection()->PrepareStatement(cf.sql);
  RETURN_IF_ERROR(stmt.status());

  // Verify that every argument name in the function appears in the
  // argument list.
  //
  // We intentionally loop from 1 to |used_param_count| because SQL
  // parameters are 1-indexed *not* 0-indexed.
  int used_param_count = sqlite3_bind_parameter_count(stmt.sqlite_stmt());
  for (int i = 1; i <= used_param_count; ++i) {
    const char* name = sqlite3_bind_parameter_name(stmt.sqlite_stmt(), i);

    if (!name) {
      return base::ErrStatus(
          "%s: \"Nameless\" SQL parameters cannot be used in the SQL "
          "statements of view functions.",
          state->prototype.function_name.c_str());
    }

    if (!base::StartsWith(base::StringView(name), "$")) {
      return base::ErrStatus(
          "%s: invalid parameter name %s used in the SQL definition of "
          "the view function: all parameters must be prefixed with '$' not "
          "':' or '@'.",
          state->prototype.function_name.c_str(), name);
    }

    auto it = std::find_if(state->prototype.arguments.begin(),
                           state->prototype.arguments.end(),
                           [name](const sql_argument::ArgumentDefinition& arg) {
                             return arg.dollar_name() == name;
                           });
    if (it == state->prototype.arguments.end()) {
      return base::ErrStatus(
          "%s: parameter %s does not appear in the list of arguments in the "
          "prototype of the view function.",
          state->prototype.function_name.c_str(), name);
    }
  }

  // Verify that the prepared statement column count matches the return
  // count.
  auto col_count =
      static_cast<uint32_t>(sqlite3_column_count(stmt.sqlite_stmt()));
  if (col_count != state->return_values.size()) {
    return base::ErrStatus(
        "%s: number of return values %u does not match SQL statement column "
        "count %zu.",
        state->prototype.function_name.c_str(), col_count,
        state->return_values.size());
  }

  // Verify that the return names matches the prepared statement column names.
  for (uint32_t i = 0; i < col_count; ++i) {
    const char* name =
        sqlite3_column_name(stmt.sqlite_stmt(), static_cast<int>(i));
    if (name != state->return_values[i].name()) {
      return base::ErrStatus(
          "%s: column %s at index %u does not match return value name %s.",
          state->prototype.function_name.c_str(), name, i,
          state->return_values[i].name().c_str());
    }
  }
  state->temporary_create_stmt = std::move(stmt);

  // TODO(lalitm): this suffers the same non-atomic DROP/CREATE problem as
  // CREATE PERFETTO TABLE implementation above: see the comment there for
  // more info on this.
  if (cf.replace) {
    base::StackString<1024> drop("DROP TABLE IF EXISTS %s",
                                 state->prototype.function_name.c_str());
    auto res = Execute(
        SqlSource::FromTraceProcessorImplementation(drop.ToStdString()));
    RETURN_IF_ERROR(res.status());
  }

  base::StackString<1024> create(
      "CREATE VIRTUAL TABLE %s USING runtime_table_function",
      state->prototype.function_name.c_str());

  // Make sure we didn't accidentally leak a state from a previous function
  // creation.
  PERFETTO_CHECK(!runtime_table_fn_context_->temporary_create_state);

  // Move the state into the context so that it will be picked up in xCreate
  // of RuntimeTableFunctionModule.
  runtime_table_fn_context_->temporary_create_state = std::move(state);
  auto status = Execute(cf.sql.RewriteAllIgnoreExisting(
                            SqlSource::FromTraceProcessorImplementation(
                                create.ToStdString())))
                    .status();

  // If an error happened, it's possible that the state was not picked up.
  // Therefore, always reset the state just in case. OTOH if the creation
  // succeeded, the state should always have been captured.
  if (status.ok()) {
    PERFETTO_CHECK(!runtime_table_fn_context_->temporary_create_state);
  } else {
    runtime_table_fn_context_->temporary_create_state.reset();
  }
  return status;
}

base::Status PerfettoSqlConnection::RegisterDelegatingFunction(
    const PerfettoSqlParser::CreateFunction& cf) {
  PERFETTO_DCHECK(cf.target_function.has_value());

  const std::string& target_function_name = *cf.target_function;
  const std::string& new_name = cf.prototype.function_name;

  // Look up the target function in our registry
  IntrinsicFunctionInfo* info_ptr =
      intrinsic_function_registry_.Find(base::ToLower(target_function_name));
  if (info_ptr == nullptr) {
    return base::ErrStatus(
        "Target function '%s' not found in registry. "
        "Make sure it has been registered as an available function for "
        "delegation.",
        target_function_name.c_str());
  }

  const IntrinsicFunctionInfo& info = *info_ptr;

  // Determine the argument count. If the last argument is variadic, use -1
  // (SQLite's indicator for variadic functions). Otherwise use the argument
  // count from the prototype.
  bool has_variadic = !cf.prototype.arguments.empty() &&
                      cf.prototype.arguments.back().is_variadic();
  int argc =
      has_variadic ? -1 : static_cast<int>(cf.prototype.arguments.size());

  // The prototype's argc must match the target function's argc.
  PERFETTO_CHECK(argc == info.argc);

  // Check if function already exists and handle replace logic
  auto* existing_ctx = GetFunctionContextOrNull(new_name, argc);
  if (existing_ctx) {
    if (!cf.replace) {
      return base::ErrStatus(
          "CREATE PERFETTO FUNCTION[prototype=%s]: function already exists. "
          "Use CREATE OR REPLACE to overwrite.",
          cf.prototype.ToString().c_str());
    }
    // SQLite will overwrite the existing function when we register with the
    // same name - no explicit deletion needed
  }

  // Register the function with SQLite using the new alias name
  RETURN_IF_ERROR(RegisterFunctionAndAddToRegistry(
      new_name.c_str(), info.argc, info.func, info.ctx,
      nullptr,  // no destructor needed for aliased functions
      info.deterministic));

  return base::OkStatus();
}

base::Status PerfettoSqlConnection::RegisterFunctionAndAddToRegistry(
    const char* name,
    int argc,
    SqliteConnection::Fn* func,
    void* ctx,
    SqliteConnection::FnCtxDestructor* ctx_destructor,
    bool deterministic,
    bool is_intrinsic) {
  // Register with SQLite
  RETURN_IF_ERROR(connection_->RegisterFunction(name, argc, func, ctx,
                                                ctx_destructor, deterministic));

  // Track ownership / kind. This is the only place that records whether a
  // function's context is opaque (intrinsic) or a typed Destructible-derived
  // state. RegisterLegacyRuntimeFunction consults IsIntrinsicFunction before
  // downcasting. Keys are lowercased to match SQLite's case-insensitive
  // function namespace; otherwise CREATE OR REPLACE PERFETTO FUNCTION
  // IMPORT(...) (mixed-case) could bypass the intrinsic check.
  FunctionEntry entry{ctx, is_intrinsic};
  *fn_registry_.Insert(std::make_pair(base::ToLower(name), argc), entry).first =
      entry;

  // Also add to intrinsic registry for potential aliasing
  IntrinsicFunctionInfo info;
  info.func = func;
  info.argc = argc;
  info.ctx = ctx;
  info.deterministic = deterministic;
  intrinsic_function_registry_[base::ToLower(name)] = info;

  return base::OkStatus();
}

void* PerfettoSqlConnection::GetFunctionContextOrNull(const std::string& name,
                                                      int argc) const {
  const auto* entry =
      fn_registry_.Find(std::make_pair(base::ToLower(name), argc));
  return entry ? entry->ctx : nullptr;
}

bool PerfettoSqlConnection::IsIntrinsicFunction(const std::string& name,
                                                int argc) const {
  const auto* entry =
      fn_registry_.Find(std::make_pair(base::ToLower(name), argc));
  return entry && entry->is_intrinsic;
}

base::Status PerfettoSqlConnection::ExecuteCreateMacro(
    const PerfettoSqlParser::CreateMacro& create_macro) {
  PERFETTO_TP_TRACE(metatrace::Category::QUERY_TIMELINE,
                    "CREATE PERFETTO MACRO",
                    [&create_macro](metatrace::Record* record) {
                      record->AddArg("name", create_macro.name.sql());
                    });

  // Check that the argument types is one of the allowed types.
  for (const auto& [name, type] : create_macro.args) {
    if (!IsTokenAllowedInMacro(type.sql())) {
      // TODO(lalitm): add a link to create macro documentation.
      return type.AddTraceback(
          0, base::ErrStatus(
                 "Macro '%s' argument '%s' is unknown type '%s'. Allowed "
                 "types: %s",
                 create_macro.name.sql().c_str(), name.sql().c_str(),
                 type.sql().c_str(), GetTokenNamesAllowedInMacro().c_str()));
    }
  }
  if (!IsTokenAllowedInMacro(create_macro.returns.sql())) {
    // TODO(lalitm): add a link to create macro documentation.
    return create_macro.returns.AddTraceback(
        0, base::ErrStatus("Macro %s return type %s is unknown. Allowed "
                           "types: %s",
                           create_macro.name.sql().c_str(),
                           create_macro.returns.sql().c_str(),
                           GetTokenNamesAllowedInMacro().c_str()));
  }

  std::vector<std::string> args;
  args.reserve(create_macro.args.size());
  for (const auto& arg : create_macro.args) {
    args.push_back(arg.first.sql());
  }
  PerfettoSqlParser::Macro macro{
      create_macro.replace,
      create_macro.name.sql(),
      std::move(args),
      create_macro.sql,
  };
  if (auto* it = database_->macros().Find(create_macro.name.sql()); it) {
    if (!create_macro.replace) {
      // TODO(lalitm): add a link to create macro documentation.
      return create_macro.name.AddTraceback(
          0, base::ErrStatus("Macro already exists"));
    }
    *it = std::move(macro);
    return base::OkStatus();
  }
  std::string name = macro.name;
  auto it_and_inserted =
      database_->macros().Insert(std::move(name), std::move(macro));
  PERFETTO_CHECK(it_and_inserted.second);
  return base::OkStatus();
}

int PerfettoSqlConnection::OnCommit() {
  for (auto* ctx : virtual_module_state_managers_) {
    ctx->OnCommit();
  }
  return 0;
}

void PerfettoSqlConnection::OnRollback() {
  for (auto* ctx : virtual_module_state_managers_) {
    ctx->OnRollback();
  }
}

int PerfettoSqlConnection::OnProgress() {
  // SQLite calls this on the thread running the statement, the only one which
  // touches |execution_stack_|. Unless |interrupt_includes_|, a running
  // INCLUDE finishes first, since stopping it halfway poisons its module; the
  // next statement of a query is then stopped before it starts (see
  // ProcessFrame()). The frames' |interruptible| flag can't be used here: a
  // query's rows are read in Next(), after its frames are gone.
  // TODO(b/592960324): Stop INCLUDEs too once that no longer poisons modules.
  bool stop = interrupted_.load(std::memory_order_relaxed) &&
              (interrupt_includes_ || !IsIncludeRunning());
  return stop ? 1 : 0;
}

}  // namespace perfetto::trace_processor
