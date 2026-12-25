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

#ifndef SRC_TRACE_PROCESSOR_PLUGINS_CONNECTED_FLOW_CONNECTED_FLOW_IMPL_H_
#define SRC_TRACE_PROCESSOR_PLUGINS_CONNECTED_FLOW_CONNECTED_FLOW_IMPL_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/trace_processor/basic_types.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/core/plugin/registration.h"
#include "src/trace_processor/plugins/connected_flow/tables_py.h"
#include "src/trace_processor/plugins/descendant/descendant_impl.h"
#include "src/trace_processor/tables/flow_tables_py.h"
#include "src/trace_processor/tables/slice_tables_py.h"

namespace perfetto::trace_processor {

class PerfettoSqlConnection;

// Represents the flow graph with pre-computed adjacency lists.
struct FlowGraph {
  struct Edge {
    tables::SliceTable::Id slice_out;
    tables::SliceTable::Id slice_in;
    std::optional<int64_t> trace_id;
    std::optional<uint32_t> arg_set_id;
  };

  std::vector<Edge> edges;
  base::FlatHashMap<tables::SliceTable::Id, std::vector<uint32_t>>
      outgoing_flows;
  base::FlatHashMap<tables::SliceTable::Id, std::vector<uint32_t>>
      incoming_flows;

  static FlowGraph Build(tables::FlowTable::ConstCursor& cursor) {
    FlowGraph graph;
    for (cursor.Execute(); !cursor.Eof(); cursor.Next()) {
      auto idx = static_cast<uint32_t>(graph.edges.size());
      tables::SliceTable::Id out = cursor.slice_out();
      tables::SliceTable::Id in = cursor.slice_in();
      graph.edges.push_back({out, in, cursor.trace_id(), cursor.arg_set_id()});
      graph.outgoing_flows[out].push_back(idx);
      graph.incoming_flows[in].push_back(idx);
    }
    return graph;
  }
};

// Implementation of tables:
// - DIRECTLY_CONNECTED_FLOW
// - PRECEDING_FLOW
// - FOLLOWING_FLOW
class ConnectedFlow : public StaticTableFunction {
 public:
  enum class Mode : uint8_t {
    kDirectlyConnectedFlow,
    kPrecedingFlow,
    kFollowingFlow,
  };

  class Cursor : public StaticTableFunction::Cursor {
   public:
    Cursor(Mode mode,
           StringPool* pool,
           const core::exec::Scannable& slice_table,
           const core::exec::Scannable& flow_table);
    bool Run(const std::vector<SqlValue>& arguments) override;

   private:
    Mode mode_;
    tables::ConnectedFlowTable table_;
    tables::FlowTable::ConstCursor flow_cursor_;
    tables::SliceTable::ConstCursor slice_parent_cursor_;
    Descendant::SliceCursors descendant_cursors_;
    std::optional<FlowGraph> cached_flow_graph_;
  };

  ConnectedFlow(Mode mode, StringPool* pool, const PerfettoSqlConnection* conn);
  ~ConnectedFlow() override;

  std::unique_ptr<StaticTableFunction::Cursor> MakeCursor() override;
  dataframe::DataframeSpec CreateSpec() override;
  std::string TableName() override;
  uint32_t GetArgumentCount() const override;

 private:
  Mode mode_;
  StringPool* pool_ = nullptr;
  const PerfettoSqlConnection* conn_ = nullptr;
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_PLUGINS_CONNECTED_FLOW_CONNECTED_FLOW_IMPL_H_
