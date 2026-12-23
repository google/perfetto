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

#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_LOGICAL_PLAN_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_LOGICAL_PLAN_H_

#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/util/object_arena.h"
#include "src/trace_processor/perfetto_sql/pipeline/operation_registry.h"
#include "src/trace_processor/perfetto_sql/pipeline/output_properties.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_types.h"

namespace perfetto::trace_processor {
class StringPool;
namespace core::dataframe {
class Dataframe;
}  // namespace core::dataframe
namespace core::exec {
class ChunkTable;
}  // namespace core::exec
}  // namespace perfetto::trace_processor

namespace perfetto::trace_processor::pipeline {

struct Bindings;
class Catalog;
class Lowering;
struct BoundPlan;
struct LoweringContext;
class PlanCodec;
class LogicalPlan;
class PlanNode;

// -----------------------------------------------------------------------------
// Operation interface
// -----------------------------------------------------------------------------

// One operation in a logical plan, made in the plan's ObjectArena. Lowering
// builds the batch-processing core::exec operators which execute it.
class PlanOperation {
 public:
  // Updates this payload and marks required input ColumnIds in needed.
  // Returns a child slot to replace this node, or nullopt to keep it. The
  // pruning driver traverses children after this call; implementations do not.
  virtual std::optional<uint32_t> Prune(std::vector<bool>* needed) = 0;

  // Source preparation, each applied to every node by the caller. Operations
  // without source state inherit no-op defaults.
  //
  // Moves SQL into the argument list, replacing each SQL source with the
  // dataframe argument `first` plus its index in that list.
  virtual void MoveSqlSourcesToDataframeArgs(const NameTable&,
                                             uint32_t first,
                                             std::vector<std::string>*);

  // Which input a WHERE condition on `column` above this node can test
  // instead, with the same rows coming out, if any.
  virtual std::optional<uint32_t> MovesCondition(ColumnId column) const;

  // Whether the node only drops rows by conditions on its input's columns.
  virtual bool FiltersRows() const { return false; }
  // The columns whose nulls this node drops every row of.
  virtual std::vector<ColumnId> RejectedNulls() const;

  // Told that a node above drops every row where `column` is null, so this
  // node can change to one that makes the same rows.
  virtual void RejectNulls(ColumnId column);

  // Adds the columns read of each dataframe argument read to `columns`, by
  // argument.
  virtual void ArgColumns(const NameTable&,
                          std::vector<std::vector<std::string>>* columns) const;

  // Binding, which records what it finds in `bindings` for node `self`,
  // holding this operation, and leaves the plan as it is.
  //
  // Resolves named dataframes against the catalog. `catalog` may be null if
  // the plan does not scan any catalog-named dataframes.
  virtual base::Status ResolveDataframes(const LogicalPlan&,
                                         PlanNodeId self,
                                         const Catalog* catalog,
                                         Bindings* bindings) const;

  // Attaches the dataframes a plan is passed when it runs.
  virtual base::Status BindDataframeArgs(
      const LogicalPlan&,
      PlanNodeId self,
      base::Span<const core::dataframe::Dataframe* const>,
      StringPool*,
      Bindings* bindings) const;

  // Rewrites the plan at node `self`. May change it and what is below it, which
  // it must plan again.
  virtual void Rewrite(BoundPlan*,
                       PlanNodeId self,
                       const LoweringContext&) const;

  // What this operation needs of the rows of input `input`.
  virtual InputNeeds Needs(uint32_t input) const;

  // Whether each output row comes from one input row alone, in the same
  // order.
  virtual bool IsRowWise() const { return false; }

  // Columns of its inputs which must end up with one type.
  virtual std::vector<std::vector<InputColumn>> CommonTypes() const;

  // What is known about this node's output, given its inputs' needs are met.
  virtual OutputProperties Derive(DeriveContext&) const = 0;

  // Adds the operator which produces what Derive said, from its inputs, which
  // it lowers with Lowering::LowerInput. An operation lowering an input in a
  // side pipeline does so itself. It decides nothing about row order or types.
  virtual void Lower(Lowering*, const PlanNode&) const = 0;

