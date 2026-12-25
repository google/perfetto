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

#include "src/trace_processor/native_http_client.h"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/base/build_config.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/trace_processor/io.h"

#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX_BUT_NOT_QNX) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_MAC) ||               \
    PERFETTO_BUILDFLAG(PERFETTO_OS_FREEBSD)
#include <dlfcn.h>
#define PERFETTO_HAS_DLOPEN_CURL() 1
#else
#define PERFETTO_HAS_DLOPEN_CURL() 0
#endif

#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX_BUT_NOT_QNX) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID) ||           \
    PERFETTO_BUILDFLAG(PERFETTO_OS_MAC) ||               \
    PERFETTO_BUILDFLAG(PERFETTO_OS_FREEBSD) ||           \
    PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/pipe.h"
#include "perfetto/ext/base/subprocess.h"
#define PERFETTO_HAS_CURL_SUBPROCESS() 1
#else
#define PERFETTO_HAS_CURL_SUBPROCESS() 0
#endif

namespace perfetto::trace_processor {
namespace {

#if PERFETTO_HAS_DLOPEN_CURL() || PERFETTO_HAS_CURL_SUBPROCESS()
void ParseHeaderLine(std::string_view raw, io::HttpResponse* response) {
  std::string line = base::TrimWhitespace(std::string(raw));
  if (line.empty()) {
    return;
  }
  // A new HTTP status line (e.g. after a 302 redirect) resets headers so only
  // the final response's headers are kept.
  if (base::StartsWith(line, "HTTP/")) {
    response->headers.clear();
    size_t sp1 = line.find(' ');
    if (sp1 != std::string::npos) {
      size_t start = line.find_first_not_of(' ', sp1);
      if (start != std::string::npos) {
        size_t sp2 = line.find(' ', start);
        if (auto code = base::StringToInt32(line.substr(start, sp2 - start))) {
          response->status_code = *code;
        }
      }
    }
    return;
  }
  size_t colon = line.find(':');
  if (colon == std::string::npos) {
    return;
  }
  std::string key = base::TrimWhitespace(line.substr(0, colon));
  std::string val = base::TrimWhitespace(line.substr(colon + 1));
  if (!key.empty()) {
    response->headers.emplace_back(std::move(key), std::move(val));
  }
}
#endif

#if PERFETTO_HAS_DLOPEN_CURL()

// Stable libcurl ABI constants (unchanged since libcurl 7.x / 8.x).
struct CurlSlist;
using CurlEasy = void;
constexpr int kCurlOptWriteData = 10001;
constexpr int kCurlOptUrl = 10002;
constexpr int kCurlOptHttpHeader = 10023;
constexpr int kCurlOptHeaderData = 10029;
constexpr int kCurlOptFollowLocation = 52;
constexpr int kCurlOptNoSignal = 99;
constexpr int kCurlOptProtocols = 181;
constexpr int kCurlOptRedirProtocols = 182;
constexpr int kCurlOptWriteFunction = 20011;
constexpr int kCurlOptHeaderFunction = 20079;
constexpr long kCurlProtoHttpHttps = (1L << 0) | (1L << 1);

struct LibCurlApi {
  CurlEasy* (*easy_init)() = nullptr;
  void (*easy_cleanup)(CurlEasy*) = nullptr;
  void (*easy_reset)(CurlEasy*) = nullptr;
  int (*easy_setopt)(CurlEasy*, int, ...) = nullptr;
  int (*easy_perform)(CurlEasy*) = nullptr;
  const char* (*easy_strerror)(int) = nullptr;
  CurlSlist* (*slist_append)(CurlSlist*, const char*) = nullptr;
  void (*slist_free_all)(CurlSlist*) = nullptr;
  int (*global_init)(long) = nullptr;

