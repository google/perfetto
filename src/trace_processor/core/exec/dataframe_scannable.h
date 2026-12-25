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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_DATAFRAME_SCANNABLE_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_DATAFRAME_SCANNABLE_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/exec/scannable.h"

namespace perfetto::trace_processor::core::exec {

// Scannable adapter over an in-memory Dataframe. Lowers directly to
// DataframeScan, SortedScan, or IndexScan with zero per-column virtual calls.
class DataframeScannable final : public Scannable {
 public:
  explicit DataframeScannable(const dataframe::Dataframe* dataframe)
      : dataframe_(dataframe) {
    PERFETTO_DCHECK(dataframe_ != nullptr);
  }

  const dataframe::Dataframe* dataframe() const { return dataframe_; }
  void SetDataframe(const dataframe::Dataframe* dataframe) {
    PERFETTO_DCHECK(dataframe != nullptr);
    dataframe_ = dataframe;
  }

  uint32_t column_count() const override { return dataframe_->column_count(); }
  std::string_view column_name(uint32_t col) const override {
    return dataframe_->column_names()[col];
  }
  ScannableColumn column_info(uint32_t col) const override;
  uint32_t row_count() const override { return dataframe_->row_count(); }
  StringPool* string_pool() const override { return dataframe_->string_pool(); }
  bool is_immutable() const override { return dataframe_->finalized(); }
  uint64_t version() const override;

  std::optional<SearchPlan> PlanSearch(
      base::Span<const SearchCondition> conditions) const override;

  Source* MakeSource(ObjectArena* arena, const ScanSpec& spec) const override;

 private:
  const dataframe::Dataframe* dataframe_;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_DATAFRAME_SCANNABLE_H_
