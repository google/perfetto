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

#include "src/trace_processor/core/exec/intervals_from_events.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

// An input row: ts, lane key and close value.
struct Event {
  std::optional<int64_t> ts;
  int64_t key = 0;
  std::optional<int64_t> close;
};

// An output row: ts, lane key and dur.
using Out = std::tuple<std::optional<int64_t>, int64_t, std::optional<int64_t>>;

// Input columns: ts, key, close, group number.
IntervalsFromEventsSpec MakeSpec(bool keyed, bool closes) {
  IntervalsFromEventsSpec spec;
  spec.ts_column = 0;
  if (keyed) {
    spec.group_column = 3;
  }
  if (closes) {
    spec.close_column = 2;
  }
  return spec;
}

struct Output {
  std::vector<Out> rows;
  std::optional<std::string> error;
};

// Runs `op` over `input` in batches of `chunk` rows, each in buffers of its
// own. If `keep_odd`, each batch keeps only its odd rows.
Output RunOp(const IntervalsFromEvents& op,
             base::Span<const Event> input,
             uint32_t chunk,
             bool keep_odd = false) {
  Context context;
  OperatorState* state = op.MakeState(context);
  Output run;
  RowBatch in, out;
  auto collect = [&] {
    if (!out.size()) {
      return;
    }
    EXPECT_EQ(out.column_count(), 5u);
    auto ts = test::ReadNullableColumn<int64_t>(out, 0);
    auto keys = test::ReadColumn<int64_t>(out, 1);
    auto durs = test::ReadNullableColumn<int64_t>(out, 4);
    for (uint32_t row = 0; row < out.size(); ++row) {
      run.rows.emplace_back(ts[row], keys[row], durs[row]);
    }
  };
  uint32_t groups = 0;
  std::optional<int64_t> last_key;
  for (size_t at = 0; at < input.size(); at += chunk) {
    auto count =
        static_cast<uint32_t>(std::min<size_t>(chunk, input.size() - at));
    std::vector<int64_t> ts(count), key(count), close(count);
    std::vector<uint32_t> group(count);
    auto ts_valid = BitVector::CreateWithSize(count);
    auto close_valid = BitVector::CreateWithSize(count);
    for (uint32_t row = 0; row < count; ++row) {
      const Event& e = input[at + row];
      ts_valid.change(row, e.ts.has_value());
      ts[row] = e.ts.value_or(0);
      key[row] = e.key;
      close_valid.change(row, e.close.has_value());
      close[row] = e.close.value_or(0);
      if (key[row] != last_key) {
        last_key = key[row];
        ++groups;
      }
      group[row] = groups - 1;
    }
    in.Reset();
    test::AddCopy(context, base::MakeSpan(ts), &ts_valid, &in);
    test::AddCopy(context, base::MakeSpan(key), nullptr, &in);
    test::AddCopy(context, base::MakeSpan(close), &close_valid, &in);
    test::AddCopy(context, base::MakeSpan(group), nullptr, &in);
    in.SetRowCount(count);
    if (keep_odd) {
      std::vector<uint32_t> odd;
      for (uint32_t row = 1; row < count; row += 2) {
        odd.push_back(row);
      }
      in.mutable_selection().Keep({odd.data(), odd.data() + odd.size()});
    }
    OpResult result = op.Execute(in, out, *state);
    if (result == OpResult::kError) {
      run.error = context.error().message();
      return run;
    }
    EXPECT_EQ(result, OpResult::kNeedMoreInput);
    collect();
  }
  EXPECT_EQ(op.Finish(out, *state), OpResult::kNeedMoreInput);
  collect();
  return run;
}

TEST(IntervalsFromEventsTest, ReadsOnlyTheRowsKept) {
  IntervalsFromEvents op(MakeSpec(/*keyed=*/true, /*closes=*/true));
  std::vector<Event> input;
  for (int64_t i = 0; i < 10; ++i) {
    input.push_back({i, i / 6, 100});
  }
  // Rows 1, 3, 5 of lane 0 and 7, 9 of lane 1, in batches of four.
  Output run = RunOp(op, input, 4, /*keep_odd=*/true);
  EXPECT_EQ(run.rows,
            (std::vector<Out>{
                {1, 0, 2}, {3, 0, 2}, {5, 0, 95}, {7, 1, 2}, {9, 1, 91}}));
}

TEST(IntervalsFromEventsTest, ARunStartsAfresh) {
  IntervalsFromEvents op(MakeSpec(/*keyed=*/false, /*closes=*/false));
  Context context;
  OperatorState* state = op.MakeState(context);
  std::vector<int64_t> ts = {1, 3};
  for (int i = 0; i < 2; ++i) {
    test::NewRun(context);
    RowBatch in, out;
    test::AddCopy(context, base::MakeSpan(ts), nullptr, &in);
    in.SetRowCount(2);
    // The first run ends before its batch is output.
    EXPECT_EQ(op.Execute(in, out, *state), OpResult::kNeedMoreInput);
    EXPECT_EQ(out.size(), 0u);
  }
  RowBatch out;
  EXPECT_EQ(op.Finish(out, *state), OpResult::kNeedMoreInput);
  EXPECT_EQ(test::ReadColumn<int64_t>(out, 1), (std::vector<int64_t>{2, -1}));
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
