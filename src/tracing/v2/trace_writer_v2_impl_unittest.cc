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

// Tests for TraceWriterV2Impl, the TraceWriter that writes packets into the
// tracing v2 ring buffer. They cover what this class adds on top of
// SharedRingBufferWriter:
// - proto group encoding, also for packets that cross chunks,
// - closing and publishing packets, also on Flush(),
// - the drain threshold before each new chunk,
// - the BufferExhaustedPolicy: stalls, drops, deadlines and the drain
//   requests that they send, also for relocations,
// - drop mode, loss reports and the drop_count() and written() counters,
// - publishing the last chunk before the WriterID is released.

#include "src/tracing/v2/trace_writer_v2_impl.h"

#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "perfetto/base/time.h"
#include "perfetto/protozero/scattered_stream_writer.h"
#include "src/tracing/v2/producer_ring_buffer_test.h"
#include "src/tracing/v2/shared_ring_buffer_abi.h"
#include "src/tracing/v2/shared_ring_buffer_test_utils.h"
#include "src/tracing/v2/shared_ring_buffer_writer.h"
#include "test/gtest_and_gmock.h"

#include "protos/perfetto/trace/test_event.gen.h"
#include "protos/perfetto/trace/trace_packet.gen.h"

namespace perfetto::tracing_v2 {

namespace test {

// Gives tests access to the private state of TraceWriterV2Impl.
class TraceWriterV2ImplTestPeer {
 public:
  // Replaces the clock of the stall deadlines.
  static void SetClock(TraceWriter* writer,
                       TraceWriterV2Impl::ClockFunction clock) {
    static_cast<TraceWriterV2Impl*>(writer)->get_time_ms_ = clock;
  }

  static SharedRingBufferWriter* GetRingBufferWriter(TraceWriter* writer) {
    return &static_cast<TraceWriterV2Impl*>(writer)->ring_buffer_writer_;
  }
};

}  // namespace test

namespace {

using test::PinAllChunks;
using test::TraceWriterV2ImplTestPeer;
using ::testing::UnorderedElementsAre;
using Internals = test::SharedRingBufferInternalsForTest;

// The same value as kStallTimeoutMs in trace_writer_v2_impl.cc.
constexpr base::TimeMillis kStallTimeout{30000};

// The fake time of the stall deadlines. Tests advance it in the endpoint's
// DrainV2RingBuffer(), which a stalled writer calls before each wait. So the
// deadline decisions do not depend on how long the real waits take.
base::TimeMillis g_fake_now{};

base::TimeMillis FakeNow() {
  return g_fake_now;
}

class TraceWriterV2ImplTest : public ProducerRingBufferTest {
 protected:
  void SetUp() override {
    ProducerRingBufferTest::SetUp();
    g_fake_now = base::TimeMillis(1000000);
  }

  // Makes |writer| use g_fake_now for its stall deadlines.
  static void UseFakeClock(TraceWriter* writer) {
    TraceWriterV2ImplTestPeer::SetClock(writer, &FakeNow);
  }

  // Fills the ring buffer from another thread, one 200-byte packet per chunk.
  // The filler's drain requests find the service busy, so the ring buffer
  // stays full.
  void FillRingBufferOnOtherThread() {
    RunOnOtherThread([this] {
      auto filler = CreateWriter();
      for (uint32_t i = 0; i < reader_ring_buffer_->num_chunks(); ++i)
        WritePacket(filler.get(), std::string(200, 'f'));
    });
    RunDrainTasksWhileServiceIsBusy();
  }

  // Runs the drain tasks that writers on other threads posted, while the
  // service is too busy to read. The arbiter still records the requests. So
  // the next writer asks for a drain only before each wait, as in production
  // when the ring buffer fills faster than the service reads.
  void RunDrainTasksWhileServiceIsBusy() {
    // Overrides the test's ON_CALL until the expectation is cleared.
    EXPECT_CALL(endpoint_, DrainV2RingBuffer())
        .WillRepeatedly(::testing::Return());
    task_runner_.RunUntilIdle();
    ::testing::Mock::VerifyAndClearExpectations(&endpoint_);
  }

  // How many times writers waited for space, from the ring buffer header.
  uint64_t NumStalls() const {
    return reader_ring_buffer_->LoadRingBufferFullStatsRelaxed().stalls;
  }

  // Leaves a packet open whose relocation finds no free chunk. Needs a ring
  // buffer of 2 chunks:
  // 1. |writer| publishes a packet in chunk 0. Another writer fills chunk 1.
  //    Both write on another thread. Their drain requests find the service
  //    busy, so it does not read them.
  // 2. |writer| opens a packet in its cached chunk 0.
  // 3. The reader copies chunk 0 and requests a rewrite.
  // Closing the open fragment then needs a new chunk:
  // - Chunk 1 waits for the reader.
  // - The claim of chunk 0 fails until the reader releases it.
  TraceWriter::TracePacketHandle OpenPacketInScrapedChunk(TraceWriter* writer) {
    RunOnOtherThread([this, writer] {
      WritePacket(writer, std::string(200, 'a'));
      auto other = CreateWriter();
      WritePacket(other.get(), std::string(200, 'b'));
    });
    RunDrainTasksWhileServiceIsBusy();
    auto packet = writer->NewTracePacket();
    packet->set_for_testing()->set_str("relocated");
    reader_->Drain(/*max_positions=*/1);
    EXPECT_EQ(reader_->GetStats().rewrite_requests, 1u);
    return packet;
  }

