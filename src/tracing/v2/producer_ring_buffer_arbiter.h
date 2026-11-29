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

#ifndef SRC_TRACING_V2_PRODUCER_RING_BUFFER_ARBITER_H_
#define SRC_TRACING_V2_PRODUCER_RING_BUFFER_ARBITER_H_

#include <stddef.h>
#include <stdint.h>

#include <atomic>
#include <functional>
#include <memory>

#include "perfetto/base/compiler.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/thread_checker.h"
#include "perfetto/ext/base/weak_ptr.h"
#include "perfetto/ext/tracing/core/basic_types.h"
#include "perfetto/tracing/buffer_exhausted_policy.h"
#include "perfetto/tracing/core/forward_decls.h"
#include "src/tracing/v2/shared_ring_buffer.h"
#include "src/tracing/v2/shared_ring_buffer_abi.h"

namespace perfetto {

namespace base {
class TaskRunner;
}  // namespace base

class ProducerEndpoint;
class SharedMemory;
class SharedMemoryArbiter;
class TraceWriter;

namespace tracing_v2 {

namespace test {
class ProducerRingBufferArbiterTestPeer;
}  // namespace test

// The producer side of one tracing v2 ring buffer.
//
// The producer's ProducerEndpoint (for example ProducerIPCClientImpl) creates
// one arbiter for each ring buffer that it shares with the service. In this
// file:
// - "endpoint" means that ProducerEndpoint.
// - "SMB arbiter" means the SharedMemoryArbiter used for v1 tracing.
// - "writer" means TraceWriterV2Impl.
//
// This class:
// - Keeps the ring buffer mapping alive and owns the SharedRingBuffer view.
// - Creates writers. Their WriterIDs come from the SMB arbiter, because v1
//   and v2 writers of one producer share one ID pool.
// - Tracks the service reader. See ReaderState.
// - Delivers drain requests to the endpoint thread, which sends
//   DrainV2RingBuffer to the service. See MaybeRequestDrain() and
//   RequestDrain().
// - Runs each Flush() callback after its drain request.
//
// Threads:
// - Writers call ring_buffer(), MaybeRequestDrain(), RequestDrain(),
//   IsReaderAttached(), Flush() and OnWriterDestroyed() from any thread.
//   CreateTraceWriter() can also run on any thread.
// - Creation, state changes, posted tasks, flush callbacks and service
//   requests run on the endpoint thread.
//
// The caller selects v2 with ShouldUseTracingV2(), then calls
// InitializeV2RingBuffer() on the endpoint thread before it lets writers use
// the ring buffer.
// Time goes down.
// "--->" is a direct call, and "===>" is an IPC message.
//
// endpoint                   this class                   service
//    |                           |                           |
//    | Create()                  |                           |
//    |-------------------------->| kPending                  |
//    |== AttachV2RingBuffer, with the memfd ================>| maps, checks,
//    |<== reply =============================================| attaches
//    | OnReaderAttachReply()     |                           |
//    |-------------------------->| kAttached, or             |
//    |                           | kDetached if rejected     |
//
// - Later instances reuse the ring buffer.
// - If Create() fails, the endpoint has no arbiter and returns
//   NullTraceWriters for v2 requests.
//
// Flush(callback) posts its own drain task, then the callback. Time goes
// down. "===>" is a posted task, or an IPC request to the service.
//
//  writer thread          endpoint thread             service
//        |                       |                       |
//        | Flush(callback)       |                       |
//        |==== drain task ======>|                       |
//        |==== callback ========>|                       |
//        |                       |== DrainV2RingBuffer =>| copies chunks
//        |                       | callback()            |
//
// A message that the callback sends reaches the service after the drain
// request. The service handles them in order.
//
// Ownership:
//
// - "owns": the owner destroys it, as a member or through a unique_ptr.
// - "shares": a shared_ptr keeps it alive while any owner holds it.
// - "uses": a raw pointer. The object must outlive the user.
// - "holds": an allocated ID. The holder must release it.
//
//   endpoint (for example ProducerIPCClientImpl)
//     |-- owns --> SharedMemoryArbiterImpl: the WriterID pool
//     |-- owns --> ProducerRingBufferArbiter (this class)
//                    |-- shares-> SharedMemory: the ring buffer mapping
//                    |-- owns --> SharedRingBuffer: the view
//                    |-- uses --> endpoint, SharedMemoryArbiterImpl
//
//   data source (SDK)
//     |-- owns --> TraceWriterV2Impl
//                    |-- uses --> ProducerRingBufferArbiter
//                    |-- holds -> a WriterID from SharedMemoryArbiterImpl
//                    |-- owns --> SharedRingBufferWriter
//                                   |-- uses --> SharedRingBuffer
//
// Writers use raw pointers into objects that the endpoint owns. The WriterID
// keeps these pointers valid:
// - While a writer holds a WriterID, TryShutdown() of the SMB arbiter fails.
// - So the endpoint keeps the SMB arbiter, this object and the mapping.
// - The writer releases its WriterID last, in OnWriterDestroyed().
class ProducerRingBufferArbiter {
 public:
  // Whether writers can rely on a service reader to free space.
  // - Only the endpoint thread changes the state, but writers can read it
  //   from any thread.
  // - This class sends drain requests in every state. The service handles
  //   attach and drain requests in order. It ignores a drain for a ring
  //   buffer that it did not accept.
  //
  //     Create()                OnReaderAttachReply(true)
  //   ----------> [ kPending ] --------------------------> [ kAttached ]
  //                     |                                        |
  //                     +-------------------+--------------------+
  //                                         | Disconnect() or
  //                                         | OnReaderAttachReply(false)
  //                                         v
  //                                   [ kDetached ]
  //                                    (terminal)
  enum class ReaderState {
    // The endpoint has not received an attach reply yet.
    // - Writers can already publish.
    // - The service can still reject the ring buffer.
    // - While read_pos is zero, a writer drops packets when the ring buffer is
    //   full, also under kStall. Once read_pos is nonzero, the service has
    //   already accepted and drained the ring buffer, so writers can wait for
    //   space.
    kPending,

