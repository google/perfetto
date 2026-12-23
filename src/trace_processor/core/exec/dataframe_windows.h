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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_DATAFRAME_WINDOWS_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_DATAFRAME_WINDOWS_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/selection.h"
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
  PERFETTO_ALWAYS_INLINE void Fill(uint32_t from,
                                   uint32_t count,
                                   RowBatch& out) {
    // Only the windows move: the views stay as they were lent.
    for (ColumnView* view = views; view != views + columns; ++view) {
      view->set_start(from);
    }
    out.SetColumns({views, views + columns}, {buffers, buffers + columns});
    out.SetRowCount(count);
  }

  ColumnView* views = nullptr;
  const ColumnBuffer* buffers = nullptr;
  uint32_t columns = 0;
};

// Points batches at windows of a dataframe's rows, for the sources which read
// a dataframe.
//
// Every column is lent where it lies, so moving the window costs nothing. A
// column storing values only for its non-null rows is lent as a sparse view
// (see ColumnView::Kind::kSparse), which an Expand lays out later. A window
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
    return {lent_.data(), buffers_.data(), static_cast<uint32_t>(lent_.size())};
  }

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
  // By column, the view and buffer of the values last gathered.
  FlexVector<ColumnView> gathered_;
  std::vector<ColumnBuffer> gathered_buffers_;
  // By column, its prefix popcount if one was built.
  std::vector<Slab<uint32_t>> popcounts_;
};

// Which way a range of a dataframe's rows is read.
enum class ReadDirection : uint8_t {
  kForwards,
  // From the last row to the first.
  kBackwards,
};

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
    next_ = direction == ReadDirection::kBackwards ? range.e : range.b;
  }

  // Points `out` at the next batch of the range. False once all are read.
  PERFETTO_ALWAYS_INLINE bool Read(RowBatch& out) {
    if (PERFETTO_UNLIKELY(direction_ == ReadDirection::kBackwards)) {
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
  ReadDirection direction_ = ReadDirection::kForwards;
};

// Reads a list of a dataframe's rows, in list order, a batch at a time. Each
// batch is a window over a strictly increasing run of the rows, with a
// selection keeping them, so nothing is copied.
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
    windows_->Gather(base::Span<const uint32_t>(next_, next_ + count),
                     rows_outlive_run_, *context_, out);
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

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_DATAFRAME_WINDOWS_H_
