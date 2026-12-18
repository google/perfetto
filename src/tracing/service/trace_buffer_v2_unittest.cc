/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include <string.h>

#include <algorithm>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <random>
#include <sstream>
#include <vector>

#include "perfetto/ext/base/paged_memory.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/utils.h"
#include "perfetto/ext/tracing/core/basic_types.h"
#include "perfetto/ext/tracing/core/client_identity.h"
#include "perfetto/ext/tracing/core/shared_memory_abi.h"
#include "perfetto/ext/tracing/core/trace_packet.h"
#include "perfetto/ext/tracing/core/tracing_service.h"
#include "perfetto/protozero/proto_decoder.h"
#include "perfetto/protozero/proto_utils.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"
#include "src/base/test/vm_test_utils.h"
#include "src/tracing/service/trace_buffer_v2.h"
#include "src/tracing/test/fake_packet.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {

using DataLossReason = protos::pbzero::TracePacket_DataLossReason;
using ::testing::ContainerEq;
using ::testing::ElementsAre;
using ::testing::IsEmpty;
using ::testing::UnorderedElementsAre;

class TraceBufferV2Test : public testing::Test {
 public:
  static constexpr uint8_t kContFromPrevChunk =
      SharedMemoryABI::ChunkHeader::kFirstPacketContinuesFromPrevChunk;
  static constexpr uint8_t kContOnNextChunk =
      SharedMemoryABI::ChunkHeader::kLastPacketContinuesOnNextChunk;
  static constexpr uint8_t kChunkNeedsPatching =
      SharedMemoryABI::ChunkHeader::kChunkNeedsPatching;

  size_t sequence_count() {
    auto& states = trace_buffer()->sequence_states_;
    return static_cast<size_t>(std::distance(states.begin(), states.end()));
  }
  size_t empty_sequence_count() {
    size_t count = 0;
    for (const auto& [_, seq] : trace_buffer()->sequence_states_) {
      if (seq.chunks.empty())
        count++;
    }
    return count;
  }
  // Doesn't use Find(), because a lookup would count as a use.
  bool has_sequence(ProducerID p, WriterID w) {
    const ProducerAndWriterID key = MkProducerAndWriterID(p, w);
    for (const auto& [seq_key, _] : trace_buffer()->sequence_states_) {
      if (seq_key == key)
        return true;
    }
    return false;
  }

  // The TEST_F subclasses do not inherit friendship, so expose the private
  // staging operation through this fixture.
  bool WriteWouldWrapOrOverwrite(size_t payload_size) {
    return trace_buffer()->WriteWouldWrapOrOverwrite(payload_size);
  }

  void TearDown() override {
    // Test that the used_size() logic works and that all the data after that
    // is zero-filled.
    if (trace_buffer_) {
      ASSERT_LE(trace_buffer_->used_size(), trace_buffer_->size());
      ASSERT_TRUE(IsUnusedTailZero());
    }
  }

  // Returns true if [used_size(), size()) is zero-filled.
  // The reads fault released pages in, so check residency before this call.
  bool IsUnusedTailZero() {
    trace_buffer()->data_.EnsureCommitted(trace_buffer_->size());
    const uint8_t* data = GetBufData(*trace_buffer_);
    return std::all_of(data + trace_buffer_->used_size(),
                       data + trace_buffer_->size(),
                       [](uint8_t b) { return b == 0; });
  }

  FakeChunk CreateChunk(ProducerID p, WriterID w, ChunkID c) {
    return FakeChunk(trace_buffer_.get(), p, w, c);
  }

  void ResetBuffer(
      size_t size_,
      TraceBuffer::OverwritePolicy policy = TraceBuffer::kOverwrite) {
    trace_buffer_ = TraceBufferV2::Create(size_, policy);
    ASSERT_TRUE(trace_buffer_);
  }

  bool TryPatchChunkContents(ProducerID p,
                             WriterID w,
                             ChunkID c,
                             std::vector<TraceBuffer::Patch> patches,
                             bool other_patches_pending = false) {
    return trace_buffer_->TryPatchChunkContents(
        p, w, c, patches.data(), patches.size(), other_patches_pending);
  }

  static std::vector<FakePacketFragment> ReadPacket(
      const std::unique_ptr<TraceBuffer>& buf,
      TraceBuffer::PacketSequenceProperties* sequence_properties = nullptr,
      uint32_t* previous_packet_dropped = nullptr) {
    std::vector<FakePacketFragment> fragments;
    TracePacket packet;
    TraceBuffer::PacketSequenceProperties ignored_sequence_properties{};
    uint32_t ignored_previous_packet_dropped;
    if (!buf->ReadNextTracePacket(
            &packet,
            sequence_properties ? sequence_properties
                                : &ignored_sequence_properties,
            previous_packet_dropped ? previous_packet_dropped
                                    : &ignored_previous_packet_dropped)) {
      return fragments;
    }
    for (const Slice& slice : packet.slices())
      fragments.emplace_back(slice.start, slice.size);
    return fragments;
  }

  std::vector<FakePacketFragment> ReadPacket(
      TraceBuffer::PacketSequenceProperties* sequence_properties = nullptr,
      uint32_t* previous_packet_dropped = nullptr) {
    return ReadPacket(trace_buffer_, sequence_properties,
                      previous_packet_dropped);
  }

  void AppendChunks(
      std::initializer_list<std::tuple<ProducerID, WriterID, ChunkID>> chunks) {
    for (const auto& c : chunks) {
      char seed =
          static_cast<char>(std::get<0>(c) + std::get<1>(c) + std::get<2>(c));
      CreateChunk(std::get<0>(c), std::get<1>(c), std::get<2>(c))
          .AddPacket(4, seed)
          .CopyIntoTraceBuffer();
    }
  }

  void SuppressClientDchecksForTesting() {
    trace_buffer()->suppress_client_dchecks_for_testing_ = true;
  }

  uint8_t* GetBufData(const TraceBuffer& buf) {
    return static_cast<const TraceBufferV2&>(buf).begin();
  }

  size_t size_to_end() { return trace_buffer()->size_to_end(); }

  struct RecordedPacket {
    std::vector<FakePacketFragment> frags;
    uint32_t loss = 0;
  };

  // Fills the tail with filler chunks, then writes one |outer_size| chunk at
  // offset 0, which overwrites the head of the buffer.
  void WrapAndOverwrite(size_t outer_size) {
    const ProducerID kFiller(99);
    ChunkID id = 0;
    while (size_to_end() > 0) {
      const size_t chunk_outer = std::min<size_t>(size_to_end(), 1024);
      FakeChunk chunk = CreateChunk(kFiller, WriterID(1), id++);
      if (chunk_outer > 16)
        chunk.AddPacket(chunk_outer - 16, 'f');
      ASSERT_EQ(chunk_outer, chunk.CopyIntoTraceBuffer());
    }
    ASSERT_EQ(outer_size, CreateChunk(kFiller, WriterID(1), id)
                              .AddPacket(outer_size - 16, 'w')
                              .CopyIntoTraceBuffer());
  }

  // Reads back the whole buffer and returns only the packets of |producer|.
  std::vector<RecordedPacket> ReadAllPacketsFor(ProducerID producer) {
    std::vector<RecordedPacket> packets;
    trace_buffer()->BeginRead();
    for (;;) {
      TraceBuffer::PacketSequenceProperties props{};
      uint32_t loss = 0;
      std::vector<FakePacketFragment> frags = ReadPacket(&props, &loss);
      if (frags.empty())
        break;
      if (props.producer_id_trusted == producer)
        packets.push_back({std::move(frags), loss});
    }
    return packets;
  }

  // On overwrite, the packets are parsed one by one only if there is a
  // ProtoVM. Otherwise ChunkSeqReader fast-forwards over all the fragments
  // after the first one of each chunk. The Overwrite_* tests run both cases.
  void ResetBufferForOverwrite(bool with_protovm) {
    ResetBuffer(4096);
    if (with_protovm)
      trace_buffer()->protovms()->MaybeSetUp("test", "", 1024, ProducerID(1));
  }

  TraceBufferV2* trace_buffer() {
    return static_cast<TraceBufferV2*>(trace_buffer_.get());
  }

 protected:
  std::unique_ptr<TraceBuffer> trace_buffer_;
};

// ----------------------
// Main TraceBufferV2 tests
// ----------------------

// Note for the test code: remember that the resulting size of a chunk is:
// SUM(packets) + 16 (that is sizeof(ChunkRecord)).
// Also remember that chunks are rounded up to 16. So, unless we are testing the
// rounding logic, might be a good idea to create chunks of that size.

TEST_F(TraceBufferV2Test, ReadWrite_EmptyBuffer) {
  ResetBuffer(4096);
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// On each iteration writes a fixed-size chunk and reads it back.
TEST_F(TraceBufferV2Test, ReadWrite_Simple) {
  ResetBuffer(64 * 1024);
  for (ChunkID chunk_id = 0; chunk_id < 1000; chunk_id++) {
    char seed = static_cast<char>(chunk_id);
    CreateChunk(ProducerID(1), WriterID(1), chunk_id)
        .AddPacket(42, seed)
        .CopyIntoTraceBuffer();
    trace_buffer()->BeginRead();
    ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(42, seed)));
    ASSERT_THAT(ReadPacket(), IsEmpty());
    EXPECT_EQ(chunk_id + 1u, trace_buffer()->stats().chunks_written());
    EXPECT_EQ(trace_buffer()->stats().chunks_written(),
              trace_buffer()->stats().chunks_read());
    EXPECT_LT(0u, trace_buffer()->stats().bytes_written());
    EXPECT_EQ(trace_buffer()->stats().bytes_written(),
              trace_buffer()->stats().bytes_read());
    EXPECT_EQ(0u, trace_buffer()->stats().padding_bytes_written());
    EXPECT_EQ(0u, trace_buffer()->stats().padding_bytes_cleared());
  }
}

TEST_F(TraceBufferV2Test, ReadWrite_OneChunkPerWriter) {
  for (int8_t num_writers = 1; num_writers <= 10; num_writers++) {
    ResetBuffer(4096);
    for (char i = 1; i <= num_writers; i++) {
      ASSERT_EQ(32u, CreateChunk(ProducerID(i), WriterID(i), ChunkID(i))
                         .AddPacket(32 - 16, i)
                         .CopyIntoTraceBuffer());
    }

    // The expected read sequence now is: c3, c4, c5.
    trace_buffer()->BeginRead();
    for (char i = 1; i <= num_writers; i++)
      ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32 - 16, i)));
    ASSERT_THAT(ReadPacket(), IsEmpty());
  }  // for(num_writers)
}

// Writes chunk that up filling the buffer precisely until the end, like this:
// [ c0: 512 ][ c1: 512 ][ c2: 1024 ][ c3: 2048 ]
// | ---------------- 4k buffer --------------- |
TEST_F(TraceBufferV2Test, ReadWrite_FillTillEnd) {
  ResetBuffer(4096);
  for (int i = 0; i < 3; i++) {
    ASSERT_EQ(512u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(i * 4))
                        .AddPacket(512 - 16, 'a')
                        .CopyIntoTraceBuffer());
    ASSERT_EQ(512u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(i * 4 + 1))
                        .AddPacket(512 - 16, 'b')
                        .CopyIntoTraceBuffer());
    ASSERT_EQ(1024u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(i * 4 + 2))
                         .AddPacket(1024 - 16, 'c')
                         .CopyIntoTraceBuffer());
    ASSERT_EQ(2048u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(i * 4 + 3))
                         .AddPacket(2048 - 16, 'd')
                         .CopyIntoTraceBuffer());

    // The write pointer lands exactly at the end of the buffer.
    ASSERT_EQ(0u, size_to_end());

    trace_buffer()->BeginRead();
    ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(512 - 16, 'a')));
    ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(512 - 16, 'b')));
    ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1024 - 16, 'c')));
    ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(2048 - 16, 'd')));
    ASSERT_THAT(ReadPacket(), IsEmpty());
  }
}

// Similar to the above, but this time leaves some gap at the end and then
// tries to add a chunk that doesn't fit to exercise the padding-at-end logic.
// Initial condition:
// [ c0: 128 ][ c1: 256 ][ c2: 512   ][ c3: 1024 ][ c4: 2048 ]{ 128 padding }
// | ------------------------------- 4k buffer ------------------------------ |
//
// At this point we try to insert a 512 Bytes chunk (c5). The result should be:
// [ c5: 512              ]{ padding }[c3: 1024 ][ c4: 2048 ]{ 128 padding }
// | ------------------------------- 4k buffer ------------------------------ |
TEST_F(TraceBufferV2Test, ReadWrite_Padding) {
  ResetBuffer(4096);
  ASSERT_EQ(128u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
                      .AddPacket(128 - 16, 'a')
                      .CopyIntoTraceBuffer());
  ASSERT_EQ(256u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
                      .AddPacket(256 - 16, 'b')
                      .CopyIntoTraceBuffer());
  ASSERT_EQ(512u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
                      .AddPacket(512 - 16, 'c')
                      .CopyIntoTraceBuffer());
  ASSERT_EQ(1024u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(3))
                       .AddPacket(1024 - 16, 'd')
                       .CopyIntoTraceBuffer());
  ASSERT_EQ(2048u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(4))
                       .AddPacket(2048 - 16, 'e')
                       .CopyIntoTraceBuffer());

  // Now write c5 that will cause wrapping + padding.
  ASSERT_EQ(128u, size_to_end());
  ASSERT_EQ(512u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(5))
                      .AddPacket(512 - 16, 'f')
                      .CopyIntoTraceBuffer());
  ASSERT_EQ(4096u - 512, size_to_end());

  // The expected read sequence now is: c3, c4, c5.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1024 - 16, 'd')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(2048 - 16, 'e')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(512 - 16, 'f')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  EXPECT_EQ(6u, trace_buffer()->stats().chunks_written());
  EXPECT_EQ(3u, trace_buffer()->stats().chunks_overwritten());
  EXPECT_EQ(3u, trace_buffer()->stats().chunks_read());
  EXPECT_EQ(4480u, trace_buffer()->stats().bytes_written());
  EXPECT_EQ(896u, trace_buffer()->stats().bytes_overwritten());
  EXPECT_EQ(3584u, trace_buffer()->stats().bytes_read());
  EXPECT_EQ(384u, trace_buffer()->stats().padding_bytes_written());
  EXPECT_EQ(0u, trace_buffer()->stats().padding_bytes_cleared());

  // Adding another chunk should clear some of the padding.
  ASSERT_EQ(128u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(6))
                      .AddPacket(128 - 16, 'g')
                      .CopyIntoTraceBuffer());
  EXPECT_EQ(384u, trace_buffer()->stats().padding_bytes_cleared());
}

// Like ReadWrite_Padding, but this time the padding introduced is the minimum
// allowed (16 bytes). This is to exercise edge cases in the padding logic.
// [c0: 2048               ][c1: 1024         ][c2: 1008       ][c3: 16]
// [c4: 2032            ][c5: 1040                ][c6 :16][c7: 1080   ]
TEST_F(TraceBufferV2Test, ReadWrite_MinimalPadding) {
  ResetBuffer(4096);

  ASSERT_EQ(2048u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
                       .AddPacket(2048 - 16, 'a')
                       .CopyIntoTraceBuffer());
  ASSERT_EQ(1024u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
                       .AddPacket(1024 - 16, 'b')
                       .CopyIntoTraceBuffer());
  ASSERT_EQ(1008u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
                       .AddPacket(1008 - 16, 'c')
                       .CopyIntoTraceBuffer());
  ASSERT_EQ(16u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(3))
                     .CopyIntoTraceBuffer());

  ASSERT_EQ(0u, size_to_end());

  ASSERT_EQ(2032u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(4))
                       .AddPacket(2032 - 16, 'd')
                       .CopyIntoTraceBuffer());
  ASSERT_EQ(1040u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(5))
                       .AddPacket(1040 - 16, 'e')
                       .CopyIntoTraceBuffer());
  ASSERT_EQ(16u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(6))
                     .CopyIntoTraceBuffer());
  ASSERT_EQ(1008u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(7))
                       .AddPacket(1008 - 16, 'f')
                       .CopyIntoTraceBuffer());

  ASSERT_EQ(0u, size_to_end());

  // The expected read sequence now is: c3, c4, c5.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(2032 - 16, 'd')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1040 - 16, 'e')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1008 - 16, 'f')));
  for (int i = 0; i < 3; i++)
    ASSERT_THAT(ReadPacket(), IsEmpty());
}

// NOTE: I had to change this test from V1 because it was assuming readback in
// producer,writer order, while instead now expects buffer order.
TEST_F(TraceBufferV2Test, ReadWrite_RandomChunksNoWrapping) {
  for (unsigned int seed = 1; seed <= 32; seed++) {
    std::minstd_rand0 rnd_engine(seed);
    ResetBuffer(4096 * (1 + rnd_engine() % 32));
    std::uniform_int_distribution<size_t> size_dist(18, 4096);
    std::uniform_int_distribution<ProducerID> prod_dist(1, kMaxProducerID);
    std::uniform_int_distribution<WriterID> wri_dist(1, kMaxWriterID);
    ChunkID chunk_id = 0;
    std::vector<std::tuple<ProducerID, WriterID, ChunkID, size_t>> expected;
    for (;;) {
      const size_t chunk_size = size_dist(rnd_engine);
      if (base::AlignUp<16>(chunk_size) >= size_to_end())
        break;
      ProducerID p = prod_dist(rnd_engine);
      WriterID w = wri_dist(rnd_engine);
      ChunkID c = chunk_id++;
      expected.emplace_back(std::make_tuple(p, w, c, chunk_size));
      ASSERT_EQ(chunk_size,
                CreateChunk(p, w, c)
                    .AddPacket(chunk_size - 16, static_cast<char>(chunk_size))
                    .CopyIntoTraceBuffer());
    }  // for(;;)
    trace_buffer()->BeginRead();
    for (const auto& it : expected) {
      const size_t chunk_size = std::get<3>(it);
      ASSERT_THAT(ReadPacket(),
                  ElementsAre(FakePacketFragment(
                      chunk_size - 16, static_cast<char>(chunk_size))));
    }
    ASSERT_THAT(ReadPacket(), IsEmpty());
  }
}

// Tests the case of writing a chunk that leaves just sizeof(ChunkRecord) at
// the end of the buffer.
TEST_F(TraceBufferV2Test, ReadWrite_WrappingCases) {
  ResetBuffer(4096);
  ASSERT_EQ(4080u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
                       .AddPacket(4080 - 16, 'a')
                       .CopyIntoTraceBuffer());
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(4080 - 16, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  ASSERT_EQ(16u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
                     .CopyIntoTraceBuffer());
  ASSERT_EQ(2048u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
                       .AddPacket(2048 - 16, 'b')
                       .CopyIntoTraceBuffer());

  ASSERT_EQ(2048u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(3))
                       .AddPacket(2048 - 16, 'c')
                       .CopyIntoTraceBuffer());
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(2048 - 16, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(2048 - 16, 'c')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Verify that empty packets are skipped.
TEST_F(TraceBufferV2Test, ReadWrite_EmptyPacket) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), 0)
      .AddPacket(42, 1)
      .AddPacket(1, 2)
      .AddPacket(42, 3)
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(42, 1)));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(42, 3)));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  EXPECT_EQ(0u, trace_buffer()->stats().abi_violations());
}

// --------------------------------------
// Fragments stitching and skipping logic
// --------------------------------------

TEST_F(TraceBufferV2Test, Fragments_Simple) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(10, 'a', kContFromPrevChunk)
      .AddPacket(20, 'b')
      .AddPacket(30, 'c')
      .AddPacket(10, 'd', kContOnNextChunk)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(20, 'e', kContFromPrevChunk)
      .AddPacket(30, 'f')
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  // The (10, 'a') entry should be skipped because we don't have provided the
  // previous chunk, hence should be treated as a data loss.
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'c')));

  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(10, 'd'),
                                        FakePacketFragment(20, 'e')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'f')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Fragments_EdgeCases) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(2, 'a', kContFromPrevChunk)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(2, 'b', kContOnNextChunk)
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Now add the missing fragment.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(2, 'c', kContFromPrevChunk)
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(2, 'b'),
                                        FakePacketFragment(2, 'c')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// The following tests verify that chunks received out-of-order are read in the
// correct order.
//
// Fragment order {0,2,1} for sequence {1,1}, without fragmenting packets.
TEST_F(TraceBufferV2Test, Fragments_OutOfOrderLastChunkIsMiddle) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(10, 'a')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(30, 'c')
      .CopyIntoTraceBuffer();
  EXPECT_EQ(0u, trace_buffer()->stats().chunks_committed_out_of_order());
  trace_buffer()->BeginRead();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(20, 'b')
      .CopyIntoTraceBuffer();
  EXPECT_EQ(1u, trace_buffer()->stats().chunks_committed_out_of_order());

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(10, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'c')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Fragment order {0,2,1} for sequence {1,1}, with fragmenting packets.
TEST_F(TraceBufferV2Test, Fragments_OutOfOrderLastChunkIsMiddleFragmentation) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(10, 'a', kContOnNextChunk)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(30, 'c', kContFromPrevChunk)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(20, 'b', kContFromPrevChunk | kContOnNextChunk)
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(10, 'a'),
                                        FakePacketFragment(20, 'b'),
                                        FakePacketFragment(30, 'c')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Fragment order {0,2,1,3} for sequence {1,1}, with fragmenting packets. Also
// verifies that another sequence isn't broken.
TEST_F(TraceBufferV2Test, Fragments_OutOfOrderLastChunkIsMaxFragmentation) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(10, 'a', kContOnNextChunk)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(30, 'c', kContFromPrevChunk)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(20, 'b', kContFromPrevChunk | kContOnNextChunk)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(3))
      .AddPacket(40, 'd')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(10, 'a'),
                                        FakePacketFragment(20, 'b'),
                                        FakePacketFragment(30, 'c')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(40, 'd')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Fragment order {-2,1,-1,0} for sequence {1,1}, without fragmenting packets.
TEST_F(TraceBufferV2Test, Fragments_OutOfOrderWithIdOverflowADCB) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(kMaxChunkID - 1))
      .AddPacket(10, 'a')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(40, 'd')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(10, 'a')));
  // ASSERT_THAT(ReadPacket(), IsEmpty());

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(30, 'c')
      .CopyIntoTraceBuffer();
  // trace_buffer()->BeginRead();
  // ASSERT_THAT(ReadPacket(), IsEmpty());

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(kMaxChunkID))
      .AddPacket(20, 'b')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'c')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(40, 'd')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Fragment order {-2,0,-1,1} for sequence {1,1}, without fragmenting packets.
TEST_F(TraceBufferV2Test, Fragments_OutOfOrderWithIdOverflowACBD) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(kMaxChunkID - 1))
      .AddPacket(10, 'a')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(30, 'c')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(10, 'a')));
  // ASSERT_THAT(ReadPacket(), IsEmpty());

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(kMaxChunkID))
      .AddPacket(20, 'b')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'c')));
  // ASSERT_THAT(ReadPacket(), IsEmpty());

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(40, 'd')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(40, 'd')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Fragments_EmptyChunkBefore) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0)).CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(10, 'a')
      .AddPacket(20, 'b', kContOnNextChunk)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(30, 'c', kContFromPrevChunk)
      .AddPacket(40, 'd', kContOnNextChunk)
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(10, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'b'),
                                        FakePacketFragment(30, 'c')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Fragments_EmptyChunkAfter) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(10, 'a')
      .AddPacket(10, 'b', kContOnNextChunk)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1)).CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(10, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Set up a fragmented packet that happens to also have an empty chunk in the
// middle of the sequence. Test that it just gets skipped.
TEST_F(TraceBufferV2Test, Fragments_EmptyChunkInTheMiddle) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(10, 'a', kContOnNextChunk)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1)).CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(10, 'b', kContFromPrevChunk)
      .AddPacket(20, 'c')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(10, 'a'),
                                        FakePacketFragment(10, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'c')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Generates sequences of fragmented packets of increasing length (|seq_len|),
// from [P0, P1a][P1y] to [P0, P1a][P1b][P1c]...[P1y]. Test that they are always
// read as one packet.
TEST_F(TraceBufferV2Test, Fragments_LongPackets) {
  for (unsigned seq_len = 1; seq_len <= 10; seq_len++) {
    ResetBuffer(4096);
    std::vector<FakePacketFragment> expected_fragments;
    expected_fragments.emplace_back(20, 'b');
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
        .AddPacket(10, 'a')
        .AddPacket(20, 'b', kContOnNextChunk)
        .CopyIntoTraceBuffer();
    for (unsigned i = 1; i <= seq_len; i++) {
      char prefix = 'b' + static_cast<char>(i);
      expected_fragments.emplace_back(20 + i, prefix);
      CreateChunk(ProducerID(1), WriterID(1), ChunkID(i))
          .AddPacket(20 + i, prefix, kContFromPrevChunk | kContOnNextChunk)
          .CopyIntoTraceBuffer();
    }
    expected_fragments.emplace_back(30, 'y');
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(seq_len + 1))
        .AddPacket(30, 'y', kContFromPrevChunk)
        .AddPacket(50, 'z')
        .CopyIntoTraceBuffer();

    trace_buffer()->BeginRead();
    ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(10, 'a')));
    ASSERT_THAT(ReadPacket(), ContainerEq(expected_fragments));
    ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(50, 'z')));
    ASSERT_THAT(ReadPacket(), IsEmpty());
  }
}

