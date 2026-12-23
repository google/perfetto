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

#include "src/trace_processor/core/exec/join.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/hash_aggregate.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/row_store.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {
namespace {

constexpr uint32_t kNoBuildRow = GroupTable::kNoGroup;

bool IsInteger(const ColumnView& column) {
  return column.kind().Is<ColumnView::SequenceColumn>() ||
         (column.kind().Is<ColumnView::FlatColumn>() &&
          column.type().IsAnyOf<IntegerType>());
}

// Calls `fn` with a reader of `column`'s rows as int64_t, specialized per type.
template <typename Fn>
PERFETTO_ALWAYS_INLINE auto WithIntegerReader(const ColumnView& column, Fn fn) {
  if (column.kind().Is<ColumnView::SequenceColumn>()) {
    return fn([&column](uint32_t row) { return int64_t{column.Index(row)}; });
  }
  auto read = [&fn](const auto* values) {
    return fn([values](uint32_t row) { return int64_t{values[row]}; });
  };
  if (column.type().Is<Int64>()) {
    return read(column.Values<int64_t>());
  }
  if (column.type().Is<Int32>()) {
    return read(column.Values<int32_t>());
  }
  PERFETTO_DCHECK((column.type().IsAnyOf<base::TypeSet<Id, Uint32>>()));
  return read(column.Values<uint32_t>());
}

int64_t IntegerAt(const ColumnView& column, uint32_t row) {
  return WithIntegerReader(column, [row](auto at) { return at(row); });
}

// Whether the selected keys are `expected`, `expected + 1` and so on.
template <typename At>
bool Consecutive(const ColumnView& key,
                 const Selection& selection,
                 uint64_t expected,
                 At at) {
  bool all = true;
  PERFETTO_NO_VECTORIZE_LOOP
  for (uint32_t i = 0; i < selection.size(); ++i) {
    uint32_t row = selection[i];
    all &= key.IsValid(row) && static_cast<uint64_t>(at(row)) == expected + i;
  }
  return all;
}

// Writes each row's build row, `key - first` if under `count`. Every row,
// selected or not, is paired so the loop vectorizes.
template <typename At>
PERFETTO_NO_INLINE void Pair(At at,
                             uint32_t rows,
                             uint64_t first,
                             uint64_t count,
                             uint32_t* paired) {
  PERFETTO_VECTORIZE_LOOP_ONCE
  for (uint32_t row = 0; row < rows; ++row) {
    uint64_t above = static_cast<uint64_t>(at(row)) - first;
    paired[row] = above < count ? static_cast<uint32_t>(above) : kNoBuildRow;
  }
}

void MarkNullKeys(const ColumnView& key, uint32_t rows, uint32_t* paired) {
  const BitVector& validity = *key.validity();
  for (uint32_t row = 0; row < rows; ++row) {
    if (!validity.is_set(key.start() + row)) {
      paired[row] = kNoBuildRow;
    }
  }
}

void PairKey(const RowBatch& in,
             uint32_t key_column,
             uint64_t first,
             uint64_t count,
             uint32_t* paired) {
  const ColumnView& key = in.column(key_column);
  uint32_t rows = in.row_count();
  WithIntegerReader(key,
                    [&](auto at) { Pair(at, rows, first, count, paired); });
  if (key.validity()) {
    MarkNullKeys(key, rows, paired);
  }
}

// As GroupTable::FindOrCreate(), or Find() unless `create`, but a key holding
// a null gets kNoGroup, as a null equals nothing.
std::optional<uint32_t> FindGroups(GroupTable& table,
                                   bool create,
                                   const RowBatch& batch,
                                   base::Span<const uint32_t> keys,
                                   uint32_t* groups) {
  std::optional<uint32_t> bad = create ? table.FindOrCreate(batch, keys, groups)
                                       : table.Find(batch, keys, groups);
  if (bad) {
    return bad;
  }
  for (uint32_t i = 0; i < batch.selection().size(); ++i) {
    if (groups[i] != GroupTable::kNoGroup && table.HasNull(groups[i])) {
      groups[i] = GroupTable::kNoGroup;
    }
  }
  return std::nullopt;
}

// A group's payload is its last build row plus one.
uint32_t LastOf(GroupTable& table, uint32_t group) {
  return static_cast<uint32_t>(*table.payload(group)) - 1;
}

void Chain(GroupTable& table,
           const uint32_t* groups,
           uint32_t count,
           uint32_t first,
           FlexVector<uint32_t>* before,
           bool* repeats) {
  size_t at = before->size();
  before->resize(at + count);
  uint32_t* out = before->data() + at;
  bool repeated = false;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t group = groups[i];
    if (group == GroupTable::kNoGroup) {
      out[i] = kNoBuildRow;
      continue;
    }
    uint32_t last = LastOf(table, group);
    repeated |= last != kNoBuildRow;
    out[i] = last;
    *table.payload(group) = int64_t{first} + i + 1;
  }
  *repeats |= repeated;
}

