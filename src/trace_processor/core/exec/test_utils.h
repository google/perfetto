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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_TEST_UTILS_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_TEST_UTILS_H_

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/aggregate_function.h"
#include "src/trace_processor/core/exec/breaker.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/column_view.h"
#include "src/trace_processor/core/exec/context.h"
#include "src/trace_processor/core/exec/expression.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/selection.h"
#include "src/trace_processor/core/exec/sink.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/object_arena.h"

namespace perfetto::trace_processor::core::exec::test {

// `name` of the Int64 `column`, e.g. SUM.
inline AggregateCall IntAggregate(std::string_view name, uint32_t column) {
  const StorageType columns[] = {Int64{}};
  AggregateCall call;
  call.function = FindAggregateOverload(name, columns);
  call.columns[0] = column;
  return call;
}

// PERCENTILE_DISC of the Int64 `column`, bound in `arena`.
inline AggregateCall Percentile(uint32_t column,
                                double fraction,
                                ObjectArena* arena) {
  AggregateCall call = IntAggregate("PERCENTILE_DISC", column);
  call.function = *call.function->Bind(fraction, arena);
  return call;
}

inline AggregateCall CountStar() {
  AggregateCall call;
  call.function = FindAggregateOverload("COUNT", {});
  return call;
}

// Builds expression programs a step at a time; each call returns the step's
// register.
class ExprBuilder {
 public:
  using Op = ExprStep::Op;

  uint32_t Column(uint32_t column) {
    return Add(MakeStep(Op::kColumn, column, 0));
  }
  uint32_t Int(int64_t value) {
    ExprStep step = MakeStep(Op::kConstant, 0, 0);
    step.int_value = value;
    return Add(step);
  }
  uint32_t Double(double value) {
    ExprStep step = MakeStep(Op::kConstant, 0, 0);
    step.type = core::Double{};
    step.double_value = value;
    return Add(step);
  }
  uint32_t Null() { return Add(MakeStep(Op::kNull, 0, 0)); }
  uint32_t ToDouble(uint32_t a) {
    ExprStep step = MakeStep(Op::kToDouble, a, 0);
    step.type = core::Double{};
    return Add(step);
  }
  uint32_t Binary(Op op, uint32_t a, uint32_t b, StorageType type) {
    ExprStep step = MakeStep(op, a, b);
    step.type = type;
    return Add(step);
  }
  uint32_t Case(uint32_t first_when, uint32_t whens, uint32_t otherwise) {
    ExprStep step = MakeStep(Op::kCase, first_when, whens);
    step.c = otherwise;
    return Add(step);
  }
  uint32_t Call(const ScalarFunction* function,
                std::initializer_list<uint32_t> arguments) {
    auto first = static_cast<uint32_t>(program_.steps.size());
    uint32_t count = 0;
    for (uint32_t argument : arguments) {
      ExprStep step = MakeStep(Op::kArgument, argument, 0);
      step.type = function->argument(count++);
      Add(step);
    }
    ExprStep step = MakeStep(Op::kCall, first, count);
    step.type = function->output();
    step.function = function;
    return Add(step);
  }
  ExprProgram Take() { return std::move(program_); }