// Similar to Fragments_LongPacket, but covers also the case of ChunkID wrapping
// over its max value.
TEST_F(TraceBufferV2Test, Fragments_LongPacketWithWrappingID) {
  ResetBuffer(4096);
  std::vector<FakePacketFragment> expected_fragments;

  for (ChunkID chunk_id = static_cast<ChunkID>(-2); chunk_id <= 2; chunk_id++) {
    char prefix = static_cast<char>('c' + chunk_id);
    expected_fragments.emplace_back(10 + chunk_id, prefix);
    CreateChunk(ProducerID(1), WriterID(1), chunk_id)
        .AddPacket(10 + chunk_id, prefix, kContOnNextChunk)
        .CopyIntoTraceBuffer();
  }
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ContainerEq(expected_fragments));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Change from TraceBufferV1: here I had to swap the order of expected packets
// because now we respect buffer order rather than going by {producer,writer}.
TEST_F(TraceBufferV2Test, Fragments_PreserveUID) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(10, 'a')
      .AddPacket(10, 'b', kContOnNextChunk)
      .SetUID(11)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(0))
      .AddPacket(10, 'c')
      .AddPacket(10, 'd')
      .SetUID(22)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(10, 'e', kContFromPrevChunk)
      .AddPacket(10, 'f')
      .SetUID(11)
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties sequence_properties;
  ASSERT_THAT(ReadPacket(&sequence_properties),
              ElementsAre(FakePacketFragment(10, 'a')));
  ASSERT_EQ(static_cast<uid_t>(11), sequence_properties.producer_uid_trusted());

  ASSERT_THAT(
      ReadPacket(&sequence_properties),
      ElementsAre(FakePacketFragment(10, 'b'), FakePacketFragment(10, 'e')));
  ASSERT_EQ(static_cast<uid_t>(11), sequence_properties.producer_uid_trusted());

  ASSERT_THAT(ReadPacket(&sequence_properties),
              ElementsAre(FakePacketFragment(10, 'c')));
  ASSERT_EQ(static_cast<uid_t>(22), sequence_properties.producer_uid_trusted());

  ASSERT_THAT(ReadPacket(&sequence_properties),
              ElementsAre(FakePacketFragment(10, 'd')));
  ASSERT_EQ(static_cast<uid_t>(22), sequence_properties.producer_uid_trusted());

  ASSERT_THAT(ReadPacket(&sequence_properties),
              ElementsAre(FakePacketFragment(10, 'f')));
  ASSERT_EQ(static_cast<uid_t>(11), sequence_properties.producer_uid_trusted());

  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Fragments_DiscardedOnPacketSizeDropPacket) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();
  // Set up a fragmented packet in the first chunk, which continues in the
  // second chunk with kPacketSizeDropPacket size. The corrupted fragmented
  // packet should be skipped.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(10, 'a')
      .AddPacket(10, 'b', kContOnNextChunk)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .SetFlags(kContFromPrevChunk)
      // Var-int encoded TraceWriterImpl::kPacketSizeDropPacket.
      .AddPacket({0xff, 0xff, 0xff, 0x7f})
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  uint32_t loss = 0;
  ASSERT_THAT(ReadPacket(nullptr, &loss),
              ElementsAre(FakePacketFragment(10, 'a')));
  EXPECT_EQ(0u, loss);
  // 'b' can never complete, so the read drops it without waiting for chunk 2.
  ASSERT_THAT(ReadPacket(), IsEmpty());
  EXPECT_EQ(1u, trace_buffer()->stats().chunks_read());

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(10, 'd')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &loss),
              ElementsAre(FakePacketFragment(10, 'd')));
  EXPECT_EQ(static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                                  DataLossReason::DATA_LOSS_WRITER_ABORT),
            loss);
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Fragments_PacketSizeDropPacketIsNotAbiViolation) {
  ResetBuffer(4096);
  // A TraceWriter aborting a packet with kPacketSizeDropPacket is legitimate
  // behaviour since Android R. 'a' was written before the abort, so only 'b'
  // reports DATA_LOSS_WRITER_ABORT.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(10, 'a')
      // Var-int encoded TraceWriterImpl::kPacketSizeDropPacket.
      .AddPacket({0xff, 0xff, 0xff, 0x7f})
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(10, 'b')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  uint32_t loss = 0;
  ASSERT_THAT(ReadPacket(nullptr, &loss),
              ElementsAre(FakePacketFragment(10, 'a')));
  EXPECT_EQ(0u, loss);
  ASSERT_THAT(ReadPacket(nullptr, &loss),
              ElementsAre(FakePacketFragment(10, 'b')));
  EXPECT_EQ(static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                                  DataLossReason::DATA_LOSS_WRITER_ABORT),
            loss);
  ASSERT_THAT(ReadPacket(), IsEmpty());

  EXPECT_EQ(0u, trace_buffer()->stats().abi_violations());
}

TEST_F(TraceBufferV2Test, Fragments_WriterAbortOnScrapedRecommit) {
  ResetBuffer(4096);
  const auto& stats = trace_buffer()->stats();
  // The scrape leaves out 'x', which is still being written.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(10, 'a')
      .AddPacket(10, 'x')
      .PadTo(64)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);
  trace_buffer()->BeginRead();
  uint32_t loss = 0;
  ASSERT_THAT(ReadPacket(nullptr, &loss),
              ElementsAre(FakePacketFragment(10, 'a')));
  EXPECT_EQ(0u, loss);
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // The writer drops 'x'. The commit adds the abort but no payload, so it
  // takes the identical-recommit path.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(10, 'a')
      .AddPacket({0xff, 0xff, 0xff, 0x7f})
      .CopyIntoTraceBuffer();
  EXPECT_EQ(0u, stats.chunks_rewritten());
  EXPECT_EQ(0u, stats.chunks_relocated());
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(10, 'b')
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &loss),
              ElementsAre(FakePacketFragment(10, 'b')));
  EXPECT_EQ(static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                                  DataLossReason::DATA_LOSS_WRITER_ABORT),
            loss);
  ASSERT_THAT(ReadPacket(), IsEmpty());
  EXPECT_EQ(0u, stats.abi_violations());
}

TEST_F(TraceBufferV2Test, Fragments_IncompleteChunkNeedsPatching) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b', kContOnNextChunk | kChunkNeedsPatching)
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);
  trace_buffer()->BeginRead();
  // First packet should be read even if the chunk's last packet still needs
  // patching.
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// --------------------------
// Out of band patching tests
// --------------------------

TEST_F(TraceBufferV2Test, Patching_Simple) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(100, 'a')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(0))
      .AddPacket(9, 'b')
      .ClearBytes(5, 4)  // 5 := 4th payload byte. Byte 0 is the varint header.
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(3), WriterID(1), ChunkID(0))
      .AddPacket(100, 'c')
      .CopyIntoTraceBuffer();
  ASSERT_TRUE(TryPatchChunkContents(ProducerID(2), WriterID(1), ChunkID(0),
                                    {{5, {{'Y', 'M', 'C', 'A'}}}}));
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(100, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment("b00-YMCA", 8)));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(100, 'c')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Patching_SkipIfChunkDoesntExist) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(100, 'a')
      .CopyIntoTraceBuffer();
  ASSERT_FALSE(TryPatchChunkContents(ProducerID(1), WriterID(2), ChunkID(0),
                                     {{0, {{'X', 'X', 'X', 'X'}}}}));
  EXPECT_EQ(trace_buffer()->stats().patches_failed(), 1u);
  ASSERT_FALSE(TryPatchChunkContents(ProducerID(1), WriterID(1), ChunkID(1),
                                     {{0, {{'X', 'X', 'X', 'X'}}}}));
  EXPECT_EQ(trace_buffer()->stats().patches_failed(), 2u);
  ASSERT_FALSE(TryPatchChunkContents(ProducerID(1), WriterID(1), ChunkID(-1),
                                     {{0, {{'X', 'X', 'X', 'X'}}}}));
  EXPECT_EQ(trace_buffer()->stats().patches_failed(), 3u);
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(100, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Patching_MissingConsumedChunks) {
  for (bool overwrite : {false, true}) {
    // Check normal ordering and both sides of the ChunkID wraparound.
    for (ChunkID last_id : {ChunkID(1), kMaxChunkID, ChunkID(0)}) {
      SCOPED_TRACE(overwrite);
      SCOPED_TRACE(last_id);
      ResetBuffer(4096);
      const ChunkID older_id = last_id - 1;
      const ChunkID newer_id = last_id + 1;
      CreateChunk(1, 1, older_id).AddPacket(1008, 'a').CopyIntoTraceBuffer();
      CreateChunk(1, 1, last_id).AddPacket(1008, 'b').CopyIntoTraceBuffer();

      if (overwrite) {
        CreateChunk(2, 1, 0).AddPacket(4080, 'x').CopyIntoTraceBuffer();
        ASSERT_EQ(trace_buffer()->stats().chunks_overwritten(), 2u);
      } else {
        trace_buffer()->BeginRead();
        ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1008, 'a')));
        ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1008, 'b')));
        ASSERT_THAT(ReadPacket(), IsEmpty());
      }

      for (ChunkID id : {older_id, last_id}) {
        EXPECT_FALSE(
            TryPatchChunkContents(1, 1, id, {{0, {{'X', 'X', 'X', 'X'}}}}));
        EXPECT_EQ(trace_buffer()->stats().patches_failed(), 0u);
      }
      EXPECT_FALSE(
          TryPatchChunkContents(1, 1, newer_id, {{0, {{'X', 'X', 'X', 'X'}}}}));
      EXPECT_EQ(trace_buffer()->stats().patches_failed(), 1u);
      EXPECT_EQ(trace_buffer()->stats().patches_succeeded(), 0u);
    }
  }
}

TEST_F(TraceBufferV2Test, Patching_ReadmittedChunkStillValidated) {
  ResetBuffer(4096);
  CreateChunk(1, 1, 0)
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);
  CreateChunk(2, 1, 0).AddPacket(4080, 'x').CopyIntoTraceBuffer();

  // Re-admit chunk 0 with more payload. Its ID equals last_chunk_consumed,
  // but it exists again, so patches must still be applied and validated.
  CreateChunk(1, 1, 0)
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .CopyIntoTraceBuffer();
  EXPECT_FALSE(TryPatchChunkContents(1, 1, 0, {{49, {{'X', 'X', 'X', 'X'}}}}));
  EXPECT_EQ(trace_buffer()->stats().patches_failed(), 1u);
  ASSERT_TRUE(TryPatchChunkContents(1, 1, 0, {{21, {{'T', 'E', 'S', 'T'}}}}));
  EXPECT_EQ(trace_buffer()->stats().patches_succeeded(), 1u);

  std::string expected = FakePacketFragment(30, 'b').payload();
  expected.replace(0, 4, "TEST");
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(expected.data(),
                                                           expected.size())));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Patching_AtBoundariesOfChunk) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(100, 'a', kContOnNextChunk)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(16, 'b', kContFromPrevChunk | kContOnNextChunk)
      .ClearBytes(1, 4)
      .ClearBytes(16 - 4, 4)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(100, 'c', kContFromPrevChunk)
      .CopyIntoTraceBuffer();
  ASSERT_TRUE(TryPatchChunkContents(
      ProducerID(1), WriterID(1), ChunkID(1),
      {{1, {{'P', 'E', 'R', 'F'}}}, {16 - 4, {{'E', 'T', 'T', 'O'}}}}));
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(),
              ElementsAre(FakePacketFragment(100, 'a'),
                          FakePacketFragment("PERFb01-b02ETTO", 15),
                          FakePacketFragment(100, 'c')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Tests kChunkNeedsPatching logic: chunks that are marked as "pending patch"
// should not be read until the patch has happened.
TEST_F(TraceBufferV2Test, Patching_ReadWaitsForPatchComplete) {
  ResetBuffer(4096);

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(16, 'a', kChunkNeedsPatching | kContOnNextChunk)
      .ClearBytes(1, 4)  // 1 := 0th payload byte. Byte 0 is the varint header.
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(16, 'b', kContFromPrevChunk)
      .CopyIntoTraceBuffer();

  CreateChunk(ProducerID(2), WriterID(1), ChunkID(0))
      .AddPacket(16, 'c')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(1))
      .AddPacket(16, 'd', kChunkNeedsPatching | kContOnNextChunk)
      .ClearBytes(1, 4)  // 1 := 0th payload byte. Byte 0 is the varint header.
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(2))
      .AddPacket(16, 'e', kContFromPrevChunk)
      .CopyIntoTraceBuffer();

  CreateChunk(ProducerID(3), WriterID(1), ChunkID(0))
      .AddPacket(16, 'f', kChunkNeedsPatching | kContOnNextChunk)
      .ClearBytes(1, 8)  // 1 := 0th payload byte. Byte 0 is the varint header.
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(3), WriterID(1), ChunkID(1))
      .AddPacket(1, '\0', kContFromPrevChunk)
      .CopyIntoTraceBuffer();

  // The only thing that can be read right now is the 1st packet of the 2nd
  // sequence. All the rest is blocked waiting for patching.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(16, 'c')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Now patch the 2nd sequence and check that the sequence is unblocked.
  ASSERT_TRUE(TryPatchChunkContents(ProducerID(2), WriterID(1), ChunkID(1),
                                    {{1, {{'P', 'A', 'T', 'C'}}}}));
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(),
              ElementsAre(FakePacketFragment("PATCd01-d02-d03", 15),
                          FakePacketFragment(16, 'e')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Now patch the 3rd sequence, but in the first patch set
  // |other_patches_pending| to true, so that the sequence is unblocked only
  // after the 2nd patch.
  ASSERT_TRUE(TryPatchChunkContents(ProducerID(3), WriterID(1), ChunkID(0),
                                    {{1, {{'P', 'E', 'R', 'F'}}}},
                                    /*other_patches_pending=*/true));
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), IsEmpty());

  ASSERT_TRUE(TryPatchChunkContents(ProducerID(3), WriterID(1), ChunkID(0),
                                    {{5, {{'E', 'T', 'T', 'O'}}}},
                                    /*other_patches_pending=*/false));
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(),
              ElementsAre(FakePacketFragment("PERFETTOf02-f03", 15)));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Tests that if we have pending patches and those chunks get overwritten,
// we still detect data loss properly.
TEST_F(TraceBufferV2Test, PendingPatchesDataLossOnOverwrite) {
  ResetBuffer(4096);

  // Create a fragmented packet that needs patching
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(1024, 'a', kContOnNextChunk | kChunkNeedsPatching)
      .CopyIntoTraceBuffer();

  // Create the continuation chunk
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(1024, 'b', kContFromPrevChunk)
      .CopyIntoTraceBuffer();

  // Verify the chunk is waiting for patches (can't be read)
  trace_buffer()->BeginRead();
  // Should be empty because chunk needs patching
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Now write large chunks to cause buffer wrap and overwrite the pending
  // chunks
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(2000, 'c')
      .CopyIntoTraceBuffer();

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(3))
      .AddPacket(2000, 'd')
      .CopyIntoTraceBuffer();

  // Late patches for the evicted fragments are soft failures. The packet
  // loss must still be reported when reading the surviving data below.
  for (ChunkID id : {ChunkID(0), ChunkID(1)}) {
    EXPECT_FALSE(
        TryPatchChunkContents(1, 1, id, {{4, {{'X', 'X', 'X', 'X'}}}}));
  }
  EXPECT_EQ(trace_buffer()->stats().patches_failed(), 0u);

  // The pending chunks should have been overwritten. When we read the next
  // chunk in the sequence, we should see a data loss because chunks 0-1
  // (which were pending patches) were overwritten before being completed.
  uint32_t previous_packet_dropped = 0;
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(2000, 'c')));
  EXPECT_TRUE(previous_packet_dropped);  // Data loss should be detected

  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(2000, 'd')));
  EXPECT_FALSE(previous_packet_dropped);  // No data loss for this packet

  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// ----------------------------
// Data-loss attribution tests
// ----------------------------

// A ChunkID gap between two reads is attributed with the DATA_LOSS_READ_GAP
// cause bit.
TEST_F(TraceBufferV2Test, DataLoss_ReadGap) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'a')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'a')));

  // ChunkID 1 never arrives; ChunkID 2 does. Reading it must detect the gap.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(32, 'b')
      .CopyIntoTraceBuffer();
  uint32_t previous_packet_dropped = 0;
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32, 'b')));
  EXPECT_EQ(static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                                  DataLossReason::DATA_LOSS_READ_GAP),
            previous_packet_dropped);
}

// A gap before a packet must not make reassembly fail inside that packet.
// After crossing 0 -> 2, the fragments in chunks 2 and 3 still form one
// complete packet, which must be returned with a read-gap loss marker.
TEST_F(TraceBufferV2Test, DataLoss_ReadGapBeforeFragmentedPacket) {
  ResetBuffer(4096);
  // Copy chunk 2 before chunk 0 so one ChunkSeqReader crosses the gap
  // before attempting to reassemble the packet starting in chunk 2.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(32, 'b', kContOnNextChunk)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'a')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(3))
      .AddPacket(32, 'c', kContFromPrevChunk)
      .AddPacket(32, 'd')
      .CopyIntoTraceBuffer();

  uint32_t previous_packet_dropped = 0;
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32, 'a')));
  EXPECT_EQ(0u, previous_packet_dropped);

  // NextChunkInSequence() flags 0 -> 2. ReassembleFragmentedPacket() copies
  // that iterator, then advances 2 -> 3. That step has no gap, so 'b' and
  // 'c' must be returned together, with only the earlier read loss.
  ASSERT_THAT(
      ReadPacket(nullptr, &previous_packet_dropped),
      ElementsAre(FakePacketFragment(32, 'b'), FakePacketFragment(32, 'c')));
  EXPECT_EQ(static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                                  DataLossReason::DATA_LOSS_READ_GAP),
            previous_packet_dropped);
  EXPECT_EQ(1u, trace_buffer()->stats().readaheads_succeeded());
  EXPECT_EQ(0u, trace_buffer()->stats().readaheads_failed());

  // Reassembly consumed 'c' from chunk 3 but left the whole packet 'd'.
  // A new read must return 'd' without repeating the gap before chunk 2.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32, 'd')));
  EXPECT_EQ(0u, previous_packet_dropped);
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// A ChunkSeqReader can advance across a gap without being reconstructed.
// Check each chunk it enters, so a whole packet after the gap reports loss.
TEST_F(TraceBufferV2Test, DataLoss_ReadGapWithinSequence) {
  for (bool restart_read : {false, true}) {
    SCOPED_TRACE(restart_read);
    ResetBuffer(4096);
    // Copy chunk 2 first so buffer order differs from sequence order.
    // Buffer order:   [2: 'b', 'c'] [0: 'a']
    // Sequence order: [0: 'a'] -> [1 missing] -> [2: 'b', 'c']
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
        .AddPacket(32, 'b')
        .AddPacket(32, 'c')
        .CopyIntoTraceBuffer();
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
        .AddPacket(32, 'a')
        .CopyIntoTraceBuffer();

    // ReadNextTracePacket() constructs a reader with end_->chunk_id == 2,
    // but seq_iter_ starts at chunk 0. Packet 'a' is before the gap.
    uint32_t previous_packet_dropped = 0;
    trace_buffer()->BeginRead();
    ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
                ElementsAre(FakePacketFragment(32, 'a')));
    EXPECT_EQ(0u, previous_packet_dropped);

    // Chunk 0 is still present after returning 'a'. Even after BeginRead(),
    // a new reader's constructor sees chunk 0. The gap must be
    // detected when ReadNextPacketInSeqOrder() advances to chunk 2.
    if (restart_read)
      trace_buffer()->BeginRead();
    ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
                ElementsAre(FakePacketFragment(32, 'b')));
    EXPECT_EQ(static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                                    DataLossReason::DATA_LOSS_READ_GAP),
              previous_packet_dropped);
    // Only 'b' carries the gap. The next packet in chunk 2 has no new loss.
    ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
                ElementsAre(FakePacketFragment(32, 'c')));
    EXPECT_EQ(0u, previous_packet_dropped);
    ASSERT_THAT(ReadPacket(), IsEmpty());
  }
}

// BeginRead() can resume between whole packets in the same chunk. Report a
// gap on its first packet only, even if a new ChunkSeqReader is created for
// the remaining packets.
TEST_F(TraceBufferV2Test, DataLoss_ReadGapNotRepeatedAcrossReads) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'a')
      .CopyIntoTraceBuffer();
  // Read through the end so chunk 0 is erased and last_chunk_consumed is 0.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Skip chunk 1. Chunk 2 contains two whole packets, and only 'b' should
  // carry the loss from the missing chunk.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(32, 'b')
      .AddPacket(32, 'c')
      .CopyIntoTraceBuffer();
  uint32_t previous_packet_dropped = 0;
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32, 'b')));
  EXPECT_EQ(static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                                  DataLossReason::DATA_LOSS_READ_GAP),
            previous_packet_dropped);

  // Stop after 'b'. BeginRead() resets the reader, so the next ReadPacket()
  // starts at chunk 2 again with last_chunk_consumed still 0. The nonzero
  // unread_payload_off() prevents reporting the same gap on 'c'.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32, 'c')));
  EXPECT_EQ(0u, previous_packet_dropped);

  // Both packets in chunk 2 are now consumed, but the chunk is not erased
  // yet. A new reader starts there again before advancing to chunk 3.
  // Packet 'd' must not inherit the old gap either.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(3))
      .AddPacket(32, 'd')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32, 'd')));
  EXPECT_EQ(0u, previous_packet_dropped);
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Overwriting several unread chunks of one sequence before reading collapses
// into a single loss: the per-sequence bitmask is set once and surfaces on the
// first survivor with the overwrite cause.
TEST_F(TraceBufferV2Test, DataLoss_OverwriteVsChunkCount) {
  ResetBuffer(4096);
  const auto& stats = trace_buffer()->stats();
  // One sequence written until the ring wraps and overwrites its own unread
  // chunks, all before any read.
  for (ChunkID c = 0; c < 16; c++) {
    CreateChunk(ProducerID(1), WriterID(1), c)
        .AddPacket(400, 'x')
        .CopyIntoTraceBuffer();
  }
  ASSERT_LE(2u, stats.chunks_overwritten());  // Several chunks lost...

  trace_buffer()->BeginRead();
  uint32_t previous_packet_dropped = 0;
  bool first = true;
  while (!ReadPacket(nullptr, &previous_packet_dropped).empty()) {
    // Only the first survivor is flagged, and with the overwrite cause.
    EXPECT_EQ(first ? static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                                            DataLossReason::DATA_LOSS_OVERWRITE)
                    : 0u,
              previous_packet_dropped);
    first = false;
  }
  EXPECT_FALSE(first);  // At least one survivor was read (loop wasn't vacuous).
}

// A continuation/end fragment with no preceding begin fragment (the begin chunk
// was lost) is attributed with the DATA_LOSS_ORPHAN_CONTINUATION cause bit.
TEST_F(TraceBufferV2Test, DataLoss_OrphanContinuation) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'a', kContFromPrevChunk)  // kFragEnd with no begin.
      .CopyIntoTraceBuffer();
  // A later whole packet on the same sequence carries the dropped flag out.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(32, 'b')
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  uint32_t previous_packet_dropped = 0;
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32, 'b')));
  EXPECT_EQ(
      static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                            DataLossReason::DATA_LOSS_ORPHAN_CONTINUATION),
      previous_packet_dropped);
}

// A multi-chunk packet whose chain is broken even though ChunkIDs are
// contiguous (the continuation chunk is a whole packet, not a continue/end) is
// attributed with the DATA_LOSS_REASSEMBLY_BROKEN_CHAIN cause bit.
TEST_F(TraceBufferV2Test, DataLoss_ReassemblyBrokenChain) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'a', kContOnNextChunk)  // begin, expects a continuation.
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(32, 'b')  // whole packet, not a continuation: chain broken.
      .CopyIntoTraceBuffer();

  uint32_t previous_packet_dropped = 0;
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32, 'b')));
  EXPECT_EQ(
      static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                            DataLossReason::DATA_LOSS_REASSEMBLY_BROKEN_CHAIN),
      previous_packet_dropped);
}

// A ChunkID gap in the middle of a fragmented packet is attributed with the
// DATA_LOSS_REASSEMBLY_GAP cause bit.
TEST_F(TraceBufferV2Test, DataLoss_ReassemblyGap) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'a', kContOnNextChunk)  // begin.
      .CopyIntoTraceBuffer();
  // ChunkID 1 (the continuation) is missing; ChunkID 2 is the tail.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(32, 'b', kContFromPrevChunk)  // end.
      .CopyIntoTraceBuffer();
  // A later whole packet on the same sequence carries the dropped flag out.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(3))
      .AddPacket(32, 'c')
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  uint32_t previous_packet_dropped = 0;
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32, 'c')));
  // The ChunkID 0->2 gap is seen as both a read gap (DATA_LOSS_READ_GAP) and a
  // reassembly gap (DATA_LOSS_REASSEMBLY_GAP), and the orphaned tail fragment
  // in ChunkID 2 then surfaces as DATA_LOSS_ORPHAN_CONTINUATION: a single loss
  // can have multiple causes.
  EXPECT_EQ(
      static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                            DataLossReason::DATA_LOSS_READ_GAP |
                            DataLossReason::DATA_LOSS_REASSEMBLY_GAP |
                            DataLossReason::DATA_LOSS_ORPHAN_CONTINUATION),
      previous_packet_dropped);
}

// A scraped chunk is fully read, then the write cursor almost laps the ring
// before the producer's final commit arrives. Rewriting in place would leave
// the recovered fragments right in the cursor's path, so they'd be evicted
// before the next read (and the kFragBegin at the end would strand its
// continuation). The commit must be relocated to the write cursor instead.
TEST_F(TraceBufferV2Test, ScrapedChunkRecommit_RelocateToWritePos) {
  ResetBuffer(4096);
  const auto& stats = trace_buffer()->stats();

  // Scrape of the writer's open chunk: 'b' is dropped as the incomplete tail.
  // The full SMB chunk size (512) is reserved so re-commits can grow.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'a')
      .AddPacket(32, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Other writers fill the rest of the buffer exactly up to the end and get
  // drained: the write cursor is now right behind the pinned scraped copy in
  // ring order.
  for (ChunkID c = 0; c < 3; c++) {
    CreateChunk(ProducerID(2), WriterID(2), c)
        .AddPacket(1024 - 16, 'x')
        .CopyIntoTraceBuffer();
  }
  CreateChunk(ProducerID(2), WriterID(2), ChunkID(3))
      .AddPacket(512 - 16, 'y')
      .CopyIntoTraceBuffer();
  ASSERT_EQ(0u, size_to_end());
  trace_buffer()->BeginRead();
  while (!ReadPacket().empty()) {
  }
  EXPECT_EQ(0u, stats.readaheads_failed());
  EXPECT_EQ(0u, stats.chunks_overwritten());

  // The producer finally commits ChunkID(0) for real: the payload grew and the
  // chunk now ends with a fragment continuing on the (still uncommitted) next
  // chunk.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'a')
      .AddPacket(32, 'b')
      .AddPacket(64, 'c', kContOnNextChunk)
      .CopyIntoTraceBuffer();
  EXPECT_EQ(0u, stats.chunks_rewritten());
  EXPECT_EQ(1u, stats.chunks_relocated());
  EXPECT_EQ(1u, stats.write_wrap_count());

  // An unrelated write lands where the stale copy used to be. With the
  // in-place rewrite this used to evict the re-committed fragments.
  CreateChunk(ProducerID(2), WriterID(2), ChunkID(4))
      .AddPacket(512 - 16, 'z')
      .CopyIntoTraceBuffer();
  EXPECT_EQ(0u, stats.readaheads_failed());
  EXPECT_EQ(0u, stats.chunks_overwritten());

  // The continuation chunk arrives at the next flush.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(32, 'd', kContFromPrevChunk)
      .AddPacket(32, 'e')
      .CopyIntoTraceBuffer();

  // Everything is readable: 'b' and the reassembled c+d packet. The consumed
  // 'a' is not duplicated and no data loss is reported on the sequence.
  trace_buffer()->BeginRead();
  uint32_t previous_packet_dropped = 0;
  TraceBuffer::PacketSequenceProperties seq_props{};
  ASSERT_THAT(ReadPacket(&seq_props, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32, 'b')));
  EXPECT_EQ(ProducerID(1), seq_props.producer_id_trusted);
  EXPECT_EQ(0u, previous_packet_dropped);
  ASSERT_THAT(
      ReadPacket(nullptr, &previous_packet_dropped),
      ElementsAre(FakePacketFragment(64, 'c'), FakePacketFragment(32, 'd')));
  EXPECT_EQ(0u, previous_packet_dropped);
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(512 - 16, 'z')));
  EXPECT_EQ(0u, previous_packet_dropped);
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32, 'e')));
  EXPECT_EQ(0u, previous_packet_dropped);
  ASSERT_THAT(ReadPacket(), IsEmpty());
  EXPECT_EQ(1u, stats.readaheads_succeeded());
}

