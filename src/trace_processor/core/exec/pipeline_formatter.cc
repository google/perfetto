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

#include "src/trace_processor/core/exec/pipeline_formatter.h"

#include <cstdint>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/string_utils.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/exec/assert_type.h"
#include "src/trace_processor/core/exec/combine_batches.h"
#include "src/trace_processor/core/exec/dataframe_scan.h"
#include "src/trace_processor/core/exec/distinct.h"
#include "src/trace_processor/core/exec/empty_source.h"
#include "src/trace_processor/core/exec/expand.h"
#include "src/trace_processor/core/exec/expression.h"
#include "src/trace_processor/core/exec/filter.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/core/exec/graph_tree.h"
#include "src/trace_processor/core/exec/grouped_sort.h"
#include "src/trace_processor/core/exec/hash_aggregate.h"
#include "src/trace_processor/core/exec/index_scan.h"
#include "src/trace_processor/core/exec/interval_fill_gaps.h"
#include "src/trace_processor/core/exec/interval_flatten.h"
#include "src/trace_processor/core/exec/interval_intersect.h"
#include "src/trace_processor/core/exec/interval_key_overlapping.h"
#include "src/trace_processor/core/exec/interval_lanes.h"
#include "src/trace_processor/core/exec/intervals_from_events.h"
#include "src/trace_processor/core/exec/join.h"
#include "src/trace_processor/core/exec/limit.h"
#include "src/trace_processor/core/exec/limit_per.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/sort.h"
#include "src/trace_processor/core/exec/sorted_rows.h"
#include "src/trace_processor/core/exec/sorted_scan.h"
#include "src/trace_processor/core/exec/top_k.h"
#include "src/trace_processor/core/exec/tree_accumulate.h"
#include "src/trace_processor/core/exec/tree_key_paths.h"
#include "src/trace_processor/core/exec/tree_number_nodes.h"
#include "src/trace_processor/core/exec/tree_order.h"
#include "src/trace_processor/core/exec/window.h"
#include "src/trace_processor/core/exec/window_function.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {
namespace {

std::string OpName(const Op& op) {
  switch (op.index()) {
    case Op::GetTypeIndex<Eq>():
      return "=";
    case Op::GetTypeIndex<Ne>():
      return "!=";
    case Op::GetTypeIndex<Lt>():
      return "<";
    case Op::GetTypeIndex<Le>():
      return "<=";
    case Op::GetTypeIndex<Gt>():
      return ">";
    case Op::GetTypeIndex<Ge>():
      return ">=";
    case Op::GetTypeIndex<In>():
      return "IN";
    case Op::GetTypeIndex<Glob>():
      return "GLOB";
    case Op::GetTypeIndex<IsNull>():
      return "IS NULL";
    case Op::GetTypeIndex<IsNotNull>():
      return "IS NOT NULL";
    default:
      return "?";
  }
}

std::string Column(uint32_t position) {
  return "#" + std::to_string(position);
}

std::string Columns(base::Span<const uint32_t> positions) {
  std::string out;
  for (uint32_t position : positions) {
    out += (out.empty() ? "" : ", ") + Column(position);
  }
  return out;
}

// The columns a step holding rows does not hold, if any.
std::string Unread(const BitVector& unread) {
  FlexVector<uint32_t> positions;
  for (uint32_t c = 0; c < unread.size(); ++c) {
    if (unread.is_set(c)) {
      positions.push_back(c);
    }
  }
  return positions.empty() ? "" : "; drops " + Columns(positions);
}

std::string Lanes(const IntervalLaneSpec& lanes) {
  std::string out = Column(lanes.ts_column) + ", " + Column(lanes.dur_column);
  if (!lanes.key_columns.empty()) {
    out += ", keys: " + Columns(lanes.key_columns) +
           ", groups: " + Column(lanes.group_column);
  }
  return out;
}

std::string Keys(base::Span<const SortKey> keys) {
  std::string out;
  for (const SortKey& key : keys) {
    out += (out.empty() ? "" : ", ") + Column(key.column) +
           (key.descending ? " desc" : "");
  }
  return out;
}

std::string Aggregates(base::Span<const AggregateCall> calls) {
  std::string out;
  for (const AggregateCall& call : calls) {
    std::vector<std::string> columns;
    for (uint32_t i = 0; i < call.function->columns().size(); ++i) {
      columns.push_back(Column(call.columns[i]));
    }
    out += (out.empty() ? "" : ", ") + call.function->ToString(columns);
  }
  return out;
}

std::string TypeName(const StorageType& type) {
  if (type.Is<Uint32>()) {
    return "Uint32";
  }
  if (type.Is<Int32>()) {
    return "Int32";
  }
  if (type.Is<Int64>()) {
    return "Int64";
  }
  if (type.Is<Double>()) {
    return "Double";
  }
  return "String";
}

// Prints step `i` of `program` as an expression.
std::string StepString(const ExprProgram& program, uint32_t i) {
  using ExprOp = ExprStep::Op;
  const ExprStep& step = program.steps[i];
  auto binary = [&](const char* op) {
    return "(" + StepString(program, step.a) + " " + op + " " +
           StepString(program, step.b) + ")";
  };
  switch (step.op) {
    case ExprOp::kColumn:
      return "#" + std::to_string(step.a);
    case ExprOp::kConstant:
      if (step.type.Is<String>()) {
        return "string(" + std::to_string(step.int_value) + ")";
      }
      return step.type.Is<Double>() ? std::to_string(step.double_value)
                                    : std::to_string(step.int_value);
    case ExprOp::kNull:
      return "NULL";
    case ExprOp::kToDouble:
      return "double(" + StepString(program, step.a) + ")";
    case ExprOp::kAdd:
      return binary("+");
    case ExprOp::kSub:
      return binary("-");
    case ExprOp::kMul:
      return binary("*");
    case ExprOp::kDiv:
      return binary("/");
    case ExprOp::kMod:
      return binary("%");
    case ExprOp::kEq:
      return binary("=");
    case ExprOp::kNe:
      return binary("!=");
    case ExprOp::kLt:
      return binary("<");
    case ExprOp::kLe:
      return binary("<=");
    case ExprOp::kGt:
      return binary(">");
    case ExprOp::kGe:
      return binary(">=");
    case ExprOp::kWhen:
      return (step.a == ExprStep::kPresent
                  ? "WHEN PRESENT"
                  : "WHEN " + StepString(program, step.a)) +
             " THEN " + StepString(program, step.b);
    case ExprOp::kCase: {
      std::string text = "CASE";
      for (uint32_t k = 0; k < step.b; ++k) {
        text += " " + StepString(program, step.a + k);
      }
      return text + " ELSE " + StepString(program, step.c) + " END";
    }
    case ExprOp::kGlob:
    case ExprOp::kRegexp:
      return "(" + StepString(program, step.a) +
             (step.op == ExprOp::kGlob ? " GLOB '" : " REGEXP '") +
             program.patterns[step.b] + "')";
    case ExprOp::kIsNull:
      return "(" + StepString(program, step.a) + " IS NULL)";
    case ExprOp::kIsNotNull:
      return "(" + StepString(program, step.a) + " IS NOT NULL)";
    case ExprOp::kAnd:
      return binary("AND");
    case ExprOp::kOr:
      return binary("OR");
    case ExprOp::kNot:
      return "(NOT " + StepString(program, step.a) + ")";
    case ExprOp::kIn: {
      std::string list = "(" + StepString(program, step.a) + " IN (";
      for (uint32_t k = 0; k < step.c; ++k) {
        list += (k ? ", " : "") + std::to_string(program.values[step.b + k]);
      }
      return list + "))";
    }
    case ExprOp::kConstantWherePresent:
      return "if_present(" + StepString(program, step.a) + ", " +
             std::to_string(step.int_value) + ")";
    case ExprOp::kArgument:
      return StepString(program, step.a);
    case ExprOp::kCall: {
      std::string text = base::ToLower(std::string(step.function->name()));
      for (uint32_t k = 0; k < step.b; ++k) {
        text += (k ? ", " : "(") + StepString(program, step.a + k);
      }
      return text + ")";
    }
  }
  PERFETTO_FATAL("For GCC");
}

}  // namespace

