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

#include "src/trace_processor/core/exec/tree_order.h"

#include <algorithm>
#include <cstdint>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {
namespace {

// Reads a column of any width into one key per row. The type is dispatched on
// once per batch, so the loop itself has no per-row dispatch.
Variant AsKey(uint32_t v) {
  return Variant::Int64(v);
}
Variant AsKey(int32_t v) {
  return Variant::Int64(v);
}
Variant AsKey(int64_t v) {
  return Variant::Int64(v);
}
Variant AsKey(StringPool::Id v) {
  return Variant::String(v);
}

template <typename T>
void KeysOf(const ColumnView& column,
            const Selection& selection,
            Variant* keys) {
  const T* data = column.Values<T>();
  uint32_t count = selection.size();
  if (selection.prefix()) {
    for (uint32_t i = 0; i < count; ++i) {
      keys[i] = AsKey(data[i]);
    }
    return;
  }
  const uint16_t* indices = selection.indices();
  for (uint32_t i = 0; i < count; ++i) {
    keys[i] = AsKey(data[indices[i]]);
  }
}

void SequenceKeys(const ColumnView& column,
                  const Selection& selection,
                  Variant* keys) {
  uint32_t start = column.start();
  uint32_t count = selection.size();
  Selection::Local rows = selection.local();
  for (uint32_t i = 0; i < count; ++i) {
    keys[i] = Variant::Int64(start + rows[i]);
  }
}

// Reads a column of any type into one Variant per row. A null row is only
// allowed where `nullable`.
base::Status ReadKeys(const ColumnView& column,
                      const Selection& selection,
                      bool nullable,
                      FlexVector<Variant>* out) {
  uint32_t count = selection.size();
  out->resize(count);
  Variant* keys = out->data();
  // Locals: the keys written could otherwise alias them.
  uint32_t start = column.start();
  Selection::Local rows = selection.local();
  if (column.kind().Is<ColumnView::VariantColumn>()) {
    const auto* cells = column.Values<Variant>();
    for (uint32_t i = 0; i < count; ++i) {
      const Variant& cell = cells[rows[i]];
      if (cell.type.Is<Double>()) {
        return base::ErrStatus("an id cannot be a float");
      }
      if (cell.type.Is<Null>() && !nullable) {
        return base::ErrStatus("a row has no id");
      }
      keys[i] = cell;
    }
    return base::OkStatus();
  }

  StorageType type = column.type();
  if (column.kind().Is<ColumnView::SequenceColumn>()) {
    SequenceKeys(column, selection, keys);
  } else if (type.Is<Uint32>()) {
    KeysOf<uint32_t>(column, selection, keys);
  } else if (type.Is<Int32>()) {
    KeysOf<int32_t>(column, selection, keys);
  } else if (type.Is<Int64>()) {
    KeysOf<int64_t>(column, selection, keys);
  } else if (type.Is<String>()) {
    KeysOf<StringPool::Id>(column, selection, keys);
  } else {
    return base::ErrStatus("an id cannot be a float");
  }
  const BitVector* validity = column.validity();
  if (!validity) {
    return base::OkStatus();
  }
  // A column can carry a validity bitvector without any row being null, so
  // check whether a row is actually null rather than whether it could be.
  for (uint32_t i = 0; i < count; ++i) {
    if (validity->is_set(start + rows[i])) {
      continue;
    }
    if (!nullable) {
      return base::ErrStatus("a row has no id");
    }
    keys[i] = Variant::Null();
  }
  return base::OkStatus();
}

constexpr uint32_t kMaxDenseId = 4u * 1024u * 1024u;

bool IsSupportedIntColumn(const ColumnView& col) {
  if (col.kind().Is<ColumnView::VariantColumn>()) {
    return false;
  }
  if (col.kind().Is<ColumnView::SequenceColumn>()) {
    return true;
  }
  if (!col.kind().Is<ColumnView::FlatColumn>()) {
    return false;
  }
  StorageType t = col.type();
  return t.Is<Uint32>() || t.Is<Int32>() || t.Is<Int64>();
}

template <typename Fn>
void VisitIntValue(const ColumnView& col, uint32_t row, Fn&& fn) {
  if (col.kind().Is<ColumnView::SequenceColumn>()) {
    fn(static_cast<int64_t>(col.start() + row));
    return;
  }
  StorageType t = col.type();
  if (t.Is<Uint32>()) {
    fn(static_cast<int64_t>(col.Values<uint32_t>()[row]));
  } else if (t.Is<Int32>()) {
    fn(static_cast<int64_t>(col.Values<int32_t>()[row]));
  } else {
    fn(col.Values<int64_t>()[row]);
  }
}

bool IdsAreSequence(const ColumnView& ids, uint32_t start, uint32_t count) {
  if (ids.validity()) {
    return false;
  }
  if (ids.kind().Is<ColumnView::SequenceColumn>()) {
    return ids.start() == start;
  }
  if (!ids.kind().Is<ColumnView::FlatColumn>()) {
    return false;
  }
  if (ids.type().Is<Uint32>()) {
    const auto* data = ids.Values<uint32_t>();
    for (uint32_t i = 0; i < count; ++i) {
      if (data[i] != start + i) {
        return false;
      }
    }
    return true;
  }
  if (ids.type().Is<Int64>()) {
    const auto* data = ids.Values<int64_t>();
    for (uint32_t i = 0; i < count; ++i) {
      if (data[i] != static_cast<int64_t>(start + i)) {
        return false;
      }
    }
    return true;
  }
  return false;
}

template <typename T>
bool CopyParentsInOrder(const ColumnView& parents,
                        uint32_t start,
                        uint32_t count,
                        uint32_t* out) {
  const auto* data = static_cast<const T*>(parents.data());
  const BitVector* validity = parents.validity();
  uint32_t first = parents.start();
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t index = first + i;
    if (validity && !validity->is_set(index)) {
      out[i] = kNoNode;
    } else if (data[index] >= 0 && static_cast<uint64_t>(data[index]) <=
                                       static_cast<uint64_t>(start) + i) {
      out[i] = static_cast<uint32_t>(data[index]);
    } else {
      return false;
    }
  }
  return true;
}

