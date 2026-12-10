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

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

#include "perfetto/base/build_config.h"
#include "perfetto/tracing/tracing.h"
#include "protos/perfetto/config/trace_config.gen.h"

namespace {

struct SessionErrorState {
  std::mutex mu;
  bool destroyed = false;
  uint32_t status = PERFETTO_TRACING_SESSION_OK;
  std::string message;
  PerfettoTracingSessionErrorCb error_cb = nullptr;
  void* error_cb_user_arg = nullptr;
};

uint32_t MapTracingError(perfetto::TracingError::ErrorCode code) {
  switch (code) {
    case perfetto::TracingError::kDisconnected:
      return PERFETTO_TRACING_SESSION_ERROR_DISCONNECTED;
    case perfetto::TracingError::kTracingFailed:
      return PERFETTO_TRACING_SESSION_ERROR_TRACING_FAILED;
  }
  return PERFETTO_TRACING_SESSION_ERROR_TRACING_FAILED;
}

}  // namespace

struct PerfettoTracingSessionImpl {
  std::unique_ptr<perfetto::TracingSession> session;
  perfetto::BackendType backend_type = perfetto::kUnspecifiedBackend;
  std::shared_ptr<SessionErrorState> error_state;
  // Protected by error_state->mu.
  bool setup_ok = false;
};

namespace {

void RecordLocalError(SessionErrorState* state,
                      uint32_t status,
                      const char* message) {
  std::lock_guard<std::mutex> lock(state->mu);
  state->status = status;
  state->message = message;
}

struct PerfettoTracingSessionImpl* CreateSession(
    perfetto::BackendType backend) {
  if (!perfetto::Tracing::IsInitialized()) {
    return nullptr;
  }
  auto* impl = new PerfettoTracingSessionImpl();
  impl->backend_type = backend;
  impl->error_state = std::make_shared<SessionErrorState>();
  impl->session = perfetto::Tracing::NewTrace(backend);
  impl->session->SetOnErrorCallback(
      [impl, state = impl->error_state](perfetto::TracingError err) {
        uint32_t mapped = MapTracingError(err.code);
        PerfettoTracingSessionErrorCb cb = nullptr;
        void* user_arg = nullptr;
        {
          std::lock_guard<std::mutex> lock(state->mu);
          if (state->destroyed) {
            return;
          }
          state->status = mapped;
          state->message = err.message;
          cb = state->error_cb;
          user_arg = state->error_cb_user_arg;
        }
        if (cb) {
          cb(impl, mapped, err.message.c_str(), user_arg);
        }
      });
  return impl;
}

}  // namespace

struct PerfettoTracingSessionImpl* PerfettoTracingSessionSystemCreate() {
  return CreateSession(perfetto::kSystemBackend);
}

struct PerfettoTracingSessionImpl* PerfettoTracingSessionInProcessCreate() {
  return CreateSession(perfetto::kInProcessBackend);
}

uint32_t PerfettoTracingSessionSetupWithFd(
    struct PerfettoTracingSessionImpl* session,
    const void* cfg_begin,
    size_t cfg_len,
    int fd) {
  if (!session || (!cfg_begin && cfg_len > 0)) {
    if (session) {
      RecordLocalError(
          session->error_state.get(),
          PERFETTO_TRACING_SESSION_ERROR_INVALID_ARG,
          "Invalid arguments to PerfettoTracingSessionSetupWithFd");
    }
    return PERFETTO_TRACING_SESSION_ERROR_INVALID_ARG;
  }
#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
  if (fd >= 0 && session->backend_type != perfetto::kInProcessBackend) {
    RecordLocalError(session->error_state.get(),
                     PERFETTO_TRACING_SESSION_ERROR_INVALID_ARG,
                     "Setup with fd is only supported for in-process sessions "
                     "on Windows");
    return PERFETTO_TRACING_SESSION_ERROR_INVALID_ARG;
  }
#endif
  perfetto::TraceConfig cfg;
  if (cfg_len > 0 && !cfg.ParseFromArray(cfg_begin, cfg_len)) {
    RecordLocalError(session->error_state.get(),
                     PERFETTO_TRACING_SESSION_ERROR_INVALID_ARG,
                     "Failed to parse TraceConfig");
    return PERFETTO_TRACING_SESSION_ERROR_INVALID_ARG;
  }
  {
    std::lock_guard<std::mutex> lock(session->error_state->mu);
    session->setup_ok = true;
    // Clear an earlier local validation failure, while keeping any async
    // disconnect already reported by the backend.
    if (session->error_state->status ==
        PERFETTO_TRACING_SESSION_ERROR_INVALID_ARG) {
      session->error_state->status = PERFETTO_TRACING_SESSION_OK;
      session->error_state->message.clear();
    }
  }
  session->session->Setup(cfg, fd);
  return PERFETTO_TRACING_SESSION_OK;
}

void PerfettoTracingSessionSetup(struct PerfettoTracingSessionImpl* session,
                                 void* cfg_begin,
                                 size_t cfg_len) {
  PerfettoTracingSessionSetupWithFd(session, cfg_begin, cfg_len, -1);
}

