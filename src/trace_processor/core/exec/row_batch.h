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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_ROW_BATCH_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_ROW_BATCH_H_

#include <algorithm>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/object_arena.h"
#include "src/trace_processor/core/util/run_arenas.h"

namespace perfetto::trace_processor::core::exec {

// What one run of a pipeline holds, beyond the states of its steps: the
// arenas its steps' run members are made in, which ending the run clears, and
// the other pipelines it used, whose runs end with it.
struct RunMemory {
  // Whether ending a run has anything to do.
  bool empty() const {
    return run.empty() && scratch.empty() && values.empty() && uses.empty();
  }

  RunArena run;
  ScratchArena scratch;
  ValueArena values;
  FlexVector<uint32_t> uses;
};

struct ParamValue;
class OperatorState;
class RowBatch;
class Pipelines;

// What one execution of a plan shares as it runs: the storage the batches'
// own columns are in, the states of its steps, what each pipeline's run holds,
// and the run's first failure.
//
// A step takes a buffer for each column it fills, sized for the column's
// values, and hands it to the batch; once no batch holds it, the buffer comes
// back to be taken again (see BufferPool). States are made once and kept for
// every run (see OperatorState); each pipeline has its own RunMemory, which
// ending its run clears.
//
// Must outlive every batch holding one of its buffers.
class Context {
 public:
  Context();
  ~Context();
  Context(const Context&) = delete;
  Context& operator=(const Context&) = delete;

  // A buffer no batch holds, for values `width` bytes wide (see ValueWidth),
  // holding whatever it last held.
  ColumnBuffer TakeBuffer(uint32_t width) { return buffers_.Take(width); }

  // The bytes of value storage taken for buffers so far, held or free.
  uint64_t allocated_buffer_bytes() const { return buffers_.allocated_bytes(); }

  // Attaches a shared soft memory budget for buffer allocations.
  void SetMemoryBudget(MemoryBudget* budget) {
    buffers_.SetMemoryBudget(budget);
  }
  MemoryBudget* memory_budget() const { return buffers_.memory_budget(); }

  // A shared buffer for columns with no values: every row is null and every
  // value is zero.
  const ColumnBuffer& NullBuffer();

  // The next run's params: the values its operators compare with, already
  // cast (see ParamValue). Nothing is copied: the caller keeps them alive and
  // unchanged until the run ends.
  void SetParams(base::Span<const ParamValue> params) { params_ = params; }
  base::Span<const ParamValue> params() const { return params_; }

  // The plan's pipelines besides its main one, which its steps read by id
  // (see Pipelines). Set before any state of the plan is made.
  void SetPipelines(const Pipelines* pipelines);

  // What pipeline `id`'s sink built: built by running the pipeline to its end
  // the first time it is asked for in a run. When to build is decided here
  // alone, so an executor could build sinks first instead.
  base::StatusOr<OperatorState*> BuildSink(uint32_t id);

  // What pipeline `id`'s sink built, or null if it is not built in this run.
  OperatorState* IfBuilt(uint32_t id) const;

  // The next batch of pipeline `id`, streamed, started the first time it is
  // asked for in a run. Null at its end or on failure (see failed()).
  RowBatch* NextBatch(uint32_t id);

  // Ends the run of pipeline `id` and of what its sink built, so the next asks
  // for them afresh.
  void EndPipelineRun(uint32_t id);

  // Ends the run of the plan's main pipeline: clears its RunMemory and ends
  // the runs of the pipelines it used, once a run. The failure stays until
  // the next run starts (see StartRun()).
  void EndRun() {
    if (!main_ended_) {
      main_ended_ = true;
      if (!main_.empty()) {
        EndRun(main_);
      }
    }
  }

  // Starts a run of the plan's main pipeline, whose last run has ended.
  void StartRun() {
    main_ended_ = false;
    ClearFailure();
  }

