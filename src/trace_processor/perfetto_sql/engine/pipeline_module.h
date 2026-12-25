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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_ENGINE_PIPELINE_MODULE_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_ENGINE_PIPELINE_MODULE_H_

#include <sqlite3.h>

#include <cstdint>
#include <optional>
#include <vector>

#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/value_fetcher.h"
#include "src/trace_processor/core/dataframe/runtime_dataframe_builder.h"
#include "src/trace_processor/perfetto_sql/pipeline/iterator.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipeline/pipeline_sql.h"
#include "src/trace_processor/sqlite/bindings/sqlite_aggregate_function.h"
#include "src/trace_processor/sqlite/bindings/sqlite_function.h"
#include "src/trace_processor/sqlite/bindings/sqlite_module.h"

namespace perfetto::trace_processor {

class PerfettoSqlConnection;

// `__intrinsic_dataframe_agg('a,b', a, b)`: builds a dataframe of a relation,
// as a PERFETTO TABLE is built, for a pipeline to read. Gives NULL for a
// relation with no rows, as the aggregate then never sees its column names.
struct DataframeAgg : sqlite::AggregateFunction<DataframeAgg> {
  static constexpr const char* kName = pipeline::kDataframeAggFunction;
  static constexpr int kArgCount = -1;
  using UserData = StringPool;

  struct AggCtx : sqlite::AggregateContext<AggCtx> {
    std::optional<dataframe::RuntimeDataframeBuilder> builder;
  };

  static void Step(sqlite3_context*, int argc, sqlite3_value** argv);
  static void Final(sqlite3_context*);
};

// `__intrinsic_dataframes(tag, df, ...)`: gathers the relations a
// pipeline reads as `&tag` into one list, so the table function takes them all
// as one argument.
struct DataframesFunction : sqlite::Function<DataframesFunction> {
  static constexpr const char* kName = pipeline::kDataframesFunction;
  static constexpr int kArgCount = -1;

  static void Step(sqlite3_context*, int argc, sqlite3_value** argv);
};

// The values of a pipeline's parameters, as `__intrinsic_values` packs them.
struct ParamValues {
  std::vector<pipeline::Literal> values;
};

// `__intrinsic_values(v, ...)`: packs the values of a pipeline's parameters
// into one argument.
struct ValuesFunction : sqlite::Function<ValuesFunction> {
  static constexpr const char* kName = pipeline::kValuesFunction;
  static constexpr int kArgCount = -1;

  static void Step(sqlite3_context*, int argc, sqlite3_value** argv);
};

// The dataframe of the row `stmt` is at: `stmt` is a
// `SELECT __intrinsic_dataframe_agg(...)`. Null for a relation with no rows.
std::shared_ptr<const dataframe::Dataframe> DataframeOfArg(sqlite3_stmt* stmt);

// Runs a pipeline nested in SQL from its text, compiled when read:
// `__intrinsic_pipeline('FROM t |> ...', 'a,b')`, with the names of its outputs
// when the SQL was written. Pipelines output into fixed columns `c0`, `c1`,
// ..., which the SQL reading them renames. The relations only the SQL around
// the pipeline can read, which its text reads as `&N`, follow as a list:
// `__intrinsic_pipeline('FROM &4(a, b) AS q |> ...', 'a,b',
// (SELECT __intrinsic_dataframes(4, (SELECT
// __intrinsic_dataframe_agg('a,b', "a", "b") FROM q))))`.
struct PipelineModule : sqlite::Module<PipelineModule> {
  static constexpr auto kType = kEponymousOnly;
  static constexpr bool kSupportsWrites = false;
  static constexpr bool kDoesOverloadFunctions = false;

  struct Context {
    // Loads the statements this module runs.
    PerfettoSqlConnection* connection = nullptr;
  };
  struct Vtab : sqlite::Module<PipelineModule>::Vtab {
    Context* context = nullptr;
  };
  // The values of a pipeline's parameters, as `__intrinsic_values` packs
  // them, by the bound value each is read as.
  struct ParamFetcher : core::ValueFetcher {
    using Type = int;
    static constexpr Type kInt64 = 0;
    static constexpr Type kDouble = 1;
    static constexpr Type kString = 2;
    static constexpr Type kNull = 3;

    int64_t GetInt64Value(uint32_t i) const { return (*values)[i].int_value; }
    double GetDoubleValue(uint32_t i) const {
      return (*values)[i].double_value;
    }
    const char* GetStringValue(uint32_t i) const {
      return (*values)[i].text.c_str();
    }
    Type GetValueType(uint32_t i) const {
      const pipeline::Literal& value = (*values)[i];
      return value.is_double()   ? kDouble
             : value.is_string() ? kString
             : value.is_null()   ? kNull
                                 : kInt64;
    }
    // A parameter is never a list.
    bool IteratorInit(uint32_t) const { return false; }
    bool IteratorNext(uint32_t) const { return false; }

    const std::vector<pipeline::Literal>* values = nullptr;
  };

  struct Cursor : sqlite::Module<PipelineModule>::Cursor {
    std::optional<pipeline::RowIterator> rows;
    // Set if the pipeline reads parameters, which each filter binds.
    std::optional<pipeline::ParamBindings<ParamFetcher>> bindings;
    bool eof = true;
  };

  static int Connect(sqlite3*,
                     void*,
                     int,
                     const char* const*,
                     sqlite3_vtab**,
                     char**);
  static int Disconnect(sqlite3_vtab*);

  static int BestIndex(sqlite3_vtab*, sqlite3_index_info*);

  static int Open(sqlite3_vtab*, sqlite3_vtab_cursor**);
  static int Close(sqlite3_vtab_cursor*);

  static int Filter(sqlite3_vtab_cursor*,
                    int,
                    const char*,
                    int,
                    sqlite3_value**);
  static int Next(sqlite3_vtab_cursor*);
  static int Eof(sqlite3_vtab_cursor*);
  static int Column(sqlite3_vtab_cursor*, sqlite3_context*, int);
  static int Rowid(sqlite3_vtab_cursor*, sqlite_int64*);

  // This needs to happen at the end as it depends on the functions
  // defined above.
  static constexpr sqlite3_module kModule = CreateModule();
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_ENGINE_PIPELINE_MODULE_H_