// A fully-read scraped copy relocates on any re-commit that adds fragments,
// including a later scrape. The remaining gate is the unread payload: once the
// relocated copy holds packets nobody has read, the final commit has to grow it
// in place, which is the only way to do that without re-ordering them.
TEST_F(TraceBufferV2Test, ScrapedChunkRecommit_InPlaceWhenGatesFail) {
  ResetBuffer(4096);
  const auto& stats = trace_buffer()->stats();

  // First scrape: only 'a' visible ('b' dropped as the incomplete tail). The
  // full SMB chunk size (512) is reserved so re-commits can grow.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'a')
      .AddPacket(32, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Second scrape grows the payload ('b' becomes visible, 'c' is the new
  // incomplete tail). 'a' is fully consumed, so this relocates.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'a')
      .AddPacket(32, 'b')
      .AddPacket(32, 'c')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);
  EXPECT_EQ(0u, stats.chunks_rewritten());
  EXPECT_EQ(1u, stats.chunks_relocated());

  // The final commit arrives, but 'b' and 'c' have not been read yet: the copy
  // is not fully consumed, so it has to be grown in place.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'a')
      .AddPacket(32, 'b')
      .AddPacket(32, 'c')
      .AddPacket(32, 'd')
      .CopyIntoTraceBuffer();
  EXPECT_EQ(1u, stats.chunks_rewritten());
  EXPECT_EQ(1u, stats.chunks_relocated());

  // 'a' is not re-emitted; everything written after it reads back in order.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'c')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'd')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Same setup as ScrapedChunkRecommit_RelocateToWritePos, except the flush that
// grows the pinned copy is another scrape rather than the producer's final
// commit. Rewriting in place would leave the recovered fragment in the cursor's
// path, where the next write evicts it before the read that would have
// collected it. The ring has plenty of room at this point, so the loss is
// premature rather than a capacity problem.
TEST_F(TraceBufferV2Test, ScrapedChunkReScrape_EvictedBeforeNextRead) {
  ResetBuffer(4096);
  const auto& stats = trace_buffer()->stats();

  // First scrape of the writer's open chunk: 'b' is the incomplete tail.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'a')
      .AddPacket(32, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Other writers fill the rest of the ring and get drained: the write cursor
  // is now right behind the pinned scraped copy in ring order.
  for (ChunkID c = 0; c < 3; c++) {
    CreateChunk(ProducerID(2), WriterID(2), c)
        .AddPacket(1024 - 16, 'x')
        .CopyIntoTraceBuffer();
  }
  CreateChunk(ProducerID(2), WriterID(2), ChunkID(3))
      .AddPacket(512 - 16, 'y')
      .CopyIntoTraceBuffer();
  ASSERT_EQ(0u, size_to_end());
  trace_buffer()->BeginRead();
  while (!ReadPacket().empty()) {
  }
  EXPECT_EQ(0u, stats.chunks_overwritten());

  // Next flush: the producer is still mid-chunk, so the service scrapes it
  // again and 'b' becomes visible.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'a')
      .AddPacket(32, 'b')
      .AddPacket(32, 'c')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);
  EXPECT_EQ(0u, stats.chunks_rewritten());
  EXPECT_EQ(1u, stats.chunks_relocated());

  // One unrelated chunk arrives before the read: it lands where the stale copy
  // used to be. With the in-place rewrite this used to evict 'b'.
  CreateChunk(ProducerID(2), WriterID(2), ChunkID(4))
      .AddPacket(512 - 16, 'z')
      .CopyIntoTraceBuffer();

  EXPECT_EQ(0u, stats.chunks_overwritten());
  EXPECT_EQ(0u, stats.bytes_overwritten());

  trace_buffer()->BeginRead();
  uint32_t previous_packet_dropped = 0;
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32, 'b')));
  EXPECT_EQ(0u, previous_packet_dropped);
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(512 - 16, 'z')));
  EXPECT_EQ(0u, previous_packet_dropped);
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// kDiscard counterpart of Override_ReCommitIncompleteOnFullBuffer. The write
// cursor never wraps here, so the stale-offset race can't happen, and
// relocating would hit the end of the buffer and drop the recovered 'b'/'c'.
// The |buffer_can_lap| guard keeps the in-place rewrite.
TEST_F(TraceBufferV2Test, ScrapedChunkRecommit_InPlaceOnFullDiscardBuffer) {
  ResetBuffer(4096, TraceBuffer::kDiscard);
  const auto& stats = trace_buffer()->stats();

  // Scrape chunk 0: [Whole 'a'] [kFragBegin 'b'] padded to 1024. Only 'a' is
  // visible; the 1024-byte slot is reserved for the later commit.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(10, 'b', kContOnNextChunk)
      .PadTo(1024)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);

  // Read 'a'. payload_avail → 0 but kChunkIncomplete keeps the copy pinned.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Fill the buffer up to the end. wr_ reaches size_ (size_to_end() == 0).
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(1))
      .AddPacket(1024 - 16, 'x')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(2))
      .AddPacket(1024 - 16, 'y')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(3))
      .AddPacket(1024 - 16, 'z')
      .CopyIntoTraceBuffer();
  ASSERT_EQ(0u, size_to_end());

  // Final commit of chunk 0. On kDiscard this must be rewritten in place, not
  // relocated: the recovered 'b'/'c' are preserved, nothing is discarded and
  // the write cursor does not wrap.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(10, 'b')
      .AddPacket(100, 'c')
      .PadTo(1024)
      .CopyIntoTraceBuffer(/*chunk_complete=*/true);
  EXPECT_EQ(1u, stats.chunks_rewritten());
  EXPECT_EQ(0u, stats.chunks_relocated());
  EXPECT_EQ(0u, stats.chunks_discarded());
  EXPECT_EQ(0u, stats.write_wrap_count());

  // 'a' is not re-emitted; the recovered 'b'/'c' survive alongside x/y/z. The
  // in-place rewrite keeps chunk 0 at its original offset (ahead of x/y/z in
  // buffer order), so 'b'/'c' read back first.
  trace_buffer()->BeginRead();
  uint32_t dropped = 0;
  ASSERT_THAT(ReadPacket(nullptr, &dropped),
              ElementsAre(FakePacketFragment(10, 'b')));
  EXPECT_FALSE(dropped);
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(100, 'c')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1024 - 16, 'x')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1024 - 16, 'y')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1024 - 16, 'z')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// The continuation chunk is already in the buffer when the final commit
// arrives: reads stall on the incomplete chunk, so a later chunk of the same
// sequence sits behind it in seq.chunks. The erase must leave the sequence
// non-empty and reassembly must still work across the relocation boundary.
TEST_F(TraceBufferV2Test, ScrapedChunkRecommit_ContinuationAlreadyPresent) {
  ResetBuffer(4096);
  const auto& stats = trace_buffer()->stats();

  // Scrape chunk 0: only 'a' visible ('b' dropped).
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'a')
      .AddPacket(32, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Chunk 1 (the continuation, complete) arrives while chunk 0 is still the
  // pinned incomplete first chunk: reads stalled on chunk 0, so chunk 1 sits
  // behind it in seq.chunks.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(32, 'd', kContFromPrevChunk)
      .AddPacket(32, 'e')
      .CopyIntoTraceBuffer();

  // Final commit of chunk 0: grows and ends with a kFragBegin ('c') that
  // continues onto the already-present chunk 1.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'a')
      .AddPacket(32, 'b')
      .AddPacket(64, 'c', kContOnNextChunk)
      .CopyIntoTraceBuffer();
  EXPECT_EQ(0u, stats.chunks_rewritten());
  EXPECT_EQ(1u, stats.chunks_relocated());

  // 'a' not re-emitted; 'b', then the reassembled c+d, then 'e'. No data loss.
  trace_buffer()->BeginRead();
  uint32_t dropped = 0;
  ASSERT_THAT(ReadPacket(nullptr, &dropped),
              ElementsAre(FakePacketFragment(32, 'b')));
  EXPECT_EQ(0u, dropped);
  ASSERT_THAT(
      ReadPacket(nullptr, &dropped),
      ElementsAre(FakePacketFragment(64, 'c'), FakePacketFragment(32, 'd')));
  EXPECT_EQ(0u, dropped);
  ASSERT_THAT(ReadPacket(nullptr, &dropped),
              ElementsAre(FakePacketFragment(32, 'e')));
  EXPECT_EQ(0u, dropped);
  ASSERT_THAT(ReadPacket(), IsEmpty());
  EXPECT_EQ(1u, stats.readaheads_succeeded());
}

// ---------------------
// Malicious input tests
// ---------------------

TEST_F(TraceBufferV2Test, Malicious_ZeroSizedChunk) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'a')
      .CopyIntoTraceBuffer();

  uint8_t valid_ptr = 0;
  trace_buffer()->CopyChunkUntrusted(
      ProducerID(1), ClientIdentity(uid_t(0), pid_t(0)), WriterID(1),
      ChunkID(1), 1 /* num packets */, 0 /* flags */, true /* chunk_complete */,
      &valid_ptr, sizeof(valid_ptr));

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(32, 'b')
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'b')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Attempting to write a chunk bigger than ChunkRecord::kMaxSize should end up
// in a no-op.
TEST_F(TraceBufferV2Test, Malicious_ChunkTooBig) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(4096, 'a')
      .AddPacket(2048, 'b')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Malicious_DeclareMorePacketsBeyondBoundaries) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(64, 'a')
      .IncrementNumPackets()
      .IncrementNumPackets()
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(2), ChunkID(0))
      .IncrementNumPackets()
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(3), ChunkID(0))
      .AddPacket(32, 'b')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(64, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'b')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Malicious_ZeroVarintHeader) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();
  // Create a standalone chunk where the varint header is == 0.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(4, 'a')
      .ClearBytes(0, 1)
      .AddPacket(4, 'b')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(0))
      .AddPacket(4, 'c')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(4, 'c')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Forge a chunk where the first packet is valid but the second packet has a
// varint header that continues beyond the end of the chunk (and also beyond the
// end of the buffer).
TEST_F(TraceBufferV2Test, Malicious_OverflowingVarintHeader) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(4079, 'a')  // 4079 := 4096 - sizeof(ChunkRecord) - 1
      .AddPacket({0x82})  // 0x8*: that the varint continues on the next byte.
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(4079, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Malicious_VarintHeaderTooBig) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();

  // Add a valid chunk.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'a')
      .CopyIntoTraceBuffer();

  // Forge a packet which has a varint header that is just off by one.
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(0))
      .AddPacket({0x16, '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b',
                  'c', 'd', 'e', 'f'})
      .CopyIntoTraceBuffer();

  // Forge a packet which has a varint header that tries to hit an overflow.
  CreateChunk(ProducerID(3), WriterID(1), ChunkID(0))
      .AddPacket({0xff, 0xff, 0xff, 0x7f})
      .CopyIntoTraceBuffer();

  // Forge a packet which has a jumbo varint header: 0xff, 0xff .. 0x7f.
  std::vector<uint8_t> chunk;
  chunk.insert(chunk.end(), 128 - sizeof(internal::TBChunk), 0xff);
  chunk.back() = 0x7f;
  trace_buffer()->CopyChunkUntrusted(
      ProducerID(4), ClientIdentity(uid_t(0), pid_t(0)), WriterID(1),
      ChunkID(1), 1 /* num packets */, 0 /* flags*/, true /* chunk_complete*/,
      chunk.data(), chunk.size());

  // Add a valid chunk.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(32, 'b')
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'b')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Similar to Malicious_VarintHeaderTooBig, but this time the full chunk
// contains an enormous varint number that tries to overflow.
TEST_F(TraceBufferV2Test, Malicious_JumboVarint) {
  ResetBuffer(64 * 1024);
  SuppressClientDchecksForTesting();

  std::vector<uint8_t> chunk;
  chunk.insert(chunk.end(), 64 * 1024 - sizeof(internal::TBChunk) * 2, 0xff);
  chunk.back() = 0x7f;
  for (int i = 0; i < 3; i++) {
    trace_buffer()->CopyChunkUntrusted(
        ProducerID(1), ClientIdentity(uid_t(0), pid_t(0)), WriterID(1),
        ChunkID(1), 1 /* num packets */, 0 /* flags */,
        true /* chunk_complete */, chunk.data(), chunk.size());
  }

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Checks that the fragment header parsing in FragIterator (which has fast paths
// for 1-byte and 4-byte varints) behaves exactly like the generic ParseVarInt
// for valid, redundant, malformed and truncated headers.
TEST(TraceBufferV2FragIteratorTest, HeaderParsingMatchesParseVarInt) {
  // Encodes |value| as a varint of exactly |len| bytes (redundant if needed).
  auto encode = [](uint64_t value, size_t len) {
    std::vector<uint8_t> res;
    for (size_t i = 0; i < len; i++) {
      uint8_t byte = static_cast<uint8_t>(value & 0x7f);
      value >>= 7;
      res.push_back(i + 1 < len ? (byte | 0x80) : byte);
    }
    return res;
  };

  std::vector<std::vector<uint8_t>> headers;
  const uint64_t kValues[] = {
      0,          1,
      5,          127,
      128,        300,
      4076,       16383,
      16384,      (1ull << 21) - 1,
      1ull << 21, SharedMemoryABI::kPacketSizeDropPacket,
      1ull << 28, 1ull << 35,
      ~0ull};
  for (uint64_t value : kValues) {
    for (size_t len = 1; len <= 10; len++) {
      if (len < 10 && value >> (7 * len))
        continue;  // Doesn't fit.
      headers.push_back(encode(value, len));
    }
  }
  // Malformed / unusual headers.
  headers.push_back({0x05, 0x80, 0x80, 0x80});  // 1-byte, then garbage.
  headers.push_back({0x85, 0x05, 0x80, 0x80});  // 2-byte, then garbage.
  headers.push_back({0x85, 0x85, 0x05, 0x80});  // 3-byte, then garbage.
  headers.push_back({0x80, 0x80, 0x80, 0x80});  // Truncated (if size == 4).
  headers.push_back({0xff, 0xff, 0xff, 0xff});
  headers.push_back({0x80, 0x00, 0x80, 0x00});
  headers.push_back(std::vector<uint8_t>(10, 0xff));  // 10th byte has MSB set.
  headers.push_back(std::vector<uint8_t>(11, 0x80));  // Too long.
  {
    std::vector<uint8_t> h(10, 0x80);
    h.push_back(0x00);  // 11-byte varint: too long.
    headers.push_back(h);
  }

  constexpr size_t kMaxPayload = 20000;
  for (const auto& hdr : headers) {
    // Try chunk sizes that truncate the header, and sizes around the boundary
    // where the payload stated by the header exactly fits.
    std::vector<size_t> sizes;
    for (size_t n = 0; n <= hdr.size() + 2; n++)
      sizes.push_back(n);
    uint64_t stated = 0;
    const uint8_t* end = protozero::proto_utils::ParseVarInt(
        hdr.data(), hdr.data() + hdr.size(), &stated);
    size_t hdr_len = static_cast<size_t>(end - hdr.data());
    if (hdr_len > 0 && stated <= kMaxPayload) {
      for (size_t delta = 0; delta <= 2; delta++) {
        size_t n = hdr_len + static_cast<size_t>(stated) + delta;
        if (n >= 1)
          sizes.push_back(n - 1);
        sizes.push_back(n);
      }
    }

    for (size_t size : sizes) {
      // Allocate exactly |size| bytes so ASan can catch reads past the end.
      std::unique_ptr<uint8_t[]> buf(new uint8_t[std::max<size_t>(size, 1)]);
      for (size_t i = 0; i < size; i++)
        buf[i] = i < hdr.size() ? hdr[i] : 0;

      // Compute the expected result using the generic ParseVarInt.
      uint64_t exp_value = 0;
      const uint8_t* exp_end = protozero::proto_utils::ParseVarInt(
          buf.get(), buf.get() + size, &exp_value);
      size_t exp_hdr_size = static_cast<size_t>(exp_end - buf.get());
      bool exp_frag = false;
      bool exp_corrupted = false;
      bool exp_drop = false;
      if (size == 0) {
        // No fragment, but not an error either.
      } else if (exp_hdr_size == 0) {
        exp_corrupted = true;
      } else if (exp_value == SharedMemoryABI::kPacketSizeDropPacket) {
        exp_drop = true;
      } else if (exp_value > size - exp_hdr_size) {
        exp_corrupted = true;
      } else {
        exp_frag = true;
      }

      internal::FragIterator it(buf.get(), size, /*flags=*/0);
      internal::Frag frag{};
      bool has_frag = it.NextFragmentInChunk(&frag);
      std::string ctx =
          "hdr=" +
          base::ToHex(reinterpret_cast<const char*>(hdr.data()), hdr.size()) +
          " size=" + std::to_string(size);
      ASSERT_EQ(has_frag, exp_frag) << ctx;
      ASSERT_EQ(it.chunk_corrupted(), exp_corrupted) << ctx;
      ASSERT_EQ(it.trace_writer_data_drop(), exp_drop) << ctx;
      if (!exp_frag)
        continue;
      ASSERT_EQ(frag.begin, buf.get() + exp_hdr_size) << ctx;
      ASSERT_EQ(frag.hdr_size, exp_hdr_size) << ctx;
      ASSERT_EQ(frag.size, exp_value) << ctx;
      ASSERT_EQ(frag.type, internal::Frag::kFragWholePacket) << ctx;
      ASSERT_EQ(it.next_frag_off(), exp_hdr_size + exp_value) << ctx;
    }
  }
}

// Like the Malicious_ZeroVarintHeader, but put the chunk in the middle of a
// sequence that would be otherwise valid. The zero-sized fragment should be
// skipped.
TEST_F(TraceBufferV2Test, Malicious_ZeroVarintHeaderInSequence) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(4, 'a', kContOnNextChunk)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(4, 'b', kContFromPrevChunk | kContOnNextChunk)
      .ClearBytes(0, 1)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(4, 'c', kContFromPrevChunk)
      .AddPacket(4, 'd')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(3))
      .AddPacket(4, 'e')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(3))
      .AddPacket(5, 'f')
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(4, 'a'),
                                        FakePacketFragment(4, 'c')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(4, 'd')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(4, 'e')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(5, 'f')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Similar to Malicious_ZeroVarintHeaderInSequence, but this time the zero-sized
// fragment is the last fragment for a chunk and is marked for continuation. The
// zero-sized fragment should be skipped.
TEST_F(TraceBufferV2Test, Malicious_ZeroVarintHeaderAtEndOfChunk) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(4, 'a')
      .AddPacket(4, 'b', kContOnNextChunk)
      .ClearBytes(4, 4)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(4, 'c', kContFromPrevChunk)
      .AddPacket(4, 'd')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(4, 'e')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(3))
      .AddPacket(4, 'f')
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(4, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(4, 'c')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(4, 'd')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(4, 'e')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(4, 'f')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Malicious_PatchOutOfBounds) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(2048, 'a')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(16, 'b')
      .CopyIntoTraceBuffer();
  size_t offsets[] = {13,          16,          size_t(-4),
                      size_t(-8),  size_t(-12), size_t(-16),
                      size_t(-20), size_t(-32), size_t(-1024)};
  for (size_t offset : offsets) {
    ASSERT_FALSE(TryPatchChunkContents(ProducerID(1), WriterID(1), ChunkID(1),
                                       {{offset, {{'0', 'd', 'a', 'y'}}}}));
  }
  EXPECT_EQ(trace_buffer()->stats().patches_failed(), std::size(offsets));
}

TEST_F(TraceBufferV2Test, Malicious_OverrideWithShorterChunkSize) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(2048, 'a')
      .CopyIntoTraceBuffer();
  // The service should ignore this override of the chunk since the chunk size
  // is different.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(1024, 'b')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(2048, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Malicious_OverrideWithShorterChunkSizeAfterRead) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(30, 'a')
      .AddPacket(40, 'b')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(40, 'b')));

  // The service should ignore this override of the chunk since the chunk size
  // is different.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(10, 'a')
      .AddPacket(10, 'b')
      .AddPacket(10, 'c')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Test that the service didn't get stuck in some indeterminate state.
  // Writing a valid chunk with a larger ID should make things work again.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(10, 'd')
      .AddPacket(10, 'e')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(10, 'd')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(10, 'e')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Malicious_OverrideWithDifferentOffsetAfterRead) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(30, 'a')
      .AddPacket(40, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(40, 'b')));

  // The attacker in this case speculates on the fact that the read pointer is
  // @ 70 which is >> the size of the new chunk we overwrite.
  // The service will not discard this override since the chunk size is correct.
  // However, it should detect that the packet headers at the current read
  // offset are invalid and skip the read of this chunk.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(10, 'a')
      .AddPacket(10, 'b')
      .AddPacket(10, 'c')
      .PadTo(512)
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Test that the service didn't get stuck in some indeterminate state.
  // Writing a valid chunk with a larger ID should make things work again.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(10, 'd')
      .AddPacket(10, 'e')
      .PadTo(512)
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(10, 'd')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(10, 'e')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// -------------------
// Re-writing same chunk id
// -------------------

TEST_F(TraceBufferV2Test, Override_ReCommitBeforeRead) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(100, 'a')
      .AddPacket(100, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);
  EXPECT_EQ(0u, trace_buffer()->stats().chunks_rewritten());
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(100, 'a')
      .AddPacket(100, 'b')
      .AddPacket(100, 'c')
      .AddPacket(100, 'd')
      .PadTo(512)
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  EXPECT_EQ(1u, trace_buffer()->stats().chunks_rewritten());
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(100, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(100, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(100, 'c')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(100, 'd')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Override_ReCommitAfterPartialRead) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .AddPacket(40, 'c')
      .AddPacket(50, 'd')
      .PadTo(512)
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(40, 'c')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(50, 'd')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Override_ReCommitAfterFullRead) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .AddPacket(5, '_')  // The last frag of an incomplete chunk is ignored.
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'b')));

  // Overriding a complete packet here would trigger a DCHECK because the packet
  // was already marked as complete.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .AddPacket(40, 'c')
      .AddPacket(50, 'd')
      .PadTo(512)
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(40, 'c')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(50, 'd')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// See also the Malicious_Override* tests above.
TEST_F(TraceBufferV2Test, Override_ReCommitInvalid) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(40, 'c')
      .AddPacket(50, 'd')
      .PadTo(512)
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(40, 'c')));

  // This should not happen when the producer behaves correctly, since it
  // shouldn't change the contents of chunk 0 after having allocated chunk 1.
  //
  // Since we've already started reading from chunk 1, TraceBufferV2 will
  // recognize this and discard the override.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'e')
      .AddPacket(60, 'f')
      .AddPacket(70, 'g')
      .PadTo(512)
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(50, 'd')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Override_ReCommitReordered) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));

  // Recommit chunk 0 and add chunk 1, but do this out of order.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(50, 'd')
      .AddPacket(60, 'e')
      .PadTo(512)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .AddPacket(40, 'c')
      .PadTo(512)
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(40, 'c')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(50, 'd')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(60, 'e')));
}

TEST_F(TraceBufferV2Test, Override_ReCommitReorderedFragmenting) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));

  // Recommit chunk 0 and add chunk 1, but do this out of order.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(50, 'd', kContFromPrevChunk)
      .AddPacket(60, 'e')
      .PadTo(512)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .AddPacket(40, 'c', kContOnNextChunk)
      .PadTo(512)
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(40, 'c'),
                                        FakePacketFragment(50, 'd')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(60, 'e')));
}