  bool Load() {
    static constexpr const char* kCandidates[] = {
#if PERFETTO_BUILDFLAG(PERFETTO_OS_MAC)
        "/usr/lib/libcurl.4.dylib",
        "libcurl.4.dylib",
        "libcurl.dylib",
#else
        "libcurl.so.4",
        "libcurl-gnutls.so.4",
        "libcurl-nss.so.4",
        "libcurl.so",
#endif
    };
    void* handle = nullptr;
    for (const char* name : kCandidates) {
      handle = dlopen(name, RTLD_NOW | RTLD_LOCAL);
      if (handle) {
        break;
      }
    }
    if (!handle) {
      return false;
    }
    auto load_sym = [&](auto* out, const char* sym) {
      *out = reinterpret_cast<std::remove_reference_t<decltype(*out)>>(
          dlsym(handle, sym));
      return *out != nullptr;
    };
    bool loaded = load_sym(&easy_init, "curl_easy_init") &&
                  load_sym(&easy_cleanup, "curl_easy_cleanup") &&
                  load_sym(&easy_reset, "curl_easy_reset") &&
                  load_sym(&easy_setopt, "curl_easy_setopt") &&
                  load_sym(&easy_perform, "curl_easy_perform") &&
                  load_sym(&easy_strerror, "curl_easy_strerror") &&
                  load_sym(&slist_append, "curl_slist_append") &&
                  load_sym(&slist_free_all, "curl_slist_free_all") &&
                  load_sym(&global_init, "curl_global_init");
    if (!loaded) {
      dlclose(handle);
      return false;
    }
    global_init(3 /* CURL_GLOBAL_ALL */);
    return true;
  }
};

size_t CurlWriteCallback(char* ptr, size_t size, size_t nmemb, void* userdata) {
  size_t total = size * nmemb;
  static_cast<std::string*>(userdata)->append(ptr, total);
  return total;
}

size_t CurlHeaderCallback(char* ptr,
                          size_t size,
                          size_t nmemb,
                          void* userdata) {
  size_t total = size * nmemb;
  ParseHeaderLine(std::string_view(ptr, total),
                  static_cast<io::HttpResponse*>(userdata));
  return total;
}

// Persistent libcurl handle reusing TCP/TLS/HTTP2 connections across sequential
// Range requests.
class DlopenCurlHttpClient final : public io::HttpClient {
 public:
  explicit DlopenCurlHttpClient(LibCurlApi api)
      : api_(api), easy_(api_.easy_init()) {}
  ~DlopenCurlHttpClient() override {
    if (easy_) {
      api_.easy_cleanup(easy_);
    }
  }

  bool ok() const { return easy_ != nullptr; }

  base::Status Send(const io::HttpRequest& request,
                    io::HttpResponse* response) override {
    std::lock_guard<std::mutex> lock(mutex_);
    *response = {};

    api_.easy_reset(easy_);
    api_.easy_setopt(easy_, kCurlOptUrl, request.url.c_str());
    api_.easy_setopt(easy_, kCurlOptFollowLocation, 1L);
    api_.easy_setopt(easy_, kCurlOptNoSignal, 1L);
    api_.easy_setopt(easy_, kCurlOptProtocols, kCurlProtoHttpHttps);
    api_.easy_setopt(easy_, kCurlOptRedirProtocols, kCurlProtoHttpHttps);
    api_.easy_setopt(easy_, kCurlOptWriteFunction, &CurlWriteCallback);
    api_.easy_setopt(easy_, kCurlOptWriteData, &response->body);
    api_.easy_setopt(easy_, kCurlOptHeaderFunction, &CurlHeaderCallback);
    api_.easy_setopt(easy_, kCurlOptHeaderData, response);

    CurlSlist* hdrs = nullptr;
    for (const auto& kv : request.headers) {
      std::string line = kv.first + ": " + kv.second;
      hdrs = api_.slist_append(hdrs, line.c_str());
    }
    if (hdrs) {
      api_.easy_setopt(easy_, kCurlOptHttpHeader, hdrs);
    }

    int rc = api_.easy_perform(easy_);
    if (hdrs) {
      api_.slist_free_all(hdrs);
    }
    if (rc != 0) {
      return base::ErrStatus("HTTP request failed for '%s': %s",
                             request.url.c_str(), api_.easy_strerror(rc));
    }
    return base::OkStatus();
  }

