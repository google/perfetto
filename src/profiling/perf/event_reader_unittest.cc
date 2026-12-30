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

#include "src/profiling/perf/event_reader.h"

#include <linux/perf_event.h>
#include <stdint.h>

#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace profiling {
namespace {

TEST(EventReaderTest, ParseSampleRecordWithAddr) {
  {
    // Kernel field order: TID, TIME, ADDR, READ (group nr=2).
    perf_event_attr attr = {};
    attr.sample_type = PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_ADDR |
                       PERF_SAMPLE_READ;
    attr.read_format = PERF_FORMAT_GROUP;

    struct PackedRecord {
      perf_event_header hdr;
      uint32_t pid;
      uint32_t tid;
      uint64_t time;
      uint64_t addr;
      uint64_t nr;
      uint64_t leader_count;
      uint64_t follower_count;
    } rec = {};
    rec.hdr.type = PERF_RECORD_SAMPLE;
    rec.hdr.misc = PERF_RECORD_MISC_USER;
    rec.hdr.size = sizeof(PackedRecord);
    rec.pid = 4242;
    rec.tid = 4243;
    rec.time = 123456789ULL;
    rec.addr = 0x700012345000ULL;
    rec.nr = 2;
    rec.leader_count = 17;
    rec.follower_count = 99;

    ParsedSample parsed = EventReader::ParseSampleRecord(
        /*cpu=*/3, attr, reinterpret_cast<const char*>(&rec));
    EXPECT_EQ(parsed.common.cpu, 3u);
    EXPECT_EQ(parsed.common.pid, 4242);
    EXPECT_EQ(parsed.common.tid, 4243);
    EXPECT_EQ(parsed.common.timestamp, 123456789ULL);
    EXPECT_EQ(parsed.common.addr, 0x700012345000ULL);
    EXPECT_EQ(parsed.common.timebase_count, 17u);
    ASSERT_EQ(parsed.common.follower_counts.size(), 1u);
    EXPECT_EQ(parsed.common.follower_counts[0], 99u);
  }
  {
    // Non-group READ followed by CALLCHAIN checks offset after ADDR.
    perf_event_attr attr = {};
    attr.sample_type = PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_ADDR |
                       PERF_SAMPLE_READ | PERF_SAMPLE_CALLCHAIN;

    struct NonGroupRecord {
      perf_event_header hdr;
      uint32_t pid;
      uint32_t tid;
      uint64_t time;
      uint64_t addr;
      uint64_t timebase_count;
      uint64_t chain_len;
      uint64_t ips[2];
    } rec = {};
    rec.hdr.type = PERF_RECORD_SAMPLE;
    rec.hdr.misc = PERF_RECORD_MISC_KERNEL;
    rec.hdr.size = sizeof(NonGroupRecord);
    rec.pid = 100;
    rec.tid = 101;
    rec.time = 555ULL;
    rec.addr = 0x7000999000ULL;
    rec.timebase_count = 42;
    rec.chain_len = 2;
    rec.ips[0] = PERF_CONTEXT_KERNEL;
    rec.ips[1] = 0xffffffc010002000ULL;

    ParsedSample parsed = EventReader::ParseSampleRecord(
        /*cpu=*/1, attr, reinterpret_cast<const char*>(&rec));
    EXPECT_EQ(parsed.common.addr, 0x7000999000ULL);
    EXPECT_EQ(parsed.common.timebase_count, 42u);
    EXPECT_TRUE(parsed.common.follower_counts.empty());
    ASSERT_EQ(parsed.kernel_ips.size(), 2u);
    EXPECT_EQ(parsed.kernel_ips[0], static_cast<uint64_t>(PERF_CONTEXT_KERNEL));
    EXPECT_EQ(parsed.kernel_ips[1], 0xffffffc010002000ULL);
  }
}

}  // namespace
}  // namespace profiling
}  // namespace perfetto
