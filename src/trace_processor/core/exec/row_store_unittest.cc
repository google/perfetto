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

#include "src/trace_processor/core/exec/row_store.h"

#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/sort_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

// Points a batch at a single int64 column, the way a source would.
void Fill(RowBatch* batch,
          base::Span<const int64_t> values,
          uint32_t offset,
          uint32_t count) {
  batch->Reset();
  batch->AddBorrowedColumn(
      ColumnView::Reference(StorageType{Int64{}}, values.data()));
  test::Window(batch, offset, count);
}

// Fills a batch the way an operator computing a column does: into a buffer
// of its own, taken afresh for each batch.
void FillBuffer(Context& context,
                RowBatch* batch,
                base::Span<const int64_t> values) {
  batch->Reset();
  ColumnBuffer buffer = context.TakeBuffer(sizeof(int64_t));
  int64_t* data = buffer.chunk().Values<int64_t>();
  std::copy(values.begin(), values.end(), data);
  batch->AddColumn(ColumnView::Reference(StorageType{Int64{}}, data),
                   std::move(buffer));
  batch->SetRowCount(static_cast<uint32_t>(values.size()));
}

void FillBuffer(Context& context,
                RowBatch* batch,
                std::initializer_list<int64_t> values) {
  FillBuffer(context, batch,
             base::Span<const int64_t>(values.begin(), values.end()));
}

// Gathers `rows` of the store.
uint32_t Gather(Context& context,
                RowStore& store,
                RowBatch* out,
                std::vector<uint32_t> rows) {
  return store.Gather(
      out, base::Span<const uint32_t>(rows.data(), rows.data() + rows.size()),
      context);
}

// Reads every row of the store back, a run at a time.
std::vector<int64_t> ReadAll(RowStore& store, uint32_t column);

std::vector<int64_t> ReadAll(RowStore& store, uint32_t column) {
  RowBatch batch;
  std::vector<int64_t> out;
  for (uint32_t at = 0; at < store.size();) {
    at += store.View(&batch, at, store.size() - at);
    std::vector<int64_t> run = test::ReadColumn<int64_t>(batch, column);
    out.insert(out.end(), run.begin(), run.end());
  }
  return out;
}

TEST(RowStoreTest, RetainsNonNullBatchesWhenLaterBatchesAreNullable) {
  Context context;
  std::vector<int64_t> values(kMaxBatchRows, 1);
  RowStore store;
  RowBatch batch;
  Fill(&batch, values, 0, kMaxBatchRows);
  ASSERT_TRUE(store.Append(batch, context).ok());

  BitVector validity = BitVector::CreateWithSize(1);
  int64_t null_value = 0;
  batch.Reset();
  batch.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Int64{}}, &null_value, &validity));
  batch.SetRowCount(1);
  ASSERT_TRUE(store.Append(batch, context).ok());

  RowBatch out;
  ASSERT_EQ(store.View(&out, 0, kMaxBatchRows), kMaxBatchRows);
  EXPECT_EQ(test::ReadNullableColumn<int64_t>(out, 0),
            std::vector<std::optional<int64_t>>(kMaxBatchRows, 1));
  ASSERT_EQ(store.View(&out, kMaxBatchRows, 1), 1u);
  EXPECT_FALSE(out.column(0).validity()->is_set(0));
}

// Input batch boundaries do not change the logical sequence of stored rows.
TEST(RowStoreTest, InputBatchSizesDoNotChangeTheRows) {
  Context context;
  const uint32_t kRows = kMaxBatchRows * 2 + 37;
  std::vector<int64_t> values(kMaxBatchRows);
  for (uint32_t i = 0; i < values.size(); ++i) {
    values[i] = 1000 + i;
  }
  for (uint32_t batch_rows : {1u, 7u, 700u, kMaxBatchRows}) {
    RowStore store;
    RowBatch batch;
    std::vector<int64_t> expected;
    for (uint32_t done = 0; done < kRows;) {
      uint32_t n = std::min(batch_rows, kRows - done);
      Fill(&batch, values, 0, n);
      ASSERT_TRUE(store.Append(batch, context).ok());
      for (uint32_t i = 0; i < n; ++i) {
        expected.push_back(values[i]);
      }
      done += n;
    }
    ASSERT_EQ(store.size(), kRows) << "batch of " << batch_rows;
    EXPECT_EQ(ReadAll(store, 0), expected) << "batch of " << batch_rows;
  }
}