// Adds an all-null column for each build-side output. Each column has the
// kind and type of the build rows, when there are any.
void AddNullColumns(const JoinSpec& spec,
                    const RowStore& built,
                    Context& context,
                    RowBatch& out) {
  const RowBatch* shape = built.shape();
  for (const JoinSpec::Output& output : spec.outputs) {
    if (shape) {
      ColumnShape like = ColumnShape::Of(shape->column(output.column));
      out.AddNullColumnLike(&like, output.fallback, context);
    } else {
      out.AddNullColumnLike(nullptr, output.fallback, context);
    }
  }
}

// Returns the exclusive end of the run starting at `start` whose key equals
// `start`, or `start` if that value is null or differs.
uint32_t SetIdRangeEnd(base::Span<const GatherSource> sources,
                       base::Span<const uint32_t> ends,
                       StorageType type,
                       uint32_t start,
                       uint32_t start_place) {
  auto scan = [&](auto tag) {
    using T = decltype(tag);
    uint32_t pos = start;
    for (uint32_t batch = start_place >> kPlaceRowBits; batch < ends.size();
         ++batch) {
      const GatherSource& src = sources[batch];
      if (!src.data) {
        return start + 1;
      }
      uint32_t base = batch ? ends[batch - 1] : 0;
      uint32_t lo = src.start + (pos - base);
      uint32_t hi = src.start + (ends[batch] - base);
      const auto* vals = static_cast<const T*>(src.data);
      uint32_t i = lo;
      while (i < hi && (!src.validity || src.validity->is_set(i)) &&
             static_cast<int64_t>(vals[i]) == int64_t{start}) {
        ++i;
      }
      pos += i - lo;
      if (i < hi) {
        break;
      }
    }
    return pos;
  };
  if (type.Is<Int64>()) {
    return scan(int64_t{});
  }
  if (type.Is<Int32>()) {
    return scan(int32_t{});
  }
  return scan(uint32_t{});
}

}  // namespace

// JoinBuild

struct JoinBuild::Built : OperatorState {
  explicit Built(Context& context) : OperatorState(context) {}

  RowStore& rows = NewForRun<RowStore>();
  JoinKeyOrder key_order = JoinKeyOrder::kGeneral;
  uint32_t key_col = 0;
  // Until hashed, each key is one more than the one before, from `first`.
  bool& hashed = NewValue<bool>(false);
  int64_t& first = NewValue<int64_t>(0);
  GroupTable& table = NewForRun<GroupTable>();
  // Per build row, the row before it with the same key.
  FlexVector<uint32_t>& before = NewForRun<FlexVector<uint32_t>>();
  bool& repeats = NewValue<bool>(false);

  FlexVector<uint32_t>& groups = NewScratch<FlexVector<uint32_t>>();
  FlexVector<int64_t>& held = NewScratch<FlexVector<int64_t>>();
  RowBatch& replay = NewScratch<RowBatch>();
};

JoinBuild::JoinBuild(FlexVector<uint32_t> keys,
                     BitVector unread,
                     JoinKeyOrder key_order)
    : keys_(std::move(keys)),
      unread_(std::move(unread)),
      key_order_(key_order) {
  PERFETTO_CHECK(!keys_.empty() && keys_.size() <= GroupTable::kMaxKeys);
  PERFETTO_CHECK(key_order_ == JoinKeyOrder::kGeneral || keys_.size() == 1);
}

