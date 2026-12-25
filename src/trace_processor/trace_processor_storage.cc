/*
 * Copyright (C) 2019 The Android Open Source Project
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

#include "perfetto/trace_processor/trace_processor_storage.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <utility>

#include "perfetto/ext/base/status_macros.h"
#include "perfetto/trace_processor/io.h"
#include "perfetto/trace_processor/trace_blob.h"
#include "perfetto/trace_processor/trace_blob_view.h"
#include "src/trace_processor/trace_processor_storage_impl.h"

namespace perfetto {
namespace trace_processor {

// static
std::unique_ptr<TraceProcessorStorage> TraceProcessorStorage::CreateInstance(
    const Config& config) {
  return std::unique_ptr<TraceProcessorStorage>(
      new TraceProcessorStorageImpl(config));
}

TraceProcessorStorage::~TraceProcessorStorage() = default;

base::Status TraceProcessorStorage::Parse(std::unique_ptr<uint8_t[]> buf,
                                          size_t size) {
  return Parse(TraceBlobView(TraceBlob::TakeOwnership(std::move(buf), size)));
}

base::Status TraceProcessorStorage::ParseFile(
    std::shared_ptr<io::RandomAccessReader> reader) {
  if (!reader) {
    return base::ErrStatus("ParseFile: reader is null");
  }
  uint64_t total_size = 0;
  RETURN_IF_ERROR(reader->GetSize(&total_size));
  constexpr size_t kChunkSize = 1024 * 1024;
  uint64_t offset = 0;
  while (offset < total_size) {
    size_t to_read = static_cast<size_t>(
        std::min<uint64_t>(kChunkSize, total_size - offset));
    TraceBlob blob = TraceBlob::Allocate(to_read);
    size_t bytes_read = 0;
    RETURN_IF_ERROR(
        reader->ReadAt(offset, blob.mutable_data(), to_read, &bytes_read));
    if (bytes_read == 0) {
      break;
    }
    RETURN_IF_ERROR(Parse(TraceBlobView(std::move(blob), 0, bytes_read)));
    offset += bytes_read;
  }
  return base::OkStatus();
}

}  // namespace trace_processor
}  // namespace perfetto
