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
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/variant.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/row_estimate.h"
#include "src/trace_processor/core/common/sort_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/scannable.h"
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

double SearchStepCost(ex::SearchStepKind kind, double rows) {
  switch (kind) {
    case ex::SearchStepKind::kDirect:
      return cost::kFixed + cost::kIdOrSetIdLookup;
    case ex::SearchStepKind::kBinarySearch:
      return cost::kFixed + cost::Log(rows, cost::kBinarySearchLogFactor);
    case ex::SearchStepKind::kZoneMap:
      return cost::kFixed;
  }
  PERFETTO_FATAL("Unreachable");
}

// The type a pipeline reads a table column as.
// Id is a storage type only for searching: a column read is Uint32.
PlanType ColumnType(const ex::ScannableColumn& col) {
  if (col.all_null) {
    return PlanType::Null();
  }
  return PlanType(col.type.Is<core::Id>() ? StorageType{core::Uint32{}}
                                          : col.type);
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

Bindings::Table Scan::BindingFor(const ex::Scannable& table,
                                 const ScanDataframe& data) {
  Bindings::Table bound;
  bound.table = &table;
  bound.column_indices.reserve(data.read.size());
  PERFETTO_NO_VECTORIZE_LOOP
  for (const ScanDataframeColumn& column : data.read) {
    bound.column_indices.push_back(column.index);
  }
  return bound;
}

PlanType Scan::ColumnTypeFor(const ex::Scannable& table, uint32_t index) {
  return ColumnType(table.column_info(index));
}

PlanNodeId Scan::AddToPlan(LogicalPlan* plan,
                           const ex::Scannable& table,
                           std::string name,
                           const std::vector<uint32_t>& columns) {
  Scan scan;
  Scan::Dataframe source;
  source.name = std::move(name);
  for (uint32_t i : columns) {
    NameId column_name = plan->names().Intern(table.column_name(i));
    scan.columns_.push_back(
        {column_name, plan->AddColumn(column_name, ColumnTypeFor(table, i))});
    source.read.push_back({i, column_name});
  }
  scan.source_ = std::move(source);
  return plan->AddNode(std::move(scan));
}

void Scan::Bind(BoundPlan* bound, PlanNodeId node, const ex::Scannable& table) {
  const auto& scan = bound->plan.nodes()[node].Cast<Scan>();
  bound->bindings.tables[node] =
      BindingFor(table, std::get<Scan::Dataframe>(scan.source_));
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
  const std::optional<Bindings::Table>& binding =
      c.bound().bindings.tables[c.self()];
  const ex::Scannable* table = binding ? binding->table : nullptr;
  for (uint32_t i = 0; table && i < columns_.size(); ++i) {
    ex::ScannableColumn column = table->column_info(binding->column_indices[i]);
    bool unique = column.duplicate_state.Is<core::NoDuplicates>();
    if (unique) {
      out.unique.push_back(columns_[i].id);
    }
    auto rows = static_cast<double>(table->row_count());
    out.stats.push_back(
        {columns_[i].id,
         unique ? rows : static_cast<double>(column.estimated_distinct),
         !search_ && column.type.Is<core::Id>(),
         column.nullability.Is<core::NonNull>()});
  }
  if (binding) {
    out.estimate =
        core::RowModel(static_cast<double>(table ? table->row_count() : 0));
  }
  out.cost = cost::kFixed;
  if (search_ && search_->empty) {
    if (out.estimate) {
      out.estimate->ApplyZeroRows();
    }
  } else if (search_) {
    const std::vector<PlannedParam>& values = c.params();
    for (uint32_t i = 0; i < search_->predicates.size(); ++i) {
      const ex::SearchPlan::Step& step = search_->plan.steps[i];
      const WherePredicate& p = search_->predicates[i];
      if (table && out.estimate) {
        out.cost += SearchStepCost(step.kind, out.estimate->estimated());
      }
      // Pruning-only predicates remain in Where above the scan, which applies
      // their selectivity estimate once.
      if (!step.pruning_only) {
        out.EstimateCondition(
            p.column, p.op,
            i < values.size() ? base::Span<const Literal>(values[i].literals)
                              : base::Span<const Literal>());
      }
    }
  }
  if (search_ && !search_->plan.preserves_order) {
    out.cost += cost::Linear(out.estimate ? out.estimate->estimated() : 0,
                             cost::kOutputPerRow);
    out.rows_listed = true;
    return out;
  }
  for (uint32_t i = 0; table && i < columns_.size(); ++i) {
    ex::ScannableColumn column = table->column_info(binding->column_indices[i]);
    if (!column.sort_state.Is<core::Unsorted>()) {
      out.arrangements.push_back({{}, {{columns_[i].id, false}}});
    }
  }
  if (table) {
    out.reversible_scan = c.self();
  }
  return out;
}

void Scan::Lower(Lowering* c, const PlanNode& node) const {
  PERFETTO_DCHECK(!c->has_source());
  const Bindings::Table& binding = c->QueryTable(node);
  if (!binding.table || (search_ && search_->empty)) {
    c->SetSource(c->New<ex::EmptySource>());
    return;
  }
  core::FlexVector<ex::BoundSearchCondition> bound_conditions;
  if (search_) {
    bound_conditions.reserve(search_->predicates.size());
    for (uint32_t i = 0; i < search_->predicates.size(); ++i) {
      const WherePredicate& p = search_->predicates[i];
      uint32_t table_col = binding.column_indices[Position(p.column)];
      bound_conditions.push_back(ex::BoundSearchCondition{
          table_col,
          p.op,
          *c->TakeParam(node, i),
          search_->plan.steps[i].pruning_only,
      });
    }
  }
  c->SetSource(binding.table->MakeSource(
      c->arena(), ex::ScanSpec{binding.column_indices,
                               c->QueryScanDirection(node), bound_conditions}));
}

uint32_t Scan::Position(ColumnId column) const {
  auto it = std::find_if(
      columns_.begin(), columns_.end(),
      [&](const NamedColumn& named) { return named.id == column; });
  PERFETTO_CHECK(it != columns_.end());
  return static_cast<uint32_t>(it - columns_.begin());
}

std::optional<ex::SearchPlan> Scan::PlanSearch(
    base::Span<const Condition> conditions,
    const Bindings::Table& table) const {
  if (conditions.empty() || !table.table) {
    return std::nullopt;
  }
  core::FlexVector<ex::SearchCondition> table_conditions;
  table_conditions.reserve(conditions.size());
  for (const Condition& cond : conditions) {
    table_conditions.push_back(ex::SearchCondition{
        table.column_indices[Position(cond.column)],
        cond.op,
    });
  }
  return table.table->PlanSearch(table_conditions);
}

const OperationRegistration& Scan::registration() const {
  return kRegistration;
}

base::Status Scan::ResolveTables(const LogicalPlan&,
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
  const ex::Scannable* table = catalog->FindScannable(data->name);
  if (!table) {
    return base::ErrStatus("Pipeline: table '%.*s' no longer exists",
                           static_cast<int>(data->name.size()),
                           data->name.data());
  }
  // A plan written into SQL may be read after the table changed.
  if (key) {
    uint32_t col_count = table->column_count();
    TableStamp stamp(data->name);
    bool in_range = true;
    PERFETTO_NO_VECTORIZE_LOOP
    for (const ScanDataframeColumn& column : data->read) {
      uint32_t i = column.index;
      in_range = in_range && i < col_count;
      if (in_range) {
        stamp.AddColumn(i, table->column_name(i), ColumnTypeFor(*table, i));
      }
    }
    if (!in_range || stamp.Stamp(*key) != data->stamp) {
      return base::ErrStatus(
          "Pipeline: table '%.*s' has changed since the pipeline was written",
          static_cast<int>(data->name.size()), data->name.data());
    }
  }
  bindings->tables[self] = BindingFor(*table, *data);
  return base::OkStatus();
}

base::Status Scan::BindTableArgs(const LogicalPlan& plan,
                                 PlanNodeId self,
                                 base::Span<const ex::Scannable* const> args,
                                 StringPool*,
                                 Bindings* bindings) const {
  const auto& scan = *this;
  const auto* arg = std::get_if<Scan::DataframeArg>(&scan.source_);
  if (!arg) {
    return base::OkStatus();
  }
  if (arg->index >= args.size()) {
    return base::ErrStatus("Pipeline: no dataframe argument %u", arg->index);
  }
  const ex::Scannable* table = args[arg->index];
  if (!table) {
    // A relation with no rows is passed as null: read it as empty columns.
    Bindings::Table data;
    auto col_count = static_cast<uint32_t>(scan.columns_.size());
    data.column_indices.reserve(col_count);
    for (uint32_t pos = 0; pos < col_count; ++pos) {
      bindings->types[scan.columns_[pos].id] = PlanType::Null();
      data.column_indices.push_back(pos);
    }
    bindings->tables[self] = std::move(data);
    return base::OkStatus();
  }
  bool by_index = !arg->read.empty();
  if (by_index && arg->read.size() != scan.columns_.size()) {
    return base::ErrStatus(
        "Pipeline: invalid column mapping for dataframe argument %u",
        arg->index);
  }
  Bindings::Table data;
  data.column_indices.reserve(scan.columns_.size());
  for (uint32_t pos = 0; pos < scan.columns_.size(); ++pos) {
    const NamedColumn& column = scan.columns_[pos];
    uint32_t table_col = 0;
    if (by_index) {
      table_col = arg->read[pos];
      if (table_col >= table->column_count()) {
        return base::ErrStatus(
            "Pipeline: dataframe argument %u column index %u out of range",
            arg->index, table_col);
      }
    } else {
      const std::string& name = plan.names().text(column.name);
      std::optional<uint32_t> i = FindNonHiddenColumn(*table, name);
      if (!i) {
        return base::ErrStatus(
            "Pipeline: dataframe argument %u has no column '%s'", arg->index,
            name.c_str());
      }
      table_col = *i;
    }
    bindings->types[column.id] = ColumnTypeFor(*table, table_col);
    data.column_indices.push_back(table_col);
  }
  data.table = table;
  bindings->tables[self] = std::move(data);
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
