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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_RUN_HELD_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_RUN_HELD_H_

#include <cstdint>
#include <type_traits>
#include <vector>

#include "src/trace_processor/core/exec/buffer_pool.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/object_arena.h"

// How the executor's own types end a run, and RunValue<T>: what a step's
// state holds for one run besides the objects it makes with
// OperatorState::NewForRun().

namespace perfetto::trace_processor::core::exec {

using core::EndRunOf;
using core::kRunKeptBytes;

inline void EndRunOf(RowBatch* batch) {
  batch->Reset();
}

inline void EndRunOf(ColumnBuffer* buffer) {
  *buffer = ColumnBuffer();
}

// A list sized when a state is made, such as one entry for each aggregate:
// each entry ends its own run, and the list keeps its size.
template <typename T>
class RunEach : public std::vector<T> {
 public:
  void EndRun() {
    for (T& entry : *this) {
      EndRunOfAny(&entry);
    }
  }
};

// A plain value held for one run: it is `initial` again once the run ends.
template <typename T>
class RunValue final {
 public:
  static_assert(std::is_trivially_copyable_v<T> &&
                (sizeof(T) == 1 || sizeof(T) == 4 || sizeof(T) == 8));

  explicit RunValue(OperatorState* owner, T initial = T()) : value_(initial) {
    owner->run_scope().AddValue(&value_, sizeof(T));
  }
  RunValue(const RunValue&) = delete;
  RunValue& operator=(const RunValue&) = delete;

  operator T&() { return value_; }
  operator const T&() const { return value_; }
  T& operator*() { return value_; }
  const T& operator*() const { return value_; }
  T* operator->() { return &value_; }
  RunValue& operator=(T value) {
    value_ = value;
    return *this;
  }
  template <typename U>
  RunValue& operator+=(U delta) {
    value_ += delta;
    return *this;
  }
  template <typename U>
  RunValue& operator-=(U delta) {
    value_ -= delta;
    return *this;
  }
  T& operator++() { return ++value_; }
  T operator++(int) { return value_++; }

 private:
  T value_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_RUN_HELD_H_