  // Records why the run failed. Only the first failure is kept.
  void Fail(base::Status status);
  void ClearFailure() {
    if (!error_.ok()) {
      error_ = base::OkStatus();
    }
  }
  // The run's first failure, or ok.
  const base::Status& error() const { return error_; }
  bool failed() const { return !error_.ok(); }

  // Makes a step's state, passing `this` first. It lives as long as the
  // context.
  template <typename T, typename... Args>
  T* NewState(Args&&... args) {
    static_assert(std::is_trivially_destructible_v<T>,
                  "a state is plain data: anything with storage of its own "
                  "lives in an arena");
    return states_.New<T>(*this, std::forward<Args>(args)...);
  }

  // What a state being made keeps, in its pipeline's memory (see operator.h).
  template <typename T, typename... Args>
  T& NewForRun(Args&&... args) {
    return *making().run.New<T>(std::forward<Args>(args)...);
  }
  template <typename T, typename... Args>
  T& NewScratch(Args&&... args) {
    return *making().scratch.New<T>(std::forward<Args>(args)...);
  }
  template <typename T>
  T& NewValue(T initial = T()) {
    return *making().values.New<T>(initial);
  }
  template <typename T, typename... Args>
  T& NewForState(Args&&... args) {
    return *states_.New<T>(std::forward<Args>(args)...);
  }

  // Ends pipeline `id`'s run with the run of the pipeline being made.
  void AddUse(uint32_t id) { making().uses.push_back(id); }

 private:
  RunMemory& making() {
    PERFETTO_DCHECK(making_);
    return *making_;
  }

  // A pipeline's states, made the first time it runs and kept for the next
  // runs, which end them instead.
  struct Slot {
    OperatorState* pipeline = nullptr;
    OperatorState* state = nullptr;
    RunMemory memory;
    bool running = false;
    bool built = false;
  };

  // Starts a run of pipeline `id`.
  Slot& Start(uint32_t id);
  void EndRun(RunMemory& memory);

  // Declared before `nulls_` and the pipelines' states, so it outlives them.
  BufferPool buffers_;
  ColumnBuffer nulls_;
  base::Span<const ParamValue> params_;
  const Pipelines* pipelines_ = nullptr;
  // By pipeline, sized once, as running a pipeline can run another within it.
  std::unique_ptr<Slot[]> slots_;
  uint32_t slot_count_ = 0;
  base::Status error_;
  // Declared after `buffers_` and `nulls_`, so what holds their buffers goes
  // first.
  RunMemory main_;
  bool main_ended_ = false;
  RunMemory* making_ = &main_;
  ObjectArena states_;
};

// A batch of columns, all with the same rows, and which of those rows are
// kept.
//
// A batch has row_count() rows, and every column a window of as many. Its
// selection says which of them are kept: size() of them. Whoever reads a
// batch reads only the rows kept, the `i`th of which is batch row
// `selection()[i]`; Value() does both steps. Dropping rows narrows the
// selection and leaves the columns as they are.
//
// A column either borrows storage which outlives the run, such as a
// dataframe's, or is onto a ColumnBuffer the batch holds a copy of. Either
// way, keeping a batch's rows is copying the batch: its values are never
// copied, and stay as they are for as long as the copy is kept.
//
// The views themselves are either the batch's own or lent by its producer,
// which fills the same ones batch after batch (SetColumns): then a batch costs
// the producer only what changes in them. A batch copies lent views before
// changing any column, so whoever changes a batch never writes into its
// producer's.
class RowBatch {
 public:
  RowBatch() = default;
  RowBatch(const RowBatch&) = delete;
  RowBatch& operator=(const RowBatch&) = delete;
  RowBatch(RowBatch&& other) noexcept { *this = std::move(other); }
  RowBatch& operator=(RowBatch&& other) noexcept;

  // How many rows are kept.
  uint32_t size() const { return selection_.size(); }

  // How many rows each column has, kept or not.
  uint32_t row_count() const { return selection_.rows(); }

