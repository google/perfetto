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

#include "src/trace_processor/rpc/unixd.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "perfetto/base/build_config.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/proc_utils.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/ctrl_c_handler.h"
#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/lock_free_task_runner.h"
#include "perfetto/ext/base/unix_socket.h"
#include "perfetto/ext/base/utils.h"
#include "src/trace_processor/rpc/rpc.h"
#include "src/trace_processor/rpc/rpc_executor.h"
#include "src/trace_processor/rpc/session_lifecycle.h"
#include "src/trace_processor/rpc/session_paths.h"

#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX) ||   \
    PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_FREEBSD) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_APPLE)
#define PERFETTO_TP_UNIXD_POSIX() 1
#include <unistd.h>
#else
#define PERFETTO_TP_UNIXD_POSIX() 0
#endif

#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
#include <process.h>  // _exit()
#endif

// base::InstallCtrlCHandler only does anything on POSIX and Windows.
#if PERFETTO_TP_UNIXD_POSIX() || PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
#define PERFETTO_TP_UNIXD_CTRL_C() 1
#else
#define PERFETTO_TP_UNIXD_CTRL_C() 0
#endif

namespace perfetto::trace_processor {
namespace {

// Wraps |value| in single quotes if it contains characters that aren't safe to
// leave bare in a shell word, so the startup record stays cut-and-pasteable.
std::string ShellQuoteIfNeeded(const std::string& value) {
  bool needs_quote = value.empty();
  for (char c : value) {
    bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || c == '/' || c == '.' || c == '_' ||
                c == '-' || c == '\\' || c == ':';
    if (!safe) {
      needs_quote = true;
      break;
    }
  }
  if (!needs_quote)
    return value;
  std::string out = "'";
  for (char c : value) {
    if (c == '\'')
      out += "'\\''";
    else
      out += c;
  }
  out += '\'';
  return out;
}

// Prints the one-line, machine-parseable startup record to |f|.
void PrintStartupRecord(FILE* f,
                        int pid,
                        const std::string& session,
                        const std::string& socket_path,
                        uint32_t idle_timeout_ms) {
  std::string idle_timeout =
      idle_timeout_ms == 0 ? "never" : std::to_string(idle_timeout_ms) + "ms";
  fprintf(f,
          "perfetto-session pid=%d session=%s socket-path=%s idle-timeout=%s\n",
          pid, ShellQuoteIfNeeded(session).c_str(),
          ShellQuoteIfNeeded(socket_path).c_str(), idle_timeout.c_str());
  fflush(f);
}

class UnixRpcServer : public base::UnixSocket::EventListener {
 public:
  UnixRpcServer(Rpc& rpc, UnixServerArgs args)
      : rpc_(rpc), args_(std::move(args)) {}

  base::Status Run();

  // base::UnixSocket::EventListener implementation.
  void OnNewIncomingConnection(
      base::UnixSocket*,
      std::unique_ptr<base::UnixSocket> new_conn) override;
  void OnDisconnect(base::UnixSocket* self) override;
  void OnDataAvailable(base::UnixSocket* self) override;

 private:
  struct ClientConn {
    std::unique_ptr<base::UnixSocket> sock;
    // Framing state for this client. Kept per connection so that a peer that
    // disconnects mid-message cannot leave a partial frame in another's.
    std::unique_ptr<Rpc::Stream> stream;
  };

  ClientConn* FindConn(base::UnixSocket* self);
  void Shutdown();
  // Busy while requests are queued or running; activity whenever bytes
  // arrive or a request ends.
  void UpdateReaper();
  void OnStreamReleased(Rpc::Stream* stream);