std::string PipelineFormatter::Format(const Pipeline& pipeline,
                                      const Pipelines* pipelines) {
  const Source& input = pipeline.input();
  std::string out;
  if (pipelines && input.Is<Served>()) {
    const auto& served = static_cast<const Served&>(input);
    const Pipelines::Entry& entry = (*pipelines)[served.id()];
    const Pipeline& before = *entry.pipeline;
    out = Format(before, pipelines) + " | " + BreakerString(served.breaker()) +
          " / Served";
  } else {
    out = SourceString(input);
  }
  for (const Pipeline::Step& step : pipeline.steps()) {
    out += " | ";
    if (const auto* transform = std::get_if<const Transform*>(&step)) {
      out += TransformString(**transform);
    } else {
      out += OperatorString(*std::get<const Operator*>(step));
    }
  }
  return out;
}

std::string PipelineFormatter::SourceString(const Source& source) {
  if (source.Is<DataframeScan>()) {
    return static_cast<const DataframeScan&>(source).direction_ ==
                   ReadDirection::kBackwards
               ? "DataframeScan(backwards)"
               : "DataframeScan";
  }
  if (source.Is<EmptySource>()) {
    return "EmptySource";
  }
  if (source.Is<GraphTree>()) {
    const GraphTreeSpec& spec = static_cast<const GraphTree&>(source).spec_;
    const char* kind = spec.kind == GraphTreeSpec::Kind::kBfs   ? "BFS"
                       : spec.kind == GraphTreeSpec::Kind::kDfs ? "DFS"
                                                                : "DOMINATOR";
    return std::string("GraphTree(") + kind +
           "; nodes: " + Column(spec.node_column) + " keeping " +
           Columns(spec.retained_columns) +
           "; edges: " + Column(spec.source_column) + " -> " +
           Column(spec.target_column) + "; seeds: " + Column(spec.seed_column) +
           ")";
  }
  if (source.Is<IntervalIntersect>()) {
    const auto& isect = static_cast<const IntervalIntersect&>(source);
    std::string out = "IntervalIntersect(";
    for (size_t i = 0; i < isect.operands_.size(); ++i) {
      out += (i == 0 ? "" : "; ") + Lanes(isect.operands_[i].lanes);
    }
    return out + ")";
  }
  if (source.Is<Pipeline>()) {
    return "Pipeline";
  }
  if (source.Is<Served>()) {
    return BreakerString(static_cast<const Served&>(source).breaker()) +
           " / Served";
  }
  if (source.Is<SortedScan>()) {
    return static_cast<const SortedScan&>(source).direction_ ==
                   ReadDirection::kBackwards
               ? "SortedScan(backwards)"
               : "SortedScan";
  }
  if (source.Is<IndexScan>()) {
    return "IndexScan";
  }
  return "Source";
}

