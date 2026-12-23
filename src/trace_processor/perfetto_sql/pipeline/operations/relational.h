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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_RELATIONAL_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_RELATIONAL_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "src/trace_processor/perfetto_sql/pipeline/aggregate.h"
#include "src/trace_processor/perfetto_sql/pipeline/expression.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/operation_registry.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"

namespace perfetto::trace_processor::pipeline {

class Lowering;
class PlanNode;
struct BoundPlan;
struct LoweringContext;

// `|> WHERE condition`: predicates (see WherePredicate) first, then the rest.
class Where final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

  // Adds a WHERE testing `conjuncts` above the root of `plan`.
  static void AddToPlan(LogicalPlan* plan, std::vector<Expr> conjuncts);

  // Removes the conjuncts `take` holds for, and returns them as a WHERE.
  Where Take(const std::function<bool(const Expr&)>& take);
  void Append(Where other);
  bool empty() const { return conjuncts_.empty(); }
  base::Span<const Expr> conjuncts() const { return conjuncts_; }

 private:
  friend class Builder;
  // Test-only formatting; keep payload details out of the public interface.
  friend class LogicalPlanFormatter;

  // PlanOperation implementation. Dispatch goes through the base interface.
  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  // Moves the predicates a scan directly below can answer into it, so it finds
  // the rows by searching its dataframe instead of testing every row. A WHERE
  // left with nothing to test is dropped.
  void Rewrite(BoundPlan*,
               PlanNodeId self,
               const LoweringContext&) const override;
  InputNeeds Needs(uint32_t input) const override;
  std::optional<uint32_t> MovesCondition(ColumnId) const override { return 0; }
  std::vector<ColumnId> RejectedNulls() const override;
  bool IsRowWise() const override { return true; }
  bool FiltersRows() const override { return true; }
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;

  const OperationRegistration& registration() const override;

  std::vector<Expr> conjuncts_;
};

// Adds columns computed from the row: what SELECT, EXTEND and SET add for an
// item which is more than a column. Those stages add it, so it has no syntax
// of its own.
class Compute final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

  struct Item {
    ColumnId output;
    Expr expr;
  };

  Compute() = default;
  explicit Compute(std::vector<Item> items) : items_(std::move(items)) {}

 private:
  friend class Builder;
  friend class LogicalPlanFormatter;

  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  bool IsRowWise() const override { return true; }
  std::optional<uint32_t> MovesCondition(ColumnId column) const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;

  const OperationRegistration& registration() const override;

  std::vector<Item> items_;
};

class Lowering;
class PlanNode;

// `|> ORDER BY column [ASC | DESC], ...`. Sorts the rows by the columns, the
// first deciding and each later one breaking ties. The row is unchanged.
class OrderBy final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

  // Adds an ORDER BY of `keys` above the root of `plan`.
  static void AddToPlan(LogicalPlan* plan, std::vector<SortKey> keys);

  const std::vector<SortKey>& keys() const { return keys_; }

 private:
  friend class Builder;
  // Test-only formatting; keep payload details out of the public interface.
  friend class LogicalPlanFormatter;

  // PlanOperation implementation. Dispatch goes through the base interface.
  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  InputNeeds Needs(uint32_t input) const override;
  std::optional<uint32_t> MovesCondition(ColumnId) const override { return 0; }
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;

  const OperationRegistration& registration() const override;

  std::vector<SortKey> keys_;
};

class Lowering;
class PlanNode;

// `|> LIMIT count [OFFSET skipped]`. Skips `skipped` rows, then keeps up to
// `count` rows, in the order they arrive. As in SQL, a negative count keeps
// every row and a negative offset skips none.
class Limit final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

 private:
  friend class Builder;
  // Test-only formatting; keep payload details out of the public interface.
  friend class LogicalPlanFormatter;

  // PlanOperation implementation. Dispatch goes through the base interface.
  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;

  const OperationRegistration& registration() const override;

  int64_t count_ = -1;
  int64_t offset_ = 0;
};

class Lowering;
class PlanNode;

// `|> LIMIT count [OFFSET skipped] PER columns`. For each group of rows equal
// in `columns`, skips its first `skipped` rows, then keeps up to `count` of
// them. Rows kept stay in the order they arrive. As in LIMIT, a negative
// count keeps every row and a negative offset skips none.
class LimitPer final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

 private:
  friend class Builder;
  // Test-only formatting; keep payload details out of the public interface.
  friend class LogicalPlanFormatter;

  // PlanOperation implementation. Dispatch goes through the base interface.
  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  std::optional<uint32_t> MovesCondition(ColumnId column) const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;

  const OperationRegistration& registration() const override;

  std::vector<ColumnId> columns_;
  int64_t count_ = -1;
  int64_t offset_ = 0;
};

class Lowering;
class PlanNode;

// `|> DISTINCT`. Keeps one row of each set of rows equal in every column of
// the row, in the order they are first seen.
class Distinct final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

 private:
  friend class Builder;
  // Test-only formatting; keep payload details out of the public interface.
  friend class LogicalPlanFormatter;

  // PlanOperation implementation. Dispatch goes through the base interface.
  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  std::optional<uint32_t> MovesCondition(ColumnId column) const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;

  const OperationRegistration& registration() const override;

  std::vector<ColumnId> columns_;
};

class Lowering;
class PlanNode;

// `|> AGGREGATE agg AS name, ... [GROUP BY col [AS name], ...]`. Outputs one
// row per group of rows with equal keys. Each output row has the keys, in
// order, then one column per aggregate. Without GROUP BY, the whole input is
// one group, and it outputs a row even if the input is empty.
class AggregateStage final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

 private:
  friend class Builder;
  // Test-only formatting; keep payload details out of the public interface.
  friend class LogicalPlanFormatter;

  // PlanOperation implementation. Dispatch goes through the base interface.
  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  InputNeeds Needs(uint32_t input) const override;
  // A condition on a group key keeps or drops whole groups.
  std::optional<uint32_t> MovesCondition(ColumnId column) const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;

  const OperationRegistration& registration() const override;

  std::vector<ColumnId> keys_;
  std::vector<Aggregate> aggregates_;
};

}  // namespace perfetto::trace_processor::pipeline

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_RELATIONAL_H_