  // Writes or reads this payload, as the codec does.
  virtual void Serialize(PlanCodec&) = 0;

  virtual const OperationRegistration& registration() const = 0;

 protected:
  PlanOperation() = default;
  // Concrete payloads are moved into the plan's arena; the interface itself
  // is not a value.
  PlanOperation(const PlanOperation&) = delete;
  PlanOperation& operator=(const PlanOperation&) = delete;
  PlanOperation(PlanOperation&&) noexcept = default;
  PlanOperation& operator=(PlanOperation&&) noexcept = default;
  // The arena destroys each operation as its concrete type.
  ~PlanOperation() = default;
};

// An empty operation of kind T, made in `arena`, for a registration to make.
template <typename T>
PlanOperation* MakeOperation(core::ObjectArena* arena) {
  return arena->New<T>();
}

// -----------------------------------------------------------------------------
// Plan nodes
// -----------------------------------------------------------------------------

// An operation together with the relations it reads. A Scan reads none; a
// single-input stage reads one; an intersection reads one per operand.
class PlanNode {
 public:
  PlanNode(PlanOperation* operation, std::vector<PlanNodeId> children)
      : children_(std::move(children)), operation_(operation) {}

  template <typename T>
  bool Is() const {
    return &operation_->registration() == &T::kRegistration;
  }

  // Returns the operation as a T. The node must hold one.
  template <typename T>
  T& Cast() {
    PERFETTO_DCHECK(Is<T>());
    return static_cast<T&>(*operation_);
  }
  template <typename T>
  const T& Cast() const {
    PERFETTO_DCHECK(Is<T>());
    return static_cast<const T&>(*operation_);
  }

  std::vector<PlanNodeId>& children() { return children_; }
  base::Span<const PlanNodeId> children() const { return children_; }

  PlanOperation& operation() { return *operation_; }
  const PlanOperation& operation() const { return *operation_; }

  // `operation` must be made in the plan's arena.
  void SetOperation(PlanOperation* operation) { operation_ = operation; }

  // Swaps the operations of this node and `other`, each keeping its children.
  void SwapOperation(PlanNode* other) {
    std::swap(operation_, other->operation_);
  }

 private:
  std::vector<PlanNodeId> children_;
  PlanOperation* operation_;
};

// -----------------------------------------------------------------------------
// Logical plan
// -----------------------------------------------------------------------------

// A tree of operations. Column types are stored once, indexed by ID; operations
// name the values they consume and produce, independently of layout.
//
// The root is the last stage of the pipeline and the leaves are its sources.
//
// Its operations are made in its arena, which moves with the plan.
class LogicalPlan {
 public:
  LogicalPlan() = default;
  // Moved, never copied: a plan is built, then consumed whole.
  LogicalPlan(const LogicalPlan&) = delete;
  LogicalPlan& operator=(const LogicalPlan&) = delete;
  LogicalPlan(LogicalPlan&&) noexcept = default;
  LogicalPlan& operator=(LogicalPlan&&) noexcept = default;

  ColumnId AddColumn(NameId name, PlanType type) {
    auto id = static_cast<ColumnId>(columns_.size());
    columns_.push_back({name, type});
    return id;
  }

  // Adds a node reading `children` and makes it the root, which holds while a
  // plan is built bottom up: each node added is the topmost one so far.
  template <typename T,
            typename = std::enable_if_t<std::is_base_of_v<PlanOperation, T>>>
  PlanNodeId AddNode(T operation,
                     std::initializer_list<PlanNodeId> children = {}) {
    return AddNode(arena_.New<T>(std::move(operation)), children);
  }
  template <typename T,
            typename = std::enable_if_t<std::is_base_of_v<PlanOperation, T>>>
  PlanNodeId AddNode(T operation, std::vector<PlanNodeId> children) {
    return AddNode(arena_.New<T>(std::move(operation)), std::move(children));
  }
  // Out of line because every operation's BuildPlan calls it; inlining would
  // copy it into each.
  PlanNodeId AddNode(PlanOperation* operation,
                     std::initializer_list<PlanNodeId> children);
  PlanNodeId AddNode(PlanOperation* operation,
                     std::vector<PlanNodeId> children);