std::string PipelineFormatter::TransformString(const Transform& transform) {
  if (transform.Is<AssertType>()) {
    const auto& assert = static_cast<const AssertType&>(transform);
    std::string target = assert.type_.Is<Int64>()    ? "Int64"
                         : assert.type_.Is<Double>() ? "Double"
                                                     : "String";
    return "AssertType(" + Column(assert.column_) + " to " + target + ")";
  }
  if (transform.Is<Distinct>()) {
    return "Distinct(" +
           Columns(static_cast<const Distinct&>(transform).columns_) + ")";
  }
  if (transform.Is<LimitPer>()) {
    const auto& limit = static_cast<const LimitPer&>(transform);
    std::string out = "LimitPer(";
    out += limit.limit_ ? std::to_string(*limit.limit_) : "none";
    if (limit.offset_) {
      out += " offset " + std::to_string(limit.offset_);
    }
    return out + "; " + Columns(limit.columns_) + ")";
  }
  if (transform.Is<Compute>()) {
    const auto& compute = static_cast<const Compute&>(transform);
    std::string out;
    for (const ExprProgram& program : compute.programs_) {
      out +=
          (out.empty() ? "" : ", ") +
          StepString(program, static_cast<uint32_t>(program.steps.size() - 1));
    }
    return "Compute(" + out + ")";
  }
  if (transform.Is<Filter>()) {
    const auto& filter = static_cast<const Filter&>(transform);
    std::string out;
    for (const Filter::Condition& c : filter.conditions_) {
      out += (out.empty() ? "" : ", ") + Column(c.column) + " " + OpName(c.op);
      if (!c.op.IsAnyOf<NullOp>()) {
        out += " ?" + std::to_string(c.param);
      }
    }
    for (const ExprProgram& program : filter.programs_) {
      out +=
          (out.empty() ? "" : ", ") +
          StepString(program, static_cast<uint32_t>(program.steps.size() - 1));
    }
    return "Filter(" + out + ")";
  }
  if (transform.Is<Expand>()) {
    return "Expand(" + Columns(static_cast<const Expand&>(transform).columns_) +
           ")";
  }
  if (transform.Is<NullColumn>()) {
    const auto& null = static_cast<const NullColumn&>(transform);
    return "NullColumn(" + Column(null.column_) + " as " +
           TypeName(null.type_) + ")";
  }
  if (transform.Is<TreeNumberNodes>()) {
    const auto& number = static_cast<const TreeNumberNodes&>(transform);
    return "TreeNumberNodes(" + Column(number.id_column_) + ", " +
           Column(number.parent_column_) + ")";
  }
  if (transform.Is<TreeAccumulateUp>()) {
    const auto& up = static_cast<const TreeAccumulateUp&>(transform);
    return "TreeAccumulateUp(" + Column(up.spec_.node_column) + ", " +
           Column(up.spec_.parent_column) + "; " +
           Aggregates(up.spec_.aggregates) + ")";
  }
  if (transform.Is<TreeAccumulateDown>()) {
    const auto& down = static_cast<const TreeAccumulateDown&>(transform);
    return "TreeAccumulateDown(" + Column(down.spec_.node_column) + ", " +
           Column(down.spec_.parent_column) + "; " +
           Aggregates(down.spec_.aggregates) + ")";
  }
  if (transform.Is<IntervalKeyOverlapping>()) {
    return "IntervalKeyOverlapping(" +
           Lanes(static_cast<const IntervalKeyOverlapping&>(transform).lanes_) +
           ")";
  }
  if (transform.Is<TreeKeyPaths>()) {
    const auto& paths = static_cast<const TreeKeyPaths&>(transform);
    std::string out = "TreeKeyPaths(" + Column(paths.spec_.node_column) + ", " +
                      Column(paths.spec_.parent_column);
    if (!paths.spec_.key_columns.empty()) {
      out += ", " + Columns(paths.spec_.key_columns);
    }
    return out + ")";
  }
  return "Transform";
}

