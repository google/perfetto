/*
 * Copyright (C) 2022 The Android Open Source Project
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

#include "src/trace_processor/plugins/ancestor/ancestor_impl.h"

#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/trace_processor/basic_types.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/dataframe_scannable.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/slice_tables_py.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor {
namespace {

TEST(Ancestor, SliceTableNullConstraint) {
  // Insert a row to make sure that we are not returning an empty table just
  // because the source is empty.
  TraceStorage storage;
  storage.mutable_slice_table()->Insert({});
  core::exec::DataframeScannable scannable(&storage.slice_table().dataframe());

  Ancestor::SliceCursor cursor(Ancestor::Type::kSlice,
                               storage.mutable_string_pool(), scannable);

  // Check that if we pass start_id = NULL as a constraint, we correctly return
  // an empty table.
  bool res = cursor.Run({SqlValue()});
  ASSERT_TRUE(res);
  ASSERT_EQ(cursor.dataframe()->row_count(), 0u);
}

TEST(Ancestor, CallsiteTableNullConstraint) {
  // Insert a row to make sure that we are not returning an empty table just
  // because the source is empty.
  TraceStorage storage;
  storage.mutable_stack_profile_callsite_table()->Insert({});
  core::exec::DataframeScannable scannable(
      &storage.stack_profile_callsite_table().dataframe());

  Ancestor::StackProfileCursor cursor(storage.mutable_string_pool(), scannable);

  // Check that if we pass start_id = NULL as a constraint, we correctly return
  // an empty table.
  bool res = cursor.Run({SqlValue()});
  ASSERT_TRUE(res);
  ASSERT_EQ(cursor.dataframe()->row_count(), 0u);
}

// Minimal non-Dataframe Scannable exposing SliceTable's schema.
class CustomSliceScannable final : public core::exec::Scannable {
 public:
  struct Row {
    uint32_t id;
    int64_t ts;
    int64_t dur;
    uint32_t track_id;
    uint32_t depth;
    std::optional<uint32_t> parent_id;
  };

  CustomSliceScannable(StringPool* pool, std::vector<Row> rows)
      : pool_(pool), row_count_(static_cast<uint32_t>(rows.size())) {
    parent_valid_ = core::ChunkBits::CreateWithSize(row_count_);
    for (uint32_t i = 0; i < row_count_; ++i) {
      ids_.push_back(rows[i].id);
      ts_.push_back(rows[i].ts);
      dur_.push_back(rows[i].dur);
      track_ids_.push_back(rows[i].track_id);
      depths_.push_back(rows[i].depth);
      if (rows[i].parent_id) {
        parent_ids_.push_back(*rows[i].parent_id);
        parent_valid_.set(i);
      } else {
        parent_ids_.push_back(0);
      }
    }
    zeros_u32_.assign(row_count_, 0);
    zeros_i64_.assign(row_count_, 0);
    zeros_str_.assign(row_count_, kNullStringId);
    all_null_bv_ = core::ChunkBits::CreateWithSize(row_count_);
  }

  uint32_t column_count() const override {
    return tables::SliceTable::kSpec.kColumnCount;
  }
  std::string_view column_name(uint32_t col) const override {
    return tables::SliceTable::kSpec.column_names[col];
  }
  core::exec::ScannableColumn column_info(uint32_t col) const override {
    const auto& spec = tables::SliceTable::kSpec.column_specs[col];
    return {spec.type,       spec.nullability,
            spec.sort_state, spec.duplicate_state,
            row_count_,      false};
  }
  uint32_t row_count() const override { return row_count_; }
  StringPool* string_pool() const override { return pool_; }

  core::exec::Source* MakeSource(
      core::ObjectArena* arena,
      const core::exec::ScanSpec& spec) const override {
    std::vector<uint32_t> cols(spec.columns.b, spec.columns.e);
    return arena->New<SliceSource>(this, std::move(cols));
  }

 private:
  class SliceSource final : public core::exec::Source {
   public:
    static constexpr char kType = 0;
    const void* type() const override { return &kType; }

    SliceSource(const CustomSliceScannable* owner, std::vector<uint32_t> cols)
        : owner_(owner), cols_(std::move(cols)) {}

    core::exec::OperatorState* MakeState(
        core::exec::Context& ctx) const override {
      return ctx.NewState<State>();
    }

    bool GetData(core::exec::RowBatch& out,
                 core::exec::OperatorState& raw) const override {
      auto& s = raw.Cast<State>();
      if (s.done || owner_->row_count_ == 0) {
        return false;
      }
      s.done = true;
      out.Reset();
      out.SetRowCount(owner_->row_count_);
      using CI = tables::SliceTable::ColumnIndex;
      for (uint32_t col : cols_) {
        switch (col) {
          case CI::id:
            out.AddBorrowedColumn(core::exec::ColumnView::Reference(
                core::Uint32{}, owner_->ids_.data(), nullptr, 0));
            break;
          case CI::ts:
            out.AddBorrowedColumn(core::exec::ColumnView::Reference(
                core::Int64{}, owner_->ts_.data(), nullptr, 0));
            break;
          case CI::dur:
            out.AddBorrowedColumn(core::exec::ColumnView::Reference(
                core::Int64{}, owner_->dur_.data(), nullptr, 0));
            break;
          case CI::track_id:
            out.AddBorrowedColumn(core::exec::ColumnView::Reference(
                core::Uint32{}, owner_->track_ids_.data(), nullptr, 0));
            break;
          case CI::depth:
            out.AddBorrowedColumn(core::exec::ColumnView::Reference(
                core::Uint32{}, owner_->depths_.data(), nullptr, 0));
            break;
          case CI::parent_id:
            out.AddBorrowedColumn(core::exec::ColumnView::Reference(
                core::Uint32{}, owner_->parent_ids_.data(),
                &owner_->parent_valid_, 0));
            break;
          case CI::category:
          case CI::name:
            out.AddBorrowedColumn(core::exec::ColumnView::Reference(
                core::String{}, owner_->zeros_str_.data(),
                &owner_->all_null_bv_, 0));
            break;
          case CI::arg_set_id:
            out.AddBorrowedColumn(core::exec::ColumnView::Reference(
                core::Uint32{}, owner_->zeros_u32_.data(),
                &owner_->all_null_bv_, 0));
            break;
          default:
            out.AddBorrowedColumn(core::exec::ColumnView::Reference(
                core::Int64{}, owner_->zeros_i64_.data(), &owner_->all_null_bv_,
                0));
            break;
        }
      }
      return true;
    }

    void Rewind(core::exec::OperatorState& raw) const override {
      raw.Cast<State>().done = false;
    }

   private:
    struct State final : core::exec::OperatorState {
      explicit State(core::exec::Context& ctx) : OperatorState(ctx) {}
      bool done = false;
    };
    const CustomSliceScannable* owner_;
    std::vector<uint32_t> cols_;
  };

  StringPool* pool_;
  uint32_t row_count_;
  std::vector<uint32_t> ids_;
  std::vector<int64_t> ts_;
  std::vector<int64_t> dur_;
  std::vector<uint32_t> track_ids_;
  std::vector<uint32_t> depths_;
  std::vector<uint32_t> parent_ids_;
  core::ChunkBits parent_valid_;
  std::vector<uint32_t> zeros_u32_;
  std::vector<int64_t> zeros_i64_;
  std::vector<StringPool::Id> zeros_str_;
  core::ChunkBits all_null_bv_;
};

TEST(Ancestor, WorksOverNonDataframeScannable) {
  StringPool pool;
  CustomSliceScannable scannable(&pool, {
                                            {0, 100, 50, 1, 0, std::nullopt},
                                            {1, 110, 30, 1, 1, 0u},
                                            {2, 120, 10, 1, 2, 1u},
                                        });

  Ancestor::SliceCursor cursor(Ancestor::Type::kSlice, &pool, scannable);
  ASSERT_TRUE(cursor.Run({SqlValue::Long(2)}));
  const auto* df = cursor.dataframe();
  ASSERT_EQ(df->row_count(), 2u);
  using CI = tables::SliceSubsetTable::ColumnIndex;
  EXPECT_EQ(df->GetCellUnchecked<CI::id>(tables::SliceSubsetTable::kSpec, 0),
            0u);
  EXPECT_EQ(df->GetCellUnchecked<CI::id>(tables::SliceSubsetTable::kSpec, 1),
            1u);
}

}  // namespace
}  // namespace perfetto::trace_processor
