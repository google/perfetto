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

template <typename ForEach>
uint32_t SampleDistinct(base::FlatHashMapV2<int64_t, uint32_t>* counts,
                        uint64_t total,
                        ForEach&& for_each) {
  if (total == 0) {
    return 0;
  }
  const uint64_t stride =
      total <= kDistinctSampleRows ? 1 : total / kDistinctSampleRows;
  counts->Clear();
  uint64_t sample = 0;
  uint64_t singletons = 0;
  for_each(stride, [&](auto v) {
    auto [count, inserted] = counts->Insert(DistinctKey(v), 1u);
    singletons += inserted ? 1 : (++*count == 2 ? -1ull : 0);
    ++sample;
  });
  return FinalizeDistinctEstimate(counts->size(), sample, singletons, total);
}

}  // namespace

template <typename T>
uint32_t EstimateDistinctCount(base::FlatHashMapV2<int64_t, uint32_t>* counts,
                               base::Span<const T> values) {
  return SampleDistinct(counts, values.size(), [&](uint64_t stride, auto add) {
    for (uint64_t row = 0; row < values.size(); row += stride) {
      add(values.b[row]);
    }
  });
}

template <typename T>
uint32_t EstimateDistinctCount(base::FlatHashMapV2<int64_t, uint32_t>* counts,
                               const T* const* chunks,
                               const uint16_t* sizes,
                               uint32_t chunk_count,
                               uint32_t total) {
  return SampleDistinct(counts, total, [&](uint64_t stride, auto add) {
    uint64_t next = 0;
    uint64_t seen = 0;
    for (uint32_t c = 0; c < chunk_count; ++c) {
      for (uint32_t len = sizes[c]; next < seen + len; next += stride) {
        add(chunks[c][next - seen]);
      }
      seen += sizes[c];
    }
  });
}

#define PERFETTO_INSTANTIATE_DISTINCT(type)                             \
  template uint32_t EstimateDistinctCount<type>(                        \
      base::FlatHashMapV2<int64_t, uint32_t>*, base::Span<const type>); \
  template uint32_t EstimateDistinctCount<type>(                        \
      base::FlatHashMapV2<int64_t, uint32_t>*, const type* const*,      \
      const uint16_t*, uint32_t, uint32_t);
PERFETTO_INSTANTIATE_DISTINCT(uint32_t)
PERFETTO_INSTANTIATE_DISTINCT(int32_t)
PERFETTO_INSTANTIATE_DISTINCT(int64_t)
PERFETTO_INSTANTIATE_DISTINCT(StringPool::Id)
#undef PERFETTO_INSTANTIATE_DISTINCT

}  // namespace perfetto::trace_processor::core::ops
