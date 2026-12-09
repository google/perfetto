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

#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/exec/param_value.h"
#include "src/trace_processor/perfetto_sql/pipeline/builder.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/where.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"
#include "src/trace_processor/sqlite/sql_source.h"

struct SyntaqlitePerfettoPipeSource;

namespace perfetto::trace_processor::core::exec {
class Source;
}  // namespace perfetto::trace_processor::core::exec

namespace perfetto::trace_processor::core::dataframe {
class Dataframe;
}  // namespace perfetto::trace_processor::core::dataframe

namespace perfetto::perfetto_sql::analysis {
class RelationLineage;
}  // namespace perfetto::perfetto_sql::analysis

namespace perfetto::trace_processor::pipeline {

class Lowering;
class PlanNode;

// A relation a source reads: the plan node producing it and its columns.
struct SourceRelation {
  PlanNodeId node = 0;
  std::vector<NamedColumn> columns;
};

// A dataframe column a scan reads.
struct ScanDataframeColumn {
  uint32_t index = 0;
  // Its name in the dataframe, which a view may have renamed. Only a compiled
  // plan has this.
  NameId name = 0;
};

// A dataframe read directly. Defined outside Scan because GCC only treats a
// nested class's member initializers as parsed once the enclosing class is.
struct ScanDataframe {
  std::string name;
  // By scan column, the dataframe column it reads.
  std::vector<ScanDataframeColumn> read;
  // The stamp of the table's name and the columns read, as SerializePlan
  // wrote it. Only a read plan has this.
  uint64_t stamp = 0;
};

// A dataframe passed positionally as `args[index]` when the statement runs.
//
// Used in two ways:
// - PipeSQL SQL subqueries hoisted into `__intrinsic_dataframe_agg`: `read` is
//   empty, so columns are matched by name at bind time.
// - Programmatic `Builder::Scan` statements: `read` stores each scanned
//   column's index in the source dataframe so binding is O(1) and supports
//   hidden columns and secondary indexes.
struct ScanDataframeArg {
  uint32_t index = 0;
  std::vector<uint32_t> read;
};

// The conditions of a WHERE directly on a scan which the scan answers by
// searching its dataframe instead of testing every row. Made by Where::Rewrite
// on a bound plan, so never serialized.
struct ScanSearch {
  enum class Kind : uint8_t {
    // A condition no row can match, so nothing is read.
    kEmpty,
    // Searches of sorted columns, which narrow the rows to a range kept in
    // table order.
    kSorted,
    // Equalities on an index's leading columns, read in index order, cut to
    // the range of any searches of sorted columns.
    kIndex,
  };
  Kind kind = Kind::kEmpty;
  // For kIndex, which of the dataframe's indexes.
  uint32_t index = 0;
  // For kIndex, how many of `predicates`, from the first, are searches of
  // sorted columns rather than equalities on the index.
  uint32_t sorted = 0;
  // The conditions searched, in the order they are searched.
  std::vector<WherePredicate> predicates;
};

// Reads all rows of a source. Always the first operation.
class Scan final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

  // Builds the plan for what a source reads: a dataframe or SQL.
  static base::StatusOr<SourceRelation> BuildRelation(Compiler*,
                                                      uint32_t source);

  // The name a source's columns can be qualified with, if it has one.
  static std::optional<NameId> SourceQualifier(
      Compiler*,
      const SyntaqlitePerfettoPipeSource& n);

  // Adds a scan reading `columns` of `dataframe`, which is registered as
  // `name`, to `plan` as its root, its columns named as the dataframe's.
  static PlanNodeId AddToPlan(LogicalPlan* plan,
                              const dataframe::Dataframe& dataframe,
                              std::string name,
                              const std::vector<uint32_t>& columns);

  // Binds the scan `node` of `bound` to `dataframe`, as resolving its name
  // would.
  static void Bind(BoundPlan* bound,
                   PlanNodeId node,
                   const dataframe::Dataframe& dataframe);

  const std::vector<NamedColumn>& columns() const { return columns_; }

