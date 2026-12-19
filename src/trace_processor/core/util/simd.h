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

#ifndef SRC_TRACE_PROCESSOR_CORE_UTIL_SIMD_H_
#define SRC_TRACE_PROCESSOR_CORE_UTIL_SIMD_H_

// The filter kernels for the widest vectors the build targets: `simd` names
// avx512 or avx2, which have the same interface, when PERFETTO_TP_SIMD().
#include "src/trace_processor/core/util/avx2.h"
#include "src/trace_processor/core/util/avx512.h"

#if PERFETTO_TP_AVX512()
#define PERFETTO_TP_SIMD() 1
namespace perfetto::trace_processor::core {
namespace simd = avx512;
}
#elif PERFETTO_TP_AVX2()
#define PERFETTO_TP_SIMD() 1
namespace perfetto::trace_processor::core {
namespace simd = avx2;
}
#else
#define PERFETTO_TP_SIMD() 0
#endif

#endif  // SRC_TRACE_PROCESSOR_CORE_UTIL_SIMD_H_
