/*
 * Copyright (C) 2021 The Android Open Source Project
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

#include "src/trace_processor/plugins/descendant/descendant.h"

#include <cinttypes>
#include <cstdint>
#include <limits>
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
#include "src/trace_processor/plugins/ancestor/ancestor.h"
#include "src/trace_processor/plugins/ancestor/tables_py.h"
#include "src/trace_processor/plugins/descendant/descendant_impl.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/slice_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace perfetto::trace_processor {
namespace {

std::vector<dataframe::FilterSpec> MakeRangeFilters() {
  return {
      dataframe::FilterSpec{tables::SliceTable::ColumnIndex::ts, 0,
                            dataframe::Ge{}, std::nullopt},
      dataframe::FilterSpec{tables::SliceTable::ColumnIndex::track_id, 1,
                            dataframe::Eq{}, std::nullopt},
      dataframe::FilterSpec{tables::SliceTable::ColumnIndex::depth, 2,
                            dataframe::Gt{}, std::nullopt},
      dataframe::FilterSpec{tables::SliceTable::ColumnIndex::ts, 3,
                            dataframe::Le{}, std::nullopt},
  };
}

// Walks the parent chain of |candidate_parent| to check whether |ancestor_id|
// is an ancestor. Stops early when depth drops to |ancestor_depth| or below.
bool IsAncestor(tables::SliceTable::ConstCursor& by_id,
                std::optional<SliceId> candidate_parent,
                SliceId ancestor_id,
                uint32_t ancestor_depth) {
  for (auto id = candidate_parent; id;) {
    if (*id == ancestor_id) {
      return true;
    }
    by_id.SetFilterValueUnchecked(0, id->value);
    by_id.Execute();
    if (by_id.Eof() || by_id.depth() <= ancestor_depth) {
      return false;
    }
    id = by_id.parent_id();
  }
  return false;
}

tables::SliceTable::ConstCursor MakeByIdCursor(
    const core::exec::Scannable& slice_table) {
  return tables::SliceTable::CreateCursor(
      slice_table,
      {dataframe::FilterSpec{tables::SliceTable::ColumnIndex::id, 0,
                             dataframe::Eq{}, std::nullopt}},
      {},
      {tables::SliceTable::ColumnIndex::ts,
       tables::SliceTable::ColumnIndex::dur,
       tables::SliceTable::ColumnIndex::track_id,
       tables::SliceTable::ColumnIndex::depth,
       tables::SliceTable::ColumnIndex::parent_id});
}

}  // namespace

Descendant::SliceCursors::SliceCursors(const core::exec::Scannable& slice_table)
    : by_id(MakeByIdCursor(slice_table)),
      range(tables::SliceTable::CreateCursor(
          slice_table,
          MakeRangeFilters(),
          {},
          {tables::SliceTable::ColumnIndex::id,
           tables::SliceTable::ColumnIndex::ts,
           tables::SliceTable::ColumnIndex::parent_id})) {}

Descendant::Cursor::Cursor(Type type,
                           StringPool* pool,
                           const core::exec::Scannable& slice_table)
    : type_(type),
      table_(pool),
      by_id_(MakeByIdCursor(slice_table)),
      range_(
          tables::SliceTable::CreateCursor(slice_table, MakeRangeFilters())) {
  PERFETTO_DCHECK(slice_table.string_pool() == pool);
}

bool Descendant::Cursor::Run(const std::vector<SqlValue>& arguments) {
  PERFETTO_DCHECK(arguments.size() == 1);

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

  by_id_.SetFilterValueUnchecked(0, start_val);
  by_id_.Execute();
  if (by_id_.Eof()) {
    return OnFailure(base::ErrStatus("no row with id %" PRId64, start_val));
  }

  SliceId start_id(static_cast<uint32_t>(start_val));
  int64_t start_ts = by_id_.ts();
  int64_t start_dur = by_id_.dur();
  uint32_t start_track = by_id_.track_id().value;
  uint32_t start_depth = by_id_.depth();
  int64_t ts_end = start_dur >= 0 ? start_ts + start_dur
                                  : std::numeric_limits<int64_t>::max();

  range_.SetFilterValueUnchecked(0, start_ts);
  range_.SetFilterValueUnchecked(1, start_track);
  range_.SetFilterValueUnchecked(2, start_depth);
  range_.SetFilterValueUnchecked(3, ts_end);

  for (range_.Execute(); !range_.Eof(); range_.Next()) {
    int64_t ts = range_.ts();
    if ((ts == start_ts || ts == ts_end) &&
        !IsAncestor(by_id_, range_.parent_id(), start_id, start_depth)) {
      continue;
    }
    table_.Insert(tables::SliceSubsetTable::Row{
        range_.id(),
        ts,
        range_.dur(),
        range_.track_id(),
        range_.category(),
        range_.name(),
        range_.depth(),
        range_.parent_id(),
        range_.arg_set_id(),
        range_.thread_ts(),
        range_.thread_dur(),
        range_.thread_instruction_count(),
        range_.thread_instruction_delta(),
    });
  }
  return OnSuccess(&table_.dataframe());
}

Descendant::Descendant(Type type,
                       StringPool* pool,
                       const PerfettoSqlConnection* conn)
    : type_(type), pool_(pool), conn_(conn) {}

std::unique_ptr<StaticTableFunction::Cursor> Descendant::MakeCursor() {
  return std::make_unique<Cursor>(
      type_, pool_, conn_->GetScannable(tables::SliceTable::Name()));
}

dataframe::DataframeSpec Descendant::CreateSpec() {
  return tables::SliceSubsetTable::kSpec.ToUntypedDataframeSpec();
}

std::string Descendant::TableName() {
  switch (type_) {
    case Type::kSlice:
      return "descendant_slice";
  }
  PERFETTO_FATAL("For GCC");
}

uint32_t Descendant::GetArgumentCount() const {
  return 1;
}

// static
void Descendant::GetDescendantSliceIds(SliceCursors& cursors,
                                       SliceId slice_id,
                                       std::vector<SliceId>* out) {
  cursors.by_id.SetFilterValueUnchecked(0, slice_id.value);
  cursors.by_id.Execute();
  if (cursors.by_id.Eof()) {
    return;
  }

  int64_t start_ts = cursors.by_id.ts();
  int64_t start_dur = cursors.by_id.dur();
  uint32_t start_track = cursors.by_id.track_id().value;
  uint32_t start_depth = cursors.by_id.depth();
  int64_t ts_end = start_dur >= 0 ? start_ts + start_dur
                                  : std::numeric_limits<int64_t>::max();

  cursors.range.SetFilterValueUnchecked(0, start_ts);
  cursors.range.SetFilterValueUnchecked(1, start_track);
  cursors.range.SetFilterValueUnchecked(2, start_depth);
  cursors.range.SetFilterValueUnchecked(3, ts_end);

  for (cursors.range.Execute(); !cursors.range.Eof(); cursors.range.Next()) {
    int64_t ts = cursors.range.ts();
    if ((ts == start_ts || ts == ts_end) &&
        !IsAncestor(cursors.by_id, cursors.range.parent_id(), slice_id,
                    start_depth)) {
      continue;
    }
    out->push_back(cursors.range.id());
  }
}

namespace descendant {

class DescendantPlugin
    : public Plugin<DescendantPlugin, ancestor::AncestorPlugin> {
 public:
  ~DescendantPlugin() override;

  void RegisterStaticTableFunctions(
      PerfettoSqlConnection* connection,
      std::vector<std::unique_ptr<StaticTableFunction>>& fns) override {
    fns.emplace_back(std::make_unique<Descendant>(
        Descendant::Type::kSlice,
        trace_context_->storage->mutable_string_pool(), connection));
  }
};

DescendantPlugin::~DescendantPlugin() = default;

void RegisterPlugin() {
  static PluginRegistration reg(
      []() -> std::unique_ptr<PluginBase> {
        return std::make_unique<DescendantPlugin>();
      },
      DescendantPlugin::kPluginId, DescendantPlugin::kDepIds.data(),
      DescendantPlugin::kDepIds.size());
  base::ignore_result(reg);
}

}  // namespace descendant
}  // namespace perfetto::trace_processor
