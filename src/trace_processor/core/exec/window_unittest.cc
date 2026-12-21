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
#include <string_view>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/exec/window_function.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/object_arena.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

using Value = std::optional<int64_t>;

// Partitions of 3000, 3 and 1997 rows, every seventh value null, so batches
// of kMaxBatchRows rows end inside the first and last partitions.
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
  ObjectArena arena;
  auto shift = [&](std::string_view name, int64_t offset) {
    return *FindFunction(WindowFunctions(), name)->Bind(offset, &arena);
  };
  WindowSpec spec;
  spec.group_column = 1;
  spec.calls.push_back({shift("LEAD", 1), 0, 2});
  spec.calls.push_back({shift("LAG", 3), 0, std::nullopt});
  spec.calls.push_back({shift("LEAD", 2500), 0, 2});
  spec.calls.push_back({shift("LAG", 0), 0, std::nullopt});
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
      ASSERT_EQ(out.column_count(), 7u);
      std::vector<std::vector<Value>> columns;
      for (uint32_t c = 0; c < 7; ++c) {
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
      test::AddCopy(context, base::MakeSpan(values).subspan(at, count),
                    &batch_valid, &in);
      test::AddCopy(context, base::MakeSpan(groups).subspan(at, count), nullptr,
                    &in);
      test::AddCopy(context, base::MakeSpan(defaults).subspan(at, count),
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
    std::vector<std::vector<Value>> want;
    for (size_t p = 0; p < rows.size(); ++p) {
      uint32_t group = groups[rows[p]];
      auto i = static_cast<int64_t>(p);
      Value fallback = defaults[rows[p]];
      want.push_back({at(i, group, {}), group, fallback,
                      at(i + 1, group, fallback), at(i - 3, group, {}),
                      at(i + 2500, group, fallback), at(i, group, {})});
    }
    EXPECT_EQ(got, want) << "odd_only " << odd_only;
  }
}

// Two partitions of ties of 700 rows, so ties and partitions span batches,
// every seventh value null and the first tie of each all null.
TEST(WindowTest, AggregatesUpToEachTieAcrossBatches) {
  constexpr uint32_t kRows = 9000;
  constexpr uint32_t kSplit = 5000;
  constexpr uint32_t kTie = 700;
  auto group_of = [](uint32_t i) { return i < kSplit ? 0u : 1u; };
  auto tie_of = [](uint32_t i) {
    return static_cast<int64_t>((i < kSplit ? i : i - kSplit) / kTie);
  };
  auto is_valid = [&](uint32_t i) { return tie_of(i) != 0 && i % 7 != 0; };

  WindowSpec spec;
  spec.group_column = 1;
  spec.order_columns.push_back(2);
  for (const char* name : {"SUM", "MAX", "COUNT"}) {
    spec.aggregates.push_back(test::IntAggregate(name, 0));
  }
  Window op(std::move(spec));

  for (bool odd_only : {false, true}) {
    Context context;
    OperatorState* state = op.MakeState(context);
    std::vector<std::vector<Value>> got;
    RowBatch in, out;
    auto collect = [&] {
      if (out.size() == 0) {
        return;
      }
      ASSERT_EQ(out.column_count(), 6u);
      std::vector<std::vector<Value>> columns;
      for (uint32_t c : {0u, 3u, 4u, 5u}) {
        columns.push_back(test::ReadNullableColumn<int64_t>(out, c));
      }
      for (uint32_t row = 0; row < out.size(); ++row) {
        got.emplace_back();
        for (const auto& column : columns) {
          got.back().push_back(column[row]);
        }
      }
    };
    std::vector<uint32_t> rows;
    for (uint32_t at = 0; at < kRows; at += kMaxBatchRows) {
      uint32_t count = std::min(kMaxBatchRows, kRows - at);
      std::vector<int64_t> values, ties;
      std::vector<uint32_t> groups, odd;
      auto valid = BitVector::CreateWithSize(count);
      for (uint32_t i = 0; i < count; ++i) {
        values.push_back(at + i);
        groups.push_back(group_of(at + i));
        ties.push_back(tie_of(at + i));
        valid.change(i, is_valid(at + i));
        if (i % 2 == 1) {
          odd.push_back(i);
        }
        if (!odd_only || i % 2 == 1) {
          rows.push_back(at + i);
        }
      }
      in.Reset();
      test::AddCopy(context, base::MakeSpan(values), &valid, &in);
      test::AddCopy(context, base::MakeSpan(groups), nullptr, &in);
      test::AddCopy(context, base::MakeSpan(ties), nullptr, &in);
      in.SetRowCount(count);
      if (odd_only) {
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

    // The same, computed a tie at a time.
    std::vector<std::vector<Value>> want;
    int64_t sum = 0;
    int64_t count = 0;
    Value max;
    for (size_t from = 0; from < rows.size();) {
      uint32_t first = rows[from];
      if (from == 0 || group_of(rows[from - 1]) != group_of(first)) {
        sum = count = 0;
        max = std::nullopt;
      }
      size_t to = from;
      for (; to < rows.size() && group_of(rows[to]) == group_of(first) &&
             tie_of(rows[to]) == tie_of(first);
           ++to) {
        if (is_valid(rows[to])) {
          sum += rows[to];
          max = rows[to];
          ++count;
        }
      }
      for (; from < to; ++from) {
        uint32_t row = rows[from];
        want.push_back({is_valid(row) ? Value(row) : std::nullopt,
                        count ? Value(sum) : std::nullopt, max, count});
      }
    }
    EXPECT_EQ(got, want) << "odd_only " << odd_only;
  }
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
