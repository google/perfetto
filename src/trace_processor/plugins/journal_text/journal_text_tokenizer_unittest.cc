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

#include "src/trace_processor/plugins/journal_text/journal_text_tokenizer.h"

#include <cstdint>
#include <string>

#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::journal_text {
namespace {

bool Sniff(const std::string& s) {
  return IsJournalTextTrace(reinterpret_cast<const uint8_t*>(s.data()),
                            s.size());
}

TEST(JournalTextHeaderTest, ShortPrecise) {
  auto h = ParseJournalTextHeader(
      "Sep 08 12:54:45.601910 myhost "
      "sshd[1441]: INFO: Collecting logs");
  ASSERT_TRUE(h.has_value());
  EXPECT_EQ(h->month, 9);
  EXPECT_EQ(h->day, 8);
  EXPECT_EQ(h->hour, 12);
  EXPECT_EQ(h->minute, 54);
  EXPECT_EQ(h->second, 45);
  EXPECT_EQ(h->nanos, 601910000);
  EXPECT_EQ(h->hostname, "myhost");
  EXPECT_EQ(h->tag, "sshd");
  EXPECT_EQ(h->pid, 1441u);
  EXPECT_EQ(h->message, "INFO: Collecting logs");
}

TEST(JournalTextHeaderTest, ShortNoFractionNoPid) {
  auto h = ParseJournalTextHeader("Jul 01 15:11:45 myhost kernel: Booting");
  ASSERT_TRUE(h.has_value());
  EXPECT_EQ(h->day, 1);
  EXPECT_EQ(h->nanos, 0);
  EXPECT_EQ(h->tag, "kernel");
  EXPECT_FALSE(h->pid.has_value());
  EXPECT_EQ(h->message, "Booting");
}

TEST(JournalTextHeaderTest, OverlongPidStaysInTag) {
  auto h = ParseJournalTextHeader("Jul 01 15:11:45 myhost t[9999999999]: m");
  ASSERT_TRUE(h.has_value());
  EXPECT_EQ(h->tag, "t[9999999999]");
  EXPECT_FALSE(h->pid.has_value());
}

TEST(JournalTextHeaderTest, MessageWithColonsAndEmptyMessage) {
  auto h = ParseJournalTextHeader(
      "Sep 08 12:54:45.1 host mydaemon[2836]: W0908 Utils.cpp:38] x: "
      "y");
  ASSERT_TRUE(h.has_value());
  EXPECT_EQ(h->tag, "mydaemon");
  EXPECT_EQ(h->message, "W0908 Utils.cpp:38] x: y");

  auto empty = ParseJournalTextHeader("Sep 08 12:54:45.1 host tag[1]:");
  ASSERT_TRUE(empty.has_value());
  EXPECT_EQ(empty->tag, "tag");
  EXPECT_EQ(empty->message, "");
}

TEST(JournalTextHeaderTest, RejectsNonHeaders) {
  EXPECT_FALSE(ParseJournalTextHeader("Domain:[audio]").has_value());
  EXPECT_FALSE(ParseJournalTextHeader("EGL_KHR_image").has_value());
  EXPECT_FALSE(
      ParseJournalTextHeader("06-24 23:10:00.123  1 1 D tag: m").has_value());
  EXPECT_FALSE(ParseJournalTextHeader("Foo 08 12:54:45 host t: m").has_value());
  EXPECT_FALSE(ParseJournalTextHeader("Sep 08 25:54:45 host t: m").has_value());
  EXPECT_FALSE(
      ParseJournalTextHeader("Sep 08 12:54:45 host no colon").has_value());
  // Classic syslog's space-padded day and journalctl's ISO forms.
  EXPECT_FALSE(ParseJournalTextHeader("Jul  1 15:11:45 host t: m").has_value());
  EXPECT_FALSE(
      ParseJournalTextHeader("2026-09-08T12:54:45Z host t: m").has_value());
}

TEST(JournalTextSniffTest, Detects) {
  EXPECT_TRUE(
      Sniff("Sep 08 18:48:08.568259 myhost cron[860]: "
            "ERR:pid=860\nSep 08 ..."));
  EXPECT_TRUE(Sniff("-- Journal begins at Mon 2026-09-07 17:36:10 CEST. --\n"));
  // Cut off before the tag's colon, as a 128-byte sniff of a long line is.
  EXPECT_TRUE(Sniff("Sep 08 18:48:08.568259 myhost some_daemon"));
  EXPECT_FALSE(Sniff("06-24 23:10:00.123  1 1 D tag: message\n"));
  EXPECT_FALSE(Sniff("# tracer: nop\n"));
  EXPECT_FALSE(Sniff("Timestamp,Thermal zone: cpu\n"));
}

TEST(JournalTextPriorityTest, Markers) {
  EXPECT_EQ(InferPriority("[E/mytag] failed"), 3u);
  EXPECT_EQ(InferPriority("[V/x] y"), 7u);
  EXPECT_EQ(InferPriority("W20260908 18:37:08.682724  3197 Utils.cpp:38] m"),
            4u);
  EXPECT_EQ(InferPriority("E0908 18:37:08.682724 m"), 3u);
  EXPECT_EQ(InferPriority("ERR:RPMB init wakelock failed"), 3u);
  EXPECT_EQ(InferPriority("WARNING: low"), 4u);
  EXPECT_EQ(InferPriority("DBG:mydaemon: Checking"), 7u);
  EXPECT_EQ(InferPriority("INFO: Starting"), 6u);
  EXPECT_EQ(InferPriority("Contacted time server"), 6u);
  EXPECT_EQ(InferPriority("Event: something"), 6u);
}

}  // namespace
}  // namespace perfetto::trace_processor::journal_text
