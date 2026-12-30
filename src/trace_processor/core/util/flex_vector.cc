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

#include "src/trace_processor/core/util/flex_vector.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "perfetto/ext/base/utils.h"
#include "src/trace_processor/core/util/slab.h"

namespace perfetto::trace_processor::core::internal {

void* AllocExactFlexVector(uint64_t count, size_t width, size_t align) {
  if (count == 0) {
    return nullptr;
  }
  uint64_t bytes = count * width;
  size_t alignment = SlabAlignment(bytes, align);
  return base::AlignedAlloc(alignment, bytes);
}

GrownFlexVector AllocFlexVector(uint64_t capacity,
                                uint64_t min_capacity,
                                size_t width,
                                size_t align) {
  auto grown = static_cast<uint64_t>(static_cast<double>(capacity) *
                                     kFlexVectorGrowthFactor);
  uint64_t min_growth =
      std::max<uint64_t>(1, kFlexVectorMinGrowthBytes / width);
  uint64_t target = std::max({min_capacity, grown, min_growth});
  void* out = AllocExactFlexVector(target, width, align);
  return {out, target};
}

GrownFlexVector GrowFlexVector(void* data,
                               uint64_t used_bytes,
                               uint64_t capacity,
                               uint64_t min_capacity,
                               size_t width,
                               size_t align) {
  GrownFlexVector grown = AllocFlexVector(capacity, min_capacity, width, align);
  if (used_bytes) {
    memcpy(grown.data, data, used_bytes);
  }
  base::AlignedFree(data);
  return grown;
}

}  // namespace perfetto::trace_processor::core::internal
