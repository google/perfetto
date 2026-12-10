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

#ifndef SRC_TRACING_V2_SHARED_RING_BUFFER_TEST_UTILS_H_
#define SRC_TRACING_V2_SHARED_RING_BUFFER_TEST_UTILS_H_

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/tracing/core/shared_memory.h"
#include "src/tracing/core/in_process_shared_memory.h"
#include "src/tracing/v2/producer_ring_buffer_arbiter.h"
#include "src/tracing/v2/shared_ring_buffer.h"
#include "src/tracing/v2/shared_ring_buffer_abi.h"
#include "src/tracing/v2/shared_ring_buffer_reader.h"
#include "src/tracing/v2/shared_ring_buffer_writer.h"

namespace perfetto::tracing_v2::test {

// A ring buffer of |num_chunks| chunks of |chunk_size| bytes, with the
// ProducerRingBufferArbiter that SharedRingBufferWriter requires. Tests use
// this so that the ring buffer layout is specified only once.
//
// - The arbiter never asks for a drain. So only the test reads the ring
//   buffer.
// - |allocate_shared_memory| allocates the ring buffer. The default returns
//   zero-filled, page-aligned memory of this process. Tests that attach the
//   ring buffer to the service over IPC pass one that returns a
//   PosixSharedMemory.
class SharedRingBufferForTesting {
 public:
  SharedRingBufferForTesting(
      uint32_t num_chunks,
      uint32_t chunk_size,
      ProducerRingBufferArbiter::AllocateSharedMemoryFn allocate_shared_memory =
          &AllocateInProcessSharedMemory)
      : arbiter_(ProducerRingBufferArbiter::CreateForTesting(
            allocate_shared_memory(sizeof(RingBufferHeader) +
                                   size_t{num_chunks} * chunk_size)
                .ValueOrDie(),
            chunk_size)) {}

  SharedRingBufferForTesting(const SharedRingBufferForTesting&) = delete;
  SharedRingBufferForTesting& operator=(const SharedRingBufferForTesting&) =
      delete;

  SharedRingBuffer* get() { return arbiter_->ring_buffer(); }
  SharedRingBuffer* operator->() { return get(); }
  ProducerRingBufferArbiter* arbiter() { return arbiter_.get(); }

 private:
  static base::StatusOr<std::shared_ptr<SharedMemory>>
  AllocateInProcessSharedMemory(size_t size) {
    return std::shared_ptr<SharedMemory>(InProcessSharedMemory::Create(size));
  }

  std::unique_ptr<ProducerRingBufferArbiter> arbiter_;
};

// Reaches the private state that the deterministic tests need. Friended by
// SharedRingBuffer, SharedRingBufferReader and SharedRingBufferWriter.
class SharedRingBufferInternalsForTest {
 public:
  // Exercise the writer's sleep fallback even on platforms with futex support.
  static void DisableWriterFutex(SharedRingBufferWriter* writer) {
    writer->use_futex_ = false;
  }

  // The next sleep of the writer's backoff without futex.
  static uint32_t GetFallbackSleepUs(const SharedRingBufferWriter* writer) {
    return writer->fallback_sleep_us_;
  }

  static void SetAfterReplacementClaimCallback(SharedRingBufferWriter* writer,
                                               std::function<void()> callback) {
    writer->after_replacement_claim_for_testing_ = std::move(callback);
  }

  // Injects a state word for corruption and unknown-ABI tests.
  static void SetChunkStateWord(SharedRingBuffer* ring,
                                ChunkIndex chunk_idx,
                                uint32_t state_word) {
    ring->chunk_state_word_at(chunk_idx)->store(state_word,
                                                std::memory_order_release);
  }

  // Injects a write_pos without reserving the intervening positions.
  static void SetWritePos(SharedRingBuffer* ring, uint32_t write_pos) {
    RingBufferHeader* header = ring->header();
    const uint64_t rw_positions =
        header->rw_positions.load(std::memory_order_relaxed);
    header->rw_positions.store(
        PackRwPositions(write_pos, ReadPosOf(rw_positions)),
        std::memory_order_relaxed);
  }

  // Seeds a valid ring buffer state near a position or wrap-count rollover:
  // every chunk becomes Free for the first position at or after |chunk_pos|
  // that maps to it, and both positions are set to |chunk_pos|.
  static void SetPositions(SharedRingBuffer* ring, uint32_t chunk_pos) {
    for (uint32_t chunk_idx = 0; chunk_idx < ring->num_chunks(); ++chunk_idx) {
      const uint32_t first_pos =
          chunk_pos + ((chunk_idx - chunk_pos) & (ring->num_chunks() - 1));
      ring->chunk_state_word_at(ChunkIndex::FromIndex(chunk_idx))
          ->store(MakeFreeStateWordForPosition(first_pos, ring->num_chunks()),
                  std::memory_order_relaxed);
    }
    ring->header()->rw_positions.store(PackRwPositions(chunk_pos, chunk_pos),
                                       std::memory_order_release);
  }