    // The service accepted the ring buffer. Its reader drains it.
    // - A writer can wait for space in a full ring buffer.
    kAttached,

    // Terminal. No reader now or later. Disconnect() enters it after
    // rejection, disconnect or destruction of this class.
    // - New writers are NullTraceWriters.
    // - Existing writers keep the mapping. They drop packets when the ring
    //   buffer is full.
    kDetached,
  };

  // Allocates the shared memory for a ring buffer of |size| bytes, header
  // included, or returns an error status on failure.
  using AllocateSharedMemoryFn =
      base::StatusOr<std::shared_ptr<SharedMemory>> (*)(size_t size);

  // Picks v1 or v2 from |config|.
  // - Returns false if the service did not set supports_tracing_v2.
  // - Otherwise returns true with probability use_v2_probability_percent.
  // Eligible data sources with the same probability get the same result
  // within a process and tracing session.
  // All writers of an instance must use the same version.
  // On true, call the endpoint's InitializeV2RingBuffer() before
  // CreateTraceWriterV2().
  static bool ShouldUseTracingV2(const DataSourceConfig& config);

  // Sizes and allocates a ring buffer from |config|, then creates its arbiter
  // in kPending.
  // - The chunk size and the drain occupancy threshold come from |config|.
  // - |task_runner| and |endpoint| must outlive the arbiter.
  // - |allocate_shared_memory| must return a mapping of the size it is given.
  // - Returns an error status if sizing or allocation fails.
  // - The endpoint then attaches memory() to the service, and passes the reply
  //   to OnReaderAttachReply().
  static base::StatusOr<std::unique_ptr<ProducerRingBufferArbiter>> Create(
      base::TaskRunner* task_runner,
      ProducerEndpoint* endpoint,
      const DataSourceConfig& config,
      size_t shmem_size_hint_bytes,
      AllocateSharedMemoryFn allocate_shared_memory);

