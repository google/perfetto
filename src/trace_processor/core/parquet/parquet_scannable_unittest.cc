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

#include "src/trace_processor/core/parquet/parquet_scannable.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/trace_processor/io.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/duplicate_types.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/sort_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/dataframe/typed_cursor.h"
#include "src/trace_processor/core/exec/dataframe_scannable.h"
#include "src/trace_processor/core/parquet/parquet_codec.h"
#include "src/trace_processor/core/parquet/parquet_serializer.h"
#include "src/trace_processor/util/decompressor.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::parquet {
namespace {

class CountingMemoryReader final : public io::RandomAccessReader {
 public:
  explicit CountingMemoryReader(const std::vector<uint8_t>* buf) : buf_(buf) {}

  base::Status ReadAt(uint64_t offset,
                      void* data,
                      size_t size,
                      size_t* bytes_read) override {
    ++read_count_;
    if (offset >= buf_->size()) {
      *bytes_read = 0;
      return base::OkStatus();
    }
    size_t n = std::min(size, buf_->size() - static_cast<size_t>(offset));
    memcpy(data, buf_->data() + offset, n);
    *bytes_read = n;
    bytes_read_ += n;
    return base::OkStatus();
  }

  base::Status GetSize(uint64_t* size) override {
    *size = buf_->size();
    return base::OkStatus();
  }

  void ResetCounters() {
    read_count_ = 0;
    bytes_read_ = 0;
  }
  uint32_t read_count() const { return read_count_; }
  size_t bytes_read() const { return bytes_read_; }

