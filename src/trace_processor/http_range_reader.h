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

#ifndef SRC_TRACE_PROCESSOR_HTTP_RANGE_READER_H_
#define SRC_TRACE_PROCESSOR_HTTP_RANGE_READER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/trace_processor/io.h"

namespace perfetto::trace_processor {

// RandomAccessReader backed by HTTP Range requests over an io::HttpClient.
// Supports updating the underlying URL in place (for signed-URL refresh) and
// surfaces HTTP 401/403 as a structured "(ERR:remote-auth)" status.
class HttpRangeReader final : public io::RandomAccessReader {
 public:
  // Probes |url| with a suffix Range request (`bytes=-2048`). Returns a ready
  // reader if the server responds with HTTP 206 and a valid Content-Range total
  // size; caches the probed tail bytes so the initial footer check requires no
  // extra round trip.
  static base::StatusOr<std::shared_ptr<HttpRangeReader>> Create(
      io::HttpClient* client,
      std::string url);

  ~HttpRangeReader() override;

  base::Status ReadAt(uint64_t offset,
                      void* data,
                      size_t size,
                      size_t* bytes_read) override;

  base::Status GetSize(uint64_t* size) override;

  // Swaps the URL used for subsequent Range requests (e.g. after refreshing an
  // expired signed URL).
  void UpdateUrl(std::string new_url);

 private:
  HttpRangeReader(io::HttpClient* client,
                  std::string url,
                  uint64_t total_size,
                  uint64_t cached_tail_offset,
                  std::string cached_tail);

  io::HttpClient* const client_;
  std::string url_;
  const uint64_t total_size_;
  const uint64_t cached_tail_offset_;
  const std::string cached_tail_;
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_HTTP_RANGE_READER_H_
