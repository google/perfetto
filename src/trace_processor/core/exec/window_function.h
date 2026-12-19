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
#include <string_view>

#include "perfetto/ext/base/span.h"

namespace perfetto::trace_processor::core::exec {

class RowStore;

// One window function a Window operator computes, as its spec names it.
struct WindowCall {
  // Every registered function, in the order GetWindowFunction() keeps them.
  enum class Function : uint8_t { kLead, kLag, kPercentileDisc };
  Function function = Function::kLead;
  // The value: each row's result is this column at a row of its partition.
  uint32_t column = 0;
  // Read for WindowArgument::kOffset.
  uint32_t offset = 1;
  // Read for WindowArgument::kDefault: of `column`'s type, read on the row
  // itself when the row it takes is out of the partition.
  std::optional<uint32_t> default_column;
  // Read for WindowArgument::kFraction: from 0 to 1.
  double fraction = 0;
};

// An argument of a window function after its first, the value, and the field
// of WindowCall it sets.
enum class WindowArgument : uint8_t {
  // An integer literal from 0 to 2^32 - 1: `offset`.
  kOffset,
  // An expression converted to a type in common with the value:
  // `default_column`.
  kDefault,
  // A number literal from 0 to 1: `fraction`.
  kFraction,
};

// A window function, e.g. LEAD. Each row's result is the value at one row of
// its partition, so is of the value's type, or null if there is no such row.
// The function says which row that is; functions hold nothing, so each is
// shared.
class WindowFunction {
 public:
  // How the rows of a partition are sorted.
  enum class Order : uint8_t {
    // By the ORDER BY in OVER, if any.
    kOrderBy,
    // By the value, ascending. OVER may not have an ORDER BY.
    kValue,
  };

  WindowCall::Function id() const { return id_; }
  // As written in SQL, in upper case.
  const char* name() const { return name_; }
  // Its arguments after the value, of which the first `required_arguments()`
  // must be given.
  base::Span<const WindowArgument> arguments() const { return arguments_; }
  uint32_t required_arguments() const { return required_; }
  Order order() const { return order_; }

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
  WindowFunction(WindowCall::Function id,
                 const char* name,
                 base::Span<const WindowArgument> arguments,
                 uint32_t required,
                 Order order)
      : id_(id),
        name_(name),
        arguments_(arguments),
        required_(required),
        order_(order) {}
  ~WindowFunction() = default;

 private:
  WindowCall::Function id_;
  const char* name_;
  base::Span<const WindowArgument> arguments_;
  uint32_t required_;
  Order order_;
};

// The function `function` names.
const WindowFunction& GetWindowFunction(WindowCall::Function function);

// The function called `name`, in any case, or null if there is none.
const WindowFunction* FindWindowFunction(std::string_view name);

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_WINDOW_FUNCTION_H_
