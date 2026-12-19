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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_SELECTION_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_SELECTION_H_

#include <cstdint>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"

namespace perfetto::trace_processor::core::exec {

inline constexpr uint32_t kMaxBatchRows = 2048;

// Which rows of a batch are kept, in the order they are read: the first of
// them, or some by index, none twice. Every column of a batch has the same
// rows, so one selection serves them all, and dropping or reordering rows
// changes it in place without touching a column.
class Selection {
 public:
  Selection() = default;
  Selection(const Selection&) = delete;
  Selection& operator=(const Selection&) = delete;

  // How many rows the batch has: every row kept is below it.
  uint32_t rows() const { return rows_; }

  // How many rows are kept.
  uint32_t size() const { return size_; }

  // Whether the rows kept are the first size() of them, so need no indices.
  bool prefix() const { return prefix_; }

  // The batch row the `i`th row kept is.
  PERFETTO_ALWAYS_INLINE uint32_t operator[](uint32_t i) const {
    PERFETTO_DCHECK(i < size_);
    return prefix_ ? i : indices_[i];
  }

  // The batch rows kept, unless prefix(): the first size() are in use. For
  // loops which would otherwise read prefix() again for every row.
  const uint16_t* indices() const {
    PERFETTO_DCHECK(!prefix_);
    return indices_;
  }

  // Whether the rows kept were picked from a prefix by KeepMask, and nothing
  // has changed them since: then they are the bits set in mask() of the first
  // mask_rows() rows, which a reader can use in place of the indices.
  bool masked() const { return masked_; }
  const uint64_t* mask() const {
    PERFETTO_DCHECK(masked_);
    return mask_;
  }
  uint32_t mask_rows() const {
    PERFETTO_DCHECK(masked_);
    return mask_rows_;
  }

  // Keeps all of `rows` rows.
  void Reset(uint32_t rows) {
    PERFETTO_DCHECK(rows <= kMaxBatchRows);
    masked_ = false;
    rows_ = rows;
    size_ = rows;
    prefix_ = true;
  }

  // Keeps the rows kept at `positions`, which are increasing.
  void Keep(base::Span<const uint32_t> positions);

  // Keeps the batch rows `rows`, which are kept already, in the order they are
  // kept.
  void KeepRows(base::Span<const uint32_t> rows);

  // Keeps the batch rows `rows`, which are kept already, in the order given.
  void Reorder(base::Span<const uint32_t> rows);

  // Narrows the selection to rows where `values[row] == value` (if `equal`)
  // or `values[row] != value` (if not). `values` has one entry per batch
  // row.
  void KeepMatching(const uint32_t* values, uint32_t value, bool equal);

  // Keeps the rows whose bit is set in `mask`, which has one for each of the
  // rows kept, of which there must be a prefix. Bits past those are clear.
  // Only when simd::Enabled() (see util/simd.h).
  void KeepMask(const uint64_t* mask);

  // Reverses the order of the rows kept.
  void Reverse();

  // Keeps `count` of the rows kept, from the `first`.
  void KeepRange(uint32_t first, uint32_t count);

  // Keeps the rows `other` does, copying only the indices in use.
  void CopyFrom(const Selection& other);

 private:
  uint32_t rows_ = 0;
  uint32_t size_ = 0;
  bool prefix_ = true;
  bool masked_ = false;
  uint32_t mask_rows_ = 0;
  // Unless `prefix_`, the first `size_` are the rows kept; only those are
  // written.
  uint16_t indices_[kMaxBatchRows];
  // If `masked_`, the mask KeepMask kept the rows of.
  uint64_t mask_[kMaxBatchRows / 64];
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_SELECTION_H_