OperatorState* JoinBuild::MakeSinkState(Context& context) const {
  auto* built = context.NewState<Built>();
  built->key_order = key_order_;
  built->key_col = keys_[0];
  built->rows.SetUnread(&unread_);
  built->table.set_payload_words(1);
  return built;
}

bool JoinBuild::Continues(const RowBatch& in, Built& b) const {
  const ColumnView& key = in.column(keys_[0]);
  if (keys_.size() != 1 || !IsInteger(key)) {
    return false;
  }
  const Selection& selection = in.selection();
  if (b.rows.size() == 0) {
    if (!key.IsValid(selection[0])) {
      return false;
    }
    b.first = IntegerAt(key, selection[0]);
  }
  uint64_t expected = static_cast<uint64_t>(b.first) + b.rows.size();
  return WithIntegerReader(
      key, [&](auto at) { return Consecutive(key, selection, expected, at); });
}

base::Status JoinBuild::Hash(const RowBatch& in,
                             base::Span<const uint32_t> keys,
                             Built& b,
                             uint32_t first) const {
  b.groups.resize(in.size());
  if (std::optional<uint32_t> bad =
          FindGroups(b.table, true, in, keys, b.groups.data())) {
    return KeyTypeError("JOIN", *bad);
  }
  Chain(b.table, b.groups.data(), in.size(), first, &b.before, &b.repeats);
  return base::OkStatus();
}

base::Status JoinBuild::HashSequence(Built& b) const {
  uint32_t held = b.rows.size();
  b.held.resize(kMaxBatchRows);
  const uint32_t key = 0;
  for (uint32_t done = 0; done < held; done += kMaxBatchRows) {
    uint32_t count = std::min(kMaxBatchRows, held - done);
    for (uint32_t i = 0; i < count; ++i) {
      b.held[i] =
          static_cast<int64_t>(static_cast<uint64_t>(b.first) + done + i);
    }
    b.replay.Reset();
    b.replay.AddBorrowedColumn(
        ColumnView::Reference(StorageType{Int64{}}, b.held.data()));
    b.replay.SetRowCount(count);
    RETURN_IF_ERROR(Hash(b.replay, {&key, &key + 1}, b, done));
  }
  return base::OkStatus();
}

base::Status JoinBuild::ConsumeBatch(const RowBatch& in,
                                     OperatorState& state) const {
  Built& b = state.Cast<Built>();
  if (key_order_ != JoinKeyOrder::kSetId && in.size() &&
      (b.hashed || !Continues(in, b))) {
    if (!b.hashed) {
      RETURN_IF_ERROR(HashSequence(b));
      b.hashed = true;
    }
    RETURN_IF_ERROR(Hash(in, keys_, b, b.rows.size()));
  }
  return b.rows.Append(in, b.context());
}

// Join

struct Join::State : OperatorState {
  State(Context& c, uint32_t build)
      : OperatorState(c), build_use(*this, build) {}

  PipelineUse build_use;
  RowBatch& gathered = NewForRun<RowBatch>();
  bool& started = NewValue<bool>(false);
  uint32_t& rounds = NewValue<uint32_t>(0);
  uint32_t& matched = NewValue<uint32_t>(0);
  uint32_t& set_probe = NewValue<uint32_t>(0);
  uint32_t& set_pos = NewValue<uint32_t>(kNoBuildRow);
  // Each input row's build row this round; a left join's unmatched rows keep
  // kNoBuildRow.
  uint32_t paired[kMaxBatchRows];
  uint32_t next_of[kMaxBatchRows];
  uint32_t set_end[kMaxBatchRows];
  // The group of each row kept, in the order they are read.
  uint32_t groups[kMaxBatchRows];
};

Join::Join(JoinSpec spec) : spec_(std::move(spec)) {
  PERFETTO_CHECK(!spec_.probe_keys.empty());
}

void Join::DescribeColumns(StepColumns* out) const {
  out->keeps = StepColumns::KeepAll{};
  out->added = static_cast<uint32_t>(spec_.outputs.size());
  out->reads = FlexVector<uint32_t>::CopyOf(spec_.probe_keys);
  // Batches are passed on as they are, so sparse columns needn't be expanded.
  out->keeps_sparse = true;
}

