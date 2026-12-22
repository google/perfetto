// Copyright (C) 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <benchmark/benchmark.h>

#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/tracing/core/client_identity.h"
#include "src/tracing/core/in_process_shared_memory.h"
#include "src/tracing/service/service_ring_buffer_drainer.h"
#include "src/tracing/service/trace_buffer_v2.h"
#include "src/tracing/v2/producer_ring_buffer_arbiter.h"
#include "src/tracing/v2/shared_ring_buffer_abi.h"
#include "src/tracing/v2/shared_ring_buffer_writer.h"

namespace perfetto {
namespace {

bool IsBenchmarkFunctionalOnly() {
  return getenv("BENCHMARK_FUNCTIONAL_TEST_ONLY") != nullptr;
}

void BmArgs(benchmark::internal::Benchmark* b) {
  if (IsBenchmarkFunctionalOnly()) {
    b->Iterations(1);
  }
}

class MapDelegate : public tracing_v2::ServiceRingBufferDrainer::Delegate {
 public:
  MapDelegate() {
    for (BufferID id = 0; id < 4; ++id) {
      buffers_[id] = TraceBufferV2::Create(4 * 1024 * 1024);
      PERFETTO_CHECK(buffers_[id]);
    }
  }

  TraceBuffer* GetV2RingBufferDestination(BufferID id) override {
    auto it = buffers_.find(id);
    return it == buffers_.end() ? nullptr : it->second.get();
  }

  void ForEachV2RingBufferDestination(
      const std::function<void(TraceBuffer&)>& callback) override {
    for (auto& kv : buffers_) {
      callback(*kv.second);
    }
  }

  void OnRingBufferChunksDiscarded(uint64_t count) override {
    discarded_ += count;
  }

  uint64_t discarded_ = 0;

 private:
  // Mirrors the service's ordered map lookup for target buffers.
  std::map<BufferID, std::unique_ptr<TraceBufferV2>> buffers_;
};

void BM_ServiceRingBufferDrainer_Drain(benchmark::State& state) {
  constexpr uint32_t kNumChunks = 256;
  constexpr uint32_t kRingChunkSize = 4096;
  constexpr uint32_t kPacketSize = 64;
  constexpr uint32_t kPacketsPerFill = 8192;

  const size_t total_size = sizeof(tracing_v2::RingBufferHeader) +
                            size_t{kNumChunks} * kRingChunkSize;
  std::shared_ptr<SharedMemory> shmem(
      InProcessSharedMemory::Create(total_size));
  auto arbiter = tracing_v2::ProducerRingBufferArbiter::CreateForTesting(
      shmem, kRingChunkSize);
  PERFETTO_CHECK(arbiter);

  tracing_v2::SharedRingBufferWriter writer(arbiter.get(), WriterID(1),
                                            BufferID(1));
  MapDelegate delegate;
  tracing_v2::ServiceRingBufferDrainer drainer(
      shmem, kRingChunkSize,
      /*drain_occupancy_threshold=*/0, ProducerID(1), ClientIdentity(1000, 100),
      &delegate);

  std::vector<uint8_t> payload(kPacketSize, 0x3c);
  size_t total_packets = 0;
  size_t total_bytes = 0;

  for (auto _ : state) {
    state.PauseTiming();
    for (uint32_t i = 0; i < kPacketsPerFill; ++i) {
      auto range = writer.BeginFragment(kPacketSize,
                                        /*continues_from_prev=*/false);
      PERFETTO_CHECK(
          range.result ==
          tracing_v2::SharedRingBufferWriter::BeginFragmentResult::kSuccess);
      std::memcpy(range.begin, payload.data(), kPacketSize);
      auto end_res = writer.EndFragment(kPacketSize,
                                        /*continues_on_next=*/false);
      PERFETTO_CHECK(
          end_res ==
          tracing_v2::SharedRingBufferWriter::EndFragmentResult::kSuccess);
    }
    writer.FinishCurrentChunk();
    state.ResumeTiming();

    const bool has_more = drainer.Drain();
    PERFETTO_CHECK(!has_more);
    PERFETTO_CHECK(delegate.discarded_ == 0);
    total_packets += kPacketsPerFill;
    total_bytes += size_t{kPacketsPerFill} * kPacketSize;
  }

  state.SetItemsProcessed(static_cast<int64_t>(total_packets));
  state.SetBytesProcessed(static_cast<int64_t>(total_bytes));
}
BENCHMARK(BM_ServiceRingBufferDrainer_Drain)->Apply(BmArgs);

}  // namespace
}  // namespace perfetto