  Rpc& rpc_;
  UnixServerArgs args_;
  std::string pid_path_;
  base::MaybeLockFreeTaskRunner task_runner_;
  std::unique_ptr<base::UnixSocket> listen_sock_;
  std::vector<std::unique_ptr<ClientConn>> clients_;
  // Streams of clients gone, kept until the execution thread is done with
  // them (OnStreamReleased()).
  std::vector<std::unique_ptr<Rpc::Stream>> closing_;
  std::unique_ptr<IdleReaper> reaper_;
  // Runs the requests. Last, so it's destroyed first: it uses the streams and
  // posts to the task runner.
  std::unique_ptr<RpcExecutor> executor_;
};

// Writes the current pid to |pid_path| so `server kill` can stop the server by
// pid. Best-effort.
void WritePidFile(const std::string& pid_path, int pid) {
  if (FILE* f = fopen(pid_path.c_str(), "w")) {
    fprintf(f, "%d", pid);
    fclose(f);
  }
}

#if PERFETTO_TP_UNIXD_CTRL_C()
// Set so the Ctrl-C handler can clean up on exit. Only ever point at strings
// that outlive the handler (the server's socket and pid-file paths).
const char* g_socket_path_for_signal = nullptr;
const char* g_pid_path_for_signal = nullptr;

// Removes the socket + pid file and exits. Runs in a signal handler on POSIX,
// so it must stay async-signal-safe: base::Unlink()/_exit() are, remove()
// isn't.
[[noreturn]] void HandleTermSignal(int /*signal*/) {
  if (g_socket_path_for_signal)
    base::Unlink(g_socket_path_for_signal);
  if (g_pid_path_for_signal)
    base::Unlink(g_pid_path_for_signal);
  _exit(0);
}
#endif  // PERFETTO_TP_UNIXD_CTRL_C()

base::Status UnixRpcServer::Run() {
  if (args_.daemonize && !PERFETTO_TP_UNIXD_POSIX()) {
    return base::ErrStatus("--daemonize is not supported on this platform yet");
  }

#if PERFETTO_TP_UNIXD_CTRL_C()
  // Install *before* binding: a SIGTERM/SIGINT in the window after the socket
  // exists would otherwise terminate us without unlinking it, leaking the file.
  // Unlinking a not-yet-bound path is harmless; the pid path is registered the
  // same way below.
  g_socket_path_for_signal = args_.socket_path.c_str();
  base::InstallCtrlCHandler(&HandleTermSignal);
#endif

  // Clean up a socket left behind by a previous server. If something still
  // accepts a connection there, refuse to clobber it.
  if (base::FileExists(args_.socket_path)) {
    auto probe = base::UnixSocketRaw::CreateMayFail(base::SockFamily::kUnix,
                                                    base::SockType::kStream);
    if (probe && probe.Connect(args_.socket_path)) {
      return base::ErrStatus(
          "A live session already holds %s. Pick another --name/--path or stop "
          "the existing server.",
          args_.socket_path.c_str());
    }
    remove(args_.socket_path.c_str());
  }

  // Bind the listening socket up-front (before any optional fork) so that, when
  // daemonizing, the parent only prints the startup record once the socket is
  // actually bound.
  auto raw = base::UnixSocketRaw::CreateMayFail(base::SockFamily::kUnix,
                                                base::SockType::kStream);
  if (!raw || !raw.Bind(args_.socket_path) || !raw.Listen()) {
    return base::ErrStatus("Failed to bind session socket at %s",
                           args_.socket_path.c_str());
  }

  bool printed_record = false;
#if PERFETTO_TP_UNIXD_POSIX()
  if (args_.daemonize) {
    // base::Daemonize forks: the parent prints the record via the callback and
    // exits; the child detaches and keeps serving. The socket is already bound,
    // so the printed record is accurate.
    const UnixServerArgs& args = args_;
    base::Daemonize([&args](pid_t pid) -> int {
      PrintStartupRecord(stdout, pid, args.session_name, args.socket_path,
                         args.idle_timeout_ms);
      return 0;
    });
    printed_record = true;
  }
#endif
  if (!printed_record) {
    PrintStartupRecord(stdout, static_cast<int>(base::GetProcessId()),
                       args_.session_name, args_.socket_path,
                       args_.idle_timeout_ms);
    if (!args_.quiet) {
      fprintf(stderr,
              "[unix] Serving warm session '%s'. Query it with:\n"
              "  trace_processor_shell query --remote %s \"SELECT ...\"\n"
              "Stop it with Ctrl-C, or: "
              "trace_processor_shell server kill %s\n",
              args_.session_name.c_str(), args_.session_name.c_str(),
              args_.session_name.c_str());
    }
  }

  // Record our pid next to the socket so `server kill` can stop us. This
  // runs in the serving process (the child, when daemonized), so the pid
  // matches the one printed in the startup record.
  pid_path_ = args_.socket_path + session::kPidFileSuffix;
#if PERFETTO_TP_UNIXD_CTRL_C()
  // Register the pid path before creating the file, like the socket above, so
  // a SIGTERM in the gap still unlinks it instead of leaking it.
  g_pid_path_for_signal = pid_path_.c_str();
#endif
  WritePidFile(pid_path_, static_cast<int>(base::GetProcessId()));

  listen_sock_ = base::UnixSocket::Listen(raw.ReleaseFd(), this, &task_runner_,
                                          base::SockFamily::kUnix,
                                          base::SockType::kStream);
  if (!listen_sock_ || !listen_sock_->is_listening()) {
    return base::ErrStatus("Failed to listen on session socket at %s",
                           args_.socket_path.c_str());
  }

  // Started only now: a fork, as --daemonize does above, keeps only the thread
  // that called it.
  executor_ = std::make_unique<RpcExecutor>(
      rpc_, &task_runner_, [this] { UpdateReaper(); },
      [this](Rpc::Stream* stream) { OnStreamReleased(stream); });

  reaper_ =
      std::make_unique<IdleReaper>(&task_runner_, args_.idle_timeout_ms,
                                   args_.idle_start, [this] { Shutdown(); });
  reaper_->Start();

  task_runner_.Run();

  // No drain task runs any more. Disconnect every stream, which wakes a send
  // waiting for room in its outbox, then stop the execution thread before
  // anything it uses goes away.
  for (auto& conn : clients_)
    conn->stream->Disconnect();
  for (auto& stream : closing_)
    stream->Disconnect();
  executor_->Stop();

  remove(args_.socket_path.c_str());
  remove(pid_path_.c_str());
  return base::OkStatus();
}

void UnixRpcServer::Shutdown() {
  remove(args_.socket_path.c_str());
  remove(pid_path_.c_str());
  task_runner_.Quit();
}

void UnixRpcServer::OnNewIncomingConnection(
    base::UnixSocket*,
    std::unique_ptr<base::UnixSocket> new_conn) {
  auto conn = std::make_unique<ClientConn>();
  base::UnixSocket* sock = new_conn.get();
  conn->sock = std::move(new_conn);
  conn->stream = std::make_unique<Rpc::Stream>(
      rpc_,
      [sock](const void* resp, uint32_t resp_len) {
        if (resp == nullptr) {
          sock->Shutdown(/*notify=*/false);
          return;
        }
        sock->Send(resp, resp_len);
      },
      &task_runner_, /*request_done_fn=*/nullptr, executor_.get());
  clients_.push_back(std::move(conn));
}

void UnixRpcServer::OnDisconnect(base::UnixSocket* self) {
  for (auto it = clients_.begin(); it != clients_.end(); ++it) {
    if ((*it)->sock.get() != self)
      continue;
    std::unique_ptr<ClientConn> conn = std::move(*it);
    clients_.erase(it);
    // Nothing is written to the socket any more, so it goes now, with its fd.
    // The stream waits until the execution thread is done with it: its
    // queued requests still run, and their responses are dropped.
    conn->stream->Disconnect();
    executor_->Release(conn->stream.get());
    closing_.push_back(std::move(conn->stream));
    return;
  }
}

void UnixRpcServer::OnStreamReleased(Rpc::Stream* stream) {
  for (auto it = closing_.begin(); it != closing_.end(); ++it) {
    if (it->get() == stream) {
      closing_.erase(it);
      return;
    }
  }
}

UnixRpcServer::ClientConn* UnixRpcServer::FindConn(base::UnixSocket* self) {
  for (auto& c : clients_) {
    if (c->sock.get() == self)
      return c.get();
  }
  return nullptr;
}

void UnixRpcServer::OnDataAvailable(base::UnixSocket* self) {
  ClientConn* conn = FindConn(self);
  if (!conn)
    return;

  // Read straight into this connection's stream, which queues whatever
  // messages complete for the execution thread. The stream keeps the framing
  // state, so a peer that stops mid-message holds up only itself.
  for (;;) {
    constexpr size_t kReadSize = 4096;
    Rpc::RequestHandle req = conn->stream->BeginRequest(kReadSize);
    size_t rx_bytes = self->Receive(req.data(), req.size());
    req.EndRequest(rx_bytes);
    if (rx_bytes == 0)
      break;
  }
  UpdateReaper();
}

void UnixRpcServer::UpdateReaper() {
  if (!reaper_)
    return;
  reaper_->set_query_in_flight(executor_->pending() > 0);
  reaper_->OnActivity();
}

}  // namespace

base::Status RunUnixRpcServer(Rpc& rpc, const UnixServerArgs& args) {
  UnixRpcServer server(rpc, args);
  return server.Run();
}

}  // namespace perfetto::trace_processor
