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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_BUILDER_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_BUILDER_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/exec/expression.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/core/exec/join.h"
#include "src/trace_processor/core/exec/tree_accumulate.h"
#include "src/trace_processor/perfetto_sql/pipeline/expression.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"
#include "src/trace_processor/perfetto_sql/pipeline/prepared_statement.h"

namespace perfetto::trace_processor::core::dataframe {
class Dataframe;
}  // namespace perfetto::trace_processor::core::dataframe
namespace perfetto::trace_processor::core::exec {
class ChunkTable;
}  // namespace perfetto::trace_processor::core::exec

namespace perfetto::trace_processor::pipeline {

class LogicalPlan;

// Constructs a PreparedStatement one relation at a time.
//
// Sources (`Scan`, `ScanTable`, `ScanSql`) produce a `Relation` and named
// `ColumnId` handles; each stage consumes one or more `Relation`s and returns
// the next; `Finish()` prunes unused columns and consumes the builder into a
// PreparedStatement.
class Builder {
 public:
  struct Relation {
    uint32_t id = 0;

    bool operator==(const Relation& other) const { return id == other.id; }
    bool operator!=(const Relation& other) const { return id != other.id; }
  };

  struct ScanResult {
    Relation relation;
    std::vector<NamedColumn> columns;
  };

  // A stage's relation and the columns it adds, in the order it adds them.
  struct RelationWithColumns {
    Relation relation;
    std::vector<ColumnId> columns;
  };

  struct TableColumn {
    NameId name = 0;
    uint32_t index = 0;
  };

  struct SqlColumn {
    NameId name = 0;
    PlanType type;
  };

  struct ComputeItem {
    NameId name = 0;
    PlanType type;
    Expr expr;
  };

  struct AggregateItem {
    NameId name = 0;
    const core::exec::AggregateFunction* function = nullptr;
    // Those `function` reads, in its order.
    std::vector<ColumnId> columns;
    // The constant given to `function`, if it takes one.
    std::optional<Literal> constant = std::nullopt;
  };

  struct IntervalOperand {
    Relation relation;
    ColumnId ts = 0;
    ColumnId dur = 0;
    std::vector<ColumnId> keys;
    std::vector<ColumnId> carried;
  };

  struct FillGapsOutput {
    NameId name = 0;
    PlanType type;
    ColumnId input = 0;
    std::optional<ColumnId> background;
  };

  Builder();
  Builder(Builder&&) noexcept;
  Builder& operator=(Builder&&) noexcept;
  Builder(const Builder&) = delete;
  Builder& operator=(const Builder&) = delete;
  ~Builder();

  NameId InternName(std::string_view text);
  const std::string& NameText(NameId name) const;
  bool SameName(NameId a, NameId b) const;

  PlanType ColumnType(ColumnId column) const;
  base::StatusOr<PlanType> CheckExprType(const Expr& expr) const;
  base::Status CheckCondition(const Expr& conjunct) const;

  // Allocates a string literal in the plan's arena.
  Literal StringLiteral(std::string_view text);

  // Copies an expression's steps and literals into the plan's arena.
  Expr MakeExpr(base::Span<const core::exec::ExprStep> nodes,
                base::Span<const Literal> literals);

  // Scans `column_indices` of the next positional input in
  // `ExecutionContext::args`. `schema` is inspected only during this call.
  ScanResult Scan(const core::dataframe::Dataframe& schema,
                  base::Span<const uint32_t> column_indices);
  // Scans all non-hidden columns of `schema` as the next positional input.
  ScanResult Scan(const core::dataframe::Dataframe& schema);
  // Scans the columns `names` of the positional input `index`, matched by name
  // and typed when it is bound.
  ScanResult ScanArg(uint32_t index, base::Span<const NameId> names);

  // Scans `columns` of a table resolved from `ExecutionContext::catalog`.
  ScanResult ScanTable(const core::dataframe::Dataframe& schema,
                       std::string_view table_name,
                       base::Span<const TableColumn> columns);
  // Scans `columns` of a ChunkTable resolved from `ExecutionContext::catalog`.
  ScanResult ScanChunkTable(const core::exec::ChunkTable& schema,
                            std::string_view table_name,
                            base::Span<const TableColumn> columns);

  // Scans a SQL relation hoisted into an argument by `MoveSqlSourcesToArgs()`.
  ScanResult ScanSql(std::string_view sql, base::Span<const SqlColumn> columns);

