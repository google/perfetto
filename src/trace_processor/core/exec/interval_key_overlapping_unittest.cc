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
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/interval_lanes.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

struct Row {
  std::optional<int64_t> ts;
  std::optional<int64_t> dur;
  uint32_t lane = 0;
};

class IntervalKeyOverlappingTest : public ::testing::Test {
 protected:
  IntervalKeyOverlappingTest() : op_(Lanes()) {
    state_ = op_.MakeState(context_);
  }

  static IntervalLaneSpec Lanes() {
    IntervalLaneSpec lanes;
    lanes.ts_column = 0;
    lanes.dur_column = 1;
    lanes.key_columns = {2};
    lanes.group_column = 2;
    return lanes;
  }

  // The keys of `rows` in a new run, fed `chunk` rows at a time.
  std::vector<std::optional<int64_t>> Keys(std::vector<Row> rows,
                                           size_t chunk) {
    test::NewRun(context_);
    std::vector<std::optional<int64_t>> keys;
    for (size_t at = 0; at < rows.size(); at += chunk) {
      size_t count = std::min(chunk, rows.size() - at);
      std::vector<int64_t> ts;
      std::vector<int64_t> dur;
      std::vector<uint32_t> lanes;
      BitVector has_ts;
      BitVector has_dur;
      for (size_t i = at; i < at + count; ++i) {
        ts.push_back(rows[i].ts.value_or(0));
        dur.push_back(rows[i].dur.value_or(0));
        lanes.push_back(rows[i].lane);
        has_ts.push_back(rows[i].ts.has_value());
        has_dur.push_back(rows[i].dur.has_value());
      }
      RowBatch batch;
      test::AddCopy(context_, base::MakeSpan(ts), &has_ts, &batch);
      test::AddCopy(context_, base::MakeSpan(dur), &has_dur, &batch);
      test::AddCopy(context_, base::MakeSpan(lanes), nullptr, &batch);
      batch.SetRowCount(static_cast<uint32_t>(count));
      if (!op_.Process(batch, *state_)) {
        return {};
      }
      for (std::optional<int64_t> key :
           test::ReadNullableColumn<int64_t>(batch, 3)) {
        keys.push_back(key);
      }
    }
    return keys;
  }

  Context context_;
  IntervalKeyOverlapping op_;
  OperatorState* state_;
};

TEST_F(IntervalKeyOverlappingTest, OverlappingAndAbuttingShareAKey) {
  EXPECT_THAT(Keys({{0, 10}, {5, 2}, {10, 5}, {16, 1}}, kMaxBatchRows),
              testing::ElementsAre(0, 0, 0, 1));
}

TEST_F(IntervalKeyOverlappingTest, LongIntervalBridgesShorterOnes) {
  EXPECT_THAT(
      Keys({{0, 100}, {1, 1}, {50, 1}, {100, 0}, {101, 0}}, kMaxBatchRows),
      testing::ElementsAre(0, 0, 0, 0, 1));
}

TEST_F(IntervalKeyOverlappingTest, LanesNeverShareAKey) {
  EXPECT_THAT(Keys({{0, 10, 7}, {5, 10, 7}, {5, 10, 3}}, kMaxBatchRows),
              testing::ElementsAre(0, 0, 1));
}

TEST_F(IntervalKeyOverlappingTest, RowsWithoutBoundsHaveNoKey) {
  EXPECT_THAT(Keys({{std::nullopt, 5}, {0, 10}, {3, std::nullopt}, {10, 1}},
                   kMaxBatchRows),
              testing::ElementsAre(std::nullopt, 0, std::nullopt, 0));
}

TEST_F(IntervalKeyOverlappingTest, NegativeBoundsFail) {
  Keys({{0, -1}}, kMaxBatchRows);
  EXPECT_THAT(
      context_.error().message(),
      testing::HasSubstr("INTERVAL KEY OVERLAPPING: the input has a row whose "
                         "ts or dur is below zero"));
  EXPECT_THAT(Keys({{0, 1}}, kMaxBatchRows), testing::ElementsAre(0));
}

TEST_F(IntervalKeyOverlappingTest, MatchesTheDefinitionAcrossBatchSizes) {
  std::vector<Row> rows;
  uint64_t rand = 42;
  for (uint32_t lane = 0; lane < 20; ++lane) {
    int64_t ts = 0;
    for (uint32_t i = 0; i < 250; ++i) {
      rand = rand * 6364136223846793005u + 1442695040888963407u;
      ts += static_cast<int64_t>((rand >> 33) % 8);
      rows.push_back({ts, static_cast<int64_t>((rand >> 20) % 10), lane});
    }
  }
  // A row starts a span unless an earlier one of its lane reaches it.
  std::vector<std::optional<int64_t>> expected;
  int64_t key = -1;
  for (size_t i = 0; i < rows.size(); ++i) {
    bool reached = false;
    for (size_t j = 0; j < i && !reached; ++j) {
      reached = rows[j].lane == rows[i].lane &&
                *rows[j].ts + *rows[j].dur >= *rows[i].ts;
    }
    key += reached ? 0 : 1;
    expected.push_back(key);
  }
  for (size_t chunk : {size_t{1}, size_t{13}, size_t{kMaxBatchRows}}) {
    EXPECT_EQ(Keys(rows, chunk), expected) << chunk;
  }
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
