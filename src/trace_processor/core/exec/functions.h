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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_FUNCTIONS_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_FUNCTIONS_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_utils.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/expression.h"
#include "src/trace_processor/core/util/object_arena.h"

namespace perfetto::trace_processor::core::exec {

// The value of an argument which must be written in the query, e.g. the 2 of
// LAG(ts, 2).
using FunctionConstant = std::variant<int64_t, double, std::string_view>;

// The arguments a SQL function takes. Every kind of function declares them with
// this, so calls to all of them are checked and read alike.
struct FunctionArguments {
  // How many must be given.
  uint32_t min;
  // How many may be. No maximum if the last can be repeated.
  std::optional<uint32_t> max;
  // The argument which must be a constant, if one must. The function checks and
  // keeps it itself, as it is bound. The others are values read from each row.
  std::optional<uint32_t> constant;
  // Whether the function takes `*` instead of arguments (e.g. COUNT(*)).
  bool star = false;

  bool Allows(uint32_t count) const {
    return count >= min && (!max || count <= *max);
  }
  // How many it takes, e.g. `1 to 3 arguments`.
  std::string ToString() const;
};

// A call to function `name` as written in SQL: `columns` are what it reads, and
// `constant` its constant argument, if it takes one.
std::string CallToString(std::string_view name,
                         const FunctionArguments& arguments,
                         base::Span<const std::string> columns,
                         const std::string& constant);

// The first of `functions` called `name`, in any case, or null if there is
// none.
template <typename T>
const T* FindFunction(base::Span<const T* const> functions,
                      std::string_view name) {
  for (const T* function : functions) {
    if (base::CaseInsensitiveEqual(name, function->name())) {
      return function;
    }
  }
  return nullptr;
}

// What a scalar function reads for one batch.
struct ScalarInput {
  // Argument `i`'s value at each row: int64_t, double or StringPool::Id, by
  // its type.
  template <typename T>
  const T* Values(size_t i) const {
    return static_cast<const T*>(arguments[i]);
  }

  uint32_t rows = 0;
  base::Span<const void* const> arguments;
  // The strings of String arguments and results.
  const StringPool* pool = nullptr;
};

// A scalar function, e.g. MAX of two integers: each row's result is computed
// from its arguments on that row. One SQL name has a function for each set of
// types it reads. Functions hold nothing, so each is shared.
class ScalarFunction {
 public:
  ScalarFunction(const ScalarFunction&) = delete;
  ScalarFunction& operator=(const ScalarFunction&) = delete;
  ScalarFunction(ScalarFunction&&) = delete;
  ScalarFunction& operator=(ScalarFunction&&) = delete;

  // As written in SQL, in upper case.
  std::string_view name() const { return name_; }
  FunctionArguments arguments() const {
    auto count = static_cast<uint32_t>(types_.size());
    return {count, repeats_last_ ? std::nullopt : std::make_optional(count),
            std::nullopt};
  }
  // The type of argument `i`.
  StorageType argument(uint32_t i) const {
    return types_[i < types_.size() ? i : types_.size() - 1];
  }
  StorageType output() const { return output_; }

  // Writes the result at each row to `out`, whose values are of type
  // `output()`. A row with a null argument has a null result: its values here
  // are unspecified, and what is written for it is not read. A double result
  // which is NaN is null.
  virtual void Compute(const ScalarInput& in, void* out) const = 0;

 protected:
  // `types` are those of its arguments. They must outlive this, and not be
  // empty.
  ScalarFunction(std::string_view name,
                 base::Span<const StorageType> types,
                 bool repeats_last,
                 StorageType output)
      : name_(name),
        types_(types),
        repeats_last_(repeats_last),
        output_(output) {}
  ~ScalarFunction() = default;

 private:
  // Defined in the .cc only so that the vtable is, for -Wweak-vtables.
  virtual void Anchor() const;

  std::string_view name_;
  base::Span<const StorageType> types_;
  bool repeats_last_;
  StorageType output_;
};

// Every function. Of those with one name, any whose arguments an integer can
// be widened to come after the one which takes integers.
base::Span<const ScalarFunction* const> ScalarFunctions();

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

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_FUNCTIONS_H_
