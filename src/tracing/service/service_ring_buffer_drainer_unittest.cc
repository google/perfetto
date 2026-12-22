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

#include "src/tracing/service/service_ring_buffer_drainer.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "perfetto/ext/tracing/core/basic_types.h"
#include "perfetto/ext/tracing/core/client_identity.h"
#include "perfetto/ext/tracing/core/trace_packet.h"
#include "src/tracing/service/trace_buffer_v2.h"
#include "src/tracing/test/fake_packet.h"
#include "src/tracing/v2/shared_ring_buffer.h"
#include "src/tracing/v2/shared_ring_buffer_abi.h"
#include "src/tracing/v2/shared_ring_buffer_reader.h"
#include "src/tracing/v2/shared_ring_buffer_test_utils.h"
#include "test/gtest_and_gmock.h"

#include "protos/perfetto/trace/perfetto/tracing_v2_producer_stats.gen.h"
#include "protos/perfetto/trace/test_event.gen.h"
#include "protos/perfetto/trace/trace_packet.gen.h"

namespace perfetto::tracing_v2 {

namespace test {

// Reaches the reader of a ServiceRingBufferDrainer.
class ServiceRingBufferDrainerTestPeer {
 public:
  static SharedRingBufferReader* reader(ServiceRingBufferDrainer* drainer) {
    return &drainer->reader_;
  }
};

}  // namespace test

namespace {

using Internals = test::SharedRingBufferInternalsForTest;
using test::MakeWriter;
using test::WriteFragment;

constexpr uint32_t kNumChunks = 4;
constexpr uint32_t kChunkSize = 256;
constexpr ProducerID kProducer = 42;
constexpr WriterID kWriter = 3;
constexpr BufferID kBuffer = 7;
constexpr BufferID kForbiddenBuffer = 9;

// A TracePacket with for_testing.str = |value|, in the proto-group encoding
// that ring buffer writers emit. TraceBufferV2 rewrites it on readback.
std::string Packet(const std::string& value) {
  return std::string("\xa3\x38\x0a") + static_cast<char>(value.size()) + value +
         '\x04';
}

// Stands in for ProducerEndpointImpl. It authorizes one destination.
class FakeDelegate : public ServiceRingBufferDrainer::Delegate {
 public:
  TraceBuffer* GetV2RingBufferDestination(BufferID id) override {
    if (on_get_destination)
      on_get_destination();
    return id == kBuffer ? buffer.get() : nullptr;
  }
  void ForEachV2RingBufferDestination(
      const std::function<void(TraceBuffer&)>& callback) override {
    callback(*buffer);
  }
  void OnRingBufferChunksDiscarded(uint64_t count) override {
    chunks_discarded += count;
  }

  std::unique_ptr<TraceBufferV2> buffer =
      TraceBufferV2::Create(64 * 1024, TraceBuffer::kOverwrite);
  std::function<void()> on_get_destination;
  uint64_t chunks_discarded = 0;
};

struct ReadPacket {
  std::string str;
  ProducerID producer_id = 0;
  WriterID writer_id = 0;
  bool previous_packet_dropped = false;
};

class ServiceRingBufferDrainerTest : public testing::Test {
 protected:
  ServiceRingBufferDrainerTest() {
    // The writers' view and the drainer's view share the same bytes, as the
    // producer and the service do.
    drainer_ = std::make_unique<ServiceRingBufferDrainer>(
        ring_buffer_.arbiter()->memory(), kChunkSize,
        /*drain_occupancy_threshold=*/kNumChunks, kProducer,
        ClientIdentity(1000, 1001), &delegate_);
  }

  std::vector<ReadPacket> ReadPackets() {
    std::vector<ReadPacket> packets;
    TraceBufferV2* buffer = delegate_.buffer.get();
    buffer->BeginRead();
    for (;;) {
      TracePacket packet;
      TraceBuffer::PacketSequenceProperties sequence{};
      uint32_t dropped = 0;
      if (!buffer->ReadNextTracePacket(&packet, &sequence, &dropped))
        break;
      protos::gen::TracePacket decoded;
      EXPECT_TRUE(decoded.ParseFromString(packet.GetRawBytesForTesting()));
      packets.push_back({decoded.for_testing().str(),
                         sequence.producer_id_trusted, sequence.writer_id,
                         dropped != 0});
    }
    return packets;
  }