  static std::vector<std::string> StringsOf(
      const std::vector<ReadPacket>& packets) {
    std::vector<std::string> strs;
    for (const ReadPacket& read : packets)
      strs.push_back(read.packet.for_testing().str());
    return strs;
  }
};

// --- Packet encoding ---

TEST_F(TraceWriterV2ImplTest, PacketsRoundTripThroughTraceBuffer) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/8);
  // 600 bytes need three 256-byte chunks, so the nested message crosses chunk
  // boundaries. A length-delimited message would need a patch here, which
  // TraceWriterV2Impl does not support. So this also checks the proto group
  // encoding.
  const std::string large(600, 'x');
  {
    auto writer = CreateWriter();
    WritePacket(writer.get(), "small");
    WritePacket(writer.get(), large);
    EXPECT_EQ(writer->drop_count(), 0u);
  }
  task_runner_.RunUntilIdle();

  const auto packets = ReadPackets();
  ASSERT_EQ(packets.size(), 2u);
  EXPECT_EQ(packets[0].packet.for_testing().str(), "small");
  EXPECT_TRUE(packets[0].packet.first_packet_on_sequence());
  EXPECT_EQ(packets[1].packet.for_testing().str(), large);
  EXPECT_FALSE(packets[1].packet.first_packet_on_sequence());
  EXPECT_EQ(packets[1].previous_dropped, 0u);
}

// --- Packet closing ---

// A caller can finalize the message without the handle. The last fragment
// then stays open. NewTracePacket() and Flush() must publish it.
TEST_F(TraceWriterV2ImplTest, NextPacketOrFlushPublishesFinalizedPacket) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/8);
  auto writer = CreateWriter();
  {
    auto packet = writer->NewTracePacket();
    packet->set_for_testing()->set_str("closed by next packet");
    packet->Finalize();
  }
  WritePacket(writer.get(), "next");
  {
    auto packet = writer->NewTracePacket();
    packet->set_for_testing()->set_str("closed by flush");
    packet->Finalize();
  }
  writer->Flush();
  task_runner_.RunUntilIdle();

  // The writer is still alive, so its destructor did not publish the data.
  const auto packets = ReadPackets();
  ASSERT_EQ(packets.size(), 3u);
  EXPECT_EQ(packets[0].packet.for_testing().str(), "closed by next packet");
  EXPECT_EQ(packets[1].packet.for_testing().str(), "next");
  EXPECT_EQ(packets[2].packet.for_testing().str(), "closed by flush");
}

// A raw stream caller writes without the message and then calls
// FinishTracePacket(). That call must publish the bytes, also across chunks.
TEST_F(TraceWriterV2ImplTest, FinishTracePacketPublishesRawStreamPacket) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/8);
  // 600 bytes need three 256-byte chunks.
  const std::string large(600, 'r');
  protos::gen::TracePacket raw_packet;
  raw_packet.mutable_for_testing()->set_str(large);
  const std::string raw_bytes = raw_packet.SerializeAsString();

  auto writer = CreateWriter();
  {
    auto packet = writer->NewTracePacket();
    protozero::ScatteredStreamWriter* stream = packet.TakeStreamWriter();
    stream->WriteBytes(reinterpret_cast<const uint8_t*>(raw_bytes.data()),
                       raw_bytes.size());
  }
  writer->FinishTracePacket();
  writer->Flush();
  task_runner_.RunUntilIdle();

  const auto packets = ReadPackets();
  ASSERT_EQ(packets.size(), 1u);
  EXPECT_EQ(packets[0].packet.for_testing().str(), large);
  EXPECT_EQ(writer->drop_count(), 0u);
}

// WriteRawPacket() must publish small packets in the cached chunk, packets
// that span chunks, and packets interleaved with protozero ones.
TEST_F(TraceWriterV2ImplTest, WriteRawPacketRoundTrips) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/32);
  std::vector<std::string> expected;
  {
    auto writer = CreateWriter();
    auto write_raw = [&](const std::string& str) {
      protos::gen::TracePacket packet;
      packet.mutable_for_testing()->set_str(str);
      const std::string bytes = packet.SerializeAsString();
      writer->WriteRawPacket(reinterpret_cast<const uint8_t*>(bytes.data()),
                             bytes.size());
      expected.push_back(str);
    };
    // The small packets fill several 256-byte chunks.
    for (int i = 0; i < 40; i++)
      write_raw("raw " + std::to_string(i));
    write_raw(std::string(600, 'r'));
    WritePacket(writer.get(), "message");
    expected.push_back("message");
    write_raw("after message");
    EXPECT_EQ(writer->drop_count(), 0u);
  }
  task_runner_.RunUntilIdle();

  const auto packets = ReadPackets();
  ASSERT_EQ(packets.size(), expected.size());
  for (size_t i = 0; i < packets.size(); i++)
    EXPECT_EQ(packets[i].packet.for_testing().str(), expected[i]);
  EXPECT_TRUE(packets[0].packet.first_packet_on_sequence());
  EXPECT_FALSE(packets[1].packet.first_packet_on_sequence());
}

// --- Flush ---

