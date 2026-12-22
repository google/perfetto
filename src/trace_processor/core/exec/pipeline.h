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
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/exec/batch_buffer.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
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

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_PIPELINE_H_