  // The endpoint destroys this on its thread after all writers release their
  // IDs. Calls Disconnect().
  ~ProducerRingBufferArbiter();

  // Writers keep a pointer to this object.
  ProducerRingBufferArbiter(const ProducerRingBufferArbiter&) = delete;
  ProducerRingBufferArbiter& operator=(const ProducerRingBufferArbiter&) =
      delete;

  // The mapping that holds the ring buffer, which the endpoint attaches to the
  // service.
  // Fixed for the life of this object.
  const std::shared_ptr<SharedMemory>& memory() const { return memory_; }

  // Reader state:

  // Called by the endpoint with the attach reply, on the endpoint thread.
  // Enters kAttached on acceptance or kDetached on rejection. Does nothing
  // after Disconnect(), because the reply can arrive after it.
  void OnReaderAttachReply(bool reader_attached);

  // True when writers can rely on a service reader to free space.
  // - True in kAttached.
  // - In kPending, true once read_pos is nonzero. Only the service reader
  //   advances read_pos from zero, so a nonzero value proves it accepted the
  //   ring buffer even before the attach reply is processed.
  // - False in kDetached, even if read_pos is nonzero.
  // Writers call it on their own thread.
  bool IsReaderAttached() const;

  // Enters kDetached after rejection or disconnect, on the endpoint thread.
  // Repeated calls are safe.
  void Disconnect();

  // Writers:

  // Creates a writer for |target_buffer|, on any thread. The caller owns the
  // writer.
  //
  // Never returns null. Returns a NullTraceWriter, which discards all
  // packets, if:
  // - the state is kDetached, or
  // - the SMB arbiter has no free WriterID (exhaustion or shutdown).
  std::unique_ptr<TraceWriter> CreateTraceWriter(BufferID target_buffer,
                                                 BufferExhaustedPolicy);

  // The writer calls this on its thread after its final publication.
  // - Releases its WriterID in the SMB arbiter.
  // - The release can let the endpoint destroy this object. So the call must
  //   be the writer's last access to it.
  void OnWriterDestroyed(WriterID);

  // The view that writers borrow. Fixed for the life of this object.
  SharedRingBuffer* ring_buffer() { return &ring_buffer_; }

  uint32_t drain_occupancy_threshold() const {
    return drain_occupancy_threshold_;
  }

  // Drain requests, from writers on their own thread:

  // Writers call this after each publication. It asks for a drain only when
  // both conditions hold.
  // - At least |drain_occupancy_threshold_| positions are outstanding.
  //   Waiting until then keeps requests rare. It also lets writers keep
  //   filling their current chunk, which a drain would take away.
  // - At least |drain_occupancy_threshold_| positions were reserved since
  //   the last request was sent. See |last_drain_request_write_pos_|.
  //
  // Inline, because writers call it after every publication.
  PERFETTO_ALWAYS_INLINE void MaybeRequestDrain();

  // Unconditionally asks the service to read the ring buffer, used before
  // waiting for space and when dropping data after failed claims.
  // - On the endpoint thread, sends right away because a posted task cannot
  //   run while this thread keeps writing or waits (in-process, this also runs
  //   the drain inline).
  // - On other threads, posts a task that concurrent requests share, because
  //   only the endpoint thread may call the endpoint.
  void RequestDrain();

  // Requests a drain after the writer publishes its data. Then runs |callback|
  // on the endpoint thread. See the class comment for the order.
  // - Does not wait for a service ack.
  // - If the endpoint destroys this object before the drain task runs, the
  //   task sends nothing. The endpoint thread still runs |callback|.
  void Flush(std::function<void()>);

  // The returned pointer can only be dereferenced on the endpoint thread.
  base::WeakPtr<ProducerRingBufferArbiter> GetWeakPtr() const {
    return weak_factory_.GetWeakPtr();
  }

 private:
  friend class test::ProducerRingBufferArbiterTestPeer;

