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

#include "src/trace_processor/http_range_reader.h"

#include <algorithm>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/trace_processor/io.h"

namespace perfetto::trace_processor {
namespace {

std::optional<std::string_view> FindHeader(const io::HttpResponse& resp,
                                           std::string_view name) {
  for (const auto& kv : resp.headers) {
    if (base::CaseInsensitiveEqual(kv.first, name)) {
      return kv.second;
    }
  }
  return std::nullopt;
}

struct ParsedContentRange {
  uint64_t start = 0;
  uint64_t end = 0;
  uint64_t total = 0;
};

// Parses "bytes <start>-<end>/<total>".
std::optional<ParsedContentRange> ParseContentRange(std::string_view value) {
  std::string trimmed = base::TrimWhitespace(std::string(value));
  if (trimmed.size() < 6 ||
      !base::CaseInsensitiveEqual(std::string_view(trimmed).substr(0, 6),
                                  "bytes ")) {
    return std::nullopt;
  }
  ParsedContentRange out;
  int consumed = 0;
  if (sscanf(trimmed.c_str() + 6, "%" SCNu64 "-%" SCNu64 "/%" SCNu64 "%n",
             &out.start, &out.end, &out.total, &consumed) != 3 ||
      static_cast<size_t>(consumed) != trimmed.size() - 6 ||
      out.end < out.start || out.end >= out.total) {
    return std::nullopt;
  }
  return out;
}

base::Status SendRange(io::HttpClient* client,
                       const std::string& url,
                       std::string range_header,
                       io::HttpResponse* resp) {
  io::HttpRequest req;
  req.url = url;
  req.headers.emplace_back("Range", std::move(range_header));
  RETURN_IF_ERROR(client->Send(req, resp));
  if (resp->status_code == 401 || resp->status_code == 403) {
    return base::ErrStatus(
        "Remote trace authentication expired (HTTP %d) (ERR:remote-auth)",
        resp->status_code);
  }
  return base::OkStatus();
}

}  // namespace

// static
base::StatusOr<std::unique_ptr<HttpRangeReader>> HttpRangeReader::Create(
    io::HttpClient* client,
    std::string url) {
  if (!client) {
    return base::ErrStatus("HttpRangeReader: HttpClient is null");
  }
  io::HttpResponse resp;
  RETURN_IF_ERROR(SendRange(client, url, "bytes=-2048", &resp));
  if (resp.status_code != 206) {
    return base::ErrStatus("HTTP Range requests not supported (HTTP %d)",
                           resp.status_code);
  }
  std::optional<std::string_view> cr = FindHeader(resp, "Content-Range");
  if (!cr) {
    return base::ErrStatus("HTTP 206 response missing Content-Range header");
  }
  std::optional<ParsedContentRange> parsed = ParseContentRange(*cr);
  if (!parsed) {
    return base::ErrStatus("Invalid Content-Range header: %s",
                           std::string(*cr).c_str());
  }
  return std::unique_ptr<HttpRangeReader>(
      new HttpRangeReader(client, std::move(url), parsed->total, parsed->start,
                          std::move(resp.body)));
}

HttpRangeReader::HttpRangeReader(io::HttpClient* client,
                                 std::string url,
                                 uint64_t total_size,
                                 uint64_t cached_tail_offset,
                                 std::string cached_tail)
    : client_(client),
      url_(std::move(url)),
      total_size_(total_size),
      cached_tail_offset_(cached_tail_offset),
      cached_tail_(std::move(cached_tail)) {}

HttpRangeReader::~HttpRangeReader() = default;

base::Status HttpRangeReader::GetSize(uint64_t* size) {
  *size = total_size_;
  return base::OkStatus();
}

void HttpRangeReader::UpdateUrl(std::string new_url) {
  url_ = std::move(new_url);
}

base::Status HttpRangeReader::ReadAt(uint64_t offset,
                                     void* data,
                                     size_t size,
                                     size_t* bytes_read) {
  if (offset >= total_size_ || size == 0) {
    *bytes_read = 0;
    return base::OkStatus();
  }
  size_t clamped =
      static_cast<size_t>(std::min<uint64_t>(size, total_size_ - offset));

  // Fast path: serve from the probed tail cache with 0 HTTP requests.
  if (offset >= cached_tail_offset_ &&
      offset + clamped <= cached_tail_offset_ + cached_tail_.size()) {
    memcpy(data, cached_tail_.data() + (offset - cached_tail_offset_), clamped);
    *bytes_read = clamped;
    return base::OkStatus();
  }

  base::StackString<64> range_val("bytes=%" PRIu64 "-%" PRIu64, offset,
                                  offset + clamped - 1);
  io::HttpResponse resp;
  RETURN_IF_ERROR(SendRange(client_, url_, range_val.ToStdString(), &resp));
  if (resp.status_code != 206) {
    return base::ErrStatus(
        "HTTP Range request failed (HTTP %d) (ERR:remote-io)",
        resp.status_code);
  }
  size_t n = std::min(clamped, resp.body.size());
  memcpy(data, resp.body.data(), n);
  *bytes_read = n;
  return base::OkStatus();
}

}  // namespace perfetto::trace_processor
