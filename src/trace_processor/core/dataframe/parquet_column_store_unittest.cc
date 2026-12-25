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

#include "src/trace_processor/core/dataframe/parquet_column_store.h"
#include "src/trace_processor/core/dataframe/parquet_serializer.h"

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
#include "perfetto/trace_processor/io.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/sort_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/dataframe/typed_cursor.h"
#include "src/trace_processor/util/decompressor.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::dataframe {
namespace {

class CountingBufferReader final : public io::RandomAccessReader {
 public:
  explicit CountingBufferReader(std::vector<uint8_t> data)
      : data_(std::move(data)) {}

  base::Status ReadAt(uint64_t offset,
                      void* dst,
                      size_t size,
                      size_t* bytes_read) override {
    if (fail_next_) {
      return base::ErrStatus("simulated I/O failure");
    }
    if (offset >= data_.size()) {
      *bytes_read = 0;
      return base::OkStatus();
    }
    size_t n = std::min(size, data_.size() - static_cast<size_t>(offset));
    memcpy(dst, data_.data() + offset, n);
    *bytes_read = n;
    bytes_read_ += n;
    return base::OkStatus();
  }

  base::Status GetSize(uint64_t* size) override {
    *size = data_.size();
    return base::OkStatus();
  }

  uint64_t bytes_read() const { return bytes_read_; }
  void set_fail_next(bool fail) { fail_next_ = fail; }