TEST(RowStoreTest, RetainedViewsSurviveGatherClearAndDestruction) {
  Context context;
  RowBatch range, gathered;
  {
    RowStore store;
    RowBatch input, later;
    FillBuffer(context, &input, {10, 20, 30});
    ASSERT_TRUE(store.Append(input, context).ok());
    ASSERT_EQ(store.View(&range, 0, 3), 3u);
    Gather(context, store, &gathered, {2, 0, 2});
    EXPECT_TRUE(gathered.selection().prefix());
    Gather(context, store, &later, {1, 1, 0});
    store.Clear();
    FillBuffer(context, &input, {40, 50, 60});
    ASSERT_TRUE(store.Append(input, context).ok());
  }
  EXPECT_THAT(test::ReadColumn<int64_t>(range, 0),
              testing::ElementsAre(10, 20, 30));
  EXPECT_THAT(test::ReadColumn<int64_t>(gathered, 0),
              testing::ElementsAre(30, 10, 30));
}

// Rows gathered from several batches keep their values and their nulls,
// whichever batch they come from and however the batches' windows start.
TEST(RowStoreTest, GathersAcrossBatchesWithAndWithoutNulls) {
  Context context;
  std::vector<int64_t> values = {0, 1, 2, 3, 4};
  RowStore store;
  RowBatch batch;
  Fill(&batch, values, 1, 3);
  ASSERT_TRUE(store.Append(batch, context).ok());

  std::vector<int64_t> more = {100, 200, 300};
  BitVector validity = BitVector::CreateWithSize(3);
  validity.set(1);
  batch.Reset();
  batch.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Int64{}}, more.data(), &validity, 1));
  batch.SetRowCount(2);
  ASSERT_TRUE(store.Append(batch, context).ok());

  RowBatch out;
  ASSERT_EQ(Gather(context, store, &out, {4, 0, 3, 2, 3}), 5u);
  EXPECT_THAT(test::ReadNullableColumn<int64_t>(out, 0),
              testing::ElementsAre(std::nullopt, 1, 200, 3, 200));
}

// A batch keeping most of a batch's worth of rows is held as it is.
TEST(RowStoreTest, SharesTheBuffersOfALargeBatch) {
  Context context;
  std::vector<int64_t> values(kMaxBatchRows);
  for (uint32_t i = 0; i < kMaxBatchRows; ++i) {
    values[i] = i;
  }
  RowStore store;
  RowBatch input;
  FillBuffer(context, &input, values);
  const void* data = input.column(0).data();
  ASSERT_TRUE(store.Append(input, context).ok());
  RowBatch out;
  ASSERT_EQ(store.View(&out, 0, kMaxBatchRows), kMaxBatchRows);
  EXPECT_EQ(out.column(0).data(), data);
}

// A batch whose columns all borrow storage which outlives the run costs
// nothing to hold, however few rows it keeps.
TEST(RowStoreTest, SharesASmallBatchOfBorrowedColumns) {
  Context context;
  std::vector<int64_t> values = {1, 2, 3};
  RowStore store;
  RowBatch input;
  Fill(&input, values, 0, 3);
  ASSERT_TRUE(store.Append(input, context).ok());
  RowBatch out;
  ASSERT_EQ(store.View(&out, 0, 3), 3u);
  EXPECT_EQ(out.column(0).data(), values.data());
}