  // Gives every column `rows` rows, all kept.
  void SetRowCount(uint32_t rows) {
    selection_.Reset(rows);
    last_ = false;
  }

  // Whether the source has no batch after this one. A reader may then stop
  // without pulling again; an unset flag says nothing.
  bool last() const { return last_; }
  void SetLast(bool last = true) { last_ = last; }

  const Selection& selection() const { return selection_; }
  Selection& mutable_selection() { return selection_; }

  // The value of `column` at the `row`th row kept, which must hold one.
  template <typename T>
  PERFETTO_ALWAYS_INLINE T Value(uint32_t column, uint32_t row) const {
    return columns_[column].At<T>(selection_[row]);
  }

  // Whether `column` holds a value at the `row`th row kept.
  PERFETTO_ALWAYS_INLINE bool IsValid(uint32_t column, uint32_t row) const {
    return columns_[column].IsValid(selection_[row]);
  }

  uint32_t column_count() const { return column_count_; }
  const ColumnView& column(uint32_t column) const { return columns_[column]; }
  // The columns, valid until the batch's columns next change.
  const ColumnView* columns() const { return columns_; }

  // The buffer `column` is onto, null if it borrows its storage.
  const ColumnBuffer& buffer(uint32_t column) const {
    PERFETTO_DCHECK(column < buffer_count_);
    return buffers_[column];
  }

  // Points this batch at `other`'s columns and rows. Nothing is copied but
  // the views and selection: the buffers are shared.
  void CopyFrom(const RowBatch& other);

  // Points this batch at `columns` of `other`, in that order, and its rows.
  void Project(const RowBatch& other, base::Span<const uint32_t> columns);

  // Adds `view`, which is onto `buffer`: one filled for this batch, or one
  // another batch is onto, null if that borrows its storage.
  void AddColumn(const ColumnView& view, ColumnBuffer buffer);
  // Adds every column of `other`, whose rows must be laid out as this one's.
  void AddColumns(const RowBatch& other);
  // Adds `view`, onto storage which outlives the run, such as a dataframe's.
  // Storage refilled before then must be in a buffer instead.
  void AddBorrowedColumn(const ColumnView& view) {
    AddColumn(view, ColumnBuffer());
  }
  // Adds a column of `type` where every row is null.
  void AddNullColumn(StorageType type, Context& context) {
    const ColumnBuffer& nulls = context.NullBuffer();
    AddColumn(NullView(type, nulls), nulls);
  }
  // Adds a column where every row is null. It has the kind and type of `like`,
  // or the type `fallback` if `like` is null.
  void AddNullColumnLike(const ColumnShape* like,
                         StorageType fallback,
                         Context& context);
  // Replaces all columns with `views`. `buffers[i]` is the buffer of
  // `views[i]`, or null if it borrows its storage. Nothing is copied, so the
  // caller must keep both alive and unchanged until the batch is next filled.
  // The rows are unchanged.
  void SetColumns(base::Span<const ColumnView> views,
                  base::Span<const ColumnBuffer> buffers) {
    SetColumns(views.data(), static_cast<uint32_t>(views.size()),
               buffers.data(), static_cast<uint32_t>(buffers.size()));
  }
  // Replaces `column` with `view`, which is onto `buffer`.
  void SetColumn(uint32_t column, const ColumnView& view, ColumnBuffer buffer);
  // Replaces `column` with a column of `type` where every row is null.
  void SetNullColumn(uint32_t column, StorageType type, Context& context) {
    const ColumnBuffer& nulls = context.NullBuffer();
    SetColumn(column, NullView(type, nulls), nulls);
  }

  // Removes every column and row.
  void Reset();
  // Empties a batch a run fills (see RunArena).
  void EndRun(uint64_t) { Reset(); }

 private:
  static ColumnView NullView(StorageType type, const ColumnBuffer& nulls) {
    return ColumnView::Reference(type, nulls.chunk().storage.data(),
                                 &nulls.chunk().validity);
  }

