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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_INDEX_SCAN_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_INDEX_SCAN_H_

#include <cstdint>
#include <memory>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/filter_kernels.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/dataframe_windows.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/sorted_scan.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/slab.h"

namespace perfetto::trace_processor::core::exec {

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

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_INDEX_SCAN_H_
