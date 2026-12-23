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

#include "src/trace_processor/core/exec/tree_accumulate.h"

#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_macros.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/hash_aggregate.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/row_store.h"
#include "src/trace_processor/core/exec/tree_order.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/util/graph.h"

namespace perfetto::trace_processor::core::exec {
namespace {

// What one execution carries between batches: the aggregates' state for each
// node seen.
class AccumulateState : public OperatorState {
 public:
  AccumulateState(Context& c, const AggregateSet& set)
      : OperatorState(c), aggregates(*this, set) {}

  // The aggregates' state of every node seen.
  FlexVector<int64_t>& states = NewForRun<FlexVector<int64_t>>();
  AggregateStates aggregates;

  // Scratch for one call.
  // The batch's nodes and parents, flattened.
  FlexVector<uint32_t>& node_scratch = NewScratch<FlexVector<uint32_t>>();
  FlexVector<uint32_t>& parent_scratch = NewScratch<FlexVector<uint32_t>>();
  // The edges of the batch's rows with a parent, in row order.
  FlexVector<GroupMerge>& merges = NewScratch<FlexVector<GroupMerge>>();
};

// The column's values at the rows kept, laid out flat, gathering once unless
// the rows kept are the first ones.
const uint32_t* Flatten(const ColumnView& column,
                        const Selection& selection,
                        FlexVector<uint32_t>* scratch) {
  const auto* data = column.Values<uint32_t>();
  if (selection.prefix()) {
    return data;
  }
  uint32_t count = selection.size();
  scratch->resize(count);
  uint32_t* out = scratch->data();
  const uint16_t* indices = selection.indices();
  for (uint32_t row = 0; row < count; ++row) {
    out[row] = data[indices[row]];
  }
  return out;
}

// Folds a batch of rows along the tree, appending each aggregate's column:
// up adds each node's state into its parent's, rows child first; down adds
// each parent's state into its node's, rows parent first. Either way every
// row's node is complete by the time the batch is done.
bool Accumulate(const TreeAccumulateSpec& spec,
                const AggregateSet& aggregates,
                bool up,
                RowBatch& batch,
                AccumulateState& s) {
  const ColumnView& node_column = batch.column(spec.node_column);
  const ColumnView& parent_column = batch.column(spec.parent_column);
  // TreeNumberNodes produces these columns.
  PERFETTO_DCHECK(IsFlat<Uint32>(node_column) && !node_column.validity());
  PERFETTO_DCHECK(IsFlat<Uint32>(parent_column) && !parent_column.validity());
  const Selection& selection = batch.selection();
  uint32_t count = batch.size();
  const uint32_t* nodes = Flatten(node_column, selection, &s.node_scratch);
  const uint32_t* parents =
      Flatten(parent_column, selection, &s.parent_scratch);

  // Makes room for every node the batch names, and lists its edges.
  uint32_t stride = aggregates.state_words();
  uint64_t nodes_needed = s.states.size() / std::max(stride, 1u);
  s.merges.clear();
  for (uint32_t row = 0; row < count; ++row) {
    nodes_needed = std::max<uint64_t>(nodes_needed, uint64_t{nodes[row]} + 1);
    if (parents[row] != kNoNode) {
      nodes_needed =
          std::max<uint64_t>(nodes_needed, uint64_t{parents[row]} + 1);
      s.merges.push_back(up ? GroupMerge{parents[row], nodes[row]}
                            : GroupMerge{nodes[row], parents[row]});
    }
  }
  s.states.push_back_multiple(0, nodes_needed * stride - s.states.size());

  bool overflow = false;
  GroupWords words{s.states.data(), stride,
                   static_cast<uint32_t>(nodes_needed)};
  s.aggregates.Update(batch, /*rows=*/nullptr, count, nodes, words,
                      /*reused=*/false, &overflow);
  s.aggregates.Combine(s.merges.span(), words, &overflow);
  s.aggregates.AddResults(nodes, words, /*no_rows=*/false, s.context(), &batch);
  if (overflow) {
    s.Fail(OverflowError("TREE ACCUMULATE"));
    return false;
  }
  return true;
}

}  // namespace

TreeAccumulateUp::TreeAccumulateUp(TreeAccumulateSpec spec)
    : spec_(std::move(spec)), aggregates_(spec_.aggregates) {}

TreeAccumulateDown::TreeAccumulateDown(TreeAccumulateSpec spec)
    : spec_(std::move(spec)), aggregates_(spec_.aggregates) {}

OperatorState* TreeAccumulateUp::MakeState(Context& context) const {
  return context.NewState<AccumulateState>(aggregates_);
}
OperatorState* TreeAccumulateDown::MakeState(Context& context) const {
  return context.NewState<AccumulateState>(aggregates_);
}

bool TreeAccumulateUp::Process(RowBatch& batch, OperatorState& state) const {
  return Accumulate(spec_, aggregates_, /*up=*/true, batch,
                    state.Cast<AccumulateState>());
}

bool TreeAccumulateDown::Process(RowBatch& batch, OperatorState& state) const {
  return Accumulate(spec_, aggregates_, /*up=*/false, batch,
                    state.Cast<AccumulateState>());
}

namespace {

class KeyPathsState : public OperatorState {
 public:
  explicit KeyPathsState(Context& context) : OperatorState(context) {}