  // Only Create() calls this.
  // |memory| must be non-null and satisfy NumChunksForRingBufferLayout().
  // |drain_occupancy_threshold| is the number of outstanding positions at
  // which a publication requests a drain, from 1 to the ring's chunk count.
  ProducerRingBufferArbiter(base::TaskRunner* task_runner,
                            ProducerEndpoint* endpoint,
                            std::shared_ptr<SharedMemory> memory,
                            uint32_t chunk_size,
                            uint32_t drain_occupancy_threshold);

  // Runs on the endpoint thread. CHECKs that the transition is valid.
  void SetReaderState(ReaderState);

  // Posts a drain task to the endpoint thread. Callable from any thread.
  // - Without |force|, requests share a pending task.
  // - |force| posts a new task so Flush() can place its callback after it.
  // - The task clears |drain_task_pending_|, then calls SendDrainRequest().
  void PostDrainTask(bool force);

  // Sends DrainV2RingBuffer, on the endpoint thread. All requests go through
  // here, so |last_drain_request_write_pos_| always matches the last one.
  void SendDrainRequest();

  // --- Borrowed. They must outlive this object. ---

  // Runs tasks on the endpoint thread. Writers post drain and flush
  // requests here.
  base::TaskRunner* const task_runner_;
  // Sends drain requests to the service, on the endpoint thread only.
  ProducerEndpoint* const endpoint_;
  // The SMB arbiter. Any thread allocates and releases WriterIDs here.
  SharedMemoryArbiter* const shared_memory_arbiter_;

  // --- Ring buffer mapping and view. Fixed after construction. ---

  // The shared memory that holds the ring buffer. Declared before
  // |ring_buffer_|, which points into it.
  //
  // Mapping ownership depends on the transport:
  // - In-process, producer and service share this pointer. The mapping stays
  //   alive until both release it.
  // - Over IPC, the service maps the fd separately and owns that mapping.
  const std::shared_ptr<SharedMemory> memory_;
  // The view that writers borrow.
  SharedRingBuffer ring_buffer_;
  // A publication asks for a drain when the ring buffer has at least this many
  // outstanding positions, and at least this many were reserved since the last
  // request.
  // - The count covers the positions of all writers.
  // - It includes reservations whose chunks are not published yet.
  // - Fixed at construction and shared by all writers.
  const uint32_t drain_occupancy_threshold_;

  // --- Shared with writer threads. ---

  // Writers read it from any thread. Only SetReaderState() writes it.
  std::atomic<ReaderState> reader_state_{ReaderState::kPending};
  // Nonzero while a shared drain task is pending. A request without |force|
  // sets it before it posts that task. The task clears it before it sends
  // DrainV2RingBuffer.
  std::atomic<uint32_t> drain_task_pending_{0};
  // write_pos stored right before the last drain request.
  // Written only on the endpoint thread in SendDrainRequest() and read relaxed
  // by writers in MaybeRequestDrain(), because a stale or newer value only
  // causes an extra drain request.
  std::atomic<uint32_t> last_drain_request_write_pos_{0};

  PERFETTO_THREAD_CHECKER(thread_checker_)

  // Any thread can call GetWeakPtr(). Only the endpoint thread dereferences
  // the weak pointers.
  base::WeakPtrFactory<ProducerRingBufferArbiter> weak_factory_{this};
};

inline void ProducerRingBufferArbiter::MaybeRequestDrain() {
  const SharedRingBuffer::RwPositions pos =
      ring_buffer_.LoadRwPositionsRelaxed();
  // Below the threshold, a later publication or Flush() will trigger a drain.
  if (PERFETTO_LIKELY(NumOutstandingPositions(pos.write_pos, pos.read_pos) <
                      drain_occupancy_threshold_)) {
    return;
  }
  // The last request still covers this publication.
  if (pos.write_pos -
          last_drain_request_write_pos_.load(std::memory_order_relaxed) <
      drain_occupancy_threshold_) {
    return;
  }
  RequestDrain();
}

}  // namespace tracing_v2
}  // namespace perfetto

#endif  // SRC_TRACING_V2_PRODUCER_RING_BUFFER_ARBITER_H_