OperatorState* Join::MakeState(Context& context) const {
  return context.NewState<State>(spec_.build);
}

OpResult Join::Execute(const RowBatch& in,
                       RowBatch& out,
                       OperatorState& state) const {
  State& s = state.Cast<State>();
  base::StatusOr<OperatorState*> built = s.build_use.Built();
  if (!built.ok()) {
    s.Fail(std::move(built).status());
    return OpResult::kError;
  }
  auto& b = (*built)->Cast<JoinBuild::Built>();
  if (!s.started && !Start(in, b, s)) {
    return OpResult::kError;
  }
  if (b.key_order == JoinKeyOrder::kSetId && b.rows.size() > 0) {
    return NextSetIdBatch(in, b, s, out);
  }
  out.CopyFrom(in);
  if (std::optional<bool> more = NextRound(b, s, out)) {
    Pair(b, s, out);
    // An inner join, or a left join with every row matched, has nothing to
    // add once no row has a build row left.
    if (!*more &&
        (spec_.kind.Is<JoinSpec::Inner>() || s.matched == in.size())) {
      s.started = false;
      return OpResult::kNeedMoreInput;
    }
    return OpResult::kHaveMoreOutput;
  }
  FinishInput(b, s, in, out);
  return OpResult::kNeedMoreInput;
}

bool Join::Start(const RowBatch& in, JoinBuild::Built& b, State& s) const {
  s.started = true;
  s.rounds = 0;
  if (!b.hashed) {
    uint32_t count = b.rows.size();
    if (count == 0) {
      std::fill_n(s.paired, in.row_count(), kNoBuildRow);
      return true;
    }
    if (!IsInteger(in.column(spec_.probe_keys[0]))) {
      s.Fail(base::ErrStatus("JOIN: the key is not an integer"));
      return false;
    }
    PairKey(in, spec_.probe_keys[0], static_cast<uint64_t>(b.first), count,
            s.paired);
    if (b.key_order == JoinKeyOrder::kSetId) {
      auto sources = b.rows.Sources(b.key_col);
      auto ends = b.rows.BatchEnds();
      StorageType type = b.rows.shape()->column(b.key_col).type();
      const Selection& selection = in.selection();
      s.matched = 0;
      s.set_probe = 0;
      s.set_pos = kNoBuildRow;
      for (uint32_t i = 0; i < selection.size(); ++i) {
        uint32_t row = selection[i];
        uint32_t start = s.paired[row];
        if (start == kNoBuildRow) {
          continue;
        }
        uint32_t end =
            SetIdRangeEnd(sources, ends, type, start, b.rows.RowPlace(start));
        if (end == start) {
          s.paired[row] = kNoBuildRow;
        } else {
          s.set_end[row] = end;
          ++s.matched;
        }
      }
    }
    return true;
  }
  if (std::optional<uint32_t> bad =
          FindGroups(b.table, false, in, spec_.probe_keys, s.groups)) {
    s.Fail(base::ErrStatus(
        "JOIN: key %u must hold the same type as the right side's", *bad + 1));
    return false;
  }
  const Selection& selection = in.selection();
  for (uint32_t i = 0; i < selection.size(); ++i) {
    uint32_t group = s.groups[i];
    s.paired[selection[i]] =
        group == GroupTable::kNoGroup ? kNoBuildRow : LastOf(b.table, group);
  }
  return true;
}