  // Numbers the distinct values of the key columns.
  GroupTable& values = NewForRun<GroupTable>();
  // Numbers paths, by their parent's path and their number in `values`.
  base::FlatHashMapV2<uint64_t, uint32_t>& paths =
      NewForRun<base::FlatHashMapV2<uint64_t, uint32_t>>();
  // The path of every node seen.
  FlexVector<uint32_t>& node_paths = NewForRun<FlexVector<uint32_t>>();

  // Each row's number in `values`.
  FlexVector<uint32_t>& row_values = NewScratch<FlexVector<uint32_t>>();
};

}  // namespace

TreeKeyPaths::TreeKeyPaths(TreeKeyPathsSpec spec) : spec_(std::move(spec)) {}

OperatorState* TreeKeyPaths::MakeState(Context& context) const {
  return context.NewState<KeyPathsState>();
}

bool TreeKeyPaths::Process(RowBatch& batch, OperatorState& state) const {
  auto& s = state.Cast<KeyPathsState>();
  const Selection& selection = batch.selection();
  uint32_t count = batch.size();

  s.row_values.resize(count);
  if (std::optional<uint32_t> bad = s.values.FindOrCreate(
          batch, spec_.key_columns, s.row_values.data())) {
    s.Fail(KeyTypeError("TREE KEY PATHS", *bad));
    return false;
  }

  ColumnBuffer path_buffer = s.context().TakeBuffer(sizeof(int64_t));
  int64_t* path_values = path_buffer.chunk().Values<int64_t>();
  ColumnBuffer parent_buffer = s.context().TakeBuffer(sizeof(int64_t));
  ColumnChunk& parent_chunk = parent_buffer.chunk();
  int64_t* parent_values = parent_chunk.Values<int64_t>();
  parent_chunk.SizeValidity();

  FlatColumnReader<uint32_t> nodes(batch, spec_.node_column);
  FlatColumnReader<uint32_t> parents(batch, spec_.parent_column);
  // Nodes are numbered densely, so the batch's largest sizes the paths of
  // nodes once.
  uint32_t max_node = 0;
  for (uint32_t row = 0; row < count; ++row) {
    uint32_t node = 0;
    nodes.Read(row, &node);
    max_node = std::max(max_node, node);
  }
  if (count > 0 && max_node >= s.node_paths.size()) {
    s.node_paths.push_back_multiple(0, max_node + 1 - s.node_paths.size());
  }
  // Rows are parent first, so each row's parent already has its path.
  for (uint32_t row = 0; row < count; ++row) {
    uint32_t node = 0;
    uint32_t parent = kNoNode;
    nodes.Read(row, &node);
    parents.Read(row, &parent);
    uint32_t batch_row = selection[row];

    uint64_t path_key = s.row_values[row];
    bool is_root = parent == kNoNode;
    parent_chunk.validity.change(batch_row, !is_root);
    if (!is_root) {
      PERFETTO_DCHECK(parent < s.node_paths.size());
      uint32_t parent_path = s.node_paths[parent];
      parent_values[batch_row] = parent_path;
      path_key |= (uint64_t{parent_path} + 1) << 32;
    }
    auto next = static_cast<uint32_t>(s.paths.size());
    uint32_t path = *s.paths.Insert(path_key, next).first;
    path_values[batch_row] = path;
    s.node_paths[node] = path;
  }

  batch.AddColumn(ColumnView::Reference(StorageType{Int64{}}, path_values),
                  std::move(path_buffer));
  batch.AddColumn(ColumnView::Reference(StorageType{Int64{}}, parent_values,
                                        &parent_chunk.validity),
                  std::move(parent_buffer));
  return true;
}

namespace {

constexpr uint32_t kNoParent = util::GraphTree::kNoParent;

const char* Name(GraphTreeSpec::Kind kind) {
  switch (kind.index()) {
    case GraphTreeSpec::Kind::GetTypeIndex<GraphTreeSpec::Bfs>():
      return "GRAPH BFS TREE";
    case GraphTreeSpec::Kind::GetTypeIndex<GraphTreeSpec::Dfs>():
      return "GRAPH DFS TREE";
    case GraphTreeSpec::Kind::GetTypeIndex<GraphTreeSpec::Dominator>():
      return "GRAPH DOMINATOR TREE";
    default:
      PERFETTO_FATAL("Unreachable");
  }
}

// Finds a node by its id. Contiguous ids map by subtraction with no lookup
// table, near-dense ids use an array, and sparse ids use a hash map.
class NodeIndex {
 public:
  // Numbers each of `ids` by its place. Returns an id which appears twice, if
  // any.
  std::optional<int64_t> Build(base::Span<const int64_t> ids) {
    count_ = static_cast<uint32_t>(ids.size());
    if (ids.empty()) {
      contiguous_ = true;
      min_ = 0;
      return std::nullopt;
    }
    const int64_t* data = ids.data();
    int64_t min_id = data[0];
    int64_t max_id = data[0];
    bool contiguous = true;
    for (uint32_t i = 1; i < count_; ++i) {
      int64_t id = data[i];
      if (id < min_id) {
        min_id = id;
      } else if (id > max_id) {
        max_id = id;
      }
      contiguous &=
          (static_cast<uint64_t>(id) - static_cast<uint64_t>(data[0])) == i;
    }
    min_ = min_id;
    contiguous_ = contiguous;
    if (contiguous_) {
      return std::nullopt;
    }
    uint64_t span = static_cast<uint64_t>(max_id) - static_cast<uint64_t>(min_);
    dense_ = span < 2 * uint64_t{count_} + 1024;
    if (!dense_) {
      for (uint32_t node = 0; node < count_; ++node) {
        if (!node_of_id_.Insert(data[node], node).second) {
          return data[node];
        }
      }
      return std::nullopt;
    }
    node_of_offset_.assign(span + 1, kNoNode);
    uint32_t* slots = node_of_offset_.data();
    auto min_offset = static_cast<uint64_t>(min_);
    for (uint32_t node = 0; node < count_; ++node) {
      uint32_t& slot = slots[static_cast<uint64_t>(data[node]) - min_offset];
      if (slot != kNoNode) {
        return data[node];
      }
      slot = node;
    }
    return std::nullopt;
  }

