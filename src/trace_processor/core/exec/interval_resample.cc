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

#include "src/trace_processor/core/exec/interval_resample.h"

#include <algorithm>
#include <cstdint>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/utils.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/interval_lanes.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"

namespace perfetto::trace_processor::core::exec {

struct IntervalResample::State : OperatorState {
  explicit State(Context& c) : OperatorState(c) {}

  // A single input interval can fill several output batches.
  uint32_t& row = NewValue<uint32_t>();
  int64_t& ts = NewValue<int64_t>();
  int64_t& end = NewValue<int64_t>();
  int64_t& weight = NewValue<int64_t>();
  int64_t& width = NewValue<int64_t>();
  int64_t& period = NewValue<int64_t>(-1);
  int64_t& total = NewValue<int64_t>();

  void Emit(BoundsColumns* columns, uint32_t index) {
    if (!columns->taken()) {
      columns->Take(context());
    }
    columns->ts[index] = period;
    columns->dur[index] = total;
    period = -1;
    total = 0;
  }
};

void IntervalResample::DescribeColumns(StepColumns* out) const {
  out->keeps = StepColumns::KeepNone{};
  out->added = 2;
  DescribeLaneReads(lanes_, out);
  out->reads.push_back(width_);
  out->reads.push_back(weight_);
}

OperatorState* IntervalResample::MakeState(Context& context) const {
  return context.NewState<State>();
}

OpResult IntervalResample::Execute(const RowBatch& in,
                                   RowBatch& out,
                                   OperatorState& state) const {
  auto& s = static_cast<State&>(state);
  out.Reset();
  LaneBatch intervals(in, lanes_, nullptr);
  FlatColumnReader<int64_t> widths(in, width_);
  FlatColumnReader<int64_t> weights(in, weight_);
  BoundsColumns columns;
  uint32_t count = 0;
  while (s.row < in.size() || s.ts < s.end) {
    if (s.ts == s.end) {
      uint32_t row = s.row++;
      int64_t start;
      int64_t end;
      auto result = intervals.Read(row, &start, &end);
      if (result == LaneBatch::Result::kSkip) {
        continue;
      }
      if (result != LaneBatch::Result::kOk) {
        s.Fail(LaneBatch::ErrorOf(result, {"INTERVAL RESAMPLE", "input"}));
        return OpResult::kError;
      }
      if (start == end) {
        continue;
      }
      if (start < s.end) {
        s.Fail(base::ErrStatus("INTERVAL RESAMPLE: overlapping intervals"));
        return OpResult::kError;
      }
      int64_t width;
      if (!widths.Read(row, &width) || width <= 0 ||
          (s.width != 0 && width != s.width)) {
        s.Fail(
            base::ErrStatus("INTERVAL RESAMPLE: expected a constant "
                            "positive period"));
        return OpResult::kError;
      }
      if (!weights.Read(row, &s.weight)) {
        s.Fail(base::ErrStatus("INTERVAL RESAMPLE: null weight"));
        return OpResult::kError;
      }
      s.width = width;
      s.ts = start;
      s.end = end;
    }

    int64_t offset = s.ts % s.width;
    int64_t period = s.ts - offset;
    if (s.period >= 0 && period != s.period) {
      s.Emit(&columns, count++);
      if (count == kMaxBatchRows) {
        columns.AddTo(&out);
        out.SetRowCount(count);
        return OpResult::kHaveMoreOutput;
      }
    }
    s.period = period;
    // The next boundary can exceed INT64_MAX even when the interval fits.
    int64_t take = std::min(s.end - s.ts, s.width - offset);
    int64_t weighted;
    if (!base::CheckedMul(take, s.weight, &weighted) ||
        !base::CheckedAdd(s.total, weighted, &s.total)) {
      s.Fail(base::ErrStatus("INTERVAL RESAMPLE: weighted duration overflow"));
      return OpResult::kError;
    }
    s.ts += take;
  }
  s.row = 0;
  if (count) {
    columns.AddTo(&out);
    out.SetRowCount(count);
  }
  return OpResult::kNeedMoreInput;
}

OpResult IntervalResample::Finish(RowBatch& out, OperatorState& state) const {
  auto& s = static_cast<State&>(state);
  out.Reset();
  if (s.period >= 0) {
    BoundsColumns columns;
    s.Emit(&columns, 0);
    columns.AddTo(&out);
    out.SetRowCount(1);
  }
  return OpResult::kNeedMoreInput;
}

}  // namespace perfetto::trace_processor::core::exec
