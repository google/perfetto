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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_PHYSICAL_PLAN_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_PHYSICAL_PLAN_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/type_set.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/dataframe_scan.h"
#include "src/trace_processor/core/exec/filter.h"
#include "src/trace_processor/core/exec/interval_lanes.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/object_arena.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/output_properties.h"

namespace perfetto::trace_processor::pipeline {

class PhysicalPlan;

namespace internal {
struct ParamBindingLayout;
ParamBindingLayout DescribeParams(const PhysicalPlan&);
}  // namespace internal

// -----------------------------------------------------------------------------
// Execution plan
// -----------------------------------------------------------------------------

// A pipeline ready to run: the executor nodes plus which batch columns are
// the output. Const once built, so it can be run any number of times with one
// state per run.
class PhysicalPlan {
 public:
  struct Column {
    std::string name;
    // Index in a batch of source().
    uint32_t index;
  };

  PhysicalPlan();
  PhysicalPlan(const PhysicalPlan&) = delete;
  PhysicalPlan& operator=(const PhysicalPlan&) = delete;
  ~PhysicalPlan();

  const core::exec::Source& source() const {
    return pipeline_->steps().empty() ? pipeline_->input() : *pipeline_;
  }
  base::Span<const Column> columns() const { return columns_; }

  // The main pipeline. Its output is the plan's output.
  const core::exec::Pipeline& pipeline() const { return *pipeline_; }

  // The plan's pipelines besides the main one: each pipeline a breaker ends,
  // and each side pipeline (see core::exec::Pipelines). Run the plan with
  // them (see core::exec::RowCursor).
  const core::exec::Pipelines& pipelines() const { return pipelines_; }

  // The plan's constant params: the values its operators compare with,
  // cast when the plan was built from its literals. Passed to
  // Context::SetParams (see core::exec::RowCursor::Open) before each run. A
  // plan with bound params is run with RunParams instead.
  base::Span<const core::exec::ParamValue> params() const { return params_; }

  // The StringPool used to intern/read string columns of this plan.
  const StringPool* pool() const { return pool_; }

 private:
  friend class Lowering;
  friend class PlanLowering;
  friend internal::ParamBindingLayout internal::DescribeParams(
      const PhysicalPlan&);

  struct ParamSource {
    PlannedParam::State state;
    std::vector<Literal> literals;
    core::StorageType type;
    core::Op op;
    bool match_pool;
  };

  // What the operators read which the plan keeps alive, such as dataframe
  // columns and index rows. Declared first so it is destroyed last.
  std::vector<std::shared_ptr<const void>> kept_;
  // Owns the plan's sources, operators and pipelines.
  core::ObjectArena arena_;
  core::exec::Pipelines pipelines_;
  const core::exec::Pipeline* pipeline_ = nullptr;
  std::vector<Column> columns_;
  std::vector<core::exec::ParamValue> params_;
  // By param.
  std::vector<ParamSource> param_sources_;
  StringPool* pool_ = nullptr;
};

// What lowering needs from whoever runs the plan. Everything here must outlive
// every run of the plan.
struct LoweringContext {
  // How the caller reads the plan's output columns which a scan lends sparse
  // (see core::exec::ColumnView::SparseColumn{}).
  // Expanded before the output, so the caller reads only flat columns.
  struct ExpandSparse {};
  // Left as lent, as the caller reads sparse columns.
  struct LendSparse {};
  using SparseOutputs = base::TypeSet<ExpandSparse, LendSparse>;

  // How the caller reads the rows of a plan ending in a sort.
  // Copied into batches in sorted order.
  struct CopySorted {};
  // Read where the sort holds them (see core::exec::Source::InPlace).
  struct SortedInPlace {};
  using SortedOutputs = base::TypeSet<CopySorted, SortedInPlace>;

