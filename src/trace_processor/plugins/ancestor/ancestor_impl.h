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

#ifndef SRC_TRACE_PROCESSOR_PLUGINS_ANCESTOR_ANCESTOR_IMPL_H_
#define SRC_TRACE_PROCESSOR_PLUGINS_ANCESTOR_ANCESTOR_IMPL_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "perfetto/trace_processor/basic_types.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/core/plugin/registration.h"
#include "src/trace_processor/plugins/ancestor/tables_py.h"
#include "src/trace_processor/tables/profiler_tables_py.h"
#include "src/trace_processor/tables/slice_tables_py.h"

namespace perfetto::trace_processor {

class PerfettoSqlConnection;

// Implements the following dynamic tables:
// * ancestor_slice
// * experimental_ancestor_stack_profile_callsite
//
// See docs/analysis/trace-processor for usage.
class Ancestor : public StaticTableFunction {
 public:
  enum class Type : uint8_t {
    kSlice = 1,
    kStackProfileCallsite = 3,
  };
  class SliceCursor : public StaticTableFunction::Cursor {
   public:
    SliceCursor(Type type,
                StringPool* pool,
                const core::exec::Scannable& slice_table);
    bool Run(const std::vector<SqlValue>& arguments) override;

   private:
    Type type_;
    tables::SliceSubsetTable table_;
    tables::SliceTable::ConstCursor slice_by_id_;
    std::vector<tables::SliceSubsetTable::Row> rows_;
  };
  class StackProfileCursor : public StaticTableFunction::Cursor {
   public:
    StackProfileCursor(StringPool* pool,
                       const core::exec::Scannable& callsite_table);
    bool Run(const std::vector<SqlValue>& arguments) override;

   private:
    tables::AncestorStackProfileCallsiteTable table_;
    tables::StackProfileCallsiteTable::ConstCursor callsite_by_id_;
    std::vector<tables::AncestorStackProfileCallsiteTable::Row> rows_;
  };

  Ancestor(Type type, StringPool* pool, const PerfettoSqlConnection* conn);

  std::unique_ptr<StaticTableFunction::Cursor> MakeCursor() override;
  dataframe::DataframeSpec CreateSpec() override;
  std::string TableName() override;
  uint32_t GetArgumentCount() const override;

  static tables::SliceTable::ConstCursor MakeSliceParentCursor(
      const core::exec::Scannable& slice_table);

  // Appends ancestor SliceIds of |slice_id| in id order into |out|.
  static void GetAncestorSliceIds(tables::SliceTable::ConstCursor& parent_cur,
                                  tables::SliceTable::Id slice_id,
                                  std::vector<tables::SliceTable::Id>* out);

 private:
  Type type_;
  StringPool* pool_ = nullptr;
  const PerfettoSqlConnection* conn_ = nullptr;
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_PLUGINS_ANCESTOR_ANCESTOR_IMPL_H_
