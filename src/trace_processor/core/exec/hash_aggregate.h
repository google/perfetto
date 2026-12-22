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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_HASH_AGGREGATE_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_HASH_AGGREGATE_H_

#include <algorithm>
#include <cstdint>
#include <memory>

#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/exec/breaker.h"
#include "src/trace_processor/core/exec/group_table.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {

struct HashAggregateSpec {
  // With no key columns, all rows are in one group, and that group is output
  // as a row even if there are no input rows.
  FlexVector<uint32_t> key_columns;
  FlexVector<AggregateCall> aggregates;
};

// Groups rows by their keys and outputs one row per group. Each output row has
// the keys, then one column per aggregate. Groups are output in the order
// they were first seen.
//
// Input rows are not stored. Each row is added to its group's aggregate
// state, which is stored next to the group's keys. Memory use grows with the
// number of groups, not the number of rows.
class HashAggregate final : public Breaker {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns* out) const override {
    out->keeps = StepColumns::Keeps::kNone;
    out->reads = FlexVector<uint32_t>::CopyOf(spec_.key_columns);
    DescribeAggregateReads(spec_.aggregates, out);
    out->added = static_cast<uint32_t>(spec_.key_columns.size() +
                                       spec_.aggregates.size());
  }

  explicit HashAggregate(HashAggregateSpec);

 private:
  friend class PipelineFormatter;

  struct State : Breaker::State {
    explicit State(Context& context) : Breaker::State(context) {}

    // With no keys, the aggregate state of the single group: zero again once
    // a run ends.
    struct Total : FlexVector<int64_t> {
      void EndRun(uint64_t) { std::fill(begin(), end(), 0); }
    };

    // The groups, and each one's aggregate states.
    GroupTable& groups = NewForRun<GroupTable>();
    Total& total = NewForRun<Total>();
    // The type of each key column, taken from the first batch. The plan's, so
    // the same in every run. The key values are stored in the group table.
    FlexVector<StorageType>& key_types = NewForState<FlexVector<StorageType>>();
    // For each aggregate, which groups have seen a non-null value.
    FlexVector<SeenBytes*>& seen = NewForState<FlexVector<SeenBytes*>>();
    // Whether any input row was read.
    bool& consumed = NewValue<bool>(false);

    // The groups served.
    uint32_t& emitted = NewValue<uint32_t>();

    // Scratch for one call: each input row's group, the aggregates' inputs,
    // and the groups served.
    FlexVector<uint32_t>& row_groups = NewScratch<FlexVector<uint32_t>>();
    AggregateInputLoader& input = NewScratch<AggregateInputLoader>();
    AggregateInputLoader& arg_input = NewScratch<AggregateInputLoader>();
    FlexVector<uint32_t>& served_rows = NewScratch<FlexVector<uint32_t>>();
  };

  Breaker::State* CreateState(Context& context) const override;
  bool Consume(const RowBatch& in, Breaker::State& state) const override;
  bool Finalize(Breaker::State& state) const override;
  bool Serve(RowBatch& out, Breaker::State& state) const override;
  // Returns `base` such that group g's state for aggregate a is at
  // `base + offsets_[a] + g * stride`.
  int64_t* StateBase(State&, uint64_t* stride) const;
  uint32_t GroupCount(const State&) const;

  HashAggregateSpec spec_;
  FlexVector<const AggregateFunction*> functions_;
  // The offset of each aggregate's state within a group's payload.
  FlexVector<uint32_t> offsets_;
  uint32_t state_words_ = 0;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_HASH_AGGREGATE_H_