// Flush() releases the cached chunk. The next packet must use a new
// reservation, so a later flush can deliver it.
TEST_F(TraceWriterV2ImplTest, FlushReleasesCachedChunk) {
  // Without a reader, nothing moves the positions.
  CreateRingBufferArbiter(/*num_chunks=*/8);
  auto writer = CreateWriter();
  WritePacket(writer.get(), "a");
  WritePacket(writer.get(), "b");
  EXPECT_EQ(reader_ring_buffer_->LoadRwPositionsRelaxed().second, 1u);

  writer->Flush();
  task_runner_.RunUntilIdle();
  WritePacket(writer.get(), "c");
  EXPECT_EQ(reader_ring_buffer_->LoadRwPositionsRelaxed().second, 2u);

  writer.reset();
  AttachReader();
  Drain();
  EXPECT_EQ(ReadPackets().size(), 3u);
}

// --- Drain threshold ---

// With 8 chunks, the threshold is 2. While the service is busy, this writer
// on the endpoint thread asks once per 2 new positions, right before it
// reserves the next one.
TEST_F(TraceWriterV2ImplTest, DrainRequestsAreCoalescedAtOccupancyThreshold) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/8);
  // A busy service gets the requests but does not read the ring buffer yet.
  ON_CALL(endpoint_, DrainV2RingBuffer()).WillByDefault([this] {
    ++num_drain_requests_;
  });
  auto writer = CreateWriter();
  // Two of these packets do not fit one 256-byte chunk, so each packet after
  // the first needs a new chunk.
  const std::string large(200, 'x');

  WritePacket(writer.get(), large);
  WritePacket(writer.get(), large);  // 1 of 8 positions waits.
  EXPECT_EQ(num_drain_requests_, 0u);
  WritePacket(writer.get(), large);  // 2 of 8: asks for a drain.
  EXPECT_EQ(num_drain_requests_, 1u);
  WritePacket(writer.get(), large);  // 3 of 8: 1 since the last request.
  EXPECT_EQ(num_drain_requests_, 1u);
  WritePacket(writer.get(), large);  // 4 of 8: 2 since the last request.
  EXPECT_EQ(num_drain_requests_, 2u);

  Drain();
  EXPECT_EQ(ReadPackets().size(), 5u);
}

// Like traced_probes, this writer keeps writing on the endpoint thread
// without going back to the task runner. Its drain requests must still go
// out, or each refill of the ring buffer would stall it.
TEST_F(TraceWriterV2ImplTest, EndpointThreadWriterDrainsWithoutStalls) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/8);
  auto writer = CreateWriter(BufferExhaustedPolicy::kStall);

  // No task runs. Each 200-byte packet needs its own chunk, so this fills the
  // ring buffer four times.
  const std::string payload(200, 'e');
  for (int i = 0; i < 32; ++i)
    WritePacket(writer.get(), payload);
  EXPECT_EQ(NumStalls(), 0u);
  EXPECT_EQ(writer->drop_count(), 0u);

  writer.reset();
  task_runner_.RunUntilIdle();
  EXPECT_EQ(ReadPackets().size(), 32u);
}

// A relocation also checks the threshold, before it reserves the replacement.
TEST_F(TraceWriterV2ImplTest, RelocationAppliesDrainThreshold) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/8);
  auto writer = CreateWriter();
  // Stays alive until the end. Its destructor would flush.
  auto other = CreateWriter();
  WritePacket(writer.get(), "first");  // Position 0: 1 of 8.
  const std::string large(300, 'o');
  {
    // Reuses the cached chunk at position 0.
    auto packet = writer->NewTracePacket();
    packet->set_for_testing()->set_str("relocated");
    // The reader scrapes position 0 and requests a rewrite: 0 of 8.
    reader_->Drain(/*max_positions=*/1);
    // The string does not fit one chunk: positions 1 and 2, so 2 of 8.
    WritePacket(other.get(), large);
    EXPECT_EQ(num_drain_requests_, 0u);
  }  // The relocation asks for a drain, then publishes at position 3.
  EXPECT_EQ(reader_->GetStats().rewrite_requests, 1u);
  EXPECT_EQ(writer->drop_count(), 0u);
  EXPECT_EQ(num_drain_requests_, 1u);
  Drain();
  EXPECT_THAT(StringsOf(ReadPackets()),
              UnorderedElementsAre("first", large, "relocated"));
}

struct DrainThresholdCase {
  const char* name;
  int32_t drain_occupancy_percent;
  uint32_t threshold;
};

class TraceWriterV2DrainThresholdTest
    : public TraceWriterV2ImplTest,
      public ::testing::WithParamInterface<DrainThresholdCase> {};

// The threshold counts positions across all writers. Each writer's first packet
// claims a new chunk, and checks the positions of the earlier writers before
// it reserves.
TEST_P(TraceWriterV2DrainThresholdTest,
       DrainsAtConfiguredThresholdAcrossWriters) {
  const DrainThresholdCase& param = GetParam();
  CreateRingBufferArbiter(/*num_chunks=*/8, param.drain_occupancy_percent);
  AttachReader();

  std::vector<std::unique_ptr<TraceWriter>> writers;
  for (uint32_t i = 0; i < param.threshold; ++i) {
    writers.push_back(CreateWriter());
    WritePacket(writers.back().get(), "below");
    task_runner_.RunUntilIdle();
  }
  EXPECT_EQ(num_drain_requests_, 0u);

  writers.push_back(CreateWriter());
  WritePacket(writers.back().get(), "at threshold");
  EXPECT_EQ(num_drain_requests_, 1u);
  EXPECT_EQ(ReadPackets().size(), param.threshold);
}

