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

#include <cstddef>
#include <cstdlib>
#include <string>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/file_utils.h"
#include "perfetto/protozero/field.h"
#include "protos/perfetto/trace/trace.pbzero.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"
#include "src/base/test/utils.h"
#include "src/protovm/test/utils.h"
#include "src/protovm/vm.h"

namespace perfetto {
namespace protovm {
namespace {

constexpr size_t kMemoryLimitBytes = 10 * 1024 * 1024;

void BenchmarkArgs(benchmark::internal::Benchmark* b) {
  bool is_benchmark_functional_only =
      getenv("BENCHMARK_FUNCTIONAL_TEST_ONLY") != nullptr;
  if (is_benchmark_functional_only) {
    b->Iterations(1);
  }
}

std::vector<protozero::ConstBytes> ExtractPatches(
    const std::string& trace_bytes) {
  std::vector<protozero::ConstBytes> patches;
  protos::pbzero::Trace::Decoder trace(trace_bytes);
  for (auto packet_it = trace.packet(); packet_it; ++packet_it) {
    protos::pbzero::TracePacket::Decoder packet(*packet_it);
    if (!packet.has_protovms()) {
      patches.push_back(*packet_it);
    }
  }

  PERFETTO_CHECK(!patches.empty());
  return patches;
}

void BenchmarkTrace(benchmark::State& state, const char* trace_path) {
  std::string trace;
  PERFETTO_CHECK(base::ReadFile(base::GetTestDataPath(trace_path), &trace));

  protozero::ConstBytes program = test::ExtractProgram(trace);

  std::vector<protozero::ConstBytes> patches = ExtractPatches(trace);

  for (auto _ : state) {
    auto vm = Vm::Create(program, kMemoryLimitBytes).ValueOrDie();
    for (const auto& patch : patches) {
      auto status = vm->ApplyPatch(patch);
      PERFETTO_CHECK(status.IsOk());
    }
    benchmark::DoNotOptimize(vm);
    benchmark::ClobberMemory();
  }
}

void SurfaceFlingerTrace(benchmark::State& state) {
  BenchmarkTrace(state, "test/data/protovm_surfaceflinger.pftrace");
}

void WindowManagerTrace(benchmark::State& state) {
  BenchmarkTrace(state, "test/data/protovm_windowmanager.pftrace");
}

BENCHMARK(SurfaceFlingerTrace)->Apply(BenchmarkArgs);
BENCHMARK(WindowManagerTrace)->Apply(BenchmarkArgs);

}  // namespace
}  // namespace protovm
}  // namespace perfetto
