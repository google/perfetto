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

#include "src/trace_processor/perfetto_sql/pipeline/plan_test_utils.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/variant.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/pipeline_formatter.h"
#include "src/trace_processor/core/util/object_arena.h"
#include "src/trace_processor/perfetto_sql/pipeline/aggregate.h"
#include "src/trace_processor/perfetto_sql/pipeline/literal.h"
#include "src/trace_processor/perfetto_sql/pipeline/logical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/interval.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/relational.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/scan.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/tree.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"

namespace perfetto::trace_processor::pipeline {
namespace {

// An aggregate as the plan shows it, e.g. `SUM(#3)`.
std::string AggregateString(const Aggregate& agg) {
  std::vector<std::string> columns;
  for (ColumnId column : agg.columns) {
    columns.push_back("#" + std::to_string(column));
  }
  core::ObjectArena arena;
  auto function = BindFunction(agg.function, agg.constant, &arena);
  PERFETTO_CHECK(function.ok());
  return (*function)->ToString(columns);
}

const char* TypeName(core::StorageType type) {
  switch (type.index()) {
    case core::StorageType::GetTypeIndex<core::Id>():
      return "id";
    case core::StorageType::GetTypeIndex<core::Uint32>():
      return "uint32";
    case core::StorageType::GetTypeIndex<core::Int32>():
      return "int32";
    case core::StorageType::GetTypeIndex<core::Int64>():
      return "int64";
    case core::StorageType::GetTypeIndex<core::Double>():
      return "double";
    case core::StorageType::GetTypeIndex<core::String>():
      return "string";
    default:
      PERFETTO_FATAL("Unknown storage type");
  }
}

std::string ColumnString(const LogicalPlan& plan, ColumnId id) {
  std::string out = "#" + std::to_string(id);
  const PlanType& type = plan.columns()[id].type;
  if (type.is_null()) {
    out += ":null";
  } else if (type.storage()) {
    out += ":";
    out += TypeName(*type.storage());
  }
  return out;
}

// A WHERE predicate's operator, e.g. `=` in `#2 = 5`.
std::string OpString(const WherePredicate::Op& op) {
  if (op.Is<core::Eq>()) {
    return "=";
  }
  if (op.Is<core::Ne>()) {
    return "!=";
  }
  if (op.Is<core::Lt>()) {
    return "<";
  }
  if (op.Is<core::Le>()) {
    return "<=";
  }
  if (op.Is<core::Gt>()) {
    return ">";
  }
  if (op.Is<core::Ge>()) {
    return ">=";
  }
  if (op.Is<core::Glob>()) {
    return "GLOB";
  }
  if (op.Is<core::Regex>()) {
    return "REGEXP";
  }
  if (op.Is<core::In>()) {
    return "IN";
  }
  if (op.Is<core::IsNull>()) {
    return "IS NULL";
  }
  PERFETTO_CHECK(op.Is<core::IsNotNull>());
  return "IS NOT NULL";
}

}  // namespace

// Kept in the test-only target: formatting must not add production binary size.
class LogicalPlanFormatter {
 public:
  static std::string Format(const LogicalPlan&);

