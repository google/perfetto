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
#include <string_view>

#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/expression.h"

namespace perfetto::trace_processor::core::exec {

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
  // How many arguments it takes. No maximum if its last can be repeated.
  uint32_t min_arguments() const {
    return static_cast<uint32_t>(arguments_.size());
  }
  std::optional<uint32_t> max_arguments() const {
    return repeats_last_ ? std::nullopt : std::make_optional(min_arguments());
  }
  // The type of argument `i`.
  StorageType argument(uint32_t i) const {
    return arguments_[i < arguments_.size() ? i : arguments_.size() - 1];
  }
  StorageType output() const { return output_; }

  // Writes the result at each row to `out`, whose values are of type
  // `output()`. A row with a null argument has a null result: its values here
  // are unspecified, and what is written for it is not read. A double result
  // which is NaN is null.
  virtual void Compute(const ScalarInput& in, void* out) const = 0;

 protected:
  // `arguments` must outlive this, and not be empty.
  ScalarFunction(std::string_view name,
                 base::Span<const StorageType> arguments,
                 bool repeats_last,
                 StorageType output)
      : name_(name),
        arguments_(arguments),
        repeats_last_(repeats_last),
        output_(output) {}
  ~ScalarFunction() = default;

 private:
  // Defined in the .cc only so that the vtable is, for -Wweak-vtables.
  virtual void Anchor() const;

  std::string_view name_;
  base::Span<const StorageType> arguments_;
  bool repeats_last_;
  StorageType output_;
};

// Every function. Of those with one name, any whose arguments an integer can
// be widened to come after the one which takes integers.
base::Span<const ScalarFunction* const> ScalarFunctions();

// The first function called `name`, in any case, or null if there is none. The
// others like it differ only in the types they read.
const ScalarFunction* FindScalarFunction(std::string_view name);

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_FUNCTIONS_H_