  // Keeps the rows where each of `conjuncts` is true (see MakePredicate).
  Relation Where(Relation input, std::vector<Expr> conjuncts);
  RelationWithColumns Compute(Relation input, std::vector<ComputeItem> items);
  // The keyed stages fail if they have more keys than a GroupTable holds.
  base::StatusOr<Relation> Distinct(Relation input,
                                    base::Span<const ColumnId> keys);
  base::StatusOr<RelationWithColumns> Aggregate(
      Relation input,
      base::Span<const ColumnId> keys,
      base::Span<const AggregateItem> aggregates);
  base::StatusOr<Relation> Join(Relation left,
                                Relation right,
                                core::exec::JoinSpec::Kind kind,
                                base::Span<const ColumnId> left_keys,
                                base::Span<const ColumnId> right_keys,
                                base::Span<const ColumnId> outputs);
  Relation OrderBy(Relation input, std::vector<SortKey> keys);
  // Negative `count` keeps all rows; negative `offset` skips none.
  Relation Limit(Relation input, int64_t count, int64_t offset = 0);
  // Limit for each group of rows equal in `keys`, which must not be empty.
  base::StatusOr<Relation> LimitPer(Relation input,
                                    base::Span<const ColumnId> keys,
                                    int64_t count,
                                    int64_t offset);

  RelationWithColumns TreeAccumulate(
      Relation input,
      TreeDirection direction,
      ColumnId node,
      ColumnId parent,
      base::Span<const AggregateItem> aggregates);
  base::StatusOr<RelationWithColumns> TreeKeyPaths(
      Relation input,
      ColumnId node,
      ColumnId parent,
      base::Span<const ColumnId> keys,
      NameId path_name,
      NameId parent_path_name);
  RelationWithColumns GraphTree(Relation nodes,
                                ColumnId node,
                                base::Span<const ColumnId> carried,
                                Relation edges,
                                ColumnId source,
                                ColumnId target,
                                Relation seeds,
                                ColumnId seed,
                                core::exec::GraphTreeSpec::Kind kind,
                                NameId parent_name);
  base::StatusOr<RelationWithColumns> IntervalIntersect(
      base::Span<const IntervalOperand> operands,
      NameId ts_name,
      NameId dur_name);
  // Every row with the key of the unbroken span of time it is part of.
  base::StatusOr<RelationWithColumns> IntervalKeyOverlapping(
      Relation input,
      ColumnId ts,
      ColumnId dur,
      base::Span<const ColumnId> keys,
      NameId key_name);
  base::StatusOr<RelationWithColumns> IntervalFlatten(
      Relation input,
      ColumnId ts,
      ColumnId dur,
      base::Span<const ColumnId> keys,
      base::Span<const AggregateItem> aggregates,
      NameId ts_name,
      NameId dur_name);
  base::StatusOr<RelationWithColumns> IntervalFillGaps(
      Relation input,
      ColumnId ts,
      ColumnId dur,
      base::Span<const ColumnId> keys,
      Relation background,
      ColumnId bg_ts,
      ColumnId bg_dur,
      base::Span<const ColumnId> bg_keys,
      base::Span<const FillGapsOutput> outputs);
  // Every row with a dur to the next event in its lane, or to `close` if last.
  base::StatusOr<RelationWithColumns> IntervalsFromEvents(
      Relation input,
      ColumnId ts,
      base::Span<const ColumnId> keys,
      std::optional<ColumnId> close,
      NameId dur_name);

  // Every row with `call`'s value, read from the rows of its partition.
  base::StatusOr<RelationWithColumns> Window(
      Relation input,
      base::Span<const ColumnId> partition,
      base::Span<const SortKey> order,
      NameId name,
      const core::exec::WindowCall& call,
      const std::optional<Literal>& constant);
  // Every row with `items` of the rows of its partition, up to and including
  // those which tie with it on `order`: of all of them if that is empty.
  base::StatusOr<RelationWithColumns> WindowAggregate(
      Relation input,
      base::Span<const ColumnId> partition,
      base::Span<const SortKey> order,
      base::Span<const AggregateItem> items);

  // Consumes this builder into a PreparedStatement outputting `outputs`.
  PreparedStatement Finish(Relation root,
                           base::Span<const NamedColumn> outputs);
  PreparedStatement Finish(Relation root, base::Span<const ColumnId> outputs);

 private:
  std::unique_ptr<LogicalPlan> plan_;
  uint32_t next_arg_index_ = 0;
  bool has_sql_scan_ = false;
};

}  // namespace perfetto::trace_processor::pipeline

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_BUILDER_H_
