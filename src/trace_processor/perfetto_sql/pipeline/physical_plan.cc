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

#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/assert_type.h"
#include "src/trace_processor/core/exec/expand.h"
#include "src/trace_processor/core/exec/limit.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/sort.h"
#include "src/trace_processor/core/exec/tree_order.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::pipeline {
namespace ex = core::exec;
namespace {

void Describe(const LoweredStep& step, ex::StepColumns* out) {
  std::visit([out](const auto& s) { s->DescribeColumns(out); }, step);
}

// Whether `step` holds or rebuilds the batches it is given, so is not run on
// them in place.
bool Holds(const LoweredStep& step) {
  return !std::holds_alternative<ex::Transform*>(step);
}

// Puts an Expand in front of each step which needs a `sparse` column of the
// source laid out, as late as it can be: a step reading the column but not
// sparse, or any operator which does not keep sparse columns, as one holds or
// rebuilds its batches. The columns still sparse after the steps are expanded
// for `outputs`, or all of them if it is null, unless `mode` is kLend and
// `outputs` is known.
void PlaceExpands(core::ObjectArena& arena,
                  std::vector<uint32_t> sparse,
                  const std::vector<uint32_t>* outputs,
                  LoweringContext::SparseOutputs mode,
                  std::vector<LoweredStep>* steps) {
  if (sparse.empty()) {
    return;
  }
  std::vector<LoweredStep> placed;
  for (LoweredStep& step : *steps) {
    core::FlexVector<uint32_t> expand;
    ex::StepColumns columns;
    Describe(step, &columns);
    if (Holds(step) && !columns.keeps_sparse) {
      expand = core::FlexVector<uint32_t>::CopyOf(sparse);
      sparse.clear();
    } else {
      for (auto it = sparse.begin(); it != sparse.end();) {
        bool reads = std::find(columns.reads.begin(), columns.reads.end(),
                               *it) != columns.reads.end();
        bool lent =
            std::find(columns.reads_sparse.begin(), columns.reads_sparse.end(),
                      *it) != columns.reads_sparse.end();
        if (reads && !lent) {
          expand.push_back(*it);
          it = sparse.erase(it);
        } else {
          ++it;
        }
      }
    }
    if (!expand.empty()) {
      placed.emplace_back(arena.New<ex::Expand>(std::move(expand)));
    }
    placed.push_back(step);
  }
  if (outputs && mode.Is<LoweringContext::LendSparse>()) {
    *steps = std::move(placed);
    return;
  }
  core::FlexVector<uint32_t> expand;
  for (uint32_t column : sparse) {
    if (!outputs ||
        std::find(outputs->begin(), outputs->end(), column) != outputs->end()) {
      expand.push_back(column);
    }
  }
  if (!expand.empty()) {
    placed.emplace_back(arena.New<ex::Expand>(std::move(expand)));
  }
  *steps = std::move(placed);
}

// Tells each operator which columns of its input no later step reads, so an
// operator holding rows holds only the others. `steps` follow a source of
// `source_columns` columns. `outputs` are the columns read after them, or
// null if any may be.
void SetUnreadColumns(uint32_t source_columns,
                      const std::vector<uint32_t>* outputs,
                      std::vector<LoweredStep>* steps) {
  // By step, how it uses columns, and how many its input has.
  std::vector<ex::StepColumns> columns(steps->size());
  std::vector<uint32_t> widths = {source_columns};
  for (size_t i = 0; i < steps->size(); ++i) {
    Describe((*steps)[i], &columns[i]);
    widths.push_back(columns[i].keeps.Is<ex::StepColumns::KeepNone>()
                         ? columns[i].added
                         : widths[i] + columns[i].added);
  }
  // By column of the output of the step being looked at, whether a later
  // step reads it.
  std::vector<bool> read(widths.back(), outputs == nullptr);
  if (outputs) {
    for (uint32_t column : *outputs) {
      read[column] = true;
    }
  }
  for (size_t i = steps->size(); i-- > 0;) {
    const ex::StepColumns& step = columns[i];
    bool keeps_all = step.keeps.Is<ex::StepColumns::KeepAll>();
    LoweredStep& held = (*steps)[i];
    // Now by column of the step's input.
    if (keeps_all) {
      read.resize(widths[i]);
    } else {
      read.assign(widths[i], false);
    }
    for (uint32_t column : step.held_reads) {
      read[column] = true;
    }
    if (Holds(held) && keeps_all) {
      core::BitVector unread = core::BitVector::CreateWithSize(widths[i]);
      for (uint32_t c = 0; c < widths[i]; ++c) {
        if (!read[c]) {
          unread.set(c);
        }
      }
      if (auto* op = std::get_if<ex::Operator*>(&held)) {
        (*op)->SetUnreadColumns(std::move(unread));
      } else {
        std::get<ex::Breaker*>(held)->SetUnreadColumns(std::move(unread));
      }
    }
    for (uint32_t column : step.reads) {
      read[column] = true;
    }
  }
}

}  // namespace