// A table scanned in row order: the ids are the rows, so `start` onwards, and
// each parent refers to a row at or before its own. Copies the parents out,
// nulls as kNoNode, or gives up on the first row which is not like that.
bool ParentsInOrder(const ColumnView& ids,
                    const ColumnView& parents,
                    const Selection& selection,
                    uint32_t start,
                    uint32_t* out) {
  if (!selection.prefix() || !IdsAreSequence(ids, start, selection.size()) ||
      parents.kind().Is<ColumnView::VariantColumn>()) {
    return false;
  }
  uint32_t count = selection.size();
  if (parents.type().Is<Uint32>()) {
    return CopyParentsInOrder<uint32_t>(parents, start, count, out);
  }
  if (parents.type().Is<Int64>()) {
    return CopyParentsInOrder<int64_t>(parents, start, count, out);
  }
  return false;
}

}  // namespace

TreeNumberNodes::TreeNumberNodes(uint32_t id_column,
                                 uint32_t parent_column,
                                 const char* stage)
    : id_column_(id_column), parent_column_(parent_column), stage_(stage) {}

OperatorState* TreeNumberNodes::MakeState(Context& context) const {
  return context.NewState<State>();
}

void TreeNumberNodes::MigrateToMap(State& s) const {
  if (s.dense) {
    s.dense = false;
    s.use_array = false;
    for (uint32_t n = 0, numbered = s.numbered; n < numbered; ++n) {
      s.numbers.Insert(Key{static_cast<int64_t>(n), false}, n);
    }
    return;
  }
  if (s.use_array) {
    s.use_array = false;
    const uint32_t* table = s.id_to_node.data();
    size_t size = s.id_to_node.size();
    for (size_t id = 0; id < size; ++id) {
      if (table[id] != kNoNode) {
        s.numbers.Insert(Key{static_cast<int64_t>(id), false}, table[id]);
      }
    }
    s.id_to_node.clear();
  }
}