 private:
  static std::string ScanString(const LogicalPlan&, const Scan&);
  static std::string TreeKeyPathsString(const LogicalPlan&,
                                        const TreeKeyPaths&);
  static std::string TreeAccumulateString(const LogicalPlan&,
                                          const TreeAccumulate&);
  static std::string IntervalFlattenString(const LogicalPlan&,
                                           const IntervalFlatten&);
  static std::string IntervalKeyOverlappingString(
      const LogicalPlan&,
      const IntervalKeyOverlapping&);
  static std::string IntervalIntersectString(const LogicalPlan&,
                                             const PlanNode&);
  static std::string GraphTreeString(const LogicalPlan&, const PlanNode&);
  static std::string IntervalsFromEventsString(const LogicalPlan&,
                                               const IntervalsFromEvents&);
  static std::string IntervalFillGapsString(const LogicalPlan&,
                                            const PlanNode&);
  static std::string OrderByString(const OrderBy&);
  static std::string DistinctString(const Distinct&);
  static std::string LimitString(const Limit&);
  static std::string LimitPerString(const LimitPer&);
  static std::string WhereString(const Where&);
  static std::string AggregateStageString(const LogicalPlan&,
                                          const AggregateStage&);
  static std::string ExprString(const Expr&, uint32_t node);
  static std::string SubtreeString(const LogicalPlan&, PlanNodeId);
};

std::string LogicalPlanFormatter::ExprString(const Expr& e, uint32_t i) {
  using Op = core::exec::ExprStep::Op;
  const core::exec::ExprStep& node = e.nodes[i];
  const char* op = nullptr;
  switch (node.op) {
    case Op::kColumn:
      return "#" + std::to_string(node.a);
    case Op::kConstant: {
      const Literal& l = e.literals[node.a];
      return l.is_string()   ? "'" + l.text + "'"
             : l.is_double() ? std::to_string(l.double_value)
                             : std::to_string(l.int_value);
    }
    case Op::kNull:
      return "NULL";
    case Op::kAdd:
      op = "+";
      break;
    case Op::kSub:
      op = "-";
      break;
    case Op::kMul:
      op = "*";
      break;
    case Op::kDiv:
      op = "/";
      break;
    case Op::kMod:
      op = "%";
      break;
    case Op::kEq:
      op = "=";
      break;
    case Op::kNe:
      op = "!=";
      break;
    case Op::kLt:
      op = "<";
      break;
    case Op::kLe:
      op = "<=";
      break;
    case Op::kGt:
      op = ">";
      break;
    case Op::kGe:
      op = ">=";
      break;
    case Op::kWhen:
      return (node.a == core::exec::ExprStep::kPresent
                  ? "WHEN PRESENT"
                  : "WHEN " + ExprString(e, node.a)) +
             " THEN " + ExprString(e, node.b);
    case Op::kCase: {
      std::string text = "CASE";
      for (uint32_t k = 0; k < node.b; ++k) {
        text += " " + ExprString(e, node.a + k);
      }
      return text + " ELSE " + ExprString(e, node.c) + " END";
    }
    case Op::kGlob:
    case Op::kRegexp:
      return "(" + ExprString(e, node.a) +
             (node.op == Op::kGlob ? " GLOB '" : " REGEXP '") +
             e.literals[node.b].text + "')";
    case Op::kIsNull:
      return "(" + ExprString(e, node.a) + " IS NULL)";
    case Op::kIsNotNull:
      return "(" + ExprString(e, node.a) + " IS NOT NULL)";
    case Op::kAnd:
      op = "AND";
      break;
    case Op::kOr:
      op = "OR";
      break;
    case Op::kNot:
      return "(NOT " + ExprString(e, node.a) + ")";
    case Op::kIn: {
      std::string list = "(" + ExprString(e, node.a) + " IN (";
      for (uint32_t k = 0; k < node.c; ++k) {
        const Literal& l = e.literals[node.b + k];
        list +=
            (k ? ", " : "") + (l.is_string()   ? "'" + l.text + "'"
                               : l.is_double() ? std::to_string(l.double_value)
                                               : std::to_string(l.int_value));
      }
      return list + "))";
    }
    case Op::kArgument:
      return ExprString(e, node.a);
    case Op::kCall: {
      std::string text(node.function->name());
      for (uint32_t k = 0; k < node.b; ++k) {
        text += (k ? ", " : "(") + ExprString(e, node.a + k);
      }
      return text + ")";
    }
    case Op::kToDouble:
    case Op::kConstantWherePresent:
      PERFETTO_FATAL("Not a logical expression");
  }
  return "(" + ExprString(e, node.a) + " " + op + " " + ExprString(e, node.b) +
         ")";
}

std::string LogicalPlanFormatter::ScanString(const LogicalPlan& plan,
                                             const Scan& scan) {
  std::string out = "Scan(";
  switch (scan.source_.index()) {
    case base::variant_index<Scan::Source, Scan::Dataframe>():
      out += "table " + base::unchecked_get<Scan::Dataframe>(scan.source_).name;
      break;
    case base::variant_index<Scan::Source, std::string>():
      out += "sql " + base::unchecked_get<std::string>(scan.source_);
      break;
    case base::variant_index<Scan::Source, Scan::DataframeArg>():
      out += "argument " +
             std::to_string(
                 base::unchecked_get<Scan::DataframeArg>(scan.source_).index);
      break;
    default:
      PERFETTO_FATAL("Unknown scan source");
  }
  out += ") [";
  for (size_t i = 0; i < scan.columns_.size(); ++i) {
    if (i) {
      out += ", ";
    }
    out += ColumnString(plan, scan.columns_[i].id) + " AS " +
           plan.names().text(scan.columns_[i].name);
  }
  return out + "]";
}

std::string LogicalPlanFormatter::TreeAccumulateString(
    const LogicalPlan& plan,
    const TreeAccumulate& acc) {
  std::string out = "TreeAccumulate(";
  out += acc.direction_.Is<TreeUp>() ? "up" : "down";
  out += ", node=#" + std::to_string(acc.node_column_);
  out += ", parent=#" + std::to_string(acc.parent_column_);
  for (const auto& agg : acc.aggregates_) {
    out +=
        ", " + AggregateString(agg) + " -> " + ColumnString(plan, agg.output);
  }
  return out + ")";
}

std::string LogicalPlanFormatter::TreeKeyPathsString(
    const LogicalPlan& plan,
    const TreeKeyPaths& paths) {
  std::string out = "TreeKeyPaths(node=#" + std::to_string(paths.node_column_) +
                    ", parent=#" + std::to_string(paths.parent_column_);
  for (ColumnId key : paths.keys_) {
    out += ", key=#" + std::to_string(key);
  }
  out += " -> " + ColumnString(plan, paths.path_) + ", " +
         ColumnString(plan, paths.parent_path_);
  return out + ")";
}

std::string LogicalPlanFormatter::IntervalKeyOverlappingString(
    const LogicalPlan& plan,
    const IntervalKeyOverlapping& stage) {
  std::string out = "IntervalKeyOverlapping(ts=#" + std::to_string(stage.ts_) +
                    ", dur=#" + std::to_string(stage.dur_);
  for (ColumnId column : stage.keys_) {
    out += ", per=#" + std::to_string(column);
  }
  return out + ") -> " + ColumnString(plan, stage.key_);
}

std::string LogicalPlanFormatter::IntervalFlattenString(
    const LogicalPlan& plan,
    const IntervalFlatten& flatten) {
  std::string out = "IntervalFlatten(ts=#" + std::to_string(flatten.ts_) +
                    ", dur=#" + std::to_string(flatten.dur_);
  for (ColumnId key : flatten.keys_) {
    out += ", key=#" + std::to_string(key);
  }
  for (const auto& agg : flatten.aggregates_) {
    out +=
        ", " + AggregateString(agg) + " -> " + ColumnString(plan, agg.output);
  }
  return out + ") -> " + ColumnString(plan, flatten.out_ts_) + ", " +
         ColumnString(plan, flatten.out_dur_);
}

std::string LogicalPlanFormatter::IntervalIntersectString(
    const LogicalPlan& plan,
    const PlanNode& node) {
  const auto& ii = node.Cast<IntervalIntersect>();
  std::string out = "IntervalIntersect(ts=#" + std::to_string(ii.ts_) +
                    ", dur=#" + std::to_string(ii.dur_) + ")";
  for (uint32_t i = 0; i < ii.operands_.size(); i++) {
    const IntervalIntersect::Operand& operand = ii.operands_[i];
    out += "\n  operand(ts=#" + std::to_string(operand.ts) + ", dur=#" +
           std::to_string(operand.dur);
    for (ColumnId key : operand.keys) {
      out += ", key=#" + std::to_string(key);
    }
    out += ", carries=[";
    for (uint32_t c = 0; c < operand.carried.size(); c++) {
      out += (c ? ", #" : "#") + std::to_string(operand.carried[c]);
    }
    out += "]";
    out += ")\n    " +
           ScanString(plan, plan.nodes()[node.children()[i]].Cast<Scan>());
  }
  return out;
}

std::string LogicalPlanFormatter::GraphTreeString(const LogicalPlan& plan,
                                                  const PlanNode& node) {
  const auto& tree = node.Cast<GraphTree>();
  const char* kind = tree.kind_.Is<core::exec::GraphTreeSpec::Bfs>() ? "BFS"
                     : tree.kind_.Is<core::exec::GraphTreeSpec::Dfs>()
                         ? "DFS"
                         : "DOMINATOR";
  std::string out = std::string("GraphTree(") + kind + ", id=#" +
                    std::to_string(tree.node_) + ", carries=[";
  for (uint32_t c = 0; c < tree.carried_.size(); c++) {
    out += (c ? ", #" : "#") + std::to_string(tree.carried_[c]);
  }
  out += "], src=#" + std::to_string(tree.source_) + ", dst=#" +
         std::to_string(tree.target_) + ", seed=#" +
         std::to_string(tree.seed_) + ", parent_id=#" +
         std::to_string(tree.parent_) + ")";
  for (PlanNodeId child : node.children()) {
    out += "\n  " + ScanString(plan, plan.nodes()[child].Cast<Scan>());
  }
  return out;
}

std::string LogicalPlanFormatter::IntervalsFromEventsString(
    const LogicalPlan& plan,
    const IntervalsFromEvents& events) {
  std::string out = "IntervalsFromEvents(ts=#" + std::to_string(events.ts_);
  for (ColumnId key : events.keys_) {
    out += ", key=#" + std::to_string(key);
  }
  out += events.close_ ? ", close=#" + std::to_string(*events.close_)
                       : std::string(", open");
  return out + ") -> " + ColumnString(plan, events.dur_);
}

std::string LogicalPlanFormatter::IntervalFillGapsString(
    const LogicalPlan& plan,
    const PlanNode& node) {
  const auto& fill = node.Cast<IntervalFillGaps>();
  std::string out = "IntervalFillGaps(ts=#" + std::to_string(fill.ts_) +
                    ", dur=#" + std::to_string(fill.dur_);
  for (ColumnId key : fill.keys_) {
    out += ", key=#" + std::to_string(key);
  }
  out += ")";
  for (const auto& output : fill.outputs_) {
    out += "\n  " + ColumnString(plan, output.column) + " <- ";
    out += "#" + std::to_string(output.input);
    out += " | ";
    out +=
        output.background ? "#" + std::to_string(*output.background) : "null";
  }
  out += "\n  background(ts=#" + std::to_string(fill.background_ts_) +
         ", dur=#" + std::to_string(fill.background_dur_);
  for (ColumnId key : fill.background_keys_) {
    out += ", key=#" + std::to_string(key);
  }
  return out + ")\n    " +
         ScanString(plan, plan.nodes()[node.children()[1]].Cast<Scan>());
}

std::string LogicalPlanFormatter::OrderByString(const OrderBy& order) {
  std::string out = "OrderBy(";
  for (size_t i = 0; i < order.keys_.size(); ++i) {
    out += (i ? ", #" : "#") + std::to_string(order.keys_[i].column) +
           (order.keys_[i].descending ? " DESC" : "");
  }
  return out + ")";
}

std::string LogicalPlanFormatter::DistinctString(const Distinct& distinct) {
  std::string out = "Distinct(";
  for (size_t i = 0; i < distinct.columns_.size(); ++i) {
    out += (i ? ", #" : "#") + std::to_string(distinct.columns_[i]);
  }
  return out + ")";
}

std::string LogicalPlanFormatter::LimitString(const Limit& limit) {
  return "Limit(" + std::to_string(limit.count_) + ", " +
         std::to_string(limit.offset_) + ")";
}

std::string LogicalPlanFormatter::LimitPerString(const LimitPer& limit) {
  std::string out = "LimitPer(" + std::to_string(limit.count_) + ", " +
                    std::to_string(limit.offset_) + "; ";
  for (size_t i = 0; i < limit.columns_.size(); ++i) {
    out += (i ? ", #" : "#") + std::to_string(limit.columns_[i]);
  }
  return out + ")";
}

std::string LogicalPlanFormatter::WhereString(const Where& where) {
  std::vector<std::string> conjuncts;
  for (const Expr& e : where.conjuncts_) {
    std::optional<WherePredicate> p = MatchPredicate(e);
    if (!p) {
      conjuncts.push_back(
          ExprString(e, static_cast<uint32_t>(e.nodes.size() - 1)));
      continue;
    }
    std::string out = "#" + std::to_string(p->column) + " " + OpString(p->op);
    std::vector<std::string> literals;
    for (const Literal& l : LiteralsOf(*p, e)) {
      literals.push_back(l.is_bound()    ? "?" + std::to_string(l.bound)
                         : l.is_string() ? "'" + l.text + "'"
                         : l.is_double() ? std::to_string(l.double_value)
                                         : std::to_string(l.int_value));
    }
    if (p->op.Is<core::In>()) {
      out += " (" + base::Join(literals, ", ") + ")";
    } else if (!literals.empty()) {
      out += " " + literals[0];
    }
    conjuncts.push_back(out);
  }
  return "Where(" + base::Join(conjuncts, ", ") + ")";
}

std::string LogicalPlanFormatter::AggregateStageString(
    const LogicalPlan& plan,
    const AggregateStage& aggregate) {
  std::string out = "Aggregate(";
  std::string separator;
  for (ColumnId key : aggregate.keys_) {
    out += separator + "key=#" + std::to_string(key);
    separator = ", ";
  }
  for (const auto& agg : aggregate.aggregates_) {
    out += separator + AggregateString(agg) + " -> " +
           ColumnString(plan, agg.output);
    separator = ", ";
  }
  return out + ")";
}

// Prints sources first so a pipeline reads in the order it runs.
// Intersection operands are printed inline.
std::string LogicalPlanFormatter::SubtreeString(const LogicalPlan& plan,
                                                PlanNodeId id) {
  const PlanNode& node = plan.nodes()[id];
  if (node.Is<Scan>()) {
    return ScanString(plan, node.Cast<Scan>()) + "\n";
  }
  if (node.Is<TreeAccumulate>()) {
    return SubtreeString(plan, node.children()[0]) +
           TreeAccumulateString(plan, node.Cast<TreeAccumulate>()) + "\n";
  }
  if (node.Is<TreeKeyPaths>()) {
    return SubtreeString(plan, node.children()[0]) +
           TreeKeyPathsString(plan, node.Cast<TreeKeyPaths>()) + "\n";
  }
  if (node.Is<IntervalIntersect>()) {
    return IntervalIntersectString(plan, node) + "\n";
  }
  if (node.Is<GraphTree>()) {
    return GraphTreeString(plan, node) + "\n";
  }
  if (node.Is<IntervalFillGaps>()) {
    return SubtreeString(plan, node.children()[0]) +
           IntervalFillGapsString(plan, node) + "\n";
  }
  if (node.Is<IntervalKeyOverlapping>()) {
    return SubtreeString(plan, node.children()[0]) +
           IntervalKeyOverlappingString(plan,
                                        node.Cast<IntervalKeyOverlapping>()) +
           "\n";
  }
  if (node.Is<IntervalsFromEvents>()) {
    return SubtreeString(plan, node.children()[0]) +
           IntervalsFromEventsString(plan, node.Cast<IntervalsFromEvents>()) +
           "\n";
  }
  if (node.Is<IntervalResample>()) {
    const auto& r = node.Cast<IntervalResample>();
    return SubtreeString(plan, node.children()[0]) + "IntervalResample(ts=#" +
           std::to_string(r.ts_) + ", dur=#" + std::to_string(r.dur_) +
           ", width=#" + std::to_string(r.width_) + ", weight=#" +
           std::to_string(r.weight_) + ")\n";
  }
  if (node.Is<IntervalFlatten>()) {
    return SubtreeString(plan, node.children()[0]) +
           IntervalFlattenString(plan, node.Cast<IntervalFlatten>()) + "\n";
  }
  if (node.Is<AggregateStage>()) {
    return SubtreeString(plan, node.children()[0]) +
           AggregateStageString(plan, node.Cast<AggregateStage>()) + "\n";
  }
  if (node.Is<Compute>()) {
    std::string out = "Compute(";
    const auto& compute = node.Cast<Compute>();
    for (size_t i = 0; i < compute.items_.size(); ++i) {
      out +=
          (i ? ", " : "") +
          ExprString(
              compute.items_[i].expr,
              static_cast<uint32_t>(compute.items_[i].expr.nodes.size() - 1)) +
          " -> " + ColumnString(plan, compute.items_[i].output);
    }
    return SubtreeString(plan, node.children()[0]) + out + ")\n";
  }
  if (node.Is<OrderBy>()) {
    return SubtreeString(plan, node.children()[0]) +
           OrderByString(node.Cast<OrderBy>()) + "\n";
  }
  if (node.Is<Distinct>()) {
    return SubtreeString(plan, node.children()[0]) +
           DistinctString(node.Cast<Distinct>()) + "\n";
  }
  if (node.Is<Where>()) {
    return SubtreeString(plan, node.children()[0]) +
           WhereString(node.Cast<Where>()) + "\n";
  }
  if (node.Is<Limit>()) {
    return SubtreeString(plan, node.children()[0]) +
           LimitString(node.Cast<Limit>()) + "\n";
  }
  if (node.Is<LimitPer>()) {
    return SubtreeString(plan, node.children()[0]) +
           LimitPerString(node.Cast<LimitPer>()) + "\n";
  }
  PERFETTO_FATAL("Unknown plan operation");
}

std::string LogicalPlanFormatter::Format(const LogicalPlan& plan) {
  std::string out = SubtreeString(plan, plan.root());
  out += "Output(";
  for (size_t i = 0; i < plan.output().size(); ++i) {
    if (i) {
      out += ", ";
    }
    out += "#" + std::to_string(plan.output()[i].id) + " AS " +
           plan.names().text(plan.output()[i].name);
  }
  return out + ")\n";
}

std::string LogicalPlanToString(const LogicalPlan& plan) {
  return LogicalPlanFormatter::Format(plan);
}

std::string PreparedStatementToString(const PreparedStatement& stmt) {
  return LogicalPlanFormatter::Format(*stmt.plan_);
}

std::string PhysicalPlanToString(const PhysicalPlan& plan) {
  using core::exec::PipelineFormatter;
  std::string out;
  const core::exec::Pipelines& pipelines = plan.pipelines();
  // A pipeline read through a Served source is shown where it is read.
  std::vector<bool> served(pipelines.size());
  auto mark_served = [&](const core::exec::Pipeline& p) {
    if (p.input().Is<core::exec::Served>()) {
      served[static_cast<const core::exec::Served&>(p.input()).id()] = true;
    }
  };
  for (uint32_t i = 0; i < pipelines.size(); ++i) {
    mark_served(
        static_cast<const core::exec::Pipeline&>(*pipelines[i].pipeline));
  }
  mark_served(plan.pipeline());
  for (uint32_t i = 0; i < pipelines.size(); ++i) {
    if (served[i]) {
      continue;
    }
    const auto& side =
        static_cast<const core::exec::Pipeline&>(*pipelines[i].pipeline);
    out += "side: " + PipelineFormatter::Format(side, &pipelines) + "\n";
  }
  return out +
         "main: " + PipelineFormatter::Format(plan.pipeline(), &pipelines);
}

}  // namespace perfetto::trace_processor::pipeline
