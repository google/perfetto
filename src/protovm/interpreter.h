/*
 * Copyright (C) 2025 The Android Open Source Project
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

#ifndef SRC_PROTOVM_INTERPRETER_H_
#define SRC_PROTOVM_INTERPRETER_H_

#include <cstdint>

#include "perfetto/ext/base/span.h"

#include "src/protovm/error_handling.h"
#include "src/protovm/executor.h"
#include "src/protovm/program.h"
#include "src/protovm/ro_cursor.h"
#include "src/protovm/rw_proto.h"

namespace perfetto {
namespace protovm {

class Interpreter {
 public:
  Interpreter(const Program* program, Executor* executor);
  StatusOr<void> Run(RoCursor src, RwProto::Cursor dst);

 private:
  StatusOr<void> RunInstructions(base::Span<const Instruction> instructions);
  StatusOr<void> RunInstruction(const Instruction& instruction);
  StatusOr<void> RunRegLoad(const Instruction& reg_load);
  StatusOr<void> RunDel();
  StatusOr<void> RunSelect(const Instruction& select);
  StatusOr<void> RunSelectRec(
      const Instruction& select,
      base::Span<const PathComponent> remaining_components);
  StatusOr<void> IterateRepeatedField(
      const Instruction& select,
      uint32_t field_id,
      base::Span<const PathComponent> next_components);
  template <class CursorType>
  StatusOr<void> IterateRepeatedFieldInternal(
      CursorType* cursor,
      const Instruction& select,
      uint32_t field_id,
      base::Span<const PathComponent> next_components);

  const Program* program_;
  Cursors cursors_;
  Executor* executor_;
};

}  // namespace protovm
}  // namespace perfetto

#endif  // SRC_PROTOVM_INTERPRETER_H_