uint32_t TreeNumberNodes::Number(State& s, const Variant& id) const {
  Key key = id.type.Is<String>() ? Key{id.AsString().raw_id(), true}
                                 : Key{id.AsInt64(), false};
  if (s.dense || s.use_array) {
    if (s.dense && !key.is_string) {
      // Every integer id below `numbered` was handed out in order.
      if (key.value >= 0 && static_cast<uint64_t>(key.value) < s.numbered) {
        return static_cast<uint32_t>(key.value);
      }
      if (key.value == static_cast<int64_t>(s.numbered)) {
        if (s.numbered == kNoNode) {
          s.Fail(
              base::ErrStatus("%s: the relation has too many nodes", stage_));
          return kNoNode;
        }
        return s.numbered++;
      }
    }
    // Not dense/array after all, so record the numbering implied so far.
    MigrateToMap(s);
  }
  if (uint32_t* existing = s.numbers.Find(key); existing) {
    return *existing;
  }
  if (s.numbered == kNoNode) {
    s.Fail(base::ErrStatus("%s: the relation has too many nodes", stage_));
    return kNoNode;
  }
  uint32_t assigned = s.numbered++;
  s.numbers.Insert(key, assigned);
  return assigned;
}

bool TreeNumberNodes::NumberInOrder(const RowBatch& in,
                                    uint32_t count,
                                    Numbers& output,
                                    State& s) const {
  uint32_t start = s.numbered;
  if (count > kNoNode - start ||
      !ParentsInOrder(in.column(id_column_), in.column(parent_column_),
                      in.selection(), start, output.parent_nodes)) {
    return false;
  }
  for (uint32_t i = 0; i < count; ++i) {
    output.nodes[i] = start + i;
  }
  s.numbered = start + count;
  // A parent numbered ahead of its row must not be marked as seen.
  s.has_row.resize(start);
  s.has_row.resize(s.numbered, true);
  return true;
}

void TreeNumberNodes::NumberByIntArray(const RowBatch& in,
                                       uint32_t count,
                                       Numbers& output,
                                       State& s,
                                       bool* handled) const {
  *handled = false;
  if (!s.use_array) {
    return;
  }
  const ColumnView& id_col = in.column(id_column_);
  const ColumnView& parent_col = in.column(parent_column_);
  if (!IsSupportedIntColumn(id_col) || !IsSupportedIntColumn(parent_col)) {
    return;
  }
  *handled = true;

  auto promote_dense = [&]() {
    if (!s.dense) {
      return;
    }
    s.dense = false;
    uint32_t n = s.numbered;
    if (n > s.id_to_node.size()) {
      s.id_to_node.assign(n, kNoNode);
    }
    uint32_t* table = s.id_to_node.data();
    for (uint32_t i = 0; i < n; ++i) {
      table[i] = i;
    }
  };

  auto lookup = [&](int64_t id, uint32_t* out) -> bool {
    if (id < 0 || static_cast<uint64_t>(id) >= kMaxDenseId) {
      return false;
    }
    if (s.dense) {
      if (static_cast<uint64_t>(id) < s.numbered) {
        *out = static_cast<uint32_t>(id);
        return true;
      }
      if (static_cast<uint64_t>(id) == s.numbered) {
        if (s.numbered == kNoNode) {
          s.Fail(
              base::ErrStatus("%s: the relation has too many nodes", stage_));
          return false;
        }
        *out = s.numbered++;
        return true;
      }
      promote_dense();
    }
    auto uid = static_cast<uint32_t>(id);
    if (uid >= s.id_to_node.size()) {
      size_t old_size = s.id_to_node.size();
      size_t new_size = std::min<size_t>(
          kMaxDenseId, std::max<size_t>(uid + 1, old_size * 3 / 2 + 1024));
      s.id_to_node.resize(new_size);
      std::fill(s.id_to_node.data() + old_size, s.id_to_node.data() + new_size,
                kNoNode);
    }
    uint32_t& slot = s.id_to_node[uid];
    if (slot == kNoNode) {
      if (s.numbered == kNoNode) {
        s.Fail(base::ErrStatus("%s: the relation has too many nodes", stage_));
        return false;
      }
      slot = s.numbered++;
    }
    *out = slot;
    return true;
  };

  const Selection& selection = in.selection();
  Selection::Local rows = selection.local();
  const BitVector* id_validity = id_col.validity();
  const BitVector* parent_validity = parent_col.validity();
  uint32_t id_start = id_col.start();
  uint32_t parent_start = parent_col.start();
  uint32_t* nodes = output.nodes;
  uint32_t* parent_nodes = output.parent_nodes;

  for (uint32_t i = 0; i < count; ++i) {
    uint32_t row = rows[i];
    if (id_validity && !id_validity->is_set(id_start + row)) {
      s.Fail(base::ErrStatus("%s: a row has no id", stage_));
      return;
    }
    int64_t id_val = 0;
    VisitIntValue(id_col, row, [&](int64_t v) { id_val = v; });
    uint32_t node = 0;
    if (!lookup(id_val, &node)) {
      if (s.failed()) {
        return;
      }
      MigrateToMap(s);
      NumberByKey(in, count, i, output, s);
      return;
    }
    if (s.has_row.size() <= node) {
      s.has_row.resize(
          std::max<uint64_t>(node + 1, s.has_row.size() * 3 / 2 + 64));
    }
    if (s.has_row.is_set(node)) {
      s.Fail(base::ErrStatus("%s: more than one row has the same id", stage_));
      return;
    }
    s.has_row.set(node);
    nodes[row] = node;
    if (parent_validity && !parent_validity->is_set(parent_start + row)) {
      parent_nodes[row] = kNoNode;
      continue;
    }
    int64_t parent_val = 0;
    VisitIntValue(parent_col, row, [&](int64_t v) { parent_val = v; });
    uint32_t parent_node = 0;
    if (!lookup(parent_val, &parent_node)) {
      if (s.failed()) {
        return;
      }
      // Undo marking `node` as seen so NumberByKey re-processes row `i`
      // cleanly.
      s.has_row.clear(node);
      MigrateToMap(s);
      NumberByKey(in, count, i, output, s);
      return;
    }
    parent_nodes[row] = parent_node;
  }
}