Lowering::Lowering(PlanLowering* plan) : plan_(plan) {}

Lowering::~Lowering() = default;

void Lowering::LowerNode(PlanNodeId id) {
  const PlanNode& node = plan().nodes()[id];
  const OutputProperties& output = plan_->bound_.planned[id].output;
  rows_ = &output;
  node.operation().Lower(this, node);
  rows_ = &output;
  if (input_ && !source_columns_) {
    source_columns_ = static_cast<uint32_t>(output.columns.size());
  }
}

std::vector<core::exec::ExprProgram> Lowering::TakePrograms(
    const PlanNode& node) {
  std::vector<core::exec::ExprProgram> programs =
      std::move(plan_->bound_.planned[plan().IdOf(node)].programs);
  for (core::exec::ExprProgram& program : programs) {
    for (core::exec::ExprStep& step : program.steps) {
      if (step.op == core::exec::ExprStep::Op::kBound) {
        step.a = *TakeParam(node, step.a);
      }
    }
  }
  return programs;
}

void Lowering::LowerInput(const PlanNode& node, uint32_t input) {
  LowerNode(node.children()[input]);
  const PlannedInput& planned =
      plan_->bound_.planned[plan().IdOf(node)].inputs[input];
  // Steps only add columns, so every position is already as in the end.
  rows_ = &planned.rows;
  for (const InputStep& step : planned.steps) {
    std::visit([this](const auto& s) { Apply(s); }, step);
  }
}

core::exec::ReadDirection Lowering::QueryScanDirection(
    const PlanNode& node) const {
  return plan_->bound_.planned[plan().IdOf(node)].scan_direction;
}

uint32_t Lowering::QueryBuildInput(const PlanNode& node) const {
  return plan_->bound_.planned[plan().IdOf(node)].build_input;
}

std::optional<uint32_t> Lowering::QuerySortKeep() const {
  const std::optional<OutputProperties::OpenSort>& sort = rows_->open_sort;
  if (!sort) {
    return std::nullopt;
  }
  return std::get<input_step::Sort>(plan_->bound_.planned[sort->node]
                                        .inputs[sort->input]
                                        .steps[sort->step])
      .keep;
}

void Lowering::Apply(const input_step::Sort& step) {
  core::FlexVector<ex::SortKey> keys;
  for (const SortKey& key : step.keys) {
    keys.push_back({QueryPosition(key.column), key.descending});
  }
  if (step.combine_first) {
    AddOperator(New<ex::CombineBatches>());
  }
  if (step.keep) {
    AddOperator(New<ex::TopK>(
        ex::TopKSpec{std::move(keys), context().pool, *step.keep, step.stage}));
    return;
  }
  AddOperator(
      New<ex::Sort>(ex::SortSpec{std::move(keys), context().pool, step.stage}));
}

void Lowering::Apply(const input_step::Group& step) {
  ex::GroupedSortSpec spec;
  spec.stage = step.stage;
  for (ColumnId key : step.keys) {
    spec.groups.push_back(QueryPosition(key));
  }
  for (const SortKey& key : step.sorted_by) {
    spec.keys.push_back({QueryPosition(key.column), key.descending});
  }
  if (step.combine_first) {
    AddOperator(New<ex::CombineBatches>());
  }
  AddOperator(New<ex::GroupedSort>(std::move(spec)));
}

void Lowering::Apply(const input_step::NumberTree& step) {
  AddOperator(New<ex::TreeNumberNodes>(QueryPosition(step.node),
                                       QueryPosition(step.parent), step.stage));
}