  // A WHERE condition on one of the scan's columns, with its value cast for
  // the column's storage type, or null for a value each run binds.
  struct Condition {
    ColumnId column = 0;
    core::Op op{core::Eq{}};
    const core::exec::ParamValue* value = nullptr;
  };
  // How searching the dataframe would answer some of a WHERE's conditions.
  struct SearchPlan {
    ScanSearch::Kind kind = ScanSearch::Kind::kEmpty;
    // For kIndex, which of the dataframe's indexes.
    uint32_t index = 0;
    // For kIndex, how many of `answered`, from the first, search sorted
    // columns.
    uint32_t sorted = 0;
    // The conditions answered, in the order they are searched.
    std::vector<uint32_t> answered;
  };
  // What of `conditions` the scan, bound to `data`, can answer by searching,
  // choosing as the dataframe's own planner does: no rows at all if a
  // condition can match none, else binary searches of sorted columns and then
  // an index on the equalities left. nullopt if it can answer none.
  std::optional<SearchPlan> PlanSearch(const std::vector<Condition>& conditions,
                                       const Bindings::Dataframe& data) const;

  // Makes the scan answer `search` instead of reading every row.
  void SetSearch(ScanSearch search) { search_ = std::move(search); }
  bool has_search() const { return search_.has_value(); }

 private:
  using Dataframe = ScanDataframe;
  using DataframeArg = ScanDataframeArg;
  // Where a scan reads from: a dataframe, SQL, or a dataframe argument. SQL
  // sources become dataframe arguments when the plan is written into SQL, and
  // those are bound to dataframes when it is loaded.
  using Source = std::variant<Dataframe, std::string, DataframeArg>;
  // A column a dataframe scan reads, and the name it is read as.
  struct DataframeColumn {
    NameId name;
    uint32_t index;
  };

  friend class Builder;
  // Test-only formatting; keep payload details out of the public interface.
  friend class LogicalPlanFormatter;
  // Materializes SQL sources for execution tests without exposing the payload.
  friend class TestCatalog;

  // PlanOperation implementation. Dispatch goes through the base interface.
  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void MoveSqlSourcesToDataframeArgs(const NameTable&,
                                     std::vector<std::string>*) override;
  void Serialize(PlanCodec&) override;
  base::Status ResolveDataframes(const LogicalPlan&,
                                 PlanNodeId self,
                                 const Catalog* catalog,
                                 const PlanKey* key,
                                 Bindings*) const override;
  base::Status BindDataframeArgs(const LogicalPlan&,
                                 PlanNodeId self,
                                 base::Span<const dataframe::Dataframe* const>,
                                 StringPool*,
                                 Bindings*) const override;

  static base::Status BuildPlan(Compiler*, uint32_t);

  // The finalized dataframe a source names, if it can be read without SQLite.
  static const dataframe::Dataframe* FindDirectDataframe(
      Compiler*,
      const SyntaqlitePerfettoPipeSource& n);

  // Fails unless every column of a source has a name a pipeline can use.
  // Crossing from SQL into a pipeline needs proper names, as creating a
  // PERFETTO TABLE does.
  static base::Status CheckSourceNames(Compiler*,
                                       const std::vector<NamedColumn>& columns,
                                       uint32_t at);
  static Bindings::Dataframe BindingFor(const dataframe::Dataframe& dataframe,
                                        const ScanDataframe& data);
  static PlanType ColumnTypeFor(const dataframe::Dataframe& dataframe,
                                uint32_t index);
  static Scan BuildDataframeScan(Compiler*,
                                 const dataframe::Dataframe& dataframe,
                                 std::string name,
                                 const std::vector<DataframeColumn>& columns);
  // The columns of a source read through SQLite.
  static base::StatusOr<perfetto_sql::analysis::RelationLineage> AnalyzeSource(
      Compiler*,
      uint32_t from);
  // The finalized dataframe a source keeps the rows of, if it only chooses
  // and renames that dataframe's columns, which are added to `columns`.
  static const dataframe::Dataframe* FindRenamedDataframe(
      Compiler*,
      const perfetto_sql::analysis::RelationLineage& lineage,
      std::vector<DataframeColumn>* columns);
  static Scan BuildSqlScan(
      Compiler*,
      uint32_t from,
      const perfetto_sql::analysis::RelationLineage& lineage);
  static void AddScanColumn(Compiler*, Scan* scan, NameId name, PlanType type);

  // Sets a source answering `search_`.
  void LowerSearch(Lowering*,
                   const PlanNode&,
                   const Bindings::Dataframe&) const;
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