INSTANTIATE_TEST_SUITE_P(
    DrainOccupancyPercent,
    TraceWriterV2DrainThresholdTest,
    ::testing::Values(
        // -1 asks for a drain before every new chunk.
        DrainThresholdCase{"EveryNewChunk", -1, 1},
        DrainThresholdCase{"HalfOfRing", 50, 4},
        // The last writer finds the ring buffer full and drains it before it
        // reserves.
        DrainThresholdCase{"WholeRing", 100, 8}),
    [](const ::testing::TestParamInfo<DrainThresholdCase>& info) {
      return info.param.name;
    });

// --- Buffer exhaustion ---

TEST_F(TraceWriterV2ImplTest, DropWhenFullThenReportLoss) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/4);
  auto writer = CreateWriter(BufferExhaustedPolicy::kDrop);

  // Nothing drains until the tasks run. Each 200-byte packet needs its own
  // chunk, so the fifth packet finds the ring buffer full.
  const std::string payload(200, 'd');
  RunOnOtherThread([&] {
    for (int i = 0; i < 8 && writer->drop_count() == 0; ++i)
      WritePacket(writer.get(), payload);
  });
  ASSERT_GT(writer->drop_count(), 0u);
  // kDrop does not wait.
  EXPECT_EQ(NumStalls(), 0u);
  task_runner_.RunUntilIdle();
  ReadPackets();

  // The first chunk after the loss carries kFlagDataLoss and is not reused.
  // The reader discards that packet, and the next packet starts in a chunk
  // without the flag without Flush().
  WritePacket(writer.get(), "in flagged chunk");
  WritePacket(writer.get(), "recovered");
  WritePacket(writer.get(), "after recovery");
  writer.reset();
  task_runner_.RunUntilIdle();

  const auto packets = ReadPackets();
  ASSERT_EQ(packets.size(), 2u);
  EXPECT_EQ(packets[0].packet.for_testing().str(), "recovered");
  EXPECT_NE(packets[0].previous_dropped, 0u);
  EXPECT_EQ(packets[1].packet.for_testing().str(), "after recovery");
  EXPECT_EQ(packets[1].previous_dropped, 0u);
}

// Failed claims leave reserved positions that only the reader can move past.
// A writer that drops after them must still ask for a drain, so the positions
// do not block later reservations.
TEST_F(TraceWriterV2ImplTest, DropAfterFailedClaimsRequestsDrain) {
  CreateRingBufferArbiter(/*num_chunks=*/4);
  // Every claim fails on a pinned chunk.
  ASSERT_TRUE(PinAllChunks(reader_ring_buffer_.get(), /*owner=*/99));

  auto writer = CreateWriter(BufferExhaustedPolicy::kDrop);
  WritePacket(writer.get(), "dropped");
  EXPECT_EQ(writer->drop_count(), 1u);
  EXPECT_EQ(reader_ring_buffer_->LoadRwPositionsRelaxed().second, 4u);
  // On the endpoint thread, the drop sends the request right away.
  EXPECT_EQ(num_drain_requests_, 1u);
}

// A kStall writer waits even before the service attaches the ring buffer. Here
// the service attaches it on the second drain request, as if traced were busy
// during the first wait. So the writer stalls twice and drops nothing.
TEST_F(TraceWriterV2ImplTest, StallWaitsForReaderThatAttachesLate) {
  CreateRingBufferArbiter(/*num_chunks=*/4);
  ON_CALL(endpoint_, DrainV2RingBuffer()).WillByDefault([this] {
    if (++num_drain_requests_ == 2)
      AttachReader();
    if (service_reader_attached_)
      Drain();
  });
  FillRingBufferOnOtherThread();
  auto writer = CreateWriter(BufferExhaustedPolicy::kStall);

  const std::string payload(200, 's');
  WritePacket(writer.get(), payload);
  EXPECT_EQ(writer->drop_count(), 0u);
  // The first wait times out. The reader ends the second one.
  EXPECT_EQ(NumStalls(), 2u);

  writer.reset();
  task_runner_.RunUntilIdle();
  const std::string filler(200, 'f');
  EXPECT_THAT(StringsOf(ReadPackets()),
              UnorderedElementsAre(filler, filler, filler, filler, payload));
}

TEST_F(TraceWriterV2ImplTest, StalledWriterDrainsOnEndpointThread) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/4);
  FillRingBufferOnOtherThread();
  auto writer = CreateWriter(BufferExhaustedPolicy::kStall);

  // No task runs here. The first wait sends its drain request right away.
  // After that, the requests before each new chunk keep the ring buffer from
  // filling again.
  const std::string payload(200, 's');
  for (int i = 0; i < 12; ++i)
    WritePacket(writer.get(), payload);
  EXPECT_EQ(writer->drop_count(), 0u);
  EXPECT_EQ(NumStalls(), 1u);
  writer.reset();
  task_runner_.RunUntilIdle();

  // The 4 packets of the filler and these 12.
  EXPECT_EQ(ReadPackets().size(), 16u);
}

