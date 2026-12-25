/*
 * Copyright (C) 2020 The Android Open Source Project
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

#include "src/trace_processor/plugins/connected_flow/connected_flow.h"

#include <cinttypes>
#include <cstdint>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/trace_processor/basic_types.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/core/plugin/plugin.h"
#include "src/trace_processor/core/plugin/registration.h"
#include "src/trace_processor/perfetto_sql/engine/perfetto_sql_connection.h"
#include "src/trace_processor/plugins/ancestor/ancestor.h"
#include "src/trace_processor/plugins/ancestor/ancestor_impl.h"
#include "src/trace_processor/plugins/connected_flow/connected_flow_impl.h"
#include "src/trace_processor/plugins/connected_flow/tables_py.h"
#include "src/trace_processor/plugins/descendant/descendant.h"
#include "src/trace_processor/plugins/descendant/descendant_impl.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/flow_tables_py.h"
#include "src/trace_processor/tables/slice_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace perfetto::trace_processor {

namespace {

enum FlowVisitMode : uint8_t {
  VISIT_INCOMING = 1 << 0,
  VISIT_OUTGOING = 1 << 1,
  VISIT_INCOMING_AND_OUTGOING = VISIT_INCOMING | VISIT_OUTGOING,
};

enum RelativesVisitMode : uint8_t {
  VISIT_NO_RELATIVES = 0,
  VISIT_ANCESTORS = 1 << 0,
  VISIT_DESCENDANTS = 1 << 1,
  VISIT_ALL_RELATIVES = VISIT_ANCESTORS | VISIT_DESCENDANTS,
};

class BFS {
 public:
  BFS(const FlowGraph& flow_graph,
      tables::SliceTable::ConstCursor& slice_parent_cursor,
      Descendant::SliceCursors& descendant_cursors)
      : flow_graph_(flow_graph),
        slice_parent_cursor_(slice_parent_cursor),
        descendant_cursors_(descendant_cursors) {}

  std::vector<uint32_t> TakeResultingFlows() && {
    return std::move(flow_indices_);
  }

  BFS& Start(SliceId start_id) {
    slices_to_visit_.emplace(start_id, VisitType::START);
    known_slices_.insert(start_id);
    return *this;
  }

  void VisitAll(FlowVisitMode visit_flow, RelativesVisitMode visit_relatives) {
    while (!slices_to_visit_.empty()) {
      SliceId slice_id = slices_to_visit_.front().first;
      VisitType visit_type = slices_to_visit_.front().second;
      slices_to_visit_.pop();

      if (visit_type != VisitType::VIA_RELATIVE) {
        GoToRelatives(slice_id, visit_relatives);
      }

      if ((visit_flow & VISIT_INCOMING) &&
          visit_type != VisitType::VIA_OUTGOING_FLOW) {
        GoByFlow(slice_id, FlowDirection::INCOMING);
      }
      if ((visit_flow & VISIT_OUTGOING) &&
          visit_type != VisitType::VIA_INCOMING_FLOW) {
        GoByFlow(slice_id, FlowDirection::OUTGOING);
      }
    }
  }

  BFS& GoToRelatives(SliceId slice_id, RelativesVisitMode visit_relatives) {
    if (visit_relatives & VISIT_ANCESTORS) {
      relative_ids_.clear();
      Ancestor::GetAncestorSliceIds(slice_parent_cursor_, slice_id,
                                    &relative_ids_);
      GoToRelativesImpl(relative_ids_);
    }
    if (visit_relatives & VISIT_DESCENDANTS) {
      relative_ids_.clear();
      Descendant::GetDescendantSliceIds(descendant_cursors_, slice_id,
                                        &relative_ids_);
      GoToRelativesImpl(relative_ids_);
    }
    return *this;
  }

 private:
  enum class FlowDirection : uint8_t {
    INCOMING,
    OUTGOING,
  };
  enum class VisitType : uint8_t {
    START,
    VIA_INCOMING_FLOW,
    VIA_OUTGOING_FLOW,
    VIA_RELATIVE,
  };

  void GoByFlow(SliceId slice_id, FlowDirection flow_direction) {
    PERFETTO_DCHECK(known_slices_.count(slice_id) != 0);

    const auto& flow_map = flow_direction == FlowDirection::OUTGOING
                               ? flow_graph_.outgoing_flows
                               : flow_graph_.incoming_flows;
    auto* flows = flow_map.Find(slice_id);
    if (!flows) {
      return;
    }

    for (uint32_t idx : *flows) {
      flow_indices_.push_back(idx);

      const FlowGraph::Edge& edge = flow_graph_.edges[idx];
      SliceId next_slice_id = flow_direction == FlowDirection::OUTGOING
                                  ? edge.slice_in
                                  : edge.slice_out;
      if (known_slices_.count(next_slice_id)) {
        continue;
      }

      known_slices_.insert(next_slice_id);
      slices_to_visit_.emplace(next_slice_id,
                               flow_direction == FlowDirection::INCOMING
                                   ? VisitType::VIA_INCOMING_FLOW
                                   : VisitType::VIA_OUTGOING_FLOW);
    }
  }

  void GoToRelativesImpl(const std::vector<SliceId>& ids) {
    for (SliceId relative_slice_id : ids) {
      if (known_slices_.count(relative_slice_id)) {
        continue;
      }
      known_slices_.insert(relative_slice_id);
      slices_to_visit_.emplace(relative_slice_id, VisitType::VIA_RELATIVE);
    }
  }

  const FlowGraph& flow_graph_;
  tables::SliceTable::ConstCursor& slice_parent_cursor_;
  Descendant::SliceCursors& descendant_cursors_;

  std::queue<std::pair<SliceId, VisitType>> slices_to_visit_;
  std::unordered_set<SliceId> known_slices_;
  std::vector<uint32_t> flow_indices_;
  std::vector<SliceId> relative_ids_;
};

}  // namespace

ConnectedFlow::Cursor::Cursor(Mode mode,
                              StringPool* pool,
                              const core::exec::Scannable& slice_table,
                              const core::exec::Scannable& flow_table)
    : mode_(mode),
      table_(pool),
      flow_cursor_(tables::FlowTable::CreateCursor(
          flow_table,
          {},
          {},
          {tables::FlowTable::ColumnIndex::slice_out,
           tables::FlowTable::ColumnIndex::slice_in,
           tables::FlowTable::ColumnIndex::trace_id,
           tables::FlowTable::ColumnIndex::arg_set_id})),
      slice_parent_cursor_(Ancestor::MakeSliceParentCursor(slice_table)),
      descendant_cursors_(slice_table) {}

bool ConnectedFlow::Cursor::Run(const std::vector<SqlValue>& arguments) {
  PERFETTO_DCHECK(arguments.size() == 1);

  table_.Clear();

  if (arguments[0].type == SqlValue::Type::kNull) {
    return OnSuccess(&table_.dataframe());
  }
  if (arguments[0].type != SqlValue::Type::kLong) {
    return OnFailure(base::ErrStatus("start id should be an integer."));
  }

  int64_t start_val = arguments[0].AsLong();
  if (start_val < 0) {
    return OnFailure(base::ErrStatus("invalid slice id %" PRId64, start_val));
  }
  slice_parent_cursor_.SetFilterValueUnchecked(0, start_val);
  slice_parent_cursor_.Execute();
  if (slice_parent_cursor_.Eof()) {
    return OnFailure(base::ErrStatus("invalid slice id %" PRId64, start_val));
  }
  SliceId start_id(static_cast<uint32_t>(start_val));

  FlowGraph graph = cached_flow_graph_.has_value()
                        ? std::move(cached_flow_graph_).value()
                        : FlowGraph::Build(flow_cursor_);

  BFS bfs(graph, slice_parent_cursor_, descendant_cursors_);
  switch (mode_) {
    case Mode::kDirectlyConnectedFlow:
      bfs.Start(start_id).VisitAll(VISIT_INCOMING_AND_OUTGOING,
                                   VISIT_NO_RELATIVES);
      break;
    case Mode::kFollowingFlow:
      bfs.Start(start_id).VisitAll(VISIT_OUTGOING, VISIT_DESCENDANTS);
      break;
    case Mode::kPrecedingFlow:
      bfs.Start(start_id).VisitAll(VISIT_INCOMING, VISIT_ANCESTORS);
      break;
  }
  std::vector<uint32_t> result_indices = std::move(bfs).TakeResultingFlows();
  for (uint32_t idx : result_indices) {
    const FlowGraph::Edge& edge = graph.edges[idx];
    table_.Insert(tables::ConnectedFlowTable::Row{
        edge.slice_out,
        edge.slice_in,
        edge.trace_id,
        edge.arg_set_id,
    });
  }

  if (flow_cursor_.scannable()->is_immutable()) {
    cached_flow_graph_ = std::move(graph);
  }

  return OnSuccess(&table_.dataframe());
}

ConnectedFlow::ConnectedFlow(Mode mode,
                             StringPool* pool,
                             const PerfettoSqlConnection* conn)
    : mode_(mode), pool_(pool), conn_(conn) {}

ConnectedFlow::~ConnectedFlow() = default;

std::unique_ptr<StaticTableFunction::Cursor> ConnectedFlow::MakeCursor() {
  return std::make_unique<Cursor>(
      mode_, pool_, conn_->GetScannable(tables::SliceTable::Name()),
      conn_->GetScannable(tables::FlowTable::Name()));
}

dataframe::DataframeSpec ConnectedFlow::CreateSpec() {
  return tables::ConnectedFlowTable::kSpec.ToUntypedDataframeSpec();
}

std::string ConnectedFlow::TableName() {
  switch (mode_) {
    case Mode::kDirectlyConnectedFlow:
      return "directly_connected_flow";
    case Mode::kFollowingFlow:
      return "following_flow";
    case Mode::kPrecedingFlow:
      return "preceding_flow";
  }
  PERFETTO_FATAL("Unexpected ConnectedFlowType");
}

uint32_t ConnectedFlow::GetArgumentCount() const {
  return 1;
}

namespace connected_flow {
namespace {

class ConnectedFlowPlugin : public Plugin<ConnectedFlowPlugin,
                                          ancestor::AncestorPlugin,
                                          descendant::DescendantPlugin> {
 public:
  ~ConnectedFlowPlugin() override;

  void RegisterStaticTableFunctions(
      PerfettoSqlConnection* connection,
      std::vector<std::unique_ptr<StaticTableFunction>>& fns) override {
    StringPool* pool = trace_context_->storage->mutable_string_pool();
    fns.emplace_back(std::make_unique<ConnectedFlow>(
        ConnectedFlow::Mode::kDirectlyConnectedFlow, pool, connection));
    fns.emplace_back(std::make_unique<ConnectedFlow>(
        ConnectedFlow::Mode::kPrecedingFlow, pool, connection));
    fns.emplace_back(std::make_unique<ConnectedFlow>(
        ConnectedFlow::Mode::kFollowingFlow, pool, connection));
  }
};

ConnectedFlowPlugin::~ConnectedFlowPlugin() = default;

}  // namespace

void RegisterPlugin() {
  static PluginRegistration reg(
      []() -> std::unique_ptr<PluginBase> {
        return std::make_unique<ConnectedFlowPlugin>();
      },
      ConnectedFlowPlugin::kPluginId, ConnectedFlowPlugin::kDepIds.data(),
      ConnectedFlowPlugin::kDepIds.size());
  base::ignore_result(reg);
}

}  // namespace connected_flow
}  // namespace perfetto::trace_processor
