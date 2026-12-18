/*
 * Copyright (C) 2022 The Android Open Source Project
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

#include "perfetto/public/abi/tracing_session_abi.h"

#include <condition_variable>
#include <mutex>

#include "perfetto/base/logging.h"
#include "perfetto/tracing/tracing.h"
#include "protos/perfetto/config/trace_config.gen.h"

namespace {

static_assert(static_cast<uint32_t>(PERFETTO_TRACING_ERROR_DISCONNECTED) ==
              static_cast<uint32_t>(perfetto::TracingError::kDisconnected));
static_assert(static_cast<uint32_t>(PERFETTO_TRACING_ERROR_TRACING_FAILED) ==
              static_cast<uint32_t>(perfetto::TracingError::kTracingFailed));

perfetto::TracingSession* AsTracingSession(
    struct PerfettoTracingSessionImpl* session) {
  PERFETTO_CHECK(session);
  return reinterpret_cast<perfetto::TracingSession*>(session);
}

struct PerfettoTracingSessionImpl* CreateSession(
    perfetto::BackendType backend) {
  if (!perfetto::Tracing::IsInitialized()) {
    return nullptr;
  }
  std::unique_ptr<perfetto::TracingSession> tracing_session =
      perfetto::Tracing::NewTrace(backend);
  return reinterpret_cast<struct PerfettoTracingSessionImpl*>(
      tracing_session.release());
}

}  // namespace

struct PerfettoTracingSessionImpl* PerfettoTracingSessionSystemCreate() {
  return CreateSession(perfetto::kSystemBackend);
}

struct PerfettoTracingSessionImpl* PerfettoTracingSessionInProcessCreate() {
  return CreateSession(perfetto::kInProcessBackend);
}

bool PerfettoTracingSessionSetup(struct PerfettoTracingSessionImpl* session,
                                 const void* cfg_begin,
                                 size_t cfg_len,
                                 int fd) {
  auto* ts = AsTracingSession(session);
  if (!cfg_begin && cfg_len > 0) {
    return false;
  }
  perfetto::TraceConfig cfg;
  if (cfg_len > 0 && !cfg.ParseFromArray(cfg_begin, cfg_len)) {
    return false;
  }
  ts->Setup(cfg, fd);
  return true;
}

void PerfettoTracingSessionSetErrorCb(
    struct PerfettoTracingSessionImpl* session,
    PerfettoTracingSessionErrorCb cb,
    void* user_arg) {
  auto* ts = AsTracingSession(session);
  if (cb) {
    ts->SetOnErrorCallback([session, cb, user_arg](perfetto::TracingError err) {
      cb(session, static_cast<uint32_t>(err.code), err.message.c_str(),
         user_arg);
    });
  } else {
    ts->SetOnErrorCallback(nullptr);
  }
}

void PerfettoTracingSessionSetStopCb(struct PerfettoTracingSessionImpl* session,
                                     PerfettoTracingSessionStopCb cb,
                                     void* user_arg) {
  auto* ts = AsTracingSession(session);
  if (cb) {
    ts->SetOnStopCallback([session, cb, user_arg]() { cb(session, user_arg); });
  } else {
    ts->SetOnStopCallback(nullptr);
  }
}

void PerfettoTracingSessionStartAsync(
    struct PerfettoTracingSessionImpl* session) {
  AsTracingSession(session)->Start();
}

void PerfettoTracingSessionStartBlocking(
    struct PerfettoTracingSessionImpl* session) {
  AsTracingSession(session)->StartBlocking();
}

void PerfettoTracingSessionFlushAsync(
    struct PerfettoTracingSessionImpl* session,
    uint32_t timeout_ms,
    PerfettoTracingSessionFlushCb cb,
    void* user_arg) {
  auto* ts = AsTracingSession(session);
  std::function<void(bool)> flush_cb = [](bool) {};
  if (cb) {
    flush_cb = [cb, session, user_arg](bool success) {
      cb(session, success, user_arg);
    };
  }
  ts->Flush(std::move(flush_cb), timeout_ms);
}

bool PerfettoTracingSessionFlushBlocking(
    struct PerfettoTracingSessionImpl* session,
    uint32_t timeout_ms) {
  return AsTracingSession(session)->FlushBlocking(timeout_ms);
}

void PerfettoTracingSessionStopAsync(
    struct PerfettoTracingSessionImpl* session) {
  AsTracingSession(session)->Stop();
}

void PerfettoTracingSessionStopBlocking(
    struct PerfettoTracingSessionImpl* session) {
  AsTracingSession(session)->StopBlocking();
}

void PerfettoTracingSessionReadTraceBlocking(
    struct PerfettoTracingSessionImpl* session,
    PerfettoTracingSessionReadCb callback,
    void* user_arg) {
  auto* ts = AsTracingSession(session);

  std::mutex mutex;
  std::condition_variable cv;

  bool all_read = false;

  ts->ReadTrace([&mutex, &all_read, &cv, session, callback, user_arg](
                    perfetto::TracingSession::ReadTraceCallbackArgs args) {
    callback(session, static_cast<const void*>(args.data), args.size,
             args.has_more, user_arg);
    std::unique_lock<std::mutex> lock(mutex);
    all_read = !args.has_more;
    if (all_read)
      cv.notify_one();
  });

  {
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait(lock, [&all_read] { return all_read; });
  }
}

void PerfettoTracingSessionDestroy(struct PerfettoTracingSessionImpl* session) {
  auto* ts = reinterpret_cast<perfetto::TracingSession*>(session);
  delete ts;
}