// On another thread, a stalled writer posts its drain request. The endpoint
// thread runs the task, the reader frees space, and the writer continues.
TEST_F(TraceWriterV2ImplTest, StalledWriterOnOtherThreadDrainsThroughTasks) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/4);
  constexpr size_t kNumPackets = 12;
  auto writer_done = task_runner_.CreateCheckpoint("writer_done");
  uint64_t drop_count = 0;
  std::thread writer_thread([&] {
    auto writer = CreateWriter(BufferExhaustedPolicy::kStall);
    const std::string payload(200, 't');
    for (size_t i = 0; i < kNumPackets; ++i)
      WritePacket(writer.get(), payload);
    drop_count = writer->drop_count();
    writer.reset();
    task_runner_.PostTask(writer_done);
  });

  // This thread is the endpoint thread. It runs the drain tasks. The timeout
  // only detects a writer that stops making progress.
  task_runner_.RunUntilCheckpoint("writer_done", /*timeout_ms=*/30000);
  writer_thread.join();
  task_runner_.RunUntilIdle();
  Drain();

  EXPECT_EQ(drop_count, 0u);
  EXPECT_GT(num_drain_requests_, 0u);
  EXPECT_EQ(ReadPackets().size(), kNumPackets);
}

// If the reader detaches during a stall, the next check drops the packet.
// Without that check, kStall would wait 30 s and then crash.
TEST_F(TraceWriterV2ImplTest, StallEndsWhenReaderDetaches) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/4);
  // The service rejects the ring buffer instead of draining it.
  ON_CALL(endpoint_, DrainV2RingBuffer()).WillByDefault([this] {
    ++num_drain_requests_;
    arbiter_->DetachReader();
  });
  auto writer = CreateWriter(BufferExhaustedPolicy::kStall);

  // No task runs, so the ring buffer stays full. The first packet of |writer|
  // stalls on the endpoint thread.
  FillRingBufferOnOtherThread();
  WritePacket(writer.get(), std::string(200, 's'));
  EXPECT_EQ(writer->drop_count(), 1u);
  // One stall, one direct drain request. The writer then saw the detached
  // reader.
  EXPECT_EQ(NumStalls(), 1u);
  EXPECT_EQ(num_drain_requests_, 1u);
}

// After a drop, kStallThenDrop does not stall until a chunk carries the loss.
// Otherwise each dropped packet could cost another full timeout.
TEST_F(TraceWriterV2ImplTest, StallThenDropDoesNotStallWithPendingLoss) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/4);
  // The first request reaches the stall deadline without a drain. Later
  // requests drain.
  ON_CALL(endpoint_, DrainV2RingBuffer()).WillByDefault([this] {
    if (++num_drain_requests_ == 1) {
      g_fake_now += kStallTimeout;
      return;
    }
    Drain();
  });
  auto writer = CreateWriter(BufferExhaustedPolicy::kStallThenDrop);
  UseFakeClock(writer.get());
  // Each 200-byte packet needs its own chunk.
  const std::string payload(200, 'd');

  // No task runs, so the ring buffer stays full. The first wait reaches the
  // deadline, so the writer drops.
  FillRingBufferOnOtherThread();
  WritePacket(writer.get(), payload);
  ASSERT_EQ(writer->drop_count(), 1u);
  ASSERT_EQ(NumStalls(), 1u);

  // While the loss waits for its report, a full ring buffer drops at once.
  WritePacket(writer.get(), payload);
  EXPECT_EQ(writer->drop_count(), 1u);
  EXPECT_EQ(NumStalls(), 1u);

  // The service empties the ring buffer. The next chunk carries the loss.
  // Flush() lets go of that chunk, so the next packet needs a new one.
  Drain();
  WritePacket(writer.get(), "carries the loss");
  writer->Flush();

  // Without a pending loss, a full ring buffer stalls again. The stall drains
  // the ring buffer right away, so no packet is dropped.
  FillRingBufferOnOtherThread();
  WritePacket(writer.get(), payload);
  EXPECT_EQ(writer->drop_count(), 1u);
  EXPECT_EQ(NumStalls(), 2u);
}

// A rewrite of BeingWritten(0) moves the chunk's unreported loss flag to the
// relocated fragment. kStallThenDrop must see that loss too, and drop.
TEST_F(TraceWriterV2ImplTest, StallThenDropSeesLossInheritedByRelocation) {
  CreateRingBufferArbiter(/*num_chunks=*/2);
  // The service does not drain. Each request moves the clock past the stall
  // deadline, so the first full ring buffer drops after one wait.
  ON_CALL(endpoint_, DrainV2RingBuffer()).WillByDefault([this] {
    ++num_drain_requests_;
    g_fake_now += kStallTimeout;
  });
  auto writer = CreateWriter(BufferExhaustedPolicy::kStallThenDrop);
  UseFakeClock(writer.get());
  const std::string payload(200, 'd');
  for (int i = 0; i < 4 && writer->drop_count() == 0; ++i)
    WritePacket(writer.get(), payload);
  ASSERT_EQ(writer->drop_count(), 1u);
  ASSERT_EQ(NumStalls(), 1u);

  Drain();

  {
    // The claim puts the pending loss into the new chunk, as BeingWritten(0).
    auto packet = writer->NewTracePacket();
    packet->set_for_testing()->set_str("open");
    RunOnOtherThread([&] {
      auto other = CreateWriter();
      WritePacket(other.get(), payload);  // Fills the other chunk.
    });
    // The reader takes no fragment, so the flag moves with the relocation.
    reader_->Drain(/*max_positions=*/1);
  }  // Closing the fragment needs a new chunk. None is free.

  EXPECT_EQ(writer->drop_count(), 2u);
  // Only the first full ring buffer stalled.
  EXPECT_EQ(NumStalls(), 1u);
}

