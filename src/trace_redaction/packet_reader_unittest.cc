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

#include "src/trace_redaction/packet_reader.h"

#include <cstdint>
#include <string>
#include <vector>

#include "protos/perfetto/trace/ftrace/ftrace.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event_bundle.gen.h"
#include "protos/perfetto/trace/interned_data/interned_data.gen.h"
#include "protos/perfetto/trace/profiling/profile_common.gen.h"
#include "protos/perfetto/trace/trace.gen.h"
#include "protos/perfetto/trace/trace_packet.gen.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_redaction {
namespace {

std::vector<protos::gen::TracePacket> ReadAll(const protos::gen::Trace& trace) {
  std::string bytes = trace.SerializeAsString();
  PacketReader reader(bytes);
  std::vector<protos::gen::TracePacket> out;
  protozero::ConstBytes packet_bytes;
  while (reader.Next(&packet_bytes)) {
    protos::gen::TracePacket packet;
    EXPECT_TRUE(packet.ParseFromArray(packet_bytes.data, packet_bytes.size));
    out.push_back(std::move(packet));
  }
  EXPECT_EQ(reader.bytes_left(), 0u);
  return out;
}

void AddPrintEvent(protos::gen::Trace* trace,
                   uint64_t ts,
                   uint32_t cpu,
                   uint32_t pid,
                   const char* buf) {
  auto* pkt = trace->add_packet();
  pkt->set_timestamp(ts);
  auto* ev = pkt->mutable_ftrace_event();
  if (cpu)
    ev->set_cpu(cpu);
  ev->set_pid(pid);
  ev->mutable_print()->set_buf(buf);
}

TEST(PacketReaderTest, GroupsConsecutiveEventsPerCpu) {
  protos::gen::Trace trace;
  AddPrintEvent(&trace, 100, /*cpu=*/0, 10, "a");
  AddPrintEvent(&trace, 110, /*cpu=*/0, 11, "b");
  AddPrintEvent(&trace, 120, /*cpu=*/2, 12, "c");
  {
    auto* other = trace.add_packet();
    other->set_timestamp(130);
    other->set_trusted_uid(1000);
  }
  AddPrintEvent(&trace, 140, /*cpu=*/2, 13, "d");

  auto packets = ReadAll(trace);
  ASSERT_EQ(packets.size(), 4u);

  EXPECT_FALSE(packets[0].has_ftrace_event());
  EXPECT_FALSE(packets[0].has_timestamp());
  ASSERT_TRUE(packets[0].has_ftrace_events());
  EXPECT_TRUE(packets[0].ftrace_events().has_cpu());
  EXPECT_EQ(packets[0].ftrace_events().cpu(), 0u);
  ASSERT_EQ(packets[0].ftrace_events().event_size(), 2);
  EXPECT_EQ(packets[0].ftrace_events().event()[0].timestamp(), 100u);
  EXPECT_FALSE(packets[0].ftrace_events().event()[0].has_cpu());
  EXPECT_EQ(packets[0].ftrace_events().event()[0].print().buf(), "a");
  EXPECT_EQ(packets[0].ftrace_events().event()[1].timestamp(), 110u);
  EXPECT_FALSE(packets[0].ftrace_events().event()[1].has_cpu());
  EXPECT_EQ(packets[0].ftrace_events().event()[1].print().buf(), "b");

  ASSERT_TRUE(packets[1].has_ftrace_events());
  EXPECT_EQ(packets[1].ftrace_events().cpu(), 2u);
  ASSERT_EQ(packets[1].ftrace_events().event_size(), 1);
  EXPECT_EQ(packets[1].ftrace_events().event()[0].timestamp(), 120u);
  EXPECT_FALSE(packets[1].ftrace_events().event()[0].has_cpu());
  EXPECT_EQ(packets[1].ftrace_events().event()[0].print().buf(), "c");

  EXPECT_FALSE(packets[2].has_ftrace_events());
  EXPECT_EQ(packets[2].timestamp(), 130u);
  EXPECT_EQ(packets[2].trusted_uid(), 1000);

  ASSERT_TRUE(packets[3].has_ftrace_events());
  EXPECT_EQ(packets[3].ftrace_events().cpu(), 2u);
  ASSERT_EQ(packets[3].ftrace_events().event_size(), 1);
  EXPECT_EQ(packets[3].ftrace_events().event()[0].timestamp(), 140u);
  EXPECT_EQ(packets[3].ftrace_events().event()[0].print().buf(), "d");
}

TEST(PacketReaderTest, SplitsWhenOtherFieldsDiffer) {
  protos::gen::Trace trace;
  {
    auto* pkt = trace.add_packet();
    pkt->set_timestamp(100);
    pkt->set_trusted_uid(1000);
    pkt->set_sequence_flags(
        protos::gen::TracePacket::SEQ_INCREMENTAL_STATE_CLEARED);
    auto* sym = pkt->mutable_interned_data()->add_kernel_symbols();
    sym->set_iid(1);
    sym->set_str("foo");
    auto* ev = pkt->mutable_ftrace_event();
    ev->set_pid(1);
    ev->mutable_print()->set_buf("a");
  }
  {
    auto* pkt = trace.add_packet();
    pkt->set_timestamp(110);
    pkt->set_trusted_uid(1000);
    auto* ev = pkt->mutable_ftrace_event();
    ev->set_pid(2);
    ev->mutable_print()->set_buf("b");
  }
  {
    auto* pkt = trace.add_packet();
    pkt->set_timestamp(120);
    pkt->set_trusted_uid(2000);
    auto* ev = pkt->mutable_ftrace_event();
    ev->set_pid(3);
    ev->mutable_print()->set_buf("c");
  }

  auto packets = ReadAll(trace);
  ASSERT_EQ(packets.size(), 3u);
  EXPECT_EQ(packets[0].sequence_flags(),
            static_cast<uint32_t>(
                protos::gen::TracePacket::SEQ_INCREMENTAL_STATE_CLEARED));
  ASSERT_EQ(packets[0].interned_data().kernel_symbols_size(), 1);
  EXPECT_EQ(packets[0].interned_data().kernel_symbols()[0].str(), "foo");
  EXPECT_EQ(packets[0].trusted_uid(), 1000);

  EXPECT_EQ(packets[1].sequence_flags(), 0u);
  EXPECT_FALSE(packets[1].has_interned_data());
  EXPECT_EQ(packets[1].trusted_uid(), 1000);

  EXPECT_EQ(packets[2].trusted_uid(), 2000);
}

TEST(PacketReaderTest, SetsPreviousBundleEndTimestampOnDrop) {
  protos::gen::Trace trace;
  auto* pkt = trace.add_packet();
  pkt->set_timestamp(250);
  pkt->set_previous_packet_dropped(1);
  auto* ev = pkt->mutable_ftrace_event();
  ev->set_cpu(3);
  ev->set_pid(7);
  ev->mutable_print()->set_buf("first");

  auto packets = ReadAll(trace);
  ASSERT_EQ(packets.size(), 1u);
  ASSERT_TRUE(packets[0].has_ftrace_events());
  EXPECT_EQ(packets[0].ftrace_events().cpu(), 3u);
  EXPECT_EQ(packets[0].ftrace_events().previous_bundle_end_timestamp(), 250u);
  EXPECT_EQ(packets[0].previous_packet_dropped(), 1u);
}

}  // namespace
}  // namespace perfetto::trace_redaction
