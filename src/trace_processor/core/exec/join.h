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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_JOIN_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_JOIN_H_

#include <cstdint>
#include <optional>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/type_set.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {

// What the planner guarantees about a join build side's key column.
enum class JoinKeyOrder {
  kGeneral,
  kSequence,
  kSetId,
};

// A join's build side: keys counting up by one are found by subtraction,
// SetIdSorted keys by direct range lookup, and others by hash.
class JoinBuild final : public Sink {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  // `keys` are the columns holding the join keys. `unread[c]` is true for
  // each column the join doesn't output; those columns aren't stored.
  JoinBuild(FlexVector<uint32_t> keys,
            BitVector unread,
            JoinKeyOrder key_order);

  OperatorState* MakeSinkState(Context& context) const override;
  base::Status ConsumeBatch(const RowBatch& in,
                            OperatorState& state) const override;
  bool KeepsSparse() const override {
    return key_order_ != JoinKeyOrder::kGeneral;
  }

  // The rows built and how to find them by key, which Join reads.
  struct Built;

 private:
  bool Continues(const RowBatch& in, Built& b) const;
  base::Status Hash(const RowBatch& in,
                    base::Span<const uint32_t> keys,
                    Built& b,
                    uint32_t first) const;
  base::Status HashSequence(Built& b) const;

  FlexVector<uint32_t> keys_;
  BitVector unread_;
  JoinKeyOrder key_order_;
};

struct JoinSpec {
  struct Inner {};
  struct Left {};
  using Kind = base::TypeSet<Inner, Left>;

  // A build-side column to output. If the build side has no rows there is no
  // column to copy the type from, so its nulls get the type `fallback`.
  struct Output {
    uint32_t column = 0;
    StorageType fallback{Int64{}};
  };

  Kind kind{Inner{}};
  // The input columns holding the join keys, in the order of the build's.
  FlexVector<uint32_t> probe_keys;
  // Which of the plan's pipelines ends in the JoinBuild.
  uint32_t build = 0;
  FlexVector<Output> outputs;
};

// Joins each input row to every build row with the same non-null keys, a build
// row per input row a round, so no output is bigger than its input.
class Join final : public Operator {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  explicit Join(JoinSpec spec);

  void DescribeColumns(StepColumns* out) const override;
  OperatorState* MakeState(Context& context) const override;
  OpResult Execute(const RowBatch& in,
                   RowBatch& out,
                   OperatorState& state) const override;

 private:
  friend class PipelineFormatter;
  struct State;

  bool Start(const RowBatch& in, JoinBuild::Built& b, State& s) const;
  // Narrows `out` to the rows paired this round. Returns nullopt if none, else
  // whether another round follows.
  std::optional<bool> NextRound(const JoinBuild::Built& b,
                                State& s,
                                RowBatch& out) const;
  void Pair(JoinBuild::Built& b, State& s, RowBatch& out) const;
  void FinishInput(const JoinBuild::Built& b,
                   State& s,
                   const RowBatch& in,
                   RowBatch& out) const;
  OpResult ExecuteSetId(const RowBatch& in,
                        JoinBuild::Built& b,
                        State& s,
                        RowBatch& out) const;

  JoinSpec spec_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_JOIN_H_