  uint32_t ReadPos() { return Internals::GetReadPos(ring_buffer_.get()); }

  protos::gen::ExperimentalTracingV2ProducerStats Stats() {
    protos::gen::ExperimentalTracingV2ProducerStats stats;
    drainer_->FillStats(&stats);
    return stats;
  }

  FakeDelegate delegate_;
  test::SharedRingBufferForTesting ring_buffer_{kNumChunks, kChunkSize};
  std::unique_ptr<ServiceRingBufferDrainer> drainer_;
};

TEST_F(ServiceRingBufferDrainerTest, DrainsIntoDestination) {
  SharedRingBufferWriter writer =
      MakeWriter(ring_buffer_.arbiter(), kWriter, kBuffer);
  ASSERT_TRUE(WriteFragment(&writer, Packet("first")));
  ASSERT_TRUE(WriteFragment(&writer, Packet("second")));
  writer.FinishCurrentChunk();

  EXPECT_FALSE(drainer_->Drain());

  EXPECT_EQ(ReadPos(), 1u);
  EXPECT_EQ(delegate_.chunks_discarded, 0u);
  const auto packets = ReadPackets();
  ASSERT_EQ(packets.size(), 2u);
  EXPECT_EQ(packets[0].str, "first");
  EXPECT_EQ(packets[1].str, "second");
  for (const ReadPacket& packet : packets) {
    // The drainer stamps its own trusted producer ID.
    EXPECT_EQ(packet.producer_id, kProducer);
    EXPECT_EQ(packet.writer_id, kWriter);
    EXPECT_FALSE(packet.previous_packet_dropped);
  }

  const auto stats = Stats();
  EXPECT_EQ(stats.chunk_size_bytes(), kChunkSize);
  EXPECT_EQ(stats.num_chunks(), kNumChunks);
  EXPECT_EQ(stats.chunks_read(), 1u);
  EXPECT_EQ(stats.bytes_read(),
            Packet("first").size() + Packet("second").size());
  EXPECT_EQ(stats.drain_passes(), 1u);
  EXPECT_EQ(stats.drain_max_time_ns(), stats.drain_time_ns());
}

TEST_F(ServiceRingBufferDrainerTest, DiscardsInvalidWriterIds) {
  // Writer ID 0 and IDs above kMaxWriterID fit in the state word, but no
  // producer can own them.
  for (WriterID writer_id :
       {WriterID{0}, static_cast<WriterID>(kMaxWriterID + 1)}) {
    const uint32_t chunk_pos = ring_buffer_->TryReserveWritePos().chunk_pos;
    Internals::SetChunkStateWord(
        ring_buffer_.get(), ChunkIndex::FromPosition(chunk_pos, kNumChunks),
        MakeDataStateWord(ChunkState::kComplete, ChunkFormat::kTargetBuffer, 0,
                          1, writer_id));
  }

  drainer_->Drain();

  EXPECT_EQ(ReadPos(), 2u);
  EXPECT_EQ(delegate_.chunks_discarded, 2u);
  EXPECT_EQ(Stats().invalid_writer_chunks(), 2u);
  EXPECT_TRUE(ReadPackets().empty());
}

TEST_F(ServiceRingBufferDrainerTest, ForbiddenDestinationRecordsLoss) {
  SharedRingBufferWriter allowed =
      MakeWriter(ring_buffer_.arbiter(), kWriter, kBuffer);
  ASSERT_TRUE(WriteFragment(&allowed, Packet("before")));
  allowed.FinishCurrentChunk();
  SharedRingBufferWriter forbidden =
      MakeWriter(ring_buffer_.arbiter(), kWriter, kForbiddenBuffer);
  ASSERT_TRUE(WriteFragment(&forbidden, Packet("forbidden")));
  forbidden.FinishCurrentChunk();
  ASSERT_TRUE(WriteFragment(&allowed, Packet("after")));
  allowed.FinishCurrentChunk();

  drainer_->Drain();

  // The service drops the chunk before any trace buffer sees it. The
  // writer's sequence in the allowed buffer shows the gap.
  EXPECT_EQ(delegate_.chunks_discarded, 1u);
  EXPECT_EQ(Stats().invalid_destination_chunks(), 1u);
  const auto packets = ReadPackets();
  ASSERT_EQ(packets.size(), 2u);
  EXPECT_EQ(packets[0].str, "before");
  EXPECT_FALSE(packets[0].previous_packet_dropped);
  EXPECT_EQ(packets[1].str, "after");
  EXPECT_TRUE(packets[1].previous_packet_dropped);
}

TEST_F(ServiceRingBufferDrainerTest, ProducerLossIsNotAServiceDiscard) {
  SharedRingBufferWriter writer =
      MakeWriter(ring_buffer_.arbiter(), kWriter, kBuffer);
  ASSERT_TRUE(WriteFragment(&writer, Packet("before")));
  writer.FinishCurrentChunk();
  drainer_->Drain();

  // The writer flags its next chunk. The reader drops that chunk's fragments.
  writer.RecordDataLoss();
  ASSERT_TRUE(WriteFragment(&writer, Packet("lost")));
  writer.FinishCurrentChunk();
  drainer_->Drain();

  ASSERT_TRUE(WriteFragment(&writer, Packet("after")));
  writer.FinishCurrentChunk();
  drainer_->Drain();

  EXPECT_EQ(delegate_.chunks_discarded, 0u);
  EXPECT_EQ(Stats().data_loss_chunks(), 1u);
  const auto packets = ReadPackets();
  ASSERT_EQ(packets.size(), 2u);
  EXPECT_EQ(packets[0].str, "before");
  EXPECT_EQ(packets[1].str, "after");
  EXPECT_TRUE(packets[1].previous_packet_dropped);
}

// The trace buffer can refuse a chunk that the reader delivered. Here the
// writer ID already has SMB chunks in the buffer.
TEST_F(ServiceRingBufferDrainerTest, CountsChunksRejectedByTraceBuffer) {
  FakeChunk(delegate_.buffer.get(), kProducer, kWriter, ChunkID(0))
      .AddPacket(4, 'a')
      .CopyIntoTraceBuffer();

  SharedRingBufferWriter writer =
      MakeWriter(ring_buffer_.arbiter(), kWriter, kBuffer);
  ASSERT_TRUE(WriteFragment(&writer, Packet("rejected")));
  writer.FinishCurrentChunk();
  drainer_->Drain();

  const auto stats = Stats();
  EXPECT_EQ(stats.chunks_read(), 1u);
  EXPECT_EQ(stats.trace_buffer_rejected_chunks(), 1u);
  EXPECT_EQ(delegate_.buffer->stats().abi_violations(), 1u);
}

TEST_F(ServiceRingBufferDrainerTest, MalformedAndUnknownChunksAreDiscards) {
  const struct {
    ChunkFormat format;
    uint32_t num_fragments;
  } kChunks[] = {
      // 255 one-byte sizes do not fit in a 256-byte chunk.
      {ChunkFormat::kTargetBuffer, 255},
      {ChunkFormat::kReservedRouting, 1},
  };
  for (const auto& chunk : kChunks) {
    const uint32_t chunk_pos = ring_buffer_->TryReserveWritePos().chunk_pos;
    Internals::SetChunkStateWord(
        ring_buffer_.get(), ChunkIndex::FromPosition(chunk_pos, kNumChunks),
        MakeDataStateWord(ChunkState::kComplete, chunk.format, 0,
                          chunk.num_fragments, kWriter));
  }

  drainer_->Drain();

  EXPECT_EQ(ReadPos(), 2u);
  EXPECT_EQ(delegate_.chunks_discarded, 2u);
  EXPECT_EQ(delegate_.buffer->stats().abi_violations(), 0u);
  const auto stats = Stats();
  EXPECT_EQ(stats.malformed_chunks(), 1u);
  EXPECT_EQ(stats.unsupported_format_chunks(), 1u);
  EXPECT_EQ(stats.positions_skipped(), 2u);
}

TEST_F(ServiceRingBufferDrainerTest, ProtocolErrorIsAnAbiViolation) {
  SharedRingBufferWriter writer =
      MakeWriter(ring_buffer_.arbiter(), kWriter, kBuffer);
  ASSERT_TRUE(WriteFragment(&writer, Packet("corrupt")));
  writer.FinishCurrentChunk();
  Internals::SetChunkStateWord(ring_buffer_.get(), ChunkIndex::FromIndex(0),
                               static_cast<uint32_t>(ChunkState::kReserved5));

  EXPECT_FALSE(drainer_->Drain());
  EXPECT_EQ(delegate_.buffer->stats().abi_violations(), 1u);

  // The reader stays stopped. Later drains read and count nothing.
  ASSERT_TRUE(WriteFragment(&writer, Packet("ignored")));
  writer.FinishCurrentChunk();
  EXPECT_FALSE(drainer_->Drain());
  EXPECT_EQ(ReadPos(), 0u);
  EXPECT_EQ(delegate_.buffer->stats().abi_violations(), 1u);
  EXPECT_TRUE(ReadPackets().empty());

  // Only the first drain ran the reader.
  EXPECT_EQ(Stats().drain_passes(), 1u);
}

TEST_F(ServiceRingBufferDrainerTest, LostRacesRequestAnotherDrain) {
  SharedRingBufferWriter writer =
      MakeWriter(ring_buffer_.arbiter(), kWriter, kBuffer);
  ASSERT_TRUE(WriteFragment(&writer, Packet("first")));
  writer.FinishCurrentChunk();
  ASSERT_TRUE(WriteFragment(&writer, Packet("second")));
  writer.FinishCurrentChunk();

  // At position 1, flip the chunk between Complete and BeingWritten before
  // each reader transition. The reader loses every attempt at that position.
  SharedRingBufferReader* reader =
      test::ServiceRingBufferDrainerTestPeer::reader(drainer_.get());
  Internals::SetBeforeStateTransitionCallback(reader, [&] {
    if (reader->read_pos() == 0)
      return;
    const ChunkIndex chunk_idx = ChunkIndex::FromIndex(1);
    uint32_t word = ring_buffer_->LoadChunkStateWordAcquire(chunk_idx);
    if (ChunkStateOf(word) == ChunkState::kComplete) {
      ASSERT_TRUE(ring_buffer_->TryReacquireChunkForWriting(chunk_idx, word));
    } else {
      ASSERT_TRUE(ring_buffer_->TryReleaseChunkAsComplete(
          chunk_idx, ReplaceChunkState(word, ChunkState::kComplete), &word));
    }
  });

  EXPECT_TRUE(drainer_->Drain());
  EXPECT_TRUE(drainer_->Drain());
  EXPECT_EQ(ReadPos(), 1u);

  // The caller can retry once the writer stops winning the transition.
  Internals::SetBeforeStateTransitionCallback(reader, {});
  EXPECT_FALSE(drainer_->Drain());
  EXPECT_EQ(ReadPos(), 2u);

  const auto packets = ReadPackets();
  ASSERT_EQ(packets.size(), 2u);
  EXPECT_EQ(packets[0].str, "first");
  EXPECT_EQ(packets[1].str, "second");
}

TEST_F(ServiceRingBufferDrainerTest, PublishesReadPosEveryDrainThreshold) {
  // Use a threshold of 2 on a 4-chunk ring and fill all 4 chunks.
  // One Drain() pass publishes read_pos after 2 chunks and again at 4.
  drainer_ = std::make_unique<ServiceRingBufferDrainer>(
      ring_buffer_.arbiter()->memory(), kChunkSize,
      /*drain_occupancy_threshold=*/2, kProducer, ClientIdentity(1000, 1001),
      &delegate_);
  SharedRingBufferWriter writer =
      MakeWriter(ring_buffer_.arbiter(), kWriter, kBuffer);
  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(WriteFragment(&writer, Packet("pkt")));
    writer.FinishCurrentChunk();
  }

  std::vector<uint32_t> observed_read_pos;
  SharedRingBufferReader* reader =
      test::ServiceRingBufferDrainerTestPeer::reader(drainer_.get());
  Internals::SetBeforeStateTransitionCallback(
      reader, [&] { observed_read_pos.push_back(ReadPos()); });

  EXPECT_TRUE(drainer_->Drain());
  EXPECT_THAT(observed_read_pos, testing::ElementsAre(0u, 0u, 2u, 2u));
  EXPECT_EQ(ReadPos(), 4u);
}

}  // namespace
}  // namespace perfetto::tracing_v2