  // The node with `id`, or kNoNode.
  PERFETTO_ALWAYS_INLINE uint32_t Find(int64_t id) const {
    if (contiguous_) {
      auto offset = static_cast<uint64_t>(id) - static_cast<uint64_t>(min_);
      return offset < count_ ? static_cast<uint32_t>(offset) : kNoNode;
    }
    if (dense_) {
      auto offset = static_cast<uint64_t>(id) - static_cast<uint64_t>(min_);
      return offset < node_of_offset_.size() ? node_of_offset_[offset]
                                             : kNoNode;
    }
    const uint32_t* node = node_of_id_.Find(id);
    return node ? *node : kNoNode;
  }

  bool contiguous() const { return contiguous_; }
  int64_t min_id() const { return min_; }
  uint32_t count() const { return count_; }

 private:
  bool contiguous_ = false;
  bool dense_ = false;
  int64_t min_ = 0;
  uint32_t count_ = 0;
  FlexVector<uint32_t> node_of_offset_;
  base::FlatHashMapV2<int64_t, uint32_t> node_of_id_;
};

template <typename Fn>
bool ReadIntPairsFast(const RowBatch& batch,
                      uint32_t src_col,
                      uint32_t dst_col,
                      Fn fn) {
  if (!batch.selection().prefix()) {
    return false;
  }
  const ColumnView& from = batch.column(src_col);
  const ColumnView& to = batch.column(dst_col);
  if (from.validity() || to.validity() ||
      !from.kind().Is<ColumnView::FlatColumn>() ||
      !to.kind().Is<ColumnView::FlatColumn>() ||
      from.type().index() != to.type().index()) {
    return false;
  }
  uint32_t n = batch.size();
  switch (from.type().index()) {
    case StorageType::GetTypeIndex<Uint32>(): {
      const auto* s = from.Values<uint32_t>();
      const auto* t = to.Values<uint32_t>();
      fn(s, t, n);
      return true;
    }
    case StorageType::GetTypeIndex<Int32>(): {
      const auto* s = from.Values<int32_t>();
      const auto* t = to.Values<int32_t>();
      fn(s, t, n);
      return true;
    }
    case StorageType::GetTypeIndex<Int64>(): {
      const auto* s = from.Values<int64_t>();
      const auto* t = to.Values<int64_t>();
      fn(s, t, n);
      return true;
    }
    default:
      return false;
  }
}

void ReadNodeIdsFast(const RowBatch& batch,
                     uint32_t col,
                     int64_t* out,
                     bool* ok) {
  const ColumnView& view = batch.column(col);
  uint32_t n = batch.size();
  if (!batch.selection().prefix() || view.validity()) {
    *ok = false;
    return;
  }
  if (view.kind().Is<ColumnView::SequenceColumn>()) {
    uint32_t start = view.start();
    for (uint32_t i = 0; i < n; ++i) {
      out[i] = static_cast<int64_t>(start + i);
    }
    *ok = true;
    return;
  }
  if (!view.kind().Is<ColumnView::FlatColumn>()) {
    *ok = false;
    return;
  }
  if (view.type().Is<Uint32>()) {
    const auto* v = view.Values<uint32_t>();
    for (uint32_t i = 0; i < n; ++i) {
      out[i] = static_cast<int64_t>(v[i]);
    }
    *ok = true;
    return;
  }
  if (view.type().Is<Int64>()) {
    memcpy(out, view.Values<int64_t>(), uint64_t{n} * sizeof(int64_t));
    *ok = true;
    return;
  }
  *ok = false;
}

}  // namespace

struct GraphTree::State : OperatorState {
  struct Tree : util::GraphTree {
    using util::GraphTree::operator=;
    void EndRun(uint64_t) { static_cast<util::GraphTree&>(*this) = {}; }
  };