 private:
  std::vector<uint8_t> data_;
  uint64_t bytes_read_ = 0;
  bool fail_next_ = false;
};

TEST(ParquetColumnStoreTest, RoundTripLazyReadsSortedSearchAndErrorRecovery) {
  if (!util::IsZstdSupported()) {
    GTEST_SKIP() << "Zstd not enabled in this build";
  }

  static constexpr auto kSpec = CreateTypedDataframeSpec(
      {"id", "ts", "set_id", "dur", "opt_i32", "opt_dbl", "opt_str"},
      CreateTypedColumnSpec(Id(), NonNull(), IdSorted()),
      CreateTypedColumnSpec(Int64(), NonNull(), Sorted()),
      CreateTypedColumnSpec(Uint32(), NonNull(), SetIdSorted()),
      CreateTypedColumnSpec(Int64(), NonNull(), Unsorted()),
      CreateTypedColumnSpec(Int32(), Nullable(), Unsorted()),
      CreateTypedColumnSpec(Double(), Nullable(), Unsorted()),
      CreateTypedColumnSpec(String(), Nullable(), Unsorted()));

  StringPool write_pool;
  StringPool::Id s0 = write_pool.InternString("alpha");
  StringPool::Id s1 = write_pool.InternString("beta");
  StringPool::Id s2 = write_pool.InternString("gamma");

  Dataframe src = Dataframe::CreateFromTypedSpec(kSpec, &write_pool);
  // Span 3 row groups (> 65,536 rows; each row group is 32,768 rows).
  constexpr uint32_t kRgRows = 32768;
  constexpr uint32_t kRows = kRgRows * 2 + 1500;
  for (uint32_t i = 0; i < kRows; ++i) {
    int64_t ts = static_cast<int64_t>(i) * 100;
    uint32_t set_id = (i / 8) * 8;
    int64_t dur = static_cast<int64_t>((i % 37) * 10);
    std::optional<int32_t> opt_i32 =
        (i % 5 == 0) ? std::nullopt
                     : std::make_optional(static_cast<int32_t>(i) - 5000);
    std::optional<double> opt_dbl =
        (i % 7 == 0) ? std::make_optional(static_cast<double>(i) * 0.25)
                     : std::nullopt;
    std::optional<StringPool::Id> opt_str;
    if (i % 3 == 0) {
      opt_str = (i % 9 == 0) ? s0 : ((i % 6 == 0) ? s1 : s2);
    }
    src.InsertUnchecked(kSpec, std::monostate{}, ts, set_id, dur, opt_i32,
                        opt_dbl, opt_str);
  }
  src.Finalize();

  // Embed the Parquet file at a non-zero offset (like a TAR member).
  constexpr uint64_t kBaseOffset = 512;
  std::vector<uint8_t> buf(kBaseOffset, 0xAB);
  auto ser = SerializeToParquet(src, write_pool, &buf);
  ASSERT_TRUE(ser.ok()) << ser.c_message();
  uint64_t parquet_size = buf.size() - kBaseOffset;

  auto reader = std::make_shared<CountingBufferReader>(std::move(buf));
  StringPool read_pool;
  base::Status last_io_err;
  auto df_or = OpenParquetDataframe(
      reader, kBaseOffset, parquet_size, &read_pool, src.CreateSpec(),
      [&](base::Status s) { last_io_err = std::move(s); });
  ASSERT_TRUE(df_or.ok()) << df_or.status().c_message();
  Dataframe df = std::move(*df_or);
  ASSERT_EQ(df.row_count(), kRows);

  // Opening reads only the footer, far smaller than the file.
  uint64_t bytes_on_open = reader->bytes_read();
  EXPECT_LT(bytes_on_open, parquet_size / 5);

  // Sorted range query on `ts` in the middle of row group 1 must use
  // ChunkFirstValue and fetch only row group 1 of `ts` (not RG 0 or RG 2, and
  // not any other column!).
  uint64_t before_search = reader->bytes_read();
  {
    TypedCursor cur(
        &df, {FilterSpec{1, 0, Ge{}, {}}, FilterSpec{1, 1, Le{}, {}}}, {});
    int64_t lo = static_cast<int64_t>(kRgRows + 5000) * 100;
    int64_t hi = static_cast<int64_t>(kRgRows + 5010) * 100;
    cur.SetFilterValueUnchecked(0, lo);
    cur.SetFilterValueUnchecked(1, hi);
    cur.ExecuteUnchecked();
    uint32_t matched = 0;
    for (; !cur.Eof(); cur.Next()) {
      int64_t ts = cur.GetCellUnchecked<1>(kSpec);
      EXPECT_GE(ts, lo);
      EXPECT_LE(ts, hi);
      ++matched;
    }
    EXPECT_EQ(matched, 11u);
  }
  EXPECT_LT(reader->bytes_read() - before_search, parquet_size / 5);

  // SetIdSorted lookup on `set_id` and nullable cell reads across all types.
  {
    uint32_t target = (kRgRows + 800) / 8 * 8;
    TypedCursor cur(&df, {FilterSpec{2, 0, Eq{}, {}}}, {});
    cur.SetFilterValueUnchecked(0, int64_t{target});
    cur.ExecuteUnchecked();
    uint32_t matched = 0;
    for (; !cur.Eof(); cur.Next()) {
      uint32_t r = cur.RowIndex();
      EXPECT_EQ(cur.GetCellUnchecked<2>(kSpec), target);
      EXPECT_EQ(cur.GetCellUnchecked<3>(kSpec),
                static_cast<int64_t>((r % 37) * 10));
      auto i32 = cur.GetCellUnchecked<4>(kSpec);
      if (r % 5 == 0) {
        EXPECT_FALSE(i32.has_value());
      } else {
        EXPECT_EQ(i32, static_cast<int32_t>(r) - 5000);
      }
      auto dbl = cur.GetCellUnchecked<5>(kSpec);
      if (r % 7 == 0) {
        EXPECT_EQ(dbl, static_cast<double>(r) * 0.25);
      } else {
        EXPECT_FALSE(dbl.has_value());
      }
      auto str = cur.GetCellUnchecked<6>(kSpec);
      if (r % 3 == 0) {
        ASSERT_TRUE(str.has_value());
        const char* expected =
            (r % 9 == 0) ? "alpha" : ((r % 6 == 0) ? "beta" : "gamma");
        EXPECT_EQ(read_pool.Get(*str).ToStdString(), expected);
      } else {
        EXPECT_FALSE(str.has_value());
      }
      ++matched;
    }
    EXPECT_EQ(matched, 8u);
  }

  // Transient I/O failure reports error via callback and does not poison L1.
  reader->set_fail_next(true);
  EXPECT_EQ(df.GetCellUnchecked<3>(kSpec, 10), 0);
  EXPECT_FALSE(last_io_err.ok());

  reader->set_fail_next(false);
  EXPECT_EQ(df.GetCellUnchecked<3>(kSpec, 10),
            static_cast<int64_t>((10 % 37) * 10));
}

}  // namespace
}  // namespace perfetto::trace_processor::core::dataframe