std::string PipelineFormatter::OperatorString(const Operator& op) {
  if (op.Is<CombineBatches>()) {
    return "CombineBatches";
  }
  if (op.Is<IntervalFillGaps>()) {
    const IntervalFillGapsSpec& spec =
        static_cast<const IntervalFillGaps&>(op).spec_;
    return "IntervalFillGaps(" + Lanes(spec.input) +
           "; background: " + Lanes(spec.background.lanes) + ")";
  }
  if (op.Is<IntervalFlatten>()) {
    const IntervalFlattenSpec& spec =
        static_cast<const IntervalFlatten&>(op).spec_;
    std::string out = "IntervalFlatten(" + Lanes(spec.lanes);
    if (!spec.aggregates.empty()) {
      out += "; " + Aggregates(spec.aggregates);
    }
    return out + ")";
  }
  if (op.Is<IntervalsFromEvents>()) {
    const IntervalsFromEventsSpec& spec =
        static_cast<const IntervalsFromEvents&>(op).spec_;
    std::string out = "IntervalsFromEvents(" + Column(spec.ts_column);
    if (spec.group_column) {
      out += ", groups: " + Column(*spec.group_column);
    }
    out += "; close: ";
    out += spec.close_column ? Column(*spec.close_column) : "open";
    return out + ")";
  }
  if (op.Is<Join>()) {
    const JoinSpec& spec = static_cast<const Join&>(op).spec_;
    return std::string("Join(") +
           (spec.kind == JoinSpec::Kind::kLeft ? "left" : "inner") + "; " +
           Columns(spec.probe_keys) + " = build " + std::to_string(spec.build) +
           ")";
  }
  if (op.Is<Limit>()) {
    const auto& limit = static_cast<const Limit&>(op);
    std::string out = "Limit(";
    out += limit.limit_ ? std::to_string(*limit.limit_) : "none";
    if (limit.offset_) {
      out += " offset " + std::to_string(limit.offset_);
    }
    return out + ")";
  }
  if (op.Is<TreeParentFirst>()) {
    const auto& order = static_cast<const TreeParentFirst&>(op);
    return "TreeParentFirst(" + Column(order.node_column_) + ", " +
           Column(order.parent_column_) + Unread(order.unread_) + ")";
  }
  if (op.Is<Window>()) {
    const auto& window = static_cast<const Window&>(op);
    std::string out = "Window(";
    for (const WindowCall& call : window.spec_.calls) {
      const WindowFunction& function = *call.function;
      out += base::ToLower(std::string(function.name())) + " " +
             Column(call.column);
      for (WindowArgument argument : function.arguments()) {
        switch (argument) {
          case WindowArgument::kOffset:
            out += " by " + std::to_string(call.offset);
            break;
          case WindowArgument::kDefault:
            if (call.default_column) {
              out += " else " + Column(*call.default_column);
            }
            break;
        }
      }
      out += ", ";
    }
    out += Aggregates(window.spec_.aggregates);
    if (window.spec_.aggregates.empty()) {
      out.resize(out.size() - 2);
    }
    if (!window.spec_.order_columns.empty()) {
      out += "; order: " + Columns(window.spec_.order_columns);
    }
    if (window.spec_.group_column) {
      out += "; groups: " + Column(*window.spec_.group_column);
    }
    return out + Unread(window.unread_) + ")";
  }
  return "Operator";
}