// --- Stall deadline ---
//
// These tests use the fake clock g_fake_now. Each one checks the exact number
// of drain requests or waits. Neither changes with spurious wakes or slow
// waits.

// Failed retries keep the deadline of their acquisition. Each request moves
// the clock by a third of the timeout. So the writer drops after the third
// request. If a retry restarted the deadline, the writer would keep waiting.
// The fourth request then frees space, so that error shows as a delivered
// packet, not as a hang.
TEST_F(TraceWriterV2ImplTest, StallDeadlineCoversAllRetries) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/4);
  ON_CALL(endpoint_, DrainV2RingBuffer()).WillByDefault([this] {
    if (++num_drain_requests_ <= 3) {
      g_fake_now += kStallTimeout / 3;
    } else {
      Drain();
    }
  });
  auto writer = CreateWriter(BufferExhaustedPolicy::kStallThenDrop);
  UseFakeClock(writer.get());

  // No task runs, so the first packet of |writer| stalls.
  FillRingBufferOnOtherThread();
  WritePacket(writer.get(), std::string(200, 'd'));

  EXPECT_EQ(writer->drop_count(), 1u);
  EXPECT_EQ(num_drain_requests_, 3u);

  // The header has each wait and its fake time.
  const SharedRingBuffer::RingBufferFullStats stats =
      reader_ring_buffer_->LoadRingBufferFullStatsRelaxed();
  EXPECT_EQ(stats.stalls, 3u);
  EXPECT_EQ(stats.stall_time_ms, static_cast<uint64_t>(kStallTimeout.count()));
}

// The same holds for the replacement acquisition of a relocation.
TEST_F(TraceWriterV2ImplTest, RelocationStallDeadlineCoversAllRetries) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/2);
  ON_CALL(endpoint_, DrainV2RingBuffer()).WillByDefault([this] {
    if (++num_drain_requests_ <= 3) {
      g_fake_now += kStallTimeout / 3;
    } else {
      Drain();
    }
  });
  auto writer = CreateWriter(BufferExhaustedPolicy::kStallThenDrop);
  UseFakeClock(writer.get());

  {
    auto packet = OpenPacketInScrapedChunk(writer.get());
  }  // Closing the fragment stalls until the deadline, then drops it.

  EXPECT_EQ(writer->drop_count(), 1u);
  EXPECT_EQ(num_drain_requests_, 3u);
}

// A claimed replacement starts a new acquisition with its own deadline:
//
//   time   event
//   -----  -------------------------------------------------------------
//   0 s    The first acquisition waits. Its deadline is 30 s.
//   20 s   A drain frees chunks. The writer claims one as the replacement.
//          Before the publication, the reader requests a rewrite of it,
//          and another writer takes the other free chunk. The second
//          acquisition waits. Its deadline is 50 s.
//   35 s   Past the first deadline. The second acquisition still waits.
//   35 s   A drain frees a chunk. The publication succeeds.
//
// With one deadline for both acquisitions, the writer would drop at 35 s.
TEST_F(TraceWriterV2ImplTest, RelocationDeadlineRestartsAfterReplacementClaim) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/2);
  ON_CALL(endpoint_, DrainV2RingBuffer()).WillByDefault([this] {
    ++num_drain_requests_;
    if (num_drain_requests_ == 1) {
      g_fake_now += base::TimeMillis(20000);
      Drain();
    } else if (num_drain_requests_ == 2) {
      g_fake_now += base::TimeMillis(15000);
    } else {
      Drain();
    }
  });
  auto writer = CreateWriter(BufferExhaustedPolicy::kStallThenDrop);
  UseFakeClock(writer.get());

  std::unique_ptr<SharedRingBufferWriter> blocker;
  bool rewrite_replacement = true;
  Internals::SetAfterReplacementClaimCallback(
      TraceWriterV2ImplTestPeer::GetRingBufferWriter(writer.get()), [&] {
        if (!rewrite_replacement)
          return;
        rewrite_replacement = false;
        const ChunkIndex replacement_idx = ChunkIndex::FromIndex(1);
        uint32_t observed =
            reader_ring_buffer_->LoadChunkStateWordAcquire(replacement_idx);
        EXPECT_EQ(ChunkStateOf(observed), ChunkState::kBeingWritten);
        EXPECT_TRUE(
            reader_ring_buffer_->TryRequestRewrite(replacement_idx, &observed));
        // Like the setup writers, |blocker| writes on another thread, and its
        // drain request finds the service busy.
        RunOnOtherThread([&] {
          blocker = std::make_unique<SharedRingBufferWriter>(
              arbiter_.get(), /*writer_id=*/98, kTargetBuffer);
          EXPECT_EQ(blocker->BeginFragment(1, false).result,
                    SharedRingBufferWriter::BeginFragmentResult::kSuccess);
        });
        RunDrainTasksWhileServiceIsBusy();
      });

  {
    auto packet = OpenPacketInScrapedChunk(writer.get());
  }  // Closing the fragment needs two replacement acquisitions.

  EXPECT_FALSE(rewrite_replacement);
  EXPECT_EQ(writer->drop_count(), 0u);
  EXPECT_EQ(NumStalls(), 3u);

  // Read the rest directly. The endpoint above does not drain every request.
  writer.reset();
  Drain();
  EXPECT_THAT(StringsOf(ReadPackets()),
              UnorderedElementsAre(std::string(200, 'a'), std::string(200, 'b'),
                                   "relocated"));
}

