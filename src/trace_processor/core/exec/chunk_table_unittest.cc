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

#include "src/trace_processor/core/exec/chunk_table.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

TEST(ChunkTableTest, EmptyTable) {
  StringPool pool;
  ChunkTableBuilder builder({"a", "b"}, &pool);
  std::shared_ptr<const ChunkTable> table = builder.Build();
  EXPECT_EQ(table->row_count(), 0u);
  EXPECT_EQ(table->chunk_count(), 0u);
  EXPECT_TRUE(table->columns()[0].is_null_only);
  EXPECT_TRUE(table->columns()[1].is_null_only);

  ChunkTableScan scan(table, {0, 1});
  Context ctx;
  OperatorState* state = scan.MakeState(ctx);
  RowBatch batch;
  EXPECT_FALSE(scan.GetData(batch, *state));
}

TEST(ChunkTableTest, AllColumnKindsProjectionAndRewind) {
  StringPool pool;
  StringPool::Id s_foo = pool.InternString("foo");
  StringPool::Id s_bar = pool.InternString("bar");

  std::vector<int64_t> flat_vals = {10, 20, 30, 40};
  BitVector flat_valid = BitVector::CreateWithSize(4, true);
  flat_valid.clear(2);

  // Sparse Int64 column: rows {0, 3} valid -> values {100, 300}.
  BitVector sparse_valid = BitVector::CreateWithSize(4, false);
  sparse_valid.set(0);
  sparse_valid.set(3);
  std::vector<uint32_t> popcount = {0};
  std::vector<int64_t> sparse_data = {100, 300};

  std::vector<Variant> variant_vals = {
      Variant::Int64(7),
      Variant::String(s_foo),
      Variant::Null(),
      Variant::String(s_bar),
  };

  std::vector<ColumnView> views = {
      ColumnView::Reference(StorageType{Int64{}}, flat_vals.data(),
                            &flat_valid),
      ColumnView::Sequence(nullptr, 0),
      ColumnView::Sparse(StorageType{Int64{}}, sparse_data.data(),
                         &sparse_valid, popcount.data()),
      ColumnView::Variants(variant_vals.data()),
  };
  Selection sel;
  sel.Reset(4);

  ChunkTableBuilder builder({"flat", "seq", "sparse", "var"}, &pool);
  builder.Append(views, sel);
  std::shared_ptr<const ChunkTable> table = builder.Build();

  ASSERT_EQ(table->row_count(), 4u);
  ASSERT_EQ(table->chunk_count(), 1u);
  for (uint32_t c = 0; c < 4; ++c) {
    EXPECT_FALSE(table->columns()[c].is_null_only);
  }

  // Project columns (0, 2, 3) and scan twice using Rewind().
  ChunkTableScan scan(table, {0, 2, 3});
  Context ctx;
  OperatorState* state = scan.MakeState(ctx);
  for (int run = 0; run < 2; ++run) {
    RowBatch out;
    ASSERT_TRUE(scan.GetData(out, *state));
    ASSERT_EQ(out.size(), 4u);
    ASSERT_EQ(out.column_count(), 3u);

    std::vector<std::optional<int64_t>> got_flat;
    std::vector<std::optional<int64_t>> got_sparse;
    for (uint32_t r = 0; r < 4; ++r) {
      got_flat.push_back(out.IsValid(0, r)
                             ? std::optional<int64_t>(out.Value<int64_t>(0, r))
                             : std::nullopt);
      got_sparse.push_back(
          out.IsValid(1, r) ? std::optional<int64_t>(out.Value<int64_t>(1, r))
                            : std::nullopt);
    }
    EXPECT_THAT(got_flat, testing::ElementsAre(10, 20, std::nullopt, 40));
    EXPECT_THAT(got_sparse,
                testing::ElementsAre(100, std::nullopt, std::nullopt, 300));
    EXPECT_EQ(out.column(2).At<Variant>(0).AsInt64(), 7);
    EXPECT_EQ(out.column(2).At<Variant>(1).AsString(), s_foo);
    EXPECT_TRUE(out.column(2).At<Variant>(2).type.Is<Null>());
    EXPECT_EQ(out.column(2).At<Variant>(3).AsString(), s_bar);

    EXPECT_FALSE(scan.GetData(out, *state));
    scan.Rewind(*state);
  }
}

TEST(ChunkTableTest, SpansMultipleChunksAndHandlesNonPrefixSelection) {
  StringPool pool;
  constexpr uint32_t kTotal = kMaxBatchRows + 123;
  std::vector<int64_t> vals(kTotal);
  for (uint32_t i = 0; i < kTotal; ++i) {
    vals[i] = static_cast<int64_t>(i * 3);
  }

  ChunkTableBuilder builder({"v"}, &pool);
  for (uint32_t offset = 0; offset < kTotal; offset += 500) {
    uint32_t n = std::min(500u, kTotal - offset);
    ColumnView view =
        ColumnView::Reference(StorageType{Int64{}}, vals.data() + offset);
    Selection sel;
    sel.Reset(n);
    // Keep rows in reverse order to exercise non-prefix selection copy.
    sel.Reverse();
    builder.Append({&view, &view + 1}, sel);
  }
  std::shared_ptr<const ChunkTable> table = builder.Build();
  ASSERT_EQ(table->row_count(), kTotal);
  EXPECT_EQ(table->chunk_count(), 2u);

  ChunkTableScan scan(table, {0});
  Context ctx;
  OperatorState* state = scan.MakeState(ctx);
  RowBatch out;
  uint32_t seen = 0;
  while (scan.GetData(out, *state)) {
    for (uint32_t i = 0; i < out.size(); ++i, ++seen) {
      uint32_t chunk_base = (seen / 500) * 500;
      uint32_t chunk_len = std::min(500u, kTotal - chunk_base);
      uint32_t local = seen - chunk_base;
      ASSERT_EQ(out.Value<int64_t>(0, i),
                static_cast<int64_t>((chunk_base + chunk_len - 1 - local) * 3));
    }
  }
  EXPECT_EQ(seen, kTotal);
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
