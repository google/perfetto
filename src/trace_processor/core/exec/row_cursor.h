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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_ROW_CURSOR_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_ROW_CURSOR_H_

#include <cstdint>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/param_value.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/row_store.h"

namespace perfetto::trace_processor::core::exec {

class Pipelines;

// Reads one execution of a plan a row at a time.
//
// This is the executor: it creates the state and owns the batch and the
// Context the run fills columns from, which is what
// lets the plan itself be const. A new batch is pulled only when the current
// one is exhausted.
class RowCursor {
 public:
  explicit RowCursor(const Source& source);
  RowCursor(Source&&) = delete;

  // As above, for a plan whose other pipelines, `pipelines`, `source` and
  // its steps read (see Pipelines). Both must outlive the cursor.
  RowCursor(const Source& source, const Pipelines& pipelines);
  ~RowCursor();

  // Rewinds and moves to the first row, the run's filters comparing with
  // `params` (see Context::SetParams).
  bool Open(base::Span<const ParamValue> params = {}) {
    context_.SetParams(params);
    Restart(source_, *state_);
    batch_ = nullptr;
    index_ = 0;
    size_ = 0;
    placed_ = 0;
    in_place_ = nullptr;
    current_ = nullptr;
    current_row_ = 0;
    exhausted_ = false;
    return Pull();
  }

  // Ends the run, giving back what it held: at eof until the next Open().
  void Close() {
    context_.EndRun();
    batch_ = nullptr;
    index_ = 0;
    size_ = 0;
    in_place_ = nullptr;
    current_ = nullptr;
  }

  // Moves to the next row, pulling a new batch if this one is exhausted. At
  // eof it stays put and keeps returning false.
  PERFETTO_ALWAYS_INLINE bool Next() {
    if (PERFETTO_UNLIKELY(index_ == size_)) {
      return false;
    }
    if (++index_ != size_) {
      Locate();
      return true;
    }
    // The source said this batch was its last: no pull needed to find eof.
    if (PERFETTO_LIKELY(exhausted_)) {
      context_.EndRun();
      return false;
    }
    return Pull();
  }

  bool eof() const { return index_ == size_; }

  const base::Status& status() const { return context_.error(); }

  // The value of `column` at the current row.
  template <typename T>
  PERFETTO_ALWAYS_INLINE T Value(uint32_t column) const {
    PERFETTO_DCHECK(index_ < size_);
    return columns_[column].At<T>(current_row_);
  }

  // Column `column` of batch(). Only while not at eof.
  PERFETTO_ALWAYS_INLINE const ColumnView& column(uint32_t column) const {
    PERFETTO_DCHECK(current_);
    return columns_[column];
  }

  // The batch the current row is in. Only while not at eof.
  PERFETTO_ALWAYS_INLINE const RowBatch& batch() const {
    PERFETTO_DCHECK(current_);
    return *current_;
  }
  // Which of the rows batch() keeps the current row is. Not for rows read in
  // place (see Source::InPlace).
  uint32_t row() const {
    PERFETTO_DCHECK(!in_place_);
    return index_;
  }
  // The batch row the current row is: where it is in each column.
  uint32_t batch_row() const {
    PERFETTO_DCHECK(index_ < size_);
    return current_row_;
  }

 private:
  bool Pull();

  // Finds where the current row is held.
  PERFETTO_ALWAYS_INLINE void Locate() {
    if (PERFETTO_UNLIKELY(in_place_ != nullptr)) {
      uint32_t at = placed_ + index_;
      current_ = in_place_->batches[in_place_->batch[at]];
      columns_ = current_->columns();
      current_row_ = in_place_->row[at];
    } else {
      current_row_ = batch_->selection()[index_];
    }
  }

  const Source& source_;
  // Before the state and the batch, which hold its buffers.
  Context context_;
  OperatorState* state_ = nullptr;
  RowBatch scratch_;
  // The source's current batch, valid until the next pull.
  RowBatch* batch_ = nullptr;
  uint32_t index_ = 0;
  uint32_t size_ = 0;
  // Set when the source serves rows in place: where they are and how many came
  // before this batch.
  const RowsInPlace* in_place_ = nullptr;
  uint32_t placed_ = 0;
  // Where the current row is held, and its columns.
  const RowBatch* current_ = nullptr;
  const ColumnView* columns_ = nullptr;
  uint32_t current_row_ = 0;
  // Whether the source can serve rows in place (see Source::HasInPlace).
  bool may_be_in_place_ = false;
  // Whether the current batch is the source's last (see RowBatch::last).
  bool exhausted_ = false;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_ROW_CURSOR_H_
