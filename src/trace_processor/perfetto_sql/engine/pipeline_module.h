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
#include <string>
#include <vector>

#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/value_fetcher.h"
#include "src/trace_processor/core/dataframe/runtime_dataframe_builder.h"
#include "src/trace_processor/perfetto_sql/pipeline/iterator.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipeline/pipeline_sql.h"
#include "src/trace_processor/perfetto_sql/pipesql/translator.h"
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
//
// Equalities, ranges and IN on the outputs, and a LIMIT and OFFSET, run as a
// WHERE and LIMIT on top of the pipeline. SQLite tests a condition again
// unless its value was known when the query was planned, so the WHERE is known
// to compare it as SQLite would; a LIMIT is only taken when no condition is.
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
  // The values a run binds, by bound value: the parameters', as
  // `__intrinsic_values` packs them, then those of the conditions the
  // pipeline runs. Blobs in an IN list are skipped: they equal no output.
  struct ArgFetcher : core::ValueFetcher {
    using Type = int;
    static constexpr Type kInt64 = SQLITE_INTEGER;
    static constexpr Type kDouble = SQLITE_FLOAT;
    static constexpr Type kString = SQLITE_TEXT;
    static constexpr Type kNull = SQLITE_NULL;

    int64_t GetInt64Value(uint32_t i) const {
      return i < first ? (*params)[i].int_value
                       : sqlite3_value_int64(values[i - first]);
    }
    double GetDoubleValue(uint32_t i) const {
      return i < first ? (*params)[i].double_value
                       : sqlite3_value_double(values[i - first]);
    }
    const char* GetStringValue(uint32_t i) const {
      return i < first ? (*params)[i].text.c_str()
                       : reinterpret_cast<const char*>(
                             sqlite3_value_text(values[i - first]));
    }
    Type GetValueType(uint32_t i) const {
      if (i >= first) {
        return sqlite3_value_type(values[i - first]);
      }
      const pipeline::Literal& param = (*params)[i];
      return param.is_double()   ? kDouble
             : param.is_string() ? kString
             : param.is_null()   ? kNull
                                 : kInt64;
    }
    // Only a condition is a list.
    bool IteratorInit(uint32_t i) {
      return Skip(i,
                  sqlite3_vtab_in_first(args[i - first], &values[i - first]));
    }
    bool IteratorNext(uint32_t i) {
      return Skip(i, sqlite3_vtab_in_next(args[i - first], &values[i - first]));
    }
    bool Skip(uint32_t i, int rc) {
      sqlite3_value*& value = values[i - first];
      while (rc == SQLITE_OK && value &&
             sqlite3_value_type(value) == SQLITE_BLOB) {
        rc = sqlite3_vtab_in_next(args[i - first], &value);
      }
      return rc == SQLITE_OK && value;
    }

    const std::vector<pipeline::Literal>* params = nullptr;
    // The bound value of the first condition: the parameters' count.
    uint32_t first = 0;
    // The argument of each condition the pipeline runs.
    std::vector<sqlite3_value*> args;
    std::vector<sqlite3_value*> values;
  };

  // A condition on an output taken from SQLite.
  struct Condition {
    uint32_t column = 0;
    core::Op op{core::Eq{}};
    // Whether SQLite tests it again.
    bool rechecked = false;
  };

  struct Cursor : sqlite::Module<PipelineModule>::Cursor {
    std::optional<pipeline::RowIterator> rows;
    // Set if a run binds values.
    std::optional<pipeline::ParamBindings<ArgFetcher>> bindings;
    // What `rows` was loaded with: the idxStr it parsed, which of its
    // conditions the pipeline runs, and its limit.
    std::string idx_str;
    std::vector<Condition> conditions;
    bool has_limit = false;
    bool has_offset = false;
    std::vector<bool> run;
    int64_t limit = -1;
    int64_t offset = 0;
    ArgFetcher fetcher;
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
