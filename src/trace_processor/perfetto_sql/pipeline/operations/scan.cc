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

#include "src/trace_processor/perfetto_sql/pipeline/operations/scan.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/variant.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/filter_value_cast.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/row_estimate.h"
#include "src/trace_processor/core/common/sort_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/adhoc_dataframe_builder.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/logical_plan.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/exec/chunk_table.h"
#include "src/trace_processor/core/exec/dataframe_scan.h"
#include "src/trace_processor/core/exec/filter.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/perfetto_sql/pipeline/catalog.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/pipeline_sql.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {
namespace ex = core::exec;

using core::StorageType;

namespace {

// The columns of `data` a scan lends sparse (see ColumnView::SparseColumn{}).
std::vector<uint32_t> SparseColumns(const Bindings::Dataframe& data) {
  std::vector<uint32_t> sparse;
  for (uint32_t i = 0; i < data.columns.size(); ++i) {
    const auto& n = data.columns[i]->null_storage.nullability();
    if (n.Is<core::SparseNull>() ||
        n.Is<core::SparseNullWithPopcountAlways>() ||
        n.Is<core::SparseNullWithPopcountUntilFinalization>()) {
      sparse.push_back(i);
    }
  }
  return sparse;
}

bool HoldsNoValues(const dataframe::Column& column, uint32_t rows) {
  if (rows == 0) {
    return true;
  }
  const core::BitVector* present = column.null_storage.MaybeGetNullBitVector();
  return present && !present->AnyBitSet();
}

// The type a pipeline reads a dataframe column as.
// Id is a storage type only for searching: a column read is Uint32.
PlanType ColumnType(const dataframe::Dataframe& dataframe, uint32_t i) {
  if (HoldsNoValues(dataframe.column(i), dataframe.row_count())) {
    return PlanType::Null();
  }
  StorageType type = dataframe.column_type(i);
  return PlanType(type.Is<core::Id>() ? StorageType{core::Uint32{}} : type);
}

PlanType ChunkColumnType(const core::exec::ChunkTable& table, uint32_t i) {
  const core::exec::ChunkTableColumnSpec& spec = table.columns()[i];
  if (spec.is_null_only) {
    return PlanType::Null();
  }
  if (spec.kind.Is<core::exec::ColumnView::VariantColumn>()) {
    return PlanType::Unknown();
  }
  return PlanType(spec.type);
}

bool SameType(const PlanType& a, const PlanType& b) {
  std::optional<StorageType> x = a.storage();
  std::optional<StorageType> y = b.storage();
  return a.is_null() == b.is_null() && x.has_value() == y.has_value() &&
         (!x || x->index() == y->index());
}

}  // namespace

constexpr OperationRegistration Scan::kRegistration{0, &MakeOperation<Scan>};

Bindings::Dataframe Scan::BindingFor(const dataframe::Dataframe& dataframe,
                                     const ScanDataframe& data) {
  Bindings::Dataframe bound;
  PERFETTO_NO_VECTORIZE_LOOP
  for (const ScanDataframeColumn& column : data.read) {
    bound.columns.push_back(dataframe.shared_column(column.index));
    bound.column_indices.push_back(column.index);
  }
  bound.row_count = dataframe.row_count();
  for (const dataframe::Index& index : dataframe.indexes()) {
    bound.indexes.push_back(index.Copy());
  }
  return bound;
}

PlanType Scan::ColumnTypeFor(const dataframe::Dataframe& dataframe,
                             uint32_t index) {
  return ColumnType(dataframe, index);
}

PlanType Scan::ColumnTypeFor(const core::exec::ChunkTable& table,
                             uint32_t index) {
  return ChunkColumnType(table, index);
}

PlanNodeId Scan::AddToPlan(LogicalPlan* plan,
                           const dataframe::Dataframe& dataframe,
                           std::string name,
                           const std::vector<uint32_t>& columns) {
  Scan scan;
  Scan::Dataframe source;
  source.name = std::move(name);
  for (uint32_t i : columns) {
    NameId column_name = plan->names().Intern(dataframe.column_names()[i]);
    scan.columns_.push_back(
        {column_name, plan->AddColumn(column_name, ColumnType(dataframe, i))});
    source.read.push_back({i, column_name});
  }
  scan.source_ = std::move(source);
  return plan->AddNode(std::move(scan));
}

