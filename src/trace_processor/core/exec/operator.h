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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_OPERATOR_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_OPERATOR_H_

#include <cstdint>
#include <cstring>
#include <utility>

#include "perfetto/base/status.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/run_memory.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/object_arena.h"

namespace perfetto::trace_processor::core::exec {

class Context;
struct RowsInPlace;

// How a step uses the columns of the batches it is given: what every
// Transform and Operator describes in DescribeColumns(), so the planner can
// tell which columns are read after each step.
struct StepColumns {
  // What a step's output keeps of its input's columns.
  enum class Keeps : uint8_t {
    // Every column, where it was, followed by `added` new ones.
    kAll,
    // None: the output is `added` new columns.
    kNone,
  };

  Keeps keeps = Keeps::kAll;
  // The columns the step adds.
  uint32_t added = 0;
  // Every column of its input the step reads.
  FlexVector<uint32_t> reads;
  // Columns it reads back from rows it holds, so must hold even if unread.
  FlexVector<uint32_t> held_reads;
  // The columns of `reads` the step reads as a scan lends them, sparse (see
  // ColumnView::Kind::kSparse), so that they need no Expand before it.
  FlexVector<uint32_t> reads_sparse;
  // Whether an operator holds the columns a scan lends sparse as they are, so
  // that only those it reads otherwise need an Expand before it.
  bool keeps_sparse = false;
};

// Empties a batch a run fills (see RunArena).
inline void Empty(RowBatch* batch, uint64_t) {
  batch->Reset();
}

// Lets go of a buffer a run took.
inline void Empty(ColumnBuffer* buffer, uint64_t) {
  *buffer = ColumnBuffer();
}

// The mutable state of one step (Source, Transform or Operator) for one run
// of a plan. Every step keeps to these rules, so that what a step holds, and
// for how long, is decided in one place:
//
//  1. A plan is const once lowering ends: Sources, Transforms and Operators
//     hold no values, and nothing the planner sets changes during a run.
//  2. Whatever a step needs only during one call is not kept past it.
//  3. A state is plain data, which Context::NewState() checks: anything
//     with storage of its own lives in an arena and the state points at it.
//     Whatever a step keeps across calls is one of:
//     - inline in the state: set when it is made and never changed, reset by
//       a Source in Rewind(), or valid across runs;
//     - a plain value a run changes (NewValue()), put back when it ends;
//     - a container a run fills (NewForRun()), emptied when it ends, keeping
//       only small memory;
//     - a container used within one call (NewScratch()), emptied when the
//       run ends but keeping its memory;
//     - anything else the state keeps for as long as it lives
//       (NewForState()), which runs leave alone.
//     Runs end a pipeline at a time: when it is restarted (see Restart()), or
//     when the run reading it ends. A step never clears its own state.
//  4. A batch a step outputs never points into its state: its columns are in
//     buffers from the run's Context, or borrow storage which outlives the
//     run (see RowBatch). So a state's run can end while batches it output
//     are still being read.
//  5. Batches are not changed once output. A step changing one works on its
//     own RowBatch, onto the same buffers.
//  6. Rows read after the step which produced them has finished are held by
//     the run, never in a step's state.
//
// A step which fails says why with Context::Fail() and returns failure.
//
// A plan can be run more than once or concurrently, but it and its borrowed
// dependencies must outlive each run.
class OperatorState {
 public:
  // Made by Context::NewState(), with its run members in the run memory of
  // the pipeline being made.
  explicit OperatorState(Context& context);

  OperatorState(const OperatorState&) = delete;
  OperatorState& operator=(const OperatorState&) = delete;

  // Only ever called on a state this plan node created.
  template <typename T>
  T& Cast() {
    return static_cast<T&>(*this);
  }
  template <typename T>
  const T& Cast() const {
    return static_cast<const T&>(*this);
  }

  Context& context() const { return *context_; }
  RunMemory& memory() const { return *memory_; }

  // Records `status` as the run's failure, unless it is ok (see
  // Context::Fail()).
  void Fail(base::Status status);
  // Whether the run has failed.
  bool failed() const;

  // A container the run fills, emptied when it ends.
  template <typename T, typename... Args>
  T& NewForRun(Args&&... args) {
    return *memory_->run.New<T>(std::forward<Args>(args)...);
  }

  // A container used within one call, emptied when the run ends but keeping
  // its memory. A call must not depend on what an earlier call left in it.
  template <typename T, typename... Args>
  T& NewScratch(Args&&... args) {
    return *memory_->scratch.New<T>(std::forward<Args>(args)...);
  }

  // A plain value the run changes, put back to `initial` when it ends.
  template <typename T>
  T& NewValue(T initial = T()) {
    return *memory_->values.New<T>(initial);
  }

  // A T which lives as long as the state and which runs leave alone, such as a
  // list sized when the state is made.
  template <typename T, typename... Args>
  T& NewForState(Args&&... args) {
    return *states_->New<T>(std::forward<Args>(args)...);
  }

 private:
  Context* context_;
  RunMemory* memory_;
  ObjectArena* states_;
};

// Produces the batches a plan runs over.
class Source {
 public:
  Source(const Source&) = delete;
  Source& operator=(const Source&) = delete;