// A few rows of a batch with buffers of its own are copied, so the store
// does not keep the batch's buffers alive. Rows packed and rows shared come
// back in the order they were appended.
TEST(RowStoreTest, PacksAFewRowsOfABatchWithBuffers) {
  Context context;
  std::vector<int64_t> large(kMaxBatchRows, 7);
  RowStore store;
  RowBatch input;
  FillBuffer(context, &input, {10, 20, 30});
  const void* data = input.column(0).data();
  input.mutable_selection().KeepRange(1, 2);
  ASSERT_TRUE(store.Append(input, context).ok());
  FillBuffer(context, &input, large);
  ASSERT_TRUE(store.Append(input, context).ok());
  FillBuffer(context, &input, {40});
  ASSERT_TRUE(store.Append(input, context).ok());
  ASSERT_EQ(store.size(), kMaxBatchRows + 3);

  RowBatch out;
  ASSERT_EQ(store.View(&out, 0, 2), 2u);
  EXPECT_NE(out.column(0).data(), data);
  EXPECT_THAT(test::ReadColumn<int64_t>(out, 0), testing::ElementsAre(20, 30));
  EXPECT_THAT(ReadAll(store, 0).back(), 40);
  RowBatch gathered;
  ASSERT_EQ(Gather(context, store, &gathered, {kMaxBatchRows + 2, 0, 5}), 3u);
  EXPECT_THAT(test::ReadColumn<int64_t>(gathered, 0),
              testing::ElementsAre(40, 20, 7));
}

// Rows of batches shared are placed where they are held, in any order.
TEST(RowStoreTest, PlacesRowsOfSharedBatches) {
  Context context;
  std::vector<int64_t> values = {1, 2, 3, 4, 5};
  RowStore store;
  RowBatch input;
  Fill(&input, values, 0, 3);
  input.mutable_selection().KeepRange(1, 2);
  ASSERT_TRUE(store.Append(input, context).ok());
  Fill(&input, values, 3, 2);
  ASSERT_TRUE(store.Append(input, context).ok());

  std::vector<uint32_t> rows = {3, 0, 2, 1};
  RowsInPlace placed;
  ASSERT_TRUE(store.Place(
      base::Span<const uint32_t>(rows.data(), rows.data() + rows.size()),
      &placed));
  std::vector<int64_t> read;
  for (uint32_t i = 0; i < rows.size(); ++i) {
    const RowBatch& batch = *placed.batches[placed.batch[i]];
    EXPECT_EQ(batch.column(0).data(), values.data());
    read.push_back(batch.column(0).At<int64_t>(placed.row[i]));
  }
  EXPECT_THAT(read, testing::ElementsAre(5, 2, 4, 3));
}

// Rows packed are not placed: their columns can differ in kind from those of
// the batches shared.
TEST(RowStoreTest, DoesNotPlaceRowsPacked) {
  Context context;
  RowStore store;
  RowBatch input;
  FillBuffer(context, &input, {10, 20, 30});
  ASSERT_TRUE(store.Append(input, context).ok());
  std::vector<uint32_t> rows = {2, 0};
  RowsInPlace placed;
  EXPECT_FALSE(store.Place(
      base::Span<const uint32_t>(rows.data(), rows.data() + rows.size()),
      &placed));
}

// Rows asked for in one ascending run of one batch held are viewed where
// they are held, not copied.
TEST(RowStoreTest, GathersARunOfOneBatchWithoutCopying) {
  Context context;
  std::vector<int64_t> values(kMaxBatchRows);
  for (uint32_t i = 0; i < kMaxBatchRows; ++i) {
    values[i] = i;
  }
  RowStore store;
  RowBatch input;
  FillBuffer(context, &input, values);
  const auto* data = static_cast<const int64_t*>(input.column(0).data());
  ASSERT_TRUE(store.Append(input, context).ok());
  RowBatch out;
  ASSERT_EQ(Gather(context, store, &out, {5, 6, 7}), 3u);
  EXPECT_EQ(out.column(0).Values<int64_t>(), data + 5);
  EXPECT_THAT(test::ReadColumn<int64_t>(out, 0), testing::ElementsAre(5, 6, 7));
}

