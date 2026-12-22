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
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/selection.h"
#include "src/trace_processor/core/exec/tree_number_nodes.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {
namespace {

// What one execution carries between batches: the aggregates' state for each
// node seen.
class AccumulateState : public OperatorState {
 public:
  AccumulateState(Context& c,
                  base::Span<const AggregateFunction* const> functions)
      : OperatorState(c) {
    for (const auto& function : functions) {
      seen.push_back(&NewForRun<SeenBytes>());
      stride += function->state_words();
    }
  }

  // Words of state per node.
  uint32_t stride = 0;

  // The aggregates' state of every node seen.
  // By node, `stride` words apart: each aggregate's state in turn.
  FlexVector<int64_t>& states = NewForRun<FlexVector<int64_t>>();
  // By aggregate: see GroupStates::seen.
  FlexVector<SeenBytes*>& seen = NewForState<FlexVector<SeenBytes*>>();

  // Scratch for one call.
  // The batch's nodes and parents, flattened.
  FlexVector<uint32_t>& node_scratch = NewScratch<FlexVector<uint32_t>>();
  FlexVector<uint32_t>& parent_scratch = NewScratch<FlexVector<uint32_t>>();
  // The edges of the batch's rows with a parent, in row order.
  FlexVector<GroupMerge>& merges = NewScratch<FlexVector<GroupMerge>>();
  AggregateInputLoader& input = NewScratch<AggregateInputLoader>();
  AggregateInputLoader& arg_input = NewScratch<AggregateInputLoader>();
  // The rows kept's results, before they're written at the batch's rows.
  FlexVector<int64_t>& values = NewScratch<FlexVector<int64_t>>();
  BitVector& valid = NewScratch<BitVector>();
};

// The column's values at the rows kept, laid out flat, gathering once unless
// the rows kept are the first ones.
const uint32_t* Flatten(const ColumnView& column,
                        const Selection& selection,
                        FlexVector<uint32_t>* scratch) {
  const auto* data =
      static_cast<const uint32_t*>(column.data()) + column.start();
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

FlexVector<const AggregateFunction*> MakeFunctions(
    const TreeAccumulateSpec& spec) {
  FlexVector<const AggregateFunction*> functions;
  for (const AggregateCall& call : spec.aggregates) {
    functions.push_back(&GetAggregateFunction(call));
  }
  return functions;
}

// Folds a batch of rows along the tree, appending each aggregate's column:
// up adds each node's state into its parent's, rows child first; down adds
// each parent's state into its node's, rows parent first. Either way every
// row's node is complete by the time the batch is done.
bool Accumulate(const TreeAccumulateSpec& spec,
                base::Span<const AggregateFunction* const> functions,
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
  uint32_t stride = s.stride;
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
  uint32_t offset = 0;
  for (uint32_t a = 0; a < functions.size(); ++a) {
    const AggregateFunction& function = *functions[a];
    AggregateInput input;
    input.rows = count;
    if (function.reads_input()) {
      s.input.Load(batch.column(spec.aggregates[a].column), selection, nullptr,
                   count, &input);
    }
    if (const std::optional<uint32_t>& arg = spec.aggregates[a].arg_column) {
      s.arg_input.LoadArgs(batch.column(*arg), selection, nullptr, count,
                           &input);
    }
    GroupStates states{s.states.data() + offset, stride};
    states.pool = spec.aggregates[a].pool;
    offset += function.state_words();
    if (function.tracks_seen()) {
      states.seen = s.seen[a]->For(static_cast<uint32_t>(nodes_needed),
                                   input.valid != nullptr);
    }
    function.Update(input, nodes, states, &overflow);
    function.Combine(s.merges.data(), static_cast<uint32_t>(s.merges.size()),
                     states, &overflow);

    // Written at the batch's rows, as every column of it is.
    if (selection.prefix()) {
      ColumnBuffer buffer =
          FinalizeToBuffer(s.context(), function, states, nodes, count);
      ColumnView view = ResultView(function, buffer);
      batch.AddColumn(view, std::move(buffer));
    } else {
      ColumnBuffer buffer = s.context().TakeBuffer(sizeof(int64_t));
      ColumnChunk& chunk = buffer.chunk();
      chunk.SizeValidity();
      chunk.validity.ClearAllBits();
      s.values.resize(count);
      s.valid.resize(count);
      function.Finalize(states, nodes, count, s.values.data(), &s.valid);
      StoreResults(function, s.values.data(), count);
      const uint16_t* indices = selection.indices();
      const auto* kept = reinterpret_cast<const uint8_t*>(s.values.data());
      auto* to = chunk.Values<uint8_t>();
      size_t width = ValueWidth(function.output());
      for (uint32_t row = 0; row < count; ++row) {
        memcpy(to + indices[row] * width, kept + row * width, width);
        chunk.validity.change(indices[row], s.valid.is_set(row));
      }
      ColumnView view = ResultView(function, buffer);
      batch.AddColumn(view, std::move(buffer));
    }
  }
  if (overflow) {
    s.Fail(base::ErrStatus("TREE ACCUMULATE: integer overflow"));
    return false;
  }
  return true;
}

}  // namespace

TreeAccumulateUp::TreeAccumulateUp(TreeAccumulateSpec spec)
    : spec_(std::move(spec)), functions_(MakeFunctions(spec_)) {}

TreeAccumulateDown::TreeAccumulateDown(TreeAccumulateSpec spec)
    : spec_(std::move(spec)), functions_(MakeFunctions(spec_)) {}

OperatorState* TreeAccumulateUp::MakeState(Context& context) const {
  return context.NewState<AccumulateState>(functions_);
}
OperatorState* TreeAccumulateDown::MakeState(Context& context) const {
  return context.NewState<AccumulateState>(functions_);
}

bool TreeAccumulateUp::Process(RowBatch& batch, OperatorState& state) const {
  return Accumulate(spec_, functions_, /*up=*/true, batch,
                    state.Cast<AccumulateState>());
}

bool TreeAccumulateDown::Process(RowBatch& batch, OperatorState& state) const {
  return Accumulate(spec_, functions_, /*up=*/false, batch,
                    state.Cast<AccumulateState>());
}

}  // namespace perfetto::trace_processor::core::exec