  // A source wrapping another source creates that source's state too, so one
  // call builds the whole chain. Any column a run fills for a batch comes from
  // `context`, which outlives the state.
  virtual OperatorState* MakeState(Context& context) const = 0;

  // Fills `out` and returns true, or returns false when no batches are left
  // or on failure (see Context::failed()).
  // A column it computes is in a buffer from the run's Context; one it
  // borrows is onto storage which outlives the run (see RowBatch). A
  // successful empty batch is not exhaustion.
  virtual bool GetData(RowBatch& out, OperatorState& state) const = 0;

  // The next batch, or null when none are left: `scratch` filled by
  // GetData(), unless the source has a batch of its own. Valid until the next
  // call.
  virtual RowBatch* Next(RowBatch& scratch, OperatorState& state) const {
    return GetData(scratch, state) ? &scratch : nullptr;
  }

  // Restarts from the first batch.
  virtual void Rewind(OperatorState& state) const = 0;

  // Set when the batches served are read in place: each then holds only a
  // row count, its rows being the next of these. Valid until the run ends.
  virtual const RowsInPlace* InPlace(const OperatorState&) const {
    return nullptr;
  }
  // Whether InPlace() can ever return non-null, so readers which cannot need
  // not ask after every batch.
  virtual bool HasInPlace() const;

  // Identifies the concrete class. Each class has a `static constexpr char
  // kType` and returns its address.
  virtual const void* type() const = 0;

  // Whether this is a T. If so, it can be static_cast to T.
  template <typename T>
  bool Is() const {
    return type() == &T::kType;
  }

 protected:
  Source() = default;
  ~Source() = default;
};

// Ends the run of the plan's main pipeline, whose source is `source`, clears
// its failure, and starts it again from its first batch (see
// Context::EndRun()).
void Restart(const Source& source, OperatorState& state);

// A step changing the batch it is given in place. Unlike an Operator it never
// holds rows back, so a pipeline runs it with nothing copied or buffered.
class Transform {
 public:
  Transform(const Transform&) = delete;
  Transform& operator=(const Transform&) = delete;

  // How the step uses the batch's columns (see StepColumns). A Transform keeps
  // every column (StepColumns::Keeps::kAll).
  virtual void DescribeColumns(StepColumns* out) const = 0;

  virtual OperatorState* MakeState(Context& context) const;

  // False on failure, after saying why with Context::Fail().
  virtual bool Process(RowBatch& batch, OperatorState& state) const = 0;

  // Identifies the concrete class. Each class has a `static constexpr char
  // kType` and returns its address.
  virtual const void* type() const = 0;

  // Whether this is a T. If so, it can be static_cast to T.
  template <typename T>
  bool Is() const {
    return type() == &T::kType;
  }

 protected:
  Transform() = default;
  ~Transform() = default;
};

enum class OpResult : uint8_t {
  // `out` holds all the output for this input. An empty `out` means the input
  // produced no rows.
  kNeedMoreInput,
  // `out` holds part of the output for this input. Call Execute() again with
  // the same input for the rest.
  kHaveMoreOutput,
  // `out` holds the last of the operator's output. It takes no more input,
  // Finish() is not called, and the steps before it are not pulled again.
  kFinished,
  // The operator failed, after saying why with Context::Fail().
  kError,
};

// A streaming step in a plan.
//
// One input batch can produce more than one output batch: an operator which
// fans out returns kHaveMoreOutput and is called again with the same input.
// This is why input and output are separate batches: the input has to survive
// being read more than once. Output can also come after the last input, from
// Finish().
class Operator {
 public:
  Operator(const Operator&) = delete;
  Operator& operator=(const Operator&) = delete;

  // How the step uses the batches' columns (see StepColumns).
  virtual void DescribeColumns(StepColumns* out) const = 0;

  // Tells an operator which holds rows which columns of its input no later
  // step reads, by column, so it need not hold them. Called by the planner
  // before the plan runs; an operator holding nothing ignores it.
  virtual void SetUnreadColumns(BitVector) {}

  virtual OperatorState* MakeState(Context& context) const;

  virtual OpResult Execute(const RowBatch& in,
                           RowBatch& out,
                           OperatorState& state) const = 0;

  // Called once after the last input batch, for an operator which holds rows
  // back to let them go. The results mean what they do for Execute(): keep
  // returning kHaveMoreOutput to be called again. An operator which holds
  // nothing back leaves `out` empty.
  virtual OpResult Finish(RowBatch& out, OperatorState&) const {
    out.Reset();
    return OpResult::kNeedMoreInput;
  }

  // As Source::InPlace(), for the batches Finish() outputs.
  virtual const RowsInPlace* InPlace(const OperatorState&) const {
    return nullptr;
  }

  // Identifies the concrete class. Each class has a `static constexpr char
  // kType` and returns its address.
  virtual const void* type() const = 0;

  // Whether this is a T. If so, it can be static_cast to T.
  template <typename T>
  bool Is() const {
    return type() == &T::kType;
  }

 protected:
  Operator() = default;
  ~Operator() = default;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_OPERATOR_H_