TEST_F(TraceBufferV2Test, Override_ReCommitSameBeforeRead) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer();

  // Commit again the same chunk.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer();

  // Then write some new content in a new chunk.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(40, 'c')
      .AddPacket(50, 'd')
      .PadTo(512)
      .CopyIntoTraceBuffer();

  // The reader should keep reading from the new chunk.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(40, 'c')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(50, 'd')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Override_ReCommitSameAfterRead) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'b')));

  // This re-commit should be ignored. We just re-committed an identical chunk.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer();

  // Then write some new content in a new chunk.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(40, 'c')
      .AddPacket(50, 'd')
      .PadTo(512)
      .CopyIntoTraceBuffer();

  // The reader should keep reading from the new chunk.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(40, 'c')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(50, 'd')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Override_ReCommitIncompleteAfterReadOutOfOrder) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));
  // The last packet in an incomplete chunk should be ignored as the producer
  // may not have completed writing it.
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Then write some new content in a new chunk.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(40, 'c')
      .AddPacket(50, 'd')
      .PadTo(512)
      .CopyIntoTraceBuffer();
  // The read still shouldn't be advancing past the incomplete chunk.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Recommit the original chunk with no changes but mark as complete.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/true);

  // Reading should resume from the now completed chunk.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(40, 'c')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(50, 'd')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Override_ReCommitIncompleteFragmenting) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b', kContOnNextChunk)
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));
  // The last packet in an incomplete chunk should be ignored as the producer
  // may not have completed writing it.
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Then write some new content in a new chunk.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(40, 'c', kContFromPrevChunk)
      .AddPacket(50, 'd')
      .PadTo(512)
      .CopyIntoTraceBuffer();
  // The read still shouldn't be advancing past the incomplete chunk.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Recommit the original chunk with no changes but mark as complete.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b', kContOnNextChunk)
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/true);

  // Reading should resume from the now completed chunk.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'b'),
                                        FakePacketFragment(40, 'c')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(50, 'd')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, Override_EndOfBuffer) {
  ResetBuffer(3072);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .PadTo(2048)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));
  // The last packet in an incomplete chunk should be ignored as the producer
  // may not have completed writing it.
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Recommit the original chunk with no changes but mark as complete.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .PadTo(2048)
      .CopyIntoTraceBuffer(/*chunk_complete=*/true);

  // Reading should resume from the now completed chunk.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'b')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, DiscardPolicy) {
  ResetBuffer(4096, TraceBufferV2::kDiscard);

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32 - 16, 'a')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(4000 - 16, 'b')
      .CopyIntoTraceBuffer();
  // Leave 32 bytes free at the end of the buffer.

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32 - 16, 'a')));

  // This should still fit
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(20 - 16, 'c')
      .CopyIntoTraceBuffer();

  // Neither of these should fit.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(3))
      .AddPacket(48 - 16, 'x')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(4))
      .AddPacket(48 - 16, 'x')
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(4000 - 16, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20 - 16, 'c')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // More writes should still be discarded.
  for (int i = 0; i < 3; i++) {
    CreateChunk(ProducerID(1), WriterID(i + 10), ChunkID(0))
        .AddPacket(64 - 16, 'X')
        .CopyIntoTraceBuffer();
  }
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, NoDataLossIfReaderCatchesUp) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();

  for (WriterID i = 0; i < 3; i++) {
    CreateChunk(ProducerID(1), WriterID(i), ChunkID(0))
        .AddPacket(2000, 'a')
        .CopyIntoTraceBuffer();

    CreateChunk(ProducerID(1), WriterID(i), ChunkID(1))
        .AddPacket(1000, 'b')
        .CopyIntoTraceBuffer();

    uint32_t previous_packet_dropped = 0;
    trace_buffer()->BeginRead();
    ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
                ElementsAre(FakePacketFragment(2000, 'a')));
    ASSERT_FALSE(previous_packet_dropped);

    // This will wrap and get written @ wr_ = 0.
    CreateChunk(ProducerID(1), WriterID(i), ChunkID(2))
        .AddPacket(2000, 'c')
        .CopyIntoTraceBuffer();
    trace_buffer()->BeginRead();
    ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
                ElementsAre(FakePacketFragment(1000, 'b')));
    ASSERT_FALSE(previous_packet_dropped);

    CreateChunk(ProducerID(1), WriterID(i), ChunkID(3))
        .AddPacket(2000, 'd')
        .CopyIntoTraceBuffer();
    trace_buffer()->BeginRead();
    ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
                ElementsAre(FakePacketFragment(2000, 'c')));
    ASSERT_FALSE(previous_packet_dropped);

    ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
                ElementsAre(FakePacketFragment(2000, 'd')));
    ASSERT_FALSE(previous_packet_dropped);
    ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped), IsEmpty());
  }
}

TEST_F(TraceBufferV2Test, PacketDropOnOverwrite) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(10, 'a')
      .CopyIntoTraceBuffer();

  uint32_t previous_packet_dropped = 0;
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(10, 'a')));
  ASSERT_FALSE(previous_packet_dropped);

  // Write two large chunks that don't fit into the buffer at the same time. We
  // will drop the former one before we can read it.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(2000, 'b')
      .CopyIntoTraceBuffer();

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(3))
      .AddPacket(3000, 'c')
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(3000, 'c')));
  ASSERT_TRUE(previous_packet_dropped);
}

TEST_F(TraceBufferV2Test, Clone_NoFragments) {
  ResetBuffer(4096);
  const char kNumWriters = 3;
  for (char i = 'A'; i < 'A' + kNumWriters; i++) {
    ASSERT_EQ(32u, CreateChunk(ProducerID(0), WriterID(i), ChunkID(0))
                       .AddPacket(32 - 16, i)
                       .CopyIntoTraceBuffer());
  }

  // Now create a snapshot and make sure we always read all the packets.
  std::unique_ptr<TraceBuffer> snap = trace_buffer()->CloneReadOnly();
  trace_buffer_.reset();

  ASSERT_EQ(snap->used_size(), 32u * kNumWriters);
  snap->BeginRead();
  for (char i = 'A'; i < 'A' + kNumWriters; i++) {
    auto frags = ReadPacket(snap);
    ASSERT_THAT(frags, ElementsAre(FakePacketFragment(32 - 16, i)));
  }
  ASSERT_THAT(ReadPacket(snap), IsEmpty());
}

TEST_F(TraceBufferV2Test, Clone_FragmentsOutOfOrder) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(10, 'a')
      .AddPacket(10, '_')
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(30, 'd')
      .CopyIntoTraceBuffer();

  {
    // Create a snapshot before the middle chunk is copied. Only 'a' should
    // be readable at this point.
    std::unique_ptr<TraceBuffer> snap = trace_buffer()->CloneReadOnly();
    snap->BeginRead();
    ASSERT_THAT(ReadPacket(snap), ElementsAre(FakePacketFragment(10, 'a')));
    ASSERT_THAT(ReadPacket(snap), IsEmpty());
  }

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(20, 'c')
      .CopyIntoTraceBuffer();

  // Recommit (out of order) chunk 0, marking it as complete this time.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(10, 'a')
      .AddPacket(10, 'b')
      .CopyIntoTraceBuffer();

  // Now all three packes should be readable.
  std::unique_ptr<TraceBuffer> snap = trace_buffer()->CloneReadOnly();
  snap->BeginRead();
  ASSERT_THAT(ReadPacket(snap), ElementsAre(FakePacketFragment(10, 'a')));
  ASSERT_THAT(ReadPacket(snap), ElementsAre(FakePacketFragment(10, 'b')));
  ASSERT_THAT(ReadPacket(snap), ElementsAre(FakePacketFragment(20, 'c')));
  ASSERT_THAT(ReadPacket(snap), ElementsAre(FakePacketFragment(30, 'd')));
  ASSERT_THAT(ReadPacket(snap), IsEmpty());
}

TEST_F(TraceBufferV2Test, Clone_WithPatches) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(100, 'a')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(0))
      .AddPacket(9, 'b')
      .ClearBytes(5, 4)  // 5 := 4th payload byte. Byte 0 is the varint header
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(3), WriterID(1), ChunkID(0))
      .AddPacket(100, 'c')
      .CopyIntoTraceBuffer();
  ASSERT_TRUE(TryPatchChunkContents(ProducerID(2), WriterID(1), ChunkID(0),
                                    {{5, {{'Y', 'M', 'C', 'A'}}}}));

  std::unique_ptr<TraceBuffer> snap = trace_buffer()->CloneReadOnly();
  snap->BeginRead();
  ASSERT_THAT(ReadPacket(snap), ElementsAre(FakePacketFragment(100, 'a')));
  ASSERT_THAT(ReadPacket(snap), ElementsAre(FakePacketFragment("b00-YMCA", 8)));
  ASSERT_THAT(ReadPacket(snap), ElementsAre(FakePacketFragment(100, 'c')));
  ASSERT_THAT(ReadPacket(snap), IsEmpty());
}

TEST_F(TraceBufferV2Test, Clone_Wrapping) {
  ResetBuffer(4096);
  const size_t kFrgSize = 1024 - 16;  // For perfect wrapping every 4 fragments
  for (WriterID i = 0; i < 6; i++) {
    CreateChunk(ProducerID(1), WriterID(i), ChunkID(0))
        .AddPacket(kFrgSize, static_cast<char>('a' + i))
        .CopyIntoTraceBuffer();
  }
  std::unique_ptr<TraceBuffer> snap = trace_buffer()->CloneReadOnly();
  ASSERT_EQ(snap->used_size(), snap->size());
  snap->BeginRead();
  ASSERT_THAT(ReadPacket(snap), ElementsAre(FakePacketFragment(kFrgSize, 'c')));
  ASSERT_THAT(ReadPacket(snap), ElementsAre(FakePacketFragment(kFrgSize, 'd')));
  ASSERT_THAT(ReadPacket(snap), ElementsAre(FakePacketFragment(kFrgSize, 'e')));
  ASSERT_THAT(ReadPacket(snap), ElementsAre(FakePacketFragment(kFrgSize, 'f')));
  ASSERT_THAT(ReadPacket(snap), IsEmpty());
}

TEST_F(TraceBufferV2Test, Clone_WrappingWithPadding) {
  ResetBuffer(4096);
  // First create one 2KB chunk, so the contents are [aaaaaaaa00000000].
  CreateChunk(ProducerID(1), WriterID(0), ChunkID(0))
      .AddPacket(2048, static_cast<char>('a'))
      .CopyIntoTraceBuffer();

  // Then write a 3KB chunk that fits in the buffer, but requires zero padding.
  // and restarting from the beginning, so the contents are [bbbbbbbbbbbb0000].
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(3192, static_cast<char>('b'))
      .CopyIntoTraceBuffer();

  std::unique_ptr<TraceBuffer> snap = trace_buffer()->CloneReadOnly();
  ASSERT_EQ(snap->used_size(), internal::TBChunk::OuterSize(3192u));
  snap->BeginRead();
  ASSERT_THAT(ReadPacket(snap), ElementsAre(FakePacketFragment(3192, 'b')));
  ASSERT_THAT(ReadPacket(snap), IsEmpty());
}

TEST_F(TraceBufferV2Test, Clone_CommitOnlyUsedSize) {
  const size_t kPages = 32;
  const size_t page_size = base::GetSysPageSize();
  ResetBuffer(page_size * kPages);
  CreateChunk(ProducerID(1), WriterID(0), ChunkID(0))
      .AddPacket(1024, static_cast<char>('a'))
      .CopyIntoTraceBuffer();

  using base::vm_test_utils::IsMapped;
  auto is_only_first_page_mapped = [&](const TraceBuffer& buf) {
    bool first_mapped = IsMapped(GetBufData(buf), page_size);
    bool rest_mapped = IsMapped(GetBufData(buf) + page_size, kPages - 1);
    return first_mapped && !rest_mapped;
  };

  // If the test doesn't work as expected until here, there is no point checking
  // that the same assumptions hold true on the cloned buffer. Various platforms
  // can legitimately pre-fetch memory even if we don't page fault (also asan).
  if (!is_only_first_page_mapped(*trace_buffer()))
    GTEST_SKIP() << "VM commit detection not supported";

  std::unique_ptr<TraceBuffer> snap = trace_buffer()->CloneReadOnly();
  ASSERT_EQ(snap->used_size(), trace_buffer()->used_size());
  ASSERT_TRUE(is_only_first_page_mapped(*snap));
}

TEST_F(TraceBufferV2Test, Clone_PreservesWriterStats) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(10, 'a')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(2), WriterID(3), ChunkID(0))
      .AddPacket(20, 'b')
      .CopyIntoTraceBuffer();

  std::unique_ptr<TraceBuffer> snap = trace_buffer()->CloneReadOnly();
  trace_buffer_.reset();

  std::vector<ProducerAndWriterID> keys;
  for (auto it = snap->writer_stats().GetIterator(); it; ++it)
    keys.push_back(it.key());
  EXPECT_THAT(keys, UnorderedElementsAre(MkProducerAndWriterID(1, 1),
                                         MkProducerAndWriterID(2, 3)));
}

TEST_F(TraceBufferV2Test, ChunkGaps_WithinSameReadCycle) {
  ResetBuffer(4096);

  ASSERT_EQ(32u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
                     .AddPacket(32 - 16, 'a')
                     .CopyIntoTraceBuffer());
  ASSERT_EQ(32u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(3))
                     .AddPacket(32 - 16, 'c')
                     .CopyIntoTraceBuffer());
  ASSERT_EQ(32u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(4))
                     .AddPacket(32 - 16, 'd')
                     .CopyIntoTraceBuffer());
  ASSERT_EQ(32u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(6))
                     .AddPacket(32 - 16, 'f')
                     .CopyIntoTraceBuffer());

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32 - 16, 'a')));

  uint32_t previous_packet_dropped = 0;
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32 - 16, 'c')));
  EXPECT_TRUE(previous_packet_dropped);

  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32 - 16, 'd')));
  EXPECT_FALSE(previous_packet_dropped);

  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32 - 16, 'f')));
  EXPECT_TRUE(previous_packet_dropped);
}

TEST_F(TraceBufferV2Test, ChunkGaps_AcrossReadCycles) {
  ResetBuffer(4096);

  // Write and consume a chunk.
  ASSERT_EQ(32u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
                     .AddPacket(32 - 16, 'a')
                     .CopyIntoTraceBuffer());
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32 - 16, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Now write an consume another chunk keeping the sequence in order, and
  // ensure no data loss is reported.
  ASSERT_EQ(32u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
                     .AddPacket(32 - 16, 'b')
                     .CopyIntoTraceBuffer());
  uint32_t previous_packet_dropped = 0;
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32 - 16, 'b')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
  EXPECT_FALSE(previous_packet_dropped);

  // Now write an consume another chunk, but create a gap in the chunk id.
  ASSERT_EQ(32u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(4))
                     .AddPacket(32 - 16, 'd')
                     .CopyIntoTraceBuffer());
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32 - 16, 'd')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
  EXPECT_TRUE(previous_packet_dropped);

  // Now write an consume another chunk, but create a gap in the chunk id.
  ASSERT_EQ(32u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(5))
                     .AddPacket(32 - 16, 'e')
                     .CopyIntoTraceBuffer());
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32 - 16, 'e')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
  EXPECT_FALSE(previous_packet_dropped);
}

// Regression test for a now-fixed long-standing issue about signalling a
// false positive data loss when using periodic reads (e.g. write_into_file).
// See b/268257546, https://github.com/google/perfetto/issues/114.
TEST_F(TraceBufferV2Test, ChunkGaps_EvenIfSequenceDisappears) {
  ResetBuffer(4096);

  // Write and consume a chunk.
  ASSERT_EQ(32u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
                     .AddPacket(32 - 16, 'a')
                     .CopyIntoTraceBuffer());
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32 - 16, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Now write some large chunks from another sequence that will completely
  // obliterate the buffer.
  ASSERT_EQ(4096u, CreateChunk(ProducerID(42), WriterID(1), ChunkID(1))
                       .AddPacket(4096 - 16, '_')
                       .CopyIntoTraceBuffer());
  ASSERT_EQ(4096u, CreateChunk(ProducerID(42), WriterID(1), ChunkID(2))
                       .AddPacket(4096 - 16, '_')
                       .CopyIntoTraceBuffer());

  // This one is contiguous and shoudl't report any data loss.
  ASSERT_EQ(32u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
                     .AddPacket(32 - 16, 'b')
                     .CopyIntoTraceBuffer());
  uint32_t previous_packet_dropped = 0;
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32 - 16, 'b')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
  EXPECT_FALSE(previous_packet_dropped);

  // Clobber the buffer again.
  ASSERT_EQ(4096u, CreateChunk(ProducerID(42), WriterID(1), ChunkID(3))
                       .AddPacket(4096 - 16, '_')
                       .CopyIntoTraceBuffer());
  ASSERT_EQ(4096u, CreateChunk(ProducerID(42), WriterID(1), ChunkID(4))
                       .AddPacket(4096 - 16, '_')
                       .CopyIntoTraceBuffer());

  // This one has a discontinutiy (2 -> 4) and should report a data loss.
  ASSERT_EQ(32u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(4))
                     .AddPacket(32 - 16, 'd')
                     .CopyIntoTraceBuffer());
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32 - 16, 'd')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
  EXPECT_TRUE(previous_packet_dropped);
}

TEST_F(TraceBufferV2Test, WrapAroundWithIncompleteChunk) {
  ResetBuffer(4096);

  // Commit C1, C2, C3 chunks of 1024 bytes each (1008 bytes payload + 16 bytes
  // header)
  ASSERT_EQ(1024u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
                       .AddPacket(1008, '1')
                       .CopyIntoTraceBuffer());

  // Mark C2 as incomplete - this chunk should be overwritten and not preserved
  ASSERT_EQ(1024u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
                       .AddPacket(1008, '2')
                       .CopyIntoTraceBuffer(/*chunk_complete=*/false));

  ASSERT_EQ(1024u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(3))
                       .AddPacket(1008, '3')
                       .CopyIntoTraceBuffer());

  // Buffer now contains: [C1: 1024][C2: 1024 incomplete][C3: 1024][1024 free]

  // Write C4, C5, C6 to cause wrap around - these will overwrite C1, C2, and
  // start to overwrite C3 But since C2 is incomplete, C3 should be preserved
  ASSERT_EQ(1024u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(4))
                       .AddPacket(1008, '4')
                       .CopyIntoTraceBuffer());

  ASSERT_EQ(1024u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(5))
                       .AddPacket(1008, '5')
                       .CopyIntoTraceBuffer());

  ASSERT_EQ(1024u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(6))
                       .AddPacket(1008, '6')
                       .CopyIntoTraceBuffer());

  // Buffer should now contain: [C4: 1024][C5: 1024][C6: 1024][C3: 1024]
  // We should be able to read C3, C4, C5, C6 in that order

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1008, '3')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1008, '4')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1008, '5')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1008, '6')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Test ChunkID wraparound with complex fragmentation
TEST_F(TraceBufferV2Test, Fragments_ChunkIdMaxWraparoundFragmentation) {
  ResetBuffer(4096);
  std::vector<FakePacketFragment> expected;

  // Create a fragmented packet spanning ChunkID wraparound from UINT32_MAX to 2
  ChunkID start_id = static_cast<ChunkID>(-2);
  for (uint32_t i = 0; i < 5; ++i) {
    ChunkID chunk_id = start_id + i;
    uint8_t flags = 0;
    char data = static_cast<char>('a' + i);

    if (i == 0)
      flags = kContOnNextChunk;
    else if (i == 4)
      flags = kContFromPrevChunk;
    else
      flags = kContFromPrevChunk | kContOnNextChunk;

    CreateChunk(ProducerID(1), WriterID(1), chunk_id)
        .AddPacket(10, data, flags)
        .CopyIntoTraceBuffer();
    expected.emplace_back(10, data);
  }

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ContainerEq(expected));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Test buffer boundary alignment with fragmentation
TEST_F(TraceBufferV2Test, Alignment_ExactBufferBoundaryFragmentation) {
  ResetBuffer(4096);

  // Create a packet that fragments exactly at buffer boundaries
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(2032 - 16, 'a', kContOnNextChunk)
      .CopyIntoTraceBuffer();

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(2048 - 16, 'b', kContFromPrevChunk)
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(2032 - 16, 'a'),
                                        FakePacketFragment(2048 - 16, 'b')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// In discard mode, once the buffer fills exactly (chunks land at the end),
// subsequent writes must be dropped rather than overwriting earlier data.
TEST_F(TraceBufferV2Test, DiscardPolicy_FillsExactlyThenDiscards) {
  ResetBuffer(4096, TraceBufferV2::kDiscard);

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(2030, 'a')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(2030, 'b')
      .CopyIntoTraceBuffer();

  // Buffer is now full. This write must be discarded.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(2030, 'c')
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(2030, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(2030, 'b')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Verify write_wrap_count increments every time a write needs to wrap, and
// that filling the buffer exactly defers the increment until the next write.
TEST_F(TraceBufferV2Test, WriteWrapCount) {
  ResetBuffer(4096);
  EXPECT_EQ(0u, trace_buffer()->stats().write_wrap_count());

  // Fill the buffer exactly. Wrap is not processed yet.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(2030, 'a')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(2030, 'b')
      .CopyIntoTraceBuffer();
  EXPECT_EQ(0u, trace_buffer()->stats().write_wrap_count());

  // Next write: buffer has no tail space, wrap is processed.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(3054, 'c')
      .CopyIntoTraceBuffer();
  EXPECT_EQ(1u, trace_buffer()->stats().write_wrap_count());

  // Next write: tail space insufficient for the chunk, wrap again.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(3))
      .AddPacket(2030, 'd')
      .CopyIntoTraceBuffer();
  EXPECT_EQ(2u, trace_buffer()->stats().write_wrap_count());
}

// Test out-of-order patch application with fragmentation
TEST_F(TraceBufferV2Test, Patching_OutOfOrderPatchesWithFragmentation) {
  ResetBuffer(4096);

  // Create fragmented packet needing patches on multiple chunks
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(100, 'a', kContOnNextChunk | kChunkNeedsPatching)
      .ClearBytes(50, 4)
      .CopyIntoTraceBuffer();

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(100, 'c', kContFromPrevChunk)
      .CopyIntoTraceBuffer();

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(100, 'b',
                 kContFromPrevChunk | kContOnNextChunk | kChunkNeedsPatching)
      .ClearBytes(50, 4)
      .CopyIntoTraceBuffer();

  // Apply patches out of order
  ASSERT_TRUE(TryPatchChunkContents(ProducerID(1), WriterID(1), ChunkID(1),
                                    {{50, {{'B', 'B', 'B', 'B'}}}}));

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), IsEmpty());  // Still blocked by chunk 0

  ASSERT_TRUE(TryPatchChunkContents(ProducerID(1), WriterID(1), ChunkID(0),
                                    {{50, {{'A', 'A', 'A', 'A'}}}}));

  trace_buffer()->BeginRead();
  // The patches should have been applied, changing the actual payload content
  auto packet_frags = ReadPacket();
  ASSERT_EQ(packet_frags.size(), 3u);
  // Verify patches were actually applied by checking the modified payload
  // content The patches AAAA and BBBB should be visible in the payload
  EXPECT_NE(packet_frags[0].payload().find("AAAA"), std::string::npos);
  EXPECT_NE(packet_frags[1].payload().find("BBBB"), std::string::npos);
}

// Test recommit from incomplete to complete with fragmentation
TEST_F(TraceBufferV2Test, Recommit_IncompleteToCompleteWithFragments) {
  ResetBuffer(4096);

  // Create incomplete chunk
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(50, 'a')
      .AddPacket(50, 'b')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(50, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());  // Blocked by incomplete chunk

  // Recommit as complete with 'c' fragment that continues to next chunk
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(50, 'a')
      .AddPacket(50, 'b')
      .AddPacket(30, 'c')
      .SetFlags(kContOnNextChunk)
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/true);

  // Add continuation chunk with fragmented packet spanning across chunks
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(40, 'd')
      .SetFlags(kContFromPrevChunk | kContOnNextChunk)
      .CopyIntoTraceBuffer();

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(20, 'e')
      .SetFlags(kContFromPrevChunk)
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(50, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'c'),
                                        FakePacketFragment(40, 'd'),
                                        FakePacketFragment(20, 'e')));
}

// Test DISCARD mode with fragmented packet at buffer limit
TEST_F(TraceBufferV2Test, DiscardMode_FragmentedPacketAtBoundary) {
  ResetBuffer(4096, TraceBuffer::kDiscard);

  // Fill most of buffer - leave just enough space for part of a fragmented
  // packet
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(2000, 'a')
      .CopyIntoTraceBuffer();

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(1500, 'b')
      .CopyIntoTraceBuffer();

  // Add chunk with multiple fragments, last one continuing to next chunk
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(200, 'c')
      .AddPacket(150, 'd')
      .AddPacket(100, 'e')  // This fragment continues to next chunk
      .SetFlags(kContOnNextChunk)
      .CopyIntoTraceBuffer();

  // This continuation should be discarded as it would overflow the buffer
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(3))
      .AddPacket(500, 'f')
      .SetFlags(kContFromPrevChunk)
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(2000, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1500, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(200, 'c')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(150, 'd')));
  // The fragmented packet 'e'+'f' should be incomplete due to discard
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Test maximum fragment count in a single packet
TEST_F(TraceBufferV2Test, Fragments_LargeFragment) {
  ResetBuffer(8192);
  std::vector<FakePacketFragment> expected;

  // Create a packet fragmented across 10 chunks
  for (uint32_t i = 0; i < 10; ++i) {
    uint8_t flags = 0;
    char data = static_cast<char>('a' + i);

    if (i == 0)
      flags = kContOnNextChunk;
    else if (i == 9)
      flags = kContFromPrevChunk;
    else
      flags = kContFromPrevChunk | kContOnNextChunk;

    CreateChunk(ProducerID(1), WriterID(1), ChunkID(i))
        .AddPacket(50, data, flags)
        .CopyIntoTraceBuffer();
    expected.emplace_back(50, data);
  }

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ContainerEq(expected));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Test empty chunks in long fragmentation chain
TEST_F(TraceBufferV2Test, Fragments_EmptyChunksInLongChain) {
  ResetBuffer(4096);
  std::vector<FakePacketFragment> expected;

  // Create fragmented packet with empty chunks in between
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a', kContOnNextChunk)
      .CopyIntoTraceBuffer();
  expected.emplace_back(20, 'a');

  // Empty chunk in the middle
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1)).CopyIntoTraceBuffer();

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(20, 'b', kContFromPrevChunk | kContOnNextChunk)
      .CopyIntoTraceBuffer();
  expected.emplace_back(20, 'b');

  // Another empty chunk
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(3)).CopyIntoTraceBuffer();

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(4))
      .AddPacket(20, 'c', kContFromPrevChunk)
      .CopyIntoTraceBuffer();
  expected.emplace_back(20, 'c');

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ContainerEq(expected));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Test sequence gap detection across ChunkID wraparound
TEST_F(TraceBufferV2Test, SequenceGaps_DetectionWithChunkIdWrap) {
  ResetBuffer(4096);

  // Normal sequence
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(kMaxChunkID - 1))
      .AddPacket(32, 'a')
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'a')));

  // Continuation across wraparound - no gap
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(kMaxChunkID))
      .AddPacket(32, 'b')
      .CopyIntoTraceBuffer();

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(32, 'c')
      .CopyIntoTraceBuffer();

  uint32_t previous_packet_dropped = 0;
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32, 'b')));
  EXPECT_FALSE(previous_packet_dropped);

  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32, 'c')));
  EXPECT_FALSE(previous_packet_dropped);

  // Now create a gap across wraparound
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(3))  // Gap: missing 1,2
      .AddPacket(32, 'd')
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(32, 'd')));
  EXPECT_TRUE(previous_packet_dropped);  // Gap should be detected
}

