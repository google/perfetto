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

#include <benchmark/benchmark.h>

#include <cstdint>
#include <random>
#include <vector>

#include "src/trace_processor/core/common/filter_kernels.h"
#include "src/trace_processor/core/common/storage_types.h"

namespace perfetto::trace_processor::core {
namespace {

constexpr uint32_t kLookups = 1024;

void BM_ChunkSortedBound(benchmark::State& state) {
  auto run = static_cast<uint32_t>(state.range(0));
  std::vector<uint32_t> chunk(kChunkSize);
  for (uint32_t i = 0; i < kChunkSize; ++i) {
    chunk[i] = i / run;
  }
  std::mt19937 rng(1);
  std::uniform_int_distribution<uint32_t> dist(0, kChunkSize / run - 1);
  std::vector<uint32_t> values(kLookups);
  for (uint32_t& v : values) {
    v = dist(rng);
  }
  for (auto _ : state) {
    for (uint32_t v : values) {
      uint32_t b = filter::ChunkSortedBound<false>(chunk.data(), 0, kChunkSize,
                                                   v, nullptr);
      uint32_t e = filter::ChunkEqualEnd(chunk.data(), b, kChunkSize, v);
      benchmark::DoNotOptimize(b);
      benchmark::DoNotOptimize(e);
    }
  }
  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) * kLookups);
}
BENCHMARK(BM_ChunkSortedBound)->RangeMultiplier(4)->Range(1, 256);

}  // namespace
}  // namespace perfetto::trace_processor::core
