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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_SCANNABLE_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_SCANNABLE_H_

#include <cstdint>
#include <optional>
#include <string_view>

#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/type_set.h"
#include "src/trace_processor/core/common/duplicate_types.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/sort_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/object_arena.h"

namespace perfetto::trace_processor {
class StringPool;
}  // namespace perfetto::trace_processor

namespace perfetto::trace_processor::core::exec {

// Metadata for a single column of a Scannable table.
struct ScannableColumn {
  StorageType type{Uint32{}};
  Nullability nullability{NonNull{}};
  SortState sort_state{Unsorted{}};
  DuplicateState duplicate_state{HasDuplicates{}};
  uint32_t estimated_distinct = 0;
  // True when the column is known to contain no non-null values.
  bool all_null = false;
};

// A single-column WHERE predicate offered to Scannable::PlanSearch.
struct SearchCondition {
  uint32_t table_col = 0;
  Op op{Eq{}};
};

// Cost model category for one step in a SearchPlan.
enum class SearchStepKind : uint8_t {
  // O(1) direct lookup.
  kDirect,
  // O(log N) binary search or index probe.
  kBinarySearch,
  // Coarse block/row-group pruning (post-scan Filter still checks rows).
  kZoneMap,
};

// Search plan chosen by Scannable::PlanSearch.
struct SearchPlan {
  struct Step {
    // Index into the `conditions` span passed to PlanSearch.
    uint32_t condition_index = 0;
    SearchStepKind kind = SearchStepKind::kBinarySearch;
    // When true, the source uses this condition only for coarse pruning; the
    // caller keeps it in post-scan Filter as well.
    bool pruning_only = false;
  };

  // True when output rows remain in table order (preserving sorted columns).
  bool preserves_order = true;
  // Steps in the order MakeSource expects their bound parameters.
  FlexVector<Step> steps;
};

// Bound runtime parameter passed to Scannable::MakeSource for each step in
// SearchPlan::steps.
struct BoundSearchCondition {
  uint32_t table_col = 0;
  Op op{Eq{}};
  uint32_t param = 0;
  bool pruning_only = false;
};

// Which way a table's rows are read.
struct Forwards {};
// From the last row to the first.
struct Backwards {};
using ReadDirection = base::TypeSet<Forwards, Backwards>;

// Describes what columns, direction, and search conditions a scan reads.
struct ScanSpec {
  base::Span<const uint32_t> columns;
  ReadDirection direction{Forwards{}};
  base::Span<const BoundSearchCondition> conditions;
};

// Table-level storage abstraction for core/exec, pipeline, TypedCursor, and
// SQLite modules. Implementations include DataframeScannable (wrapping an
// in-memory Dataframe) and external formats such as Parquet.
class Scannable {
 public:
  Scannable(const Scannable&) = delete;
  Scannable& operator=(const Scannable&) = delete;
  virtual ~Scannable();

  virtual uint32_t column_count() const = 0;
  virtual std::string_view column_name(uint32_t col) const = 0;
  virtual ScannableColumn column_info(uint32_t col) const = 0;
  virtual uint32_t row_count() const = 0;
  virtual StringPool* string_pool() const = 0;

  // True when the table's rows will not mutate in place.
  virtual bool is_immutable() const { return true; }

  // Monotonically changing token bumped whenever rows or indexes change.
  virtual uint64_t version() const { return 0; }

  // Plans which of `conditions` this table can answer (or prune) natively.
  // Returns nullopt if none can be pushed down.
  virtual std::optional<SearchPlan> PlanSearch(
      base::Span<const SearchCondition>) const {
    return std::nullopt;
  }

  // Builds a core::exec::Source in `arena` reading `spec`. Any state the Source
  // borrows beyond this table's lifetime can also be allocated in `arena`.
  virtual Source* MakeSource(ObjectArena* arena,
                             const ScanSpec& spec) const = 0;

 protected:
  Scannable() = default;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_SCANNABLE_H_
