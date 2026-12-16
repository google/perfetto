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

#include "src/trace_redaction/binder_transaction_index.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "perfetto/ext/base/string_utils.h"

namespace perfetto::trace_redaction {
namespace {

bool IsAllDigits(std::string_view s) {
  return !s.empty() && std::all_of(s.begin(), s.end(),
                                   [](char c) { return c >= '0' && c <= '9'; });
}

// Strips a single trailing '\n' from `buf`, returning true if one was present.
bool StripTrailingNewline(std::string_view* buf) {
  if (!buf->empty() && buf->back() == '\n') {
    buf->remove_suffix(1);
    return true;
  }
  return false;
}

// Classifies an atrace END buffer starting with 'E' (newline stripped).
// Valid formats: "E", "E|<tgid>", or "E|<tgid>|...".
RawBinderPrint::Kind ClassifyEndPrint(std::string_view buf) {
  if (buf == "E") {
    return RawBinderPrint::Kind::kEnd;
  }
  if (!base::StartsWith(buf, "E|")) {
    return RawBinderPrint::Kind::kMalformed;
  }
  std::string_view after_type = buf.substr(2);
  std::string_view tgid = after_type.substr(0, after_type.find('|'));
  return IsAllDigits(tgid) ? RawBinderPrint::Kind::kEnd
                           : RawBinderPrint::Kind::kMalformed;
}

// Classifies an atrace BEGIN buffer starting with 'B' (newline stripped).
// Valid format: "B|<tgid>|<name>".
RawBinderPrint::Kind ClassifyBeginPrint(std::string_view buf) {
  if (!base::StartsWith(buf, "B|")) {
    return RawBinderPrint::Kind::kMalformed;
  }
  std::string_view after_type = buf.substr(2);
  size_t pipe = after_type.find('|');
  if (pipe == std::string_view::npos) {
    return RawBinderPrint::Kind::kMalformed;
  }
  std::string_view tgid = after_type.substr(0, pipe);
  if (!IsAllDigits(tgid)) {
    return RawBinderPrint::Kind::kMalformed;
  }
  std::string_view name = after_type.substr(pipe + 1);
  return RawBinderPrint::IsAidlServerSlice(name)
             ? RawBinderPrint::Kind::kAidlBegin
             : RawBinderPrint::Kind::kBegin;
}

}  // namespace

bool RawBinderPrint::IsAidlServerSlice(std::string_view name) {
  if (name.empty() || name.size() > kMaxServerNameLength ||
      name.find('|') != std::string_view::npos) {
    return false;
  }
  if (base::StartsWith(name, "AIDL::")) {
    return base::EndsWith(name, "::server") || base::EndsWith(name, "Server");
  }
  return base::StartsWith(name, "HIDL::") && base::EndsWith(name, "::server");
}

RawBinderPrint RawBinderPrint::Parse(std::string_view buf, uint64_t ts) {
  StripTrailingNewline(&buf);
  RawBinderPrint result;
  result.ts_ = ts;
  if (buf.empty()) {
    result.kind_ = Kind::kOther;
    return result;
  }
  // Anything starting with 'B' or 'E' that fails exact atrace grammar is
  // classified as kMalformed so the thread's B/E stack fails closed.
  switch (buf[0]) {
    case 'B':
      result.kind_ = ClassifyBeginPrint(buf);
      break;
    case 'E':
      result.kind_ = ClassifyEndPrint(buf);
      break;
    default:
      result.kind_ = Kind::kOther;
      break;
  }
  return result;
}

}  // namespace perfetto::trace_redaction