void Scan::Bind(BoundPlan* bound,
                PlanNodeId node,
                const dataframe::Dataframe& dataframe) {
  const auto& scan = bound->plan.nodes()[node].Cast<Scan>();
  bound->bindings.dataframes[node] =
      BindingFor(dataframe, std::get<Scan::Dataframe>(scan.source_));
}

std::optional<uint32_t> Scan::Prune(std::vector<bool>* needed) {
  auto* dataframe = std::get_if<Scan::Dataframe>(&source_);
  auto* chunk_table = std::get_if<Scan::ChunkTable>(&source_);
  auto* arg = std::get_if<Scan::DataframeArg>(&source_);
  bool has_arg_read = arg && !arg->read.empty();
  uint32_t kept = 0;
  for (uint32_t i = 0; i < columns_.size(); ++i) {
    if ((*needed)[columns_[i].id]) {
      columns_[kept] = columns_[i];
      if (dataframe) {
        dataframe->read[kept] = dataframe->read[i];
      } else if (chunk_table) {
        chunk_table->read[kept] = chunk_table->read[i];
      } else if (has_arg_read) {
        arg->read[kept] = arg->read[i];
      }
      ++kept;
    }
  }
  // Always keep at least one column: a batch with no columns has no rows.
  if (kept == 0 && !columns_.empty()) {
    kept = 1;
  }
  columns_.resize(kept);
  if (dataframe) {
    dataframe->read.resize(kept);
  } else if (chunk_table) {
    chunk_table->read.resize(kept);
  } else if (has_arg_read) {
    arg->read.resize(kept);
  }
  return std::nullopt;
}

OutputProperties Scan::Derive(DeriveContext& c) const {
  OutputProperties out;
  for (const NamedColumn& column : columns_) {
    out.columns.push_back(c.ColumnOf(column.id));
  }
  const std::optional<Bindings::Dataframe>& data =
      c.bound().bindings.dataframes[c.self()];
  if (!data) {
    const std::shared_ptr<const core::exec::ChunkTable>& table =
        c.bound().bindings.chunk_tables[c.self()];
    if (table) {
      out.estimate = core::RowModel(static_cast<double>(table->row_count()));
    }
    return out;
  }
  for (uint32_t i = 0; data && i < columns_.size(); ++i) {
    const dataframe::Column& column = *data->columns[i];
    bool unique = column.duplicate_state.Is<core::NoDuplicates>();
    if (unique) {
      out.unique.push_back(columns_[i].id);
    }
    auto rows = static_cast<double>(data->row_count);
    out.stats.push_back(
        {columns_[i].id,
         unique ? rows : static_cast<double>(column.estimated_distinct),
         !search_ && column.storage.type().Is<core::Id>(),
         !search_ && column.storage.type().Is<core::Uint32>() &&
             column.null_storage.nullability().Is<core::NonNull>() &&
             column.sort_state.Is<core::SetIdSorted>()});
  }
  if (data) {
    out.estimate = core::RowModel(static_cast<double>(data->row_count));
  }
  if (search_ && search_->kind.Is<ScanSearch::EmptySearch>()) {
    if (out.estimate) {
      out.estimate->ApplyZeroRows();
    }
  } else if (search_) {
    const std::vector<PlannedParam>& values = c.params();
    for (uint32_t i = 0; i < search_->predicates.size(); ++i) {
      const WherePredicate& p = search_->predicates[i];
      out.EstimateCondition(p.column, p.op,
                            i < values.size()
                                ? base::Span<const Literal>(values[i].literals)
                                : base::Span<const Literal>());
    }
  }
  // An index is read in its own order, not the table's.
  if (search_ && search_->kind.Is<ScanSearch::IndexSearch>()) {
    return out;
  }
  // A dataframe is read in order, so a column it keeps sorted ascends.
  for (uint32_t i = 0; data && i < columns_.size(); ++i) {
    if (!data->columns[i]->sort_state.Is<core::Unsorted>()) {
      out.arrangements.push_back({{}, {{columns_[i].id, false}}});
    }
  }
  if (data) {
    out.reversible_scan = c.self();
  }
  return out;
}