// A drop at the deadline also asks for a drain if the last round left
// unclaimed positions. Otherwise nothing would move past them: later attempts
// find the ring buffer full, reserve nothing, and ask for no drain.
TEST_F(TraceWriterV2ImplTest, DeadlineDropAfterFailedClaimsRequestsDrain) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/4);
  // Every claim fails on a pinned chunk. Each drain moves read_pos past the
  // reserved positions, but cannot free the chunks. The first request also
  // reaches the deadline.
  ASSERT_TRUE(PinAllChunks(reader_ring_buffer_.get(), /*owner=*/99));
  ON_CALL(endpoint_, DrainV2RingBuffer()).WillByDefault([this] {
    if (++num_drain_requests_ == 1)
      g_fake_now += kStallTimeout;
    Drain();
  });
  auto writer = CreateWriter(BufferExhaustedPolicy::kStallThenDrop);
  UseFakeClock(writer.get());

  WritePacket(writer.get(), "dropped");
  EXPECT_EQ(writer->drop_count(), 1u);
  // The stall sent one request. The drop sent one more, right away.
  EXPECT_EQ(num_drain_requests_, 2u);
}

// At the deadline, kStall aborts. The death test runs in a forked child, so
// the child creates the writer: a writer detects use after a fork.
TEST_F(TraceWriterV2ImplTest, StallDeadlineAbortsUnderStall) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/4);
  // The service never drains. The first request reaches the deadline.
  ON_CALL(endpoint_, DrainV2RingBuffer()).WillByDefault([] {
    g_fake_now += kStallTimeout;
  });

  const std::string payload(200, 's');
  EXPECT_DEATH_IF_SUPPORTED(
      {
        auto writer = CreateWriter(BufferExhaustedPolicy::kStall);
        UseFakeClock(writer.get());
        for (int i = 0; i < 8; ++i)
          WritePacket(writer.get(), payload);
      },
      "possible deadlock");
}

// --- Relocation ---

// A relocation that finds no free chunk waits like a new fragment does. The
// drain frees a chunk, and the packet arrives intact.
TEST_F(TraceWriterV2ImplTest, RelocationWaitsForSpaceThenPublishes) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/2);
  auto writer = CreateWriter(BufferExhaustedPolicy::kStall);
  {
    auto packet = OpenPacketInScrapedChunk(writer.get());
    EXPECT_EQ(num_drain_requests_, 0u);
  }  // Closing the fragment stalls once. The stall drains right away.

  EXPECT_EQ(NumStalls(), 1u);
  EXPECT_EQ(writer->drop_count(), 0u);
  writer.reset();
  task_runner_.RunUntilIdle();
  Drain();

  const auto packets = ReadPackets();
  EXPECT_THAT(StringsOf(packets),
              UnorderedElementsAre(std::string(200, 'a'), std::string(200, 'b'),
                                   "relocated"));
  for (const ReadPacket& read : packets)
    EXPECT_EQ(read.previous_dropped, 0u);
}

// Under kDrop, a relocation that finds no free chunk drops the fragment. The
// rest of the packet goes to the drop buffer, and the next chunk reports the
// loss.
TEST_F(TraceWriterV2ImplTest, RelocationDropDiscardsPacketAndReportsLoss) {
  CreateRingBufferArbiterWithReader(/*num_chunks=*/2);
  auto writer = CreateWriter(BufferExhaustedPolicy::kDrop);
  {
    auto packet = OpenPacketInScrapedChunk(writer.get());
    // This field does not fit the chunk. Closing the fragment needs the
    // relocation, which drops it. The rest goes to the drop buffer.
    packet->set_for_testing()->set_str(std::string(300, 'x'));
    EXPECT_EQ(writer->drop_count(), 1u);
  }
  // kDrop does not wait, and the drop asked for a drain right away.
  EXPECT_EQ(num_drain_requests_, 1u);
  EXPECT_EQ(NumStalls(), 0u);

  // The drain freed the ring buffer. The first chunk after the loss carries
  // kFlagDataLoss and is not reused, so the next packet lands in a chunk
  // without the flag without Flush().
  WritePacket(writer.get(), "in flagged chunk");
  WritePacket(writer.get(), "recovered");
  writer.reset();
  task_runner_.RunUntilIdle();

  const auto packets = ReadPackets();
  EXPECT_THAT(StringsOf(packets),
              UnorderedElementsAre(std::string(200, 'a'), std::string(200, 'b'),
                                   "recovered"));
  for (const ReadPacket& read : packets) {
    if (read.packet.for_testing().str() == "recovered")
      EXPECT_NE(read.previous_dropped, 0u);
  }

  // The writer counted the packet that it dropped.
  const SharedRingBuffer::RingBufferFullStats full =
      reader_ring_buffer_->LoadRingBufferFullStatsRelaxed();
  EXPECT_EQ(full.dropped_packets, 1u);
}

// --- Counters ---

