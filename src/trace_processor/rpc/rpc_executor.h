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

#ifndef SRC_TRACE_PROCESSOR_RPC_RPC_EXECUTOR_H_
#define SRC_TRACE_PROCESSOR_RPC_RPC_EXECUTOR_H_

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

#include "perfetto/base/thread_annotations.h"
#include "src/trace_processor/rpc/rpc.h"

namespace perfetto {

namespace base {
class TaskRunner;
}  // namespace base

namespace trace_processor {

// The execution thread: runs the requests of every stream given to it, one at
// a time and in the order they arrive, on a thread of its own. The streams
// send the responses back through their outboxes, so the thread owning the
// streams, the transport thread, is the one writing them.
//
// The transport thread creates it, calls all its methods and destroys it. It
// has no task runner: items wait in a queue, guarded by a mutex and a
// condition variable.
class RpcExecutor : public Rpc::Dispatcher {
 public:
  // Starts the execution thread. |rpc| must outlive this. |transport|, the
  // transport thread's task runner, runs |on_request_end| after each request,
  // and |on_released(stream)| once the execution thread reaches
  // Release(stream). Either callback may be empty, and |transport| null if
  // both are.
  RpcExecutor(Rpc& rpc,
              base::TaskRunner* transport,
              std::function<void()> on_request_end,
              std::function<void(Rpc::Stream*)> on_released);

  // Stops the execution thread, as Stop() does.
  ~RpcExecutor() override;

  RpcExecutor(const RpcExecutor&) = delete;
  RpcExecutor& operator=(const RpcExecutor&) = delete;

  // Queues one of a stream's items.
  void Dispatch(Rpc::StreamItem) override;

  // Queues |stream|'s release marker, behind its last item. Call it once the
  // stream is disconnected, and destroy the stream only in |on_released|.
  void Release(Rpc::Stream* stream);

  // Drops the queued items, lets the running one finish, and joins the
  // execution thread. Disconnect the streams first: an item waiting for room
  // in an outbox returns only once the outbox drains or disconnects.
  void Stop();

  // How many requests are queued or running.
  size_t pending() const;

 private:
  void Run();

  Rpc& rpc_;
  base::TaskRunner* const transport_;
  const std::function<void()> on_request_end_;
  const std::function<void(Rpc::Stream*)> on_released_;

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<Rpc::StreamItem> queue_ PERFETTO_GUARDED_BY(mutex_);
  size_t pending_ PERFETTO_GUARDED_BY(mutex_) = 0;
  bool stopping_ PERFETTO_GUARDED_BY(mutex_) = false;
  std::thread thread_;
};

}  // namespace trace_processor
}  // namespace perfetto

#endif  // SRC_TRACE_PROCESSOR_RPC_RPC_EXECUTOR_H_