void Lowering::Apply(const input_step::WalkTree& step) {
  if (step.combine_first) {
    AddOperator(New<ex::CombineBatches>());
  }
  uint32_t node = QueryPosition(step.node_number);
  uint32_t parent = QueryPosition(step.parent_number);
  if (step.direction.Is<TreeUp>()) {
    AddOperator(New<ex::TreeChildFirst>(node, parent, step.stage));
  } else {
    AddOperator(New<ex::TreeParentFirst>(node, parent, step.stage));
  }
}

void Lowering::Apply(const input_step::CombineBatches&) {
  AddOperator(New<ex::CombineBatches>());
}

void Lowering::Apply(const input_step::Convert& step) {
  uint32_t position = QueryPosition(step.column);
  if (step.all_null) {
    AddOperator(New<ex::NullColumn>(position, step.type));
    return;
  }
  ex::AssertTypeTarget target = core::String{};
  if (step.type.Is<core::Int64>()) {
    target = core::Int64{};
  } else if (step.type.Is<core::Double>()) {
    target = core::Double{};
  }
  PERFETTO_DCHECK(target.Is<core::String>() == step.type.Is<core::String>());
  AddOperator(New<ex::AssertType>(
      position, target,
      plan().names().text(plan().columns()[step.column].name)));
}

std::optional<uint32_t> Lowering::QueryGroupNumbers(
    base::Span<const ColumnId> keys) const {
  if (keys.empty()) {
    return std::nullopt;
  }
  return QueryPosition(*rows_->GroupNumbersOf(keys));
}

core::exec::IntervalLaneSpec Lowering::QueryIntervalLanes(
    ColumnId ts,
    ColumnId dur,
    base::Span<const ColumnId> keys) const {
  core::exec::IntervalLaneSpec spec;
  spec.group_column = QueryGroupNumbers(keys).value_or(0);
  spec.ts_column = QueryPosition(ts);
  spec.dur_column = QueryPosition(dur);
  for (ColumnId key : keys) {
    spec.key_columns.push_back(QueryPosition(key));
  }
  return spec;
}

void Lowering::Keep(std::shared_ptr<const void> object) {
  plan_->out_->kept_.push_back(std::move(object));
}

core::FlexVector<const core::dataframe::Column*> Lowering::KeepColumns(
    base::Span<const std::shared_ptr<const core::dataframe::Column>> columns) {
  core::FlexVector<const core::dataframe::Column*> out;
  out.reserve(columns.size());
  for (const auto& column : columns) {
    out.push_back(column.get());
    Keep(column);
  }
  return out;
}

void Lowering::SetSource(core::exec::Source* source) {
  PERFETTO_DCHECK(!input_);
  input_ = source;
}

void Lowering::SetSparseColumns(std::vector<uint32_t> columns) {
  sparse_columns_ = std::move(columns);
}

void Lowering::AddOperator(ex::Transform* step) {
  operators_.emplace_back(step);
}

void Lowering::AddOperator(ex::Operator* step) {
  operators_.emplace_back(step);
}

void Lowering::AddOperator(ex::Breaker* step) {
  operators_.emplace_back(step);
}

Lowering& Lowering::AddSidePipeline() {
  plan_->lowerings_.push_back(std::make_unique<Lowering>(plan_));
  return *plan_->lowerings_.back();
}

uint32_t Lowering::FinishSide(const ex::Sink* sink) {
  if (sink && sink->KeepsSparse()) {
    std::vector<uint32_t> no_expand;
    return plan_->out_->pipelines_.Add(
        Build(&no_expand, LoweringContext::LendSparse{}), sink);
  }
  return plan_->out_->pipelines_.Add(Build(nullptr, context().sparse_outputs),
                                     sink);
}

std::optional<uint32_t> Lowering::TakeParam(const PlanNode& node,
                                            uint32_t condition) {
  PlannedParam& value =
      plan_->bound_.planned[plan().IdOf(node)].params[condition];
  PERFETTO_CHECK(!value.state.Is<PlannedParam::UnplannedParam>() &&
                 !value.state.Is<PlannedParam::TakenParam>());
  if (value.state.Is<PlannedParam::NoParam>()) {
    return std::nullopt;
  }
  PhysicalPlan& out = *plan_->out_;
  auto index = static_cast<uint32_t>(out.params_.size());
  if (value.state.Is<PlannedParam::ConstantParam>() &&
      value.op.Is<core::Glob>()) {
    ex::AttachGlob(&value.value, *context().pool, value.match_pool);
  }
  out.params_.push_back(std::move(value.value));
  out.param_sources_.push_back({value.state, std::move(value.literals),
                                value.type, value.op, value.match_pool});
  value.state = PlannedParam::TakenParam{};
  return index;
}

