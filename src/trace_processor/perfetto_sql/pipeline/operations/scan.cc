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
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/adhoc_dataframe_builder.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/exec/dataframe_scan.h"
#include "src/trace_processor/core/exec/filter.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/perfetto_sql/pipeline/catalog.h"
#include "src/trace_processor/perfetto_sql/pipeline/cost.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/pipeline_sql.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_key.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {
namespace ex = core::exec;

using core::StorageType;

namespace {

// The columns of `data` a scan lends sparse (see ColumnView::SparseColumn{}).
std::vector<uint32_t> SparseColumns(const Bindings::Dataframe& data) {
  std::vector<uint32_t> sparse;
  for (uint32_t i = 0; i < data.columns.size(); ++i) {
    if (core::IsSparse(data.columns[i]->null_storage.nullability())) {
      sparse.push_back(i);
    }
  }
  return sparse;
}

// Returns the sorted search kind if `op` can narrow `column` by its sort order.
std::optional<ex::SortedScan::Search::Kind> SortedSearchKind(
    const dataframe::Column& column,
    core::Op op) {
  auto non_null_op = op.TryDowncast<core::NonNullOp>();
  if (!non_null_op || !non_null_op->TryDowncast<core::RangeOp>()) {
    return std::nullopt;
  }
  if (!column.null_storage.nullability().Is<core::NonNull>() ||
      column.sort_state.Is<core::Unsorted>()) {
    return std::nullopt;
  }
  if (column.storage.type().Is<core::Uint32>() &&
      column.sort_state.Is<core::SetIdSorted>() &&
      non_null_op->Is<core::Eq>()) {
    return ex::SortedScan::Search::SetIdEq{};
  }
  if (column.specialized_storage
          .Is<dataframe::SpecializedStorage::SmallValueEq>() &&
      non_null_op->Is<core::Eq>()) {
    return ex::SortedScan::Search::SmallValueEq{};
  }
  return ex::SortedScan::Search::BinarySearch{};
}

// The cost of searching `rows` rows for `op` on `column`: by its sort order if
// `sorted`, else by an index.
double SearchCost(const dataframe::Column& column,
                  core::Op op,
                  bool sorted,
                  double rows) {
  if (!sorted) {
    return cost::kFixed + cost::Log(rows, cost::kBinarySearchLogFactor);
  }
  std::optional<ex::SortedScan::Search::Kind> kind =
      SortedSearchKind(column, op);
  if (kind && kind->Is<ex::SortedScan::Search::SetIdEq>()) {
    return cost::kFixed + cost::kIdOrSetIdLookup;
  }
  if (kind && kind->Is<ex::SortedScan::Search::SmallValueEq>()) {
    return cost::kFixed + cost::kSmallValueLookup;
  }
  if (column.storage.type().Is<core::Id>()) {
    return cost::kFixed + cost::kIdOrSetIdLookup;
  }
  return cost::kFixed + cost::Log(rows, cost::kBinarySearchLogFactor);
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

// The stamp of a table's name and of the index, name and type of each column
// a scan reads, by which a read plan tells whether the table has changed. In
// the host's byte order, as only the process which wrote it checks it.
class TableStamp {
 public:
  PERFETTO_NO_INLINE explicit TableStamp(std::string_view table) {
    AddString(table);
  }

  PERFETTO_NO_INLINE void AddColumn(uint32_t index,
                                    std::string_view name,
                                    const PlanType& type) {
    data_.append(reinterpret_cast<const char*>(&index), sizeof(index));
    AddString(name);
    PERFETTO_DCHECK(type.is_null() || type.storage());
    data_.push_back(
        type.is_null() ? '\0' : static_cast<char>(type.storage()->index() + 1));
  }

  uint64_t Stamp(const PlanKey& key) const {
    return key.Stamp(PlanKey::Use(PlanKey::TableStamp{}), data_);
  }

 private:
  void AddString(std::string_view text) {
    auto size = static_cast<uint32_t>(text.size());
    data_.append(reinterpret_cast<const char*>(&size), sizeof(size));
    data_.append(text);
  }

  std::string data_;
};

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
  auto* arg = std::get_if<Scan::DataframeArg>(&source_);
  bool has_arg_read = arg && !arg->read.empty();
  uint32_t kept = 0;
  for (uint32_t i = 0; i < columns_.size(); ++i) {
    if ((*needed)[columns_[i].id]) {
      columns_[kept] = columns_[i];
      if (dataframe) {
        dataframe->read[kept] = dataframe->read[i];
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
         column.null_storage.nullability().Is<core::NonNull>()});
  }
  if (data) {
    out.estimate = core::RowModel(static_cast<double>(data->row_count));
  }
  out.cost = cost::kFixed;
  if (search_ && search_->kind.Is<ScanSearch::EmptySearch>()) {
    if (out.estimate) {
      out.estimate->ApplyZeroRows();
    }
  } else if (search_) {
    const std::vector<PlannedParam>& values = c.params();
    auto size = static_cast<uint32_t>(search_->predicates.size());
    uint32_t sorted =
        search_->kind.Is<ScanSearch::IndexSearch>() ? search_->sorted : size;
    for (uint32_t i = 0; i < size; ++i) {
      const WherePredicate& p = search_->predicates[i];
      if (data && out.estimate) {
        out.cost += SearchCost(*data->columns[Position(p.column)], p.op,
                               i < sorted, out.estimate->estimated());
      }
      out.EstimateCondition(p.column, p.op,
                            i < values.size()
                                ? base::Span<const Literal>(values[i].literals)
                                : base::Span<const Literal>());
    }
  }
  // An index is read in its own order, not the table's, and its rows are
  // copied.
  if (search_ && search_->kind.Is<ScanSearch::IndexSearch>()) {
    out.cost += cost::Linear(out.estimate ? out.estimate->estimated() : 0,
                             cost::kOutputPerRow);
    out.rows_listed = true;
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
    std::optional<ex::SortedScan::Search::Kind> kind =
        SortedSearchKind(*columns[i], search.op);
    PERFETTO_CHECK(kind);
    search.kind = *kind;
    search.param = values[i];
    searches.push_back(std::move(search));
  }
  if (search_->kind.Is<ScanSearch::IndexSearch>()) {
    // Rows are read in index order, so the table's order is lost.
    PERFETTO_DCHECK(c->QueryScanDirection(node).Is<ex::Forwards>());
    core::FlexVector<ex::IndexScan::Equality> equalities;
    for (uint32_t i = sorted; i < columns.size(); ++i) {
      equalities.push_back(
          {columns[i], values[i], search_->predicates[i].op.Is<core::In>()});
    }
    const dataframe::Index& index = data.indexes[search_->index];
    c->Keep(index.permutation_vector());
    c->SetSource(c->New<ex::IndexScan>(std::move(kept), index,
                                       std::move(equalities),
                                       std::move(searches), pool));
    c->SetSparseColumns(SparseColumns(data));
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
    if (!SortedSearchKind(column, conditions[i].op)) {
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
  if (!data.indexes.empty() && rows.rows().max > 1) {
    uint32_t best_index = std::numeric_limits<uint32_t>::max();
    std::vector<uint32_t> best_specs;
    for (uint32_t idx = 0; idx < data.indexes.size(); ++idx) {
      std::vector<uint32_t> matched;
      for (uint32_t col : data.indexes[idx].columns()) {
        bool found = false;
        for (uint32_t i = 0; i < conditions.size(); ++i) {
          if (unsearchable[i]) {
            continue;
          }
          uint32_t pos = Position(conditions[i].column);
          if (data.column_indices[pos] != col ||
              data.columns[pos]->storage.type().Is<core::Id>()) {
            continue;
          }
          // An IN is only taken on the leading column and stops matching
          // further index columns because its output is non-contiguous.
          bool usable = conditions[i].op.Is<core::Eq>() ||
                        (conditions[i].op.Is<core::In>() && matched.empty());
          if (usable) {
            matched.push_back(i);
            found = true;
            break;
          }
        }
        if (!found || conditions[matched.back()].op.Is<core::In>()) {
          break;
        }
      }
      if (matched.size() > best_specs.size()) {
        best_index = idx;
        best_specs = std::move(matched);
      }
    }
    if (best_index != std::numeric_limits<uint32_t>::max()) {
      plan.kind = ScanSearch::IndexSearch{};
      plan.index = best_index;
      plan.sorted = sorted;
      plan.answered.insert(plan.answered.end(), best_specs.begin(),
                           best_specs.end());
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

base::Status Scan::ResolveDataframes(const LogicalPlan&,
                                     PlanNodeId self,
                                     const Catalog* catalog,
                                     const PlanKey* key,
                                     Bindings* bindings) const {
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
  // A plan written into SQL may be read after the table changed.
  if (key) {
    const std::vector<std::string>& names = dataframe->column_names();
    TableStamp stamp(data->name);
    bool in_range = true;
    PERFETTO_NO_VECTORIZE_LOOP
    for (const ScanDataframeColumn& column : data->read) {
      uint32_t i = column.index;
      in_range = in_range && i < names.size();
      if (in_range) {
        stamp.AddColumn(i, names[i], ColumnType(*dataframe, i));
      }
    }
    if (!in_range || stamp.Stamp(*key) != data->stamp) {
      return base::ErrStatus(
          "Pipeline: table '%.*s' has changed since the pipeline was written",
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
  scan.source_ = Scan::DataframeArg{static_cast<uint32_t>(args.size() - 1), {}};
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
    } else {
      source_ = DataframeArg();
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
  auto& data = std::get<Dataframe>(source_);
  c.Str(&data.name);
  c.Vec(&data.read);
  uint64_t stamp = data.stamp;
  if (!c.reading()) {
    if (c.has_key()) {
      TableStamp table_stamp(data.name);
      PERFETTO_NO_VECTORIZE_LOOP
      for (uint32_t i = 0; i < columns_.size(); ++i) {
        table_stamp.AddColumn(data.read[i].index,
                              c.plan().names().text(data.read[i].name),
                              c.plan().columns()[columns_[i].id].type);
      }
      stamp = table_stamp.Stamp(c.key());
    } else {
      stamp = 0;
    }
  }
  c.Pod(&stamp);
  if (c.reading()) {
    data.stamp = stamp;
  }
}

}  // namespace perfetto::trace_processor::pipeline
