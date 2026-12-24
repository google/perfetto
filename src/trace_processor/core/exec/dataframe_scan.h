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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_DATAFRAME_SCAN_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_DATAFRAME_SCAN_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/type_set.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/filter_kernels.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/range.h"
#include "src/trace_processor/core/util/slab.h"

namespace perfetto::trace_processor::core::exec {

// The prefix popcount of `nulls`, or null if they store a value for every row:
// their own if they keep one, else one built into `built`.
const uint32_t* PrefixPopcountOf(const dataframe::NullStorage& nulls,
                                 Slab<uint32_t>* built);

// The views of the windows a DataframeWindows lends, kept inline by a reader so
// that filling a window reads nothing else. Points into the DataframeWindows.
struct LentWindows {
  // Points `out` at rows [from, from + count), all kept.
  void Fill(uint32_t from, uint32_t count, RowBatch& out);

  ColumnView* views = nullptr;
  const ColumnBuffer* buffers = nullptr;
  const dataframe::Column* const* df_columns = nullptr;
  const uint32_t* const* popcounts = nullptr;
  ChunkBits* null_windows = nullptr;
  uint32_t columns = 0;
};

// Points batches at windows of a dataframe's rows, for the sources which read
// a dataframe.
//
// Every column is lent where it lies, so moving the window costs nothing. A
// column storing values only for its non-null rows is lent as a sparse view
// (see ColumnView::SparseColumn), which an Expand lays out later. A window
// may start at any row.
class DataframeWindows {
 public:
  DataframeWindows();
  ~DataframeWindows();
  DataframeWindows(const DataframeWindows&) = delete;
  DataframeWindows& operator=(const DataframeWindows&) = delete;

  // Prepares windows onto `columns`. Called once, before any window is
  // filled.
  void Init(base::Span<const dataframe::Column* const>);

  // The windows to fill, valid as long as this is.
  LentWindows lent() {
    return {lent_.data(),         buffers_.data(),
            df_columns_.data(),   popcount_ptrs_.data(),
            null_windows_.data(), static_cast<uint32_t>(lent_.size())};
  }

  // Points `out` at a window holding `rows`, keeping only them, if `rows`
  // increase within kMaxBatchRows of the first. Returns false, leaving `out`
  // as it was, otherwise.
  bool LendRows(base::Span<const uint32_t> rows, RowBatch& out);

  // Fills `out` with copies of the values at `rows`, in buffers taken from
  // `context`. A non-null id column is lent `rows` itself if
  // `rows_outlive_run`; otherwise it, and a nullable one, become stored
  // Uint32s. A sparse column becomes a flat one.
  void Gather(base::Span<const uint32_t> rows,
              bool rows_outlive_run,
              Context& context,
              RowBatch& out);

 private:
  // By column, the view of the window last filled. The buffers are all empty,
  // as every view is onto the dataframe's storage.
  FlexVector<ColumnView> lent_;
  std::vector<ColumnBuffer> buffers_;
  FlexVector<const dataframe::Column*> df_columns_;
  FlexVector<const uint32_t*> popcount_ptrs_;
  FlexVector<ChunkBits> null_windows_;
  // By column, the view and buffer of the values last gathered.
  FlexVector<ColumnView> gathered_;
  std::vector<ColumnBuffer> gathered_buffers_;
  // Where each row LendRows() keeps is in its window.
  FlexVector<uint32_t> positions_;
  // By column, its prefix popcount if one was built.
  std::vector<Slab<uint32_t>> popcounts_;
};

// Which way a range of a dataframe's rows is read.
struct Forwards {};
// From the last row to the first.
struct Backwards {};
using ReadDirection = base::TypeSet<Forwards, Backwards>;

// Reads a range of a dataframe's rows a batch at a time, for the sources
// which find the rows they read as a range.
class RangeReader {
 public:
  // Makes the windows' storage in `context`, which outlives this.
  void Init(base::Span<const dataframe::Column* const> columns,
            Context& context);

  // Reads `range` in `direction`.
  void Start(Range range, ReadDirection direction) {
    range_ = range;
    direction_ = direction;
    next_ = direction.Is<Backwards>() ? range.e : range.b;
  }

