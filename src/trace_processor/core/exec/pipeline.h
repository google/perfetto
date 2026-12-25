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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_PIPELINE_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_PIPELINE_H_

#include <cstdint>
#include <memory>
#include <variant>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/core/exec/filter.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/row_store.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {

// Pulls batches from a source through a chain of steps. The chain is split
// into segments at each Operator. A segment's Transforms modify the batches
// entering it in place. Only operators keep input between calls.
//
// Finish runs only after the source is exhausted without error. An error
// discards pending output. Rewind restarts execution. Batches already
// returned stay valid after Rewind. The source and operators must outlive
// their execution states.
class Pipeline final : public Source {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  // A step, owned by whoever owns the plan, which must outlive the pipeline.
  using Step = std::variant<const Transform*, const Operator*>;

  Pipeline(const Source&, FlexVector<Step>);
  Pipeline(Source&&, FlexVector<Step>) = delete;

  OperatorState* MakeState(Context& context) const override;
  // As Source::Next(): a pipeline outputs batches it holds, so needs no
  // scratch.
  RowBatch* Next(OperatorState& state) const;
  RowBatch* Next(RowBatch&, OperatorState& state) const { return Next(state); }
  bool GetData(RowBatch& out, OperatorState& state) const override;
  void Rewind(OperatorState& state) const override;
  // The last step's rows in place, if it is an operator serving them so.
  const RowsInPlace* InPlace(const OperatorState& state) const override;
  bool HasInPlace() const override;

  // The pipeline's input.
  const Source& input() const { return source_; }

  // The operators and transforms, in the order they run.
  base::Span<const Step> steps() const { return steps_; }

 private:
  RowBatch* NextOwnBatch(OperatorState& state) const override;

  friend class PipelineFormatter;

  struct Segment {
    // The step starting the segment, or -1 for the source.
    int32_t start = -1;
    const Operator* start_op = nullptr;
    // Its transforms: the steps [first, end).
    uint32_t first = 0;
    uint32_t end = 0;
  };

  // Aligned so that the fields Next() reads on its fast path share a line.
  struct alignas(64) State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}

    // What a run has run into, and what the plan is, in one byte.
    enum Flag : uint8_t {
      kStopped = 1,
      // A step failed (see Context::Fail()).
      kFailed = 2,
      kSourceDone = 4,
      // The rest are the plan's, set again when a run starts.
      // Operators follow the source.
      kSegmented = 8,
    };
    // Reasons for Next() to take its slow path.
    static constexpr uint8_t kNextSlow = kStopped | kFailed;
    // Reasons to take the source's segment off its fast path.
    static constexpr uint8_t kAttention = kStopped | kFailed | kSourceDone;

    struct Link {
      const Transform* op;
      OperatorState* state;
    };

    // What Next() reads on its fast path, together in one cache line.
    uint8_t flags = 0;
    uint32_t output_link_count = 0;
    const Source* source = nullptr;
    OperatorState* source_state = nullptr;
    // The batch returned to the caller.
    RowBatch* output = nullptr;
    // The last segment's transforms, whichever segment that is.
    const Link* output_links = nullptr;

    base::Span<const Link> source_links;

    // The steps' states, by step: made once and kept for every run.
    base::Span<OperatorState* const> operators;

    // The segments starting with an operator, by segment.
    struct Start {
      FlexVector<Link> links;
      RowBatch input;
      // Kept across continuations.
      RowBatch* current = nullptr;
      RowBatch out;
      bool continuation = false;
      bool input_done = false;
      bool finished = false;
      // The run this was last used in; reset on first use in a new one.
      uint64_t run = 0;
    };
    // In the state's arena, as are the lists the spans above point into.
    base::Span<Start> starts;
    uint64_t run = 0;
  };

  // Makes every step's state, and points the links at them.
  void MakeStepStates(State&) const;

  // Pulling batches.
  RowBatch* NextSlow(State&) const;
  // The next non-empty batch of `segment`, after its transforms.
  RowBatch* SegmentNext(uint32_t segment, RowBatch& scratch, State&) const;
  RowBatch* PullSlow(uint32_t segment, RowBatch& scratch, State&) const;
  // The next batch of the operator starting `segment`.
  RowBatch* StartNext(uint32_t segment, State&) const;

  // Stopping and failing.
  bool CanContinue(State&) const;
  void Stop(State&) const;
  // The source has no batches left, or failed.
  void SourceDone(State&) const;
  // A step failed, having said why with Context::Fail().
  static void StepFailed(State&);

  // The plan.
  const Source& source_;
  FlexVector<Step> steps_;
  FlexVector<Segment> segments_;
  uint32_t last_segment_ = 0;

  // How it runs: the options, and the State::Flags every run starts with.
  uint8_t plan_flags_ = 0;
};

class Breaker;

// Consumes every batch of the pipeline it ends, building what the step
// reading it gets once it is finalized, such as the rows a sort holds or a
// join's hash table of its build side.
class Sink {
 public:
  Sink(const Sink&) = delete;
  Sink& operator=(const Sink&) = delete;

  virtual OperatorState* MakeSinkState(Context& context) const = 0;
  virtual base::Status ConsumeBatch(const RowBatch& in,
                                    OperatorState& state) const = 0;

  // Called once, after the last batch.
  virtual base::Status FinalizeSink(OperatorState& state) const;

  // Identifies the concrete class. Each class has a `static constexpr char
  // kType` and returns its address.
  virtual const void* type() const = 0;

  // Whether this is a T. If so, it can be static_cast to T.
  template <typename T>
  bool Is() const {
    return type() == &T::kType;
  }

