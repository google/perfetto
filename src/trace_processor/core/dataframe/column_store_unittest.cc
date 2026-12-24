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

#include "src/trace_processor/core/dataframe/column_store.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/sort_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/arrow_serializer.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/dataframe_extensions.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/dataframe/typed_cursor.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::dataframe {
namespace {

// Minimal synthetic external ColumnStore (no ChunkedStorage allocated at all)
// proving that scans, sorted/SetId searches, index searches, GetCell, and
// ArrowSerializer all work purely through ColumnStore.
template <typename T>
class SyntheticColumnStore final : public ColumnStore {
 public:
  SyntheticColumnStore(std::vector<std::optional<T>> values,
                       bool nullable,
                       bool expose_chunk_firsts)
      : values_(std::move(values)),
        nullable_(nullable),
        expose_chunk_firsts_(expose_chunk_firsts) {}

  ColumnChunkRef ReadChunk(uint32_t chunk,
                           uint32_t offset,
                           uint32_t count,
                           void* scratch_values,
                           ChunkBits* scratch_validity) const override {
    auto* dst = static_cast<T*>(scratch_values);
    uint32_t base = (chunk << kChunkBits) + offset;
    if (nullable_) {
      scratch_validity->FillBits(0, count, false);
    }
    for (uint32_t i = 0; i < count; ++i) {
      const auto& v = values_[base + i];
      if (v.has_value()) {
        dst[i] = *v;
        if (nullable_) {
          scratch_validity->set(i);
        }
      } else {
        dst[i] = T{};
      }
    }
    return ColumnChunkRef{dst, nullable_ ? scratch_validity : nullptr, 0,
                          false};
  }

  uint32_t ReadNonNull32(uint32_t row) const override {
    return ReadNonNullImpl<uint32_t>(row);
  }
  uint64_t ReadNonNull64(uint32_t row) const override {
    return ReadNonNullImpl<uint64_t>(row);
  }
  std::optional<uint32_t> ReadNullable32(uint32_t row) const override {
    return ReadNullableImpl<uint32_t>(row);
  }
  std::optional<uint64_t> ReadNullable64(uint32_t row) const override {
    return ReadNullableImpl<uint64_t>(row);
  }

  bool ChunkFirstValue(uint32_t chunk, void* dst) const override {
    if (!expose_chunk_firsts_) {
      return false;
    }
    uint32_t row = chunk << kChunkBits;
    if (row >= values_.size() || !values_[row].has_value()) {
      return false;
    }
    memcpy(dst, &*values_[row], sizeof(T));
    return true;
  }

  uint64_t cell_reads() const { return cell_reads_; }

 private:
  template <typename Out>
  Out ReadNonNullImpl(uint32_t row) const {
    ++cell_reads_;
    if constexpr (sizeof(T) == sizeof(Out)) {
      Out out = 0;
      memcpy(&out, &*values_[row], sizeof(T));
      return out;
    } else {
      PERFETTO_FATAL("Width mismatch");
    }
  }

  template <typename Out>
  std::optional<Out> ReadNullableImpl(uint32_t row) const {
    ++cell_reads_;
    if constexpr (sizeof(T) == sizeof(Out)) {
      if (!values_[row].has_value()) {
        return std::nullopt;
      }
      Out out = 0;
      memcpy(&out, &*values_[row], sizeof(T));
      return out;
    } else {
      PERFETTO_FATAL("Width mismatch");
    }
  }