  // Holds the strings of the columns read, and takes the strings of literals
  // which expressions output.
  StringPool* pool = nullptr;
  SparseOutputs sparse_outputs{ExpandSparse{}};
  SortedOutputs sorted_outputs{CopySorted{}};
};

// Builds executor nodes from a bound plan. Establishes tree numbering, row
// ordering, and column types as needed, reusing them across consecutive folds.
// Every dataframe the plan reads must be bound.
std::unique_ptr<PhysicalPlan> Lower(BoundPlan*, const LoweringContext&);

// -----------------------------------------------------------------------------
// Lowering
// -----------------------------------------------------------------------------

class PlanLowering;

// A step of a pipeline being lowered. A breaker ends the pipeline it is in,
// as the sink of the steps before it, and the steps after it read what it
// built (see core::exec::Served).
using LoweredStep = std::variant<core::exec::Transform*,
                                 core::exec::Operator*,
                                 core::exec::Breaker*>;

// Builds one pipeline. It is either the main pipeline or a side pipeline. A
// side pipeline is an extra input that an operator reads, such as an
// intersection operand. Side pipelines can have side pipelines of their own.
//
// Each operation lowers its children first. Its main input goes into this
// pipeline, and any other inputs go into side pipelines.
//
// Operations only add their own operators: what the rows need is planned before
// lowering (see PlanOperation::Needs), and lowering an input runs it.
//
// A ColumnId identifies a logical column. QueryPosition returns its position
// in the current batch.
class Lowering {
 public:
  explicit Lowering(PlanLowering* plan);
  Lowering(const Lowering&) = delete;
  Lowering& operator=(const Lowering&) = delete;
  ~Lowering();

  // ---------------------------------------------------------------------------
  // Construction
  // ---------------------------------------------------------------------------

  // Lowers input `input` of `node` into this pipeline, leaving its rows as the
  // node needs them.
  void LowerInput(const PlanNode& node, uint32_t input);

  // Lowers a plan node. The node's operation lowers its own inputs.
  void LowerNode(PlanNodeId);

  // ---------------------------------------------------------------------------
  // Execution graph
  // ---------------------------------------------------------------------------

  // Makes a source, operator or anything they read, owned by the plan.
  template <typename T, typename... Args>
  T* New(Args&&... args);
  // Where New makes them.
  core::ObjectArena* arena();

  // Keeps `object` alive as long as the plan, for operators which read it.
  void Keep(std::shared_ptr<const void> object);
  // Pointers to `columns`, which the plan keeps alive.
  core::FlexVector<const core::dataframe::Column*> KeepColumns(
      base::Span<const std::shared_ptr<const core::dataframe::Column>> columns);

  // Sets the pipeline's input. It must not already be set.
  void SetSource(core::exec::Source* source);
  // The columns the source lends sparse (see ColumnView::SparseColumn{}),
  // which Build() expands where they are first needed laid out.
  void SetSparseColumns(std::vector<uint32_t> columns);

  // Adds an operator.
  void AddOperator(core::exec::Transform*);
  void AddOperator(core::exec::Operator*);
  void AddOperator(core::exec::Breaker*);

  // Creates a new side pipeline.
  Lowering& AddSidePipeline();

  // Finishes this side pipeline and returns its id. If `sink` isn't null the
  // pipeline ends in it; otherwise its rows are streamed. The step that reads
  // the pipeline uses the id to find it through the run's Context (see
  // core::exec::PipelineUse). Nothing can be added to the pipeline after
  // this.
  uint32_t FinishSide(const core::exec::Sink* sink = nullptr);

  // Moves the value condition `condition` of `node` tests with into the plan,
  // if it has one, and returns its index into the run's params (see
  // PhysicalPlan::params).
  std::optional<uint32_t> TakeParam(const PlanNode& node, uint32_t condition);

  const LoweringContext& context() const;

  // ---------------------------------------------------------------------------
  // Queries: return what is known, change nothing
  // ---------------------------------------------------------------------------

  // The programs of the expressions `node` computes.
  // Moves the programs of `node` into the plan, with the bound values they
  // read taken as TakeParam takes them.
  std::vector<core::exec::ExprProgram> TakePrograms(const PlanNode& node);

  // What is known of the rows of the input just lowered.
  const OutputProperties& QueryRows() const { return *rows_; }

  // How many rows the open sort of the input just lowered outputs, if it is
  // limited to its first rows.
  std::optional<uint32_t> QuerySortKeep() const;

