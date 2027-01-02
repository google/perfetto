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
#include <memory>
#include <vector>

#include "perfetto/base/logging.h"
#include "src/tracing/core/in_process_shared_memory.h"
#include "src/tracing/v2/producer_ring_buffer_arbiter.h"
#include "src/tracing/v2/shared_ring_buffer_abi.h"
#include "src/tracing/v2/shared_ring_buffer_reader.h"
#include "src/tracing/v2/shared_ring_buffer_writer.h"

namespace perfetto::tracing_v2 {
namespace {

bool IsBenchmarkFunctionalOnly() {
  return getenv("BENCHMARK_FUNCTIONAL_TEST_ONLY") != nullptr;
}

void BmArgs(benchmark::internal::Benchmark* b) {
  if (IsBenchmarkFunctionalOnly()) {
    b->Iterations(1);
  }
}

struct CountingRingReaderDelegate : public SharedRingBufferReader::Delegate {
  void OnChunkRead(
      const SharedRingBufferReader::ChunkContents& chunk) override {
    chunks += 1;
    fragments += chunk.num_fragments;
    for (uint32_t i = 0; i < chunk.num_fragments; ++i) {
      bytes += chunk.fragments[i].size;
    }
  }
  void OnDataLoss(WriterID) override { data_losses += 1; }

  size_t chunks = 0;
  size_t fragments = 0;
  size_t bytes = 0;
  size_t data_losses = 0;
};

void BM_SharedRingBuffer_WriteBurst(benchmark::State& state) {
  constexpr uint32_t kNumChunks = 256;
  constexpr uint32_t kRingChunkSize = 4096;
  constexpr uint32_t kPacketSize = 64;
  constexpr uint32_t kPacketsPerBatch = 4096;

  const size_t total_size =
      sizeof(RingBufferHeader) + size_t{kNumChunks} * kRingChunkSize;
  std::shared_ptr<SharedMemory> shmem(
      InProcessSharedMemory::Create(total_size));
  auto arbiter =
      ProducerRingBufferArbiter::CreateForTesting(shmem, kRingChunkSize);
  PERFETTO_CHECK(arbiter);

  SharedRingBufferWriter writer(arbiter.get(), WriterID(1), BufferID(0));
  CountingRingReaderDelegate delegate;
  SharedRingBufferReader reader(arbiter->ring_buffer(), &delegate);

  std::vector<uint8_t> payload(kPacketSize, 0x5a);
  size_t total_packets = 0;
  size_t total_bytes = 0;

  for (auto _ : state) {
    for (uint32_t i = 0; i < kPacketsPerBatch; ++i) {
      auto range =
          writer.BeginFragment(kPacketSize, /*continues_from_prev=*/false);
      PERFETTO_CHECK(range.result ==
                     SharedRingBufferWriter::BeginFragmentResult::kSuccess);
      std::memcpy(range.begin, payload.data(), kPacketSize);
      auto end_res =
          writer.EndFragment(kPacketSize, /*continues_on_next=*/false);
      PERFETTO_CHECK(end_res ==
                     SharedRingBufferWriter::EndFragmentResult::kSuccess);
    }
    total_packets += kPacketsPerBatch;
    total_bytes += size_t{kPacketsPerBatch} * kPacketSize;

    state.PauseTiming();
    writer.FinishCurrentChunk();
    reader.Drain(kNumChunks);
    state.ResumeTiming();
  }

  state.SetItemsProcessed(static_cast<int64_t>(total_packets));
  state.SetBytesProcessed(static_cast<int64_t>(total_bytes));
}
BENCHMARK(BM_SharedRingBuffer_WriteBurst)->Apply(BmArgs);

void BM_SharedRingBuffer_Drain(benchmark::State& state) {
  constexpr uint32_t kNumChunks = 256;
  constexpr uint32_t kRingChunkSize = 4096;
  constexpr uint32_t kPacketSize = 64;
  constexpr uint32_t kPacketsPerFill = 8192;

  const size_t total_size =
      sizeof(RingBufferHeader) + size_t{kNumChunks} * kRingChunkSize;
  std::shared_ptr<SharedMemory> shmem(
      InProcessSharedMemory::Create(total_size));
  auto arbiter =
      ProducerRingBufferArbiter::CreateForTesting(shmem, kRingChunkSize);
  PERFETTO_CHECK(arbiter);

  SharedRingBufferWriter writer(arbiter.get(), WriterID(1), BufferID(0));
  CountingRingReaderDelegate delegate;
  SharedRingBufferReader reader(arbiter->ring_buffer(), &delegate);

  std::vector<uint8_t> payload(kPacketSize, 0x3c);

  for (auto _ : state) {
    state.PauseTiming();
    for (uint32_t i = 0; i < kPacketsPerFill; ++i) {
      auto range =
          writer.BeginFragment(kPacketSize, /*continues_from_prev=*/false);
      PERFETTO_CHECK(range.result ==
                     SharedRingBufferWriter::BeginFragmentResult::kSuccess);
      std::memcpy(range.begin, payload.data(), kPacketSize);
      auto end_res =
          writer.EndFragment(kPacketSize, /*continues_on_next=*/false);
      PERFETTO_CHECK(end_res ==
                     SharedRingBufferWriter::EndFragmentResult::kSuccess);
    }
    writer.FinishCurrentChunk();
    state.ResumeTiming();

    auto drain_res = reader.Drain(kNumChunks);
    PERFETTO_CHECK(drain_res.last_result ==
                   SharedRingBufferReader::ConsumeResult::kNoData);
    benchmark::DoNotOptimize(delegate.bytes);
  }

  state.SetItemsProcessed(static_cast<int64_t>(delegate.fragments));
  state.SetBytesProcessed(static_cast<int64_t>(delegate.bytes));
}
BENCHMARK(BM_SharedRingBuffer_Drain)->Apply(BmArgs);

}  // namespace
}  // namespace perfetto::tracing_v2