void Scan::Lower(Lowering* c, const PlanNode& node) const {
  PERFETTO_DCHECK(!c->has_source());
  if (auto* chunk = std::get_if<Scan::ChunkTable>(&source_)) {
    std::shared_ptr<const core::exec::ChunkTable> table =
        c->QueryChunkTable(node);
    PERFETTO_CHECK(table);
    std::vector<uint32_t> indices;
    indices.reserve(chunk->read.size());
    for (const ScanDataframeColumn& col : chunk->read) {
      indices.push_back(col.index);
    }
    c->SetSource(
        c->New<ex::ChunkTableScan>(std::move(table), std::move(indices)));
    return;
  }
  // SQL is moved out into dataframe arguments, and every scan is bound to a
  // dataframe, before a plan is run.
  const Bindings::Dataframe& data = c->QueryDataframe(node);
  if (search_) {
    LowerSearch(c, node, data);
    return;
  }
  c->SetSource(c->New<ex::DataframeScan>(c->KeepColumns(data.columns),
                                         data.row_count,
                                         c->QueryScanDirection(node)));
  c->SetSparseColumns(SparseColumns(data));
}

void Scan::LowerSearch(Lowering* c,
                       const PlanNode& node,
                       const Bindings::Dataframe& data) const {
  if (search_->kind.Is<ScanSearch::EmptySearch>()) {
    c->SetSource(c->New<ex::EmptySource>());
    return;
  }
  const StringPool* pool = c->context().pool;
  // The column each searched condition is on, and its value for this run.
  core::FlexVector<const dataframe::Column*> kept =
      c->KeepColumns(data.columns);
  std::vector<const dataframe::Column*> columns;
  std::vector<uint32_t> values;
  for (uint32_t i = 0; i < search_->predicates.size(); ++i) {
    columns.push_back(kept[Position(search_->predicates[i].column)]);
    values.push_back(*c->TakeParam(node, i));
  }
  // The searches of sorted columns come first: all of them for SortedSearch.
  uint32_t sorted = search_->kind.Is<ScanSearch::IndexSearch>()
                        ? search_->sorted
                        : static_cast<uint32_t>(columns.size());
  core::FlexVector<ex::SortedScan::Search> searches;
  for (uint32_t i = 0; i < sorted; ++i) {
    ex::SortedScan::Search search;
    search.column = columns[i];
    search.op = search_->predicates[i].op;
    std::optional<dataframe::logical::FilterStrategy> strategy =
        dataframe::SortedFilterStrategy(*columns[i], search.op);
    PERFETTO_CHECK(strategy);
    if (std::holds_alternative<dataframe::logical::SetIdSortedSearch>(
            *strategy)) {
      search.kind = ex::SortedScan::Search::SetIdEq{};
    } else if (std::holds_alternative<dataframe::logical::SmallValueLookup>(
                   *strategy)) {
      search.kind = ex::SortedScan::Search::SmallValueEq{};
    } else {
      PERFETTO_DCHECK(
          std::holds_alternative<dataframe::logical::BinarySearch>(*strategy));
      search.kind = ex::SortedScan::Search::BinarySearch{};
    }
    search.param = values[i];
    searches.push_back(std::move(search));
  }
  if (search_->kind.Is<ScanSearch::IndexSearch>()) {
    // Rows are read in index order, so the table's order is lost.
    PERFETTO_DCHECK(c->QueryScanDirection(node).Is<ex::Forwards>());
    core::FlexVector<ex::IndexScan::Equality> equalities;
    for (uint32_t i = sorted; i < columns.size(); ++i) {
      equalities.push_back({columns[i], values[i]});
    }
    const dataframe::Index& index = data.indexes[search_->index];
    c->Keep(index.permutation_vector());
    c->SetSource(c->New<ex::IndexScan>(std::move(kept), index,
                                       std::move(equalities),
                                       std::move(searches), pool));
    // It copies the rows it reads, so lends no sparse column.
    return;
  }
  c->SetSource(c->New<ex::SortedScan>(std::move(kept), data.row_count,
                                      std::move(searches), pool,
                                      c->QueryScanDirection(node)));
  c->SetSparseColumns(SparseColumns(data));
}