  static uint32_t GetReadPos(const SharedRingBuffer* ring) {
    return ReadPosOf(
        ring->header()->rw_positions.load(std::memory_order_relaxed));
  }

  static uint32_t GetNumWritersWaiting(const SharedRingBuffer* ring) {
    return ring->header()->num_writers_waiting.load(std::memory_order_relaxed);
  }

  // Start the production CAS loops from an old rw_positions snapshot, so that
  // the first compare-and-swap fails deterministically.
  static SharedRingBuffer::Reservation TryReserveWritePosFromSnapshot(
      SharedRingBuffer* ring,
      uint64_t rw_positions) {
    return ring->TryReserveWritePosFromSnapshot(rw_positions);
  }
  static void PublishReadPosFromSnapshot(SharedRingBuffer* ring,
                                         uint64_t rw_positions,
                                         uint32_t read_pos) {
    ring->PublishReadPosFromSnapshot(rw_positions, read_pos);
  }

  // Starts the reader at |chunk_pos| instead of zero, to match a ring buffer
  // seeded near uint32_t rollover.
  static void SetReaderPos(SharedRingBufferReader* reader, uint32_t chunk_pos) {
    reader->read_pos_ = chunk_pos;
  }

  static SharedRingBufferReader::ConsumeResult ConsumeNextPosition(
      SharedRingBufferReader* reader) {
    return reader->ConsumeNextPosition();
  }

  static void SetBeforeStateTransitionCallback(SharedRingBufferReader* reader,
                                               std::function<void()> callback) {
    reader->before_state_transition_for_testing_ = std::move(callback);
  }

  static void SetNowCallback(SharedRingBufferReader* reader,
                             std::function<base::TimeNanos()> now) {
    reader->now_for_testing_ = std::move(now);
  }
};

inline SharedRingBufferWriter MakeWriter(
    ProducerRingBufferArbiter* ring_buffer_arbiter,
    WriterID id,
    BufferID buffer) {
  return SharedRingBufferWriter(ring_buffer_arbiter, id, buffer);
}

// Decodes the wrap count of a Free word, which lives in the WriterID field.
// Production compares whole Free words and never needs this.
constexpr uint16_t WrapCountOf(uint32_t state_word) {
  return static_cast<uint16_t>(WriterIDOf(state_word));
}

// Writes one fragment holding |bytes| and publishes it. Returns false if no
// chunk was available. If the publication needed a relocation and its claim
// round got no chunk, this drops the relocation, so the writer never stays in
// the Pending relocation state. Tests of pending relocations use the writer's
// API directly.
inline bool WriteFragment(SharedRingBufferWriter* writer,
                          const std::string& bytes,
                          bool continues_from_prev = false,
                          bool continues_on_next = false) {
  const uint32_t size = static_cast<uint32_t>(bytes.size());
  const auto range = writer->BeginFragment(size, continues_from_prev);
  if (range.result != SharedRingBufferWriter::BeginFragmentResult::kSuccess)
    return false;
  memcpy(range.begin, bytes.data(), bytes.size());
  if (writer->EndFragment(size, continues_on_next) ==
      SharedRingBufferWriter::EndFragmentResult::kSuccess) {
    return true;
  }
  writer->DropRelocation();
  return false;
}

// Pins every chunk in RewriteRequested for |owner|. Only the owner can leave
// that state, so every claim on these chunks fails. The chunks are claimed
// directly, without reservations, so write_pos stays unchanged. Returns false
// if a chunk was not Free for its first position.
inline bool PinAllChunks(SharedRingBuffer* ring, WriterID owner) {
  const uint32_t being_written = MakeDataStateWord(
      ChunkState::kBeingWritten, ChunkFormat::kTargetBuffer, 0, 0, owner);
  for (uint32_t chunk_pos = 0; chunk_pos < ring->num_chunks(); ++chunk_pos) {
    if (!ring->TryAcquireChunkForWriting(chunk_pos, being_written))
      return false;
    uint32_t observed = being_written;
    if (!ring->TryRequestRewrite(
            ChunkIndex::FromPosition(chunk_pos, ring->num_chunks()),
            &observed)) {
      return false;
    }
  }
  return true;
}

}  // namespace perfetto::tracing_v2::test

#endif  // SRC_TRACING_V2_SHARED_RING_BUFFER_TEST_UTILS_H_
