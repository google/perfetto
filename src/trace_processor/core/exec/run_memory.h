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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_RUN_MEMORY_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_RUN_MEMORY_H_

#include <cstdint>
#include <vector>

#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/run_arenas.h"

namespace perfetto::trace_processor::core::exec {

// Empties a std::vector which a type of the executor's own keeps for a run,
// where its elements cannot be in a FlexVector, keeping its memory only if it
// is small (see kRunKeptBytes).
template <typename T>
void EmptyVector(std::vector<T>* v) {
  if (v->capacity() * sizeof(T) > kRunKeptBytes) {
    std::vector<T>().swap(*v);
  } else {
    v->clear();
  }
}

// What one run of a pipeline holds, beyond the states of its steps: the
// arenas its steps' run members are made in, which ending the run clears, and
// the other pipelines it used, whose runs end with it.
struct RunMemory {
  // Whether ending a run has anything to do.
  bool empty() const {
    return run.empty() && scratch.empty() && values.empty() && uses.empty();
  }

  RunArena run;
  ScratchArena scratch;
  ValueArena values;
  FlexVector<uint32_t> uses;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_RUN_MEMORY_H_