 protected:
  Sink() = default;
  ~Sink() = default;
};

// A plan's pipelines besides the one whose output is the plan's. Each ends in
// a sink, built in full before the step reading it reads it, or is streamed
// into the step reading it. A step reads one only through the run's Context
// (see PipelineUse).
class Pipelines {
 public:
  // `sink` is null for a pipeline streamed. Both are owned by whoever owns
  // the plan.
  struct Entry {
    const Pipeline* pipeline;
    const Sink* sink;
  };

  Pipelines();
  ~Pipelines();
  Pipelines(const Pipelines&) = delete;
  Pipelines& operator=(const Pipelines&) = delete;

  // Adds `pipeline`, ending in `sink` or streamed if null, and returns its id.
  uint32_t Add(const Pipeline* pipeline, const Sink* sink);

  const Entry& operator[](uint32_t id) const { return entries_[id]; }
  uint32_t size() const { return static_cast<uint32_t>(entries_.size()); }

 private:
  FlexVector<Entry> entries_;
};

// A step's use of one of the plan's Pipelines, through the run's Context:
// what its sink built, or its batches as they stream in. The run of what it
// uses ends with the run of the step's own pipeline.
class PipelineUse final {
 public:
  PipelineUse(OperatorState& owner, uint32_t id);
  PipelineUse(const PipelineUse&) = delete;
  PipelineUse& operator=(const PipelineUse&) = delete;

  // What the pipeline's sink built, built first if it is not yet.
  base::StatusOr<OperatorState*> Built();

  // What the pipeline's sink built, or null if it is not built.
  OperatorState* IfBuilt() const;

  // The pipeline's next batch, or null at its end or on failure (see
  // Context::failed()).
  RowBatch* Next();

  // Ends the run of the pipeline used now, rather than with the step's.
  void End();

 private:
  Context* context_;
  uint32_t id_;
};

// The source of the pipeline after a breaker, which serves what the breaker
// built as the sink of the pipeline before.
class Served final : public Source {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  // `breaker` ends pipeline `id`, and must outlive this.
  Served(uint32_t id, const Breaker& breaker);

  OperatorState* MakeState(Context& context) const override;
  bool GetData(RowBatch& out, OperatorState& state) const override;
  void Rewind(OperatorState& state) const override;
  const RowsInPlace* InPlace(const OperatorState& state) const override;
  bool HasInPlace() const override { return true; }

  uint32_t id() const { return id_; }
  const Breaker& breaker() const { return breaker_; }

 private:
  struct State;

  uint32_t id_;
  const Breaker& breaker_;
};

// Holds back every row of its input, then outputs rows made from them, such
// as a sort or an aggregation: the sink of the pipeline it consumes, and
// served by the source of the next (see Served).
class Breaker : public Sink {
 public:
  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}
  };

  // Which of its input's columns it reads and keeps (see StepColumns).
  virtual void DescribeColumns(StepColumns* out) const = 0;

  // Same as Operator::SetUnreadColumns().
  virtual void SetUnreadColumns(BitVector) {}

  // Fills `out` from what was consumed, or returns false when nothing is
  // left or on failure (see Context::failed()).
  virtual bool Serve(RowBatch& out, State& state) const = 0;

  // As Source::InPlace(), for the batches Serve() outputs.
  virtual const RowsInPlace* InPlace(const OperatorState&) const {
    return nullptr;
  }

  // Sink.
  OperatorState* MakeSinkState(Context& context) const final;
  base::Status ConsumeBatch(const RowBatch& in,
                            OperatorState& state) const final;
  base::Status FinalizeSink(OperatorState& state) const final;

 protected:
  Breaker() = default;
  ~Breaker() = default;

 private:
  // Creates the state for the buffered data.
  virtual State* CreateState(Context& context) const = 0;

  // Each batch of the input goes into Consume(), then Finalize() runs once.
  // Both return false on failure, having said why with Context::Fail().
  virtual bool Consume(const RowBatch& in, State& state) const = 0;
  virtual bool Finalize(State& state) const = 0;
};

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
  RowCursor(const Source& source,
            const Pipelines& pipelines,
            MemoryBudget* memory_budget);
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

// Copies the rows of small batches into larger ones. Used before operators
// that work best on full batches. A batch with more than kSmallBatchRows rows
// passes through unchanged. Row order is kept.
class CombineBatches final : public Operator {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }
  void DescribeColumns(StepColumns*) const override {}

  // Batches with at most this many rows are combined.
  static constexpr uint32_t kSmallBatchRows = 64;
  // A combined batch is output once it has this many rows.
  static constexpr uint32_t kTargetBatchRows = kMaxBatchRows;

  CombineBatches();

  OperatorState* MakeState(Context& context) const override;
  OpResult Execute(const RowBatch& in,
                   RowBatch& out,
                   OperatorState& state) const override;
  OpResult Finish(RowBatch& out, OperatorState& state) const override;

 private:
  struct State : OperatorState {
    explicit State(Context& context) : OperatorState(context) {}

    // The buffered rows.
    BatchBuffer& buffered = NewForRun<BatchBuffer>();
  };
};

// Produces no batches: the source of a plan known to return no rows, such as
// one filtering a column by a condition which can hold for none of them.
// Operators after it still finish, so a plan which outputs a row for no input
// still does.
class EmptySource final : public Source {
 public:
  static constexpr char kType = 0;
  const void* type() const override { return &kType; }

  EmptySource();

  OperatorState* MakeState(Context& context) const override;
  bool GetData(RowBatch& out, OperatorState&) const override;
  void Rewind(OperatorState&) const override;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_PIPELINE_H_
