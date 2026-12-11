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

#include <stdint.h>
#include <vector>

#include "test/gtest_and_gmock.h"

namespace perfetto::profiling {
namespace {

void AppendBytes(std::vector<uint8_t>* out,
                 std::initializer_list<uint8_t> bytes) {
  out->insert(out->end(), bytes.begin(), bytes.end());
}

TEST(SpeScrubberTest, ScrubsDataVaAndDataPaPreservesOtherPackets) {
  std::vector<uint8_t> actual;
  std::vector<uint8_t> expected;

  auto append_preserved = [&](std::initializer_list<uint8_t> bytes) {
    AppendBytes(&actual, bytes);
    AppendBytes(&expected, bytes);
  };
  auto append_scrubbed = [&](std::initializer_list<uint8_t> bytes) {
    AppendBytes(&actual, bytes);
    expected.insert(expected.end(), bytes.size(), 0x00);
  };

  // PC (addr idx 0, header 0xb0): payload deliberately contains 0xb2/0xb3 to
  // verify payload bytes are never mistaken for packet headers.
  append_preserved({0xb0, 0xb2, 0xb3, 0x11, 0x22, 0x33, 0x44, 0x55, 0x80});
  // TGT (addr idx 1, header 0xb1).
  append_preserved({0xb1, 0x04, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x80});
  // OP_TYPE (LDST, header 0x49 + 1B payload).
  append_preserved({0x49, 0x01});
  // EVENTS (header 0x52 + 2B payload).
  append_preserved({0x52, 0x42, 0x01});
  // DATA_SOURCE (header 0x43 + 1B payload).
  append_preserved({0x43, 0x08});
  // LAT counters: total (0x98), issue (0x99), translation (0x9a), 2B each.
  append_preserved({0x98, 0x2a, 0x00});
  append_preserved({0x99, 0x05, 0x00});
  append_preserved({0x9a, 0x01, 0x00});
  // CONTEXT (header 0x64 + 4B payload).
  append_preserved({0x64, 0x34, 0x12, 0x00, 0x00});
  // DATA_VA (addr idx 2, header 0xb2 + 8B payload) -> MUST be scrubbed to PAD.
  append_scrubbed({0xb2, 0xef, 0xbe, 0xad, 0xde, 0x7f, 0x00, 0x00, 0x00});
  // DATA_PA (addr idx 3, header 0xb3 + 8B payload) -> MUST be scrubbed to PAD.
  append_scrubbed({0xb3, 0x00, 0x10, 0x40, 0x80, 0x01, 0x00, 0x00, 0x00});
  // TIMESTAMP (header 0x71 + 8B payload).
  append_preserved({0x71, 0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x01});
  // END (0x01) and PAD (0x00).
  append_preserved({0x01, 0x00});

  ScrubSpeDataAddresses(actual.data(), actual.size());
  EXPECT_EQ(actual, expected);
}

TEST(SpeScrubberTest, ExtendedHeaderDataAddressesScrubbed) {
  std::vector<uint8_t> actual;
  std::vector<uint8_t> expected;

  auto append_preserved = [&](std::initializer_list<uint8_t> bytes) {
    AppendBytes(&actual, bytes);
    AppendBytes(&expected, bytes);
  };
  auto append_scrubbed = [&](std::initializer_list<uint8_t> bytes) {
    AppendBytes(&actual, bytes);
    expected.insert(expected.end(), bytes.size(), 0x00);
  };

  // Extended PC (0x20 0xb0, idx 0) -> preserved.
  append_preserved(
      {0x20, 0xb0, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x01, 0x02});
  // Extended DATA_VA (0x20 0xb2, idx 2) -> scrubbed.
  append_scrubbed({0x20, 0xb2, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88});
  // Extended DATA_PA (0x20 0xb3, idx 3) -> scrubbed.
  append_scrubbed({0x20, 0xb3, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00});
  // Extended addr idx 10 (0x21 0xb2, upper bits = 1 -> idx = 8 + 2 = 10) ->
  // NOT DATA_VA, must be preserved.
  append_preserved(
      {0x21, 0xb2, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08});
  // Extended counter (0x20 0x98 + 2B payload) -> preserved.
  append_preserved({0x20, 0x98, 0x34, 0x12});
  append_preserved({0x01});

  ScrubSpeDataAddresses(actual.data(), actual.size());
  EXPECT_EQ(actual, expected);
}

TEST(SpeScrubberTest, HandlesEmptyAndTruncatedBuffers) {
  ScrubSpeDataAddresses(nullptr, 0);

  std::vector<uint8_t> empty;
  ScrubSpeDataAddresses(empty.data(), empty.size());

  // Truncated DATA_VA at end of buffer: all trailing bytes scrubbed to PAD.
  std::vector<uint8_t> truncated = {0x49, 0x01, 0xb2, 0xde, 0xad, 0xbe};
  std::vector<uint8_t> expected = {0x49, 0x01, 0x00, 0x00, 0x00, 0x00};
  ScrubSpeDataAddresses(truncated.data(), truncated.size());
  EXPECT_EQ(truncated, expected);
}

}  // namespace
}  // namespace perfetto::profiling