uint32_t Scan::Position(ColumnId column) const {
  auto it = std::find_if(
      columns_.begin(), columns_.end(),
      [&](const NamedColumn& named) { return named.id == column; });
  PERFETTO_CHECK(it != columns_.end());
  return static_cast<uint32_t>(it - columns_.begin());
}

std::optional<Scan::SearchPlan> Scan::PlanSearch(
    base::Span<const Condition> conditions,
    const Bindings::Dataframe& data) const {
  if (conditions.empty()) {
    return std::nullopt;
  }
  SearchPlan plan;
  // A condition no row can match leaves nothing to read.
  for (const Condition& condition : conditions) {
    if (condition.value &&
        condition.value->validity ==
            core::filter::CastFilterValueResult::kNoneMatch) {
      plan.kind = ScanSearch::EmptySearch{};
      for (uint32_t i = 0; i < conditions.size(); ++i) {
        plan.answered.push_back(i);
      }
      return plan;
    }
  }

  // Each sorted column narrows the rows to a range, which stays in order. As
  // in the dataframe's planner, an equality on a column with no duplicates
  // leaves at most one row, which no index is worth searching for.
  std::vector<uint8_t> unsearchable(conditions.size(), false);
  core::RowModel rows(data.row_count);
  for (uint32_t i = 0; i < conditions.size(); ++i) {
    const dataframe::Column& column =
        *data.columns[Position(conditions[i].column)];
    if (!dataframe::SortedFilterStrategy(column, conditions[i].op)) {
      continue;
    }
    plan.answered.push_back(i);
    unsearchable[i] = true;
    if (conditions[i].op.Is<core::Eq>()) {
      rows.ApplyEqualityFilter(column.duplicate_state,
                               column.estimated_distinct);
    }
  }
  auto sorted = static_cast<uint32_t>(plan.answered.size());

  // An index then finds equalities on its leading columns, in index order
  // rather than the dataframe's.
  if (!data.indexes.empty()) {
    std::vector<dataframe::FilterSpec> specs;
    for (uint32_t i = 0; i < conditions.size(); ++i) {
      uint32_t position = Position(conditions[i].column);
      specs.push_back({data.column_indices[position], i, conditions[i].op, {}});
      bool id = data.columns[position]->storage.type().Is<core::Id>();
      unsearchable[i] |= !conditions[i].op.Is<core::Eq>() || id;
    }
    if (std::optional<dataframe::BestIndex> best =
            dataframe::GetBestIndexForFilterSpecs(rows.rows().max, specs,
                                                  unsearchable, data.indexes)) {
      plan.kind = ScanSearch::IndexSearch{};
      plan.index = best->best_index_idx;
      plan.sorted = sorted;
      plan.answered.insert(plan.answered.end(), best->best_index_specs.begin(),
                           best->best_index_specs.end());
      return plan;
    }
  }
  if (sorted == 0) {
    return std::nullopt;
  }
  plan.kind = ScanSearch::SortedSearch{};
  return plan;
}

const OperationRegistration& Scan::registration() const {
  return kRegistration;
}

