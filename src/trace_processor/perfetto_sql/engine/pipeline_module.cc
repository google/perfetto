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

#include "src/trace_processor/perfetto_sql/engine/pipeline_module.h"

#include <sqlite3.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_utils.h"
#include "src/trace_processor/containers/null_term_string_view.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/runtime_dataframe_builder.h"
#include "src/trace_processor/perfetto_sql/engine/perfetto_sql_connection.h"
#include "src/trace_processor/perfetto_sql/engine/sqlite_dataframe_builder.h"
#include "src/trace_processor/perfetto_sql/pipeline/iterator.h"
#include "src/trace_processor/perfetto_sql/pipeline/pipeline_sql.h"
#include "src/trace_processor/perfetto_sql/pipesql/translator.h"
#include "src/trace_processor/sqlite/bindings/sqlite_result.h"
#include "src/trace_processor/sqlite/bindings/sqlite_value.h"
#include "src/trace_processor/sqlite/sqlite_utils.h"

namespace perfetto::trace_processor {
namespace {

// The pointer types of what __intrinsic_dataframe_agg and
// __intrinsic_dataframes give.
constexpr char kDataframePointerType[] = "PIPELINE_DATAFRAME";
constexpr char kDataframesPointerType[] = "PIPELINE_DATAFRAMES";

// Shared, so a cursor keeps the dataframes it loaded alive.
using SharedDataframe = std::shared_ptr<const dataframe::Dataframe>;

// What __intrinsic_dataframes gives: the relations a pipeline reads as `&N`,
// each with its tag N and its rows, null if it has none.
struct DataframeList {
  std::vector<uint32_t> tags;
  std::vector<SharedDataframe> dataframes;
};

// The table function's arguments: the pipeline's text, its outputs, then the
// list of the relations it reads. They come before the outputs: SQLite only
// says which of a table's first 63 columns a query reads, and those are best
// spent on the outputs.
constexpr int kTextColumn = 0;
constexpr int kOutputsColumn = 1;
constexpr int kDataframesColumn = 2;
constexpr int kParamsColumn = 3;
constexpr int kParamTypesColumn = 4;
constexpr int kFirstOutputColumn = 5;

// idxNum: whether dataframes are given.
constexpr int kHasDataframes = 1;
constexpr int kHasParams = 2;
constexpr char kParamValuesPointerType[] = "PIPELINE_PARAM_VALUES";

struct SqliteCellCallback {
  void OnCell(int64_t v) const { sqlite::result::Long(ctx, v); }
  void OnCell(double v) const { sqlite::result::Double(ctx, v); }
  void OnCell(NullTermStringView v) const {
    sqlite::result::StaticTerminatedString(ctx, v.data(), v.size());
  }
  void OnCell(std::nullptr_t) const { sqlite::result::Null(ctx); }
  void OnCell(uint32_t v) const { sqlite::result::Long(ctx, v); }
  void OnCell(int32_t v) const { sqlite::result::Long(ctx, v); }
  sqlite3_context* ctx;
};

std::string Schema() {
  // Public names (which may repeat) are applied by the outer SELECT.
  std::vector<std::string> columns{"pipeline HIDDEN", "outputs HIDDEN",
                                   "dataframes HIDDEN", "params HIDDEN",
                                   "param_types HIDDEN"};
  for (uint32_t i = 0; i < pipeline::kMaxPipelineColumns; ++i) {
    columns.push_back("c" + std::to_string(i));
  }
  return "CREATE TABLE x(" + base::Join(columns, ", ") + ")";
}

// Surfaces the executor's error, if any, once rows stop.
int CheckStatus(PipelineModule::Cursor* cursor) {
  const base::Status& status = cursor->rows->status();
  return status.ok() ? SQLITE_OK
                     : sqlite::utils::SetError(cursor->pVtab, status);
}

std::string_view TextOf(sqlite3_value* value) {
  return std::string_view(
      reinterpret_cast<const char*>(sqlite3_value_text(value)),
      static_cast<size_t>(sqlite3_value_bytes(value)));
}

// The slow path of Filter: loads the pipeline `argv` gives into `c`.
PERFETTO_NO_INLINE int Load(PipelineModule::Cursor* c,
                            int idx_num,
                            sqlite3_value** argv) {
  if (sqlite3_value_type(argv[0]) != SQLITE_TEXT ||
      sqlite3_value_type(argv[1]) != SQLITE_TEXT) {
    return sqlite::utils::SetError(
        c->pVtab, "__intrinsic_pipeline: expected a pipeline and its outputs");
  }
  // Only alive while Load runs: once bound, the iterator shares ownership of
  // each column it reads, so nothing needs to keep the dataframes alive.
  const DataframeList no_relations;
  const DataframeList* list = &no_relations;
  // NULL when the pipeline is passed no relations; a pointer reads as NULL
  // too, so only a NULL without one is none.
  if (idx_num & kHasDataframes) {
    const auto* given =
        sqlite::value::Pointer<DataframeList>(argv[2], kDataframesPointerType);
    if (!given && !sqlite::value::IsNull(argv[2])) {
      return sqlite::utils::SetError(
          c->pVtab, "__intrinsic_pipeline: expected dataframes");
    }
    list = given ? given : list;
  }
  std::vector<const dataframe::Dataframe*> inputs;
  for (const SharedDataframe& input : list->dataframes) {
    inputs.push_back(input.get());
  }
  std::vector<pipeline::PipelineParam> params;
  if (idx_num & kHasParams) {
    sqlite3_value* types = argv[(idx_num & kHasDataframes) ? 4 : 3];
    if (sqlite3_value_type(types) != SQLITE_TEXT) {
      return sqlite::utils::SetError(
          c->pVtab, "__intrinsic_pipeline: expected parameter types");
    }
    auto read = pipeline::ReadPipelineParams(TextOf(types));
    if (!read.ok()) {
      return sqlite::utils::SetError(c->pVtab, read.status());
    }
    params = std::move(*read);
  }
  PipelineModule::Context* context = PipelineModule::GetVtab(c->pVtab)->context;
  auto rows = context->connection->LoadPipeline(
      TextOf(argv[0]), TextOf(argv[1]), list->tags, inputs, params);
  if (!rows.ok()) {
    return sqlite::utils::SetError(c->pVtab, rows.status());
  }
  c->rows.emplace(std::move(*rows));
  c->bindings.reset();
  if (!params.empty()) {
    c->bindings.emplace(c->rows->MakeBindings<PipelineModule::ParamFetcher>());
  }
  return SQLITE_OK;
}

}  // namespace

std::shared_ptr<const dataframe::Dataframe> DataframeOfArg(sqlite3_stmt* stmt) {
  const auto* dataframe = sqlite::value::Pointer<SharedDataframe>(
      sqlite3_column_value(stmt, 0), kDataframePointerType);
  return dataframe ? *dataframe : nullptr;
}

void ValuesFunction::Step(sqlite3_context* ctx,
                          int argc,
                          sqlite3_value** argv) {
  auto params = std::make_unique<ParamValues>();
  for (int i = 0; i < argc; ++i) {
    switch (sqlite3_value_type(argv[i])) {
      case SQLITE_INTEGER:
        params->values.push_back(
            pipeline::Literal::Int64(sqlite3_value_int64(argv[i])));
        break;
      case SQLITE_FLOAT:
        params->values.push_back(
            pipeline::Literal::Double(sqlite3_value_double(argv[i])));
        break;
      case SQLITE_TEXT:
        params->values.push_back(pipeline::Literal::String(TextOf(argv[i])));
        break;
      case SQLITE_NULL:
        params->values.push_back(pipeline::Literal::Null());
        break;
      default:
        return sqlite::utils::SetError(
            ctx, base::ErrStatus("%s: a parameter cannot be a blob", kName));
    }
  }
  return sqlite::result::UniquePointer(ctx, std::move(params),
                                       kParamValuesPointerType);
}

void DataframesFunction::Step(sqlite3_context* ctx,
                              int argc,
                              sqlite3_value** argv) {
  auto list = std::make_unique<DataframeList>();
  for (int i = 0; i + 1 < argc; i += 2) {
    // A pointer reads as NULL, so only a NULL without one is no rows.
    const auto* dataframe = sqlite::value::Pointer<SharedDataframe>(
        argv[i + 1], kDataframePointerType);
    if (sqlite3_value_type(argv[i]) != SQLITE_INTEGER ||
        (!dataframe && !sqlite::value::IsNull(argv[i + 1]))) {
      break;
    }
    list->tags.push_back(static_cast<uint32_t>(sqlite3_value_int64(argv[i])));
    list->dataframes.push_back(dataframe ? *dataframe : nullptr);
  }
  if (list->tags.size() * 2 != static_cast<size_t>(argc)) {
    return sqlite::utils::SetError(
        ctx, base::ErrStatus("%s: expected tags and dataframes", kName));
  }
  return sqlite::result::UniquePointer(ctx, std::move(list),
                                       kDataframesPointerType);
}

void DataframeAgg::Step(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
  if (argc < 1) {
    return sqlite::utils::SetError(
        ctx, base::ErrStatus("%s: expected column names", kName));
  }
  AggCtx& agg = AggCtx::GetOrCreateContextForStep(ctx);
  auto count = static_cast<uint32_t>(argc - 1);
  if (!agg.builder) {
    const char* text = sqlite::value::Text(argv[0]);
    std::vector<std::string> names = base::SplitString(text ? text : "", ",");
    if (names.size() != count) {
      return sqlite::utils::SetError(
          ctx, base::ErrStatus("%s: expected %zu values, not %u", kName,
                               names.size(), count));
    }
    dataframe::RuntimeDataframeBuilder::Options options;
    options.emit_auto_id = false;
    options.analyze = false;
    agg.builder.emplace(std::move(names), GetUserData(ctx), options);
  }
  base::Status status = AddSqliteValuesRow(*agg.builder, argv + 1, count);
  if (!status.ok()) {
    return sqlite::utils::SetError(ctx, kName, status);
  }
}

void DataframeAgg::Final(sqlite3_context* ctx) {
  auto agg = AggCtx::GetContextOrNullForFinal(ctx);
  if (!agg.get() || !agg.get()->builder) {
    return sqlite::result::Null(ctx);
  }
  base::StatusOr<dataframe::Dataframe> dataframe =
      std::move(*agg.get()->builder).Build();
  if (!dataframe.ok()) {
    return sqlite::utils::SetError(ctx, kName, dataframe.status());
  }
  return sqlite::result::UniquePointer(
      ctx,
      std::make_unique<SharedDataframe>(
          std::make_shared<const dataframe::Dataframe>(std::move(*dataframe))),
      kDataframePointerType);
}

int PipelineModule::Connect(sqlite3* db,
                            void* raw_ctx,
                            int,
                            const char* const*,
                            sqlite3_vtab** vtab,
                            char**) {
  std::string schema = Schema();
  if (int r = sqlite3_declare_vtab(db, schema.c_str()); r != SQLITE_OK) {
    return r;
  }
  auto res = std::make_unique<Vtab>();
  res->context = GetContext(raw_ctx);
  *vtab = res.release();
  return SQLITE_OK;
}

int PipelineModule::Disconnect(sqlite3_vtab* vtab) {
  std::unique_ptr<Vtab> v(GetVtab(vtab));
  return SQLITE_OK;
}

int PipelineModule::BestIndex(sqlite3_vtab*, sqlite3_index_info* info) {
  int text = -1;
  int outputs = -1;
  int dataframes = -1;
  int params = -1;
  int param_types = -1;
  for (int i = 0; i < info->nConstraint; ++i) {
    const auto& constraint = info->aConstraint[i];
    if (constraint.op != SQLITE_INDEX_CONSTRAINT_EQ) {
      continue;
    }
    // Without the pipeline and its arguments there is nothing to run.
    if (constraint.iColumn == kTextColumn ||
        constraint.iColumn == kOutputsColumn) {
      if (!constraint.usable) {
        return SQLITE_CONSTRAINT;
      }
      (constraint.iColumn == kTextColumn ? text : outputs) = i;
    }
    if (constraint.iColumn == kDataframesColumn ||
        constraint.iColumn == kParamsColumn ||
        constraint.iColumn == kParamTypesColumn) {
      if (!constraint.usable) {
        return SQLITE_CONSTRAINT;
      }
      (constraint.iColumn == kDataframesColumn ? dataframes
       : constraint.iColumn == kParamsColumn   ? params
                                               : param_types) = i;
    }
  }
  if (text == -1 || outputs == -1 || (params == -1) != (param_types == -1)) {
    return SQLITE_CONSTRAINT;
  }
  int argc = 0;
  info->aConstraintUsage[text].argvIndex = ++argc;
  info->aConstraintUsage[text].omit = true;
  info->aConstraintUsage[outputs].argvIndex = ++argc;
  info->aConstraintUsage[outputs].omit = true;
  info->idxNum = 0;
  if (dataframes != -1) {
    info->aConstraintUsage[dataframes].argvIndex = ++argc;
    info->aConstraintUsage[dataframes].omit = true;
    info->idxNum |= kHasDataframes;
  }
  if (params != -1) {
    info->aConstraintUsage[params].argvIndex = ++argc;
    info->aConstraintUsage[params].omit = true;
    info->aConstraintUsage[param_types].argvIndex = ++argc;
    info->aConstraintUsage[param_types].omit = true;
    info->idxNum |= kHasParams;
  }
  info->estimatedCost = 1e9;
  return SQLITE_OK;
}

int PipelineModule::Open(sqlite3_vtab*, sqlite3_vtab_cursor** cursor) {
  *cursor = std::make_unique<Cursor>().release();
  return SQLITE_OK;
}

int PipelineModule::Close(sqlite3_vtab_cursor* cursor) {
  std::unique_ptr<Cursor> c(GetCursor(cursor));
  return SQLITE_OK;
}

int PipelineModule::Filter(sqlite3_vtab_cursor* cursor,
                           int idx_num,
                           const char*,
                           int,
                           sqlite3_value** argv) {
  Cursor* c = GetCursor(cursor);
  const std::vector<pipeline::Literal> no_params;
  const std::vector<pipeline::Literal>* params = &no_params;
  if (idx_num & kHasParams) {
    const auto* given = sqlite::value::Pointer<ParamValues>(
        argv[(idx_num & kHasDataframes) ? 3 : 2], kParamValuesPointerType);
    if (!given) {
      return sqlite::utils::SetError(
          c->pVtab, "__intrinsic_pipeline: expected parameter values");
    }
    params = &given->values;
  }
  // The statement and its dataframes are the same on every filter, so it is
  // loaded once per cursor; each filter binds its parameters' values.
  if (PERFETTO_UNLIKELY(!c->rows)) {
    if (int rc = Load(c, idx_num, argv); rc != SQLITE_OK) {
      return rc;
    }
  }
  if (c->bindings) {
    PipelineModule::ParamFetcher fetcher;
    fetcher.values = params;
    c->eof = !c->rows->Open(c->bindings->Bind(fetcher));
  } else {
    c->eof = !c->rows->Open();
  }
  if (c->eof) {
    return CheckStatus(c);
  }
  return SQLITE_OK;
}

int PipelineModule::Next(sqlite3_vtab_cursor* cursor) {
  Cursor* c = GetCursor(cursor);
  c->eof = !c->rows->Next();
  if (c->eof) {
    return CheckStatus(c);
  }
  return SQLITE_OK;
}

int PipelineModule::Eof(sqlite3_vtab_cursor* cursor) {
  return GetCursor(cursor)->eof;
}

int PipelineModule::Column(sqlite3_vtab_cursor* cursor,
                           sqlite3_context* ctx,
                           int n) {
  Cursor* c = GetCursor(cursor);
  // Unsigned subtraction catches both hidden columns (n < kFirstOutputColumn)
  // and out-of-range output columns in a single branch on the hot path.
  auto out_col = static_cast<uint32_t>(n - kFirstOutputColumn);
  if (PERFETTO_UNLIKELY(out_col >= c->rows->column_count())) {
    if (n < kFirstOutputColumn) {
      sqlite::result::Null(ctx);
    } else {
      sqlite::utils::SetError(ctx, "__intrinsic_pipeline: no such column");
    }
    return SQLITE_OK;
  }
  c->rows->Cell(out_col, SqliteCellCallback{ctx});
  return SQLITE_OK;
}

int PipelineModule::Rowid(sqlite3_vtab_cursor* cursor, sqlite_int64*) {
  // A position in one run need not be the same row in another, filtered
  // differently, so rows have no rowid rather than a misleading one.
  return sqlite::utils::SetError(cursor->pVtab,
                                 "__intrinsic_pipeline: a pipeline's rows have "
                                 "no rowid");
}

}  // namespace perfetto::trace_processor