void PerfettoTracingSessionSetErrorCb(
    struct PerfettoTracingSessionImpl* session,
    PerfettoTracingSessionErrorCb cb,
    void* user_arg) {
  if (!session) {
    return;
  }
  std::lock_guard<std::mutex> lock(session->error_state->mu);
  session->error_state->error_cb = cb;
  session->error_state->error_cb_user_arg = user_arg;
}

void PerfettoTracingSessionSetStopCb(struct PerfettoTracingSessionImpl* session,
                                     PerfettoTracingSessionStopCb cb,
                                     void* user_arg) {
  if (!session) {
    return;
  }
  if (cb) {
    session->session->SetOnStopCallback(
        [session, cb, user_arg]() { cb(session, user_arg); });
  } else {
    session->session->SetOnStopCallback(nullptr);
  }
}

void PerfettoTracingSessionStartAsync(
    struct PerfettoTracingSessionImpl* session) {
  if (!session) {
    return;
  }
  session->session->Start();
}

uint32_t PerfettoTracingSessionStartBlockingWithStatus(
    struct PerfettoTracingSessionImpl* session) {
  if (!session) {
    return PERFETTO_TRACING_SESSION_ERROR_INVALID_ARG;
  }
  {
    std::lock_guard<std::mutex> lock(session->error_state->mu);
    if (!session->setup_ok) {
      session->error_state->status = PERFETTO_TRACING_SESSION_ERROR_INVALID_ARG;
      session->error_state->message = "Must call Setup before Start";
      return PERFETTO_TRACING_SESSION_ERROR_INVALID_ARG;
    }
    if (session->error_state->status != PERFETTO_TRACING_SESSION_OK) {
      return session->error_state->status;
    }
  }
  session->session->StartBlocking();
  std::lock_guard<std::mutex> lock(session->error_state->mu);
  return session->error_state->status;
}

void PerfettoTracingSessionStartBlocking(
    struct PerfettoTracingSessionImpl* session) {
  PerfettoTracingSessionStartBlockingWithStatus(session);
}

uint32_t PerfettoTracingSessionGetErrorStatus(
    struct PerfettoTracingSessionImpl* session) {
  if (!session) {
    return PERFETTO_TRACING_SESSION_ERROR_INVALID_ARG;
  }
  std::lock_guard<std::mutex> lock(session->error_state->mu);
  return session->error_state->status;
}

size_t PerfettoTracingSessionGetErrorMessage(
    struct PerfettoTracingSessionImpl* session,
    char* buf,
    size_t buf_size) {
  if (!session) {
    if (buf && buf_size > 0) {
      buf[0] = '\0';
    }
    return 0;
  }
  std::lock_guard<std::mutex> lock(session->error_state->mu);
  const std::string& msg = session->error_state->message;
  if (buf && buf_size > 0) {
    size_t copy_len = std::min(msg.size(), buf_size - 1);
    if (copy_len > 0) {
      memcpy(buf, msg.data(), copy_len);
    }
    buf[copy_len] = '\0';
  }
  return msg.size();
}

void PerfettoTracingSessionFlushAsync(
    struct PerfettoTracingSessionImpl* session,
    uint32_t timeout_ms,
    PerfettoTracingSessionFlushCb cb,
    void* user_arg) {
  if (!session) {
    if (cb) {
      cb(session, false, user_arg);
    }
    return;
  }
  std::function<void(bool)> flush_cb = [](bool) {};
  if (cb) {
    flush_cb = [cb, session, user_arg](bool success) {
      cb(session, success, user_arg);
    };
  }
  session->session->Flush(std::move(flush_cb), timeout_ms);
}

bool PerfettoTracingSessionFlushBlocking(
    struct PerfettoTracingSessionImpl* session,
    uint32_t timeout_ms) {
  if (!session) {
    return false;
  }
  return session->session->FlushBlocking(timeout_ms);
}

void PerfettoTracingSessionStopAsync(
    struct PerfettoTracingSessionImpl* session) {
  if (!session) {
    return;
  }
  session->session->Stop();
}

void PerfettoTracingSessionStopBlocking(
    struct PerfettoTracingSessionImpl* session) {
  if (!session) {
    return;
  }
  session->session->StopBlocking();
}

void PerfettoTracingSessionReadTraceBlocking(
    struct PerfettoTracingSessionImpl* session,
    PerfettoTracingSessionReadCb callback,
    void* user_arg) {
  if (!session) {
    if (callback) {
      callback(session, nullptr, 0, false, user_arg);
    }
    return;
  }

  std::mutex mutex;
  std::condition_variable cv;

  bool all_read = false;

  session->session->ReadTrace(
      [&mutex, &all_read, &cv, session, callback,
       user_arg](perfetto::TracingSession::ReadTraceCallbackArgs args) {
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
  if (!session) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(session->error_state->mu);
    session->error_state->destroyed = true;
    session->error_state->error_cb = nullptr;
    session->error_state->error_cb_user_arg = nullptr;
  }
  delete session;
}
