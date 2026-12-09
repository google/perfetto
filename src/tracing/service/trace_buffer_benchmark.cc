// Copyright (C) 2025 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <benchmark/benchmark.h>

#include <cstring>
#include <memory>
#include <optional>
#include <random>
#include <vector>

#include "perfetto/base/build_config.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/time.h"
#include "perfetto/ext/tracing/core/client_identity.h"
#include "perfetto/ext/tracing/core/shared_memory_abi.h"
#include "perfetto/ext/tracing/core/slice.h"
#include "perfetto/ext/tracing/core/trace_packet.h"
#include "perfetto/protozero/root_message.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "perfetto/protozero/scattered_stream_writer.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"
#include "protos/perfetto/trace/track_event/debug_annotation.pbzero.h"
#include "protos/perfetto/trace/track_event/track_event.pbzero.h"
#include "src/tracing/core/in_process_shared_memory.h"
#include "src/tracing/service/proto_group_rewriter.h"
#include "src/tracing/service/trace_buffer.h"
#include "src/tracing/service/trace_buffer_v1.h"
#include "src/tracing/service/trace_buffer_v2.h"
#if PERFETTO_BUILDFLAG(PERFETTO_ZSTD)
#include "src/tracing/service/trace_buffer_v3.h"
#include "src/tracing/service/zstd_frame_codec.h"
#endif
#include "src/tracing/test/fake_packet.h"
#include "src/tracing/v2/producer_ring_buffer_arbiter.h"
#include "src/tracing/v2/shared_ring_buffer.h"
#include "src/tracing/v2/shared_ring_buffer_abi.h"
#include "src/tracing/v2/shared_ring_buffer_reader.h"
#include "src/tracing/v2/shared_ring_buffer_writer.h"