// We try to write a 36 byte chunk with a 32 byte chunk, which leaves just a
// 4 byte gap. That gap is not enough for a TBChunk header, without deleting
// also c1.
// This test today passes because we force the TBChunk alignment at 16 bytes
// rather than 4 (see TODO in TBChunk::OuterSize()). If we put this back to 4
// this test will break, until we figure out how to deal with this corner case.
// Before: [c0: 36     ][c1: 4060                                   ]
// After:  [c2: 32   ]
// Note that the same could happen at the end of the buffer: imagine 36 byte
// chunk that starts precisely @ 4096 - 36, and then get overwritten by one of
// 32 bytes.
TEST_F(TraceBufferV2Test, Overwrite_SizeDiffLessThanChunkHeader) {
  ResetBuffer(4096);

  size_t c0_size = 36;
  ASSERT_EQ(c0_size, CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
                         .AddPacket(c0_size - 16, 'a')
                         .CopyIntoTraceBuffer());
  size_t pad_size = 4096 - internal::TBChunk::OuterSize(c0_size - 16);
  ASSERT_EQ(pad_size, CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
                          .AddPacket(pad_size - 16, 'b')
                          .CopyIntoTraceBuffer());
  ASSERT_EQ(0u, size_to_end());

  // The third commit uses a fresh chunk_id so the wrap path overwrites c0
  // ('a') with c2 ('c'). This exercises the case where the leftover space
  // after the new chunk is exactly sizeof(TBChunk) (= 16B) — a header-only
  // padding chunk.
  ASSERT_EQ(32u, CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
                     .AddPacket(32 - 16, 'c')
                     .CopyIntoTraceBuffer());

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(),
              ElementsAre(FakePacketFragment(pad_size - 16, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32 - 16, 'c')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// -------------------------------------------
// Re-scrape after ring-buffer eviction tests
// -------------------------------------------

// V2 tracks last_chunk_consumed metadata per writer sequence to handle
// re-scraping after eviction. Complete chunks that have been consumed are
// rejected on re-introduction. Incomplete (scraped) chunks that were evicted
// can be re-admitted if the new commit carries strictly more payload, allowing
// recovery of fragments dropped during scraping.

// Scrape → read → evict → second scrape with more data. The new scrape has
// strictly more payload and must be re-admitted, recovering the new fragments
// without duplicating already-consumed data.
TEST_F(TraceBufferV2Test, RescrapeAfterEviction_FullyRead) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();

  // Scrape chunk 0 (incomplete): [Whole 'a'] [kFragBegin 'b'].
  // Scraping drops 'b'. Only 'a' is visible.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(10, 'b', kContOnNextChunk)
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Fill to force wraparound.
  for (ChunkID c = 1; c <= 4; c++) {
    CreateChunk(ProducerID(2), WriterID(1), ChunkID(c))
        .AddPacket(1024 - 16, static_cast<char>('x'))
        .CopyIntoTraceBuffer();
  }

  // Second scrape: producer wrote more data. Now chunk 0 has [a, b, c].
  // Scraping drops 'c', stores [a, b]. More payload than first scrape.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .AddPacket(10, 'c', kContOnNextChunk)
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);

  // Drain and verify: 'b' recovered, 'a' not duplicated. The recovered 'b'
  // must not be flagged with previous_packet_dropped — the re-admit landed
  // on the same chunk_id as last_consumed, and the gap check in
  // ChunkSeqReader must treat that as gapless rather than firing spuriously.
  trace_buffer()->BeginRead();
  std::vector<std::vector<FakePacketFragment>> packets;
  uint32_t b_dropped = 0;
  for (;;) {
    uint32_t dropped = 0;
    auto p = ReadPacket(/*sequence_properties=*/nullptr, &dropped);
    if (p.empty())
      break;
    if (p.size() == 1 && p[0] == FakePacketFragment(30, 'b'))
      b_dropped = dropped;
    packets.push_back(std::move(p));
  }

  bool found_a = false, found_b = false, found_c = false;
  for (const auto& pkt : packets) {
    if (pkt.size() == 1 && pkt[0] == FakePacketFragment(20, 'a'))
      found_a = true;
    if (pkt.size() == 1 && pkt[0] == FakePacketFragment(30, 'b'))
      found_b = true;
    if (pkt.size() == 1 && pkt[0] == FakePacketFragment(10, 'c'))
      found_c = true;
  }
  EXPECT_TRUE(found_b) << "Packet 'b' not found after rescrape re-admission";
  EXPECT_FALSE(b_dropped) << "Re-admitted 'b' falsely flagged as dropped — "
                             "ChunkSeqReader gap check fired on re-admit.";
  EXPECT_FALSE(found_a) << "Packet 'a' duplicated after rescrape re-admission";
  EXPECT_FALSE(found_c)
      << "Packet 'c' should still be dropped (chunk incomplete)";
}

// Scrape → read → evict → producer completes chunk. The complete commit has
// strictly more payload and must be re-admitted, recovering the previously-
// dropped fragment and allowing cross-chunk reassembly.
TEST_F(TraceBufferV2Test, RescrapeAfterEviction_CompleteCommit) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();

  // Scrape chunk 0 (incomplete): [Whole 'a'] [Whole 'b'] [kFragBegin 'c'].
  // Scraping drops 'c', clears kContOnNextChunk, sets kChunkIncomplete.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .AddPacket(10, 'c', kContOnNextChunk)
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'b')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Fill to force wraparound.
  for (ChunkID c = 1; c <= 4; c++) {
    CreateChunk(ProducerID(2), WriterID(1), ChunkID(c))
        .AddPacket(1024 - 16, static_cast<char>('x'))
        .CopyIntoTraceBuffer();
  }

  // Producer commits chunk 0 as complete with full payload [a, b, c].
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .AddPacket(10, 'c', kContOnNextChunk)
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/true);

  // Chunk 1: continuation of 'c' plus a whole packet 'e'.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(10, 'd', kContFromPrevChunk)
      .AddPacket(20, 'e')
      .CopyIntoTraceBuffer();

  // Drain and verify: [c,d] and 'e' recovered, 'a' and 'b' not duplicated.
  trace_buffer()->BeginRead();
  std::vector<std::vector<FakePacketFragment>> packets;
  for (;;) {
    auto p = ReadPacket();
    if (p.empty())
      break;
    packets.push_back(std::move(p));
  }

  bool found_cd = false, found_e = false, found_a = false, found_b = false;
  for (const auto& pkt : packets) {
    if (pkt.size() == 2 && pkt[0] == FakePacketFragment(10, 'c') &&
        pkt[1] == FakePacketFragment(10, 'd'))
      found_cd = true;
    if (pkt.size() == 1 && pkt[0] == FakePacketFragment(20, 'e'))
      found_e = true;
    if (pkt.size() == 1 && pkt[0] == FakePacketFragment(20, 'a'))
      found_a = true;
    if (pkt.size() == 1 && pkt[0] == FakePacketFragment(30, 'b'))
      found_b = true;
  }
  EXPECT_TRUE(found_cd) << "Reassembled packet [c,d] not found";
  EXPECT_TRUE(found_e) << "Packet 'e' not found";
  EXPECT_FALSE(found_a) << "Packet 'a' duplicated after complete re-admission";
  EXPECT_FALSE(found_b) << "Packet 'b' duplicated after complete re-admission";
}

// After a chunk is partially read and the buffer wraps, re-introducing the
// same chunk should not produce duplicate packets for already-read fragments.
TEST_F(TraceBufferV2Test, RescrapeAfterEviction_PartiallyRead) {
  ResetBuffer(4096);

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .AddPacket(40, 'c')
      .PadTo(512)
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(40, 'c')));

  // Force wraparound.
  for (ChunkID c = 1; c <= 4; c++) {
    CreateChunk(ProducerID(2), WriterID(1), ChunkID(c))
        .AddPacket(1024 - 16, static_cast<char>('x'))
        .CopyIntoTraceBuffer();
  }

  // Re-introduce chunk {1,1,0} with extra data.
  SuppressClientDchecksForTesting();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .AddPacket(40, 'c')
      .AddPacket(50, 'd')
      .PadTo(512)
      .CopyIntoTraceBuffer();

  // Drain and collect.
  trace_buffer()->BeginRead();
  std::vector<std::vector<FakePacketFragment>> packets;
  for (;;) {
    auto p = ReadPacket();
    if (p.empty())
      break;
    packets.push_back(std::move(p));
  }

  // 'a' must not be re-read. V2 rejects the entire chunk since its ID has
  // already been consumed.
  bool found_a = false;
  for (const auto& pkt : packets) {
    if (pkt.size() == 1 && pkt[0] == FakePacketFragment(20, 'a'))
      found_a = true;
  }
  EXPECT_FALSE(found_a) << "Packet 'a' was re-read after eviction+rescrape";
}

// Regression test for the scrape-recommit-read interaction. When a chunk is
// scraped (chunk_complete=false), it gets kChunkIncomplete. If the same chunk
// is scraped again with the same payload, the recommit path must NOT clear
// kChunkIncomplete. Otherwise the reader would consume it prematurely, and when
// the real IPC commit arrives it's discarded as "late", orphaning the kFragEnd
// in the next chunk.
TEST_F(TraceBufferV2Test, ScrapeRecommitPreservesIncomplete) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();

  // Scrape chunk 0: [Whole 'a'] [Whole 'b'] [kFragBegin 'c' kContOnNextChunk].
  // Scraping drops the last fragment ('c'), clears kContOnNextChunk, sets
  // kChunkIncomplete. Only fragments 'a' and 'b' are visible.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .AddPacket(10, 'c', kContOnNextChunk)
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);

  // Read cycle 1: gets 'a' and 'b'. The chunk's payload is fully consumed but
  // it is NOT erased because kChunkIncomplete prevents it.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'b')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Second scrape of the same chunk (same payload). This triggers the recommit
  // path. The fix ensures kChunkIncomplete is NOT cleared here.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .AddPacket(10, 'c', kContOnNextChunk)
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);

  // Read cycle 2: chunk still has kChunkIncomplete, so nothing new to read.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // The chunk must NOT have been consumed (no chunks_discarded bump yet).
  EXPECT_EQ(0u, trace_buffer()->stats().chunks_discarded());

  // IPC recommit: producer finished writing, commits as complete. This clears
  // kChunkIncomplete and restores the full payload including the previously
  // dropped fragment 'c'.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .AddPacket(10, 'c', kContOnNextChunk)
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/true);

  // Chunk 1: continuation of 'c' plus a whole packet 'e'.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(10, 'd', kContFromPrevChunk)
      .AddPacket(20, 'e')
      .CopyIntoTraceBuffer();

  // Read cycle 3: 'a' and 'b' were already consumed. We should get the
  // reassembled fragmented packet ['c','d'] and then 'e'. No data loss.
  trace_buffer()->BeginRead();
  uint32_t previous_packet_dropped = 0;

  ASSERT_THAT(
      ReadPacket(nullptr, &previous_packet_dropped),
      ElementsAre(FakePacketFragment(10, 'c'), FakePacketFragment(10, 'd')));
  EXPECT_FALSE(previous_packet_dropped);

  ASSERT_THAT(ReadPacket(nullptr, &previous_packet_dropped),
              ElementsAre(FakePacketFragment(20, 'e')));
  EXPECT_FALSE(previous_packet_dropped);

  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Whole-packet path: the consumer reads the only packet of a chunk, returns,
// and pauses (mimicking the kApproxBytesPerTask=32KB break taken by
// ReadBuffersIntoConsumer in tracing_service_impl.cc). The chunk's
// payload_avail is now 0 but it has not been erased to padding yet. A
// concurrent producer wrap then incorrectly counts it in bytes_overwritten.
TEST_F(TraceBufferV2Test, BytesOverwritten_ConsumedWholePacketCountedAsLost) {
  ResetBuffer(4096);

  // chunkX: a single whole packet on sequence {1,1}.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(512 - 16, 'a')
      .CopyIntoTraceBuffer();

  // Read the packet but do NOT call ReadNextTracePacket again. After the call
  // ChunkSeqReader::ConsumeFragment has set payload_avail=0 on chunkX, but
  // EraseCurrentChunk has not run, so chunkX is still a non-padding chunk
  // sitting in seq.chunks.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(512 - 16, 'a')));

  // Sanity: the chunk has been credited as bytes_read; nothing overwritten
  // yet.
  EXPECT_EQ(512u, trace_buffer()->stats().bytes_read());
  EXPECT_EQ(0u, trace_buffer()->stats().bytes_overwritten());
  EXPECT_EQ(0u, trace_buffer()->stats().chunks_overwritten());

  // Fill the buffer with chunks the consumer never reads, then write a chunk
  // that wraps and clobbers chunkX along with the new fillers.
  // wr_ goes 512 -> 1536 -> 2560 -> wraps to 0 to fit the 2048B chunk.
  CreateChunk(ProducerID(1), WriterID(2), ChunkID(0))
      .AddPacket(1024 - 16, 'b')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(2), ChunkID(1))
      .AddPacket(1024 - 16, 'c')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(3), ChunkID(0))
      .AddPacket(2048 - 16, 'd')
      .CopyIntoTraceBuffer();
  EXPECT_EQ(1u, trace_buffer()->stats().write_wrap_count());

  // chunkX (offset 0, 512B) had no unread data when overwritten, so it must
  // not contribute to bytes_overwritten or chunks_overwritten. Only chunkY
  // and chunkZ (1024B each, never read) legitimately carry data loss.
  EXPECT_EQ(2u, trace_buffer()->stats().chunks_overwritten());
  EXPECT_EQ(2048u, trace_buffer()->stats().bytes_overwritten());
}

// Reassembly path: a fragmented packet split across N chunks. After
// ReassembleFragmentedPacket succeeds, ConsumeFragment runs on every chunk
// (payload_avail -> 0 on each), but ChunkSeqReader's seq_iter_ is still on
// the kFragBegin chunk. A producer wrap before the consumer next iterates
// counts ALL N chunks as overwritten, even though no data was lost.
TEST_F(TraceBufferV2Test,
       BytesOverwritten_ConsumedFragmentedPacketCountedAsLost) {
  ResetBuffer(4096);

  // A fragmented packet split across 3 chunks of 512B each.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(512 - 16, 'a', kContOnNextChunk)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(512 - 16, 'b', kContFromPrevChunk | kContOnNextChunk)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(512 - 16, 'c', kContFromPrevChunk)
      .CopyIntoTraceBuffer();

  // Reassemble + read the packet. All 3 chunks have payload_avail=0 after
  // this, but none have been erased into padding chunks.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(512 - 16, 'a'),
                                        FakePacketFragment(512 - 16, 'b'),
                                        FakePacketFragment(512 - 16, 'c')));

  EXPECT_EQ(3u * 512u, trace_buffer()->stats().bytes_read());
  EXPECT_EQ(0u, trace_buffer()->stats().bytes_overwritten());
  EXPECT_EQ(0u, trace_buffer()->stats().chunks_overwritten());

  // Add one big chunk to take used_size_ near the end, then a chunk that
  // forces a wrap and lands on chunks A, B, C.
  CreateChunk(ProducerID(1), WriterID(2), ChunkID(0))
      .AddPacket(2048 - 16, 'd')
      .CopyIntoTraceBuffer();  // wr_=3584
  CreateChunk(ProducerID(1), WriterID(3), ChunkID(0))
      .AddPacket(1536 - 16, 'e')
      .CopyIntoTraceBuffer();
  EXPECT_EQ(1u, trace_buffer()->stats().write_wrap_count());

  // None of A, B, C had unread data when they were overwritten (the consumer
  // already read the reassembled packet). Hence no chunks should be reported
  // as overwritten and bytes_overwritten should be 0.
  EXPECT_EQ(0u, trace_buffer()->stats().chunks_overwritten());
  EXPECT_EQ(0u, trace_buffer()->stats().bytes_overwritten());
}

// Same bug as ConsumedWholePacketCountedAsLost, but the cleanup gap stretches
// across a BeginRead() boundary — mimicking the consumer flow where
// ReadBuffersIntoConsumer (tracing_service_impl.cc:2507) yields after
// ~kApproxBytesPerTask=32KB of packet bytes and the next IPC task starts a
// fresh BeginRead. BeginRead does chunk_seq_reader_.reset(), so the
// "consumed-but-not-padded" chunk survives across reads until the new
// buffer-order walk happens to step on it again. If a producer wraps in
// between, bytes_overwritten still counts the chunk.
TEST_F(TraceBufferV2Test,
       BytesOverwritten_ConsumedChunkSurvivesBeginReadBoundary) {
  ResetBuffer(4096);

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(512 - 16, 'a')
      .CopyIntoTraceBuffer();

  // First read cycle: reads the packet, then the consumer stops.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(512 - 16, 'a')));

  // Second BeginRead before any cleanup happens. This resets
  // chunk_seq_reader_ — the previously consumed chunkX is left in the
  // buffer with payload_avail=0 and is_padding()==false, but no read
  // iterator is keeping track of it.
  trace_buffer()->BeginRead();

  // Now a producer wrap arrives before the consumer's new walk reaches
  // chunkX. Same arithmetic as the simple test: 512 + 1024 + 1024 = 2560,
  // then a 2048B wrap clobbers the head.
  CreateChunk(ProducerID(1), WriterID(2), ChunkID(0))
      .AddPacket(1024 - 16, 'b')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(2), ChunkID(1))
      .AddPacket(1024 - 16, 'c')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(3), ChunkID(0))
      .AddPacket(2048 - 16, 'd')
      .CopyIntoTraceBuffer();
  EXPECT_EQ(1u, trace_buffer()->stats().write_wrap_count());

  // chunkX was already drained before the BeginRead boundary. Only chunkY
  // and chunkZ legitimately had unread data.
  EXPECT_EQ(2u, trace_buffer()->stats().chunks_overwritten());
  EXPECT_EQ(2048u, trace_buffer()->stats().bytes_overwritten());
}

// A kFragBegin chunk pending a patch (kChunkNeedsPatching) whose patch never
// arrives gets evicted by a subsequent wrap. ReassembleFragmentedPacket
// returns kNotEnoughData on this chain and — unlike the kDataLoss branch —
// does NOT call ConsumeFragment on the frags it walked. As a result the
// kFragBegin chunk's data loss is not credited in bytes_overwritten /
// chunks_overwritten. The continuation chunkB is still credited because the
// outer DeleteNextChunksFor loop reaches it and the kFragEnd switch case in
// ReadNextPacketInSeqOrder calls ConsumeFragment directly.
TEST_F(TraceBufferV2Test,
       BytesOverwritten_PendingPatchChunkOverwrittenIsCounted) {
  ResetBuffer(4096);

  // chunkA: kFragBegin + kChunkNeedsPatching. Continuation chunkB exists, but
  // the patch never arrives, so the consumer can't reassemble the packet.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(1024 - 16, 'a', kContOnNextChunk | kChunkNeedsPatching)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(1024 - 16, 'b', kContFromPrevChunk)
      .CopyIntoTraceBuffer();

  // The reader can't deliver this fragmented packet because A needs a patch.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Wrap so chunkA and chunkB get evicted before the patch arrives.
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(0))
      .AddPacket(2048 - 16, 'c')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(3), WriterID(1), ChunkID(0))
      .AddPacket(2048 - 16, 'd')
      .CopyIntoTraceBuffer();
  EXPECT_EQ(1u, trace_buffer()->stats().write_wrap_count());

  // Both chunkA (kFragBegin pending patch) and chunkB (kFragEnd nobody read)
  // carried unread data when overwritten. Both should be counted.
  EXPECT_EQ(2u, trace_buffer()->stats().chunks_overwritten());
  EXPECT_EQ(2048u, trace_buffer()->stats().bytes_overwritten());
}

// chunks_overwritten / bytes_overwritten must not be incremented for a chunk
// that the reader already drained but hadn't yet "stepped past". The
// kFragWholePacket branch in ReadNextPacketInSeqOrder() decrements
// payload_avail to 0 and returns the packet to the consumer without erasing
// the chunk; the chunk only becomes a padding chunk on the next read call,
// when NextFragmentInChunk() returns false and EraseCurrentChunk() runs.
// If a write forces a wrap in that gap, DeleteNextChunksFor() encounters a
// non-padding chunk and (incorrectly) bumps the overwrite counters, even
// though there is nothing left to lose. Mirrors NoDataLossIfReaderCatchesUp
// above, which exercises the same pattern but doesn't assert on the stats.
TEST_F(TraceBufferV2Test, NoOverwriteCountIfReaderCatchesUp) {
  ResetBuffer(4096);

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(2000, 'a')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(1000, 'b')
      .CopyIntoTraceBuffer();

  // Read 'a' with a single ReadPacket(). Crucially, do not call ReadPacket()
  // again — that follow-up call is what would turn ChunkID(0) into a padding
  // chunk via EraseCurrentChunk().
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(2000, 'a')));

  // ChunkID(2) doesn't fit in the tail, so wr_ wraps to 0 and
  // DeleteNextChunksFor() walks ChunkID(0). ChunkID(0) has no unread bytes,
  // so this is not an overwrite.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(2000, 'c')
      .CopyIntoTraceBuffer();

  EXPECT_EQ(0u, trace_buffer()->stats().chunks_overwritten());
  EXPECT_EQ(0u, trace_buffer()->stats().bytes_overwritten());

  // Sanity check: the surviving packets are still readable and the consumer
  // is not signalled any data loss — confirming that the increment above (if
  // it fires) is bogus rather than a real overwrite reported elsewhere.
  trace_buffer()->BeginRead();
  uint32_t dropped = 0;
  ASSERT_THAT(ReadPacket(nullptr, &dropped),
              ElementsAre(FakePacketFragment(1000, 'b')));
  EXPECT_FALSE(dropped);
  ASSERT_THAT(ReadPacket(nullptr, &dropped),
              ElementsAre(FakePacketFragment(2000, 'c')));
  EXPECT_FALSE(dropped);
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Scrape → read → recommit when the buffer is full. The producer's complete
// commit arrives when wr_ has reached size_, so cached_size_to_end is 0. The
// scraped copy is fully consumed, so the commit is relocated to the write
// cursor, which wraps to offset 0. Either way the consumer must see only the
// new packets ('b' and 'c'), not the previously-drained 'a' a second time. See
// ScrapedChunkRecommit_InPlaceOnFullDiscardBuffer for the kDiscard counterpart.
TEST_F(TraceBufferV2Test, Override_ReCommitIncompleteOnFullBuffer) {
  ResetBuffer(4096);

  // Scrape chunk 0: [Whole 'a'] [kFragBegin 'b'] padded to 1024 bytes. The
  // last fragment is dropped; only 'a' is visible. The full 1024-byte slot
  // is reserved so the producer can later grow into it.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(10, 'b', kContOnNextChunk)
      .PadTo(1024)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);

  // Read 'a'. payload_avail → 0 but kChunkIncomplete + kReadMode keeps the
  // chunk in seq.chunks (no EraseCurrentChunk).
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Fill the rest of the buffer with chunks on a different sequence. wr_
  // ends at 4096 (== size_).
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(1))
      .AddPacket(1024 - 16, 'x')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(2))
      .AddPacket(1024 - 16, 'y')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(3))
      .AddPacket(1024 - 16, 'z')
      .CopyIntoTraceBuffer();

  // Producer commits chunk 0 with the final payload from the same SMB slot.
  // Bytes 0..21 are still 'a' (an SMB invariant: producers never rewrite
  // already-written bytes). The commit must not re-emit 'a'.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(10, 'b')
      .AddPacket(100, 'c')
      .PadTo(1024)
      .CopyIntoTraceBuffer(/*chunk_complete=*/true);

  // Expected: 'a' is not delivered again; 'b' and 'c' are the newly-recovered
  // packets. They follow 'x', 'y', 'z' in buffer order because the relocated
  // chunk now sits at the write cursor. No data loss is signalled.
  trace_buffer()->BeginRead();
  uint32_t dropped = 0;
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1024 - 16, 'x')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1024 - 16, 'y')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1024 - 16, 'z')));
  ASSERT_THAT(ReadPacket(nullptr, &dropped),
              ElementsAre(FakePacketFragment(10, 'b')));
  EXPECT_FALSE(dropped);
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(100, 'c')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// An incomplete chunk that was scraped and then fully drained by the reader
// leaves an "empty shell" sitting in the buffer (payload_avail=0 but
// kChunkIncomplete prevents it from being erased to padding). If the
// producer never commits the chunk and the buffer wraps over it, the chunk
// gets evicted by DeleteNextChunksFor. In that case there is nothing
// unconsumed in the chunk: every fragment that was visible has already been
// delivered to the consumer, so the eviction must NOT be reported as data
// loss for the sequence — neither in the overwrite stats (which would
// double-count fragments already credited as bytes_read) nor in
// previous_packet_dropped on the next packet of that sequence.
TEST_F(TraceBufferV2Test, ScrapeWithLateRecommitAfterRead) {
  ResetBuffer(4096);
  SuppressClientDchecksForTesting();

  // Scrape chunk 0 of seq A. The kFragBegin 'c' gets dropped by the scrape
  // (last fragment of an incomplete chunk, plus kContOnNextChunk is cleared).
  // Visible payload: [a, b]. The chunk is padded to 512B so the buffer can
  // accept further commits in this slot.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .AddPacket(10, 'c')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);

  CreateChunk(ProducerID(2), WriterID(1), ChunkID(1))
      .AddPacket(1024 - 16, 'd')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(2))
      .AddPacket(1024 - 16, 'e')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(3))
      .AddPacket(1024 - 16, 'f')
      .CopyIntoTraceBuffer();

  // Drain the visible packets. After this the chunk has payload_avail=0 but
  // is NOT erased to padding because kChunkIncomplete + kReadMode skips the
  // EraseCurrentChunk step in ReadNextPacketInSeqOrder. The "empty shell" is
  // now sitting in the buffer.
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(20, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(30, 'b')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1024 - 16, 'd')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1024 - 16, 'e')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(1024 - 16, 'f')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
  ASSERT_EQ(0u, trace_buffer()->stats().chunks_overwritten());

  // Now wrap and overwrite. The overwrite should not trigger any data loss
  // because all the chunks were consumed and empty.
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(4))
      .AddPacket(1024 - 16, 'g')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(5))
      .AddPacket(1024 - 16, 'h')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties psp{};
  uint32_t dropped = 0;
  ASSERT_THAT(ReadPacket(&psp, &dropped),
              ElementsAre(FakePacketFragment(1024 - 16, 'g')));
  ASSERT_FALSE(dropped);

  ASSERT_THAT(ReadPacket(&psp, &dropped),
              ElementsAre(FakePacketFragment(1024 - 16, 'h')));
  ASSERT_FALSE(dropped);
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // Now commit the chunk long time after it has been read. We should still
  // remember where we were left and only read the last fragment.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(20, 'a')
      .AddPacket(30, 'b')
      .AddPacket(10, 'c')
      .PadTo(512)
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  dropped = false;
  ASSERT_THAT(ReadPacket(&psp, &dropped),
              ElementsAre(FakePacketFragment(10, 'c')));
  ASSERT_FALSE(dropped);
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// +---------------------------------------------------------------------------+
// | SMB v2 admission and read-time rewriting tests                            |
// +---------------------------------------------------------------------------+