  // Points `out` at the next batch of the range. False once all are read.
  PERFETTO_ALWAYS_INLINE bool Read(RowBatch& out) {
    if (PERFETTO_UNLIKELY(direction_.Is<Backwards>())) {
      return ReadBackwards(out);
    }
    if (next_ == range_.e) {
      return false;
    }
    uint32_t count = std::min(kMaxBatchRows, range_.e - next_);
    windows_.Fill(next_, count, out);
    next_ += count;
    out.SetLast(next_ == range_.e);
    return true;
  }

 private:
  // The window is filled as forwards, and a selection reverses its rows.
  bool ReadBackwards(RowBatch& out);

  LentWindows windows_;
  Range range_{0, 0};
  uint32_t next_ = 0;
  ReadDirection direction_ = Forwards{};
};

// Reads a list of a dataframe's rows, in list order, a batch at a time. A
// batch of strictly increasing rows is a window with a selection keeping
// them, so nothing is copied; any other batch is copied.
class RowListReader {
 public:
  // `context` provides the buffers the rows are copied into, and the
  // windows' storage. It outlives this.
  void Init(base::Span<const dataframe::Column* const> columns,
            Context& context) {
    windows_ = &context.NewForState<DataframeWindows>();
    windows_->Init(columns);
    context_ = &context;
  }

  // `rows` must outlive the read. Batches may point into them only if
  // `rows_outlive_run`, i.e. they are not in a step's state.
  void Start(base::Span<const uint32_t> rows, bool rows_outlive_run) {
    next_ = rows.b;
    end_ = rows.e;
    rows_outlive_run_ = rows_outlive_run;
  }

  // Copies the next batch of rows into `out`. False once all rows are read.
  bool Read(RowBatch& out) {
    if (next_ == end_) {
      return false;
    }
    auto count =
        static_cast<uint32_t>(std::min<ptrdiff_t>(kMaxBatchRows, end_ - next_));
    base::Span<const uint32_t> rows(next_, next_ + count);
    if (!windows_->LendRows(rows, out)) {
      windows_->Gather(rows, rows_outlive_run_, *context_, out);
    }
    next_ += count;
    out.SetLast(next_ == end_);
    return true;
  }

 private:
  DataframeWindows* windows_ = nullptr;
  Context* context_ = nullptr;
  const uint32_t* next_ = nullptr;
  const uint32_t* end_ = nullptr;
  bool rows_outlive_run_ = false;
};

// Reads a dataframe's rows without going through SQL.
//
// The batches point straight at the dataframe's own storage, so a query which
// reads a table and does nothing else to it copies nothing. Deciding whether a
// query is one of those belongs to whoever builds the plan: a relation which
// filters, joins, groups or computes has work for SQLite to do and goes to
// SqlScan instead.
//
// The exception is a column which does not store one value per row. Such a
// column is expanded a batch at a time into a fixed-size buffer owned by the
// execution, so a relation can be free for most of its columns and pay a
// bounded amount for the rest. Nothing is materialised ahead of being asked
// for, so a query which reads one batch and stops does one batch of work.
//
// The scan reads plain column pointers, which the plan keeps alive (see
// PhysicalPlan). The dataframe must have been finalized before its columns
// were captured.
class DataframeScan final : public Source {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  DataframeScan(FlexVector<const dataframe::Column*> columns,
                uint32_t row_count,
                ReadDirection direction);

  OperatorState* MakeState(Context& context) const override;
  bool GetData(RowBatch& out, OperatorState& state) const override;
  void Rewind(OperatorState& state) const override;

 private:
  friend class PipelineFormatter;

  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}
    RangeReader reader;
  };

  FlexVector<const dataframe::Column*> columns_;
  uint32_t row_count_;
  ReadDirection direction_{Forwards{}};
};

// Searches of a dataframe's sorted columns. Each narrows a contiguous range of
// rows with the search kernels of core/common (see filter_kernels.h).
// Searched columns must be non-null and finalized.
class SortedSearches {
 public:
  struct Search {
    // Binary search of an ascending column; an Id column needs no search.
    struct BinarySearch {};
    // = on a Uint32 column sorted by SetId.
    struct SetIdEq {};
    // = on a column with SmallValueEq storage.
    struct SmallValueEq {};
    using Kind = base::TypeSet<BinarySearch, SetIdEq, SmallValueEq>;
    const dataframe::Column* column = nullptr;
    Kind kind{BinarySearch{}};
    // One of =, <, <=, >, >=. Only = for SetIdEq and SmallValueEq.
    Op op{Eq{}};
    // Index into the run's params.
    uint32_t param = 0;
  };