  void SetColumns(const ColumnView* views,
                  uint32_t view_count,
                  const ColumnBuffer* buffers,
                  uint32_t buffer_count) {
    PERFETTO_DCHECK(buffer_count == view_count);
    // A source filling the same views batch after batch has nothing to do.
    if (PERFETTO_LIKELY(!owned_ && columns_ == views &&
                        column_count_ == view_count && buffers_ == buffers)) {
      return;
    }
    // Buffers kept from before would only be released later.
    own_buffers_.clear();
    owned_ = false;
    columns_ = views;
    column_count_ = view_count;
    buffers_ = buffers;
    buffer_count_ = buffer_count;
  }

  // Copies lent views, to change them.
  void Own();

  // Points the columns at the batch's own views.
  void Repoint() {
    owned_ = true;
    columns_ = own_columns_.data();
    column_count_ = static_cast<uint32_t>(own_columns_.size());
    buffers_ = own_buffers_.data();
    buffer_count_ = static_cast<uint32_t>(own_buffers_.size());
  }

  // The columns, lent or the batch's own.
  const ColumnView* columns_ = nullptr;
  uint32_t column_count_ = 0;
  // The buffer of each column, or null if the column borrows its storage.
  const ColumnBuffer* buffers_ = nullptr;
  uint32_t buffer_count_ = 0;
  bool owned_ = true;
  bool last_ = false;
  std::vector<ColumnView> own_columns_;
  std::vector<ColumnBuffer> own_buffers_;
  Selection selection_;
};

// Reads a flat column's values at the rows a batch keeps.
template <typename T>
class FlatColumnReader {
 public:
  FlatColumnReader(const RowBatch& batch, uint32_t column)
      : FlatColumnReader(batch.column(column), batch.selection()) {}
  FlatColumnReader(const ColumnView& column, const Selection& selection)
      : data_(static_cast<const T*>(column.data())),
        start_(column.start()),
        validity_(column.validity()),
        indices_(selection.prefix() ? nullptr : selection.indices()) {
    PERFETTO_DCHECK(column.kind().Is<ColumnView::FlatColumn>());
    PERFETTO_DCHECK(column.type().Is<typename TypeTagFor<T>::type>());
  }

  // False if the `row`th row kept holds no value.
  PERFETTO_ALWAYS_INLINE bool Read(uint32_t row, T* out) const {
    uint32_t index = start_ + (indices_ ? indices_[row] : row);
    if (validity_ && !validity_->is_set(index)) {
      return false;
    }
    *out = data_[index];
    return true;
  }

 private:
  const T* data_;
  uint32_t start_;
  const ChunkBits* validity_;
  // The selection's rows, or null when they are its first: read once, not
  // through the selection for every row.
  const uint16_t* indices_;
};

// Combines small batches column by column, copying the rows each keeps into
// one buffer per column. Copying preserves duplicates, nulls and
// floating-point bits. String IDs refer to the process-lifetime pool; string
// payloads are not copied.
class BatchBuffer {
 public:
  uint32_t size() const { return size_; }
  // Copies the rows `in` keeps, into buffers taken from `context`.
  void Append(const RowBatch& in, Context& context);
  // Fills `out` with the rows combined, and empties the buffer.
  void Take(RowBatch& out);
  void Clear() {
    size_ = 0;
    for (auto& column : columns_) {
      column.packed = ColumnBuffer();
      column.nullable = false;
    }
  }
  // Ends a run (see NewForRun()): the buffers go back to the
  // pool.
  void EndRun(uint64_t) { Clear(); }

 private:
  struct Column {
    // The rows combined so far.
    ColumnBuffer packed;
    // The first batch's view, saying what the column holds.
    ColumnView view;
    bool nullable = false;
  };
  uint32_t size_ = 0;
  std::vector<Column> columns_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_ROW_BATCH_H_
