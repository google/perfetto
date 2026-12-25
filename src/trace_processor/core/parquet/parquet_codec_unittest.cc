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

#include "src/trace_processor/core/parquet/parquet_codec.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/trace_processor/io.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/sort_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/exec/dataframe_scannable.h"
#include "src/trace_processor/core/parquet/parquet_serializer.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/util/decompressor.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::parquet {
namespace {

class MemoryReader final : public io::RandomAccessReader {
 public:
  explicit MemoryReader(const std::vector<uint8_t>* buf) : buf_(buf) {}
  base::Status ReadAt(uint64_t offset,
                      void* data,
                      size_t size,
                      size_t* bytes_read) override {
    if (offset >= buf_->size()) {
      *bytes_read = 0;
      return base::OkStatus();
    }
    size_t n = std::min(size, buf_->size() - static_cast<size_t>(offset));
    memcpy(data, buf_->data() + offset, n);
    *bytes_read = n;
    return base::OkStatus();
  }
  base::Status GetSize(uint64_t* size) override {
    *size = buf_->size();
    return base::OkStatus();
  }

 private:
  const std::vector<uint8_t>* buf_;
};

TEST(ParquetCodecTest, DefLevelsRoundTrip) {
  constexpr uint32_t kCount = 5000;
  std::vector<uint8_t> bm((kCount + 7u) / 8u, 0);
  uint32_t expected_non_null = 0;
  for (uint32_t i = 0; i < kCount; ++i) {
    if ((i % 3) != 0) {
      bm[i >> 3] |= static_cast<uint8_t>(1u << (i & 7u));
      ++expected_non_null;
    }
  }
  std::vector<uint8_t> encoded;
  EncodeDefLevels(bm.data(), kCount, &encoded);
  ASSERT_GE(encoded.size(), 4u);

  std::vector<ChunkBits> decoded;
  uint32_t non_null = 0;
  ASSERT_TRUE(DecodeDefLevels(encoded.data() + 4, encoded.size() - 4, kCount,
                              &decoded, &non_null));
  EXPECT_EQ(non_null, expected_non_null);
  for (uint32_t i = 0; i < kCount; ++i) {
    bool want = (i % 3) != 0;
    EXPECT_EQ(decoded[i >> kChunkBits].is_set(i & kChunkMask), want);
  }
}

TEST(ParquetCodecTest, DictIndicesRoundTrip) {
  for (uint32_t dict_size : {1u, 2u, 17u, 300u}) {
    std::vector<uint32_t> indices(250);
    for (uint32_t i = 0; i < indices.size(); ++i) {
      indices[i] = (i * 7u) % dict_size;
    }
    std::vector<uint8_t> encoded;
    EncodeDictIndices(base::Span<const uint32_t>(
                          indices.data(), indices.data() + indices.size()),
                      dict_size, &encoded);
    std::vector<uint32_t> decoded;
    ASSERT_TRUE(DecodeDictIndices(encoded.data(), encoded.size(),
                                  static_cast<uint32_t>(indices.size()),
                                  &decoded));
    EXPECT_EQ(decoded, indices);
  }
}

TEST(ParquetSerializerTest, RoundTripMetadataAndStatistics) {
  if (!util::IsZstdSupported()) {
    GTEST_SKIP() << "Zstd not enabled";
  }

  static constexpr auto kSpec = dataframe::CreateTypedDataframeSpec(
      {"id", "ts", "val", "score", "name"},
      dataframe::CreateTypedColumnSpec(Id(), NonNull(), IdSorted()),
      dataframe::CreateTypedColumnSpec(Int64(), NonNull(), Sorted()),
      dataframe::CreateTypedColumnSpec(Int32(), Nullable(), Unsorted()),
      dataframe::CreateTypedColumnSpec(Double(), Nullable(), Unsorted()),
      dataframe::CreateTypedColumnSpec(String(), Nullable(), Unsorted()));

  StringPool pool;
  auto df = dataframe::Dataframe::CreateFromTypedSpec(kSpec, &pool);
  StringPool::Id s_a = pool.InternString("alpha");
  StringPool::Id s_b = pool.InternString("beta");

  // Span 2 row groups (> 65536 rows).
  constexpr uint32_t kRows = kRowGroupRows + 10;
  for (uint32_t i = 0; i < kRows; ++i) {
    int64_t ts = static_cast<int64_t>(i) * 100;
    std::optional<int32_t> val =
        (i % 4 == 0) ? std::nullopt
                     : std::optional<int32_t>(static_cast<int32_t>(i) - 50);
    std::optional<double> score =
        (i % 5 == 0) ? std::nullopt
                     : std::optional<double>(static_cast<double>(i) * 0.5);
    std::optional<StringPool::Id> name =
        (i % 2 == 0)
            ? std::optional<StringPool::Id>(s_a)
            : (i % 3 == 0 ? std::nullopt : std::optional<StringPool::Id>(s_b));
    df.InsertUnchecked(kSpec, std::monostate{}, ts, val, score, name);
  }
  df.Finalize();

  exec::DataframeScannable scannable(&df);
  std::vector<uint8_t> bytes;
  base::Status st = SerializeToParquet(scannable, &bytes);
  ASSERT_TRUE(st.ok()) << st.message();

  MemoryReader reader(&bytes);
  ParquetFileMeta meta;
  st = ReadParquetFooter(&reader, 0, bytes.size(), &meta);
  ASSERT_TRUE(st.ok()) << st.message();

  EXPECT_EQ(meta.num_rows, kRows);
  ASSERT_EQ(meta.schema.size(), 4u);  // Id column omitted.
  EXPECT_EQ(meta.schema[0].name, "ts");
  EXPECT_EQ(meta.schema[1].name, "val");
  EXPECT_EQ(meta.schema[2].name, "score");
  EXPECT_EQ(meta.schema[3].name, "name");

  ASSERT_EQ(meta.row_groups.size(), 2u);
  EXPECT_EQ(meta.row_groups[0].num_rows, kRowGroupRows);
  EXPECT_EQ(meta.row_groups[1].num_rows, 10u);

  // Check ts min/max stats on both row groups.
  const ParquetChunkMeta& rg0_ts = meta.row_groups[0].columns[0];
  EXPECT_TRUE(rg0_ts.has_min_max);
  EXPECT_EQ(static_cast<int64_t>(rg0_ts.min_bits), 0);
  EXPECT_EQ(static_cast<int64_t>(rg0_ts.max_bits),
            static_cast<int64_t>(kRowGroupRows - 1) * 100);
  EXPECT_EQ(rg0_ts.null_count, 0u);

  const ParquetChunkMeta& rg1_ts = meta.row_groups[1].columns[0];
  EXPECT_TRUE(rg1_ts.has_min_max);
  EXPECT_EQ(static_cast<int64_t>(rg1_ts.min_bits),
            static_cast<int64_t>(kRowGroupRows) * 100);
  EXPECT_EQ(static_cast<int64_t>(rg1_ts.max_bits),
            static_cast<int64_t>(kRows - 1) * 100);

  // Check nullable int32 column stats on RG1 (rows 65536..65545).
  const ParquetChunkMeta& rg1_val = meta.row_groups[1].columns[1];
  EXPECT_TRUE(rg1_val.has_null_count);
  EXPECT_EQ(rg1_val.null_count, 3u);  // 65536, 65540, 65544
  EXPECT_TRUE(rg1_val.has_min_max);
  EXPECT_EQ(static_cast<int32_t>(rg1_val.min_bits),
            static_cast<int32_t>(kRowGroupRows + 1) - 50);
  EXPECT_EQ(static_cast<int32_t>(rg1_val.max_bits),
            static_cast<int32_t>(kRows - 1) - 50);
}

}  // namespace
}  // namespace perfetto::trace_processor::core::parquet