bool TreeNumberNodes::NumberByKey(const RowBatch& in,
                                  uint32_t count,
                                  uint32_t first,
                                  Numbers& output,
                                  State& s) const {
  const Selection& selection = in.selection();
  base::Status status =
      ReadKeys(in.column(id_column_), selection, false, &s.ids);
  if (status.ok()) {
    status = ReadKeys(in.column(parent_column_), selection, true, &s.parents);
  }
  if (!status.ok()) {
    s.Fail(base::ErrStatus("%s: %s", stage_, status.c_message()));
    return false;
  }
  // Locals: Number() and the numbers written could otherwise change them.
  Selection::Local rows = selection.local();
  const Variant* ids = s.ids.data();
  const Variant* parents = s.parents.data();
  uint32_t* nodes = output.nodes;
  uint32_t* parent_nodes = output.parent_nodes;
  for (uint32_t i = first; i < count; ++i) {
    uint32_t node = Number(s, ids[i]);
    if (s.failed()) {
      return false;
    }
    if (s.has_row.size() <= node) {
      s.has_row.resize(node + 1);
    }
    if (s.has_row.is_set(node)) {
      s.Fail(base::ErrStatus("%s: more than one row has the same id", stage_));
      return false;
    }
    s.has_row.set(node);
    // Written at the batch's rows, as every column of it is.
    uint32_t row = rows[i];
    nodes[row] = node;
    if (parents[i].type.Is<Null>()) {
      parent_nodes[row] = kNoNode;
      continue;
    }
    parent_nodes[row] = Number(s, parents[i]);
    if (s.failed()) {
      return false;
    }
  }
  return true;
}

bool TreeNumberNodes::Process(RowBatch& batch, OperatorState& state) const {
  State& s = state.Cast<State>();
  uint32_t count = batch.size();
  ColumnBuffer nodes = s.context().TakeBuffer(sizeof(uint32_t));
  ColumnBuffer parent_nodes = s.context().TakeBuffer(sizeof(uint32_t));
  Numbers output{nodes.chunk().Values<uint32_t>(),
                 parent_nodes.chunk().Values<uint32_t>()};
  bool in_order = s.dense && NumberInOrder(batch, count, output, s);
  if (!in_order) {
    bool handled = false;
    NumberByIntArray(batch, count, output, s, &handled);
    if (s.failed()) {
      return false;
    }
    if (!handled && !NumberByKey(batch, count, 0, output, s)) {
      return false;
    }
  }
  batch.AddColumn(ColumnView::Reference(StorageType{Uint32{}}, output.nodes),
                  std::move(nodes));
  batch.AddColumn(
      ColumnView::Reference(StorageType{Uint32{}}, output.parent_nodes),
      std::move(parent_nodes));
  return true;
}

namespace {

base::Status OwnParentError(const char* stage) {
  return base::ErrStatus("%s: a node is its own parent", stage);
}

base::Status MissingParentError(const char* stage) {
  return base::ErrStatus(
      "%s: a row names a parent which is not itself a row in the input", stage);
}

base::Status CycleError(const char* stage, uint32_t rows) {
  return base::ErrStatus(
      "%s: the rows are not a tree, because %u of them are in a cycle", stage,
      rows);
}

}  // namespace

