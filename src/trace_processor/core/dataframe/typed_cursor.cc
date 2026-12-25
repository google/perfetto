/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include "src/trace_processor/core/dataframe/typed_cursor.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/dataframe_extensions.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/core/util/slab.h"
#include "src/trace_processor/perfetto_sql/pipeline/iterator.h"
#include "src/trace_processor/perfetto_sql/pipeline/prepared_statement.h"

namespace perfetto::trace_processor::core::dataframe {

TypedCursor::~TypedCursor() = default;

void TypedCursor::Reset() {
  std::fill(filter_values_.begin(), filter_values_.end(), FilterValue{});
  std::fill(filter_value_list_states_.begin(), filter_value_list_states_.end(),
            FilterValueListState{});
  batches_.reset();
  batch_.reset();
  index_ = size_ = 0;
  last_version_ = std::numeric_limits<uint64_t>::max();
}

void TypedCursor::ExecuteUnchecked() {
  if (PERFETTO_UNLIKELY(NeedsPrepareCursor())) {
    PrepareCursorInternal();
  }
  Fetcher fetcher{{}, filter_values_.data(), filter_value_list_states_.data()};
  batches_->Open(params_.Bind(fetcher));
  NextBatch();
}

void TypedCursor::NextBatch() {
  batch_ = batches_->Next();
  PERFETTO_DCHECK(batches_->status().ok());
  index_ = 0;
  size_ = 0;
  if (!batch_) {
    return;
  }
  const core::exec::Selection& sel = batch_->selection();
  kept_ = sel.prefix() ? nullptr : sel.indices();
  if (id_batch_col_ != kInvalidCol) {
    const core::exec::ColumnView& ids = batch_->column(id_batch_col_);
    if (ids.kind().Is<core::exec::ColumnView::SequenceColumn>()) {
      ids_ = nullptr;
      first_id_ = ids.start();
    } else {
      PERFETTO_DCHECK(ids.kind().Is<core::exec::ColumnView::FlatColumn>());
      ids_ = static_cast<const uint32_t*>(ids.data()) + ids.start();
    }
  }
  size_ = sel.size();
}

void TypedCursor::PrepareCursorInternal() {
  PERFETTO_DCHECK(scannable_ != nullptr);
  last_version_ = scannable_->version();

  uint32_t col_count = scannable_->column_count();
  std::optional<uint32_t> id_column;
  for (uint32_t i = 0; i < col_count; ++i) {
    if (scannable_->column_info(i).type.Is<Id>()) {
      id_column = i;
      break;
    }
  }

  std::vector<uint32_t> outputs = output_columns_;
  if (outputs.empty()) {
    outputs.resize(col_count);
    std::iota(outputs.begin(), outputs.end(), 0u);
  }
  col_to_batch_ = core::Slab<uint32_t>::Alloc(col_count);
  std::fill(col_to_batch_.begin(), col_to_batch_.end(), kInvalidCol);
  for (uint32_t i = 0; i < outputs.size(); ++i) {
    PERFETTO_DCHECK(outputs[i] < col_count);
    PERFETTO_DCHECK(col_to_batch_[outputs[i]] == kInvalidCol);
    col_to_batch_[outputs[i]] = i;
  }
  id_batch_col_ = id_column ? col_to_batch_[*id_column] : kInvalidCol;

  std::vector<uint8_t> constant(filter_specs_.size(), 0);
  DataframeQuery query{filter_specs_, constant,    {},
                       sort_specs_,   LimitSpec{}, outputs};
  pipeline::PreparedStatement stmt = BuildStatement(*scannable_, query);
  const core::exec::Scannable* arg = scannable_;
  pipeline::ExecutionContext ctx{
      scannable_->string_pool(), nullptr, nullptr, {&arg, &arg + 1}};
  base::StatusOr<pipeline::BatchIterator> batches =
      std::move(stmt).Execute(ctx);
  PERFETTO_CHECK(batches.ok());
  batches_ = std::move(*batches);
  params_ = batches_->MakeBindings<Fetcher>();
}

}  // namespace perfetto::trace_processor::core::dataframe