  State(Context& c, const GraphTreeSpec& spec)
      : OperatorState(c),
        nodes(*this, spec.nodes),
        edges(*this, spec.edges),
        seeds(*this, spec.seeds) {}

  // The inputs, streamed in through the run's Context.
  PipelineUse nodes;
  PipelineUse edges;
  PipelineUse seeds;

  // The inputs, read in full: the retained columns of every node row, in the
  // order they arrived.
  RowBatch& retained = NewForRun<RowBatch>();
  RowStore& rows = NewForRun<RowStore>();
  // Nodes are numbered in the order they arrived, so a node's number is also
  // its row in `rows`.
  FlexVector<int64_t>& id_of_node = NewForRun<FlexVector<int64_t>>();

  // The tree, computed once.
  bool& computed = NewValue<bool>(false);
  Tree& tree = NewForRun<Tree>();
  // By node, its row's place in the output.
  FlexVector<uint32_t>& position = NewForRun<FlexVector<uint32_t>>();

  // The rows served.
  uint32_t& served = NewValue<uint32_t>();
  RowBatch& gathered = NewForRun<RowBatch>();
  FlexVector<uint32_t>& gather_rows = NewScratch<FlexVector<uint32_t>>();
};

GraphTree::GraphTree(GraphTreeSpec spec) : spec_(std::move(spec)) {}

OperatorState* GraphTree::MakeState(Context& context) const {
  return context.NewState<State>(spec_);
}

void GraphTree::Rewind(OperatorState&) const {}

base::Status GraphTree::Build(State& s) const {
  const char* name = Name(spec_.kind);

  while (RowBatch* batch = s.nodes.Next()) {
    uint32_t n = batch->size();
    size_t first = s.id_of_node.size();
    s.id_of_node.resize(first + n);
    int64_t* out = s.id_of_node.data() + first;
    bool fast = false;
    ReadNodeIdsFast(*batch, spec_.node_column, out, &fast);
    if (!fast) {
      FlatColumnReader<int64_t> ids(*batch, spec_.node_column);
      for (uint32_t row = 0; row < n; ++row) {
        if (!ids.Read(row, &out[row])) {
          return base::ErrStatus("%s: a node has no id", name);
        }
      }
    }
    s.retained.Project(*batch, spec_.retained_columns);
    RETURN_IF_ERROR(s.rows.Append(s.retained, s.context()));
  }
  RETURN_IF_ERROR(s.context().error());

  auto node_count = static_cast<uint32_t>(s.id_of_node.size());
  NodeIndex index;
  if (std::optional<int64_t> twice = index.Build(s.id_of_node.span())) {
    return base::ErrStatus("%s: two nodes have the id %" PRId64, name, *twice);
  }

  std::vector<uint32_t> seeds;
  while (RowBatch* batch = s.seeds.Next()) {
    FlatColumnReader<int64_t> ids(*batch, spec_.seed_column);
    uint32_t n = batch->size();
    // Not push_back: a call in the loop would reload the index every row.
    size_t found = seeds.size();
    seeds.resize(found + n);
    uint32_t* out = seeds.data();
    for (uint32_t row = 0; row < n; ++row) {
      int64_t id;
      if (!ids.Read(row, &id)) {
        continue;
      }
      if (uint32_t node = index.Find(id); node != kNoNode) {
        out[found++] = node;
      }
    }
    seeds.resize(found);
  }
  RETURN_IF_ERROR(s.context().error());

  // A dominator tree has one root, so it grows from an extra node with an
  // edge to every seed.
  bool dominator = spec_.kind.Is<GraphTreeSpec::Dominator>();
  uint32_t graph_nodes = node_count + (dominator ? 1 : 0);
  std::vector<uint32_t> sources;
  std::vector<uint32_t> targets;
  while (RowBatch* batch = s.edges.Next()) {
    uint32_t n = batch->size();
    size_t found = sources.size();
    sources.resize(found + n);
    targets.resize(found + n);
    uint32_t* source_out = sources.data();
    uint32_t* target_out = targets.data();
    bool handled = ReadIntPairsFast(
        *batch, spec_.source_column, spec_.target_column,
        [&](const auto* from_data, const auto* to_data, uint32_t count) {
          if (index.contiguous()) {
            auto min_id = static_cast<uint64_t>(index.min_id());
            uint32_t node_cap = index.count();
            for (uint32_t row = 0; row < count; ++row) {
              uint64_t src_off =
                  static_cast<uint64_t>(int64_t{from_data[row]}) - min_id;
              uint64_t dst_off =
                  static_cast<uint64_t>(int64_t{to_data[row]}) - min_id;
              if (src_off < node_cap && dst_off < node_cap) {
                source_out[found] = static_cast<uint32_t>(src_off);
                target_out[found++] = static_cast<uint32_t>(dst_off);
              }
            }
          } else {
            for (uint32_t row = 0; row < count; ++row) {
              uint32_t source_node = index.Find(int64_t{from_data[row]});
              uint32_t target_node = index.Find(int64_t{to_data[row]});
              if (source_node != kNoNode && target_node != kNoNode) {
                source_out[found] = source_node;
                target_out[found++] = target_node;
              }
            }
          }
        });
    if (!handled) {
      FlatColumnReader<int64_t> from(*batch, spec_.source_column);
      FlatColumnReader<int64_t> to(*batch, spec_.target_column);
      for (uint32_t row = 0; row < n; ++row) {
        int64_t source;
        int64_t target;
        if (!from.Read(row, &source) || !to.Read(row, &target)) {
          continue;
        }
        uint32_t source_node = index.Find(source);
        uint32_t target_node = index.Find(target);
        if (source_node != kNoNode && target_node != kNoNode) {
          source_out[found] = source_node;
          target_out[found++] = target_node;
        }
      }
    }
    sources.resize(found);
    targets.resize(found);
  }
  RETURN_IF_ERROR(s.context().error());
  if (dominator) {
    for (uint32_t seed : seeds) {
      sources.push_back(node_count);
      targets.push_back(seed);
    }
  }

  util::Digraph graph = util::Digraph::FromEdges(graph_nodes, sources, targets);

  if (spec_.target_order != GraphTreeSpec::TargetOrder::kNone) {
    bool asc = spec_.target_order == GraphTreeSpec::TargetOrder::kAscending;
    bool contiguous = index.contiguous();
    const int64_t* ids = s.id_of_node.data();
    uint32_t* adj = graph.targets.data();
    auto before = [&](uint32_t a, uint32_t b) {
      if (contiguous) {
        return asc ? (a < b) : (a > b);
      }
      return asc ? (ids[a] < ids[b]) : (ids[a] > ids[b]);
    };
    for (uint32_t u = 0; u < node_count; ++u) {
      uint32_t begin = graph.offsets[u];
      uint32_t end = graph.offsets[u + 1];
      uint32_t len = end - begin;
      if (len <= 1) {
        continue;
      }
      if (len == 2) {
        if (before(adj[begin + 1], adj[begin])) {
          std::swap(adj[begin], adj[begin + 1]);
        }
        continue;
      }
      std::sort(adj + begin, adj + end, before);
    }
  }

  switch (spec_.kind.index()) {
    case GraphTreeSpec::Kind::GetTypeIndex<GraphTreeSpec::Bfs>():
      s.tree = util::BreadthFirstSearch(graph, seeds);
      break;
    case GraphTreeSpec::Kind::GetTypeIndex<GraphTreeSpec::Dfs>():
      s.tree = util::DepthFirstSearch(graph, seeds);
      break;
    case GraphTreeSpec::Kind::GetTypeIndex<GraphTreeSpec::Dominator>():
      s.tree = util::DominatorTree(graph, node_count);
      s.tree.order.erase(s.tree.order.begin());
      s.tree.parent.pop_back();
      for (uint32_t node : s.tree.order) {
        if (s.tree.parent[node] == node_count) {
          s.tree.parent[node] = kNoParent;
        }
      }
      break;
    default:
      PERFETTO_FATAL("Unreachable");
  }

  s.position.clear();
  s.position.push_back_multiple(kNoNode, node_count);
  for (uint32_t i = 0; i < s.tree.order.size(); ++i) {
    s.position[s.tree.order[i]] = i;
  }
  return base::OkStatus();
}

bool GraphTree::GetData(RowBatch& out, OperatorState& state) const {
  State& s = state.Cast<State>();
  if (!s.computed) {
    s.Fail(Build(s));
    if (s.failed()) {
      return false;
    }
    s.computed = true;
  }

  auto total = static_cast<uint32_t>(s.tree.order.size());
  uint32_t count = std::min(total - s.served, kMaxBatchRows);
  out.Reset();
  if (count == 0) {
    return false;
  }

  ColumnBuffer parent_ids = s.context().TakeBuffer(sizeof(int64_t));
  ColumnBuffer numbers = s.context().TakeBuffer(sizeof(uint32_t));
  ColumnBuffer parent_numbers = s.context().TakeBuffer(sizeof(uint32_t));
  ColumnChunk& parent_id_chunk = parent_ids.chunk();
  auto* parent_id = parent_id_chunk.Values<int64_t>();
  parent_id_chunk.validity.resize(kMaxBatchRows);
  auto* number = numbers.chunk().Values<uint32_t>();
  auto* parent_number = parent_numbers.chunk().Values<uint32_t>();
  s.gather_rows.resize(count);
  uint32_t served = s.served;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t node = s.tree.order[served + i];
    uint32_t parent = s.tree.parent[node];
    s.gather_rows[i] = node;
    number[i] = served + i;
    bool root = parent == kNoParent;
    parent_id[i] = root ? 0 : s.id_of_node[parent];
    parent_id_chunk.validity.change(i, !root);
    parent_number[i] = root ? kNoNode : s.position[parent];
  }
  s.served += count;

  const uint32_t* rows = s.gather_rows.data();
  s.rows.Gather(&s.gathered, {rows, rows + count}, s.context());
  out.AddColumns(s.gathered);
  out.AddColumn(ColumnView::Reference(StorageType{Int64{}}, parent_id,
                                      &parent_id_chunk.validity),
                std::move(parent_ids));
  out.AddColumn(ColumnView::Reference(StorageType{Uint32{}}, number),
                std::move(numbers));
  out.AddColumn(ColumnView::Reference(StorageType{Uint32{}}, parent_number),
                std::move(parent_numbers));
  out.SetRowCount(count);
  return true;
}

}  // namespace perfetto::trace_processor::core::exec