  core::ObjectArena& arena() { return arena_; }

  std::vector<PlanColumn>& columns() { return columns_; }
  base::Span<const PlanColumn> columns() const { return columns_; }

  std::vector<PlanNode>& nodes() { return nodes_; }
  base::Span<const PlanNode> nodes() const { return nodes_; }

  PlanNodeId root() const { return root_; }
  void SetRoot(PlanNodeId root) { root_ = root; }

  // By node, how many nodes read it.
  std::vector<uint32_t> ParentCounts() const;

  // Drops `node` from the plan: whatever read it reads its first input
  // instead. The node stays in nodes(), unread, so IDs do not change.
  void Bypass(PlanNodeId node);

  // Adds `operation` between `parent` and its input `input`.
  template <typename T,
            typename = std::enable_if_t<std::is_base_of_v<PlanOperation, T>>>
  PlanNodeId InsertBelow(PlanNodeId parent, uint32_t input, T operation) {
    return InsertBelow(parent, input, arena_.New<T>(std::move(operation)));
  }
  PlanNodeId InsertBelow(PlanNodeId parent,
                         uint32_t input,
                         PlanOperation* operation);

  // Renumbers the nodes so each comes after its inputs, dropping those the root
  // does not read. The plan must have a node.
  void SortInputsFirst();

  std::vector<NamedColumn>& output() { return output_; }
  base::Span<const NamedColumn> output() const { return output_; }

  NameTable& names() { return names_; }
  const NameTable& names() const { return names_; }

  // The ID of `node`, which must be one of nodes().
  PlanNodeId IdOf(const PlanNode& node) const {
    PERFETTO_DCHECK(&node >= nodes_.data() &&
                    &node < nodes_.data() + nodes_.size());
    return static_cast<PlanNodeId>(&node - nodes_.data());
  }

 private:
  // Declared first, so the operations outlive nothing that points at them.
  core::ObjectArena arena_;
  // Defining SQL names are stable diagnostic labels, independent of aliases
  // in output bindings. Physical temporaries do not get SQL names or IDs.
  std::vector<PlanColumn> columns_;
  std::vector<PlanNode> nodes_;
  // The node whose rows are the plan's rows.
  PlanNodeId root_ = 0;
  // Visible result columns, in order. Internal columns have no binding here.
  std::vector<NamedColumn> output_;
  NameTable names_;
};

// What binding a plan found for it, kept beside the plan so the plan stays as
// it was written: the dataframe each scan reads and the type of each column.
struct Bindings {
  // A dataframe a scan reads.
  struct Dataframe {
    // By scan column, the dataframe column it reads.
    std::vector<std::shared_ptr<const core::dataframe::Column>> columns;
    // By scan column, its index in the source dataframe (used to match
    // dataframe indexes during search planning).
    std::vector<uint32_t> column_indices;
    uint32_t row_count = 0;
    // The dataframe's indexes on columns the scan reads.
    std::vector<core::dataframe::Index> indexes;
  };

  // By node, the dataframe a scan reads. Unset for any other node.
  std::vector<std::optional<Dataframe>> dataframes;

  // By node, the chunk table a scan reads. Unset for any other node.
  std::vector<std::shared_ptr<const core::exec::ChunkTable>> chunk_tables;

  // By column, its type: the one it was written with, unless a dataframe
  // passed to the plan decides it.
  std::vector<PlanType> types;
};

// A plan and what binding it found.
struct BoundPlan {
  // `plan` with nothing bound yet.
  explicit BoundPlan(LogicalPlan plan);

  LogicalPlan plan;
  Bindings bindings;
  // By node, what is decided about it before it is lowered (see
  // RunBoundPasses).
  std::vector<PlannedNode> planned;
  // Why the plan cannot run, if so.
  base::Status status;
};

}  // namespace perfetto::trace_processor::pipeline

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_LOGICAL_PLAN_H_