const LoweringContext& Lowering::context() const {
  return plan_->context_;
}

uint32_t Lowering::QueryPosition(ColumnId id) const {
  std::optional<uint32_t> position = rows_->PositionOf(id);
  PERFETTO_DCHECK(position);
  return *position;
}

const LogicalPlan& Lowering::plan() const {
  return plan_->plan();
}

const Bindings::Dataframe& Lowering::QueryDataframe(
    const PlanNode& node) const {
  const std::optional<Bindings::Dataframe>& dataframe =
      plan_->bound_.bindings.dataframes[plan().IdOf(node)];
  PERFETTO_CHECK(dataframe);
  return *dataframe;
}

std::shared_ptr<const core::exec::ChunkTable> Lowering::QueryChunkTable(
    const PlanNode& node) const {
  return plan_->bound_.bindings.chunk_tables[plan().IdOf(node)];
}

const ex::Pipeline* Lowering::Build(
    const std::vector<uint32_t>* outputs,
    LoweringContext::SparseOutputs sparse_mode) {
  // Chosen first: a sort serving in place keeps sparse columns unexpanded.
  if (outputs && !operators_.empty() &&
      context().sorted_outputs.Is<LoweringContext::SortedInPlace>()) {
    auto* last = std::get_if<ex::Breaker*>(&operators_.back());
    if (last && (*last)->Is<ex::Sort>()) {
      static_cast<ex::Sort&>(**last).ServeInPlace();
    }
  }
  core::ObjectArena& arena = plan_->out_->arena_;
  PlaceExpands(arena, std::move(sparse_columns_), outputs, sparse_mode,
               &operators_);
  SetUnreadColumns(*source_columns_, outputs, &operators_);
  // Cut at each breaker, which the pipeline so far ends in.
  ex::Pipelines& pipelines = plan_->out_->pipelines_;
  const ex::Source* input = input_;
  input_ = nullptr;
  core::FlexVector<ex::Pipeline::Step> steps;
  for (const LoweredStep& step : operators_) {
    if (auto* const* t = std::get_if<ex::Transform*>(&step)) {
      steps.push_back(ex::Pipeline::Step(*t));
      continue;
    }
    if (auto* const* op = std::get_if<ex::Operator*>(&step)) {
      steps.push_back(ex::Pipeline::Step(*op));
      continue;
    }
    auto* pipeline = arena.New<ex::Pipeline>(*input, std::move(steps));
    steps.clear();
    const ex::Breaker* breaker = std::get<ex::Breaker*>(step);
    uint32_t id = pipelines.Add(pipeline, breaker);
    input = arena.New<ex::Served>(id, *breaker);
  }
  operators_.clear();
  return arena.New<ex::Pipeline>(*input, std::move(steps));
}

PlanLowering::PlanLowering(BoundPlan* bound, const LoweringContext& context)
    : bound_(*bound),
      context_(context),
      out_(std::make_unique<PhysicalPlan>()) {
  out_->pool_ = context.pool;
  lowerings_.push_back(std::make_unique<Lowering>(this));
}

PlanLowering::~PlanLowering() = default;

std::unique_ptr<PhysicalPlan> PlanLowering::Finish() {
  Lowering& lowering = main();
  std::vector<uint32_t> outputs;
  for (const NamedColumn& column : plan().output()) {
    outputs.push_back(lowering.QueryPosition(column.id));
    out_->columns_.push_back(
        {plan().names().text(column.name), outputs.back()});
  }
  out_->pipeline_ = lowering.Build(&outputs, context_.sparse_outputs);
  return std::move(out_);
}

PhysicalPlan::PhysicalPlan() = default;
PhysicalPlan::~PhysicalPlan() = default;

std::unique_ptr<PhysicalPlan> Lower(BoundPlan* bound,
                                    const LoweringContext& context) {
  PlanLowering lowering(bound, context);
  lowering.main().LowerNode(bound->plan.root());
  return lowering.Finish();
}

}  // namespace perfetto::trace_processor::pipeline
