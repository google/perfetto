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

#include "src/trace_processor/core/exec/interval_key_overlapping.h"

#include <algorithm>
#include <cstdint>
#include <utility>

#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/interval_lanes.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/selection.h"

namespace perfetto::trace_processor::core::exec {
namespace {

constexpr int64_t kNoKey = -1;

struct KeyState : OperatorState {
  explicit KeyState(Context& context) : OperatorState(context) {}

  // The span of the last interval read, and where it ends so far.
  int64_t& key = NewValue<int64_t>(kNoKey);
  int64_t& end = NewValue<int64_t>();
  uint32_t& lane = NewValue<uint32_t>();
};

}  // namespace

IntervalKeyOverlapping::IntervalKeyOverlapping(IntervalLaneSpec lanes)
    : lanes_(std::move(lanes)) {}

OperatorState* IntervalKeyOverlapping::MakeState(Context& context) const {
  return context.NewState<KeyState>();
}

bool IntervalKeyOverlapping::Process(RowBatch& batch,
                                     OperatorState& state) const {
  auto& s = state.Cast<KeyState>();
  const Selection& selection = batch.selection();
  uint32_t count = batch.size();
  ColumnBuffer buffer = s.context().TakeBuffer(sizeof(int64_t));
  ColumnChunk& chunk = buffer.chunk();
  int64_t* keys = chunk.Values<int64_t>();

  LaneBatch lanes(batch, lanes_, /*lanes=*/nullptr);
  int64_t key = s.key;
  int64_t span_end = s.end;
  uint32_t span_lane = s.lane;
  bool skipped = false;
  for (uint32_t row = 0; row < count; ++row) {
    int64_t start;
    int64_t end;
    LaneBatch::Result result = lanes.Read(row, &start, &end);
    if (result == LaneBatch::Result::kSkip) {
      keys[selection[row]] = kNoKey;
      skipped = true;
      continue;
    }
    if (result != LaneBatch::Result::kOk) {
      s.Fail(LaneBatch::ErrorOf(result,
                                {"INTERVAL KEY OVERLAPPING", "the input"}));
      return false;
    }
    uint32_t lane = lanes.lane(row);
    if (key == kNoKey || lane != span_lane || start > span_end) {
      ++key;
      span_lane = lane;
      span_end = end;
    } else {
      span_end = std::max(span_end, end);
    }
    keys[selection[row]] = key;
  }
  s.key = key;
  s.end = span_end;
  s.lane = span_lane;

  if (skipped) {
    chunk.SizeValidity();
    for (uint32_t row = 0; row < count; ++row) {
      uint32_t batch_row = selection[row];
      chunk.validity.change(batch_row, keys[batch_row] != kNoKey);
    }
  }
  batch.AddColumn(ColumnView::Reference(StorageType{Int64{}}, keys,
                                        skipped ? &chunk.validity : nullptr),
                  std::move(buffer));
  return true;
}

}  // namespace perfetto::trace_processor::core::exec
