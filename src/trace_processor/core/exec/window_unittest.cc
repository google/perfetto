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

#include "src/trace_processor/core/exec/window.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

using Value = std::optional<int64_t>;
using Function = WindowCall::Function;

// Partitions of 3000, 3 and 1997 rows, every seventh value null, so batches
// of kMaxBatchRows rows end inside the first and last partitions. Values
// ascend, so each partition is sorted as a percentile needs.
TEST(WindowTest, ShiftsWithinPartitionsAcrossBatches) {
  constexpr uint32_t kRows = 5000;
  std::vector<int64_t> values(kRows);
  std::vector<uint32_t> groups(kRows);
  std::vector<int64_t> defaults(kRows);
  auto valid = BitVector::CreateWithSize(kRows);
  for (uint32_t i = 0; i < kRows; ++i) {
    values[i] = i;
    valid.change(i, i % 7 != 0);
    groups[i] = i < 3000 ? 0 : (i < 3003 ? 1 : 2);
    defaults[i] = -int64_t{i};
  }
  WindowSpec spec;
  spec.group_column = 1;
  spec.calls.push_back({Function::kLead, 0, 1, 2});
  spec.calls.push_back({Function::kLag, 0, 3, std::nullopt});
  spec.calls.push_back({Function::kLead, 0, 2500, 2});
  spec.calls.push_back({Function::kLag, 0, 0, std::nullopt});
  spec.calls.push_back({Function::kPercentileDisc, 0, 1, std::nullopt, 0.9});
  Window op(std::move(spec));

  for (bool odd_only : {false, true}) {
    Context context;
    OperatorState* state = op.MakeState(context);
    // By output row: value, group, then each call's columns.
    std::vector<std::vector<Value>> got;
    RowBatch in, out;
    auto collect = [&] {
      if (out.size() == 0) {
        return;
      }
      ASSERT_EQ(out.column_count(), 8u);
      std::vector<std::vector<Value>> columns;
      for (uint32_t c = 0; c < 8; ++c) {
        if (c == 1) {
          columns.emplace_back();
          for (uint32_t v : test::ReadColumn<uint32_t>(out, c)) {
            columns.back().emplace_back(v);
          }
        } else {
          columns.push_back(test::ReadNullableColumn<int64_t>(out, c));
        }
      }
      for (uint32_t row = 0; row < out.size(); ++row) {
        got.emplace_back();
        for (const auto& column : columns) {
          got.back().push_back(column[row]);
        }
      }
    };
    for (uint32_t at = 0; at < kRows; at += kMaxBatchRows) {
      uint32_t count = std::min(kMaxBatchRows, kRows - at);
      auto batch_valid = BitVector::CreateWithSize(count);
      for (uint32_t i = 0; i < count; ++i) {
        batch_valid.change(i, valid.is_set(at + i));
      }
      in.Reset();
      test::AddCopy(context,
                    std::vector<int64_t>(values.begin() + at,
                                         values.begin() + at + count),
                    &batch_valid, &in);
      test::AddCopy(context,
                    std::vector<uint32_t>(groups.begin() + at,
                                          groups.begin() + at + count),
                    nullptr, &in);
      test::AddCopy(context,
                    std::vector<int64_t>(defaults.begin() + at,
                                         defaults.begin() + at + count),
                    nullptr, &in);
      in.SetRowCount(count);
      if (odd_only) {
        std::vector<uint32_t> odd;
        for (uint32_t i = 1; i < count; i += 2) {
          odd.push_back(i);
        }
        in.mutable_selection().Keep(base::MakeSpan(odd));
      }
      OpResult result;
      do {
        result = op.Execute(in, out, *state);
        collect();
      } while (result == OpResult::kHaveMoreOutput);
      ASSERT_EQ(result, OpResult::kNeedMoreInput);
    }
    OpResult result;
    do {
      result = op.Finish(out, *state);
      collect();
    } while (result == OpResult::kHaveMoreOutput);
    ASSERT_EQ(result, OpResult::kNeedMoreInput);

    // The same, computed a row at a time.
    std::vector<uint32_t> rows;
    for (uint32_t i = odd_only ? 1 : 0; i < kRows; i += odd_only ? 2 : 1) {
      rows.push_back(i);
    }
    // The value at partition row `p`, else `otherwise`.
    auto at = [&](int64_t p, uint32_t group, Value otherwise) -> Value {
      if (p < 0 || p >= static_cast<int64_t>(rows.size()) ||
          groups[rows[static_cast<size_t>(p)]] != group) {
        return otherwise;
      }
      uint32_t row = rows[static_cast<size_t>(p)];
      return valid.is_set(row) ? Value(values[row]) : std::nullopt;
    };
    // Each group's 90th percentile: of its n values, the one at rank
    // ceil(0.9 * n).
    std::vector<Value> p90(3);
    for (uint32_t group = 0; group < 3; ++group) {
      std::vector<int64_t> held;
      for (uint32_t row : rows) {
        if (groups[row] == group && valid.is_set(row)) {
          held.push_back(values[row]);
        }
      }
      if (!held.empty()) {
        size_t rank = (held.size() * 9 + 9) / 10;
        p90[group] = held[std::max<size_t>(rank, 1) - 1];
      }
    }
    std::vector<std::vector<Value>> want;
    for (size_t p = 0; p < rows.size(); ++p) {
      uint32_t group = groups[rows[p]];
      auto i = static_cast<int64_t>(p);
      Value fallback = defaults[rows[p]];
      want.push_back({at(i, group, {}), group, fallback,
                      at(i + 1, group, fallback), at(i - 3, group, {}),
                      at(i + 2500, group, fallback), at(i, group, {}),
                      p90[group]});
    }
    EXPECT_EQ(got, want) << "odd_only " << odd_only;
  }
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
