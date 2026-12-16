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

#include "src/profiling/unwind/proc_pid_maps.h"

#include <sys/mman.h>

#include <string>
#include <vector>

#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace profiling {
namespace {

TEST(ProcPidMapsTest, ParseProcMaps) {
  std::string maps_content =
      "00400000-00409000 r-xp 00001000 fc:00 426998  /usr/bin/app\n"
      "7fff0000-7fff2000 rw-p 00000000 00:00 0       [stack]\n"
      "7fff2000-7fff3000 rw-s 00002000 00:01 1234    /dev/shm/test\n"
      "7fff3000-7fff4000 ---p 00000000 00:00 0\n";

  std::vector<MapInfo> parsed;
  ASSERT_TRUE(ReadMapFileContent(
      maps_content.data(),
      [&](const MapInfo& entry) { parsed.push_back(entry); }));

  ASSERT_EQ(parsed.size(), 4u);
  EXPECT_EQ(parsed[0].start, 0x00400000u);
  EXPECT_EQ(parsed[0].end, 0x00409000u);
  EXPECT_EQ(parsed[0].flags, static_cast<uint16_t>(PROT_READ | PROT_EXEC));
  EXPECT_EQ(parsed[0].pgoff, 0x1000u);
  EXPECT_EQ(parsed[0].name, "/usr/bin/app");

  EXPECT_EQ(parsed[1].start, 0x7fff0000u);
  EXPECT_EQ(parsed[1].end, 0x7fff2000u);
  EXPECT_EQ(parsed[1].flags, static_cast<uint16_t>(PROT_READ | PROT_WRITE));
  EXPECT_EQ(parsed[1].name, "[stack]");

  EXPECT_EQ(parsed[2].flags, static_cast<uint16_t>(PROT_READ | PROT_WRITE));
  EXPECT_EQ(parsed[2].pgoff, 0x2000u);
  EXPECT_EQ(parsed[2].name, "/dev/shm/test");

  // Anonymous mapping without a name column.
  EXPECT_EQ(parsed[3].flags, 0u);
  EXPECT_TRUE(parsed[3].name.empty());
}

TEST(ProcPidMapsTest, ParseProcMapsLineRejectsMalformed) {
  for (const char* line : {
           "\n",
           "00400000 r-xp 00001000 fc:00 1 x",
           "00400000-00409000 rwxq 0 fc:00 1",
           "00400000-00409000 r-xp 0 fc00 1",
           "00400000-00409000 r-xp 0 fc:00",
       }) {
    std::string buf(line);
    EXPECT_FALSE(ReadMapFileContent(buf.data(), [](const MapInfo&) {})) << line;
  }

  // A bad line aborts the whole parse.
  std::string content =
      "00400000-00409000 r-xp 00001000 fc:00 426998  /usr/bin/app\n"
      "garbage\n";
  size_t calls = 0;
  EXPECT_FALSE(
      ReadMapFileContent(content.data(), [&](const MapInfo&) { calls++; }));
  EXPECT_EQ(calls, 1u);
}

}  // namespace
}  // namespace profiling
}  // namespace perfetto