OpResult Join::NextSetIdBatch(const RowBatch& in,
                              JoinBuild::Built& b,
                              State& s,
                              RowBatch& out) const {
  const Selection& selection = in.selection();
  uint32_t count = 0;
  uint16_t identity[kMaxBatchRows];
  while (s.set_probe < selection.size() && count < kMaxBatchRows) {
    uint32_t row = selection[s.set_probe];
    if (s.paired[row] == kNoBuildRow) {
      ++s.set_probe;
      continue;
    }
    uint32_t pos = s.set_pos == kNoBuildRow ? s.paired[row] : s.set_pos;
    uint32_t take = std::min(kMaxBatchRows - count, s.set_end[row] - pos);
    for (uint32_t i = 0; i < take; ++i) {
      identity[count] = static_cast<uint16_t>(count);
      s.next_of[count] = row;
      s.groups[count] = pos + i;
      ++count;
    }
    if (pos + take < s.set_end[row]) {
      s.set_pos = pos + take;
    } else {
      s.set_pos = kNoBuildRow;
      ++s.set_probe;
    }
  }
  if (count == 0) {
    FinishInput(b, s, in, out);
    return OpResult::kNeedMoreInput;
  }
  out.Reset();
  for (uint32_t c = 0; c < in.column_count(); ++c) {
    const ColumnView& col = in.column(c);
    GatherSource src = GatherSource::Of(col);
    bool sparse = col.kind().Is<ColumnView::SparseColumn>();
    bool nullable = sparse || col.validity() != nullptr;
    bool sequence = col.kind().Is<ColumnView::SequenceColumn>();
    ColumnBuffer buf = s.context().TakeBuffer(ValueWidth(col));
    buf.chunk().Gather(col, &src, s.next_of, identity, count, count, nullable,
                       sequence, sparse);
    out.AddColumn(buf.chunk().View(col, nullable), std::move(buf));
  }
  if (!spec_.outputs.empty()) {
    b.rows.Gather(&s.gathered, {s.groups, s.groups + count}, s.context());
    for (const JoinSpec::Output& output : spec_.outputs) {
      out.AddColumn(s.gathered.column(output.column),
                    s.gathered.buffer(output.column));
    }
  }
  out.SetRowCount(count);
  if (s.set_probe == selection.size() &&
      (spec_.kind.Is<JoinSpec::Inner>() || s.matched == selection.size())) {
    s.started = false;
    return OpResult::kNeedMoreInput;
  }
  return OpResult::kHaveMoreOutput;
}

std::optional<bool> Join::NextRound(const JoinBuild::Built& b,
                                    State& s,
                                    RowBatch& out) const {
  Selection& selection = out.mutable_selection();
  const uint32_t* before = b.before.data();
  bool more = false;
  if (s.rounds++ == 0) {
    if (b.repeats) {
      for (uint32_t i = 0; i < selection.size(); ++i) {
        uint32_t row = selection[i];
        uint32_t build_row = s.paired[row];
        uint32_t next =
            build_row == kNoBuildRow ? kNoBuildRow : before[build_row];
        s.next_of[row] = next;
        more |= next != kNoBuildRow;
      }
    }
    selection.KeepMatching(s.paired, kNoBuildRow, /*equal=*/false);
    s.matched = selection.size();
    return selection.size() ? std::make_optional(more) : std::nullopt;
  }
  if (!b.repeats) {
    return std::nullopt;
  }
  selection.KeepMatching(s.next_of, kNoBuildRow, /*equal=*/false);
  for (uint32_t i = 0; i < selection.size(); ++i) {
    uint32_t row = selection[i];
    uint32_t build_row = s.next_of[row];
    uint32_t next = before[build_row];
    s.paired[row] = build_row;
    s.next_of[row] = next;
    more |= next != kNoBuildRow;
  }
  return selection.size() ? std::make_optional(more) : std::nullopt;
}

void Join::Pair(JoinBuild::Built& b, State& s, RowBatch& out) const {
  if (spec_.outputs.empty()) {
    return;
  }
  b.rows.Gather(&s.gathered, {s.paired, s.paired + out.row_count()},
                &out.selection(), s.context());
  for (const JoinSpec::Output& output : spec_.outputs) {
    out.AddColumn(s.gathered.column(output.column),
                  s.gathered.buffer(output.column));
  }
}

void Join::FinishInput(const JoinBuild::Built& b,
                       State& s,
                       const RowBatch& in,
                       RowBatch& out) const {
  s.started = false;
  out.CopyFrom(in);
  if (spec_.kind.Is<JoinSpec::Left>()) {
    out.mutable_selection().KeepMatching(s.paired, kNoBuildRow,
                                         /*equal=*/true);
  } else {
    out.mutable_selection().KeepRange(0, 0);
  }
  AddNullColumns(spec_, b.rows, s.context(), out);
}

}  // namespace perfetto::trace_processor::core::exec
