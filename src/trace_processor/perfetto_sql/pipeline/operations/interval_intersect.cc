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

#include "src/trace_processor/perfetto_sql/pipeline/operations/interval_intersect.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_utils.h"
#include "src/perfetto_sql/syntaqlite/syntaqlite_perfetto.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/interval_intersect.h"
#include "src/trace_processor/core/exec/interval_lanes.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/perfetto_sql/pipeline/compiler.h"
#include "src/trace_processor/perfetto_sql/pipeline/operations/scan.h"
#include "src/trace_processor/perfetto_sql/pipeline/physical_plan.h"
#include "src/trace_processor/perfetto_sql/pipeline/plan_serialization.h"

namespace perfetto::trace_processor::pipeline {
namespace ex = core::exec;

constexpr OperationRegistration IntervalIntersect::kRegistration{
    SYNTAQLITE_NODE_PERFETTO_INTERVAL_INTERSECTION, &BuildPlan,
    OperationRegistration::Encoding{2, &MakeOperation<IntervalIntersect>}};

base::Status IntervalIntersect::BuildPlan(Compiler* c, uint32_t node) {
  c->SetOperation("INTERVAL INTERSECTION");
  const auto* n =
      Node<SyntaqlitePerfettoIntervalIntersection>(c->parser(), node);
  const auto* list =
      Node<SyntaqlitePerfettoPipeSourceList>(c->parser(), n->operands);
  uint32_t count = syntaqlite_list_count(list);
  if (count < 2) {
    return c->Expected(node, "at least two relations to intersect");
  }
  const SyntaqlitePerfettoPerColumnList* per =
      syntaqlite_node_is_present(n->per)
          ? Node<SyntaqlitePerfettoPerColumnList>(c->parser(), n->per)
          : nullptr;
  // A PER column listed again adds nothing to the grouping.
  std::vector<std::pair<NameId, uint32_t>> per_columns;
  for (uint32_t k = 0; per && k < syntaqlite_list_count(per); k++) {
    uint32_t col_id = syntaqlite_list_child_id(per, k);
    NameId name =
        c->Name(Node<SyntaqlitePerfettoPerColumn>(c->parser(), col_id)->name);
    if (std::none_of(per_columns.begin(), per_columns.end(),
                     [&](const auto& p) { return c->Same(p.first, name); })) {
      per_columns.emplace_back(name, col_id);
    }
  }

  NameId ts_name = c->Name("ts");
  NameId dur_name = c->Name("dur");

  std::vector<Builder::IntervalOperand> operands;
  struct OperandScope {
    NameId alias;
    uint32_t source_id;
    std::vector<NamedColumn> columns;
  };
  std::vector<OperandScope> scopes;
  for (uint32_t i = 0; i < count; i++) {
    uint32_t source_id = syntaqlite_list_child_id(list, i);
    const auto* source =
        Node<SyntaqlitePerfettoPipeSource>(c->parser(), source_id);
    std::optional<NameId> alias = Scan::SourceQualifier(c, *source);
    if (!alias) {
      return c->Expected(source_id,
                         "an alias for the relation, as in `(...) AS x`");
    }
    if (std::any_of(scopes.begin(), scopes.end(), [&](const OperandScope& s) {
          return c->Same(s.alias, *alias);
        })) {
      return c->Expected(source_id, "a different alias for each relation");
    }
    ASSIGN_OR_RETURN(Builder::ScanResult relation,
                     Scan::BuildRelation(c, source_id));
    std::optional<ColumnId> ts = c->FindColumn(relation.columns, ts_name);
    std::optional<ColumnId> dur = c->FindColumn(relation.columns, dur_name);
    if (!ts || !dur) {
      return c->Expected(source_id, c->Text(*alias) + " to have a " +
                                        (ts ? "dur" : "ts") + " column");
    }
    Builder::IntervalOperand operand;
    operand.relation = relation.relation;
    operand.ts = *ts;
    operand.dur = *dur;
    for (const auto& [name, col_id] : per_columns) {
      std::optional<ColumnId> key = c->FindColumn(relation.columns, name);
      if (!key) {
        return c->Expected(col_id, c->Text(*alias) + " to have a " +
                                       c->Text(name) + " column");
      }
      operand.keys.push_back(*key);
    }
    operand.carried.reserve(relation.columns.size());
    for (const NamedColumn& column : relation.columns) {
      operand.carried.push_back(column.id);
    }
    operands.push_back(std::move(operand));
    scopes.push_back({*alias, source_id, std::move(relation.columns)});
  }

  auto built = c->builder().IntervalIntersect(operands);
  c->SetRoot(built.relation);
  c->Append({ts_name, built.ts}, node);
  c->Append({dur_name, built.dur}, node);
  // Every operand column is carried, reachable through the operand's alias
  // and, for most, by its bare name too. The region's ts and dur are what
  // a bare ts and dur mean, so an operand's own are found only through its
  // alias. A PER column holds the same value in every operand, so only the
  // first operand's is found by its bare name.
  for (uint32_t i = 0; i < scopes.size(); ++i) {
    const OperandScope& s = scopes[i];
    const Builder::IntervalOperand& op = operands[i];
    size_t first = c->row().size();
    for (const NamedColumn& column : s.columns) {
      bool is_key =
          std::find(op.keys.begin(), op.keys.end(), column.id) != op.keys.end();
      bool is_bound = column.id == op.ts || column.id == op.dur;
      c->Append(column, s.source_id,
                /*qualified_only=*/is_bound || (is_key && i != 0));
    }
    c->AddAlias(s.alias, first);
  }
  return base::OkStatus();
}

std::optional<uint32_t> IntervalIntersect::Prune(std::vector<bool>* needed) {
  // An intersection passes on only the operand columns used after it, but
  // reads each operand's bounds and partition columns to find the regions.
  auto& isect = *this;
  for (IntervalIntersect::Operand& operand : isect.operands_) {
    auto& carried = operand.carried;
    carried.erase(std::remove_if(carried.begin(), carried.end(),
                                 [&](ColumnId id) { return !(*needed)[id]; }),
                  carried.end());
  }
  for (const IntervalIntersect::Operand& operand : isect.operands_) {
    (*needed)[operand.ts] = true;
    (*needed)[operand.dur] = true;
    for (ColumnId key : operand.keys) {
      (*needed)[key] = true;
    }
  }
  return std::nullopt;
}

InputNeeds IntervalIntersect::Needs(uint32_t input) const {
  const Operand& operand = operands_[input];
  return IntervalLaneNeeds(operand.ts, operand.dur, operand.keys);
}

std::vector<std::vector<InputColumn>> IntervalIntersect::CommonTypes() const {
  // Keys are compared across operands, so each key must have the same type in
  // all of them.
  std::vector<std::vector<InputColumn>> common;
  size_t key_count = operands_.empty() ? 0 : operands_[0].keys.size();
  for (size_t k = 0; k < key_count; ++k) {
    std::vector<InputColumn> same;
    for (uint32_t i = 0; i < operands_.size(); ++i) {
      same.push_back({i, operands_[i].keys[k]});
    }
    common.push_back(std::move(same));
  }
  return common;
}

OutputProperties IntervalIntersect::Derive(DeriveContext& c) const {
  // The region's bounds come first, then each operand's carried columns in
  // turn.
  OutputProperties out;
  out.columns.push_back(c.ColumnOf(ts_));
  out.columns.push_back(c.ColumnOf(dur_));
  for (const Operand& operand : operands_) {
    for (ColumnId id : operand.carried) {
      out.columns.push_back(c.ColumnOf(id));
    }
  }
  // The output is grouped by the keys, if every key is carried to the output by
  // some operand.
  size_t key_count = operands_.empty() ? 0 : operands_[0].keys.size();
  std::vector<ColumnId> carried_keys;
  for (size_t k = 0; k < key_count; ++k) {
    for (const Operand& operand : operands_) {
      const auto& carried = operand.carried;
      if (std::find(carried.begin(), carried.end(), operand.keys[k]) !=
          carried.end()) {
        carried_keys.push_back(operand.keys[k]);
        break;
      }
    }
  }
  if (key_count > 0 && carried_keys.size() == key_count) {
    out.arrangements.push_back({carried_keys, {}});
  }
  return out;
}

void IntervalIntersect::Lower(Lowering* c, const PlanNode& node) const {
  PERFETTO_DCHECK(!c->has_source());
  PERFETTO_DCHECK(operands_.size() == node.children().size());
  // Each operand is read from its own side pipeline.
  std::vector<ex::CollectedInputSpec> inputs;
  for (uint32_t i = 0; i < operands_.size(); i++) {
    const Operand& operand = operands_[i];
    Lowering& side = c->AddSidePipeline();
    side.LowerInput(node, i);
    ex::CollectedInputSpec lowered;
    lowered.lanes =
        side.QueryIntervalLanes(operand.ts, operand.dur, operand.keys);
    for (ColumnId id : operand.carried) {
      lowered.retained_columns.push_back(side.QueryPosition(id));
    }
    lowered.pipeline = side.FinishSide();
    inputs.push_back(std::move(lowered));
  }
  c->SetSource(c->New<ex::IntervalIntersect>(std::move(inputs)));
}

const OperationRegistration& IntervalIntersect::registration() const {
  return kRegistration;
}

void IntervalIntersect::Serialize(PlanCodec& c) {
  c.Pod(&ts_);
  c.Pod(&dur_);
  operands_.resize(c.Count(operands_.size()));
  PERFETTO_NO_VECTORIZE_LOOP
  for (Operand& operand : operands_) {
    c.Pod(&operand.ts);
    c.Pod(&operand.dur);
    c.Vec(&operand.keys);
    c.Vec(&operand.carried);
  }
}

}  // namespace perfetto::trace_processor::pipeline