 private:
  const std::vector<uint8_t>* buf_;
  uint32_t read_count_ = 0;
  size_t bytes_read_ = 0;
};

static constexpr auto kTestSpec = dataframe::CreateTypedDataframeSpec(
    {"id", "ts", "val", "score", "name"},
    dataframe::CreateTypedColumnSpec(Id(), NonNull(), IdSorted()),
    dataframe::CreateTypedColumnSpec(Int64(), NonNull(), Sorted()),
    dataframe::CreateTypedColumnSpec(Int32(), Nullable(), Unsorted()),
    dataframe::CreateTypedColumnSpec(Double(), Nullable(), Unsorted()),
    dataframe::CreateTypedColumnSpec(String(), Nullable(), Unsorted()));

std::vector<ParquetColumnSpec> MakeColumnSpecs(
    const exec::Scannable& scannable) {
  std::vector<ParquetColumnSpec> out;
  for (uint32_t i = 0; i < scannable.column_count(); ++i) {
    out.push_back(ParquetColumnSpec{std::string(scannable.column_name(i)),
                                    scannable.column_info(i)});
  }
  return out;
}

TEST(ParquetScannableTest, RoundTripPointLookupsAndPruning) {
  if (!util::IsZstdSupported()) {
    GTEST_SKIP() << "Zstd not enabled";
  }

  StringPool write_pool;
  auto df = dataframe::Dataframe::CreateFromTypedSpec(kTestSpec, &write_pool);
  StringPool::Id s_a = write_pool.InternString("alpha");
  StringPool::Id s_b = write_pool.InternString("beta");

  // 3 row groups: [0..65535], [65536..131071], [131072..131121].
  constexpr uint32_t kRows = 2 * kRowGroupRows + 50;
  for (uint32_t i = 0; i < kRows; ++i) {
    int64_t ts = static_cast<int64_t>(i) * 10;
    std::optional<int32_t> val =
        (i % 4 == 0) ? std::nullopt
                     : std::optional<int32_t>(static_cast<int32_t>(i) - 100);
    std::optional<double> score =
        (i % 5 == 0) ? std::nullopt
                     : std::optional<double>(static_cast<double>(i) * 0.25);
    std::optional<StringPool::Id> name =
        (i % 2 == 0)
            ? std::optional<StringPool::Id>(s_a)
            : (i % 3 == 0 ? std::nullopt : std::optional<StringPool::Id>(s_b));
    df.InsertUnchecked(kTestSpec, std::monostate{}, ts, val, score, name);
  }
  df.Finalize();

  exec::DataframeScannable df_scannable(&df);
  std::vector<uint8_t> bytes;
  ASSERT_TRUE(SerializeToParquet(df_scannable, &bytes).ok());

  CountingMemoryReader reader(&bytes);
  StringPool read_pool;
  std::vector<ParquetColumnSpec> col_specs = MakeColumnSpecs(df_scannable);
  auto opened = ParquetScannable::Open(
      &reader, 0, bytes.size(), &read_pool,
      base::Span<const ParquetColumnSpec>(col_specs.data(),
                                          col_specs.data() + col_specs.size()));
  ASSERT_TRUE(opened.ok()) << opened.status().message();
  std::unique_ptr<ParquetScannable> pq = std::move(*opened);

  // 1. Exact ID point lookup in RG2: only 1 coalesced read, then 0 on hit.
  reader.ResetCounters();
  {
    dataframe::TypedCursor cursor(
        pq.get(), {dataframe::FilterSpec{0, 0, Eq{}, std::nullopt}}, {},
        {0, 1, 2, 3, 4});
    uint32_t target = 2 * kRowGroupRows + 17;
    cursor.SetFilterValueUnchecked(0, static_cast<int64_t>(target));
    cursor.ExecuteUnchecked();
    ASSERT_FALSE(cursor.Eof());
    EXPECT_EQ(cursor.GetCellUnchecked<0>(kTestSpec), target);
    EXPECT_EQ(cursor.GetCellUnchecked<1>(kTestSpec),
              static_cast<int64_t>(target) * 10);
    EXPECT_EQ(cursor.GetCellUnchecked<2>(kTestSpec),
              static_cast<int32_t>(target) - 100);
    EXPECT_EQ(cursor.GetCellUnchecked<3>(kTestSpec),
              static_cast<double>(target) * 0.25);
    auto name_id = cursor.GetCellUnchecked<4>(kTestSpec);
    ASSERT_TRUE(name_id.has_value());
    EXPECT_EQ(read_pool.Get(*name_id).ToStdString(), "beta");
    cursor.Next();
    EXPECT_TRUE(cursor.Eof());
    EXPECT_EQ(reader.read_count(), 1u);

    // Second lookup in same row group hits L1 cache with 0 reads.
    reader.ResetCounters();
    cursor.SetFilterValueUnchecked(0, static_cast<int64_t>(target + 1));
    cursor.ExecuteUnchecked();
    ASSERT_FALSE(cursor.Eof());
    EXPECT_EQ(cursor.GetCellUnchecked<0>(kTestSpec), target + 1);
    EXPECT_EQ(cursor.GetCellUnchecked<1>(kTestSpec),
              static_cast<int64_t>(target + 1) * 10);
    EXPECT_EQ(reader.read_count(), 0u);
  }

  // 2. Zone-map pruning on `ts >= rg2_start * 10` skips RG0 and RG1 (0 reads
  // because RG2 is already cached).
  reader.ResetCounters();
  {
    dataframe::TypedCursor cursor(
        pq.get(), {dataframe::FilterSpec{1, 0, Ge{}, std::nullopt}}, {},
        {0, 1});
    int64_t min_ts = static_cast<int64_t>(2 * kRowGroupRows + 40) * 10;
    cursor.SetFilterValueUnchecked(0, min_ts);
    uint32_t count = 0;
    for (cursor.ExecuteUnchecked(); !cursor.Eof(); cursor.Next()) {
      EXPECT_GE(cursor.GetCellUnchecked<1>(kTestSpec), min_ts);
      ++count;
    }
    EXPECT_EQ(count, 10u);
    EXPECT_EQ(reader.read_count(), 0u);
  }

  // 3. Backwards scan via ORDER BY id DESC on a small ID range.
  {
    dataframe::TypedCursor cursor(
        pq.get(),
        {dataframe::FilterSpec{0, 0, Ge{}, std::nullopt},
         dataframe::FilterSpec{0, 1, Lt{}, std::nullopt}},
        {dataframe::SortSpec{0, dataframe::SortDirection::kDescending}},
        {0, 1});
    cursor.SetFilterValueUnchecked(0, int64_t{5});
    cursor.SetFilterValueUnchecked(1, int64_t{10});
    std::vector<uint32_t> ids;
    for (cursor.ExecuteUnchecked(); !cursor.Eof(); cursor.Next()) {
      ids.push_back(cursor.GetCellUnchecked<0>(kTestSpec));
    }
    EXPECT_THAT(ids, testing::ElementsAre(9u, 8u, 7u, 6u, 5u));
  }

  // 4. IN list pruning on `ts` touches only the matching row group.
  reader.ResetCounters();
  {
    dataframe::TypedCursor cursor(
        pq.get(), {dataframe::FilterSpec{1, 0, In{}, std::nullopt}}, {},
        {0, 1});
    dataframe::TypedCursor::FilterValue vals[2] = {
        int64_t{static_cast<int64_t>(2 * kRowGroupRows + 5) * 10},
        int64_t{static_cast<int64_t>(2 * kRowGroupRows + 45) * 10},
    };
    cursor.SetFilterValueListUnchecked(0, vals, 2);
    std::vector<uint32_t> ids;
    for (cursor.ExecuteUnchecked(); !cursor.Eof(); cursor.Next()) {
      ids.push_back(cursor.GetCellUnchecked<0>(kTestSpec));
    }
    EXPECT_THAT(ids, testing::ElementsAre(2 * kRowGroupRows + 5,
                                          2 * kRowGroupRows + 45));
    EXPECT_EQ(reader.read_count(), 0u);  // RG2 already cached; RG0/RG1 pruned.
  }

  // 5. Standalone footer-inferred schema (no manifest spec) + non-zero base
  // offset (like an embedded TAR entry).
  {
    std::vector<uint8_t> prefixed(128, 0xAB);
    prefixed.insert(prefixed.end(), bytes.begin(), bytes.end());
    CountingMemoryReader offset_reader(&prefixed);
    auto inferred =
        ParquetScannable::Open(&offset_reader, 128, bytes.size(), &read_pool,
                               base::Span<const ParquetColumnSpec>());
    ASSERT_TRUE(inferred.ok()) << inferred.status().message();
    EXPECT_EQ((*inferred)->column_count(), 4u);
    EXPECT_EQ((*inferred)->row_count(), kRows);
    EXPECT_EQ((*inferred)->column_name(0), "ts");
    EXPECT_EQ((*inferred)->column_name(3), "name");
  }
}

TEST(ParquetScannableTest, EmptyAndAllNullColumns) {
  if (!util::IsZstdSupported()) {
    GTEST_SKIP() << "Zstd not enabled";
  }

  static constexpr auto kNullableSpec = dataframe::CreateTypedDataframeSpec(
      {"id", "opt"},
      dataframe::CreateTypedColumnSpec(Id(), NonNull(), IdSorted()),
      dataframe::CreateTypedColumnSpec(Int64(), Nullable(), Unsorted()));

  StringPool pool;
  // Empty table.
  {
    auto empty =
        dataframe::Dataframe::CreateFromTypedSpec(kNullableSpec, &pool);
    empty.Finalize();
    exec::DataframeScannable sc(&empty);
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(SerializeToParquet(sc, &bytes).ok());
    CountingMemoryReader reader(&bytes);
    auto specs = MakeColumnSpecs(sc);
    auto pq =
        ParquetScannable::Open(&reader, 0, bytes.size(), &pool,
                               base::Span<const ParquetColumnSpec>(
                                   specs.data(), specs.data() + specs.size()));
    ASSERT_TRUE(pq.ok()) << pq.status().message();
    EXPECT_EQ((*pq)->row_count(), 0u);
    EXPECT_TRUE((*pq)->column_info(1).all_null);
  }

  // All-null column with non-zero rows.
  {
    auto df = dataframe::Dataframe::CreateFromTypedSpec(kNullableSpec, &pool);
    for (uint32_t i = 0; i < 10; ++i) {
      df.InsertUnchecked(kNullableSpec, std::monostate{}, std::nullopt);
    }
    df.Finalize();
    exec::DataframeScannable sc(&df);
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(SerializeToParquet(sc, &bytes).ok());
    CountingMemoryReader reader(&bytes);
    auto specs = MakeColumnSpecs(sc);
    auto pq =
        ParquetScannable::Open(&reader, 0, bytes.size(), &pool,
                               base::Span<const ParquetColumnSpec>(
                                   specs.data(), specs.data() + specs.size()));
    ASSERT_TRUE(pq.ok()) << pq.status().message();
    EXPECT_EQ((*pq)->row_count(), 10u);
    EXPECT_TRUE((*pq)->column_info(1).all_null);
    dataframe::TypedCursor cursor(pq->get(), {}, {}, {0, 1});
    uint32_t count = 0;
    for (cursor.ExecuteUnchecked(); !cursor.Eof(); cursor.Next()) {
      EXPECT_EQ(cursor.GetCellUnchecked<0>(kNullableSpec), count);
      EXPECT_FALSE(cursor.GetCellUnchecked<1>(kNullableSpec).has_value());
      ++count;
    }
    EXPECT_EQ(count, 10u);
  }
}

}  // namespace
}  // namespace perfetto::trace_processor::core::parquet
