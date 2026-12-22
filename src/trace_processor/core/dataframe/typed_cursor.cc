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
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/dataframe_extensions.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/selection.h"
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
  prepared_finalized_ = false;
  last_execution_generation_ = std::numeric_limits<uint64_t>::max();
  last_execution_mutation_count_ = std::numeric_limits<uint64_t>::max();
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
  const core::exec::ColumnView& ids = batch_->column(0);
  const core::exec::Selection& sel = batch_->selection();
  kept_ = sel.prefix() ? nullptr : sel.indices();
  if (ids.kind() == core::exec::ColumnView::Kind::kSequence) {
    ids_ = nullptr;
    first_id_ = ids.start();
  } else {
    PERFETTO_DCHECK(ids.kind() == core::exec::ColumnView::Kind::kFlat);
    ids_ = static_cast<const uint32_t*>(ids.data()) + ids.start();
  }
  size_ = sel.size();
}

void TypedCursor::PrepareCursorInternal() {
  last_execution_generation_ = dataframe_->replacement_generation_;
  last_execution_mutation_count_ = GetMutations();
  prepared_finalized_ = dataframe_->finalized_;

  // The id column holds each row's index, which the cursor outputs.
  std::optional<uint32_t> id_column;
  for (uint32_t i = 0; i < dataframe_->column_count(); ++i) {
    if (dataframe_->column(i).storage.type().Is<Id>()) {
      id_column = i;
      break;
    }
  }
  PERFETTO_CHECK(id_column);
  std::vector<uint8_t> constant(filter_specs_.size(), 0);
  uint32_t outputs[] = {*id_column};
  DataframeQuery query{filter_specs_, constant,    {},
                       sort_specs_,   LimitSpec{}, outputs};
  pipeline::PreparedStatement stmt = BuildStatement(*dataframe_, query);
  const Dataframe* df = dataframe_;
  pipeline::ExecutionContext ctx{
      df->string_pool(), nullptr, nullptr, {&df, &df + 1}};
  base::StatusOr<pipeline::BatchIterator> batches =
      std::move(stmt).Execute(ctx);
  PERFETTO_CHECK(batches.ok());
  batches_ = std::move(*batches);
  params_ = batches_->MakeBindings<Fetcher>();
}

}  // namespace perfetto::trace_processor::core::dataframe
