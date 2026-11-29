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

#include "src/tracing/v2/producer_ring_buffer_arbiter.h"

#include <stdint.h>

#include <algorithm>
#include <atomic>
#include <utility>

#include "perfetto/base/logging.h"
#include "perfetto/base/task_runner.h"
#include "perfetto/ext/base/murmur_hash.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/uuid.h"
#include "perfetto/ext/tracing/core/shared_memory.h"
#include "perfetto/ext/tracing/core/shared_memory_arbiter.h"
#include "perfetto/ext/tracing/core/trace_writer.h"
#include "perfetto/ext/tracing/core/tracing_service.h"
#include "perfetto/tracing/core/data_source_config.h"
#include "src/tracing/core/null_trace_writer.h"
#include "src/tracing/v2/shared_ring_buffer_abi.h"
#include "src/tracing/v2/trace_writer_v2_impl.h"

namespace perfetto::tracing_v2 {
namespace {

// Chooses a chunk size by weight, defaulting to kMinChunkSize.
uint32_t ChooseChunkSize(const DataSourceConfig& config) {
  using ChunkSizeOption =
      DataSourceConfig::ExperimentalTracingV2Config::ChunkSizeOption;

  const auto& options = config.experimental_tracing_v2().chunk_size_options();
  auto weight_of = [](const ChunkSizeOption& option) -> uint64_t {
    if (!IsValidChunkSize(option.size_bytes()))
      return 0;
    return option.has_weight() ? option.weight() : 1;
  };

  uint64_t total_weight = 0;
  for (const ChunkSizeOption& option : options)
    total_weight += weight_of(option);

  if (total_weight == 0)
    return kMinChunkSize;

  // Walk the options until their cumulative weight passes |target|.
  const uint64_t target =
      static_cast<uint64_t>(base::Uuidv4().lsb()) % total_weight;
  uint64_t cumulative_weight = 0;
  for (const ChunkSizeOption& option : options) {
    cumulative_weight += weight_of(option);
    if (target < cumulative_weight)
      return option.size_bytes();
  }

  // Not reached: the last cumulative weight is the total, which is above
  // |target|, so the loop returns.
  PERFETTO_DFATAL("ChooseChunkSize: no option for the target");
  return kMinChunkSize;
}

// Returns the drain threshold, in positions, for a ring buffer of
// |num_chunks| chunks.
// |drain_occupancy_percent| must be -1 to 100, as validated by the service:
// - -1: 1, so a writer asks for a drain after every publication.
// - 0: |kDefaultDrainOccupancyPercent|% of |num_chunks|.
// - 1 to 100: that percent of |num_chunks|.
// The result is at least 1.
uint32_t ComputeDrainOccupancyThreshold(uint32_t num_chunks,
                                        int32_t drain_occupancy_percent) {
  constexpr uint32_t kDefaultDrainOccupancyPercent = 25;

  PERFETTO_DCHECK(drain_occupancy_percent >= -1 &&
                  drain_occupancy_percent <= 100);
  if (drain_occupancy_percent == -1)
    return 1;
  const uint32_t percent = drain_occupancy_percent == 0
                               ? kDefaultDrainOccupancyPercent
                               : static_cast<uint32_t>(drain_occupancy_percent);
  const uint64_t threshold = uint64_t{num_chunks} * percent / 100;
  return std::max(1u, static_cast<uint32_t>(threshold));
}

}  // namespace

// static
bool ProducerRingBufferArbiter::ShouldUseTracingV2(
    const DataSourceConfig& config) {
  if (!config.supports_tracing_v2())
    return false;
  const uint32_t probability =
      config.experimental_tracing_v2().use_v2_probability_percent();
  if (probability >= 100)
    return true;

  // To ensure data sources from the same producer and session enable or
  // disable v2 together when their probabilities match, hash the session ID
  // with this function's address. Code ASLR provides entropy across processes,
  // while the address stays fixed within each process.
  const uint64_t session_sample = base::MurmurHashCombine(
      config.tracing_session_id(),
      reinterpret_cast<uintptr_t>(
          &ProducerRingBufferArbiter::ShouldUseTracingV2));
  return session_sample % 100 < probability;
}

// static
base::StatusOr<std::unique_ptr<ProducerRingBufferArbiter>>
ProducerRingBufferArbiter::Create(
    base::TaskRunner* task_runner,
    ProducerEndpoint* endpoint,
    const DataSourceConfig& config,
    size_t shmem_size_hint_bytes,
    AllocateSharedMemoryFn allocate_shared_memory) {
  const uint32_t chunk_size_bytes = ChooseChunkSize(config);

  ASSIGN_OR_RETURN(const size_t shmem_size_bytes,
                   RingBufferSizeForShmSizeHint(shmem_size_hint_bytes,
                                                TracingService::kMaxShmSize,
                                                chunk_size_bytes));

  ASSIGN_OR_RETURN(std::shared_ptr<SharedMemory> memory,
                   allocate_shared_memory(shmem_size_bytes));

  const uint32_t num_chunks = static_cast<uint32_t>(
      (shmem_size_bytes - sizeof(RingBufferHeader)) / chunk_size_bytes);
  const uint32_t drain_occupancy_threshold = ComputeDrainOccupancyThreshold(
      num_chunks, config.experimental_tracing_v2().drain_occupancy_percent());

  return std::unique_ptr<ProducerRingBufferArbiter>(
      new ProducerRingBufferArbiter(task_runner, endpoint, std::move(memory),
                                    chunk_size_bytes,
                                    drain_occupancy_threshold));
}

ProducerRingBufferArbiter::ProducerRingBufferArbiter(
    base::TaskRunner* task_runner,
    ProducerEndpoint* endpoint,
    std::shared_ptr<SharedMemory> memory,
    uint32_t chunk_size,
    uint32_t drain_occupancy_threshold)
    : task_runner_(task_runner),
      endpoint_(endpoint),
      shared_memory_arbiter_(endpoint->MaybeSharedMemoryArbiter()),
      memory_(std::move(memory)),
      ring_buffer_(static_cast<uint8_t*>(memory_->start()),
                   memory_->size(),
                   chunk_size),
      drain_occupancy_threshold_(drain_occupancy_threshold) {
  PERFETTO_CHECK(shared_memory_arbiter_);
}

ProducerRingBufferArbiter::~ProducerRingBufferArbiter() {
  Disconnect();
}

void ProducerRingBufferArbiter::OnReaderAttachReply(bool reader_attached) {
  PERFETTO_DCHECK_THREAD(thread_checker_);
  // The attach reply can arrive after Disconnect().
  if (reader_state_.load() == ReaderState::kDetached)
    return;
  if (!reader_attached) {
    PERFETTO_ELOG("tracing v2: ring buffer attachment failed");
    Disconnect();
    return;
  }
  SetReaderState(ReaderState::kAttached);
}

bool ProducerRingBufferArbiter::IsReaderAttached() const {
  switch (reader_state_.load()) {
    case ReaderState::kPending:
      // The attach reply can stay unread while the endpoint thread runs
      // startup work. Only the service reader moves read_pos from zero, so a
      // nonzero value proves it attached and is already draining.
      return ring_buffer_.LoadReadPosRelaxed() != 0;
    case ReaderState::kAttached:
      return true;
    case ReaderState::kDetached:
      return false;
  }
  PERFETTO_FATAL("tracing v2: unexpected reader state");
}

void ProducerRingBufferArbiter::Disconnect() {
  PERFETTO_DCHECK_THREAD(thread_checker_);
  SetReaderState(ReaderState::kDetached);
}

void ProducerRingBufferArbiter::SetReaderState(ReaderState next) {
  PERFETTO_DCHECK_THREAD(thread_checker_);
  const ReaderState current = reader_state_.load();
  PERFETTO_CHECK(
      next == ReaderState::kDetached ||
      (current == ReaderState::kPending && next == ReaderState::kAttached));
  reader_state_.store(next);
}

std::unique_ptr<TraceWriter> ProducerRingBufferArbiter::CreateTraceWriter(
    BufferID target_buffer,
    BufferExhaustedPolicy policy) {
  if (PERFETTO_UNLIKELY(reader_state_.load() == ReaderState::kDetached))
    return std::make_unique<NullTraceWriter>();

  const WriterID writer_id =
      shared_memory_arbiter_->AllocateTracingV2WriterID();
  if (PERFETTO_UNLIKELY(!writer_id))
    return std::make_unique<NullTraceWriter>();

  return std::make_unique<TraceWriterV2Impl>(this, writer_id, target_buffer,
                                             policy);
}

void ProducerRingBufferArbiter::OnWriterDestroyed(WriterID id) {
  // TODO(sashwinbalaji): Make WriterID reuse safe between v2 and v1 writers.
  // The problem:
  // - The SMB arbiter can give this ID to a v1 writer at once.
  // - The last ring buffer chunk of this writer can still wait for a drain.
  // - TraceBufferV2 accepts one input format for each (producer, writer)
  //   sequence. While it keeps the sequence, it rejects chunks of the other
  //   format as ABI violations. So one of the two writers loses data.

  // After this release, the endpoint can destroy this object. Do not access
  // members after it.
  shared_memory_arbiter_->ReleaseTracingV2WriterID(id);
}

void ProducerRingBufferArbiter::RequestDrain() {
  if (task_runner_->RunsTasksOnCurrentThread()) {
    SendDrainRequest();
    return;
  }
  PostDrainTask(/*force=*/false);
}

void ProducerRingBufferArbiter::Flush(std::function<void()> callback) {
  // Set force=true to queue our own drain task before the callback. The
  // endpoint thread then sends the drain request before it runs the callback.
  //
  // A shared drain task would leave a race:
  // 1. Another writer sets the flag, then pauses before PostTask().
  // 2. Flush() sees the flag and queues only its callback.
  // 3. The callback runs before the other writer queues the drain task.
  PostDrainTask(/*force=*/true);

  if (callback)
    task_runner_->PostTask(std::move(callback));
}

void ProducerRingBufferArbiter::PostDrainTask(bool force) {
  // When |force| is false, requests share a pending drain task. The writer
  // sets |drain_task_pending_| after it changes the ring buffer, so that task
  // covers the change. The atomic operations below act on
  // |drain_task_pending_|:
  //
  //   writer thread               endpoint thread (the pending task)
  //   -------------               ----------------------------------
  //   W1. publish a chunk, or     E1. exchange(0)
  //       leave a failed claim    E2. send DrainV2RingBuffer
  //   W2. fetch_or(1)
  //       - was set: post nothing
  //       - was clear: post a task
  //
  // If W2 finds |drain_task_pending_| already set, a drain is still due after
  // W1. That request covers this change too, so this writer needs no extra
  // task. E1 must be a read-modify-write for this:
  // - Only W2 and E1 write the flag, and both are read-modify-writes.
  // - If W2 reads 1, an earlier W2 posted the pending task. In the
  //   modification order of the flag, no E1 comes between those two W2s.
  // - So the next E1 comes after this W2. It reads the value of this W2 or
  //   of a later W2.
  // - So this W2 synchronizes with that E1, and W1 happens before the E2
  //   after it.
  //
  // Flush() sets |force|. See Flush() for why it cannot share a pending task.
  if (!force && drain_task_pending_.fetch_or(1))
    return;

  task_runner_->PostTask([weak_this = weak_factory_.GetWeakPtr()] {
    if (!weak_this)
      return;
    // E1, then E2. Clearing the flag first lets a later request post another
    // task. E1 must be a read-modify-write: see above.
    weak_this->drain_task_pending_.exchange(0);
    weak_this->SendDrainRequest();
  });
}

void ProducerRingBufferArbiter::SendDrainRequest() {
  PERFETTO_DCHECK_THREAD(thread_checker_);
  last_drain_request_write_pos_.store(ring_buffer_.LoadWritePosRelaxed(),
                                      std::memory_order_relaxed);
  endpoint_->DrainV2RingBuffer();
}

}  // namespace perfetto::tracing_v2