  std::vector<std::optional<T>> values_;
  bool nullable_;
  bool expose_chunk_firsts_;
  mutable uint64_t cell_reads_ = 0;
};

TEST(ColumnStoreTest, CustomReaderWorksAcrossScansSearchesIndexAndArrow) {
  static constexpr auto kSpec = CreateTypedDataframeSpec(
      {"id", "ts", "set_id", "opt_i64", "opt_str"},
      CreateTypedColumnSpec(Id(), NonNull(), IdSorted()),
      CreateTypedColumnSpec(Int64(), NonNull(), Sorted()),
      CreateTypedColumnSpec(Uint32(), NonNull(), SetIdSorted()),
      CreateTypedColumnSpec(Int64(), Nullable(), Unsorted()),
      CreateTypedColumnSpec(String(), Nullable(), Unsorted()));

  StringPool pool;
  StringPool::Id sa = pool.InternString("alpha");
  StringPool::Id sb = pool.InternString("beta");

  constexpr uint32_t kRows = 5000;  // spans 3 chunks (2048 + 2048 + 904)
  std::vector<std::optional<int64_t>> ts(kRows);
  std::vector<std::optional<uint32_t>> set_id(kRows);
  std::vector<std::optional<int64_t>> opt_i64(kRows);
  std::vector<std::optional<StringPool::Id>> opt_str(kRows);

  for (uint32_t i = 0; i < kRows; ++i) {
    // Non-decreasing timestamps with duplicates across chunk boundaries.
    ts[i] = static_cast<int64_t>(i / 4) * 100;
    // Valid SetIdSorted groups of size 10.
    set_id[i] = (i / 10) * 10;
    if (i % 3 == 0) {
      opt_i64[i] = static_cast<int64_t>(i) * 11;
    }
    if (i % 5 == 0) {
      opt_str[i] = (i % 10 == 0) ? sa : sb;
    }
  }

  auto ts_reader = std::make_unique<SyntheticColumnStore<int64_t>>(
      ts, /*nullable=*/false, /*expose_chunk_firsts=*/true);
  auto* ts_reader_ptr = ts_reader.get();

  std::vector<std::unique_ptr<ColumnStore>> stores;
  stores.push_back(MakeChunkedColumnStore(Id{}, NonNull{}));
  stores.push_back(std::move(ts_reader));
  stores.push_back(std::make_unique<SyntheticColumnStore<uint32_t>>(
      set_id, /*nullable=*/false, /*expose_chunk_firsts=*/false));
  stores.push_back(std::make_unique<SyntheticColumnStore<int64_t>>(
      opt_i64, /*nullable=*/true, /*expose_chunk_firsts=*/false));
  stores.push_back(std::make_unique<SyntheticColumnStore<StringPool::Id>>(
      opt_str, /*nullable=*/true, /*expose_chunk_firsts=*/false));

  DataframeSpec dyn_spec{
      {"id", "ts", "set_id", "opt_i64", "opt_str"},
      {kSpec.column_specs.begin(), kSpec.column_specs.end()}};
  Dataframe df =
      Dataframe::FromColumnStores(dyn_spec, std::move(stores), kRows, &pool);

  // 1. Direct GetCellUnchecked reads through ColumnStore.
  EXPECT_EQ(df.GetCellUnchecked<1>(kSpec, 2500), (2500 / 4) * 100);
  EXPECT_EQ(df.GetCellUnchecked<3>(kSpec, 3000), std::make_optional(33000LL));
  EXPECT_FALSE(df.GetCellUnchecked<3>(kSpec, 3001).has_value());
  EXPECT_EQ(df.GetCellUnchecked<4>(kSpec, 3005), std::make_optional(sb));
  EXPECT_FALSE(df.GetCellUnchecked<4>(kSpec, 3006).has_value());

  // 2. SortedScan binary search on `ts` uses ChunkFirstValue to touch <= 24
  // cells across both Ge and Le bounds (at most 1 chunk per bound).
  uint64_t before_reads = ts_reader_ptr->cell_reads();
  {
    TypedCursor cur(
        &df, {FilterSpec{1, 0, Ge{}, {}}, FilterSpec{1, 1, Le{}, {}}}, {});
    cur.SetFilterValueUnchecked(0, int64_t{60000});
    cur.SetFilterValueUnchecked(1, int64_t{60200});
    cur.ExecuteUnchecked();
    EXPECT_LE(ts_reader_ptr->cell_reads() - before_reads, 24u);
    uint32_t matched = 0;
    for (; !cur.Eof(); cur.Next()) {
      int64_t v = cur.GetCellUnchecked<1>(kSpec);
      EXPECT_GE(v, 60000);
      EXPECT_LE(v, 60200);
      ++matched;
    }
    EXPECT_EQ(matched, 12u);  // 3 distinct ts values * 4 rows each.
  }

  // 3. SetIdSorted equality search on `set_id`.
  {
    TypedCursor cur(&df, {FilterSpec{2, 0, Eq{}, {}}}, {});
    cur.SetFilterValueUnchecked(0, int64_t{3000});
    cur.ExecuteUnchecked();
    uint32_t matched = 0;
    for (; !cur.Eof(); cur.Next()) {
      EXPECT_EQ(cur.GetCellUnchecked<2>(kSpec), 3000u);
      ++matched;
    }
    EXPECT_EQ(matched, 10u);
  }

  // 4. BuildIndex + IndexScan (Eq + Gather) on nullable `opt_str`.
  uint32_t idx_cols[] = {4};
  auto idx_or = BuildIndex(df, idx_cols, idx_cols + 1);
  ASSERT_TRUE(idx_or.ok()) << idx_or.status().c_message();
  Dataframe indexed = df.AddIndex(std::move(*idx_or));
  {
    TypedCursor cur(&indexed, {FilterSpec{4, 0, Eq{}, {}}}, {});
    cur.SetFilterValueUnchecked(0, "beta");
    cur.ExecuteUnchecked();
    uint32_t matched = 0;
    for (; !cur.Eof(); cur.Next()) {
      EXPECT_EQ(cur.GetCellUnchecked<4>(kSpec), std::make_optional(sb));
      ++matched;
    }
    EXPECT_EQ(matched, kRows / 10);
  }

  // 5. ArrowSerializer round-trip reads purely via ColumnStore.
  ArrowSerializer serializer(ArrowSerializer::IdColumnMode::kInclude);
  auto size_or = serializer.Prepare(df, pool);
  ASSERT_TRUE(size_or.ok()) << size_or.status().c_message();
  std::vector<uint8_t> arrow_bytes;
  auto wr = serializer.Write(df, pool, [&](const uint8_t* data, size_t len) {
    arrow_bytes.insert(arrow_bytes.end(), data, data + len);
    return base::OkStatus();
  });
  ASSERT_TRUE(wr.ok()) << wr.c_message();
  EXPECT_EQ(arrow_bytes.size(), *size_or);
}

}  // namespace
}  // namespace perfetto::trace_processor::core::dataframe
