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

#ifndef INCLUDE_PERFETTO_TRACE_PROCESSOR_IO_H_
#define INCLUDE_PERFETTO_TRACE_PROCESSOR_IO_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/export.h"
#include "perfetto/base/status.h"
#include "perfetto/trace_processor/trace_blob.h"

namespace perfetto::trace_processor::io {

// A synchronous random-access byte reader. Each instance is used from a single
// thread and implementations do not need to support concurrent calls.
class PERFETTO_EXPORT_COMPONENT RandomAccessReader {
 public:
  RandomAccessReader();
  virtual ~RandomAccessReader();

  RandomAccessReader(const RandomAccessReader&) = delete;
  RandomAccessReader& operator=(const RandomAccessReader&) = delete;

  // Reads up to |size| bytes starting at |offset|. A short read indicates EOF.
  virtual base::Status ReadAt(uint64_t offset,
                              void* data,
                              size_t size,
                              size_t* bytes_read) = 0;

  // Reads exactly |size| bytes starting at |offset|, looping over short reads
  // and returning an error on premature EOF.
  base::Status ReadExact(uint64_t offset, void* data, size_t size);

  virtual base::Status GetSize(uint64_t* size) = 0;

  // Optionally returns a zero-copy TraceBlob covering the full contents, or
  // std::nullopt if unsupported.
  virtual std::optional<TraceBlob> TryMapWholeFile();
};

// A synchronous random-access file. Each instance is used from a single thread
// and implementations do not need to support concurrent calls.
class PERFETTO_EXPORT_COMPONENT File : public RandomAccessReader {
 public:
  File();
  ~File() override;

  File(const File&) = delete;
  File& operator=(const File&) = delete;

  // Writes all |size| bytes starting at |offset|.
  virtual base::Status WriteAt(uint64_t offset,
                               const void* data,
                               size_t size) = 0;

  virtual base::Status Truncate(uint64_t size) = 0;
  virtual base::Status Flush() = 0;
};

struct HttpRequest {
  std::string url;
  std::vector<std::pair<std::string, std::string>> headers;
};

struct HttpResponse {
  int status_code = 0;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
};

// A synchronous HTTP client used for single-threaded sequential requests.
class PERFETTO_EXPORT_COMPONENT HttpClient {
 public:
  HttpClient();
  virtual ~HttpClient();

  HttpClient(const HttpClient&) = delete;
  HttpClient& operator=(const HttpClient&) = delete;

  virtual base::Status Send(const HttpRequest& request,
                            HttpResponse* response) = 0;
};

enum class FileAccess {
  kReadOnly,
  kWriteOnly,
  kReadWrite,
};

struct FileOpenOptions {
  FileAccess access = FileAccess::kReadOnly;
  bool create = false;
  bool truncate = false;
};

// A synchronous filesystem used by Trace Processor features which need named
// files. Paths are opaque to Trace Processor and interpreted by the embedder.
// Implementations must be thread-safe, although each returned File is only
// used from one thread.
class PERFETTO_EXPORT_COMPONENT FileSystem {
 public:
  FileSystem();
  virtual ~FileSystem();

  FileSystem(const FileSystem&) = delete;
  FileSystem& operator=(const FileSystem&) = delete;

  // Opens |path| with the given |options|. On success, stores the opened
  // random-access file in |file|.
  virtual base::Status OpenFile(const std::string& path,
                                const FileOpenOptions& options,
                                std::unique_ptr<File>* file) = 0;

  virtual base::Status DeleteFile(const std::string& path) = 0;
  virtual base::Status FileExists(const std::string& path, bool* exists) = 0;

  // Creates an anonymous temporary read/write file (unlinked on close where
  // supported). Optional; default returns an error.
  virtual base::Status CreateTempFile(std::unique_ptr<File>* file);
};

}  // namespace perfetto::trace_processor::io

#endif  // INCLUDE_PERFETTO_TRACE_PROCESSOR_IO_H_
