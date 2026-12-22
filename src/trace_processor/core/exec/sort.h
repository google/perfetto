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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_SORT_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_SORT_H_

#include <cstdint>
#include <utility>

#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/exec/breaker.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/sorted_rows.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {

struct SortSpec {
  using Key = SortKey;
  FlexVector<Key> keys;
  // Holds the strings of the string keys, which there can be only if it is
  // given. Must outlive the sort.
  const StringPool* pool = nullptr;
  // The stage its errors name.
  const char* stage = "";
};

// Stably sorts rows by their keys. Nulls sort as in SQLite: first ascending,
// last descending. Strings sort by their contents.
class Sort final : public Breaker {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    for (const SortKey& key : spec_.keys) {
      out->reads.push_back(key.column);
      if (in_place_) {
        out->reads_sparse.push_back(key.column);
      }
    }
    // Rows served in place are read where they are held, sparse or not.
    out->keeps_sparse = in_place_;
  }
  void SetUnreadColumns(BitVector unread) override {
    unread_ = std::move(unread);
  }

  explicit Sort(SortSpec);

  // Serves the rows in place, rather than copied into batches, unless they
  // were packed (see RowStore::Place). Only for a plan's last step, read by
  // a reader which reads rows in place (see Source::InPlace).
  void ServeInPlace() { in_place_ = true; }
  const RowsInPlace* InPlace(const OperatorState& state) const override;

 private:
  friend class PipelineFormatter;

  struct State : Breaker::State {
    explicit State(Context& context) : Breaker::State(context) {}

    SortedRows& rows = NewForRun<SortedRows>();
    uint32_t& emitted = NewValue<uint32_t>();
  };

  Breaker::State* CreateState(Context& context) const override;
  bool Consume(const RowBatch& in, Breaker::State& state) const override;
  bool Finalize(Breaker::State& state) const override;
  bool Serve(RowBatch& out, Breaker::State& state) const override;

  SortSpec spec_;
  // Input columns no later step reads (see Operator::SetUnreadColumns).
  BitVector unread_;
  bool in_place_ = false;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_SORT_H_