// Rows kept in any order are held, and read back, in that order, whether the
// batch is shared or its rows are packed.
TEST(RowStoreTest, HoldsRowsInTheOrderKept) {
  Context context;
  std::vector<int64_t> values(kMaxBatchRows);
  std::vector<uint32_t> reversed(kMaxBatchRows);
  for (uint32_t i = 0; i < kMaxBatchRows; ++i) {
    values[i] = i;
    reversed[i] = kMaxBatchRows - 1 - i;
  }
  RowStore store;
  RowBatch input;
  FillBuffer(context, &input, values);
  input.mutable_selection().Reorder(base::Span<const uint32_t>(
      reversed.data(), reversed.data() + reversed.size()));
  ASSERT_TRUE(store.Append(input, context).ok());
  FillBuffer(context, &input, {10, 20, 30});
  uint32_t few[] = {2, 0};
  input.mutable_selection().Reorder(base::Span<const uint32_t>(few));
  ASSERT_TRUE(store.Append(input, context).ok());

  std::vector<int64_t> all = ReadAll(store, 0);
  ASSERT_EQ(all.size(), kMaxBatchRows + 2);
  EXPECT_EQ(all[0], int64_t{kMaxBatchRows} - 1);
  EXPECT_EQ(all[kMaxBatchRows - 1], 0);
  EXPECT_THAT(std::vector<int64_t>(all.end() - 2, all.end()),
              testing::ElementsAre(30, 10));
  RowBatch out;
  ASSERT_EQ(Gather(context, store, &out, {5, 6, 7}), 3u);
  int64_t last = int64_t{kMaxBatchRows} - 1;
  EXPECT_THAT(test::ReadColumn<int64_t>(out, 0),
              testing::ElementsAre(last - 5, last - 6, last - 7));
}

// Rows asked for from one batch held, in any order, are viewed where they are
// held, not copied.
TEST(RowStoreTest, GathersRowsOfOneBatchInAnyOrderWithoutCopying) {
  Context context;
  std::vector<int64_t> values(kMaxBatchRows);
  for (uint32_t i = 0; i < kMaxBatchRows; ++i) {
    values[i] = i;
  }
  RowStore store;
  RowBatch input;
  FillBuffer(context, &input, values);
  const void* data = input.column(0).data();
  ASSERT_TRUE(store.Append(input, context).ok());
  RowBatch out;
  std::vector<uint32_t> rows = {7, 5, 6, 100};
  ASSERT_EQ(store.GatherInPlace(&out,
                                base::Span<const uint32_t>(
                                    rows.data(), rows.data() + rows.size()),
                                context),
            4u);
  EXPECT_EQ(out.column(0).data(), data);
  EXPECT_THAT(test::ReadColumn<int64_t>(out, 0),
              testing::ElementsAre(7, 5, 6, 100));
}