 private:
  LibCurlApi api_;
  std::mutex mutex_;
  CurlEasy* easy_ = nullptr;
};

#endif  // PERFETTO_HAS_DLOPEN_CURL()

#if PERFETTO_HAS_CURL_SUBPROCESS()

class CurlSubprocessHttpClient final : public io::HttpClient {
 public:
  base::Status Send(const io::HttpRequest& request,
                    io::HttpResponse* response) override {
    *response = {};

    base::Pipe err = base::Pipe::Create();
    base::Subprocess curl;
    curl.args.exec_cmd = {
        "curl",    "--disable",   "--globoff",     "-L",          "-sS", "-i",
        "--proto", "=http,https", "--proto-redir", "=http,https",
    };
    for (const auto& kv : request.headers) {
      curl.args.exec_cmd.push_back("-H");
      curl.args.exec_cmd.push_back(kv.first + ": " + kv.second);
    }
    curl.args.exec_cmd.push_back("--url");
    curl.args.exec_cmd.push_back(request.url);
    curl.args.stdin_mode = base::Subprocess::InputMode::kDevNull;
    curl.args.stdout_mode = base::Subprocess::OutputMode::kBuffer;
    curl.args.stderr_mode = base::Subprocess::OutputMode::kFd;
    curl.args.out_fd = std::move(err.wr);

    bool ok = curl.Call();
    std::string stderr_text;
    base::ReadPlatformHandle(*err.rd, &stderr_text);
    if (!ok) {
      std::string detail = base::TrimWhitespace(stderr_text);
      return base::ErrStatus("HTTP request failed for '%s': %s",
                             request.url.c_str(),
                             detail.empty() ? "curl failed" : detail.c_str());
    }

    // Parse one or more HTTP response header blocks (1xx informational, proxy
    // CONNECT, or -L redirects) followed by the final response body.
    std::string_view out = curl.output();
    size_t pos = 0;
    while (pos < out.size() && out.substr(pos, 5) == "HTTP/") {
      size_t sep = out.find("\r\n\r\n", pos);
      size_t sep_len = 4;
      if (sep == std::string_view::npos) {
        sep = out.find("\n\n", pos);
        sep_len = 2;
      }
      if (sep == std::string_view::npos) {
        break;
      }
      std::string_view hdr_block = out.substr(pos, sep - pos);
      for (size_t lpos = 0; lpos < hdr_block.size();) {
        size_t nl = hdr_block.find('\n', lpos);
        size_t len =
            nl == std::string_view::npos ? hdr_block.size() - lpos : nl - lpos;
        ParseHeaderLine(hdr_block.substr(lpos, len), response);
        lpos = nl == std::string_view::npos ? hdr_block.size() : nl + 1;
      }
      pos = sep + sep_len;
      bool expect_more_headers =
          (response->status_code >= 100 && response->status_code < 200) ||
          (response->status_code >= 300 && response->status_code < 400);
      if (!expect_more_headers && out.substr(pos, 5) != "HTTP/") {
        break;
      }
    }
    response->body.assign(out.data() + pos, out.size() - pos);
    return base::OkStatus();
  }
};

#endif  // PERFETTO_HAS_CURL_SUBPROCESS()

}  // namespace

io::HttpClient* CreateNativeHttpClient() {
  static io::HttpClient* client = []() -> io::HttpClient* {
#if PERFETTO_HAS_DLOPEN_CURL()
    LibCurlApi libcurl;
    if (libcurl.Load()) {
      auto* c = new DlopenCurlHttpClient(libcurl);
      if (c->ok()) {
        return c;
      }
      delete c;
    }
#endif
#if PERFETTO_HAS_CURL_SUBPROCESS()
    return new CurlSubprocessHttpClient();
#else
    return nullptr;
#endif
  }();
  return client;
}

}  // namespace perfetto::trace_processor