TreeChildFirst::TreeChildFirst(uint32_t node_column,
                               uint32_t parent_column,
                               const char* stage)
    : node_column_(node_column), parent_column_(parent_column), stage_(stage) {}

Breaker::State* TreeChildFirst::CreateState(Context& context) const {
  auto state = context.NewState<State>();
  state->rows.SetUnread(&unread_);
  return state;
}

bool TreeChildFirst::Consume(const RowBatch& in, Breaker::State& state) const {
  State& s = state.Cast<State>();
  uint32_t count = in.size();
  if (count == 0) {
    return true;
  }
  // TreeNumberNodes produces these columns.
  PERFETTO_DCHECK(IsFlat<Uint32>(in.column(node_column_)));
  PERFETTO_DCHECK(IsFlat<Uint32>(in.column(parent_column_)));

  auto base = static_cast<uint32_t>(s.nodes.size());
  s.nodes.resize(base + count);
  s.parents.resize(base + count);
  // Locals: the values written could otherwise alias them.
  const Selection& selection = in.selection();
  Selection::Local selected = selection.local();
  const uint32_t* node_data = in.column(node_column_).Values<uint32_t>();
  const uint32_t* parent_data = in.column(parent_column_).Values<uint32_t>();
  uint32_t* nodes = s.nodes.data() + base;
  uint32_t* parents = s.parents.data() + base;
  uint32_t nodes_seen = s.nodes_seen;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t row = selected[i];
    uint32_t node = node_data[row];
    uint32_t parent = parent_data[row];
    nodes[i] = node;
    parents[i] = parent;
    if (node == parent) {
      s.nodes_seen = nodes_seen;
      s.Fail(OwnParentError(stage_));
      return false;
    }
    nodes_seen = std::max(nodes_seen, node + 1);
    if (parent != kNoNode) {
      nodes_seen = std::max(nodes_seen, parent + 1);
    }
    if (s.has_row.size() < nodes_seen) {
      // Grown ahead, as nodes are numbered densely and arrive nearly in order.
      s.has_row.resize(
          std::max<uint64_t>(nodes_seen, s.has_row.size() * 3 / 2 + 64));
    }
    // TreeNumberNodes gives each row a different node.
    PERFETTO_DCHECK(!s.has_row.is_set(node));
    if (parent != kNoNode) {
      // Having already seen the parent rules out child first; not having
      // seen it rules out parent first.
      if (s.has_row.is_set(parent)) {
        s.child_first = false;
      } else {
        s.parent_first = false;
      }
    }
    s.has_row.set(node);
  }
  s.nodes_seen = nodes_seen;
  s.Fail(s.rows.Append(in, s.context()));
  return !s.failed();
}

bool TreeChildFirst::Sort(State& s) const {
  uint32_t nodes = s.nodes_seen;
  uint32_t rows = s.rows.size();
  const uint32_t* parents = s.parents.data();
  const uint32_t* row_nodes = s.nodes.data();
  // The children of every node, laid out end to end: a tree has as many
  // entries as it has non-roots.
  auto begin = FlexVector<uint32_t>::CreateFilled(nodes + 1, 0);
  for (uint32_t row = 0; row < rows; ++row) {
    if (parents[row] != kNoNode) {
      ++begin[parents[row] + 1];
    }
  }
  for (uint32_t node = 0; node < nodes; ++node) {
    begin[node + 1] += begin[node];
  }
  // Filling walks `begin` forward and then restores it, saving a second
  // array.
  auto children = FlexVector<uint32_t>::CreateWithSize(begin[nodes]);
  for (uint32_t row = 0; row < rows; ++row) {
    if (parents[row] != kNoNode) {
      children[begin[parents[row]]++] = row_nodes[row];
    }
  }
  for (uint32_t node = nodes; node-- > 0;) {
    begin[node + 1] = begin[node];
  }
  begin[0] = 0;

  // Every node has one row: Finalize checked.
  auto row_of_node = FlexVector<uint32_t>::CreateWithSize(nodes);
  for (uint32_t row = 0; row < rows; ++row) {
    row_of_node[row_nodes[row]] = row;
  }

  // A node is only reached through its parent, so this comes out parent
  // first; reversing it makes the post-order wanted.
  s.order.clear();
  s.order.reserve(rows);
  FlexVector<uint32_t> pending;
  for (uint32_t row = 0; row < rows; ++row) {
    if (parents[row] == kNoNode) {
      pending.push_back(row_nodes[row]);
    }
  }
  while (!pending.empty()) {
    uint32_t node = pending.back();
    pending.pop_back();
    s.order.push_back(row_of_node[node]);
    for (uint32_t i = begin[node], end = begin[node + 1]; i < end; ++i) {
      pending.push_back(children[i]);
    }
  }
  if (s.order.size() != rows) {
    s.Fail(CycleError(stage_, rows - static_cast<uint32_t>(s.order.size())));
    s.order.clear();
    return false;
  }
  std::reverse(s.order.begin(), s.order.end());
  return true;
}

