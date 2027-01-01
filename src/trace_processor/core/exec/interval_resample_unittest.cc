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

#include <cstdint>
#include <utility>
#include <vector>

#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

struct Interval {
  int64_t ts;
  int64_t dur;
  int64_t weight;
};

void SetInput(Context& context, RowBatch* in, Interval row, int64_t width) {
  in->Reset();
  for (int64_t value : {row.ts, row.dur, width, row.weight}) {
    test::AddCopy<int64_t>(context, {&value, &value + 1}, nullptr, in);
  }
  in->SetRowCount(1);
}

TEST(IntervalResampleTest, MatchesPerNanosecondTotalsAcrossBatches) {
  constexpr int64_t kLong = 7 * kMaxBatchRows + 3;
  const Interval input[] = {{1, 2, 3},
                            {3, 3, -2},
                            {21, kLong, 4},
                            {21 + kLong, 2, -1},
                            {40 + kLong, 3, 0}};
  Context context;
  IntervalResample op({0, 1, {}, 0}, 2, 3);
  auto state = op.MakeState(context);
  for (int64_t width : {1, 7, 23}) {
    SCOPED_TRACE(width);
    test::NewRun(context);
    RowBatch in, out;
    std::vector<std::pair<int64_t, int64_t>> expected, actual;
    auto collect = [&] {
      for (uint32_t i = 0; i < out.size(); ++i) {
        actual.emplace_back(out.Value<int64_t>(0, i), out.Value<int64_t>(1, i));
      }
    };
    for (Interval row : input) {
      // Count each nanosecond independently of the operator's splitting logic.
      for (int64_t t = row.ts; t < row.ts + row.dur; ++t) {
        int64_t start = t / width * width;
        if (expected.empty() || expected.back().first != start) {
          expected.emplace_back(start, 0);
        }
        expected.back().second += row.weight;
      }
      SetInput(context, &in, row, width);
      while (op.Execute(in, out, *state) == OpResult::kHaveMoreOutput) {
        ASSERT_GT(out.size(), 0u);
        collect();
        ASSERT_LE(actual.size(), expected.size());
      }
      ASSERT_FALSE(state->failed());
      collect();
    }
    ASSERT_EQ(op.Finish(out, *state), OpResult::kNeedMoreInput);
    collect();
    EXPECT_EQ(actual, expected);
  }
}

TEST(IntervalResampleTest, NewRunClearsPartialPeriodAfterError) {
  Context context;
  IntervalResample op({0, 1, {}, 0}, 2, 3);
  auto state = op.MakeState(context);
  RowBatch in, out;
  SetInput(context, &in, {4, 5, 2}, 10);
  ASSERT_EQ(op.Execute(in, out, *state), OpResult::kNeedMoreInput);
  ASSERT_EQ(out.size(), 0u);
  SetInput(context, &in, {8, 1, 1}, 10);
  ASSERT_EQ(op.Execute(in, out, *state), OpResult::kError);

  test::NewRun(context);
  SetInput(context, &in, {1, 2, 3}, 5);
  ASSERT_EQ(op.Execute(in, out, *state), OpResult::kNeedMoreInput);
  ASSERT_EQ(out.size(), 0u);
  ASSERT_EQ(op.Finish(out, *state), OpResult::kNeedMoreInput);
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(out.Value<int64_t>(0, 0), 0);
  EXPECT_EQ(out.Value<int64_t>(1, 0), 6);
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