// A gather turns an implicit id into a stored one, so a stream can carry both.
// A column never read back is not held, so its buffer is given back at once,
// and it reads back as nulls.
TEST(RowStoreTest, DoesNotHoldColumnsNeverReadBack) {
  Context context;
  std::vector<int64_t> kept(kMaxBatchRows);
  for (uint32_t i = 0; i < kMaxBatchRows; ++i) {
    kept[i] = i;
  }
  RowStore store;
  BitVector unread_columns = test::Bits({false, true});
  store.SetUnread(&unread_columns);
  const ColumnChunk* unread;
  {
    ColumnBuffer buffer = context.TakeBuffer(sizeof(int64_t));
    unread = &buffer.chunk();
    RowBatch input;
    input.AddBorrowedColumn(
        ColumnView::Reference(StorageType{Int64{}}, kept.data()));
    // Made before the buffer moves: arguments are evaluated in any order.
    ColumnView view = ColumnView::Reference(StorageType{Int64{}},
                                            buffer.chunk().Values<int64_t>());
    input.AddColumn(view, std::move(buffer));
    input.SetRowCount(kMaxBatchRows);
    ASSERT_TRUE(store.Append(input, context).ok());
  }
  EXPECT_EQ(&context.TakeBuffer(sizeof(int64_t)).chunk(), unread);

  RowBatch out;
  ASSERT_EQ(store.View(&out, 1, 2), 2u);
  EXPECT_THAT(test::ReadColumn<int64_t>(out, 0), testing::ElementsAre(1, 2));
  EXPECT_THAT(test::ReadNullableColumn<int64_t>(out, 1),
              testing::ElementsAre(std::nullopt, std::nullopt));
  RowBatch gathered;
  ASSERT_EQ(Gather(context, store, &gathered, {5, 0}), 2u);
  EXPECT_THAT(test::ReadColumn<int64_t>(gathered, 0),
              testing::ElementsAre(5, 0));
  EXPECT_THAT(test::ReadNullableColumn<int64_t>(gathered, 1),
              testing::ElementsAre(std::nullopt, std::nullopt));
}

TEST(RowStoreTest, AnImplicitIdColumnCanBecomeAStoredOne) {
  Context context;
  auto stored =
      std::make_shared<std::vector<uint32_t>>(std::vector<uint32_t>{40, 41});
  RowStore store;
  RowBatch batch;
  batch.AddBorrowedColumn(ColumnView::Sequence(nullptr, 0));
  test::Window(&batch, 5, 2);
  ASSERT_TRUE(store.Append(batch, context).ok());

  batch.Reset();
  batch.AddBorrowedColumn(
      ColumnView::Reference(StorageType{Uint32{}}, stored->data()));
  batch.SetRowCount(2);
  base::Status status = store.Append(batch, context);
  ASSERT_TRUE(status.ok()) << status.message();

  RowBatch out;
  ASSERT_EQ(Gather(context, store, &out, {3, 0, 2, 1}), 4u);
  EXPECT_THAT(test::ReadColumn<uint32_t>(out, 0),
              testing::ElementsAre(41, 5, 40, 6));
}

TEST(RowStoreTest, FinishAdoptsFullUnsharedChunksZeroCopy) {
  Context context;
  StringPool pool;
  RowStore store;
  std::vector<int64_t> first(kMaxBatchRows);
  std::vector<int64_t> second(kMaxBatchRows);
  for (uint32_t i = 0; i < kMaxBatchRows; ++i) {
    first[i] = i;
    second[i] = kMaxBatchRows + i;
  }

  RowBatch batch;
  FillBuffer(context, &batch, first);
  const void* ptr0 = batch.column(0).data();
  ASSERT_TRUE(store.Append(batch, context).ok());

  FillBuffer(context, &batch, second);
  const void* ptr1 = batch.column(0).data();
  ASSERT_TRUE(store.Append(batch, context).ok());
  batch.Reset();

  uint64_t bytes_before = context.allocated_buffer_bytes();
  auto df_or = store.Finish({"v"}, &pool);
  ASSERT_TRUE(df_or.ok()) << df_or.status().message();
  EXPECT_EQ(store.size(), 0u);
  EXPECT_LT(context.allocated_buffer_bytes(), bytes_before);

  const dataframe::Dataframe& df = *df_or;
  ASSERT_EQ(df.row_count(), kMaxBatchRows * 2);
  const auto& storage = df.column(0).storage.unchecked_get<Int64>();
  EXPECT_EQ(storage.chunk_data(0), ptr0);
  EXPECT_EQ(storage.chunk_data(1), ptr1);
  EXPECT_EQ(df.column(0).sort_state, SortState{Sorted{}});
  EXPECT_EQ(df.column(0).duplicate_state, DuplicateState{NoDuplicates{}});
  EXPECT_EQ(storage[0], 0);
  EXPECT_EQ(storage[kMaxBatchRows * 2 - 1],
            static_cast<int64_t>(kMaxBatchRows * 2 - 1));
}