bool TreeChildFirst::Finalize(Breaker::State& state) const {
  State& s = state.Cast<State>();
  if (s.has_row.CountSetBits() != s.nodes_seen) {
    s.Fail(MissingParentError(stage_));
    return false;
  }
  if (s.child_first) {
    // Already in the requested order, so no reordering is needed.
    s.order.clear();
    return true;
  }
  if (s.parent_first) {
    // Reversing is all it takes to turn one tree order into the other.
    uint32_t rows = s.rows.size();
    s.order.resize(rows);
    PERFETTO_NO_VECTORIZE_LOOP
    for (uint32_t row = 0; row < rows; ++row) {
      s.order[row] = rows - 1 - row;
    }
    return true;
  }
  return Sort(s);
}

bool TreeChildFirst::Serve(RowBatch& out, Breaker::State& state) const {
  State& s = state.Cast<State>();
  if (s.emitted == s.rows.size()) {
    return false;
  }
  uint32_t count = std::min(kMaxBatchRows, s.rows.size() - s.emitted);
  if (s.order.empty()) {
    // A run never spans two chunks, so the store says how much it served.
    count = s.rows.View(&out, s.emitted, count);
  } else {
    const uint32_t* begin = s.order.data() + s.emitted;
    count = s.rows.Gather(
        &out, base::Span<const uint32_t>(begin, begin + count), s.context());
  }
  s.emitted += count;
  return true;
}

TreeParentFirst::TreeParentFirst(uint32_t node_column,
                                 uint32_t parent_column,
                                 const char* stage)
    : node_column_(node_column), parent_column_(parent_column), stage_(stage) {}

PERFETTO_NO_INLINE void TreeParentFirst::State::Nodes::Grow(uint32_t count) {
  auto size = static_cast<uint32_t>(first_waiting.size());
  PERFETTO_DCHECK(count > size);
  // Nodes are numbered densely and arrive nearly in order, so grow ahead.
  uint32_t new_count = std::max(count, size + size / 2 + 64);
  out.resize(new_count);
  first_waiting.resize(new_count);
  std::fill(first_waiting.data() + size, first_waiting.data() + new_count,
            kNoNode);
}

void TreeParentFirst::State::Nodes::Clear() {
  out.clear();
  first_waiting.clear();
}

void TreeParentFirst::State::Waiting::Clear() {
  rows.Clear();
  node.clear();
  next_waiting.clear();
  let_go = 0;
}

OperatorState* TreeParentFirst::MakeState(Context& context) const {
  auto state = context.NewState<State>();
  state->held.rows.SetUnread(&unread_);
  return state;
}

PERFETTO_NO_INLINE void TreeParentFirst::Release(uint32_t node,
                                                 State& s) const {
  for (uint32_t row = s.nodes.first_waiting[node]; row != kNoNode;
       row = s.held.next_waiting[row]) {
    s.letting_go.push_back(row);
  }
  s.nodes.first_waiting[node] = kNoNode;
}

PERFETTO_NO_INLINE OpResult TreeParentFirst::LetGo(RowBatch& out,
                                                   State& s) const {
  auto total = static_cast<uint32_t>(s.letting_go.size());
  uint32_t count = std::min(kMaxBatchRows, total - s.served);
  const uint32_t* begin = s.letting_go.data() + s.served;
  count = s.held.rows.Gather(
      &out, base::Span<const uint32_t>(begin, begin + count), s.context());
  s.served += count;
  if (s.served < total) {
    return OpResult::kHaveMoreOutput;
  }
  s.letting_go.clear();
  s.served = 0;
  if (s.held.let_go == s.held.rows.size()) {
    // Nothing waits any more, so nothing held is needed.
    s.held.Clear();
  }
  return OpResult::kNeedMoreInput;
}

