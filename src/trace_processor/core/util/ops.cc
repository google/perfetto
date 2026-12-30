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

#include "src/trace_processor/core/util/ops.h"

#include <algorithm>
#include <cstdint>

#include "perfetto/base/logging.h"

namespace perfetto::trace_processor::core::ops {
namespace {

constexpr uint32_t kDistinctSampleRows = 10000;

int64_t DistinctKey(uint32_t value) {
  return static_cast<int64_t>(value);
}

int64_t DistinctKey(int32_t value) {
  return static_cast<int64_t>(value);
}

int64_t DistinctKey(int64_t value) {
  return value;
}

int64_t DistinctKey(StringPool::Id value) {
  return static_cast<int64_t>(value.raw_id());
}

uint32_t FinalizeDistinctEstimate(uint64_t distinct,
                                  uint64_t sample,
                                  uint64_t singletons,
                                  uint64_t total) {
  const double denominator = static_cast<double>(sample - singletons) +
                             static_cast<double>(singletons) *
                                 static_cast<double>(sample) /
                                 static_cast<double>(total);
  const double estimate = denominator > 0
                              ? static_cast<double>(sample) *
                                    static_cast<double>(distinct) / denominator
                              : static_cast<double>(distinct);
  return static_cast<uint32_t>(std::clamp<uint64_t>(
      static_cast<uint64_t>(estimate + 0.5), distinct, total));
}

}  // namespace

template <typename T>
uint32_t EstimateDistinctCount(base::FlatHashMapV2<int64_t, uint32_t>* counts,
                               base::Span<const GatherSource> sources,
                               uint32_t row_count) {
  uint64_t total = 0;
  for (uint32_t c = 0; c < sources.size(); ++c) {
    total += sources[c].sparse ? sources[c].validity->CountSetBits()
                               : std::min(ChunkBits::kBits,
                                          row_count - (c * ChunkBits::kBits));
  }
  if (total == 0) {
    return 0;
  }
  const uint64_t stride =
      total <= kDistinctSampleRows ? 1 : total / kDistinctSampleRows;
  counts->Clear();
  uint64_t sample = 0;
  uint64_t singletons = 0;
  uint64_t next = 0;
  uint64_t seen = 0;
  for (uint32_t c = 0; c < sources.size(); ++c) {
    uint64_t len =
        sources[c].sparse
            ? sources[c].validity->CountSetBits()
            : std::min(ChunkBits::kBits, row_count - (c * ChunkBits::kBits));
    const auto* chunk = static_cast<const T*>(sources[c].data);
    for (; next < seen + len; next += stride) {
      auto [count, inserted] =
          counts->Insert(DistinctKey(chunk[next - seen]), 1u);
      singletons += inserted ? 1 : (++*count == 2 ? -1ull : 0);
      ++sample;
    }
    seen += len;
  }
  return FinalizeDistinctEstimate(counts->size(), sample, singletons, total);
}

#define PERFETTO_INSTANTIATE_DISTINCT(type)                                    \
  template uint32_t EstimateDistinctCount<type>(                               \
      base::FlatHashMapV2<int64_t, uint32_t>*, base::Span<const GatherSource>, \
      uint32_t);
PERFETTO_INSTANTIATE_DISTINCT(uint32_t)
PERFETTO_INSTANTIATE_DISTINCT(int32_t)
PERFETTO_INSTANTIATE_DISTINCT(int64_t)
PERFETTO_INSTANTIATE_DISTINCT(StringPool::Id)
#undef PERFETTO_INSTANTIATE_DISTINCT

}  // namespace perfetto::trace_processor::core::ops