 private:
  uint32_t Add(const ExprStep& step) {
    program_.steps.push_back(step);
    return static_cast<uint32_t>(program_.steps.size() - 1);
  }
  ExprProgram program_;
};

// Adds to `out` a copy of `values`, present where `validity` says if not
// null, in a buffer from `context`: how a source refilling its storage each
// call publishes it.
template <typename T>
void AddCopy(Context& context,
             base::Span<const T> values,
             const BitVector* validity,
             RowBatch* out) {
  ColumnBuffer buffer = context.TakeBuffer(sizeof(T));
  ColumnView view = buffer.chunk().Fill(values.data(), validity,
                                        static_cast<uint32_t>(values.size()));
  out->AddColumn(view, std::move(buffer));
}

// Moves every column's window `first` rows on, and gives the batch `count`
// rows, all kept.
inline void Window(RowBatch* batch, uint32_t first, uint32_t count) {
  for (uint32_t c = 0; c < batch->column_count(); ++c) {
    ColumnView column = batch->column(c);
    column.set_start(column.start() + first);
    batch->SetColumn(c, column, batch->buffer(c));
  }
  batch->SetRowCount(count);
}

template <typename T>
std::vector<T> ReadColumn(const RowBatch& batch, uint32_t column) {
  std::vector<T> values;
  values.reserve(batch.size());
  for (uint32_t row = 0; row < batch.size(); ++row) {
    values.push_back(batch.Value<T>(column, row));
  }
  return values;
}

template <typename T>
std::vector<std::optional<T>> ReadNullableColumn(const RowBatch& batch,
                                                 uint32_t column) {
  std::vector<std::optional<T>> values;
  values.reserve(batch.size());
  for (uint32_t row = 0; row < batch.size(); ++row) {
    if (!batch.IsValid(column, row)) {
      values.emplace_back(std::nullopt);
    } else {
      values.emplace_back(batch.Value<T>(column, row));
    }
  }
  return values;
}

// A source shaped like a dataframe scan: an id column so every batch carries
// its row indices, plus the values themselves.
class ArraySource final : public Source {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  explicit ArraySource(std::vector<int64_t> values)
      : values_(std::move(values)) {}

  OperatorState* MakeState(Context& context) const override {
    return context.NewState<State>();
  }
  void Rewind(OperatorState& state) const override {
    state.Cast<State>().emitted = 0;
  }

  bool GetData(RowBatch& out, OperatorState& state) const override {
    State& s = state.Cast<State>();
    auto rows = static_cast<uint32_t>(values_.size());
    if (s.emitted == rows) {
      return false;
    }
    uint32_t count = std::min(kMaxBatchRows, rows - s.emitted);
    out.Reset();
    out.AddBorrowedColumn(ColumnView::Sequence(nullptr, s.emitted));
    out.AddBorrowedColumn(ColumnView::Reference(
        StorageType{Int64{}}, values_.data(), nullptr, s.emitted));
    out.SetRowCount(count);
    s.emitted += count;
    return true;
  }

 private:
  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}
    uint32_t emitted = 0;
  };

  std::vector<int64_t> values_;
};

// Runs `transform` on a copy of `in` made in `out`, as a pipeline hands each
// batch over afresh; false if it failed.
inline bool ProcessCopy(const Transform& transform,
                        const RowBatch& in,
                        RowBatch& out,
                        OperatorState& state) {
  out.CopyFrom(in);
  return transform.Process(out, state);
}

// Ends the run of every state made with `context`, and clears its failure, as
// restarting the plan does.
// A bit vector of `bits`, for the masks steps are given.
inline BitVector Bits(std::initializer_list<bool> bits) {
  BitVector out;
  for (bool bit : bits) {
    out.push_back(bit);
  }
  return out;
}

inline void NewRun(Context& context) {
  context.EndRun();
  context.StartRun();
}

inline std::vector<int64_t> Sequence(uint32_t count) {
  std::vector<int64_t> values(count);
  for (uint32_t i = 0; i < count; ++i) {
    values[i] = i;
  }
  return values;
}

// Emits one batch, then fails.
class FailingSource final : public Source {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  OperatorState* MakeState(Context& context) const override {
    return context.NewState<State>();
  }
  void Rewind(OperatorState& state) const override {
    state.Cast<State>().emitted = false;
  }
  bool GetData(RowBatch& out, OperatorState& state) const override {
    State& s = state.Cast<State>();
    if (s.emitted) {
      s.Fail(base::ErrStatus("input broke"));
      return false;
    }
    out.Reset();
    out.AddBorrowedColumn(ColumnView::Sequence(nullptr, 0));
    out.AddBorrowedColumn(ColumnView::Reference(StorageType{Int64{}}, values_));
    out.SetRowCount(2);
    s.emitted = true;
    return true;
  }

 private:
  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}
    bool emitted = false;
  };
  int64_t values_[2] = {1, 2};
};

// Adds a pipeline streaming `input`, which must outlive `pipelines`, as a
// plan adds a side pipeline, and returns its id. The pipeline is made in
// `arena`.
inline uint32_t AddStream(ObjectArena& arena,
                          Pipelines& pipelines,
                          const Source& input) {
  return pipelines.Add(arena.New<Pipeline>(input, FlexVector<Pipeline::Step>()),
                       nullptr);
}