  // Which input the join `node` builds.
  uint32_t QueryBuildInput(const PlanNode& node) const;

  // Which way the scan `node` reads its rows.
  core::exec::ReadDirection QueryScanDirection(const PlanNode& node) const;

  // Where an interval operator finds the input just lowered (see
  // IntervalLaneNeeds).
  core::exec::IntervalLaneSpec QueryIntervalLanes(
      ColumnId ts,
      ColumnId dur,
      base::Span<const ColumnId> keys) const;

  // The batch position of a column.
  uint32_t QueryPosition(ColumnId id) const;

  // The batch position of the numbers of the groups `keys` make, which the
  // operation needs (see InputNeeds::group_numbers). None without keys.
  std::optional<uint32_t> QueryGroupNumbers(
      base::Span<const ColumnId> keys) const;

  // ---------------------------------------------------------------------------
  // Accessors
  // ---------------------------------------------------------------------------

  const LogicalPlan& plan() const;

  // The dataframe the scan `node` is bound to.
  const Bindings::Dataframe& QueryDataframe(const PlanNode& node) const;
  // The chunk table the scan `node` is bound to, or null if not a chunk table.
  std::shared_ptr<const core::exec::ChunkTable> QueryChunkTable(
      const PlanNode& node) const;
  bool has_source() const { return input_ != nullptr; }

 private:
  friend class PlanLowering;

  // Adds the operators of a step.
  void Apply(const input_step::Sort&);
  void Apply(const input_step::Group&);
  void Apply(const input_step::NumberTree&);
  void Apply(const input_step::WalkTree&);
  void Apply(const input_step::CombineBatches&);
  void Apply(const input_step::Convert&);

  // Builds the pipeline from the input and operators added so far, ending
  // the pipeline so far in each breaker as a sink of the plan, and returns the
  // last of the pipelines it cuts. `outputs` are the columns read after the
  // pipeline, or null if any may be.
  const core::exec::Pipeline* Build(const std::vector<uint32_t>* outputs,
                                    LoweringContext::SparseOutputs sparse_mode);

  // Borrowed for the duration of lowering.
  PlanLowering* plan_;

  // ---------------------------------------------------------------------------
  // Layout and order of this pipeline
  // ---------------------------------------------------------------------------

  // What is known of the rows at this point in lowering.
  const OutputProperties* rows_ = nullptr;

  // ---------------------------------------------------------------------------
  // Execution graph of this pipeline
  // ---------------------------------------------------------------------------

  // The pipeline's input, and how many columns it produces.
  core::exec::Source* input_ = nullptr;
  std::optional<uint32_t> source_columns_;

  // The pipeline's operators, in the order they run.
  std::vector<LoweredStep> operators_;
  std::vector<uint32_t> sparse_columns_;
};

// State shared by all pipelines while lowering a plan.
class PlanLowering {
 public:
  PlanLowering(BoundPlan* bound, const LoweringContext& context);
  PlanLowering(const PlanLowering&) = delete;
  PlanLowering& operator=(const PlanLowering&) = delete;
  ~PlanLowering();

  // The pipeline whose output is the plan's output.
  Lowering& main() { return *lowerings_.front(); }

  // Returns the finished plan, or the error that stopped lowering. Call once,
  // after lowering the root into main().
  std::unique_ptr<PhysicalPlan> Finish();

  const LogicalPlan& plan() const { return bound_.plan; }

 private:
  friend class Lowering;

  // Borrowed for the duration of lowering.
  BoundPlan& bound_;
  LoweringContext context_;

  // The plan being built. Its sources must outlive the operators that read
  // them.
  std::unique_ptr<PhysicalPlan> out_;

  // The main pipeline first, then every side pipeline.
  std::vector<std::unique_ptr<Lowering>> lowerings_;
};

inline core::ObjectArena* Lowering::arena() {
  return &plan_->out_->arena_;
}

template <typename T, typename... Args>
T* Lowering::New(Args&&... args) {
  return arena()->New<T>(std::forward<Args>(args)...);
}

}  // namespace perfetto::trace_processor::pipeline

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_PHYSICAL_PLAN_H_
