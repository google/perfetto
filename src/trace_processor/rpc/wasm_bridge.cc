/*
 * Copyright (C) 2018 The Android Open Source Project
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

#include <emscripten/emscripten.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <utility>

#include "perfetto/base/compiler.h"
#include "perfetto/base/status.h"
#include "perfetto/trace_processor/basic_types.h"
#include "perfetto/trace_processor/io.h"
#include "perfetto/trace_processor/trace_processor.h"
#include "src/trace_processor/rpc/rpc.h"

namespace perfetto::trace_processor {

namespace {

// Bracket notation prevents Emscripten's --closure 1 from mangling host keys.
EM_JS(int, perfetto_opfs_available, (), {
  const h = globalThis['__perfettoHost'];
  return (h && h['opfsAvailable']()) ? 1 : 0;
});

EM_JS(int, perfetto_opfs_read, (double offset, void* dst, uint32_t len), {
  const h = globalThis['__perfettoHost'];
  return h ? h['opfsRead'](offset, dst, len) : -1;
});

EM_JS(int,
      perfetto_opfs_write,
      (double offset, const void* src, uint32_t len),
      {
        const h = globalThis['__perfettoHost'];
        return h ? h['opfsWrite'](offset, src, len) : -1;
      });

EM_JS(int, perfetto_opfs_truncate, (double size), {
  const h = globalThis['__perfettoHost'];
  return h ? h['opfsTruncate'](size) : -1;
});

EM_JS(double, perfetto_opfs_get_size, (), {
  const h = globalThis['__perfettoHost'];
  return h ? h['opfsGetSize']() : -1;
});

EM_JS(int, perfetto_opfs_flush, (), {
  const h = globalThis['__perfettoHost'];
  return h ? h['opfsFlush']() : -1;
});

EM_JS(int,
      perfetto_http_send,
      (const char* url,
       uint32_t url_len,
       const char* range,
       uint32_t range_len,
       void* resp_ctx),
      {
        const h = globalThis['__perfettoHost'];
        return h ? h['httpSend'](url, url_len, range, range_len, resp_ctx) : 0;
      });

EM_JS(double, perfetto_blob_size, (const char* path, uint32_t path_len), {
  const h = globalThis['__perfettoHost'];
  return h ? h['blobSize'](path, path_len) : -1;
});

EM_JS(int,
      perfetto_blob_read,
      (const char* path,
       uint32_t path_len,
       double offset,
       void* dst,
       uint32_t len),
      {
        const h = globalThis['__perfettoHost'];
        return h ? h['blobRead'](path, path_len, offset, dst, len) : -1;
      });

struct HttpAllocCtx {
  io::HttpResponse* response = nullptr;
  uint32_t content_range_len = 0;
};

class WasmHttpClient final : public io::HttpClient {
 public:
  base::Status Send(const io::HttpRequest& request,
                    io::HttpResponse* response) override {
    *response = {};
    const char* range_ptr = nullptr;
    uint32_t range_len = 0;
    for (const auto& kv : request.headers) {
      if (kv.first == "Range" || kv.first == "range") {
        range_ptr = kv.second.data();
        range_len = static_cast<uint32_t>(kv.second.size());
        break;
      }
    }
    HttpAllocCtx ctx{response, 0};
    if (!perfetto_http_send(request.url.data(),
                            static_cast<uint32_t>(request.url.size()),
                            range_ptr, range_len, &ctx)) {
      return base::ErrStatus("WASM HTTP request failed for '%s'",
                             request.url.c_str());
    }
    if (ctx.content_range_len > 0 &&
        ctx.content_range_len <= response->body.size()) {
      size_t body_len = response->body.size() - ctx.content_range_len;
      response->headers.emplace_back("Content-Range",
                                     response->body.substr(body_len));
      response->body.resize(body_len);
    }
    return base::OkStatus();
  }
};

class WasmBlobFile final : public io::File {
 public:
  WasmBlobFile(std::string path, uint64_t size)
      : path_(std::move(path)), size_(size) {}

  base::Status ReadAt(uint64_t offset,
                      void* data,
                      size_t size,
                      size_t* bytes_read) override {
    if (offset >= size_ || size == 0) {
      *bytes_read = 0;
      return base::OkStatus();
    }
    auto to_read =
        static_cast<uint32_t>(std::min<uint64_t>(size, size_ - offset));
    int n =
        perfetto_blob_read(path_.data(), static_cast<uint32_t>(path_.size()),
                           static_cast<double>(offset), data, to_read);
    if (n < 0) {
      return base::ErrStatus("Failed to read browser file '%s'", path_.c_str());
    }
    *bytes_read = static_cast<size_t>(n);
    return base::OkStatus();
  }

  base::Status GetSize(uint64_t* size) override {
    *size = size_;
    return base::OkStatus();
  }

  base::Status WriteAt(uint64_t, const void*, size_t) override {
    return base::ErrStatus("Browser Blob file is read-only");
  }
  base::Status Truncate(uint64_t) override {
    return base::ErrStatus("Browser Blob file is read-only");
  }
  base::Status Flush() override { return base::OkStatus(); }

 private:
  std::string path_;
  uint64_t size_;
};

class WasmOpfsFile final : public io::File {
 public:
  explicit WasmOpfsFile(bool* in_use) : in_use_(in_use) {
    *in_use_ = true;
    perfetto_opfs_truncate(0);
  }

  ~WasmOpfsFile() override {
    perfetto_opfs_truncate(0);
    *in_use_ = false;
  }

  base::Status ReadAt(uint64_t offset,
                      void* data,
                      size_t size,
                      size_t* bytes_read) override {
    auto* dst = static_cast<uint8_t*>(data);
    size_t total = 0;
    while (total < size) {
      uint32_t chunk =
          static_cast<uint32_t>(std::min<size_t>(size - total, 16u << 20));
      int n = perfetto_opfs_read(static_cast<double>(offset + total),
                                 dst + total, chunk);
      if (n < 0) {
        return base::ErrStatus("OPFS ReadAt failed");
      }
      total += static_cast<size_t>(n);
      if (static_cast<uint32_t>(n) < chunk) {
        break;
      }
    }
    *bytes_read = total;
    return base::OkStatus();
  }

  base::Status WriteAt(uint64_t offset,
                       const void* data,
                       size_t size) override {
    const auto* src = static_cast<const uint8_t*>(data);
    size_t total = 0;
    while (total < size) {
      uint32_t chunk =
          static_cast<uint32_t>(std::min<size_t>(size - total, 16u << 20));
      int n = perfetto_opfs_write(static_cast<double>(offset + total),
                                  src + total, chunk);
      if (n < 0 || static_cast<uint32_t>(n) != chunk) {
        return base::ErrStatus("OPFS WriteAt failed");
      }
      total += static_cast<size_t>(n);
    }
    return base::OkStatus();
  }

  base::Status Truncate(uint64_t size) override {
    if (perfetto_opfs_truncate(static_cast<double>(size)) != 0) {
      return base::ErrStatus("OPFS Truncate failed");
    }
    return base::OkStatus();
  }

  base::Status GetSize(uint64_t* size) override {
    double sz = perfetto_opfs_get_size();
    if (sz < 0) {
      return base::ErrStatus("OPFS GetSize failed");
    }
    *size = static_cast<uint64_t>(sz);
    return base::OkStatus();
  }

  base::Status Flush() override {
    if (perfetto_opfs_flush() != 0) {
      return base::ErrStatus("OPFS Flush failed");
    }
    return base::OkStatus();
  }

 private:
  bool* in_use_;
};

class WasmFileSystem final : public io::FileSystem {
 public:
  base::Status OpenFile(const std::string& path,
                        const io::FileOpenOptions& options,
                        std::unique_ptr<io::File>* file) override {
    if (options.access == io::FileAccess::kReadOnly) {
      double sz =
          perfetto_blob_size(path.data(), static_cast<uint32_t>(path.size()));
      if (sz >= 0) {
        file->reset(new WasmBlobFile(path, static_cast<uint64_t>(sz)));
        return base::OkStatus();
      }
    }
    return base::ErrStatus("Named file I/O is not supported on WASM");
  }

  base::Status DeleteFile(const std::string&) override {
    return base::ErrStatus("Named file I/O is not supported on WASM");
  }

  base::Status FileExists(const std::string&, bool*) override {
    return base::ErrStatus("Named file I/O is not supported on WASM");
  }

  base::Status CreateTempFile(std::unique_ptr<io::File>* file) override {
    if (!perfetto_opfs_available()) {
      return base::ErrStatus("OPFS temporary file is not available");
    }
    if (temp_in_use_) {
      return base::ErrStatus("OPFS temporary file is already in use");
    }
    file->reset(new WasmOpfsFile(&temp_in_use_));
    return base::OkStatus();
  }

 private:
  bool temp_in_use_ = false;
};

class WasmPlatform final : public TraceProcessor::PlatformInterface {
 public:
  io::FileSystem* GetFileSystem() override { return &fs_; }
  io::HttpClient* GetHttpClient() override { return &http_; }

 private:
  WasmFileSystem fs_;
  WasmHttpClient http_;
};

using RpcResponseFn = void(const void*, uint32_t);

WasmPlatform* g_wasm_platform;
Rpc* g_trace_processor_rpc;
Rpc::Stream* g_rpc_stream;
Rpc::RequestHandle* g_pending_request;

uint32_t g_max_write_size;

PERFETTO_NO_INLINE void OutOfMemoryHandler() {
  fprintf(stderr, "\nCannot enlarge memory\n");
  abort();
}

}  // namespace

// +---------------------------------------------------------------------------+
// | Exported functions called by the JS/TS running in the worker.             |
// +---------------------------------------------------------------------------+
extern "C" {

// Returns the address JS must write the first request into.
uint8_t* EMSCRIPTEN_KEEPALIVE
trace_processor_rpc_init(RpcResponseFn* RpcResponseFn, uint32_t);
uint8_t* trace_processor_rpc_init(RpcResponseFn* resp_function,
                                  uint32_t max_write_size) {
  // Usually OOMs manifest as a failure in dlmalloc() -> sbrk() ->
  //_emscripten_resize_heap() which aborts itself. However in some rare cases
  // sbrk() can fail outside of _emscripten_resize_heap and just return null.
  // When that happens, just abort with the same message that
  // _emscripten_resize_heap uses, so error_dialog.ts shows a OOM message.
  std::set_new_handler(&OutOfMemoryHandler);

  g_wasm_platform = new WasmPlatform();
  g_trace_processor_rpc =
      new Rpc(nullptr, false, Config(), g_wasm_platform, {});

  // |resp_function| is a JS-bound function passed by wasm_bridge.ts. It will
  // call back into JavaScript. There the JS code will copy the passed
  // buffer with the response (a proto-encoded TraceProcessorRpc message) and
  // postMessage() it to the controller. See the comment in wasm_bridge.ts for
  // an overview of the JS<>Wasm callstack.
  g_rpc_stream = new Rpc::Stream(*g_trace_processor_rpc, resp_function);

  g_max_write_size = max_write_size;
  g_pending_request =
      new Rpc::RequestHandle(g_rpc_stream->BeginRequest(g_max_write_size));
  return g_pending_request->data();
}

// Returning the next address rather than taking one keeps this to a single
// JS->Wasm call per request: JS knows where to write before it knows the size.
uint8_t* EMSCRIPTEN_KEEPALIVE trace_processor_on_rpc_request(uint32_t);
uint8_t* trace_processor_on_rpc_request(uint32_t size) {
  g_pending_request->EndRequest(size);
  *g_pending_request = g_rpc_stream->BeginRequest(g_max_write_size);
  return g_pending_request->data();
}

uint8_t* EMSCRIPTEN_KEEPALIVE
trace_processor_wasm_http_alloc_body(void* resp_ctx,
                                     int32_t status_code,
                                     uint32_t body_len,
                                     uint32_t cr_len);
uint8_t* trace_processor_wasm_http_alloc_body(void* resp_ctx,
                                              int32_t status_code,
                                              uint32_t body_len,
                                              uint32_t cr_len) {
  auto* ctx = static_cast<HttpAllocCtx*>(resp_ctx);
  ctx->response->status_code = status_code;
  ctx->content_range_len = cr_len;
  ctx->response->body.resize(static_cast<size_t>(body_len) + cr_len);
  return ctx->response->body.empty()
             ? nullptr
             : reinterpret_cast<uint8_t*>(ctx->response->body.data());
}

}  // extern "C"
}  // namespace perfetto::trace_processor

int main(int, char**) {
  // This is unused but is needed for the following reasons:
  // - We need the callMain() Emscripten JS helper function for traceconv (but
  //   not for trace_processor).
  // - Newer versions of emscripten require that callMain is explicitly exported
  //   via EXPORTED_RUNTIME_METHODS = ['callMain'].
  // - We have one set of EXPORTED_RUNTIME_METHODS for both
  //   trace_processor.wasm (which does not need a main()) and traceconv (which
  //   does).
  // - Without this main(), the Wasm bootstrap code will cause a JS error at
  //   runtime when trying to load trace_processor.js.
  return 0;
}
