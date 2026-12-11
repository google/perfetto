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

#include "perfetto/base/build_config.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/utils.h"
#include "src/trace_processor/core/util/slab.h"

#if (PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX_BUT_NOT_QNX) ||        \
     PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)) &&                 \
    !defined(ADDRESS_SANITIZER) && !defined(MEMORY_SANITIZER) && \
    !defined(LEAK_SANITIZER) && !defined(THREAD_SANITIZER)
#include <sys/mman.h>
#define PERFETTO_FLEX_VECTOR_MAPS_LARGE() 1
#else
#define PERFETTO_FLEX_VECTOR_MAPS_LARGE() 0
#endif

namespace perfetto::trace_processor::core::internal {

#if PERFETTO_FLEX_VECTOR_MAPS_LARGE()
namespace {

// Threshold and mapping granularity for large FlexVectors (matches 2 MiB THP).
constexpr uint64_t kHugePageBytes = 2 * 1024 * 1024;

// Grows `data` into an anonymous mapping of `bytes` (multiple of
// kHugePageBytes), using mremap() for subsequent growths and MADV_HUGEPAGE to
// reduce page faults.
void* GrowMapped(void* data,
                 uint64_t mapped_bytes,
                 uint64_t used_bytes,
                 uint64_t bytes) {
  if (mapped_bytes) {
    if (bytes == mapped_bytes) {
      return data;
    }
    void* out = mremap(data, static_cast<size_t>(mapped_bytes),
                       static_cast<size_t>(bytes), MREMAP_MAYMOVE);
    PERFETTO_CHECK(out != MAP_FAILED);
    return out;
  }
  void* out = mmap(nullptr, static_cast<size_t>(bytes), PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  PERFETTO_CHECK(out != MAP_FAILED);
#ifdef MADV_HUGEPAGE
  madvise(out, static_cast<size_t>(bytes), MADV_HUGEPAGE);
#endif
  if (used_bytes) {
    memcpy(out, data, static_cast<size_t>(used_bytes));
  }
  base::AlignedFree(data);
  return out;
}

}  // namespace

void UnmapSlab(void* data, uint64_t mapped_bytes) {
  PERFETTO_CHECK(munmap(data, static_cast<size_t>(mapped_bytes)) == 0);
}

#else

void UnmapSlab(void*, uint64_t) {
  PERFETTO_FATAL("UnmapSlab is unsupported on this platform");
}

#endif  // PERFETTO_FLEX_VECTOR_MAPS_LARGE()

GrownFlexVector GrowFlexVector(void* data,
                               uint64_t mapped_bytes,
                               uint64_t used_bytes,
                               uint64_t capacity,
                               uint64_t min_capacity,
                               size_t width,
                               size_t align) {
  auto grown = static_cast<uint64_t>(static_cast<double>(capacity) *
                                     kFlexVectorGrowthFactor);
  uint64_t target =
      base::AlignUp(std::max(min_capacity, grown), kFlexVectorCapacityMultiple);
  uint64_t bytes = target * width;
#if PERFETTO_FLEX_VECTOR_MAPS_LARGE()
  if constexpr (sizeof(size_t) >= 8) {
    if (bytes >= kHugePageBytes) {
      uint64_t new_mapped_bytes = base::AlignUp(bytes, kHugePageBytes);
      void* out = GrowMapped(data, mapped_bytes, used_bytes, new_mapped_bytes);
      return {out, target, new_mapped_bytes};
    }
  }
#endif
  PERFETTO_DCHECK(!mapped_bytes);
  size_t alignment = SlabAlignment(bytes, align);
  void* out = base::AlignedAlloc(alignment, static_cast<size_t>(bytes));
  if (used_bytes) {
    memcpy(out, data, static_cast<size_t>(used_bytes));
  }
  base::AlignedFree(data);
  return {out, target, 0};
}

}  // namespace perfetto::trace_processor::core::internal