namespace {

using protozero::proto_utils::MakeTagLengthDelimited;
using protozero::proto_utils::MakeTagStartGroup;
using protozero::proto_utils::MakeTagVarInt;
using protozero::proto_utils::WriteVarInt;

// Appends the varint encoding of |value| to |buf|.
void AppendVarInt(uint64_t value, std::vector<uint8_t>* buf) {
  uint8_t tmp[10];
  uint8_t* end = WriteVarInt(value, tmp);
  buf->insert(buf->end(), tmp, end);
}

// Builds a simple proto-group encoded TracePacket with one varint field.
// Field |field_id| = |value|.
std::vector<uint8_t> MakeSimpleGroupPacket(uint32_t field_id, uint64_t value) {
  std::vector<uint8_t> data;
  AppendVarInt(MakeTagVarInt(field_id), &data);
  AppendVarInt(value, &data);
  return data;
}

// Builds expected length-delimited output for the same simple packet.
// Since there's no nesting, the output is identical to the input.
std::vector<uint8_t> MakeSimpleLDPacket(uint32_t field_id, uint64_t value) {
  return MakeSimpleGroupPacket(field_id, value);
}

// Builds a proto-group packet with a nested message.
// Outer field |outer_id| contains inner field |inner_id| = |value|.
std::vector<uint8_t> MakeNestedGroupPacket(uint32_t outer_id,
                                           uint32_t inner_id,
                                           uint64_t value) {
  std::vector<uint8_t> data;
  AppendVarInt(MakeTagStartGroup(outer_id), &data);
  AppendVarInt(MakeTagVarInt(inner_id), &data);
  AppendVarInt(value, &data);
  data.push_back(0x04);
  return data;
}

// Helper to make a Fragment from a vector.
protozero::ConstBytes MakeFragView(const std::vector<uint8_t>& data) {
  return {data.data(), data.size()};
}

// Identity for ordered proto-group admission.
TraceBuffer::PacketSequenceProperties MakeV2SeqProps(ProducerID p,
                                                     WriterID w,
                                                     uid_t uid = 42) {
  return {p, ClientIdentity(uid, 0), w};
}

// Reads a packet from the buffer and returns its bytes as a vector.
std::vector<uint8_t> ReadPacketBytes(TraceBuffer* buf) {
  TracePacket packet;
  TraceBuffer::PacketSequenceProperties seq{};
  uint32_t dropped = 0;
  if (!buf->ReadNextTracePacket(&packet, &seq, &dropped))
    return {};
  std::vector<uint8_t> result;
  for (const Slice& slice : packet.slices()) {
    result.insert(result.end(), static_cast<const uint8_t*>(slice.start),
                  static_cast<const uint8_t*>(slice.start) + slice.size);
  }
  return result;
}

}  // namespace

// 1. Single whole packet via CopyChunkV2Untrusted: verify rewritten LD.
TEST_F(TraceBufferV2Test, V2Admission_SingleWholePacket) {
  ResetBuffer(4096);
  auto packet = MakeSimpleGroupPacket(1, 42);
  auto frag = MakeFragView(packet);
  auto seq = MakeV2SeqProps(1, 1);

  bool result =
      trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false);
  ASSERT_TRUE(result);

  trace_buffer()->BeginRead();
  auto output = ReadPacketBytes(trace_buffer());
  auto expected = MakeSimpleLDPacket(1, 42);
  EXPECT_EQ(output, expected);

  // No more packets.
  EXPECT_TRUE(ReadPacketBytes(trace_buffer()).empty());
}

// 2. Multi-fragment packet reassembly + rewrite.
TEST_F(TraceBufferV2Test, V2Admission_MultiFragmentPacket) {
  ResetBuffer(4096);
  auto packet = MakeNestedGroupPacket(1, 2, 100);
  // Split the packet into two fragments at a midpoint.
  auto mid = static_cast<ptrdiff_t>(packet.size() / 2);
  std::vector<uint8_t> frag1(packet.begin(), packet.begin() + mid);
  std::vector<uint8_t> frag2(packet.begin() + mid, packet.end());
  auto fv1 = MakeFragView(frag1);
  auto fv2 = MakeFragView(frag2);
  auto seq = MakeV2SeqProps(1, 1);

  // First chunk: one fragment that continues on the next chunk.
  bool r1 = trace_buffer()->CopyChunkV2Untrusted(
      seq, &fv1, 1, /*first_continues_from_prev=*/false,
      /*last_continues_on_next=*/true);
  ASSERT_TRUE(r1);

  // Second chunk: one fragment that continues from the previous chunk.
  bool r2 = trace_buffer()->CopyChunkV2Untrusted(
      seq, &fv2, 1, /*first_continues_from_prev=*/true,
      /*last_continues_on_next=*/false);
  ASSERT_TRUE(r2);

  trace_buffer()->BeginRead();
  TracePacket out;
  TraceBuffer::PacketSequenceProperties props{};
  uint32_t dropped = 0;
  ASSERT_TRUE(trace_buffer()->ReadNextTracePacket(&out, &props, &dropped));
  EXPECT_EQ(props.producer_id_trusted, 1u);
  EXPECT_EQ(props.writer_id, 1u);

  // Verify the rewritten output is valid length-delimited protobuf.
  std::vector<uint8_t> output;
  for (const Slice& slice : out.slices()) {
    output.insert(output.end(), static_cast<const uint8_t*>(slice.start),
                  static_cast<const uint8_t*>(slice.start) + slice.size);
  }
  // The rewritten output should contain a length-delimited field 1 wrapping
  // a varint field 2 = 100.
  EXPECT_FALSE(output.empty());
  // Verify it decodes.
  protozero::ProtoDecoder decoder(output.data(), output.size());
  auto field = decoder.FindField(1);
  ASSERT_TRUE(field.valid());
}

// 3. Multiple v2 writers interleaved.
TEST_F(TraceBufferV2Test, V2Admission_MultipleWritersInterleaved) {
  ResetBuffer(4096);
  auto pkt_a = MakeSimpleGroupPacket(1, 10);
  auto pkt_b = MakeSimpleGroupPacket(1, 20);
  auto pkt_c = MakeSimpleGroupPacket(1, 30);
  auto fv_a = MakeFragView(pkt_a);
  auto fv_b = MakeFragView(pkt_b);
  auto fv_c = MakeFragView(pkt_c);

  auto seq1 = MakeV2SeqProps(1, 1);
  auto seq2 = MakeV2SeqProps(1, 2);

  trace_buffer()->CopyChunkV2Untrusted(seq1, &fv_a, 1, false, false);
  trace_buffer()->CopyChunkV2Untrusted(seq2, &fv_b, 1, false, false);
  trace_buffer()->CopyChunkV2Untrusted(seq1, &fv_c, 1, false, false);

  trace_buffer()->BeginRead();

  // Read all packets. Per-writer FIFO is preserved.
  std::vector<std::pair<WriterID, std::vector<uint8_t>>> packets;
  for (;;) {
    TracePacket pkt;
    TraceBuffer::PacketSequenceProperties props{};
    uint32_t dropped = 0;
    if (!trace_buffer()->ReadNextTracePacket(&pkt, &props, &dropped))
      break;
    std::vector<uint8_t> bytes;
    for (const Slice& s : pkt.slices())
      bytes.insert(bytes.end(), static_cast<const uint8_t*>(s.start),
                   static_cast<const uint8_t*>(s.start) + s.size);
    packets.push_back({props.writer_id, std::move(bytes)});
  }
  ASSERT_EQ(packets.size(), 3u);
  // All are from the same producer, correct writers.
  // Writer 1 packets: pkt_a (10), pkt_c (30) in FIFO order.
  // Writer 2 packets: pkt_b (20).
  // The order between writers is not specified, but per-writer FIFO holds.
  std::vector<std::vector<uint8_t>> w1_pkts, w2_pkts;
  for (auto& [wid, bytes] : packets) {
    if (wid == 1)
      w1_pkts.push_back(bytes);
    else
      w2_pkts.push_back(bytes);
  }
  ASSERT_EQ(w1_pkts.size(), 2u);
  ASSERT_EQ(w2_pkts.size(), 1u);
  EXPECT_EQ(w1_pkts[0], MakeSimpleLDPacket(1, 10));
  EXPECT_EQ(w1_pkts[1], MakeSimpleLDPacket(1, 30));
  EXPECT_EQ(w2_pkts[0], MakeSimpleLDPacket(1, 20));
}

// 4. Loss placement: A then loss then C. A has no loss, C has loss.
TEST_F(TraceBufferV2Test, V2Loss_LossAttachesToNextPacket) {
  ResetBuffer(4096);
  auto pkt_a = MakeSimpleGroupPacket(1, 1);
  auto pkt_c = MakeSimpleGroupPacket(1, 3);
  auto fv_a = MakeFragView(pkt_a);
  auto fv_c = MakeFragView(pkt_c);
  auto seq = MakeV2SeqProps(1, 1);

  trace_buffer()->CopyChunkV2Untrusted(seq, &fv_a, 1, false, false);
  trace_buffer()->RecordChunkV2DataLoss(1, 1);
  trace_buffer()->CopyChunkV2Untrusted(seq, &fv_c, 1, false, false);

  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties props{};
  uint32_t dropped = 0;

  // Packet A: no loss.
  auto pkts_a = ReadPacket(&props, &dropped);
  ASSERT_FALSE(pkts_a.empty());
  EXPECT_EQ(dropped, 0u);

  // Packet C: loss reported.
  auto pkts_c = ReadPacket(&props, &dropped);
  ASSERT_FALSE(pkts_c.empty());
  EXPECT_NE(dropped, 0u);

  // No more.
  EXPECT_THAT(ReadPacket(), IsEmpty());
}

// 5. Rejected append records loss (fill buffer in discard mode).
TEST_F(TraceBufferV2Test, V2Loss_RejectedAppendRecordsLoss) {
  // Buffer aligns to 4096 minimum. Use large packets so only 2-3 fit.
  ResetBuffer(4096, TraceBuffer::kDiscard);
  auto seq = MakeV2SeqProps(1, 1);

  // Build a ~1500-byte valid proto-group payload.
  std::vector<uint8_t> big_payload;
  while (big_payload.size() < 1500) {
    AppendVarInt(MakeTagVarInt(1), &big_payload);
    AppendVarInt(big_payload.size() % 128, &big_payload);
  }
  auto fv_big = MakeFragView(big_payload);
  bool stored = true;
  int stored_count = 0;
  for (int i = 0; i < 100; i++) {
    stored =
        trace_buffer()->CopyChunkV2Untrusted(seq, &fv_big, 1, false, false);
    if (!stored)
      break;
    stored_count++;
  }
  ASSERT_GT(stored_count, 0);
  ASSERT_FALSE(stored);
  EXPECT_EQ(trace_buffer()->stats().chunks_discarded(), 1u);

  trace_buffer()->BeginRead();
  // Read what we can. At least one packet should be readable.
  int read_count = 0;
  for (;;) {
    auto bytes = ReadPacketBytes(trace_buffer());
    if (bytes.empty())
      break;
    read_count++;
  }
  EXPECT_GT(read_count, 0);
}

// 6. Overwrite eviction with loss.
TEST_F(TraceBufferV2Test, V2Loss_OverwriteEviction) {
  // Buffer aligns to 4096 minimum. Use large packets to cause wrapping.
  ResetBuffer(4096);
  auto seq = MakeV2SeqProps(1, 1);

  // Build a ~500-byte valid proto-group payload so only ~7 fit.
  std::vector<uint8_t> payload;
  while (payload.size() < 500) {
    AppendVarInt(MakeTagVarInt(1), &payload);
    AppendVarInt(payload.size() % 128, &payload);
  }
  auto fv = MakeFragView(payload);

  // Write enough to cause wrapping and eviction.
  for (int i = 0; i < 30; i++) {
    trace_buffer()->CopyChunkV2Untrusted(seq, &fv, 1, false, false);
  }

  trace_buffer()->BeginRead();
  uint32_t dropped = 0;
  TraceBuffer::PacketSequenceProperties props{};
  bool saw_loss = false;
  int count = 0;
  for (;;) {
    TracePacket pkt_out;
    if (!trace_buffer()->ReadNextTracePacket(&pkt_out, &props, &dropped))
      break;
    if (dropped != 0)
      saw_loss = true;
    count++;
  }
  EXPECT_GT(count, 0);
  EXPECT_TRUE(saw_loss);
}

// A writer ID belongs to one encoding within a producer connection.
TEST_F(TraceBufferV2Test, V2Admission_RejectsSmbSequence) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(7), ChunkID(0))
      .AddPacket(4, 'v')
      .CopyIntoTraceBuffer();

  auto packet = MakeSimpleGroupPacket(1, 77);
  auto frag = MakeFragView(packet);
  EXPECT_FALSE(trace_buffer()->CopyChunkV2Untrusted(MakeV2SeqProps(1, 7), &frag,
                                                    1, false, false));
  EXPECT_EQ(trace_buffer()->stats().chunks_written(), 1u);
  EXPECT_EQ(trace_buffer()->stats().abi_violations(), 1u);
  EXPECT_EQ(sequence_count(), 1u);

  trace_buffer()->BeginRead();
  EXPECT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(4, 'v')));
  EXPECT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, V2Admission_RejectsSmbChunksAndPatches) {
  ResetBuffer(4096);
  auto seq = MakeV2SeqProps(1, 7);
  auto bytes = MakeSimpleGroupPacket(1, 77);
  auto frag = MakeFragView(bytes);
  ASSERT_TRUE(
      trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false));
  CreateChunk(ProducerID(1), WriterID(7), ChunkID(0))
      .AddPacket(4, 'v')
      .CopyIntoTraceBuffer();
  EXPECT_EQ(trace_buffer()->stats().abi_violations(), 1u);
  EXPECT_FALSE(
      trace_buffer()->TryPatchChunkContents(1, 7, 0, nullptr, 0, false));
  EXPECT_EQ(trace_buffer()->stats().patches_failed(), 1u);
  ASSERT_TRUE(
      trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false));

  // The rejected SMB chunk belongs to another writer. The SMB v2 writer
  // lost nothing.
  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties props{};
  uint32_t loss = 0;
  ASSERT_FALSE(ReadPacket(&props, &loss).empty());
  EXPECT_EQ(loss, 0u);
  ASSERT_FALSE(ReadPacket(&props, &loss).empty());
  EXPECT_EQ(loss, 0u);
  EXPECT_THAT(ReadPacket(), IsEmpty());
}

// 8. Same WriterID, different producers.
TEST_F(TraceBufferV2Test, V2Protocol_SameWriterDifferentProducers) {
  ResetBuffer(4096);
  auto pkt_a = MakeSimpleGroupPacket(1, 100);
  auto pkt_b = MakeSimpleGroupPacket(1, 200);
  auto fv_a = MakeFragView(pkt_a);
  auto fv_b = MakeFragView(pkt_b);

  auto seq_a = MakeV2SeqProps(1, 1);
  auto seq_b = MakeV2SeqProps(2, 1);

  trace_buffer()->CopyChunkV2Untrusted(seq_a, &fv_a, 1, false, false);
  trace_buffer()->CopyChunkV2Untrusted(seq_b, &fv_b, 1, false, false);

  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties p1{}, p2{};
  uint32_t d1 = 0, d2 = 0;
  auto r1 = ReadPacket(&p1, &d1);
  auto r2 = ReadPacket(&p2, &d2);
  ASSERT_FALSE(r1.empty());
  ASSERT_FALSE(r2.empty());
  // Different producers.
  EXPECT_NE(p1.producer_id_trusted, p2.producer_id_trusted);
  EXPECT_THAT(ReadPacket(), IsEmpty());
}

// 9. Orphan continuation: first_continues=true with no preceding fragment.
TEST_F(TraceBufferV2Test, V2Fragmentation_OrphanContinuation) {
  ResetBuffer(4096);
  auto pkt = MakeSimpleGroupPacket(1, 50);
  auto fv = MakeFragView(pkt);
  auto seq = MakeV2SeqProps(1, 1);

  // First chunk claims to continue from a previous chunk that doesn't exist.
  trace_buffer()->CopyChunkV2Untrusted(seq, &fv, 1,
                                       /*first_continues_from_prev=*/true,
                                       /*last_continues_on_next=*/false);

  // A second normal packet.
  auto pkt2 = MakeSimpleGroupPacket(1, 51);
  auto fv2 = MakeFragView(pkt2);
  trace_buffer()->CopyChunkV2Untrusted(seq, &fv2, 1, false, false);

  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties props{};
  uint32_t dropped = 0;

  // The orphan continuation should be dropped (or skipped). The next valid
  // packet should be returned, possibly with a loss flag.
  auto result = ReadPacket(&props, &dropped);
  ASSERT_FALSE(result.empty());
  // The loss from the orphan should be reported.
  EXPECT_NE(dropped, 0u);

  EXPECT_THAT(ReadPacket(), IsEmpty());
}

// 10. Partial packet spanning drain calls.
TEST_F(TraceBufferV2Test, V2Fragmentation_PartialPacketAcrossDrains) {
  ResetBuffer(4096);
  auto packet = MakeSimpleGroupPacket(1, 999);
  auto mid = static_cast<ptrdiff_t>(packet.size() / 2);
  std::vector<uint8_t> frag1(packet.begin(), packet.begin() + mid);
  auto fv1 = MakeFragView(frag1);
  auto seq = MakeV2SeqProps(1, 1);

  // Write only the first fragment (continues on next).
  trace_buffer()->CopyChunkV2Untrusted(seq, &fv1, 1,
                                       /*first_continues_from_prev=*/false,
                                       /*last_continues_on_next=*/true);

  // First read: no complete packet yet.
  trace_buffer()->BeginRead();
  EXPECT_THAT(ReadPacket(), IsEmpty());

  // Write the second fragment.
  std::vector<uint8_t> frag2(packet.begin() + mid, packet.end());
  auto fv2 = MakeFragView(frag2);
  trace_buffer()->CopyChunkV2Untrusted(seq, &fv2, 1,
                                       /*first_continues_from_prev=*/true,
                                       /*last_continues_on_next=*/false);

  // Second read: the complete packet should be available.
  trace_buffer()->BeginRead();
  auto result = ReadPacketBytes(trace_buffer());
  EXPECT_FALSE(result.empty());
  EXPECT_EQ(result, MakeSimpleLDPacket(1, 999));
}

// 11. Proto-group rewrite on readback with nesting.
TEST_F(TraceBufferV2Test, V2Rewrite_GroupToLengthDelimited) {
  ResetBuffer(4096);
  auto packet = MakeNestedGroupPacket(5, 1, 42);
  auto fv = MakeFragView(packet);
  auto seq = MakeV2SeqProps(1, 1);

  trace_buffer()->CopyChunkV2Untrusted(seq, &fv, 1, false, false);

  trace_buffer()->BeginRead();
  auto output = ReadPacketBytes(trace_buffer());
  ASSERT_FALSE(output.empty());

  // Verify the output contains a length-delimited field 5, not a group.
  protozero::ProtoDecoder decoder(output.data(), output.size());
  auto field = decoder.FindField(5);
  ASSERT_TRUE(field.valid());
  // Wire type 2 = length-delimited.
  EXPECT_EQ(field.type(),
            protozero::proto_utils::ProtoWireType::kLengthDelimited);

  // Decode the inner message.
  protozero::ProtoDecoder inner(field.data(), field.size());
  auto inner_field = inner.FindField(1);
  ASSERT_TRUE(inner_field.valid());
  EXPECT_EQ(inner_field.as_uint64(), 42u);
}

// 12. Malformed proto-group: truncated input. Verify loss reported, no crash.
TEST_F(TraceBufferV2Test, V2Rewrite_MalformedInput) {
  ResetBuffer(4096);
  // Build a truncated group: start-group without matching end-group.
  std::vector<uint8_t> bad_data;
  AppendVarInt(MakeTagStartGroup(1), &bad_data);
  AppendVarInt(MakeTagVarInt(2), &bad_data);
  AppendVarInt(42, &bad_data);
  // Missing end-group tag -> truncated.

  auto fv = MakeFragView(bad_data);
  auto seq = MakeV2SeqProps(1, 1);
  trace_buffer()->CopyChunkV2Untrusted(seq, &fv, 1, false, false);

  // Write a valid packet after the malformed one.
  auto good = MakeSimpleGroupPacket(1, 7);
  auto fv_good = MakeFragView(good);
  trace_buffer()->CopyChunkV2Untrusted(seq, &fv_good, 1, false, false);

  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties props{};
  uint32_t dropped = 0;

  // The malformed packet should be dropped. The good packet should be returned
  // with a loss flag.
  auto result = ReadPacket(&props, &dropped);
  ASSERT_FALSE(result.empty());
  EXPECT_EQ(dropped,
            static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                                  DataLossReason::DATA_LOSS_CHUNK_CORRUPTED));
  EXPECT_THAT(ReadPacket(), IsEmpty());
  // A malformed packet is a producer bug, not a size limit.
  EXPECT_EQ(trace_buffer()->stats().abi_violations(), 1u);
  EXPECT_EQ(trace_buffer()->stats().oversized_packets_dropped(), 0u);
}

// 13. Interleaved v1 and v2: both read back correctly.
TEST_F(TraceBufferV2Test, V2Mixed_InterleavedV1AndV2) {
  ResetBuffer(4096);

  // V1 packet.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(4, 'x')
      .CopyIntoTraceBuffer();

  // V2 packet.
  auto v2_pkt = MakeSimpleGroupPacket(1, 55);
  auto fv = MakeFragView(v2_pkt);
  auto seq = MakeV2SeqProps(2, 1);
  trace_buffer()->CopyChunkV2Untrusted(seq, &fv, 1, false, false);

  // Another v1 packet.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(4, 'y')
      .CopyIntoTraceBuffer();

  trace_buffer()->BeginRead();
  int v1_count = 0, v2_count = 0;
  for (;;) {
    TracePacket pkt;
    TraceBuffer::PacketSequenceProperties props{};
    uint32_t dropped = 0;
    if (!trace_buffer()->ReadNextTracePacket(&pkt, &props, &dropped))
      break;
    if (props.producer_id_trusted == 1)
      v1_count++;
    else
      v2_count++;
  }
  EXPECT_EQ(v1_count, 2);
  EXPECT_EQ(v2_count, 1);
}

// 14. V1 patches still work in a mixed buffer.
TEST_F(TraceBufferV2Test, V2Mixed_V1PatchesStillWork) {
  ResetBuffer(4096);

  // V1 chunk with a clearable region for patching.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(9, 'a')
      .ClearBytes(5, 4)  // Clear bytes 5-8 (past varint header at byte 0).
      .CopyIntoTraceBuffer();

  // V2 packet in same buffer.
  auto v2_pkt = MakeSimpleGroupPacket(1, 88);
  auto fv = MakeFragView(v2_pkt);
  auto seq = MakeV2SeqProps(2, 1);
  trace_buffer()->CopyChunkV2Untrusted(seq, &fv, 1, false, false);

  // Apply v1 patches at a valid offset (same pattern as Patching_Simple).
  ASSERT_TRUE(TryPatchChunkContents(ProducerID(1), WriterID(1), ChunkID(0),
                                    {{5, {{'Y', 'M', 'C', 'A'}}}}));

  trace_buffer()->BeginRead();
  int count = 0;
  for (;;) {
    TracePacket pkt;
    TraceBuffer::PacketSequenceProperties props{};
    uint32_t dropped = 0;
    if (!trace_buffer()->ReadNextTracePacket(&pkt, &props, &dropped))
      break;
    count++;
  }
  // Both v1 and v2 packets should be readable.
  EXPECT_EQ(count, 2);
}

// 15. kOverwrite with v2 records.
TEST_F(TraceBufferV2Test, V2Overwrite_WithV2Records) {
  // Buffer aligns to 4096 minimum. Use large packets so not all 50 fit.
  ResetBuffer(4096);
  auto seq = MakeV2SeqProps(1, 1);

  // Build a ~500-byte valid proto-group payload so only ~7 fit.
  std::vector<uint8_t> payload;
  while (payload.size() < 500) {
    AppendVarInt(MakeTagVarInt(1), &payload);
    AppendVarInt(payload.size() % 128, &payload);
  }
  auto fv = MakeFragView(payload);

  // Write many packets to force overwrite.
  for (int i = 0; i < 50; i++) {
    trace_buffer()->CopyChunkV2Untrusted(seq, &fv, 1, false, false);
  }

  trace_buffer()->BeginRead();
  int count = 0;
  for (;;) {
    auto bytes = ReadPacketBytes(trace_buffer());
    if (bytes.empty())
      break;
    count++;
  }
  // Some packets survive, but not all 50.
  EXPECT_GT(count, 0);
  EXPECT_LT(count, 50);
}