base::Status Scan::ResolveDataframes(const LogicalPlan& plan,
                                     PlanNodeId self,
                                     const Catalog* catalog,
                                     Bindings* bindings) const {
  if (auto* chunk = std::get_if<Scan::ChunkTable>(&source_)) {
    if (!catalog) {
      return base::ErrStatus(
          "Pipeline: cannot resolve table '%s' without a catalog",
          chunk->name.c_str());
    }
    std::shared_ptr<const core::exec::ChunkTable> table =
        catalog->FindChunkTable(chunk->name);
    if (!table) {
      return base::ErrStatus("Pipeline: table '%.*s' no longer exists",
                             static_cast<int>(chunk->name.size()),
                             chunk->name.data());
    }
    base::Span<const core::exec::ChunkTableColumnSpec> cols = table->columns();
    for (uint32_t i = 0; i < chunk->read.size(); ++i) {
      uint32_t index = chunk->read[i].index;
      if (index >= cols.size() ||
          cols[index].name != plan.names().text(chunk->read[i].name) ||
          !SameType(ChunkColumnType(*table, index),
                    plan.columns()[columns_[i].id].type)) {
        return base::ErrStatus(
            "Pipeline: table '%.*s' has changed since the pipeline was "
            "compiled",
            static_cast<int>(chunk->name.size()), chunk->name.data());
      }
    }
    bindings->chunk_tables[self] = std::move(table);
    return base::OkStatus();
  }
  auto* data = std::get_if<Scan::Dataframe>(&source_);
  if (!data) {
    return base::OkStatus();
  }
  if (!catalog) {
    return base::ErrStatus(
        "Pipeline: cannot resolve table '%s' without a catalog",
        data->name.c_str());
  }
  const dataframe::Dataframe* dataframe = catalog->FindDataframe(data->name);
  if (!dataframe) {
    return base::ErrStatus("Pipeline: table '%.*s' no longer exists",
                           static_cast<int>(data->name.size()),
                           data->name.data());
  }
  // A compiled plan is kept, and run again after the table may have been
  // replaced: it must still have each column read, as it was.
  const std::vector<std::string>& names = dataframe->column_names();
  for (uint32_t i = 0; i < data->read.size(); ++i) {
    uint32_t index = data->read[i].index;
    if (index >= names.size() ||
        names[index] != plan.names().text(data->read[i].name) ||
        !SameType(ColumnType(*dataframe, index),
                  plan.columns()[columns_[i].id].type)) {
      return base::ErrStatus(
          "Pipeline: table '%.*s' has changed since the pipeline was compiled",
          static_cast<int>(data->name.size()), data->name.data());
    }
  }
  bindings->dataframes[self] = BindingFor(*dataframe, *data);
  return base::OkStatus();
}

base::Status Scan::BindDataframeArgs(
    const LogicalPlan& plan,
    PlanNodeId self,
    base::Span<const dataframe::Dataframe* const> args,
    StringPool* pool,
    Bindings* bindings) const {
  const auto& scan = *this;
  const auto* arg = std::get_if<Scan::DataframeArg>(&scan.source_);
  if (!arg) {
    return base::OkStatus();
  }
  if (arg->index >= args.size()) {
    return base::ErrStatus("Pipeline: no dataframe argument %u", arg->index);
  }
  // A relation with no rows is passed as null: read it as empty columns.
  std::optional<dataframe::Dataframe> empty;
  const dataframe::Dataframe* dataframe = args[arg->index];
  bool synthesized_empty = dataframe == nullptr;
  bool by_index = !synthesized_empty && !arg->read.empty();
  if (synthesized_empty) {
    std::vector<std::string> names;
    for (const NamedColumn& column : scan.columns_) {
      names.push_back(plan.names().text(column.name));
    }
    dataframe::AdhocDataframeBuilder::Options options;
    options.emit_auto_id = false;
    ASSIGN_OR_RETURN(
        empty, dataframe::AdhocDataframeBuilder(std::move(names), pool, options)
                   .Build());
    dataframe = &*empty;
  }
  if (by_index && arg->read.size() != scan.columns_.size()) {
    return base::ErrStatus(
        "Pipeline: invalid column mapping for dataframe argument %u",
        arg->index);
  }
  Bindings::Dataframe data;
  data.columns.reserve(scan.columns_.size());
  data.column_indices.reserve(scan.columns_.size());
  for (uint32_t pos = 0; pos < scan.columns_.size(); ++pos) {
    const NamedColumn& column = scan.columns_[pos];
    uint32_t df_col = 0;
    if (synthesized_empty) {
      df_col = pos;
    } else if (by_index) {
      df_col = arg->read[pos];
      if (df_col >= dataframe->column_count()) {
        return base::ErrStatus(
            "Pipeline: dataframe argument %u column index %u out of range",
            arg->index, df_col);
      }
    } else {
      const std::string& name = plan.names().text(column.name);
      std::optional<uint32_t> i = FindNonHiddenColumn(*dataframe, name);
      if (!i) {
        return base::ErrStatus(
            "Pipeline: dataframe argument %u has no column '%s'", arg->index,
            name.c_str());
      }
      df_col = *i;
    }
    // The dataframe may have been built or mutated after the plan was written,
    // so it decides what each column holds.
    bindings->types[column.id] = ColumnType(*dataframe, df_col);
    data.columns.push_back(dataframe->shared_column(df_col));
    data.column_indices.push_back(df_col);
  }
  data.row_count = dataframe->row_count();
  for (const dataframe::Index& index : dataframe->indexes()) {
    data.indexes.push_back(index.Copy());
  }
  bindings->dataframes[self] = std::move(data);

  return base::OkStatus();
}