// Serves copies of `batches`, which must outlive it, in order.
class BatchesSource final : public Source {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  explicit BatchesSource(std::vector<const RowBatch*> batches)
      : batches_(std::move(batches)) {}

  OperatorState* MakeState(Context& context) const override {
    return context.NewState<State>();
  }
  void Rewind(OperatorState& state) const override {
    state.Cast<State>().next = 0;
  }
  bool GetData(RowBatch& out, OperatorState& state) const override {
    State& s = state.Cast<State>();
    if (s.next == batches_.size()) {
      return false;
    }
    out.CopyFrom(*batches_[s.next++]);
    return true;
  }

 private:
  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}
    size_t next = 0;
  };
  std::vector<const RowBatch*> batches_;
};

// `breaker` run after `before` over `input`, and before `after`, as a plan
// runs it: the pipeline of `before` ends in it, and the pipeline of `after`
// starts with the source serving what it built.
class AfterBreaker {
 public:
  // `breaker` and the steps must outlive it.
  AfterBreaker(const Source& input,
               FlexVector<Pipeline::Step> before,
               const Breaker* breaker,
               FlexVector<Pipeline::Step> after = {}) {
    uint32_t id =
        pipelines_.Add(arena_.New<Pipeline>(input, std::move(before)), breaker);
    const Served* served = arena_.New<Served>(id, *breaker);
    pipeline_ = arena_.New<Pipeline>(*served, std::move(after));
    context_.SetPipelines(&pipelines_);
  }
  // As above, keeping `breaker` alive as long as this.
  template <typename B>
  AfterBreaker(const Source& input,
               FlexVector<Pipeline::Step> before,
               std::unique_ptr<B> breaker,
               FlexVector<Pipeline::Step> after = {})
      : AfterBreaker(input,
                     std::move(before),
                     breaker.get(),
                     std::move(after)) {
    owned_ = std::move(breaker);
  }

  const Pipeline& pipeline() const { return *pipeline_; }
  const Pipelines& pipelines() const { return pipelines_; }
  Context& context() { return context_; }

  // Every batch it outputs, read by `read`, and how the run ended.
  template <typename Read>
  base::Status Drain(Read read) {
    OperatorState* state = pipeline_->MakeState(context_);
    Restart(*pipeline_, *state);
    RowBatch batch;
    while (pipeline_->GetData(batch, *state)) {
      read(batch);
    }
    return context_.error();
  }

 private:
  std::shared_ptr<const void> owned_;
  ObjectArena arena_;
  Pipelines pipelines_;
  const Pipeline* pipeline_ = nullptr;
  Context context_;
};

// Runs `breaker` over copies of `batches`, which must outlive it, each time
// Run() is called, as a plan runs it. For benchmarks.
class BreakerRun {
 public:
  // `breaker` must outlive it.
  BreakerRun(base::Span<const RowBatch> batches, const Breaker* breaker)
      : source_(Pointers(batches)),
        run_(source_, {}, breaker),
        state_(run_.pipeline().MakeState(run_.context())) {}
  // As above, keeping `breaker` alive as long as this.
  template <typename B>
  BreakerRun(base::Span<const RowBatch> batches, std::unique_ptr<B> breaker)
      : BreakerRun(batches, static_cast<const Breaker*>(breaker.get())) {
    owned_ = std::move(breaker);
  }

  // How many rows it output.
  uint64_t Run() {
    const Pipeline& pipeline = run_.pipeline();
    Restart(pipeline, *state_);
    uint64_t rows = 0;
    while (pipeline.GetData(out_, *state_)) {
      rows += out_.size();
    }
    return rows;
  }

 private:
  static std::vector<const RowBatch*> Pointers(
      base::Span<const RowBatch> batches) {
    std::vector<const RowBatch*> out;
    for (const RowBatch& batch : batches) {
      out.push_back(&batch);
    }
    return out;
  }

  std::shared_ptr<const void> owned_;
  BatchesSource source_;
  AfterBreaker run_;
  OperatorState* state_;
  RowBatch out_;
};

}  // namespace perfetto::trace_processor::core::exec::test

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_TEST_UTILS_H_