  // `pool` must outlive the searches.
  SortedSearches(FlexVector<Search> searches, const StringPool* pool);
  ~SortedSearches();

  // The rows of `rows` which every search keeps, for the run's params.
  Range Find(const Context& context, Range rows) const;

  bool empty() const { return searches_.empty(); }

 private:
  // Arguments to filter::SearchSorted, built once.
  struct Sorted {
    filter::SortedColumn column;
    RangeOp op{Eq{}};
    // String = values arrive as interned ids.
    bool string_eq = false;
  };

  Range FindAll(const Context& context, Range rows) const;
  Range FindIdEq(const Context& context, Range rows) const;

  FlexVector<Search> searches_;
  // Parallel to searches_; read by binary searches and SetIdEq.
  FlexVector<Sorted> sorted_;
  const StringPool* pool_;
  // The hottest lookup, id = ?, skips the general search loop.
  bool only_id_eq_ = false;
};

// Reads the rows of a dataframe kept by searches of its sorted columns. The
// searches run once per run, on the first GetData(); the range is then read
// like DataframeScan.
class SortedScan final : public Source {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  using Search = SortedSearches::Search;

  // `columns` and `pool` must outlive the scan.
  SortedScan(FlexVector<const dataframe::Column*> columns,
             uint32_t row_count,
             FlexVector<Search> searches,
             const StringPool* pool,
             ReadDirection direction);

  OperatorState* MakeState(Context& context) const override;
  bool GetData(RowBatch& out, OperatorState& state) const override;
  void Rewind(OperatorState& state) const override;

 private:
  friend class PipelineFormatter;

  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}
    RangeReader reader;
    bool searched = false;
  };

  FlexVector<const dataframe::Column*> columns_;
  uint32_t row_count_;
  SortedSearches searches_;
  ReadDirection direction_{Forwards{}};
};

// Reads the rows of a dataframe which an index finds for equalities on its
// leading columns, the last of which may be an IN, in index order. Each
// equality narrows the index's entries, and searches of sorted columns then cut
// them to the range of rows those keep. Any other condition is left to a Filter
// after the scan. The searches run once per run, on the first GetData(). The
// columns must be finalized.
//
// A batch of rows in increasing order, as equal keys of an index are, is
// lent as a window, its sparse columns lent sparse. The rows of any other
// batch are copied: every column is flat.
class IndexScan final : public Source {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  // = or IN on one of the index's columns, given in index order.
  struct Equality {
    const dataframe::Column* column = nullptr;
    // Index into the run's params.
    uint32_t param = 0;
    // Whether this is an IN, whose param is a list. Only the last may be.
    bool in = false;
  };

  // `columns`, `index`'s rows and `pool` must outlive the scan.
  IndexScan(FlexVector<const dataframe::Column*> columns,
            const dataframe::Index& index,
            FlexVector<Equality> equalities,
            FlexVector<SortedSearches::Search> searches,
            const StringPool* pool);

  OperatorState* MakeState(Context& context) const override;
  bool GetData(RowBatch& out, OperatorState& state) const override;
  void Rewind(OperatorState& state) const override;

 private:
  friend class PipelineFormatter;

  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}
    RowListReader reader;
    // By equality: the column as filter::SearchIndexEqual takes it.
    FlexVector<filter::IndexColumn>& columns =
        NewForState<FlexVector<filter::IndexColumn>>();
    // The entries in the sorted searches' range, when they can't be cut.
    FlexVector<uint32_t>& in_range = NewForRun<FlexVector<uint32_t>>();
    // The rows an IN keeps, in increasing order.
    FlexVector<uint32_t>& in_list = NewForRun<FlexVector<uint32_t>>();
    bool searched = false;
  };

  // `rows_outlive_run` is set false if the rows are in `s` rather than the
  // index.
  base::Span<const uint32_t> Find(State& s, bool* rows_outlive_run) const;

  FlexVector<const dataframe::Column*> columns_;
  const std::vector<uint32_t>* permutation_;
  FlexVector<Equality> equalities_;
  SortedSearches searches_;
  const StringPool* pool_;
  // Whether the equalities cover every column of the index. The entries of one
  // key are in row order, as the index is built by a stable sort.
  bool whole_key_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_DATAFRAME_SCAN_H_
