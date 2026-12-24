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

#include "src/trace_processor/core/exec/row_batch.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/util/bit_vector.h"

namespace perfetto::trace_processor::core::exec {

Context::Context() = default;

Context::~Context() {
  nulls_ = ColumnBuffer();
}

const ColumnBuffer& Context::NullBuffer() {
  if (PERFETTO_UNLIKELY(!nulls_)) {
    // Shared by columns of every type, so as wide as the widest.
    nulls_ = TakeBuffer(ColumnChunk::kMaxValueSize);
    ColumnChunk& chunk = nulls_.chunk();
    memset(chunk.Values<uint8_t>(), 0,
           kMaxBatchRows * ColumnChunk::kMaxValueSize);
    chunk.validity = BitVector::CreateWithSize(kMaxBatchRows, false);
  }
  return nulls_;
}

void Context::SetPipelines(const Pipelines* pipelines) {
  PERFETTO_CHECK(!slots_);
  pipelines_ = pipelines;
  slot_count_ = pipelines ? pipelines->size() : 0;
  slots_ = std::make_unique<Slot[]>(slot_count_);
}

Context::Slot& Context::Start(uint32_t id) {
  PERFETTO_CHECK(id < slot_count_);
  Slot& slot = slots_[id];
  const Pipelines::Entry& entry = (*pipelines_)[id];
  if (!slot.pipeline) {
    RunMemory* outer = making_;
    making_ = &slot.memory;
    slot.pipeline = entry.pipeline->MakeState(*this);
    if (entry.sink) {
      slot.state = entry.sink->MakeSinkState(*this);
    }
    making_ = outer;
  } else {
    // A run ended by EndPipelineRun() is cleared already.
    if (slot.running) {
      EndRun(slot.memory);
    }
    entry.pipeline->Rewind(*slot.pipeline);
  }
  slot.running = true;
  return slot;
}

base::StatusOr<OperatorState*> Context::BuildSink(uint32_t id) {
  if (slots_[id].built) {
    return slots_[id].state;
  }
  Slot& slot = Start(id);
  const Pipelines::Entry& entry = (*pipelines_)[id];
  const Pipeline& pipeline = *entry.pipeline;
  const Sink& sink = *entry.sink;
  base::Status status;
  while (RowBatch* batch = pipeline.Next(*slot.pipeline)) {
    status = sink.ConsumeBatch(*batch, *slot.state);
    if (!status.ok()) {
      break;
    }
  }
  if (status.ok() && failed()) {
    status = error_;
  }
  if (status.ok()) {
    status = sink.FinalizeSink(*slot.state);
  }
  if (!status.ok()) {
    EndPipelineRun(id);
    return status;
  }
  slot.built = true;
  return slot.state;
}

OperatorState* Context::IfBuilt(uint32_t id) const {
  return slots_[id].built ? slots_[id].state : nullptr;
}

RowBatch* Context::NextBatch(uint32_t id) {
  Slot& slot = slots_[id].running ? slots_[id] : Start(id);
  const Pipelines::Entry& entry = (*pipelines_)[id];
  return entry.pipeline->Next(*slot.pipeline);
}

void Context::EndPipelineRun(uint32_t id) {
  Slot& slot = slots_[id];
  if (!slot.running) {
    return;
  }
  slot.running = false;
  slot.built = false;
  EndRun(slot.memory);
}

void Context::EndRun(RunMemory& memory) {
  memory.run.Clear();
  memory.scratch.Clear();
  memory.values.Clear();
  for (uint32_t id : memory.uses) {
    EndPipelineRun(id);
  }
}

void Context::Fail(base::Status status) {
  if (error_.ok()) {
    error_ = std::move(status);
  }
}

void RowBatch::AddNullColumnLike(const ColumnShape* like,
                                 StorageType fallback,
                                 Context& context) {
  if (like && like->kind.Is<ColumnView::VariantColumn>()) {
    // Zeroed, the null buffer's values are null Variants.
    const ColumnBuffer& nulls = context.NullBuffer();
    AddColumn(ColumnView::Variants(nulls.chunk().Values<Variant>()), nulls);
    return;
  }
  AddNullColumn(like ? like->type : fallback, context);
}

RowBatch& RowBatch::operator=(RowBatch&& other) noexcept {
  if (this == &other) {
    return *this;
  }
  own_columns_ = std::move(other.own_columns_);
  own_buffers_ = std::move(other.own_buffers_);
  if (other.owned_) {
    Repoint();
  } else {
    SetColumns(other.columns_, other.column_count_, other.buffers_,
               other.buffer_count_);
  }
  selection_.CopyFrom(other.selection_);
  last_ = false;
  other.Reset();
  return *this;
}

void RowBatch::CopyFrom(const RowBatch& other) {
  PERFETTO_DCHECK(&other != this);
  own_columns_.assign(other.columns_, other.columns_ + other.column_count_);
  own_buffers_.assign(other.buffers_, other.buffers_ + other.buffer_count_);
  Repoint();
  selection_.CopyFrom(other.selection_);
  last_ = false;
}

void RowBatch::Project(const RowBatch& other,
                       base::Span<const uint32_t> columns) {
  Reset();
  for (uint32_t column : columns) {
    AddColumn(other.column(column), other.buffer(column));
  }
  selection_.CopyFrom(other.selection_);
}

void RowBatch::AddColumn(const ColumnView& view, ColumnBuffer buffer) {
  Own();
  own_columns_.push_back(view);
  own_buffers_.push_back(std::move(buffer));
  Repoint();
}

void RowBatch::AddColumns(const RowBatch& other) {
  for (uint32_t c = 0; c < other.column_count(); ++c) {
    AddColumn(other.column(c), other.buffer(c));
  }
}

void RowBatch::SetColumn(uint32_t column,
                         const ColumnView& view,
                         ColumnBuffer buffer) {
  Own();
  own_columns_[column] = view;
  own_buffers_[column] = std::move(buffer);
  Repoint();
}

void RowBatch::Reset() {
  own_columns_.clear();
  own_buffers_.clear();
  Repoint();
  selection_.Reset(0);
  last_ = false;
}

void RowBatch::Own() {
  if (!owned_) {
    own_columns_.assign(columns_, columns_ + column_count_);
    own_buffers_.assign(buffers_, buffers_ + buffer_count_);
    Repoint();
  }
}

void BatchBuffer::Append(const RowBatch& in, Context& context) {
  if (!in.size())
    return;
  uint32_t before = size_, total = before + in.size();
  // Callers remove rows before a batch overflows. The planner guarantees
  // every batch of a step has the same columns.
  PERFETTO_DCHECK(total <= kMaxBatchRows);
  if (before) {
    PERFETTO_DCHECK(in.column_count() == columns_.size());
#if PERFETTO_DCHECK_IS_ON()
    for (uint32_t c = 0; c < in.column_count(); ++c) {
      PERFETTO_DCHECK(SameLogicalType(ColumnShape::Of(columns_[c].view),
                                      ColumnShape::Of(in.column(c))));
    }
#endif
  } else {
    columns_.resize(in.column_count());
    for (uint32_t c = 0; c < in.column_count(); ++c) {
      columns_[c].view = in.column(c);
    }
  }
  for (uint32_t c = 0; c < in.column_count(); ++c) {
    Column& column = columns_[c];
    if (!column.packed) {
      column.packed = context.TakeBuffer(ValueWidth(in.column(c)));
    }
    column.packed.chunk().CopyFrom(in, c, before);
    column.nullable |= in.column(c).validity() != nullptr;
  }
  size_ = total;
}

void BatchBuffer::Take(RowBatch& out) {
  out.Reset();
  for (Column& column : columns_) {
    // Viewed before the buffer is moved: arguments may be evaluated in any
    // order.
    ColumnView view = column.packed.chunk().View(column.view, column.nullable);
    out.AddColumn(view, std::move(column.packed));
  }
  out.SetRowCount(size_);
  Clear();
}

}  // namespace perfetto::trace_processor::core::exec
