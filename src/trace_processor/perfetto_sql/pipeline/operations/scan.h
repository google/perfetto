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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_SCAN_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_SCAN_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/exec/filter.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/relational.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"

namespace perfetto::trace_processor::core::exec {
class Source;
}  // namespace perfetto::trace_processor::core::exec

namespace perfetto::trace_processor::pipeline {

class Lowering;
class PlanNode;

// A table column a scan reads.
struct ScanDataframeColumn {
  uint32_t index = 0;
  // Its name in the table, which a view may have renamed. Only a compiled plan
  // has this.
  NameId name = 0;
};

// A table read directly from the catalog. Defined outside Scan because GCC only
// treats a nested class's member initializers as parsed once the enclosing
// class is.
struct ScanDataframe {
  std::string name;
  // By scan column, the table column it reads.
  std::vector<ScanDataframeColumn> read;
  // The stamp of the table's name and the columns read, as SerializePlan
  // wrote it. Only a read plan has this.
  uint64_t stamp = 0;
};

// A table passed positionally as `args[index]` when the statement runs.
//
// Used in two ways:
// - PipeSQL SQL subqueries hoisted into `__intrinsic_dataframe_agg`: `read` is
//   empty, so columns are matched by name at bind time.
// - Programmatic `Builder::Scan` statements: `read` stores each scanned
//   column's index in the source table so binding is O(1) and supports hidden
//   columns and secondary indexes.
struct ScanDataframeArg {
  uint32_t index = 0;
  std::vector<uint32_t> read;
};

// The conditions of a WHERE directly on a scan which the table answers or
// prunes natively. Made by Where::Rewrite on a bound plan, so never serialized.
struct ScanSearch {
  bool empty = false;
  core::exec::SearchPlan plan;
  // Parallel to `plan.steps`: the WHERE predicate for each search step.
  std::vector<WherePredicate> predicates;
};

// Reads all rows of a source. Always the first operation.
class Scan final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

  // Adds a scan reading `columns` of `table`, which is registered as `name`, to
  // `plan` as its root, its columns named as the table's.
  static PlanNodeId AddToPlan(LogicalPlan* plan,
                              const core::exec::Scannable& table,
                              std::string name,
                              const std::vector<uint32_t>& columns);

  // Binds the scan `node` of `bound` to `table`, as resolving its name would.
  static void Bind(BoundPlan* bound,
                   PlanNodeId node,
                   const core::exec::Scannable& table);

  const std::vector<NamedColumn>& columns() const { return columns_; }

  // A WHERE condition on one of the scan's columns.
  struct Condition {
    ColumnId column = 0;
    core::Op op{core::Eq{}};
  };

  // Asks the bound table which of `conditions` it can answer or prune natively.
  std::optional<core::exec::SearchPlan> PlanSearch(
      base::Span<const Condition> conditions,
      const Bindings::Table& table) const;

  // Makes the scan answer/prune `search` instead of reading every row.
  void SetSearch(ScanSearch search) { search_ = std::move(search); }
  bool has_search() const { return search_.has_value(); }

 private:
  using Dataframe = ScanDataframe;
  using DataframeArg = ScanDataframeArg;
  // Where a scan reads from: a catalog table, SQL, or a positional table arg.
  using Source = std::variant<Dataframe, std::string, DataframeArg>;

  friend class Builder;
  // Test-only formatting; keep payload details out of the public interface.
  friend class LogicalPlanFormatter;
  // Materializes SQL sources for execution tests without exposing the payload.
  friend class TestCatalog;

  // PlanOperation implementation. Dispatch goes through the base interface.
  bool FiltersRows() const override { return true; }
  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void MoveSqlSourcesToDataframeArgs(const NameTable&,
                                     std::vector<std::string>*) override;
  void Serialize(PlanCodec&) override;
  base::Status ResolveTables(const LogicalPlan&,
                             PlanNodeId self,
                             const Catalog* catalog,
                             const PlanKey* key,
                             Bindings*) const override;
  base::Status BindTableArgs(const LogicalPlan&,
                             PlanNodeId self,
                             base::Span<const core::exec::Scannable* const>,
                             StringPool*,
                             Bindings*) const override;

  static Bindings::Table BindingFor(const core::exec::Scannable& table,
                                    const ScanDataframe& data);
  static PlanType ColumnTypeFor(const core::exec::Scannable& table,
                                uint32_t index);

  // The position among the scan's columns of `column`.
  uint32_t Position(ColumnId column) const;

  const OperationRegistration& registration() const override;

  Source source_;
  // The conditions the scan answers by searching, set on a bound plan.
  std::optional<ScanSearch> search_;
  // Bindings in source column order.
  std::vector<NamedColumn> columns_;
};

}  // namespace perfetto::trace_processor::pipeline

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_SCAN_H_
