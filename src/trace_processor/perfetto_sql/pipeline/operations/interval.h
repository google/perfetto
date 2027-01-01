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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_INTERVAL_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_INTERVAL_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "src/trace_processor/perfetto_sql/pipeline/aggregate.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"

namespace perfetto::trace_processor::pipeline {

class Lowering;
class PlanNode;

// `|> INTERVALS FROM EVENTS`: each row's dur to the next event in its lane.
class IntervalsFromEvents final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

 private:
  friend class Builder;
  friend class LogicalPlanFormatter;

  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  InputNeeds Needs(uint32_t input) const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;

  const OperationRegistration& registration() const override;

  ColumnId ts_ = 0;
  std::vector<ColumnId> keys_;
  std::optional<ColumnId> close_;
  ColumnId dur_ = 0;
};

class Lowering;
class PlanNode;

// `|> INTERVAL KEY OVERLAPPING [PER cols] AS key`. Appends the key of the
// unbroken span of time each interval is part of.
class IntervalKeyOverlapping final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

 private:
  friend class Builder;
  // Test-only formatting; keep payload details out of the public interface.
  friend class LogicalPlanFormatter;

  // PlanOperation implementation. Dispatch goes through the base interface.
  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  InputNeeds Needs(uint32_t input) const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;

  const OperationRegistration& registration() const override;

  ColumnId ts_ = 0;
  ColumnId dur_ = 0;
  std::vector<ColumnId> keys_;
  ColumnId key_ = 0;
};

class Lowering;
class PlanNode;

// `|> INTERVAL FILL GAPS WITH rel [PER cols]`. Outputs every input row. Also
// outputs a row for each part of `rel` that input in the same lane does not
// cover. These rows take their values from `rel` by column name.
//
// The node has two children: the input, then a scan of the background.
class IntervalFillGaps final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

 private:
  friend class Builder;
  // An output column. Fillers always use their own ts and dur.
  struct Output {
    ColumnId column = 0;

    // The input column, used by input rows.
    ColumnId input = 0;

    // The background column with the same name, used by fillers. Empty if
    // the background has no such column.
    std::optional<ColumnId> background;
  };

  // Test-only formatting; keep payload details out of the public interface.
  friend class LogicalPlanFormatter;

  // PlanOperation implementation. Dispatch goes through the base interface.
  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  InputNeeds Needs(uint32_t input) const override;
  std::vector<std::vector<InputColumn>> CommonTypes() const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;

  const OperationRegistration& registration() const override;

  ColumnId ts_ = 0;
  ColumnId dur_ = 0;
  std::vector<ColumnId> keys_;
  ColumnId background_ts_ = 0;
  ColumnId background_dur_ = 0;
  // The background columns matching keys_, in the same order, or empty.
  std::vector<ColumnId> background_keys_;
  std::vector<Output> outputs_;
};

class Lowering;
class PlanNode;

// `|> INTERVAL RESAMPLE width WEIGHT BY column AS name`.
class IntervalResample final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

 private:
  friend class Builder;
  friend class LogicalPlanFormatter;

  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  InputNeeds Needs(uint32_t input) const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;
  const OperationRegistration& registration() const override;

  ColumnId ts_ = 0;
  ColumnId dur_ = 0;
  ColumnId width_ = 0;
  ColumnId weight_ = 0;
  ColumnId out_ts_ = 0;
  ColumnId total_ = 0;
};

// `|> INTERVAL FLATTEN [PER cols] AGGREGATE agg AS name, ...`. Cuts the rows
// at every start and end into disjoint segments, each collapsed into one row:
// its bounds, the keys, then one column per aggregate.
class IntervalFlatten final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

 private:
  friend class Builder;
  // Test-only formatting; keep payload details out of the public interface.
  friend class LogicalPlanFormatter;

  // PlanOperation implementation. Dispatch goes through the base interface.
  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  InputNeeds Needs(uint32_t input) const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;

  const OperationRegistration& registration() const override;

  ColumnId ts_ = 0;
  ColumnId dur_ = 0;
  std::vector<ColumnId> keys_;
  std::vector<Aggregate> aggregates_;
  ColumnId out_ts_ = 0;
  ColumnId out_dur_ = 0;
};

class Lowering;
class PlanNode;

// `INTERVAL INTERSECTION OF (rel AS a, ...) [PER cols]`. A source: the rows
// are the regions every operand covers, not the rows of any one of them.
class IntervalIntersect final : public PlanOperation {
 public:
  static const OperationRegistration kRegistration;

 private:
  friend class Builder;
  // The columns read from one operand, which is a child of the node. Operands
  // are in child order, so `operands[i]` describes `children[i]`.
  struct Operand {
    ColumnId ts = 0;
    ColumnId dur = 0;
    // One per PER column, in the order they were written.
    std::vector<ColumnId> keys;
    // The columns passed on to the rows out, in the operand's order. The
    // rest are read only to find the regions.
    std::vector<ColumnId> carried;
  };

  // Test-only formatting; keep payload details out of the public interface.
  friend class LogicalPlanFormatter;

  // PlanOperation implementation. Dispatch goes through the base interface.
  std::optional<uint32_t> Prune(std::vector<bool>* needed) override;
  InputNeeds Needs(uint32_t input) const override;
  std::vector<std::vector<InputColumn>> CommonTypes() const override;
  OutputProperties Derive(DeriveContext&) const override;
  void Lower(Lowering*, const PlanNode&) const override;
  void Serialize(PlanCodec&) override;

  const OperationRegistration& registration() const override;

  std::vector<Operand> operands_;
  // The region's own bounds, which no operand owns.
  ColumnId ts_ = 0;
  ColumnId dur_ = 0;
};

}  // namespace perfetto::trace_processor::pipeline

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_OPERATIONS_INTERVAL_H_