std::string PipelineFormatter::BreakerString(const Breaker& breaker) {
  if (breaker.Is<Sort>()) {
    const auto& sort = static_cast<const Sort&>(breaker);
    return "Sort(" + Keys(sort.spec_.keys) + Unread(sort.unread_) + ")";
  }
  if (breaker.Is<TopK>()) {
    const auto& top = static_cast<const TopK&>(breaker);
    return "TopK(" + Keys(top.spec_.keys) + "; " +
           std::to_string(top.spec_.count) + Unread(top.unread_) + ")";
  }
  if (breaker.Is<GroupedSort>()) {
    const auto& sort = static_cast<const GroupedSort&>(breaker);
    const GroupedSortSpec& spec = sort.spec_;
    std::string out = "GroupedSort(" + Columns(spec.groups);
    if (!spec.keys.empty()) {
      out += "; " + Keys(spec.keys);
    }
    return out + Unread(sort.unread_) + ")";
  }
  if (breaker.Is<HashAggregate>()) {
    const HashAggregateSpec& spec =
        static_cast<const HashAggregate&>(breaker).spec_;
    return "HashAggregate(keys: " + Columns(spec.key_columns) + "; " +
           Aggregates(spec.aggregates) + ")";
  }
  if (breaker.Is<TreeChildFirst>()) {
    const auto& order = static_cast<const TreeChildFirst&>(breaker);
    return "TreeChildFirst(" + Column(order.node_column_) + ", " +
           Column(order.parent_column_) + Unread(order.unread_) + ")";
  }
  return "Breaker";
}

}  // namespace perfetto::trace_processor::core::exec