// 16. kDiscard with v2 records: buffer full, appends rejected.
TEST_F(TraceBufferV2Test, V2Discard_BufferFull) {
  // Buffer aligns to 4096 minimum. Use large packets so only a few fit.
  ResetBuffer(4096, TraceBuffer::kDiscard);
  auto seq = MakeV2SeqProps(1, 1);

  // Build a ~1500-byte valid proto-group payload so only 2-3 fit.
  std::vector<uint8_t> payload;
  while (payload.size() < 1500) {
    AppendVarInt(MakeTagVarInt(1), &payload);
    AppendVarInt(payload.size() % 128, &payload);
  }
  auto fv = MakeFragView(payload);

  int stored = 0, dropped_count = 0;
  for (int i = 0; i < 100; i++) {
    if (trace_buffer()->CopyChunkV2Untrusted(seq, &fv, 1, false, false))
      stored++;
    else
      dropped_count++;
  }
  EXPECT_GT(stored, 0);
  EXPECT_GT(dropped_count, 0);

  trace_buffer()->BeginRead();
  int read_count = 0;
  for (;;) {
    auto bytes = ReadPacketBytes(trace_buffer());
    if (bytes.empty())
      break;
    read_count++;
  }
  EXPECT_EQ(read_count, stored);
}

// 17. Clone buffer with v2 data, read from clone, verify identical output.
TEST_F(TraceBufferV2Test, V2Clone_WithV2Data) {
  ResetBuffer(4096);
  auto pkt = MakeNestedGroupPacket(3, 1, 77);
  auto fv = MakeFragView(pkt);
  auto seq = MakeV2SeqProps(1, 1);
  trace_buffer()->CopyChunkV2Untrusted(seq, &fv, 1, false, false);

  // Also add a v1 packet.
  CreateChunk(ProducerID(2), WriterID(1), ChunkID(0))
      .AddPacket(4, 'c')
      .CopyIntoTraceBuffer();

  // Clone.
  auto clone = trace_buffer()->CloneReadOnly();
  ASSERT_TRUE(clone);

  // Read from original.
  trace_buffer()->BeginRead();
  std::vector<std::vector<uint8_t>> orig_packets;
  for (;;) {
    auto bytes = ReadPacketBytes(trace_buffer());
    if (bytes.empty())
      break;
    orig_packets.push_back(bytes);
  }

  // Read from clone.
  clone->BeginRead();
  std::vector<std::vector<uint8_t>> clone_packets;
  for (;;) {
    TracePacket pkt_out;
    TraceBuffer::PacketSequenceProperties props{};
    uint32_t dropped = 0;
    if (!clone->ReadNextTracePacket(&pkt_out, &props, &dropped))
      break;
    std::vector<uint8_t> bytes;
    for (const Slice& s : pkt_out.slices())
      bytes.insert(bytes.end(), static_cast<const uint8_t*>(s.start),
                   static_cast<const uint8_t*>(s.start) + s.size);
    clone_packets.push_back(bytes);
  }

  // Same number of packets.
  ASSERT_EQ(orig_packets.size(), clone_packets.size());
  EXPECT_EQ(orig_packets.size(), 2u);
}

// 18. Empty fragment (zero-size fragment as single whole packet).
TEST_F(TraceBufferV2Test, V2Admission_EmptyFragment) {
  ResetBuffer(4096);
  std::vector<uint8_t> empty_data;
  auto fv = MakeFragView(empty_data);
  auto seq = MakeV2SeqProps(1, 1);

  bool r = trace_buffer()->CopyChunkV2Untrusted(seq, &fv, 1, false, false);
  ASSERT_TRUE(r);

  trace_buffer()->BeginRead();
  auto output = ReadPacketBytes(trace_buffer());
  // An empty proto-group packet rewrites to empty LD output.
  EXPECT_TRUE(output.empty());
}

// 19. Invalid input: zero fragments.
TEST_F(TraceBufferV2Test, V2Admission_ZeroFragmentsRejected) {
  ResetBuffer(4096);
  auto seq = MakeV2SeqProps(1, 1);
  bool r = trace_buffer()->CopyChunkV2Untrusted(seq, nullptr, 0, false, false);
  ASSERT_FALSE(r);
}

// 20. Multiple loss records coalesce.
TEST_F(TraceBufferV2Test, V2Loss_MultipleLossCoalesce) {
  ResetBuffer(4096);
  auto seq = MakeV2SeqProps(1, 1);
  auto pkt = MakeSimpleGroupPacket(1, 42);
  auto fv = MakeFragView(pkt);
  ASSERT_TRUE(trace_buffer()->CopyChunkV2Untrusted(seq, &fv, 1, false, false));

  // Record loss twice between two packets.
  trace_buffer()->RecordChunkV2DataLoss(1, 1);
  trace_buffer()->RecordChunkV2DataLoss(1, 1);
  ASSERT_TRUE(trace_buffer()->CopyChunkV2Untrusted(seq, &fv, 1, false, false));

  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties props{};
  uint32_t dropped = 0;
  ASSERT_FALSE(ReadPacket(&props, &dropped).empty());
  EXPECT_EQ(dropped, 0u);
  // Both losses are reported once, on the first packet after the gap.
  ASSERT_FALSE(ReadPacket(&props, &dropped).empty());
  EXPECT_EQ(dropped, static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                                           DataLossReason::DATA_LOSS_READ_GAP));
  EXPECT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, V2Loss_RejectedAppendPreservesPosition) {
  ResetBuffer(4096);
  auto seq = MakeV2SeqProps(1, 1);
  auto a = MakeSimpleGroupPacket(1, 11);
  auto b = MakeSimpleGroupPacket(1, 22);
  auto c = MakeSimpleGroupPacket(1, 33);
  protozero::ConstBytes first[] = {MakeFragView(a), {b.data(), 1}};
  ASSERT_TRUE(trace_buffer()->CopyChunkV2Untrusted(
      seq, first, 2, /*first_continues_from_prev=*/false,
      /*last_continues_on_next=*/true));
  std::vector<uint8_t> huge(65536);
  auto rejected = MakeFragView(huge);
  EXPECT_FALSE(
      trace_buffer()->CopyChunkV2Untrusted(seq, &rejected, 1, false, false));
  protozero::ConstBytes last[] = {{b.data() + 1, 1}, MakeFragView(c)};
  ASSERT_TRUE(trace_buffer()->CopyChunkV2Untrusted(
      seq, last, 2, /*first_continues_from_prev=*/true,
      /*last_continues_on_next=*/false));
  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties props{};
  uint32_t loss = 0;
  EXPECT_EQ(ReadPacket(&props, &loss),
            (std::vector<FakePacketFragment>{
                FakePacketFragment(a.data(), a.size())}));
  EXPECT_EQ(loss, 0u);
  EXPECT_EQ(ReadPacket(&props, &loss),
            (std::vector<FakePacketFragment>{
                FakePacketFragment(c.data(), c.size())}));
  EXPECT_NE(loss, 0u);
  EXPECT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, V2Loss_ClonesAndConsumedBoundary) {
  ResetBuffer(4096);
  auto seq = MakeV2SeqProps(1, 1);
  auto x = MakeSimpleGroupPacket(1, 1);
  auto a = MakeSimpleGroupPacket(1, 11);
  auto b = MakeSimpleGroupPacket(1, 22);
  auto first = MakeFragView(x);
  protozero::ConstBytes fragments[] = {MakeFragView(a), MakeFragView(b)};
  ASSERT_TRUE(
      trace_buffer()->CopyChunkV2Untrusted(seq, &first, 1, false, false));
  trace_buffer()->RecordChunkV2DataLoss(1, 1);
  ASSERT_TRUE(
      trace_buffer()->CopyChunkV2Untrusted(seq, fragments, 2, false, false));
  auto before = trace_buffer()->CloneReadOnly();
  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties props{};
  uint32_t loss = 0;
  ASSERT_FALSE(ReadPacket(&props, &loss).empty());
  EXPECT_EQ(loss, 0u);
  ASSERT_FALSE(ReadPacket(&props, &loss).empty());
  EXPECT_NE(loss, 0u);
  auto after = trace_buffer()->CloneReadOnly();
  for (auto* buffer :
       {trace_buffer(), static_cast<TraceBufferV2*>(after.get())}) {
    buffer->BeginRead();
    TracePacket packet;
    ASSERT_TRUE(buffer->ReadNextTracePacket(&packet, &props, &loss));
    EXPECT_EQ(loss, 0u);
    EXPECT_FALSE(buffer->ReadNextTracePacket(&packet, &props, &loss));
  }
  before->BeginRead();
  ASSERT_FALSE(ReadPacket(before, &props, &loss).empty());
  EXPECT_EQ(loss, 0u);
  ASSERT_FALSE(ReadPacket(before, &props, &loss).empty());
  EXPECT_NE(loss, 0u);
  ASSERT_FALSE(ReadPacket(before, &props, &loss).empty());
  EXPECT_EQ(loss, 0u);
}

// Empty SMB v2 sequences are pruned like SMB ones. A pruned writer can
// append again and starts a new sequence.
TEST_F(TraceBufferV2Test, V2Loss_EmptySmbV2StateIsBounded) {
  ResetBuffer(4096);
  auto packet = MakeSimpleGroupPacket(1, 42);
  auto frag = MakeFragView(packet);

  // Each writer stores one small chunk. Later chunks overwrite earlier ones,
  // so those sequences become empty and the oldest are pruned. Writer 1 is
  // the oldest.
  for (WriterID writer = 1; writer < 2000; ++writer) {
    ASSERT_TRUE(trace_buffer()->CopyChunkV2Untrusted(MakeV2SeqProps(1, writer),
                                                     &frag, 1, false, false));
  }
  EXPECT_LE(empty_sequence_count(), 1279u);
  EXPECT_LT(sequence_count(), 1999u);
  EXPECT_FALSE(has_sequence(1, 1));

  ASSERT_TRUE(trace_buffer()->CopyChunkV2Untrusted(MakeV2SeqProps(1, 1), &frag,
                                                   1, false, false));
  bool found_writer_1 = false;
  trace_buffer()->BeginRead();
  for (;;) {
    TraceBuffer::PacketSequenceProperties props{};
    if (ReadPacket(&props).empty())
      break;
    found_writer_1 |= props.writer_id == 1;
  }
  EXPECT_TRUE(found_writer_1);
}

TEST_F(TraceBufferV2Test, V2Loss_RejectedWritersCreateNoState) {
  ResetBuffer(4096, TraceBuffer::kDiscard);
  auto packet = MakeSimpleGroupPacket(1, 42);
  auto frag = MakeFragView(packet);
  auto seq = MakeV2SeqProps(1, 1);
  while (trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false)) {
  }
  for (WriterID writer = 2; writer < 2000; ++writer) {
    EXPECT_FALSE(trace_buffer()->CopyChunkV2Untrusted(MakeV2SeqProps(1, writer),
                                                      &frag, 1, false, false));
  }
  // Only writer 1, which stored data, has sequence state.
  EXPECT_EQ(sequence_count(), 1u);
  EXPECT_EQ(empty_sequence_count(), 0u);
}

// An SMB write starts a prune.
TEST_F(TraceBufferV2Test, EmptySequences_SmbWriteStartsPrune) {
  // Big enough to keep every unread chunk of this test without an overwrite.
  ResetBuffer(64 * 1024);
  auto add_writer = [&](WriterID writer) {
    CreateChunk(ProducerID(1), writer, ChunkID(0))
        .AddPacket(32 - 16, 'a')
        .CopyIntoTraceBuffer();
  };

  // The last prune ran at 1024 sequences, and 255 more don't start another.
  for (WriterID writer = 1; writer <= 1279; ++writer)
    add_writer(writer);
  trace_buffer()->BeginRead();
  while (!ReadPacket().empty()) {
  }
  ASSERT_EQ(empty_sequence_count(), 1279u);

  // The 1280th sequence starts a prune, which keeps 1024 empty sequences.
  add_writer(1280);
  EXPECT_EQ(empty_sequence_count(), 1024u);
}

TEST_F(TraceBufferV2Test, V2Admission_SizeOverflowAndNullPayload) {
  ResetBuffer(4096);
  auto seq = MakeV2SeqProps(1, 1);
  auto packet = MakeSimpleGroupPacket(1, 42);
  auto frag = MakeFragView(packet);
  ASSERT_TRUE(
      trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false));

  // A batch larger than one TBChunk breaks the writer's chunk contract.
  const uint8_t byte = 0;
  protozero::ConstBytes huge{&byte, SIZE_MAX};
  EXPECT_FALSE(
      trace_buffer()->CopyChunkV2Untrusted(seq, &huge, 1, false, false));
  EXPECT_EQ(trace_buffer()->stats().abi_violations(), 1u);
  protozero::ConstBytes invalid{nullptr, 1};
  EXPECT_FALSE(
      trace_buffer()->CopyChunkV2Untrusted(seq, &invalid, 1, false, false));
  EXPECT_EQ(trace_buffer()->stats().abi_violations(), 2u);
  ASSERT_TRUE(
      trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false));
  EXPECT_EQ(trace_buffer()->stats().chunks_written(), 2u);

  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties props{};
  uint32_t loss = 0;
  ASSERT_FALSE(ReadPacket(&props, &loss).empty());
  EXPECT_EQ(loss, 0u);
  ASSERT_FALSE(ReadPacket(&props, &loss).empty());
  EXPECT_NE(loss & DataLossReason::DATA_LOSS_READ_GAP, 0u);
}

// Batches whose fragments sum past one TBChunk are rejected before any byte
// is copied, even when each fragment fits on its own.
TEST_F(TraceBufferV2Test, V2Admission_BatchLargerThanChunkIsInvalid) {
  ResetBuffer(256 * 1024);
  auto seq = MakeV2SeqProps(1, 1);
  // Two 32 KiB fragments plus their 3-byte headers exceed the 65535-byte
  // TBChunk payload limit.
  std::vector<uint8_t> half(32 * 1024, 0);
  protozero::ConstBytes fragments[] = {MakeFragView(half), MakeFragView(half)};
  EXPECT_FALSE(
      trace_buffer()->CopyChunkV2Untrusted(seq, fragments, 2, false, false));
  EXPECT_EQ(trace_buffer()->stats().abi_violations(), 1u);
  EXPECT_EQ(trace_buffer()->stats().chunks_written(), 0u);

  // The largest batch that fits is stored.
  std::vector<uint8_t> max(internal::TBChunk::kMaxSize - 3, 0);
  auto max_frag = MakeFragView(max);
  EXPECT_TRUE(
      trace_buffer()->CopyChunkV2Untrusted(seq, &max_frag, 1, false, false));
}

TEST_F(TraceBufferV2Test, V2Rewrite_PreservesEarlierLossReasons) {
  ResetBuffer(4096);
  auto seq = MakeV2SeqProps(1, 1);
  auto packet = MakeSimpleGroupPacket(1, 42);
  auto frag = MakeFragView(packet);
  trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false);
  trace_buffer()->RecordChunkV2DataLoss(1, 1);
  const uint8_t invalid = 0x04;
  protozero::ConstBytes bad{&invalid, 1};
  trace_buffer()->CopyChunkV2Untrusted(seq, &bad, 1, false, false);
  trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false);
  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties props{};
  uint32_t loss = 0;
  ASSERT_FALSE(ReadPacket(&props, &loss).empty());
  EXPECT_EQ(loss, 0u);
  ASSERT_FALSE(ReadPacket(&props, &loss).empty());
  EXPECT_EQ(loss,
            static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                                  DataLossReason::DATA_LOSS_READ_GAP |
                                  DataLossReason::DATA_LOSS_CHUNK_CORRUPTED));
}

// ProtoVM processes only the packets of its own producers. A ProtoVM for
// producer 1 must not block SMB v2 writes from producer 2.
TEST_F(TraceBufferV2Test, V2Admission_RejectsOnlyProtoVmProducers) {
  ResetBuffer(4096);
  trace_buffer()->protovms()->MaybeSetUp("test", "", 1024, 1);
  ASSERT_EQ(trace_buffer()->protovms()->instances().size(), 1u);
  auto packet = MakeSimpleGroupPacket(1, 42);
  auto frag = MakeFragView(packet);
  EXPECT_FALSE(trace_buffer()->CopyChunkV2Untrusted(MakeV2SeqProps(1, 1), &frag,
                                                    1, false, false));
  EXPECT_EQ(trace_buffer()->stats().chunks_discarded(), 1u);
  EXPECT_FALSE(trace_buffer()->has_data());

  EXPECT_TRUE(trace_buffer()->CopyChunkV2Untrusted(MakeV2SeqProps(2, 1), &frag,
                                                   1, false, false));
  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties props{};
  EXPECT_THAT(ReadPacket(&props),
              ElementsAre(FakePacketFragment(packet.data(), packet.size())));
  EXPECT_EQ(props.producer_id_trusted, 2u);
  EXPECT_THAT(ReadPacket(), IsEmpty());
}

// Loss can be recorded on every candidate buffer. Only a buffer that holds
// SMB v2 state for the writer changes.
TEST_F(TraceBufferV2Test, V2Loss_RecordLossIgnoresUnknownAndSmbWriters) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(7), ChunkID(0))
      .AddPacket(4, 'a')
      .CopyIntoTraceBuffer();
  trace_buffer()->RecordChunkV2DataLoss(1, 7);  // An SMB sequence.
  trace_buffer()->RecordChunkV2DataLoss(1, 8);  // No sequence.
  EXPECT_EQ(sequence_count(), 1u);

  // A loss before the first stored batch is not a sequence gap.
  auto packet = MakeSimpleGroupPacket(1, 42);
  auto frag = MakeFragView(packet);
  ASSERT_TRUE(trace_buffer()->CopyChunkV2Untrusted(MakeV2SeqProps(1, 8), &frag,
                                                   1, false, false));

  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties props{};
  uint32_t loss = 0;
  ASSERT_THAT(ReadPacket(&props, &loss),
              ElementsAre(FakePacketFragment(4, 'a')));
  EXPECT_EQ(loss, 0u);
  ASSERT_FALSE(ReadPacket(&props, &loss).empty());
  EXPECT_EQ(props.writer_id, 8u);
  EXPECT_EQ(loss, 0u);
  EXPECT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, V2Mixed_StatsKeysPreserveWriterBits) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(0x8001), ChunkID(0))
      .AddPacket(4, 'a')
      .CopyIntoTraceBuffer();
  auto seq = MakeV2SeqProps(1, 1);
  auto packet = MakeSimpleGroupPacket(1, 42);
  auto frag = MakeFragView(packet);
  ASSERT_TRUE(
      trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false));
  size_t count = 0;
  for (auto it = trace_buffer()->writer_stats().GetIterator(); it; ++it) {
    ++count;
    EXPECT_TRUE(it.key() == MkProducerAndWriterID(1, 0x8001) ||
                it.key() == MkProducerAndWriterID(1, 1));
    // Each entry has the protocol that carried the writer's chunk.
    EXPECT_EQ(it.value().protocol_abi_versions,
              it.key() == MkProducerAndWriterID(1, 1) ? kProtocolAbiV2
                                                      : kProtocolAbiV1);
  }
  EXPECT_EQ(count, 2u);
  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties props{};
  ASSERT_FALSE(ReadPacket(&props).empty());
  EXPECT_EQ(props.writer_id, 0x8001);
  ASSERT_FALSE(ReadPacket(&props).empty());
  EXPECT_EQ(props.writer_id, 1u);
}

TEST_F(TraceBufferV2Test, SmbFlagsCannotSetServiceOnlyBits) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(4, 'a')
      .SetFlags(
          0xe0)  // Bits outside the SMB ABI, including service-only flags.
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties props{};
  uint32_t loss = 0;
  auto packets = ReadPacket(&props, &loss);
  ASSERT_EQ(packets.size(), 1u);
  EXPECT_EQ(loss, 0u);
}

TEST_F(TraceBufferV2Test, V2Loss_EvictedBoundaryMarksSurvivingPacket) {
  ResetBuffer(4096);
  auto seq = MakeV2SeqProps(1, 1);
  auto packet = MakeSimpleGroupPacket(1, 42);
  auto frag = MakeFragView(packet);
  // The first chunk is evicted below. The second one carries the gap.
  trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false);
  trace_buffer()->RecordChunkV2DataLoss(1, 1);
  trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false);
  std::vector<uint8_t> padding(3997, 0);
  auto padding_frag = MakeFragView(padding);
  ASSERT_TRUE(trace_buffer()->CopyChunkV2Untrusted(
      MakeV2SeqProps(1, 2), &padding_frag, 1, false, false));
  trace_buffer()->CopyChunkV2Untrusted(MakeV2SeqProps(1, 2), &frag, 1, false,
                                       false);
  ASSERT_EQ(trace_buffer()->stats().chunks_overwritten(), 1u);
  auto clone = trace_buffer()->CloneReadOnly();
  for (auto* buffer :
       {static_cast<TraceBuffer*>(trace_buffer()), clone.get()}) {
    buffer->BeginRead();
    TracePacket output;
    TraceBuffer::PacketSequenceProperties props{};
    uint32_t loss = 0;
    ASSERT_TRUE(buffer->ReadNextTracePacket(&output, &props, &loss));
    EXPECT_EQ(props.writer_id, 1u);
    EXPECT_NE(loss & DataLossReason::DATA_LOSS_READ_GAP, 0u);
    EXPECT_NE(loss & DataLossReason::DATA_LOSS_OVERWRITE, 0u);
  }
}

TEST_F(TraceBufferV2Test, V2Overwrite_CrossesUsedWatermarkAfterWrap) {
  ResetBuffer(4096);
  auto seq = MakeV2SeqProps(1, 1);
  auto packet = MakeSimpleGroupPacket(1, 42);
  auto frag = MakeFragView(packet);
  trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false);
  trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false);
  std::vector<uint8_t> filler(3997, 0);
  auto filler_frag = MakeFragView(filler);
  trace_buffer()->CopyChunkV2Untrusted(MakeV2SeqProps(1, 2), &filler_frag, 1,
                                       false, false);
  ASSERT_EQ(trace_buffer()->used_size(), 4080u);
  trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false);
  ASSERT_EQ(trace_buffer()->stats().write_wrap_count(), 1u);
  ASSERT_EQ(trace_buffer()->used_size(), 4080u);
  // The next record covers [32, 4096), including live records below 4080.
  filler.resize(4045);
  filler_frag = MakeFragView(filler);
  ASSERT_TRUE(trace_buffer()->CopyChunkV2Untrusted(
      MakeV2SeqProps(1, 3), &filler_frag, 1, false, false));
  EXPECT_EQ(trace_buffer()->stats().chunks_overwritten(), 3u);
}

TEST_F(TraceBufferV2Test, V2Admission_InvalidBatchDoesNotEvict) {
  ResetBuffer(4096);
  auto seq = MakeV2SeqProps(1, 1);
  auto bytes = MakeSimpleGroupPacket(1, 42);
  auto frag = MakeFragView(bytes);
  ASSERT_TRUE(
      trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false));
  std::vector<uint8_t> large(4090, 0);
  protozero::ConstBytes rejected[] = {MakeFragView(large), {nullptr, 1}};
  EXPECT_FALSE(
      trace_buffer()->CopyChunkV2Untrusted(seq, rejected, 2, false, false));
  EXPECT_EQ(trace_buffer()->stats().chunks_overwritten(), 0u);
  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties props{};
  uint32_t loss = 0;
  ASSERT_FALSE(ReadPacket(&props, &loss).empty());
  EXPECT_EQ(loss, 0u);
  EXPECT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, V2Rewrite_EmptyFragmentedPacketPreservesLoss) {
  ResetBuffer(4096);
  auto seq = MakeV2SeqProps(1, 1);
  auto bytes = MakeSimpleGroupPacket(1, 42);
  auto frag = MakeFragView(bytes);
  ASSERT_TRUE(
      trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false));
  protozero::ConstBytes empty{nullptr, 0};
  trace_buffer()->RecordChunkV2DataLoss(1, 1);
  ASSERT_TRUE(trace_buffer()->CopyChunkV2Untrusted(
      seq, &empty, 1, /*first_continues_from_prev=*/false,
      /*last_continues_on_next=*/true));
  ASSERT_TRUE(trace_buffer()->CopyChunkV2Untrusted(
      seq, &empty, 1, /*first_continues_from_prev=*/true,
      /*last_continues_on_next=*/false));
  ASSERT_TRUE(
      trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false));

  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties props{};
  uint32_t loss = 0;
  EXPECT_THAT(ReadPacket(&props, &loss),
              ElementsAre(FakePacketFragment(bytes.data(), bytes.size())));
  EXPECT_EQ(loss, 0u);
  // The empty fragmented packet is skipped. Its gap moves to the next packet.
  EXPECT_THAT(ReadPacket(&props, &loss),
              ElementsAre(FakePacketFragment(bytes.data(), bytes.size())));
  EXPECT_NE(loss & DataLossReason::DATA_LOSS_READ_GAP, 0u);
  EXPECT_THAT(ReadPacket(), IsEmpty());
}

TEST_F(TraceBufferV2Test, V2Rewrite_OutputSurvivesLaterReadsAndOverwrite) {
  ResetBuffer(4096);
  auto seq = MakeV2SeqProps(1, 1);
  auto bytes = MakeNestedGroupPacket(1, 2, 42);
  auto frag = MakeFragView(bytes);
  ASSERT_TRUE(
      trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false));
  trace_buffer()->BeginRead();
  TracePacket first;
  TraceBuffer::PacketSequenceProperties props{};
  uint32_t loss = 0;
  ASSERT_TRUE(trace_buffer()->ReadNextTracePacket(&first, &props, &loss));
  std::string expected;
  first.GetRawBytes(&expected);

  bytes = MakeNestedGroupPacket(1, 2, 99);
  frag = MakeFragView(bytes);
  for (size_t i = 0; i < 200; ++i) {
    ASSERT_TRUE(
        trace_buffer()->CopyChunkV2Untrusted(seq, &frag, 1, false, false));
  }
  trace_buffer()->BeginRead();
  while (!ReadPacketBytes(trace_buffer()).empty()) {
  }
  std::string actual;
  first.GetRawBytes(&actual);
  EXPECT_EQ(actual, expected);
}