TEST(RowStoreTest, FinishHandlesNullsVariantsSequencesAndEmpty) {
  Context context;
  StringPool pool;

  // Empty store produces an empty finalized dataframe.
  {
    RowStore empty;
    auto df_or = empty.Finish({"a", "b"}, &pool);
    ASSERT_TRUE(df_or.ok()) << df_or.status().message();
    EXPECT_EQ(df_or->row_count(), 0u);
    EXPECT_EQ(df_or->column_names().size(), 2u);
  }

  // Nullable owned chunk + identity sequence + uniform variant column.
  {
    RowStore store;
    RowBatch batch;
    ColumnBuffer val_buf = context.TakeBuffer(sizeof(int64_t));
    val_buf.chunk().SizeValidity();
    val_buf.chunk().validity.ClearAllBits();
    val_buf.chunk().Values<int64_t>()[0] = 10;
    val_buf.chunk().validity.set(0);
    val_buf.chunk().Values<int64_t>()[2] = 30;
    val_buf.chunk().validity.set(2);

    ColumnBuffer var_buf = context.TakeBuffer(sizeof(Variant));
    auto* vars = var_buf.chunk().Values<Variant>();
    vars[0] = Variant::Int64(100);
    vars[1] = Variant::Null();
    vars[2] = Variant::Int64(300);

    batch.AddBorrowedColumn(ColumnView::Sequence(nullptr, 0));
    batch.AddColumn(ColumnView::Reference(StorageType{Int64{}},
                                          val_buf.chunk().Values<int64_t>(),
                                          &val_buf.chunk().validity),
                    std::move(val_buf));
    batch.AddColumn(ColumnView::Variants(vars), std::move(var_buf));
    batch.SetRowCount(3);
    ASSERT_TRUE(store.Append(batch, context).ok());
    batch.Reset();

    auto df_or = store.Finish({"id", "x", "v"}, &pool);
    ASSERT_TRUE(df_or.ok()) << df_or.status().message();
    const dataframe::Dataframe& df = *df_or;
    ASSERT_EQ(df.row_count(), 3u);
    EXPECT_TRUE(df.column(0).storage.type().Is<Id>());
    EXPECT_TRUE(df.column(1).null_storage.nullability().Is<Nullable>());
    EXPECT_TRUE(df.column(2).storage.type().Is<Int64>());
    EXPECT_TRUE(df.column(2).null_storage.nullability().Is<Nullable>());
    const auto& x_bv = df.column(1).null_storage.unchecked_get<Nullable>();
    EXPECT_TRUE(x_bv.bit_vector.is_set(0));
    EXPECT_FALSE(x_bv.bit_vector.is_set(1));
    EXPECT_TRUE(x_bv.bit_vector.is_set(2));
    EXPECT_EQ(df.column(1).storage.unchecked_get<Int64>()[0], 10);
    EXPECT_EQ(df.column(1).storage.unchecked_get<Int64>()[2], 30);
    EXPECT_EQ(df.column(2).storage.unchecked_get<Int64>()[0], 100);
    EXPECT_EQ(df.column(2).storage.unchecked_get<Int64>()[2], 300);
  }

  // Mixed types in a variant column fail cleanly.
  {
    RowStore store;
    RowBatch batch;
    ColumnBuffer var_buf = context.TakeBuffer(sizeof(Variant));
    auto* vars = var_buf.chunk().Values<Variant>();
    vars[0] = Variant::Int64(1);
    vars[1] = Variant::Double(2.5);
    batch.AddColumn(ColumnView::Variants(vars), std::move(var_buf));
    batch.SetRowCount(2);
    ASSERT_TRUE(store.Append(batch, context).ok());
    batch.Reset();
    auto df_or = store.Finish({"mixed"}, &pool);
    EXPECT_FALSE(df_or.ok());
  }
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