void Scan::MoveSqlSourcesToDataframeArgs(const NameTable& table,
                                         uint32_t first,
                                         std::vector<std::string>* sql_args) {
  auto& args = *sql_args;
  auto& scan = *this;
  if (!std::holds_alternative<std::string>(scan.source_)) {
    return;
  }
  std::vector<std::string> names;
  std::vector<std::string> references;
  for (const NamedColumn& column : scan.columns_) {
    names.push_back(table.text(column.name));
    references.push_back(QuoteIdentifier(table.text(column.name)));
  }
  const std::string& from = base::unchecked_get<std::string>(scan.source_);
  args.push_back("SELECT " + std::string(kDataframeAggFunction) + "(" +
                 QuoteString(base::Join(names, ",")) + ", " +
                 base::Join(references, ", ") + ") FROM " + from);
  scan.source_ =
      Scan::DataframeArg{first + static_cast<uint32_t>(args.size() - 1), {}};
}

void Scan::ArgColumns(const NameTable& table,
                      std::vector<std::vector<std::string>>* columns) const {
  const auto* arg = std::get_if<DataframeArg>(&source_);
  if (!arg) {
    return;
  }
  if (columns->size() <= arg->index) {
    columns->resize(arg->index + 1);
  }
  for (const NamedColumn& column : columns_) {
    (*columns)[arg->index].push_back(table.text(column.name));
  }
}

void Scan::Serialize(PlanCodec& c) {
  // Only a bound plan, which is never written, has a search.
  PERFETTO_DCHECK(!search_);
  auto kind = static_cast<uint32_t>(source_.index());
  c.Pod(&kind);
  if (c.reading()) {
    if (kind == base::variant_index<Source, Dataframe>()) {
      source_ = Dataframe();
    } else if (kind == base::variant_index<Source, std::string>()) {
      source_ = std::string();
    } else if (kind == base::variant_index<Source, DataframeArg>()) {
      source_ = DataframeArg();
    } else {
      source_ = ChunkTable();
    }
  }
  c.Vec(&columns_);
  if (auto* sql = std::get_if<std::string>(&source_)) {
    c.Str(sql);
    return;
  }
  if (auto* arg = std::get_if<DataframeArg>(&source_)) {
    c.Pod(&arg->index);
    c.Vec(&arg->read);
    return;
  }
  if (auto* chunk = std::get_if<ChunkTable>(&source_)) {
    c.Str(&chunk->name);
    c.Vec(&chunk->read);
    return;
  }
  auto& data = std::get<Dataframe>(source_);
  c.Str(&data.name);
  c.Vec(&data.read);
}

}  // namespace perfetto::trace_processor::pipeline
