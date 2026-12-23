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
#include "src/trace_processor/core/common/filter_kernels.h"
#include "src/trace_processor/core/common/null_types.h"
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
  PERFETTO_CHECK(key_order_ != JoinKeyOrder::kSetId ||
                 keys_[0] >= unread_.size() || !unread_.is_set(keys_[0]));
}

OperatorState* JoinBuild::MakeSinkState(Context& context) const {
  auto* built = context.NewState<Built>();
  built->rows.SetUnread(&unread_);
  built->table.set_payload_words(1);
  built->key_order = key_order_;
  built->key_col = keys_[0];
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
  if (key_order_ == JoinKeyOrder::kSequence ||
      key_order_ == JoinKeyOrder::kSetId) {
    return b.rows.Append(in, b.context());
  }
  if (in.size() && (b.hashed || !Continues(in, b))) {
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
  // Each input row's build row this round; a left join's unmatched rows keep
  // kNoBuildRow.
  uint32_t paired[kMaxBatchRows];
  uint32_t next_of[kMaxBatchRows];
  // The group of each row kept, in the order they are read.
  uint32_t groups[kMaxBatchRows];
  // State for SetIdSorted direct range probing.
  uint32_t& probe_idx = NewValue<uint32_t>(0);
  uint32_t& range_cur = NewValue<uint32_t>(0);
  uint32_t& range_end = NewValue<uint32_t>(0);
  uint32_t& unmatched_count = NewValue<uint32_t>(0);
  uint16_t probe_rows[kMaxBatchRows];
  uint32_t build_rows[kMaxBatchRows];
  uint32_t unmatched_rows[kMaxBatchRows];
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
  if (b.key_order == JoinKeyOrder::kSetId) {
    return ExecuteSetId(in, b, s, out);
  }
  if (!s.started && !Start(in, b, s)) {
    return OpResult::kError;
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

namespace {

StorageType ViewOutputType(const ColumnView& view) {
  return view.kind().Is<ColumnView::SequenceColumn>() ? StorageType{Uint32{}}
                                                      : view.type();
}

template <uint32_t kWidth>
const BitVector* GatherProbeColumn(const ColumnView& view,
                                   const uint16_t* probe_rows,
                                   uint32_t count,
                                   ColumnChunk* chunk) {
  uint8_t* dst = chunk->Values<uint8_t>();
  const BitVector* validity = view.validity();
  bool sequence = view.kind().Is<ColumnView::SequenceColumn>();
  bool sparse = view.kind().Is<ColumnView::SparseColumn>();
  const auto* src = static_cast<const uint8_t*>(
      sparse ? view.sparse_data() : (sequence ? nullptr : view.data()));
  const uint32_t* popcount = view.popcount();
  uint32_t start = view.start();
  if (!validity && !sequence && !sparse) {
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t src_idx = start + probe_rows[i];
      memcpy(dst + uint64_t{i} * kWidth, src + uint64_t{src_idx} * kWidth,
             kWidth);
    }
    return nullptr;
  }
  if (validity) {
    chunk->SizeValidity();
    chunk->validity.ClearAllBits();
  }
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t src_idx = start + probe_rows[i];
    uint8_t* out_ptr = dst + uint64_t{i} * kWidth;
    if (validity) {
      if (!validity->is_set(src_idx)) {
        memset(out_ptr, 0, kWidth);
        continue;
      }
      chunk->validity.set(i);
    }
    uint32_t at = sparse ? filter::IndexToStorageIndex<SparseNull>(
                               src_idx, validity, popcount)
                         : src_idx;
    if (src) {
      memcpy(out_ptr, src + uint64_t{at} * kWidth, kWidth);
    } else {
      memcpy(out_ptr, &at, sizeof(at));
    }
  }
  return validity ? &chunk->validity : nullptr;
}

void AddGatheredProbeColumn(const ColumnView& view,
                            const uint16_t* probe_rows,
                            uint32_t count,
                            Context& context,
                            RowBatch* out) {
  uint32_t width = ValueWidth(view);
  ColumnBuffer buffer = context.TakeBuffer(width);
  ColumnChunk& chunk = buffer.chunk();
  const BitVector* kept = nullptr;
  if (width == sizeof(uint32_t)) {
    kept = GatherProbeColumn<sizeof(uint32_t)>(view, probe_rows, count, &chunk);
  } else if (width == sizeof(int64_t)) {
    kept = GatherProbeColumn<sizeof(int64_t)>(view, probe_rows, count, &chunk);
  } else {
    PERFETTO_DCHECK(width == sizeof(Variant));
    kept = GatherProbeColumn<sizeof(Variant)>(view, probe_rows, count, &chunk);
  }
  ColumnView out_view =
      view.kind().Is<ColumnView::VariantColumn>()
          ? ColumnView::Variants(chunk.Values<Variant>(), 0)
          : ColumnView::Reference(ViewOutputType(view), chunk.Values<uint8_t>(),
                                  kept, 0);
  out->AddColumn(out_view, std::move(buffer));
}

}  // namespace

OpResult Join::ExecuteSetId(const RowBatch& in,
                            JoinBuild::Built& b,
                            State& s,
                            RowBatch& out) const {
  const ColumnView& key_col = in.column(spec_.probe_keys[0]);
  if (!IsInteger(key_col)) {
    s.Fail(base::ErrStatus("JOIN: the key is not an integer"));
    return OpResult::kError;
  }
  const Selection& sel = in.selection();
  uint32_t in_size = sel.size();
  bool is_left = spec_.kind.Is<JoinSpec::Left>();
  uint32_t emitted = 0;

  if (s.probe_idx < in_size || s.range_cur < s.range_end) {
    WithIntegerReader(key_col, [&](auto at) {
      while (emitted < kMaxBatchRows && s.probe_idx < in_size) {
        uint32_t probe_row = sel[s.probe_idx];
        if (s.range_cur == s.range_end) {
          bool valid = key_col.IsValid(probe_row);
          int64_t k = valid ? at(probe_row) : -1;
          uint32_t begin = 0;
          uint32_t end = 0;
          if (valid && k >= 0 && k <= UINT32_MAX &&
              b.rows.SetIdRange(b.key_col, static_cast<uint32_t>(k), &begin,
                                &end)) {
            s.range_cur = begin;
            s.range_end = end;
          } else {
            if (is_left) {
              s.unmatched_rows[s.unmatched_count++] = probe_row;
            }
            ++s.probe_idx;
            continue;
          }
        }
        uint32_t take =
            std::min(s.range_end - s.range_cur, kMaxBatchRows - emitted);
        uint32_t cur = s.range_cur;
        for (uint32_t i = 0; i < take; ++i) {
          s.probe_rows[emitted + i] = static_cast<uint16_t>(probe_row);
          s.build_rows[emitted + i] = cur + i;
        }
        s.range_cur = cur + take;
        emitted += take;
        if (s.range_cur == s.range_end) {
          ++s.probe_idx;
        }
      }
    });
  }

  if (emitted == 0) {
    out.CopyFrom(in);
    if (is_left && s.unmatched_count > 0) {
      out.mutable_selection().KeepRows(
          {s.unmatched_rows, s.unmatched_rows + s.unmatched_count});
    } else {
      out.mutable_selection().KeepRange(0, 0);
    }
    AddNullColumns(spec_, b.rows, s.context(), out);
    s.probe_idx = 0;
    s.range_cur = 0;
    s.range_end = 0;
    s.unmatched_count = 0;
    return OpResult::kNeedMoreInput;
  }

  out.Reset();
  for (uint32_t c = 0; c < in.column_count(); ++c) {
    AddGatheredProbeColumn(in.column(c), s.probe_rows, emitted, s.context(),
                           &out);
  }
  if (!spec_.outputs.empty()) {
    b.rows.Gather(&s.gathered, {s.build_rows, s.build_rows + emitted},
                  s.context());
    for (const JoinSpec::Output& output : spec_.outputs) {
      out.AddColumn(s.gathered.column(output.column),
                    s.gathered.buffer(output.column));
    }
  }
  out.SetRowCount(emitted);

  if (s.probe_idx < in_size || s.range_cur < s.range_end ||
      s.unmatched_count > 0) {
    return OpResult::kHaveMoreOutput;
  }
  s.probe_idx = 0;
  s.range_cur = 0;
  s.range_end = 0;
  s.unmatched_count = 0;
  return OpResult::kNeedMoreInput;
}

}  // namespace perfetto::trace_processor::core::exec