namespace perfetto {
namespace {

constexpr size_t kChunkSize = 4096;

bool IsBenchmarkFunctionalOnly() {
  return getenv("BENCHMARK_FUNCTIONAL_TEST_ONLY") != nullptr;
}

static void BmArgs(benchmark::internal::Benchmark* b) {
  if (IsBenchmarkFunctionalOnly()) {
    b->Iterations(1);
  }
}

// Pre-generated chunk data to avoid measuring chunk generation time
struct ChunkTemplate {
  std::vector<uint8_t> data;
  uint16_t num_fragments;
  uint8_t flags;
};

// Generate a set of chunk templates with variable packet sizes
std::vector<ChunkTemplate> GenerateChunkTemplates(size_t num_templates) {
  std::vector<ChunkTemplate> templates;
  templates.reserve(num_templates);
  std::minstd_rand rnd(42);

  for (size_t i = 0; i < num_templates; ++i) {
    ChunkTemplate tmpl;
    tmpl.flags = 0;
    tmpl.num_fragments = 0;

    // Generate 5-15 packets per chunk with variable sizes
    size_t num_packets = 5 + (rnd() % 11);
    size_t bytes_used = 0;
    const size_t max_chunk_payload = kChunkSize - 16;  // Minus chunk header

    for (size_t p = 0; p < num_packets && bytes_used < max_chunk_payload - 50;
         ++p) {
      // Packet sizes between 50 and 500 bytes
      size_t packet_size = 50 + (rnd() % 451);
      if (bytes_used + packet_size > max_chunk_payload) {
        packet_size = max_chunk_payload - bytes_used;
      }
      if (packet_size < 10)
        break;

      char seed = static_cast<char>('a' + (i % 26));
      FakePacketFragment frag(packet_size, seed);
      frag.CopyInto(&tmpl.data);
      tmpl.num_fragments++;
      bytes_used += packet_size;
    }

    templates.push_back(std::move(tmpl));
  }

  return templates;
}

// Benchmark 1a: Write performance - Single writer
template <typename BufferType>
static void BM_TraceBuffer_WR_SingleWriter(benchmark::State& state) {
  constexpr size_t kBufferSize = 64 * 1024 * 1024;
  auto chunk_templates = GenerateChunkTemplates(100);

  auto buffer = BufferType::Create(kBufferSize);
  PERFETTO_CHECK(buffer);
  ClientIdentity client_identity(1000, 100);
  ChunkID chunk_id = 0;
  size_t template_idx = 0;
  size_t total_bytes_written = 0;

  for (auto _ : state) {
    size_t bytes_written = 0;
    while (bytes_written < kBufferSize) {
      const auto& tmpl = chunk_templates[template_idx % chunk_templates.size()];
      ++template_idx;
      benchmark::DoNotOptimize(tmpl.data.data());
      buffer->CopyChunkUntrusted(ProducerID(1), client_identity, WriterID(1),
                                 chunk_id++, tmpl.num_fragments, tmpl.flags,
                                 /*chunk_complete=*/true, tmpl.data.data(),
                                 tmpl.data.size());
      bytes_written += kChunkSize;
    }
    total_bytes_written += bytes_written;
  }

  TraceStats::BufferStats stats = buffer->stats();
  benchmark::DoNotOptimize(buffer);
  state.SetBytesProcessed(static_cast<int64_t>(total_bytes_written));
}

// Benchmark 1b: Write performance - Multiple writers
template <typename BufferType>
static void BM_TraceBuffer_WR_MultipleWriters(benchmark::State& state) {
  constexpr size_t kBufferSize = 64 * 1024 * 1024;
  constexpr size_t kNumWriters = 1000;

  // Pre-generate chunk templates OUTSIDE the benchmark loop
  auto chunk_templates = GenerateChunkTemplates(100);

  // Pre-generate client identities
  std::vector<ClientIdentity> client_identities;
  client_identities.reserve(kNumWriters);
  for (size_t i = 0; i < kNumWriters; ++i) {
    client_identities.emplace_back(1000 + i, 100 + i);
  }
  auto buffer = BufferType::Create(kBufferSize);
  PERFETTO_CHECK(buffer);
  size_t total_bytes_written = 0;
  size_t template_idx = 0;
  std::vector<ChunkID> chunk_ids(kNumWriters, 0);

  for (auto _ : state) {
    size_t bytes_written = 0;
    size_t writer_idx = 0;

    while (bytes_written < kBufferSize) {
      ProducerID producer_id = (writer_idx % kNumWriters) + 1;
      WriterID writer_id = (writer_idx % kNumWriters) + 1;
      const auto& tmpl = chunk_templates[template_idx % chunk_templates.size()];

      buffer->CopyChunkUntrusted(
          producer_id, client_identities[writer_idx % kNumWriters], writer_id,
          chunk_ids[writer_idx % kNumWriters]++, tmpl.num_fragments, tmpl.flags,
          /*chunk_complete=*/true, tmpl.data.data(), tmpl.data.size());

      bytes_written += kChunkSize;
      writer_idx++;
      template_idx++;
    }
    total_bytes_written += bytes_written;
  }

  state.SetBytesProcessed(static_cast<int64_t>(total_bytes_written));
}

// Benchmark 2: Read performance with mixed standalone and fragmented packets
template <typename BufferType>
static void BM_TraceBuffer_RD(benchmark::State& state) {
  constexpr size_t kBufferSize = 128 * 1024 * 1024;

  // Pre-generate chunk templates with fragmented packets OUTSIDE the loop
  // auto chunk_templates = GenerateFragmentedChunkTemplates();
  auto chunk_templates = GenerateChunkTemplates(100);

  ClientIdentity client_identity(1000, 100);

  size_t total_bytes_read = 0;

  for (auto _ : state) {
    // Pause timing while we populate the buffer (setup phase)
    // We cannot populate the buffer outside, because read is consuming, and
    // after the first read we'd just return an empty buffer.
    state.PauseTiming();

    // Create and populate the buffer for this iteration
    auto buffer = BufferType::Create(kBufferSize);
    PERFETTO_CHECK(buffer);

    ChunkID chunk_id = 0;
    size_t bytes_written = 0;
    size_t template_idx = 0;

    while (bytes_written < kBufferSize - kChunkSize) {
      const auto& tmpl = chunk_templates[template_idx % chunk_templates.size()];

      buffer->CopyChunkUntrusted(ProducerID(1), client_identity, WriterID(1),
                                 chunk_id++, tmpl.num_fragments, tmpl.flags,
                                 /*chunk_complete=*/true, tmpl.data.data(),
                                 tmpl.data.size());

      bytes_written += kChunkSize;
      template_idx++;
    }

    // Resume timing for the actual read benchmark
    state.ResumeTiming();

    // Now benchmark reading
    TraceBuffer::PacketSequenceProperties seq_props;
    uint32_t packet_dropped;
    size_t bytes_read = 0;

    buffer->BeginRead();
    for (;;) {
      TracePacket packet;
      if (!buffer->ReadNextTracePacket(&packet, &seq_props, &packet_dropped)) {
        break;
      }
      for (const auto& slice : packet.slices()) {
        bytes_read += slice.size;
      }
    }

    total_bytes_read += bytes_read;
  }

  state.SetBytesProcessed(static_cast<int64_t>(total_bytes_read));
}

// Benchmark 3: Patching performance
template <typename BufferType>
static void BM_TraceBuffer_Patch(benchmark::State& state) {
  const size_t kBufferSize = 16 * 1024 * 1024;
  const int patch_distance = static_cast<int>(state.range(0));

  auto chunk_templates = GenerateChunkTemplates(10);
  ClientIdentity client_identity(1000, 100);

  auto buffer = BufferType::Create(kBufferSize);
  PERFETTO_CHECK(buffer);

  ChunkID chunk_id = 0;
  size_t bytes_written = 0;
  size_t template_idx = 0;
  std::vector<ChunkID> written_chunk_ids;
  while (bytes_written < kBufferSize) {
    const auto& tmpl = chunk_templates[template_idx % chunk_templates.size()];
    buffer->CopyChunkUntrusted(ProducerID(1), client_identity, WriterID(1),
                               chunk_id, tmpl.num_fragments, tmpl.flags,
                               /*chunk_complete=*/true, tmpl.data.data(),
                               tmpl.data.size());
    written_chunk_ids.push_back(chunk_id);
    chunk_id++;
    bytes_written += kChunkSize;
    template_idx++;
  }

  ChunkID target_id = 0;
  if (patch_distance == -1) {
    target_id = written_chunk_ids.back() + 1;  // non-existent
  } else {
    target_id = written_chunk_ids[written_chunk_ids.size() - 1 -
                                  static_cast<size_t>(patch_distance)];
  }

  TraceBuffer::Patch patch{10, {1, 2, 3, 4}};  // dummy

  for (auto _ : state) {
    bool res = buffer->TryPatchChunkContents(ProducerID(1), WriterID(1),
                                             target_id, &patch, 1,
                                             /*other_patches_pending=*/false);
    benchmark::DoNotOptimize(res);
  }
}

// Instantiate benchmarks for both V1 and V2

// Write benchmarks - Single writer
BENCHMARK_TEMPLATE(BM_TraceBuffer_WR_SingleWriter, TraceBufferV1)
    ->Apply(BmArgs);
BENCHMARK_TEMPLATE(BM_TraceBuffer_WR_SingleWriter, TraceBufferV2)
    ->Apply(BmArgs);

// Write benchmarks - Multiple writers
BENCHMARK_TEMPLATE(BM_TraceBuffer_WR_MultipleWriters, TraceBufferV1)
    ->Apply(BmArgs);
BENCHMARK_TEMPLATE(BM_TraceBuffer_WR_MultipleWriters, TraceBufferV2)
    ->Apply(BmArgs);

// Read benchmarks
BENCHMARK_TEMPLATE(BM_TraceBuffer_RD, TraceBufferV1)->Apply(BmArgs);
BENCHMARK_TEMPLATE(BM_TraceBuffer_RD, TraceBufferV2)->Apply(BmArgs);

// Patch benchmarks
BENCHMARK_TEMPLATE(BM_TraceBuffer_Patch, TraceBufferV1)
    ->Arg(0)   // patch last chunk
    ->Arg(10)  // patch 10-th chunk (from the back)
    ->Arg(-1)  // patch non-existent chunk
    ->Apply(BmArgs);
BENCHMARK_TEMPLATE(BM_TraceBuffer_Patch, TraceBufferV2)
    ->Arg(0)   // patch last chunk
    ->Arg(10)  // patch 10-th chunk (from the back)
    ->Arg(-1)  // patch non-existent chunk
    ->Apply(BmArgs);

// ---------------------------------------------------------------------------
// Tracing v2 ring buffer, ProtoGroupRewriter, and TraceBufferV2/V3 v2 path
// benchmarks.
// ---------------------------------------------------------------------------

std::vector<uint8_t> MakeProtoGroupTrackEvent(uint64_t ts,
                                              uint32_t seq,
                                              bool large) {
  protozero::ScatteredHeapBuffer shb;
  protozero::ScatteredStreamWriter sw(&shb);
  shb.set_writer(&sw);
  protozero::RootMessage<protos::pbzero::TracePacket> packet;
  packet.Reset(&sw, protozero::Message::Encoding::kProtoGroup);
  packet.set_timestamp(ts);
  auto* te = packet.set_track_event();
  te->set_type(protos::pbzero::TrackEvent::TYPE_SLICE_BEGIN);
  te->set_name("RenderFrame");
  te->add_categories("gfx");
  {
    auto* da = te->add_debug_annotations();
    da->set_name("frame_id");
    da->set_int_value(seq);
  }
  if (large) {
    for (int i = 0; i < 4; ++i) {
      auto* da = te->add_debug_annotations();
      da->set_name("layer_descriptor");
      da->set_string_value("SurfaceView[com.android.systemui/MainActivity]#0");
    }
  }
  packet.Finalize();
  return shb.StitchSlices();
}

struct CountingRingReaderDelegate
    : public tracing_v2::SharedRingBufferReader::Delegate {
  void OnChunkRead(
      const tracing_v2::SharedRingBufferReader::ChunkContents& chunk) override {
    chunks += 1;
    fragments += chunk.num_fragments;
    for (uint32_t i = 0; i < chunk.num_fragments; ++i) {
      bytes += chunk.fragments[i].size;
    }
  }
  void OnDataLoss(WriterID) override { data_losses += 1; }

  size_t chunks = 0;
  size_t fragments = 0;
  size_t bytes = 0;
  size_t data_losses = 0;
};

static void BM_SharedRingBuffer_WriteBurst(benchmark::State& state) {
  constexpr uint32_t kNumChunks = 256;
  constexpr uint32_t kRingChunkSize = 4096;
  constexpr uint32_t kPacketSize = 64;
  constexpr uint32_t kPacketsPerBatch = 4096;

  const size_t total_size = sizeof(tracing_v2::RingBufferHeader) +
                            size_t{kNumChunks} * kRingChunkSize;
  std::shared_ptr<SharedMemory> shmem(
      InProcessSharedMemory::Create(total_size));
  auto arbiter = tracing_v2::ProducerRingBufferArbiter::CreateForTesting(
      shmem, kRingChunkSize);
  PERFETTO_CHECK(arbiter);

  tracing_v2::SharedRingBufferWriter writer(arbiter.get(), WriterID(1),
                                            BufferID(0));
  CountingRingReaderDelegate delegate;
  tracing_v2::SharedRingBufferReader reader(arbiter->ring_buffer(), &delegate);

  std::vector<uint8_t> payload(kPacketSize, 0x5a);
  size_t total_packets = 0;
  size_t total_bytes = 0;

  for (auto _ : state) {
    for (uint32_t i = 0; i < kPacketsPerBatch; ++i) {
      auto range = writer.BeginFragment(kPacketSize,
                                        /*continues_from_prev=*/false);
      PERFETTO_CHECK(
          range.result ==
          tracing_v2::SharedRingBufferWriter::BeginFragmentResult::kSuccess);
      std::memcpy(range.begin, payload.data(), kPacketSize);
      auto end_res = writer.EndFragment(kPacketSize,
                                        /*continues_on_next=*/false);
      PERFETTO_CHECK(
          end_res ==
          tracing_v2::SharedRingBufferWriter::EndFragmentResult::kSuccess);
    }
    total_packets += kPacketsPerBatch;
    total_bytes += size_t{kPacketsPerBatch} * kPacketSize;

    state.PauseTiming();
    writer.FinishCurrentChunk();
    reader.Drain(kNumChunks);
    state.ResumeTiming();
  }

  state.SetItemsProcessed(static_cast<int64_t>(total_packets));
  state.SetBytesProcessed(static_cast<int64_t>(total_bytes));
}
BENCHMARK(BM_SharedRingBuffer_WriteBurst)->Apply(BmArgs);

static void BM_SharedRingBuffer_Drain(benchmark::State& state) {
  constexpr uint32_t kNumChunks = 256;
  constexpr uint32_t kRingChunkSize = 4096;
  constexpr uint32_t kPacketSize = 64;
  constexpr uint32_t kPacketsPerFill = 8192;

  const size_t total_size = sizeof(tracing_v2::RingBufferHeader) +
                            size_t{kNumChunks} * kRingChunkSize;
  std::shared_ptr<SharedMemory> shmem(
      InProcessSharedMemory::Create(total_size));
  auto arbiter = tracing_v2::ProducerRingBufferArbiter::CreateForTesting(
      shmem, kRingChunkSize);
  PERFETTO_CHECK(arbiter);

  tracing_v2::SharedRingBufferWriter writer(arbiter.get(), WriterID(1),
                                            BufferID(0));
  CountingRingReaderDelegate delegate;
  tracing_v2::SharedRingBufferReader reader(arbiter->ring_buffer(), &delegate);

  std::vector<uint8_t> payload(kPacketSize, 0x3c);

  for (auto _ : state) {
    state.PauseTiming();
    for (uint32_t i = 0; i < kPacketsPerFill; ++i) {
      auto range = writer.BeginFragment(kPacketSize,
                                        /*continues_from_prev=*/false);
      PERFETTO_CHECK(
          range.result ==
          tracing_v2::SharedRingBufferWriter::BeginFragmentResult::kSuccess);
      std::memcpy(range.begin, payload.data(), kPacketSize);
      auto end_res = writer.EndFragment(kPacketSize,
                                        /*continues_on_next=*/false);
      PERFETTO_CHECK(
          end_res ==
          tracing_v2::SharedRingBufferWriter::EndFragmentResult::kSuccess);
    }
    writer.FinishCurrentChunk();
    state.ResumeTiming();

    auto drain_res = reader.Drain(kNumChunks);
    PERFETTO_CHECK(drain_res.last_result ==
                   tracing_v2::SharedRingBufferReader::ConsumeResult::kNoData);
    benchmark::DoNotOptimize(delegate.bytes);
  }

  state.SetItemsProcessed(static_cast<int64_t>(delegate.fragments));
  state.SetBytesProcessed(static_cast<int64_t>(delegate.bytes));
}
BENCHMARK(BM_SharedRingBuffer_Drain)->Apply(BmArgs);

static void BM_ProtoGroupRewriter(benchmark::State& state, bool large) {
  constexpr size_t kNumPackets = 16;
  std::vector<std::vector<uint8_t>> packets;
  packets.reserve(kNumPackets);
  for (size_t i = 0; i < kNumPackets; ++i) {
    packets.push_back(MakeProtoGroupTrackEvent(
        1000000 + i * 1000, static_cast<uint32_t>(i), large));
  }

  tracing_v2::ProtoGroupRewriter rewriter;
  size_t idx = 0;
  size_t total_bytes = 0;
  for (auto _ : state) {
    const auto& pkt = packets[idx++ % kNumPackets];
    Slices input;
    input.emplace_back(pkt.data(), pkt.size());
    std::optional<Slice> out;
    auto res = rewriter.Rewrite(input, &out);
    PERFETTO_CHECK(res == tracing_v2::RewriteResult::kRewritten);
    benchmark::DoNotOptimize(out->start);
    total_bytes += out->size;
  }
  state.SetBytesProcessed(static_cast<int64_t>(total_bytes));
}

static void BM_ProtoGroupRewriter_SmallNested(benchmark::State& state) {
  BM_ProtoGroupRewriter(state, /*large=*/false);
}
BENCHMARK(BM_ProtoGroupRewriter_SmallNested)->Apply(BmArgs);

static void BM_ProtoGroupRewriter_LargeNested(benchmark::State& state) {
  BM_ProtoGroupRewriter(state, /*large=*/true);
}
BENCHMARK(BM_ProtoGroupRewriter_LargeNested)->Apply(BmArgs);

struct V2BatchData {
  std::vector<std::vector<uint8_t>> packets;
  std::vector<protozero::ConstBytes> fragments;
  size_t batch_bytes = 0;
};

V2BatchData MakeV2BatchData(size_t fragments_per_batch, bool large) {
  V2BatchData batch;
  batch.packets.reserve(fragments_per_batch);
  batch.fragments.reserve(fragments_per_batch);
  for (size_t i = 0; i < fragments_per_batch; ++i) {
    batch.packets.push_back(MakeProtoGroupTrackEvent(
        1000000 + i * 100, static_cast<uint32_t>(i), large));
    batch.batch_bytes += batch.packets.back().size();
  }
  for (const auto& pkt : batch.packets) {
    batch.fragments.push_back({pkt.data(), pkt.size()});
  }
  return batch;
}

static void BM_TraceBufferV2_CopyV2ReadCompact(benchmark::State& state) {
  constexpr size_t kBufferSize = 4 * 1024 * 1024;
  constexpr size_t kChunksPerIter = 256;
  constexpr size_t kFragmentsPerChunk = 64;

  auto batch = MakeV2BatchData(kFragmentsPerChunk, /*large=*/false);
  auto buffer = TraceBufferV2::Create(kBufferSize);
  PERFETTO_CHECK(buffer);

  TraceBuffer::PacketSequenceProperties seq{
      ProducerID(1), ClientIdentity(1000, 100), WriterID(1)};
  TraceBuffer::PacketSequenceProperties out_seq{};
  uint32_t packet_dropped = 0;
  size_t total_bytes = 0;

  for (auto _ : state) {
    for (size_t c = 0; c < kChunksPerIter; ++c) {
      bool ok = buffer->CopyChunkV2Untrusted(
          seq, batch.fragments.data(), batch.fragments.size(),
          /*first_continues_from_prev=*/false,
          /*last_continues_on_next=*/false);
      PERFETTO_CHECK(ok);
    }

    buffer->BeginRead();
    for (;;) {
      TracePacket packet;
      if (!buffer->ReadNextTracePacket(&packet, &out_seq, &packet_dropped)) {
        break;
      }
      for (const auto& slice : packet.slices()) {
        total_bytes += slice.size;
      }
    }
    buffer->MaybeCompact();
  }

  state.SetBytesProcessed(static_cast<int64_t>(total_bytes));
}
BENCHMARK(BM_TraceBufferV2_CopyV2ReadCompact)->Apply(BmArgs);

#if PERFETTO_BUILDFLAG(PERFETTO_ZSTD)
static void BM_TraceBufferV3_V2BundleOnly(benchmark::State& state) {
  constexpr size_t kBufferSize = 8 * 1024 * 1024;
  constexpr size_t kFragmentsPerChunk = 64;

  auto batch = MakeV2BatchData(kFragmentsPerChunk, /*large=*/false);
  const size_t chunks_per_bundle =
      (TraceBufferV3::kMaxBundleTargetSize / batch.batch_bytes) + 2;

  auto codec =
      std::make_shared<ZstdFrameCodec>(TraceBufferV3::kMaxBundleTargetSize);
  auto buffer = TraceBufferV3::Create(kBufferSize, TraceBuffer::kOverwrite,
                                      codec, /*max_retention_ms=*/0);
  PERFETTO_CHECK(buffer);

  TraceBuffer::PacketSequenceProperties seq{
      ProducerID(1), ClientIdentity(1000, 100), WriterID(1)};
  size_t total_bytes = 0;

  for (auto _ : state) {
    for (size_t c = 0; c < chunks_per_bundle; ++c) {
      bool ok = buffer->CopyChunkV2Untrusted(
          seq, batch.fragments.data(), batch.fragments.size(),
          /*first_continues_from_prev=*/false,
          /*last_continues_on_next=*/false);
      PERFETTO_CHECK(ok);
      total_bytes += batch.batch_bytes;
    }
    buffer->OnWriteCheckpoint();
  }

  state.SetBytesProcessed(static_cast<int64_t>(total_bytes));
}
BENCHMARK(BM_TraceBufferV3_V2BundleOnly)->Apply(BmArgs);

static void BM_TraceBufferV3_V2BundleAndRead(benchmark::State& state) {
  constexpr size_t kBufferSize = 8 * 1024 * 1024;
  constexpr size_t kFragmentsPerChunk = 64;

  auto batch = MakeV2BatchData(kFragmentsPerChunk, /*large=*/false);
  const size_t chunks_per_bundle =
      (TraceBufferV3::kMaxBundleTargetSize / batch.batch_bytes) + 2;

  auto codec =
      std::make_shared<ZstdFrameCodec>(TraceBufferV3::kMaxBundleTargetSize);
  auto buffer = TraceBufferV3::Create(kBufferSize, TraceBuffer::kOverwrite,
                                      codec, /*max_retention_ms=*/0);
  PERFETTO_CHECK(buffer);

  TraceBuffer::PacketSequenceProperties seq{
      ProducerID(1), ClientIdentity(1000, 100), WriterID(1)};
  TraceBuffer::PacketSequenceProperties out_seq{};
  uint32_t packet_dropped = 0;
  size_t total_bytes = 0;

  for (auto _ : state) {
    for (size_t c = 0; c < chunks_per_bundle; ++c) {
      bool ok = buffer->CopyChunkV2Untrusted(
          seq, batch.fragments.data(), batch.fragments.size(),
          /*first_continues_from_prev=*/false,
          /*last_continues_on_next=*/false);
      PERFETTO_CHECK(ok);
    }
    buffer->OnWriteCheckpoint();

    buffer->BeginRead();
    for (;;) {
      TracePacket packet;
      if (!buffer->ReadNextTracePacket(&packet, &out_seq, &packet_dropped)) {
        break;
      }
      for (const auto& slice : packet.slices()) {
        total_bytes += slice.size;
      }
    }
    buffer->MaybeCompact();
  }

  state.SetBytesProcessed(static_cast<int64_t>(total_bytes));
}
BENCHMARK(BM_TraceBufferV3_V2BundleAndRead)->Apply(BmArgs);
#endif  // PERFETTO_BUILDFLAG(PERFETTO_ZSTD)

}  // namespace
}  // namespace perfetto
