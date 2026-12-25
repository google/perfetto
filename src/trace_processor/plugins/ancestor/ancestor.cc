/*
 * Copyright (C) 2020 The Android Open Source Project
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

#include "src/trace_processor/plugins/ancestor/ancestor.h"

#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/trace_processor/basic_types.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/core/plugin/plugin.h"
#include "src/trace_processor/core/plugin/registration.h"
#include "src/trace_processor/perfetto_sql/engine/perfetto_sql_connection.h"
#include "src/trace_processor/plugins/ancestor/ancestor_impl.h"
#include "src/trace_processor/plugins/ancestor/tables_py.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/profiler_tables_py.h"
#include "src/trace_processor/tables/slice_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace perfetto::trace_processor {

Ancestor::SliceCursor::SliceCursor(Type type,
                                   StringPool* pool,
                                   const core::exec::Scannable& slice_table)
    : type_(type),
      table_(pool),
      slice_by_id_(tables::SliceTable::CreateCursor(
          slice_table,
          {dataframe::FilterSpec{tables::SliceTable::ColumnIndex::id, 0,
                                 dataframe::Eq{}, std::nullopt}})) {
  PERFETTO_DCHECK(slice_table.string_pool() == pool);
}

bool Ancestor::SliceCursor::Run(const std::vector<SqlValue>& arguments) {
  PERFETTO_DCHECK(arguments.size() == 1);

  rows_.clear();
  table_.Clear();

  if (arguments[0].is_null()) {
    return OnSuccess(&table_.dataframe());
  }
  if (arguments[0].type != SqlValue::Type::kLong) {
    return OnFailure(base::ErrStatus("start id should be an integer."));
  }
  PERFETTO_DCHECK(type_ == Type::kSlice);

  int64_t start_val = arguments[0].long_value;
  if (start_val < 0) {
    return OnFailure(base::ErrStatus("no row with id %" PRId64, start_val));
  }
  slice_by_id_.SetFilterValueUnchecked(0, start_val);
  slice_by_id_.Execute();
  if (slice_by_id_.Eof()) {
    return OnFailure(base::ErrStatus("no row with id %" PRId64, start_val));
  }

  auto maybe_parent_id = slice_by_id_.parent_id();
  while (maybe_parent_id) {
    slice_by_id_.SetFilterValueUnchecked(0, maybe_parent_id->value);
    slice_by_id_.Execute();
    PERFETTO_CHECK(!slice_by_id_.Eof());
    rows_.push_back(tables::SliceSubsetTable::Row{
        slice_by_id_.id(),
        slice_by_id_.ts(),
        slice_by_id_.dur(),
        slice_by_id_.track_id(),
        slice_by_id_.category(),
        slice_by_id_.name(),
        slice_by_id_.depth(),
        slice_by_id_.parent_id(),
        slice_by_id_.arg_set_id(),
        slice_by_id_.thread_ts(),
        slice_by_id_.thread_dur(),
        slice_by_id_.thread_instruction_count(),
        slice_by_id_.thread_instruction_delta(),
    });
    maybe_parent_id = slice_by_id_.parent_id();
  }
  std::reverse(rows_.begin(), rows_.end());
  for (const auto& row : rows_) {
    table_.Insert(row);
  }
  return OnSuccess(&table_.dataframe());
}

Ancestor::StackProfileCursor::StackProfileCursor(
    StringPool* pool,
    const core::exec::Scannable& callsite_table)
    : table_(pool),
      callsite_by_id_(tables::StackProfileCallsiteTable::CreateCursor(
          callsite_table,
          {dataframe::FilterSpec{
              tables::StackProfileCallsiteTable::ColumnIndex::id, 0,
              dataframe::Eq{}, std::nullopt}})) {}

bool Ancestor::StackProfileCursor::Run(const std::vector<SqlValue>& arguments) {
  PERFETTO_DCHECK(arguments.size() == 1);

  rows_.clear();
  table_.Clear();

  if (arguments[0].is_null()) {
    return OnSuccess(&table_.dataframe());
  }
  if (arguments[0].type != SqlValue::Type::kLong) {
    return OnFailure(base::ErrStatus("start id should be an integer."));
  }

  int64_t start_val = arguments[0].long_value;
  if (start_val < 0) {
    return OnFailure(base::ErrStatus("no row with id %" PRId64, start_val));
  }
  callsite_by_id_.SetFilterValueUnchecked(0, start_val);
  callsite_by_id_.Execute();
  if (callsite_by_id_.Eof()) {
    return OnFailure(base::ErrStatus("no row with id %" PRId64, start_val));
  }

  auto maybe_parent_id = callsite_by_id_.parent_id();
  while (maybe_parent_id) {
    callsite_by_id_.SetFilterValueUnchecked(0, maybe_parent_id->value);
    callsite_by_id_.Execute();
    PERFETTO_CHECK(!callsite_by_id_.Eof());
    rows_.push_back(tables::AncestorStackProfileCallsiteTable::Row{
        callsite_by_id_.id(),
        callsite_by_id_.depth(),
        callsite_by_id_.parent_id(),
        callsite_by_id_.frame_id(),
    });
    maybe_parent_id = callsite_by_id_.parent_id();
  }
  std::reverse(rows_.begin(), rows_.end());
  for (const auto& row : rows_) {
    table_.Insert(row);
  }
  return OnSuccess(&table_.dataframe());
}

Ancestor::Ancestor(Type type,
                   StringPool* pool,
                   const PerfettoSqlConnection* conn)
    : type_(type), pool_(pool), conn_(conn) {}

std::unique_ptr<StaticTableFunction::Cursor> Ancestor::MakeCursor() {
  switch (type_) {
    case Type::kSlice:
      return std::make_unique<SliceCursor>(
          type_, pool_, conn_->GetScannable(tables::SliceTable::Name()));
    case Type::kStackProfileCallsite:
      return std::make_unique<StackProfileCursor>(
          pool_,
          conn_->GetScannable(tables::StackProfileCallsiteTable::Name()));
  }
  PERFETTO_FATAL("For GCC");
}

dataframe::DataframeSpec Ancestor::CreateSpec() {
  switch (type_) {
    case Type::kSlice:
      return tables::SliceSubsetTable::kSpec.ToUntypedDataframeSpec();
    case Type::kStackProfileCallsite:
      return tables::AncestorStackProfileCallsiteTable::kSpec
          .ToUntypedDataframeSpec();
  }
  PERFETTO_FATAL("For GCC");
}

std::string Ancestor::TableName() {
  switch (type_) {
    case Type::kSlice:
      return "ancestor_slice";
    case Type::kStackProfileCallsite:
      return "experimental_ancestor_stack_profile_callsite";
  }
  PERFETTO_FATAL("For GCC");
}

uint32_t Ancestor::GetArgumentCount() const {
  return 1;
}

// static
tables::SliceTable::ConstCursor Ancestor::MakeSliceParentCursor(
    const core::exec::Scannable& slice_table) {
  return tables::SliceTable::CreateCursor(
      slice_table,
      {dataframe::FilterSpec{tables::SliceTable::ColumnIndex::id, 0,
                             dataframe::Eq{}, std::nullopt}},
      {}, {tables::SliceTable::ColumnIndex::parent_id});
}

// static
void Ancestor::GetAncestorSliceIds(tables::SliceTable::ConstCursor& parent_cur,
                                   SliceId slice_id,
                                   std::vector<SliceId>* out) {
  size_t start_size = out->size();
  parent_cur.SetFilterValueUnchecked(0, slice_id.value);
  parent_cur.Execute();
  if (parent_cur.Eof()) {
    return;
  }
  auto maybe_parent = parent_cur.parent_id();
  while (maybe_parent) {
    out->push_back(*maybe_parent);
    parent_cur.SetFilterValueUnchecked(0, maybe_parent->value);
    parent_cur.Execute();
    PERFETTO_CHECK(!parent_cur.Eof());
    maybe_parent = parent_cur.parent_id();
  }
  std::reverse(out->begin() + static_cast<std::ptrdiff_t>(start_size),
               out->end());
}

namespace ancestor {

class AncestorPlugin : public Plugin<AncestorPlugin> {
 public:
  ~AncestorPlugin() override;

  void RegisterStaticTableFunctions(
      PerfettoSqlConnection* connection,
      std::vector<std::unique_ptr<StaticTableFunction>>& fns) override {
    StringPool* pool = trace_context_->storage->mutable_string_pool();
    fns.emplace_back(
        std::make_unique<Ancestor>(Ancestor::Type::kSlice, pool, connection));
    fns.emplace_back(std::make_unique<Ancestor>(
        Ancestor::Type::kStackProfileCallsite, pool, connection));
  }
};

AncestorPlugin::~AncestorPlugin() = default;

void RegisterPlugin() {
  static PluginRegistration reg(
      []() -> std::unique_ptr<PluginBase> {
        return std::make_unique<AncestorPlugin>();
      },
      AncestorPlugin::kPluginId, AncestorPlugin::kDepIds.data(),
      AncestorPlugin::kDepIds.size());
  base::ignore_result(reg);
}

}  // namespace ancestor
}  // namespace perfetto::trace_processor
