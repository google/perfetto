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

#include "perfetto/trace_processor/io.h"

#include <cstddef>
#include <cstdint>

namespace perfetto::trace_processor::io {

RandomAccessReader::RandomAccessReader() = default;
RandomAccessReader::~RandomAccessReader() = default;

base::Status RandomAccessReader::ReadExact(uint64_t offset,
                                           void* data,
                                           size_t size) {
  size_t total = 0;
  auto* out = static_cast<uint8_t*>(data);
  while (total < size) {
    size_t n = 0;
    base::Status s = ReadAt(offset + total, out + total, size - total, &n);
    if (!s.ok()) {
      return s;
    }
    if (n == 0) {
      return base::ErrStatus("Unexpected EOF reading %zu bytes at offset %llu",
                             size, static_cast<unsigned long long>(offset));
    }
    total += n;
  }
  return base::OkStatus();
}
File::File() = default;
File::~File() = default;
HttpClient::HttpClient() = default;
HttpClient::~HttpClient() = default;
FileSystem::FileSystem() = default;
FileSystem::~FileSystem() = default;

base::Status FileSystem::CreateTempFile(std::unique_ptr<File>*) {
  return base::ErrStatus("Temporary files are not supported");
}

}  // namespace perfetto::trace_processor::io
