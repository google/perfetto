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

#include "src/profiling/perf/spe_scrubber.h"

#include <algorithm>
#include <cstring>

namespace perfetto::profiling {

namespace {

constexpr uint8_t kSpeHeaderPad = 0x00;
constexpr uint8_t kSpeHeaderEnd = 0x01;
constexpr uint8_t kSpeExtHeaderMask = 0xfc;
constexpr uint8_t kSpeExtHeaderVal = 0x20;
constexpr uint8_t kSpeAddrHeaderMask = 0xf8;
constexpr uint8_t kSpeAddrHeaderVal = 0xb0;
constexpr uint8_t kSpeAddrIndexDataVa = 2;
constexpr uint8_t kSpeAddrIndexDataPa = 3;

}  // namespace

void ScrubSpeDataAddresses(uint8_t* buf, size_t len) {
  if (!buf || len == 0)
    return;

  size_t pos = 0;
  while (pos < len) {
    uint8_t h0 = buf[pos];

    if (h0 == kSpeHeaderPad || h0 == kSpeHeaderEnd) {
      pos += 1;
      continue;
    }

    // Extended header (2 bytes: 0b0010_00xx followed by h1).
    if ((h0 & kSpeExtHeaderMask) == kSpeExtHeaderVal) {
      if (pos + 1 >= len)
        break;
      uint8_t h1 = buf[pos + 1];
      size_t payload_len = static_cast<size_t>(1u) << ((h1 >> 4) & 0x3u);
      size_t pkt_len = 2 + payload_len;

      if ((h1 & kSpeAddrHeaderMask) == kSpeAddrHeaderVal) {
        uint8_t idx = static_cast<uint8_t>(((h0 & 0x3u) << 3) | (h1 & 0x7u));
        if (idx == kSpeAddrIndexDataVa || idx == kSpeAddrIndexDataPa) {
          size_t scrub_len = std::min(pkt_len, len - pos);
          std::memset(buf + pos, kSpeHeaderPad, scrub_len);
        }
      }

      if (pos + pkt_len > len)
        break;
      pos += pkt_len;
      continue;
    }

    // Standard short header with payload (bits [7:6] != 0b00).
    // Payload size is 2^((h0 >> 4) & 0x3) bytes.
    if ((h0 & 0xc0u) != 0) {
      size_t payload_len = static_cast<size_t>(1u) << ((h0 >> 4) & 0x3u);
      size_t pkt_len = 1 + payload_len;

      if ((h0 & kSpeAddrHeaderMask) == kSpeAddrHeaderVal) {
        uint8_t idx = h0 & 0x7u;
        if (idx == kSpeAddrIndexDataVa || idx == kSpeAddrIndexDataPa) {
          size_t scrub_len = std::min(pkt_len, len - pos);
          std::memset(buf + pos, kSpeHeaderPad, scrub_len);
        }
      }

      if (pos + pkt_len > len)
        break;
      pos += pkt_len;
      continue;
    }

    // Reserved/unknown 1-byte header: skip safely.
    pos += 1;
  }
}

}  // namespace perfetto::profiling