// SMB v2 packets have no size limit below the buffer size, like SMB
// packets. A packet spanning many chunks is rewritten and returned whole.
TEST_F(TraceBufferV2Test, V2Rewrite_LargeMultiChunkPacket) {
  ResetBuffer(8 * 1024 * 1024);
  auto seq = MakeV2SeqProps(1, 1);
  std::vector<uint8_t> bytes(4 * 1024 * 1024 + 2, 0);
  for (size_t i = 0; i < bytes.size(); i += 2)
    bytes[i] = 0x08;  // Repeated field 1 varints, each with value 0.
  for (size_t off = 0; off < bytes.size();) {
    size_t size = std::min<size_t>(60000, bytes.size() - off);
    const bool continues_from_prev = off > 0;
    const bool continues_on_next = off + size < bytes.size();
    protozero::ConstBytes frag{bytes.data() + off, size};
    ASSERT_TRUE(trace_buffer()->CopyChunkV2Untrusted(
        seq, &frag, 1, continues_from_prev, continues_on_next));
    off += size;
  }

  trace_buffer()->BeginRead();
  TraceBuffer::PacketSequenceProperties props{};
  uint32_t loss = 0;
  TracePacket packet;
  ASSERT_TRUE(trace_buffer()->ReadNextTracePacket(&packet, &props, &loss));
  std::string actual;
  packet.GetRawBytes(&actual);
  EXPECT_EQ(actual, std::string(bytes.begin(), bytes.end()));
  EXPECT_EQ(loss, 0u);
  EXPECT_THAT(ReadPacket(), IsEmpty());
  EXPECT_EQ(trace_buffer()->stats().oversized_packets_dropped(), 0u);
}

// ---------------------------
// Compaction tests
// ---------------------------

// All live chunks are before the write cursor, so compaction slides them left.
TEST_F(TraceBufferV2Test, Compaction_SlidesChunksBeforeWriteCursor) {
  ResetBuffer(4096);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(64 - 16, 'a')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(64 - 16, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // These chunks move in address order but must still read in sequence order.
  CreateChunk(ProducerID(1), WriterID(2), ChunkID(1))
      .AddPacket(64 - 16, 'y')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(2), ChunkID(0))
      .AddPacket(64 - 16, 'x')
      .CopyIntoTraceBuffer();
  ASSERT_EQ(192u, trace_buffer()->used_size());
  ASSERT_EQ(1u, trace_buffer()->stats().chunks_committed_out_of_order());

  trace_buffer()->MaybeCompact();
  EXPECT_EQ(128u, trace_buffer()->used_size());
  EXPECT_EQ(1u, trace_buffer()->stats().compactions());
  EXPECT_EQ(0u, trace_buffer()->stats().compactions_skipped());
  // Consumed chunks already contribute to bytes_read.
  EXPECT_EQ(0u, trace_buffer()->stats().padding_bytes_cleared());

  // Writes after compaction append at the new write cursor.
  CreateChunk(ProducerID(1), WriterID(2), ChunkID(2))
      .AddPacket(64 - 16, 'z')
      .CopyIntoTraceBuffer();
  EXPECT_EQ(192u, trace_buffer()->used_size());

  std::unique_ptr<TraceBuffer> clone = trace_buffer()->CloneReadOnly();
  ASSERT_TRUE(clone);
  for (const std::unique_ptr<TraceBuffer>* buf : {&clone, &trace_buffer_}) {
    (*buf)->BeginRead();
    for (char seed : {'x', 'y', 'z'}) {
      ASSERT_THAT(ReadPacket(*buf),
                  ElementsAre(FakePacketFragment(64 - 16, seed)));
    }
    ASSERT_THAT(ReadPacket(*buf), IsEmpty());
  }
}

// Compaction updates offsets and checksums for SMB v2 chunks just as it does
// for SMB v1 chunks.
TEST_F(TraceBufferV2Test, Compaction_SmbV2Chunks) {
  ResetBuffer(4096);
  const auto seq = MakeV2SeqProps(1, 1);
  const auto first = MakeSimpleLDPacket(1, 42);
  const auto first_frag = MakeFragView(first);
  ASSERT_TRUE(
      trace_buffer()->CopyChunkV2Untrusted(seq, &first_frag, 1, false, false));
  trace_buffer()->BeginRead();
  ASSERT_EQ(ReadPacketBytes(trace_buffer()), first);
  ASSERT_TRUE(ReadPacketBytes(trace_buffer()).empty());

  const auto last = MakeSimpleLDPacket(1, 99);
  const auto last_frag = MakeFragView(last);
  ASSERT_TRUE(
      trace_buffer()->CopyChunkV2Untrusted(seq, &last_frag, 1, false, false));
  const size_t used_before = trace_buffer()->used_size();

  trace_buffer()->MaybeCompact();
  EXPECT_EQ(1u, trace_buffer()->stats().compactions());
  EXPECT_LT(trace_buffer()->used_size(), used_before);
  trace_buffer()->BeginRead();
  EXPECT_EQ(ReadPacketBytes(trace_buffer()), last);
  EXPECT_TRUE(ReadPacketBytes(trace_buffer()).empty());
  EXPECT_TRUE(trace_buffer()->has_data());
}

TEST_F(TraceBufferV2Test, Compaction_PreservesStalledChunks) {
  ResetBuffer(128 * 1024);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(64 - 16, 'a')
      .CopyIntoTraceBuffer();

  CreateChunk(ProducerID(1), WriterID(2), ChunkID(0))
      .AddPacket(16, 'p', kChunkNeedsPatching | kContOnNextChunk)
      .ClearBytes(1, 4)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(2), ChunkID(1))
      .AddPacket(16, 'q', kContFromPrevChunk)
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(3), ChunkID(0))
      .AddPacket(50, 'f')
      .AddPacket(50, 'g')
      .AddPacket(50, 'h')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(64 - 16, 'a')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(50, 'f')));

  trace_buffer()->MaybeCompact();
  EXPECT_EQ(1u, trace_buffer()->stats().compactions());
  EXPECT_EQ(576u, trace_buffer()->used_size());
  ASSERT_TRUE(TryPatchChunkContents(ProducerID(1), WriterID(2), ChunkID(0),
                                    {{1, {{'P', 'A', 'T', 'C'}}}}));
  CreateChunk(ProducerID(1), WriterID(3), ChunkID(0))
      .AddPacket(50, 'f')
      .AddPacket(50, 'g')
      .AddPacket(50, 'h')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/true);

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(),
              ElementsAre(FakePacketFragment("PATCp01-p02-p03", 15),
                          FakePacketFragment(16, 'q')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(50, 'g')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(50, 'h')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// A scraped chunk that compaction moved can still relocate when the producer
// commits it.
TEST_F(TraceBufferV2Test, Compaction_RelocatesScrapedChunk) {
  ResetBuffer(128 * 1024);
  const auto& stats = trace_buffer()->stats();
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(64 - 16, 'a')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  while (!ReadPacket().empty()) {
  }

  // A scrape copies 'x', while 'y' is the incomplete tail.
  CreateChunk(ProducerID(1), WriterID(2), ChunkID(0))
      .AddPacket(32, 'x')
      .AddPacket(32, 'y')
      .PadTo(512)
      .CopyIntoTraceBuffer(/*chunk_complete=*/false);

  // Compaction moves the scraped copy to offset 0, and the reader consumes 'x'.
  trace_buffer()->MaybeCompact();
  ASSERT_EQ(1u, stats.compactions());
  ASSERT_EQ(512u, trace_buffer()->used_size());
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'x')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // The commit finds the fully read copy at its new offset and relocates it.
  CreateChunk(ProducerID(1), WriterID(2), ChunkID(0))
      .AddPacket(32, 'x')
      .AddPacket(32, 'y')
      .AddPacket(32, 'z')
      .CopyIntoTraceBuffer();
  EXPECT_EQ(1u, stats.chunks_relocated());
  EXPECT_EQ(0u, stats.chunks_rewritten());

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'y')));
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(32, 'z')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// Smaller write cycles release pages beyond the retained spare capacity.
TEST_F(TraceBufferV2Test, Compaction_RetainsPagesForNextWriteCycle) {
#if !PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX) && \
    !PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
  GTEST_SKIP() << "Only Linux and Android release pages deterministically";
#else
  const size_t page_size = base::GetSysPageSize();
  constexpr size_t kChunkSize = 4 * 1024;
  constexpr size_t kNumPages = 16;
  ResetBuffer(kNumPages * page_size);
  uint8_t* data = GetBufData(*trace_buffer());
  const struct {
    size_t written_pages;
    size_t resident_pages;
  } cycles[] = {
      {8, 8},    // Untouched spare pages stay nonresident.
      {16, 16},  // Retention is capped at the buffer size.
      {8, 10},   // Previously resident spare pages stay resident.
      {4, 5},    // A smaller cycle releases more pages.
      {0, 0},    // An idle cycle also releases page 0.
  };
  ChunkID chunk_id = 0;
  for (const auto& cycle : cycles) {
    SCOPED_TRACE(cycle.written_pages);
    for (size_t i = 0; i < cycle.written_pages * page_size / kChunkSize; ++i) {
      CreateChunk(ProducerID(1), WriterID(1), chunk_id++)
          .AddPacket(kChunkSize - 16, 'a')
          .CopyIntoTraceBuffer();
    }
    trace_buffer()->BeginRead();
    while (!ReadPacket().empty()) {
    }
    trace_buffer()->MaybeCompact();
    EXPECT_EQ(0u, trace_buffer()->used_size());
    for (size_t page = 0; page < kNumPages; ++page) {
      EXPECT_EQ(
          page < cycle.resident_pages,
          base::vm_test_utils::IsMapped(data + page * page_size, page_size))
          << "page " << page;
    }
  }
#endif
}

// Smaller write cycles must leave the entire unused tail zero.
TEST_F(TraceBufferV2Test, Compaction_ClearsTailAsUsedSizeShrinks) {
  ResetBuffer(128 * 1024);
  // An incomplete packet keeps the first chunk live across compactions.
  CreateChunk(ProducerID(1), WriterID(2), ChunkID(0))
      .AddPacket(64 - 16, 'b', kContOnNextChunk)
      .CopyIntoTraceBuffer();
  ChunkID chunk_id = 0;
  for (ChunkID num_chunks : {20u, 5u, 1u}) {
    SCOPED_TRACE(num_chunks);
    for (ChunkID i = 0; i < num_chunks; ++i) {
      CreateChunk(ProducerID(1), WriterID(1), chunk_id++)
          .AddPacket(4 * 1024 - 16, 'a')
          .CopyIntoTraceBuffer();
    }
    trace_buffer()->BeginRead();
    for (ChunkID i = 0; i < num_chunks; ++i) {
      ASSERT_THAT(ReadPacket(),
                  ElementsAre(FakePacketFragment(4 * 1024 - 16, 'a')));
    }
    ASSERT_THAT(ReadPacket(), IsEmpty());
    trace_buffer()->MaybeCompact();
    ASSERT_EQ(64u, trace_buffer()->used_size());
    ASSERT_TRUE(IsUnusedTailZero());
  }

  EXPECT_EQ(0u, trace_buffer()->stats().write_wrap_count());
}

// After compaction, the buffer fills and the write cursor wraps again,
// so overwrites erase writer 2's out-of-order chunks.
// The reader reports data loss on writer 3's first remaining packet.
TEST_F(TraceBufferV2Test, Compaction_OverwriteAfterCompaction) {
  ResetBuffer(128 * 1024);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(64 - 16, 'a')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(64 - 16, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
  trace_buffer()->MaybeCompact();
  ASSERT_EQ(1u, trace_buffer()->stats().compactions());

  // Writer 2's chunks arrive out of order, then writer 3 writes enough chunks
  // to wrap twice.
  CreateChunk(ProducerID(1), WriterID(2), ChunkID(1))
      .AddPacket(64 - 16, 'y')
      .CopyIntoTraceBuffer();
  CreateChunk(ProducerID(1), WriterID(2), ChunkID(0))
      .AddPacket(64 - 16, 'x')
      .CopyIntoTraceBuffer();
  constexpr ChunkID kNumChunks = 70;
  for (ChunkID chunk_id = 0; chunk_id < kNumChunks; ++chunk_id) {
    CreateChunk(ProducerID(1), WriterID(3), chunk_id)
        .AddPacket(4 * 1024 - 16, static_cast<char>('a' + chunk_id % 26))
        .CopyIntoTraceBuffer();
  }
  EXPECT_GT(trace_buffer()->stats().chunks_overwritten(), 0u);

  // All of writer 2's chunks were overwritten.
  // Writer 3's remaining chunks are in sequence order, and the reader reports
  // data loss on the first remaining packet.
  trace_buffer()->BeginRead();
  std::vector<std::vector<FakePacketFragment>> packets;
  for (;;) {
    TraceBuffer::PacketSequenceProperties props{};
    uint32_t dropped = 0;
    auto packet = ReadPacket(&props, &dropped);
    if (packet.empty())
      break;
    EXPECT_EQ(3u, props.writer_id);
    if (packets.empty()) {
      EXPECT_TRUE(dropped & DataLossReason::DATA_LOSS_OVERWRITE);
    } else {
      EXPECT_EQ(0u, dropped);
    }
    packets.push_back(std::move(packet));
  }
  ASSERT_FALSE(packets.empty());
  ASSERT_LT(packets.size(), kNumChunks);
  const size_t first_kept = kNumChunks - packets.size();
  for (size_t i = 0; i < packets.size(); ++i) {
    const char seed = static_cast<char>('a' + (first_kept + i) % 26);
    EXPECT_THAT(packets[i],
                ElementsAre(FakePacketFragment(4 * 1024 - 16, seed)));
  }
}

// After compaction empties the buffer, reads return no packets.
// Cloning and subsequent writes still work.
TEST_F(TraceBufferV2Test, Compaction_FullyDrainedBuffer) {
  ResetBuffer(128 * 1024);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(64 - 16, 'a')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(64 - 16, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());

  trace_buffer()->MaybeCompact();
  EXPECT_EQ(0u, trace_buffer()->used_size());
  EXPECT_EQ(1u, trace_buffer()->stats().compactions());
  EXPECT_TRUE(trace_buffer()->has_data());
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), IsEmpty());

  // The buffer was already empty, so this compaction also releases page 0
  // where supported.
  // The reader still finds an empty padding chunk at offset 0.
  trace_buffer()->MaybeCompact();
  EXPECT_EQ(2u, trace_buffer()->stats().compactions());
  trace_buffer()->BeginRead();
  EXPECT_THAT(ReadPacket(), IsEmpty());

  std::unique_ptr<TraceBuffer> clone = trace_buffer()->CloneReadOnly();
  ASSERT_TRUE(clone);
  EXPECT_TRUE(clone->has_data());
  clone->BeginRead();
  EXPECT_THAT(ReadPacket(clone), IsEmpty());

  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(64 - 16, 'b')
      .CopyIntoTraceBuffer();
  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(64 - 16, 'b')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
}

// -----------------------------------
// TraceBufferV3 staging support tests
// -----------------------------------

TEST_F(TraceBufferV2Test, Staging_WriteWouldWrapOrOverwrite) {
  for (auto policy : {TraceBuffer::kOverwrite, TraceBuffer::kDiscard}) {
    SCOPED_TRACE(policy);
    ResetBuffer(4096, policy);
    // Each chunk also needs 16 bytes for its header.
    EXPECT_FALSE(WriteWouldWrapOrOverwrite(4096 - 16));
    EXPECT_TRUE(WriteWouldWrapOrOverwrite(4096 - 15));

    CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
        .AddPacket(2048 - 16, 'a')
        .CopyIntoTraceBuffer();
    EXPECT_FALSE(WriteWouldWrapOrOverwrite(2048 - 16));
    EXPECT_TRUE(WriteWouldWrapOrOverwrite(2048 - 15));
  }

  // After wrapping, any kOverwrite write would replace an older chunk.
  ResetBuffer(4096);
  for (ChunkID id = 0; id < 3; ++id) {
    CreateChunk(ProducerID(1), WriterID(1), id)
        .AddPacket(2048 - 16, 'a')
        .CopyIntoTraceBuffer();
  }
  EXPECT_TRUE(WriteWouldWrapOrOverwrite(0));
}

TEST_F(TraceBufferV2Test, Staging_CompactionKeepsWritesStopped) {
  ResetBuffer(4096, TraceBuffer::kDiscard);
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
      .AddPacket(4096 - 16, 'a')
      .CopyIntoTraceBuffer();

  // This write exceeds the tail, so kDiscard stops intake.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
      .AddPacket(16, 'b')
      .CopyIntoTraceBuffer();
  ASSERT_EQ(trace_buffer()->stats().chunks_discarded(), 1u);

  trace_buffer()->BeginRead();
  ASSERT_THAT(ReadPacket(), ElementsAre(FakePacketFragment(4096 - 16, 'a')));
  ASSERT_THAT(ReadPacket(), IsEmpty());
  trace_buffer()->MaybeCompact();
  ASSERT_EQ(trace_buffer()->used_size(), 0u);

  // Compaction reclaimed all space, but intake must remain stopped.
  CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
      .AddPacket(16, 'c')
      .CopyIntoTraceBuffer();
  EXPECT_EQ(trace_buffer()->stats().chunks_discarded(), 2u);
  EXPECT_EQ(trace_buffer()->stats().bytes_written(), 4096u);
  trace_buffer()->BeginRead();
  EXPECT_THAT(ReadPacket(), IsEmpty());
}

// ----------------
// Overwrite tests
// ----------------

// An orphan continuation is the first fragment of the chunk, so it is still
// detected when fast-forwarding over the packets that follow it.
TEST_F(TraceBufferV2Test, Overwrite_OrphanContinuationThenPackets) {
  for (bool with_protovm : {false, true}) {
    SCOPED_TRACE(with_protovm);
    ResetBufferForOverwrite(with_protovm);
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
        .AddPacket(48, 'a', kContFromPrevChunk)
        .AddPacket(48, 'b')
        .AddPacket(48, 'c')
        .CopyIntoTraceBuffer();
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
        .AddPacket(48, 'd')
        .CopyIntoTraceBuffer();

    WrapAndOverwrite(160);
    EXPECT_EQ(trace_buffer()->stats().chunks_overwritten(), 1u);
    EXPECT_EQ(trace_buffer()->stats().bytes_overwritten(), 160u);

    auto packets = ReadAllPacketsFor(ProducerID(1));
    ASSERT_EQ(packets.size(), 1u);
    EXPECT_THAT(packets[0].frags, ElementsAre(FakePacketFragment(48, 'd')));
    EXPECT_EQ(
        packets[0].loss,
        static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                              DataLossReason::DATA_LOSS_ORPHAN_CONTINUATION |
                              DataLossReason::DATA_LOSS_OVERWRITE));
  }
}

// The fast-forward skips the kFragBegin of the last packet, but the readahead
// must still consume its continuations from the next chunks.
TEST_F(TraceBufferV2Test, Overwrite_ReadsAheadLastFragmentedPacket) {
  for (bool with_protovm : {false, true}) {
    SCOPED_TRACE(with_protovm);
    ResetBufferForOverwrite(with_protovm);
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
        .AddPacket(48, 'x')
        .AddPacket(448, 'a', kContOnNextChunk)
        .CopyIntoTraceBuffer();
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
        .AddPacket(48, 'b', kContFromPrevChunk | kContOnNextChunk)
        .CopyIntoTraceBuffer();
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
        .AddPacket(48, 'c', kContFromPrevChunk)
        .AddPacket(48, 'd')
        .CopyIntoTraceBuffer();

    WrapAndOverwrite(512);
    EXPECT_EQ(trace_buffer()->stats().chunks_overwritten(), 2u);
    EXPECT_EQ(trace_buffer()->stats().bytes_overwritten(), 512u + 64u);
    EXPECT_EQ(trace_buffer()->stats().readaheads_succeeded(), 1u);
    EXPECT_EQ(trace_buffer()->stats().readaheads_failed(), 0u);

    auto packets = ReadAllPacketsFor(ProducerID(1));
    ASSERT_EQ(packets.size(), 1u);
    EXPECT_THAT(packets[0].frags, ElementsAre(FakePacketFragment(48, 'd')));
    EXPECT_EQ(packets[0].loss,
              static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                                    DataLossReason::DATA_LOSS_OVERWRITE));
  }
}

TEST_F(TraceBufferV2Test, Overwrite_ReassemblyBlockedByNeedsPatch) {
  for (bool with_protovm : {false, true}) {
    SCOPED_TRACE(with_protovm);
    ResetBufferForOverwrite(with_protovm);
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
        .AddPacket(48, 'x')
        .AddPacket(48, 'a', kContOnNextChunk)
        .CopyIntoTraceBuffer();
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
        .SetFlags(kChunkNeedsPatching)
        .AddPacket(48, 'b', kContFromPrevChunk)
        .CopyIntoTraceBuffer();
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(2))
        .AddPacket(48, 'c')
        .CopyIntoTraceBuffer();

    WrapAndOverwrite(112);
    EXPECT_EQ(trace_buffer()->stats().chunks_overwritten(), 1u);
    EXPECT_EQ(trace_buffer()->stats().bytes_overwritten(), 112u);
    EXPECT_EQ(trace_buffer()->stats().readaheads_succeeded(), 0u);
    EXPECT_EQ(trace_buffer()->stats().readaheads_failed(), 1u);

    auto packets = ReadAllPacketsFor(ProducerID(1));
    ASSERT_EQ(packets.size(), 1u);
    EXPECT_THAT(packets[0].frags, ElementsAre(FakePacketFragment(48, 'c')));
    EXPECT_EQ(
        packets[0].loss,
        static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                              DataLossReason::DATA_LOSS_OVERWRITE |
                              DataLossReason::DATA_LOSS_ORPHAN_CONTINUATION));
  }
}

TEST_F(TraceBufferV2Test, Overwrite_WriterAbortAtChunkEnd) {
  for (bool with_protovm : {false, true}) {
    SCOPED_TRACE(with_protovm);
    ResetBufferForOverwrite(with_protovm);
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
        .AddPacket(48, 'a')
        .AddPacket(48, 'b')
        .AddPacket({0xff, 0xff, 0xff, 0x7f})
        .CopyIntoTraceBuffer();
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
        .AddPacket(48, 'c')
        .CopyIntoTraceBuffer();

    WrapAndOverwrite(112);
    EXPECT_EQ(trace_buffer()->stats().chunks_overwritten(), 1u);
    EXPECT_EQ(trace_buffer()->stats().bytes_overwritten(), 112u);

    auto packets = ReadAllPacketsFor(ProducerID(1));
    ASSERT_EQ(packets.size(), 1u);
    EXPECT_THAT(packets[0].frags, ElementsAre(FakePacketFragment(48, 'c')));
    EXPECT_EQ(packets[0].loss,
              static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                                    DataLossReason::DATA_LOSS_OVERWRITE |
                                    DataLossReason::DATA_LOSS_WRITER_ABORT));
  }
}

// One of the two differences between the two cases. The fast-forward can't
// tell whether the fragments it skips contain only empty packets, so it
// reports DATA_LOSS_OVERWRITE anyways. The first fragment of the chunk is
// still parsed, so a chunk with a single empty packet doesn't report it.
TEST_F(TraceBufferV2Test, Overwrite_EmptyPackets) {
  for (bool with_protovm : {false, true}) {
    SCOPED_TRACE(with_protovm);
    ResetBufferForOverwrite(with_protovm);
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
        .AddPacket({0x00})
        .CopyIntoTraceBuffer();
    CreateChunk(ProducerID(1), WriterID(2), ChunkID(0))
        .AddPacket({0x00})
        .AddPacket({0x00})
        .CopyIntoTraceBuffer();
    ASSERT_EQ(4096u - size_to_end(), 64u);
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
        .AddPacket(48, 'a')
        .CopyIntoTraceBuffer();
    CreateChunk(ProducerID(1), WriterID(2), ChunkID(1))
        .AddPacket(48, 'b')
        .CopyIntoTraceBuffer();

    WrapAndOverwrite(64);
    EXPECT_EQ(trace_buffer()->stats().chunks_overwritten(), 2u);

    std::vector<RecordedPacket> packets = ReadAllPacketsFor(ProducerID(1));
    ASSERT_EQ(packets.size(), 2u);
    EXPECT_THAT(packets[0].frags, ElementsAre(FakePacketFragment(48, 'a')));
    EXPECT_EQ(packets[0].loss, 0u);
    EXPECT_THAT(packets[1].frags, ElementsAre(FakePacketFragment(48, 'b')));
    EXPECT_EQ(packets[1].loss,
              with_protovm
                  ? 0u
                  : static_cast<uint32_t>(DataLossReason::DATA_LOSS_PRESENT |
                                          DataLossReason::DATA_LOSS_OVERWRITE));
  }
}

// The other difference between the two cases. A malicious producer can
// corrupt a fragment header with a patch. Parsing the packets one by one
// detects it, and leaves the chunk out of the overwrite stats because it
// can't consume its payload. The fast-forward doesn't look at the fragments
// after the first one, so it consumes the chunk as usual.
TEST_F(TraceBufferV2Test, Overwrite_CorruptedFragmentAfterFirst) {
  for (bool with_protovm : {false, true}) {
    SCOPED_TRACE(with_protovm);
    ResetBufferForOverwrite(with_protovm);
    SuppressClientDchecksForTesting();
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(0))
        .AddPacket(48, 'a')
        .AddPacket(48, 'b')
        .AddPacket(48, 'c')
        .CopyIntoTraceBuffer();
    CreateChunk(ProducerID(1), WriterID(1), ChunkID(1))
        .AddPacket(48, 'd')
        .CopyIntoTraceBuffer();
    // Overwrite the header of 'b' with an unterminated varint.
    ASSERT_TRUE(TryPatchChunkContents(ProducerID(1), WriterID(1), ChunkID(0),
                                      {{48, {{0xff, 0xff, 0xff, 0xff}}}}));

    WrapAndOverwrite(160);
    EXPECT_EQ(trace_buffer()->stats().chunks_overwritten(),
              with_protovm ? 0u : 1u);
    EXPECT_EQ(trace_buffer()->stats().bytes_overwritten(),
              with_protovm ? 0u : 160u);

    auto packets = ReadAllPacketsFor(ProducerID(1));
    ASSERT_EQ(packets.size(), 1u);
    EXPECT_THAT(packets[0].frags, ElementsAre(FakePacketFragment(48, 'd')));
    uint32_t expected_loss =
        DataLossReason::DATA_LOSS_PRESENT | DataLossReason::DATA_LOSS_OVERWRITE;
    if (with_protovm)
      expected_loss |= DataLossReason::DATA_LOSS_CHUNK_CORRUPTED;
    EXPECT_EQ(packets[0].loss, expected_loss);
  }
}

}  // namespace perfetto
