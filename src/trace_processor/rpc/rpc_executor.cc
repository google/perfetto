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

#include "src/trace_processor/rpc/rpc_executor.h"

#include <functional>
#include <mutex>
#include <thread>
#include <utility>

#include "perfetto/base/logging.h"
#include "perfetto/base/task_runner.h"
#include "perfetto/base/thread_annotations.h"
#include "perfetto/ext/base/thread_utils.h"
#include "src/trace_processor/rpc/rpc.h"

namespace perfetto::trace_processor {

RpcExecutor::RpcExecutor(Rpc& rpc,
                         base::TaskRunner* transport,
                         std::function<void()> on_request_end,
                         std::function<void(Rpc::Stream*)> on_released)
    : rpc_(rpc),
      transport_(transport),
      on_request_end_(std::move(on_request_end)),
      on_released_(std::move(on_released)) {
  PERFETTO_CHECK(transport_ || (!on_request_end_ && !on_released_));
  thread_ = std::thread([this] { Run(); });
}

RpcExecutor::~RpcExecutor() {
  Stop();
}

void RpcExecutor::Dispatch(Rpc::StreamItem item) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_)
      return;
    if (item.kind == Rpc::StreamItem::Kind::kMessage)
      pending_++;
    queue_.push_back(std::move(item));
  }
  cv_.notify_one();
}

void RpcExecutor::Release(Rpc::Stream* stream) {
  Dispatch({Rpc::StreamItem::Kind::kRelease, stream, {}});
}

void RpcExecutor::Stop() {
  // The execution thread can't join itself.
  PERFETTO_CHECK(std::this_thread::get_id() != thread_.get_id());
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
    for (const Rpc::StreamItem& item : queue_) {
      if (item.kind == Rpc::StreamItem::Kind::kMessage)
        pending_--;
    }
    queue_.clear();
  }
  cv_.notify_one();
  if (thread_.joinable())
    thread_.join();
}

size_t RpcExecutor::pending() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return pending_;
}

// 'std::unique_lock' doesn't work well with thread annotations (see
// https://github.com/llvm/llvm-project/issues/63239), so the static analysis
// is off for this method.
void RpcExecutor::Run() PERFETTO_NO_THREAD_SAFETY_ANALYSIS {
  base::MaybeSetThreadName("tp_rpc_exec");
  for (;;) {
    Rpc::StreamItem item;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this]() PERFETTO_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
        return stopping_ || !queue_.empty();
      });
      if (stopping_)
        return;
      item = std::move(queue_.front());
      queue_.pop_front();
    }
    if (item.kind == Rpc::StreamItem::Kind::kRelease) {
      // Everything queued before the marker has run: the stream can go.
      if (on_released_) {
        transport_->PostTask(
            [fn = on_released_, stream = item.stream] { fn(stream); });
      }
      continue;
    }
    const bool is_request = item.kind == Rpc::StreamItem::Kind::kMessage;
    // May wait for room in the stream's outbox.
    rpc_.Handle(std::move(item));
    if (!is_request)
      continue;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      pending_--;
    }
    // A copy of the callback, so the task never touches this object.
    if (on_request_end_)
      transport_->PostTask(on_request_end_);
  }
}

}  // namespace perfetto::trace_processor