// Consecutive dropped packets count as one drop, as in TraceWriterImpl.
// A new drop after a packet that fits counts again.
TEST_F(TraceWriterV2ImplTest, DropCountCountsEachLossOnce) {
  // Without a reader, kDrop does not wait and nothing frees space.
  CreateRingBufferArbiter(/*num_chunks=*/4);
  auto writer = CreateWriter(BufferExhaustedPolicy::kDrop);
  // Each 200-byte packet needs its own chunk.
  const std::string payload(200, 'd');
  for (int i = 0; i < 4; ++i)
    WritePacket(writer.get(), payload);
  EXPECT_EQ(writer->drop_count(), 0u);

  // The first packet loses its tail. The next two packets get no chunk.
  for (int i = 0; i < 3; ++i)
    WritePacket(writer.get(), payload);
  EXPECT_EQ(writer->drop_count(), 1u);

  // Free the ring buffer. The next packet fits and ends the drop.
  AttachReader();
  Drain();
  WritePacket(writer.get(), "fits");
  EXPECT_EQ(writer->drop_count(), 1u);

  // Fill it again from another thread, whose drain requests wait in tasks.
  RunOnOtherThread([&] {
    for (int i = 0; i < 8 && writer->drop_count() == 1; ++i)
      WritePacket(writer.get(), payload);
  });
  EXPECT_EQ(writer->drop_count(), 2u);
}

// The writer adds dropped packets to the ring buffer header when it flushes or
// stops dropping, so a writer that drops every packet does not write to the
// shared header each time.
TEST_F(TraceWriterV2ImplTest, DroppedPacketsReachRingBufferHeader) {
  // Without a reader nothing frees space, so kDrop does not wait.
  CreateRingBufferArbiter(/*num_chunks=*/4);
  auto writer = CreateWriter(BufferExhaustedPolicy::kDrop);
  auto dropped_packets_in_header = [this] {
    return reader_ring_buffer_->LoadRingBufferFullStatsRelaxed()
        .dropped_packets;
  };
  // Each 200-byte packet needs its own chunk.
  const std::string payload(200, 'd');
  for (int i = 0; i < 4; ++i)
    WritePacket(writer.get(), payload);
  ASSERT_EQ(writer->drop_count(), 0u);

  // The ring buffer is full, so every packet is dropped. The header does not
  // have them yet.
  for (int i = 0; i < 5; ++i)
    WritePacket(writer.get(), payload);
  EXPECT_EQ(dropped_packets_in_header(), 0u);

  // Flush() adds them.
  writer->Flush();
  EXPECT_EQ(dropped_packets_in_header(), 5u);

  // So does the next packet that fits, which ends the drop.
  for (int i = 0; i < 2; ++i)
    WritePacket(writer.get(), payload);
  AttachReader();
  Drain();
  WritePacket(writer.get(), "fits");
  EXPECT_EQ(dropped_packets_in_header(), 7u);
  // All these packets are one drop for drop_count().
  EXPECT_EQ(writer->drop_count(), 1u);
}

// written() counts the packet bytes in all fragments. It does not count
// chunk headers or size entries.
TEST_F(TraceWriterV2ImplTest, WrittenCountsPacketBytes) {
  CreateRingBufferArbiter(/*num_chunks=*/8);
  auto writer = CreateWriter();
  WritePacket(writer.get(), "first");
  const uint64_t written_before = writer->written();

  // Finalize() returns the size of the packet. The packet crosses chunks.
  uint32_t packet_size = 0;
  {
    auto packet = writer->NewTracePacket();
    packet->set_for_testing()->set_str(std::string(600, 'w'));
    packet_size = packet->Finalize();
  }
  EXPECT_GT(packet_size, 600u);
  EXPECT_EQ(writer->written() - written_before, packet_size);
}

// --- Destruction ---

// The destructor finishes the open packet, publishes it and flushes, as
// TraceWriterBase documents. Then it releases the WriterID.
TEST_F(TraceWriterV2ImplTest, DestructionPublishesFlushesThenReleasesWriterId) {
  // With 8 chunks, one packet stays below the drain threshold.
  CreateRingBufferArbiterWithReader(/*num_chunks=*/8);
  auto writer = CreateWriter();
  EXPECT_NE(writer->writer_id(), 0u);

  // A raw stream packet stays open until FinishTracePacket(). So only the
  // destructor can publish it.
  protos::gen::TracePacket raw_packet;
  raw_packet.mutable_for_testing()->set_str("last");
  const std::string raw_bytes = raw_packet.SerializeAsString();
  {
    auto packet = writer->NewTracePacket();
    packet.TakeStreamWriter()->WriteBytes(
        reinterpret_cast<const uint8_t*>(raw_bytes.data()), raw_bytes.size());
  }
  task_runner_.RunUntilIdle();
  EXPECT_EQ(num_drain_requests_, 0u);

  // The live WriterID keeps the SMB arbiter, and so the endpoint, alive.
  EXPECT_FALSE(smb_arbiter_->TryShutdown());
  writer.reset();
  EXPECT_TRUE(smb_arbiter_->TryShutdown());

  // No manual drain: the destructor's flush must deliver the packet.
  task_runner_.RunUntilIdle();
  EXPECT_EQ(num_drain_requests_, 1u);
  const auto packets = ReadPackets();
  ASSERT_EQ(packets.size(), 1u);
  EXPECT_EQ(packets[0].packet.for_testing().str(), "last");
}

}  // namespace
}  // namespace perfetto::tracing_v2
