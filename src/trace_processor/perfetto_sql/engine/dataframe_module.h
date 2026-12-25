/*
 * Copyright (C) 2024 The Android Open Source Project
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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_ENGINE_DATAFRAME_MODULE_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_ENGINE_DATAFRAME_MODULE_H_

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "src/trace_processor/containers/null_term_string_view.h"
#include "src/trace_processor/core/common/value_fetcher.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/exec/dataframe_scannable.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/perfetto_sql/pipeline/iterator.h"
#include "src/trace_processor/sqlite/bindings/sqlite_module.h"
#include "src/trace_processor/sqlite/bindings/sqlite_result.h"
#include "src/trace_processor/sqlite/bindings/sqlite_type.h"
#include "src/trace_processor/sqlite/bindings/sqlite_value.h"
#include "src/trace_processor/sqlite/module_state_manager.h"

namespace perfetto::trace_processor {

// Adapter class between SQLite and the Dataframe API. Allows SQLite to query
// and iterate over the results of a dataframe query.
struct DataframeModule : sqlite::Module<DataframeModule> {
  static constexpr auto kType = kCreateOnly;
  static constexpr bool kSupportsWrites = false;
  static constexpr bool kDoesOverloadFunctions = false;
  static constexpr bool kDoesSupportTransactions = true;

  struct State {
    explicit State(dataframe::Dataframe* _dataframe)
        : owned_scannable(
              std::make_unique<core::exec::DataframeScannable>(_dataframe)),
          scannable(owned_scannable.get()),
          dataframe(_dataframe),
          is_static(true) {}
    explicit State(std::unique_ptr<dataframe::Dataframe> _owned_dataframe)
        : owned_dataframe(std::move(_owned_dataframe)),
          owned_scannable(std::make_unique<core::exec::DataframeScannable>(
              owned_dataframe.get())),
          scannable(owned_scannable.get()),
          dataframe(owned_dataframe.get()) {}
    explicit State(std::unique_ptr<core::exec::Scannable> _owned_scannable)
        : owned_scannable(std::move(_owned_scannable)),
          scannable(owned_scannable.get()),
          is_static(true) {}
    explicit State(core::exec::Scannable* _scannable)
        : scannable(_scannable), is_static(true) {}
    std::unique_ptr<dataframe::Dataframe> owned_dataframe;
    std::unique_ptr<core::exec::Scannable> owned_scannable;
    core::exec::Scannable* scannable = nullptr;
    dataframe::Dataframe* dataframe = nullptr;
    bool is_static = false;
    std::vector<std::string> named_indexes;
  };
  struct Context : sqlite::ModuleStateManager<DataframeModule> {
    explicit Context(sqlite::CommittedStateManager& store)
        : sqlite::ModuleStateManager<DataframeModule>(store) {}
    std::unique_ptr<State> temporary_create_state;
    core::MemoryBudget* memory_budget = nullptr;
  };
  struct SqliteValueFetcher : core::ValueFetcher {
    // Reads `args` until the next Reset().
    void Reset(sqlite3_value** args) {
      values = args;
      argv = args;
    }

    using Type = sqlite::Type;
    static const Type kInt64 = sqlite::Type::kInteger;
    static const Type kDouble = sqlite::Type::kFloat;
    static const Type kString = sqlite::Type::kText;
    static const Type kNull = sqlite::Type::kNull;

    int64_t GetInt64Value(uint32_t idx) const {
      return sqlite::value::Int64(values[idx]);
    }
    double GetDoubleValue(uint32_t idx) const {
      return sqlite::value::Double(values[idx]);
    }
    const char* GetStringValue(uint32_t idx) const {
      return sqlite::value::Text(values[idx]);
    }
    Type GetValueType(uint32_t idx) const {
      return sqlite::value::Type(values[idx]);
    }
    bool IteratorInit(uint32_t idx) {
      sqlite3_value* first;
      if (sqlite3_vtab_in_first(argv[idx], &first) != SQLITE_OK) {
        return false;
      }
      in_values.assign(argv, argv + idx + 1);
      in_values[idx] = first;
      values = in_values.data();
      return true;
    }
    bool IteratorNext(uint32_t idx) {
      PERFETTO_DCHECK(values == in_values.data());
      if (sqlite3_vtab_in_next(argv[idx], &in_values[idx]) == SQLITE_OK) {
        return true;
      }
      values = argv;
      return false;
    }

   private:
    // Where values are read: `argv`, or `in_values` while iterating a list.
    sqlite3_value** values = nullptr;
    sqlite3_value** argv = nullptr;
    // The values read while an IN list is iterated.
    std::vector<sqlite3_value*> in_values;
  };
  struct SqliteResultCallback : dataframe::CellCallback {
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
  struct ExecQuery;
  struct Vtab : sqlite::Module<DataframeModule>::Vtab {
    sqlite::ModuleStateManager<DataframeModule>::PerVtabState* state;
    Context* context = nullptr;
    // Queries of closed cursors, by idxStr, for the next cursor to reuse.
    std::vector<std::pair<std::string, std::unique_ptr<ExecQuery>>> spare;
    std::string name;
    int best_idx_num = 0;
    uint32_t id_col_idx = 0;
  };

  struct ExecQuery {
    // Negative, so telling it apart is a sign test.
    static constexpr int32_t kUnread = -1;

    ExecQuery(pipeline::RowIterator r,
              std::vector<int32_t> col_map,
              uint32_t id_col)
        : rows(std::move(r)),
          params(rows.MakeBindings<SqliteValueFetcher>()),
          col_to_batch(std::move(col_map)),
          id_batch_col(id_col) {}

    pipeline::RowIterator rows;
    pipeline::ParamBindings<SqliteValueFetcher> params;
    SqliteValueFetcher fetcher;
    // By SQLite column, the column of the batches holding it, or kUnread.
    std::vector<int32_t> col_to_batch;
    uint32_t id_batch_col = 0;
  };

  struct Cursor : sqlite::Module<DataframeModule>::Cursor {
    const char* last_idx_str = nullptr;
    std::unique_ptr<ExecQuery> exec;
    bool eof = true;
  };

  static int Create(sqlite3*,
                    void*,
                    int,
                    const char* const*,
                    sqlite3_vtab**,
                    char**);
  static int Destroy(sqlite3_vtab*);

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

  static int Begin(sqlite3_vtab*) { return SQLITE_OK; }
  static int Sync(sqlite3_vtab*) { return SQLITE_OK; }
  static int Commit(sqlite3_vtab*) { return SQLITE_OK; }
  static int Rollback(sqlite3_vtab*) { return SQLITE_OK; }
  static int Savepoint(sqlite3_vtab* t, int r) {
    DataframeModule::Vtab* vtab = GetVtab(t);
    sqlite::ModuleStateManager<DataframeModule>::OnSavepoint(vtab->state, r);
    return SQLITE_OK;
  }
  static int Release(sqlite3_vtab* t, int r) {
    DataframeModule::Vtab* vtab = GetVtab(t);
    sqlite::ModuleStateManager<DataframeModule>::OnRelease(vtab->state, r);
    return SQLITE_OK;
  }
  static int RollbackTo(sqlite3_vtab* t, int r) {
    DataframeModule::Vtab* vtab = GetVtab(t);
    sqlite::ModuleStateManager<DataframeModule>::OnRollbackTo(vtab->state, r);
    return SQLITE_OK;
  }

  // This needs to happen at the end as it depends on the functions
  // defined above.
  static constexpr sqlite3_module kModule = CreateModule();
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_ENGINE_DATAFRAME_MODULE_H_
