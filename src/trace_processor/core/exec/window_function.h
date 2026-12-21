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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_WINDOW_FUNCTION_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_WINDOW_FUNCTION_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/core/util/object_arena.h"

namespace perfetto::trace_processor::core::exec {

class RowStore;
class WindowFunction;

// One window function a Window operator computes, as its spec names it.
struct WindowCall {
  // Bound, if the call gives a constant (see WindowFunction::Bind).
  const WindowFunction* function = nullptr;
  // The value: each row's result is this column at a row of its partition.
  uint32_t column = 0;
  // Its second value, of `column`'s type: read on the row itself when the row
  // it takes is out of the partition.
  std::optional<uint32_t> default_column;
};

// A window function, e.g. LEAD. Each row's result is the value at one row of
// its partition, so is of the value's type, or null if there is no such row.
// The function says which row that is; functions hold nothing but the constant
// they are bound to, so each is shared.
class WindowFunction {
 public:
  WindowFunction(const WindowFunction&) = delete;
  WindowFunction& operator=(const WindowFunction&) = delete;
  WindowFunction(WindowFunction&&) = delete;
  WindowFunction& operator=(WindowFunction&&) = delete;

  // As written in SQL, in upper case.
  std::string_view name() const { return name_; }
  // The values are those of a WindowCall, in order.
  const FunctionArguments& arguments() const { return arguments_; }
  // A call reading `columns`, as written in SQL.
  std::string ToString(base::Span<const std::string> columns) const;

  // Called as a query is planned, if it gives the constant argument: checks it
  // and returns the function to run, which holds what it needs of it and which
  // `arena` owns. A failure names what was expected.
  virtual base::StatusOr<const WindowFunction*> Bind(
      const FunctionConstant& constant,
      ObjectArena* arena) const;

  // Called as the partition `rows` starts to be output, returns what Rows()
  // is passed for each of its batches.
  virtual uint64_t Prepare(const WindowCall&, RowStore& rows) const;
  // For each of the `count` partition rows from `first`, writes the row whose
  // value it takes, or a row past the end of the partition if none.
  virtual void Rows(const WindowCall&,
                    uint64_t prepared,
                    uint32_t first,
                    uint32_t count,
                    uint64_t* rows) const = 0;

 protected:
  WindowFunction(std::string_view name, const FunctionArguments& arguments)
      : name_(name), arguments_(arguments) {}
  ~WindowFunction() = default;

 private:
  // The constant it holds, for ToString.
  virtual std::string ConstantToString() const;

  std::string_view name_;
  FunctionArguments arguments_;
};

// Every function.
base::Span<const WindowFunction* const> WindowFunctions();

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_WINDOW_FUNCTION_H_
