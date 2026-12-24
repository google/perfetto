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

#include "src/trace_processor/core/dataframe/disk_spill.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/build_config.h"
#include "perfetto/base/logging.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/sort_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/arrow_serializer.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/dataframe/typed_cursor.h"
#include "src/trace_processor/local_file_system.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::dataframe {
namespace {

TEST(DiskSpillTest, UnderBudgetStaysZeroCopyWithNoDiskWrites) {
  static constexpr auto kSpec = CreateTypedDataframeSpec(
      {"id", "ts"}, CreateTypedColumnSpec(Id(), NonNull(), IdSorted()),
      CreateTypedColumnSpec(Int64(), NonNull(), Sorted()));

  StringPool pool;
  auto spill =
      DiskSpillPool::Create(64u * 1024u * 1024u, io::CreateLocalFileSystem());
  Dataframe df = Dataframe::CreateFromTypedSpec(
      kSpec, &pool, MakeDiskSpillColumnStoreFactory(spill));

  for (uint32_t i = 0; i < 5000; ++i) {
    df.InsertUnchecked(kSpec, std::monostate{}, static_cast<int64_t>(i * 10));
  }
  df.Finalize();
  EXPECT_EQ(spill->evicted_chunks(), 0u);
  EXPECT_EQ(spill->disk_bytes_written(), 0u);
  EXPECT_FALSE(df.column(1).store->UsesScratch());
  EXPECT_EQ(df.GetCellUnchecked<1>(kSpec, 4999), 49990);
}

TEST(DiskSpillTest, SpillSparseMutationQueriesAndSerialize) {
  static constexpr auto kSpec = CreateTypedDataframeSpec(
      {"id", "ts", "set_id", "sparse_dur", "dense_str", "all_null"},
      CreateTypedColumnSpec(Id(), NonNull(), IdSorted()),
      CreateTypedColumnSpec(Int64(), NonNull(), Sorted()),
      CreateTypedColumnSpec(Uint32(), NonNull(), SetIdSorted()),
      CreateTypedColumnSpec(Int64(), Nullable(), Unsorted()),
      CreateTypedColumnSpec(String(), Nullable(), Unsorted()),
      CreateTypedColumnSpec(Int64(), Nullable(), Unsorted()));

  StringPool pool;
  StringPool::Id s_even = pool.InternString("even");
  StringPool::Id s_odd = pool.InternString("odd");

  auto spill = DiskSpillPool::Create(256u * 1024u, io::CreateLocalFileSystem());
  Dataframe df = Dataframe::CreateFromTypedSpec(
      kSpec, &pool, MakeDiskSpillColumnStoreFactory(spill));

  constexpr uint32_t kRows = 20000;
  for (uint32_t i = 0; i < kRows; ++i) {
    std::optional<int64_t> dur =
        (i % 4 == 0) ? std::make_optional(static_cast<int64_t>(i * 7))
                     : std::nullopt;
    std::optional<StringPool::Id> str =
        (i % 4 != 3) ? std::make_optional((i % 2 == 0) ? s_even : s_odd)
                     : std::nullopt;
    df.InsertUnchecked(kSpec, std::monostate{}, static_cast<int64_t>(i) * 100,
                       (i / 16) * 16, dur, str, std::nullopt);
  }

  EXPECT_GT(spill->evicted_chunks(), 0u);
  EXPECT_LE(spill->resident_write_bytes(), spill->memory_limit_bytes());
  EXPECT_GT(spill->disk_bytes_written(), 0u);

  // Backpatch rows in early (already-spilled, including sparse) chunks.
  df.SetCellUnchecked<3>(kSpec, 5, std::make_optional<int64_t>(999999));
  df.SetCellUnchecked<3>(kSpec, 0, std::nullopt);
  df.SetCellUnchecked<4>(kSpec, 100, std::make_optional(s_odd));
  EXPECT_GT(spill->reloaded_chunks(), 0u);

  df.Finalize();
  EXPECT_FALSE(df.column(5).store->HasAnyNonNull());
  EXPECT_TRUE(df.column(3).store->HasAnyNonNull());

  EXPECT_EQ(df.GetCellUnchecked<1>(kSpec, 5), 500);
  EXPECT_EQ(df.GetCellUnchecked<3>(kSpec, 5), 999999);
  EXPECT_EQ(df.GetCellUnchecked<3>(kSpec, 0), std::nullopt);
  EXPECT_EQ(df.GetCellUnchecked<3>(kSpec, 4000), 28000);
  EXPECT_EQ(df.GetCellUnchecked<4>(kSpec, 100), s_odd);
  EXPECT_EQ(df.GetCellUnchecked<5>(kSpec, 12345), std::nullopt);

  // Sorted range scan uses ChunkFirstValue for 0-I/O coarse binary search.
  uint64_t misses_before = spill->read_cache_misses();
  {
    TypedCursor cursor(&df, {{1, 0, Ge{}, {}}, {1, 1, Lt{}, {}}}, {});
    cursor.SetFilterValueUnchecked(0, int64_t{1500000});
    cursor.SetFilterValueUnchecked(1, int64_t{1501000});
    cursor.ExecuteUnchecked();
    uint32_t matched = 0;
    for (; !cursor.Eof(); cursor.Next()) {
      ++matched;
    }
    EXPECT_EQ(matched, 10u);
  }
  EXPECT_LE(spill->read_cache_misses() - misses_before, 2u);

  // SetIdSorted equality query on spilled chunks.
  {
    TypedCursor cursor(&df, {{2, 0, Eq{}, {}}}, {});
    cursor.SetFilterValueUnchecked(0, uint32_t{8000});
    cursor.ExecuteUnchecked();
    uint32_t matched = 0;
    for (; !cursor.Eof(); cursor.Next()) {
      EXPECT_EQ(cursor.GetCellUnchecked<2>(kSpec), 8000u);
      ++matched;
    }
    EXPECT_EQ(matched, 16u);
  }

  // ArrowSerializer reads all spilled chunks cleanly through ColumnStore.
  ArrowSerializer serializer(ArrowSerializer::IdColumnMode::kOmit);
  auto expected_size = serializer.Prepare(df, pool);
  ASSERT_TRUE(expected_size.ok());
  std::vector<uint8_t> arrow_bytes;
  ASSERT_TRUE(serializer
                  .Write(df, pool,
                         [&](const uint8_t* data, size_t len) {
                           arrow_bytes.insert(arrow_bytes.end(), data,
                                              data + len);
                           return base::OkStatus();
                         })
                  .ok());
  EXPECT_EQ(arrow_bytes.size(), *expected_size);
  EXPECT_LE(spill->read_cache_bytes(), spill->memory_limit_bytes());
}

TEST(DiskSpillTest, ClearAndReuseAfterSpill) {
  static constexpr auto kSpec = CreateTypedDataframeSpec(
      {"id", "v"}, CreateTypedColumnSpec(Id(), NonNull(), IdSorted()),
      CreateTypedColumnSpec(Int64(), NonNull(), Unsorted()));

  StringPool pool;
  auto spill = DiskSpillPool::Create(128u * 1024u, io::CreateLocalFileSystem());
  Dataframe df = Dataframe::CreateFromTypedSpec(
      kSpec, &pool, MakeDiskSpillColumnStoreFactory(spill));

  for (uint32_t i = 0; i < 12000; ++i) {
    df.InsertUnchecked(kSpec, std::monostate{}, static_cast<int64_t>(i));
  }
  EXPECT_GT(spill->evicted_chunks(), 0u);

  df.Clear();
  EXPECT_EQ(spill->resident_write_bytes(), 0u);

  for (uint32_t i = 0; i < 5000; ++i) {
    df.InsertUnchecked(kSpec, std::monostate{}, static_cast<int64_t>(i * 3));
  }
  df.Finalize();
  EXPECT_EQ(df.row_count(), 5000u);
  EXPECT_EQ(df.GetCellUnchecked<1>(kSpec, 4999), 14997);
}

#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX)
uint64_t ReadProcStatusKb(const char* prefix) {
  std::ifstream f("/proc/self/status");
  std::string line;
  while (std::getline(f, line)) {
    if (line.rfind(prefix, 0) == 0) {
      uint64_t kb = 0;
      if (sscanf(line.c_str() + strlen(prefix), "%lu", &kb) == 1) {
        return kb;
      }
    }
  }
  return 0;
}

TEST(DiskSpillTest, DISABLED_FourGigabyteDatasetIn256MB) {
  static constexpr auto kSpec = CreateTypedDataframeSpec(
      {"id", "ts", "dur", "track_id", "name", "arg_set_id", "parent_id"},
      CreateTypedColumnSpec(Id(), NonNull(), IdSorted()),
      CreateTypedColumnSpec(Int64(), NonNull(), Sorted()),
      CreateTypedColumnSpec(Int64(), NonNull(), Unsorted()),
      CreateTypedColumnSpec(Uint32(), NonNull(), Unsorted()),
      CreateTypedColumnSpec(String(), NonNull(), Unsorted()),
      CreateTypedColumnSpec(Uint32(), NonNull(), Unsorted()),
      CreateTypedColumnSpec(Int64(), Nullable(), Unsorted()));

  StringPool pool;
  StringPool::Id names[8];
  for (uint32_t i = 0; i < 8; ++i) {
    std::string s = "slice_" + std::to_string(i);
    names[i] = pool.InternString(base::StringView(s));
  }

  auto spill =
      DiskSpillPool::Create(128u * 1024u * 1024u, io::CreateLocalFileSystem());
  Dataframe df = Dataframe::CreateFromTypedSpec(
      kSpec, &pool, MakeDiskSpillColumnStoreFactory(spill));

  constexpr uint32_t kRows = 125u * 1000u * 1000u;  // 125M rows * 36B = 4.5 GB
  for (uint32_t i = 0; i < kRows; ++i) {
    std::optional<int64_t> parent =
        (i & 3u) == 0 ? std::make_optional<int64_t>(i / 4) : std::nullopt;
    df.InsertUnchecked(kSpec, std::monostate{}, static_cast<int64_t>(i) * 10,
                       static_cast<int64_t>(i & 0x3ff), i & 63u, names[i & 7u],
                       i, parent);
  }
  df.Finalize();

  uint64_t hwm_mb = ReadProcStatusKb("VmHWM:") / 1024;
  uint64_t rss_mb = ReadProcStatusKb("VmRSS:") / 1024;
  PERFETTO_LOG(
      "4.5GB spill test: rows=%u evicted=%lu disk_mb=%lu VmHWM=%luMB "
      "VmRSS=%luMB",
      kRows, static_cast<unsigned long>(spill->evicted_chunks()),
      static_cast<unsigned long>(spill->disk_bytes_written() / (1024 * 1024)),
      static_cast<unsigned long>(hwm_mb), static_cast<unsigned long>(rss_mb));
  EXPECT_LT(hwm_mb, 256u);
  EXPECT_LT(rss_mb, 256u);

  TypedCursor cursor(&df, {{1, 0, Ge{}, {}}, {1, 1, Lt{}, {}}}, {});
  cursor.SetFilterValueUnchecked(0, int64_t{600000000});
  cursor.SetFilterValueUnchecked(1, int64_t{600001000});
  cursor.ExecuteUnchecked();
  uint32_t matched = 0;
  for (; !cursor.Eof(); cursor.Next()) {
    ++matched;
  }
  EXPECT_EQ(matched, 100u);
  EXPECT_EQ(df.GetCellUnchecked<1>(kSpec, 100000000), 1000000000);
  EXPECT_EQ(df.GetCellUnchecked<6>(kSpec, 100000000), 25000000);
  EXPECT_EQ(df.GetCellUnchecked<6>(kSpec, 100000001), std::nullopt);
}
#endif

}  // namespace
}  // namespace perfetto::trace_processor::core::dataframe