OpResult TreeParentFirst::Execute(const RowBatch& in,
                                  RowBatch& out,
                                  OperatorState& state) const {
  State& s = state.Cast<State>();
  if (s.served < s.letting_go.size()) {
    return LetGo(out, s);
  }
  uint32_t count = in.size();
  // TreeNumberNodes produces these columns.
  PERFETTO_DCHECK(IsFlat<Uint32>(in.column(node_column_)));
  PERFETTO_DCHECK(IsFlat<Uint32>(in.column(parent_column_)));

  // A row passes if its parent is out, whether from an earlier batch or
  // earlier in this one, and releases whatever was waiting on it. Otherwise
  // it waits on its parent. Released rows only go out after the batch, so
  // they are not marked out yet: a row arriving under one of them in this
  // same batch has to wait too, or it would go out ahead of its parent.
  s.passing.clear();
  s.holding.clear();
  const Selection& selection = in.selection();
  Selection::Local selected = selection.local();
  const uint32_t* node_data = in.column(node_column_).Values<uint32_t>();
  const uint32_t* parent_data = in.column(parent_column_).Values<uint32_t>();
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t index = selected[i];
    uint32_t node = node_data[index];
    uint32_t parent = parent_data[index];
    if (node == parent) {
      s.Fail(OwnParentError(stage_));
      return OpResult::kError;
    }
    uint32_t needed = std::max(node, parent == kNoNode ? 0 : parent) + 1;
    if (needed > s.nodes.first_waiting.size()) {
      s.nodes.Grow(needed);
    }
    if (parent != kNoNode && !s.nodes.out.is_set(parent)) {
      // The row it will be in `held` once the batch's held rows are copied.
      auto row = static_cast<uint32_t>(s.held.node.size());
      s.holding.push_back(i);
      s.held.node.push_back(node);
      s.held.next_waiting.push_back(s.nodes.first_waiting[parent]);
      s.nodes.first_waiting[parent] = row;
      continue;
    }
    s.passing.push_back(i);
    s.nodes.out.set(node);
    if (s.nodes.first_waiting[node] != kNoNode) {
      Release(node, s);
    }
  }

  if (!s.holding.empty()) {
    s.held_batch.CopyFrom(in);
    s.held_batch.mutable_selection().Keep(s.holding.span());
    s.Fail(s.held.rows.Append(s.held_batch, s.context()));
    if (s.failed()) {
      return OpResult::kError;
    }
  }

  // A released row releases what waits on it in turn. Scanning `letting_go`
  // as it grows picks up the rows held under released ones in this batch.
  for (uint32_t i = 0; i < s.letting_go.size(); ++i) {
    uint32_t node = s.held.node[s.letting_go[i]];
    s.nodes.out.set(node);
    Release(node, s);
  }
  s.held.let_go += static_cast<uint32_t>(s.letting_go.size());

  if (s.passing.empty() && !s.letting_go.empty()) {
    return LetGo(out, s);
  }
  out.CopyFrom(in);
  out.mutable_selection().Keep(s.passing.span());
  return s.letting_go.empty() ? OpResult::kNeedMoreInput
                              : OpResult::kHaveMoreOutput;
}

OpResult TreeParentFirst::Finish(RowBatch& out, OperatorState& state) const {
  State& s = state.Cast<State>();
  out.Reset();
  uint32_t stuck = s.held.rows.size() - s.held.let_go;
  if (stuck == 0) {
    return OpResult::kNeedMoreInput;
  }
  // Rows still held wait on nodes which never came out: one no row has, or
  // ones in a cycle, whose rows wait on each other. Nodes out were released,
  // so once held nodes are too, any still waited on has no row. The state is
  // reset before the next run.
  for (uint32_t node : s.held.node) {
    s.nodes.first_waiting[node] = kNoNode;
  }
  for (uint32_t node = 0; node < s.nodes.first_waiting.size(); ++node) {
    if (s.nodes.first_waiting[node] != kNoNode) {
      s.Fail(MissingParentError(stage_));
      return OpResult::kError;
    }
  }
  s.Fail(CycleError(stage_, stuck));
  return OpResult::kError;
}

}  // namespace perfetto::trace_processor::core::exec
