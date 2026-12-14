/*
 * Copyright (C) 2017 The Android Open Source Project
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

#include "src/tracing/service/tracing_service_impl.h"

#include <atomic>
#include <cinttypes>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "perfetto/base/build_config.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/proc_utils.h"
#include "perfetto/base/time.h"
#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/flags.h"
#include "perfetto/ext/base/pipe.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/sys_types.h"
#include "perfetto/ext/base/temp_file.h"
#include "perfetto/ext/base/utils.h"
#include "perfetto/ext/base/uuid.h"
#include "perfetto/ext/tracing/core/basic_types.h"
#include "perfetto/ext/tracing/core/client_identity.h"
#include "perfetto/ext/tracing/core/consumer.h"
#include "perfetto/ext/tracing/core/producer.h"
#include "perfetto/ext/tracing/core/shared_memory.h"
#include "perfetto/ext/tracing/core/shared_memory_abi.h"
#include "perfetto/ext/tracing/core/trace_writer.h"
#include "perfetto/ext/tracing/core/tracing_service.h"
#include "perfetto/protozero/contiguous_memory_range.h"
#include "perfetto/protozero/message.h"
#include "perfetto/protozero/message_arena.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "perfetto/protozero/scattered_stream_writer.h"
#include "perfetto/tracing/buffer_exhausted_policy.h"
#include "perfetto/tracing/core/flush_flags.h"
#include "perfetto/tracing/core/forward_decls.h"
#include "protos/perfetto/common/builtin_clock.gen.h"
#include "protos/perfetto/config/protovm/protovm_config.gen.h"
#include "protos/perfetto/protovm/vm_program.gen.h"
#include "protos/perfetto/trace/clock_snapshot.gen.h"
#include "protos/perfetto/trace/remote_clock_sync.gen.h"
#include "src/base/test/test_task_runner.h"
#include "src/protozero/filtering/filter_bytecode_generator.h"
#include "src/tracing/core/in_process_shared_memory.h"
#include "src/tracing/core/shared_memory_arbiter_impl.h"
#include "src/tracing/core/trace_writer_impl.h"
#include "src/tracing/test/mock_consumer.h"
#include "src/tracing/test/mock_producer.h"
#include "src/tracing/test/protovm_test_program.h"
#include "src/tracing/test/proxy_producer_endpoint.h"
#include "src/tracing/test/test_shared_memory.h"
#include "src/tracing/v2/shared_ring_buffer_abi.h"
#include "src/tracing/v2/shared_ring_buffer_test_utils.h"
#include "test/gtest_and_gmock.h"

#include "protos/perfetto/common/semantic_type.gen.h"
#include "protos/perfetto/common/track_event_descriptor.gen.h"
#include "protos/perfetto/trace/extension_descriptor.gen.h"
#include "protos/perfetto/trace/perfetto/concurrent_session_event.gen.h"
#include "protos/perfetto/trace/perfetto/trace_provenance.gen.h"
#include "protos/perfetto/trace/perfetto/tracing_service_event.gen.h"
#include "protos/perfetto/trace/perfetto/tracing_v2_producer_stats.gen.h"
#include "protos/perfetto/trace/test_event.gen.h"
#include "protos/perfetto/trace/test_event.pbzero.h"
#include "protos/perfetto/trace/trace.gen.h"
#include "protos/perfetto/trace/trace_packet.gen.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"
#include "protos/perfetto/trace/trace_uuid.gen.h"
#include "protos/perfetto/trace/trigger.gen.h"

#if PERFETTO_BUILDFLAG(PERFETTO_ZLIB)
#include <zlib.h>
#include "src/tracing/service/zlib_compressor.h"
#endif

#if PERFETTO_BUILDFLAG(PERFETTO_ZSTD)
#include <zstd.h>
#include "src/tracing/service/zstd_compressor.h"
#endif

using ::testing::_;
using ::testing::AnyOf;
using ::testing::AssertionFailure;
using ::testing::AssertionResult;
using ::testing::AssertionSuccess;
using ::testing::Contains;
using ::testing::ContainsRegex;
using ::testing::DoAll;
using ::testing::Each;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::Eq;
using ::testing::ExplainMatchResult;
using ::testing::HasSubstr;
using ::testing::InSequence;
using ::testing::IsEmpty;
using ::testing::IsSupersetOf;
using ::testing::IsTrue;
using ::testing::Mock;
using ::testing::Ne;
using ::testing::NiceMock;
using ::testing::Not;
using ::testing::Pointee;
using ::testing::Property;
using ::testing::Return;
using ::testing::SaveArg;
using testing::StrEq;
using ::testing::StrictMock;
using ::testing::StringMatchResultListener;
using ::testing::StrNe;
using ::testing::UnorderedElementsAre;

namespace perfetto::tracing_service {

namespace {
constexpr size_t kDefaultShmSizeKb = TracingServiceImpl::kDefaultShmSize / 1024;
constexpr size_t kDefaultShmPageSizeKb =
    TracingServiceImpl::kDefaultShmPageSize / 1024;
constexpr size_t kMaxShmSizeKb = TracingService::kMaxShmSize / 1024;

constexpr size_t kProtoVmMemoryLimitKb = 16;

AssertionResult HasTriggerModeInternal(
    const std::vector<protos::gen::TracePacket>& packets,
    protos::gen::TraceConfig::TriggerConfig::TriggerMode mode) {
  StringMatchResultListener matcher_result_string;
  bool contains = ExplainMatchResult(
      Contains(Property(
          &protos::gen::TracePacket::trace_config,
          Property(
              &protos::gen::TraceConfig::trigger_config,
              Property(&protos::gen::TraceConfig::TriggerConfig::trigger_mode,
                       Eq(mode))))),
      packets, &matcher_result_string);
  if (contains) {
    return AssertionSuccess();
  }
  return AssertionFailure() << matcher_result_string.str();
}

MATCHER_P(HasTriggerMode, mode, "") {
  return HasTriggerModeInternal(arg, mode);
}

MATCHER_P(HasLifecycleField, field, "") {
  return ExplainMatchResult(
      Contains(Property(&protos::gen::TracePacket::service_event,
                        Property(field, Eq(true)))),
      arg, result_listener);
}

MATCHER_P(LowerCase,
          m,
          "Lower case " + testing::DescribeMatcher<std::string>(m, negation)) {
  return ExplainMatchResult(m, base::ToLower(arg), result_listener);
}

#if PERFETTO_BUILDFLAG(PERFETTO_ZLIB)
std::string DecompressZlib(const std::string& data) {
  uint8_t out[1024];

  z_stream stream{};
  stream.next_in = reinterpret_cast<uint8_t*>(const_cast<char*>(data.data()));
  stream.avail_in = static_cast<unsigned int>(data.size());

  EXPECT_EQ(inflateInit(&stream), Z_OK);
  std::string s;

  int ret;
  do {
    stream.next_out = out;
    stream.avail_out = sizeof(out);
    ret = inflate(&stream, Z_NO_FLUSH);
    EXPECT_NE(ret, Z_STREAM_ERROR);
    EXPECT_NE(ret, Z_NEED_DICT);
    EXPECT_NE(ret, Z_DATA_ERROR);
    EXPECT_NE(ret, Z_MEM_ERROR);
    s.append(reinterpret_cast<char*>(out), sizeof(out) - stream.avail_out);
  } while (ret != Z_STREAM_END);

  inflateEnd(&stream);
  return s;
}

std::vector<protos::gen::TracePacket> DecompressTraceZlib(
    const std::vector<protos::gen::TracePacket> compressed) {
  std::vector<protos::gen::TracePacket> decompressed;

  for (const protos::gen::TracePacket& c : compressed) {
    if (c.compressed_packets().empty()) {
      decompressed.push_back(c);
      continue;
    }

    std::string s = DecompressZlib(c.compressed_packets());
    protos::gen::Trace t;
    EXPECT_TRUE(t.ParseFromString(s));
    decompressed.insert(decompressed.end(), t.packet().begin(),
                        t.packet().end());
  }
  return decompressed;
}
#endif  // PERFETTO_BUILDFLAG(PERFETTO_ZLIB)

#if PERFETTO_BUILDFLAG(PERFETTO_ZSTD)
std::string DecompressZstd(const std::string& data) {
  ZSTD_DStream* stream = ZSTD_createDStream();
  ZSTD_initDStream(stream);
  uint8_t out[1024];
  ZSTD_inBuffer in = {data.data(), data.size(), 0};
  std::string s;
  size_t ret = 0;
  do {
    ZSTD_outBuffer out_buf = {out, sizeof(out), 0};
    ret = ZSTD_decompressStream(stream, &out_buf, &in);
    EXPECT_FALSE(ZSTD_isError(ret));
    s.append(reinterpret_cast<char*>(out), out_buf.pos);
  } while (ret != 0 && in.pos < in.size);
  ZSTD_freeDStream(stream);
  return s;
}

std::vector<protos::gen::TracePacket> DecompressTraceZstd(
    const std::vector<protos::gen::TracePacket> compressed) {
  std::vector<protos::gen::TracePacket> decompressed;
  for (const protos::gen::TracePacket& c : compressed) {
    if (c.zstd_compressed_packets().empty()) {
      decompressed.push_back(c);
      continue;
    }
    std::string s = DecompressZstd(c.zstd_compressed_packets());
    protos::gen::Trace t;
    EXPECT_TRUE(t.ParseFromString(s));
    decompressed.insert(decompressed.end(), t.packet().begin(),
                        t.packet().end());
  }
  return decompressed;
}
#endif  // PERFETTO_BUILDFLAG(PERFETTO_ZSTD)

// Checks that a TracePacket is compressed, accounting for the fact that some
// types of packets are special and don't get compressed by the service, to
// allow inspection by other on-device services.
// See skip_compression_of_first_n_packets in tracing_service_impl.cc .
testing::Matcher<const protos::gen::TracePacket&> PacketIsCompressed() {
  using GenTracePacket = protos::gen::TracePacket;
  return AnyOf(
      Property(&GenTracePacket::compressed_packets, Not(IsEmpty())),
      Property(&GenTracePacket::zstd_compressed_packets, Not(IsEmpty())),
      Property(&GenTracePacket::has_clock_snapshot, IsTrue()),
      Property(&GenTracePacket::has_trace_uuid, IsTrue()),
      Property(&GenTracePacket::has_trace_config, IsTrue()),
      Property(&GenTracePacket::has_authoritative_trigger, IsTrue()));
}

std::vector<std::string> GetReceivedTriggers(
    const std::vector<protos::gen::TracePacket>& trace) {
  std::vector<std::string> triggers;
  for (const protos::gen::TracePacket& packet : trace) {
    if (packet.has_trigger()) {
      triggers.push_back(packet.trigger().trigger_name());
    }
  }
  return triggers;
}

std::vector<std::string> GetAuthoritativeTriggers(
    const std::vector<protos::gen::TracePacket>& trace) {
  std::vector<std::string> triggers;
  for (const protos::gen::TracePacket& packet : trace) {
    if (packet.has_authoritative_trigger()) {
      triggers.push_back(packet.authoritative_trigger().trigger_name());
    }
  }
  return triggers;
}

std::vector<std::string> GetForTestingStrings(
    const std::vector<protos::gen::TracePacket>& trace) {
  std::vector<std::string> strings;
  for (const protos::gen::TracePacket& packet : trace) {
    if (packet.has_for_testing()) {
      strings.push_back(packet.for_testing().str());
    }
  }
  return strings;
}

bool ParseNotEmptyTraceFromFile(base::TempFile& trace_file,
                                protos::gen::Trace& out) {
  std::string trace_str;
  if (!base::ReadFile(trace_file.path(), &trace_str))
    return false;
  if (trace_str.empty())
    return false;
  return out.ParseFromString(trace_str);
}

class MockClock : public tracing_service::Clock {
 public:
  ~MockClock() override = default;
  MOCK_METHOD(base::TimeNanos, GetBootTimeNs, (), (override));
  MOCK_METHOD(base::TimeNanos, GetWallTimeNs, (), (override));
};

class MockRandom : public tracing_service::Random {
 public:
  ~MockRandom() override = default;
  MOCK_METHOD(double, GetValue, (), (override));
};

class TracingServiceImplTest : public testing::Test {
 public:
  TracingServiceImplTest() { InitializeSvcWithOpts({}); }

  void InitializeSvcWithOpts(TracingService::InitOpts init_opts) {
    auto shm_factory =
        std::unique_ptr<SharedMemory::Factory>(new TestSharedMemory::Factory());

    tracing_service::Dependencies deps;

    auto mock_clock = std::make_unique<NiceMock<MockClock>>();
    mock_clock_ = mock_clock.get();
    deps.clock = std::move(mock_clock);
    ON_CALL(*mock_clock_, GetBootTimeNs).WillByDefault([&] {
      return real_clock_.GetBootTimeNs() + mock_clock_displacement_;
    });
    ON_CALL(*mock_clock_, GetWallTimeNs).WillByDefault([&] {
      return real_clock_.GetWallTimeNs() + mock_clock_displacement_;
    });

    auto mock_random = std::make_unique<NiceMock<MockRandom>>();
    mock_random_ = mock_random.get();
    deps.random = std::move(mock_random);
    real_random_ = std::make_unique<tracing_service::RandomImpl>(
        real_clock_.GetWallTimeMs().count());
    ON_CALL(*mock_random_, GetValue).WillByDefault([&] {
      return real_random_->GetValue();
    });

    svc = std::make_unique<TracingServiceImpl>(
        std::move(shm_factory), &task_runner, std::move(deps), init_opts);
  }

  std::unique_ptr<MockProducer> CreateMockProducer() {
    return std::unique_ptr<MockProducer>(
        new StrictMock<MockProducer>(&task_runner));
  }

  std::unique_ptr<MockConsumer> CreateMockConsumer() {
    return std::unique_ptr<MockConsumer>(
        new StrictMock<MockConsumer>(&task_runner));
  }

  TracingSessionID GetLastTracingSessionId(MockConsumer* consumer) {
    TracingSessionID ret = 0;
    TracingServiceState svc_state = consumer->QueryServiceState();
    for (const auto& session : svc_state.tracing_sessions()) {
      TracingSessionID id = session.id();
      if (id > ret) {
        ret = id;
      }
    }
    return ret;
  }

  void AdvanceTimeAndRunUntilIdle(uint32_t ms) {
    mock_clock_displacement_ += base::TimeMillis(ms);
    task_runner.AdvanceTimeAndRunUntilIdle(ms);
  }

  base::TimeNanos mock_clock_displacement_{0};
  tracing_service::ClockImpl real_clock_;
  MockClock* mock_clock_;  // Owned by svc;
  std::unique_ptr<tracing_service::RandomImpl> real_random_;
  MockRandom* mock_random_;  // Owned by svc;

  base::TestTaskRunner task_runner;
  std::unique_ptr<TracingService> svc;
};

// A producer connected with the default ProtocolAbiVersion v1 cannot attach
// a ring buffer.
TEST_F(TracingServiceImplTest, RingBufferNeedsProtocolAbiV2) {
  NiceMock<MockProducer> producer(&task_runner);
  auto attach = [](TracingService::ProducerEndpoint* endpoint) {
    std::optional<bool> accepted;
    endpoint->AttachV2RingBuffer(
        std::make_shared<InProcessSharedMemory>(
            sizeof(tracing_v2::RingBufferHeader) + 4 * 256),
        /*chunk_size_bytes=*/256, [&](bool result) { accepted = result; });
    // The endpoint replies inline.
    EXPECT_TRUE(accepted.has_value());
    return accepted.value_or(false);
  };
  auto legacy =
      svc->ConnectProducer(&producer, ClientIdentity(42, 1025), "legacy");
  EXPECT_FALSE(attach(legacy.get()));
  auto capable = svc->ConnectProducer(
      &producer, ClientIdentity(42, 1025), "ring_buffer",
      /*shared_memory_size_hint_bytes=*/0, /*in_process=*/true,
      TracingService::ProducerSMBScrapingMode::kDefault,
      /*shared_memory_page_size_hint_bytes=*/0, /*shm=*/nullptr,
      /*sdk_version=*/{}, /*machine_name=*/{}, kProtocolAbiV2);
  EXPECT_TRUE(attach(capable.get()));
  task_runner.RunUntilIdle();
}

TEST_F(TracingServiceImplTest, RejectedRingBufferCanBeAttachedAgain) {
  NiceMock<MockProducer> producer(&task_runner);
  auto endpoint = svc->ConnectProducer(
      &producer, ClientIdentity(42, 1025), "ring_buffer",
      /*shared_memory_size_hint_bytes=*/0, /*in_process=*/true,
      TracingService::ProducerSMBScrapingMode::kDefault,
      /*shared_memory_page_size_hint_bytes=*/0, /*shm=*/nullptr,
      /*sdk_version=*/{}, /*machine_name=*/{}, kProtocolAbiV2);
  auto attach = [&](size_t size) {
    std::optional<bool> accepted;
    endpoint->AttachV2RingBuffer(std::make_shared<InProcessSharedMemory>(size),
                                 /*chunk_size_bytes=*/256,
                                 [&](bool result) { accepted = result; });
    // The endpoint replies inline.
    EXPECT_TRUE(accepted.has_value());
    return accepted.value_or(false);
  };

  // 4096 bytes minus the header is not a whole number of 256-byte chunks.
  EXPECT_FALSE(attach(4096));
  // The rejection kept nothing, so a valid layout is accepted.
  EXPECT_TRUE(attach(sizeof(tracing_v2::RingBufferHeader) + 4 * 256));
  // One ring buffer per producer.
  EXPECT_FALSE(attach(sizeof(tracing_v2::RingBufferHeader) + 4 * 256));
  task_runner.RunUntilIdle();
}

TEST_F(TracingServiceImplTest, RingBufferDrainRetry) {
  using Ring = tracing_v2::SharedRingBuffer;
  using Internals = tracing_v2::test::SharedRingBufferInternalsForTest;
  constexpr uint32_t kNumChunks = 4;
  constexpr uint32_t kChunkSize = 256;
  for (bool disconnect : {false, true}) {
    SCOPED_TRACE(disconnect);
    NiceMock<MockProducer> producer(&task_runner);
    auto endpoint = svc->ConnectProducer(
        &producer, ClientIdentity(42, 1025), "ring_buffer",
        /*shared_memory_size_hint_bytes=*/0, /*in_process=*/true,
        TracingService::ProducerSMBScrapingMode::kDefault,
        /*shared_memory_page_size_hint_bytes=*/0, /*shm=*/nullptr,
        /*sdk_version=*/{}, /*machine_name=*/{}, kProtocolAbiV2);
    task_runner.RunUntilIdle();
    auto memory = std::make_shared<InProcessSharedMemory>(
        sizeof(tracing_v2::RingBufferHeader) + kNumChunks * kChunkSize);
    Ring ring(static_cast<uint8_t*>(memory->start()), memory->size(),
              kChunkSize);
    bool attached = false;
    endpoint->AttachV2RingBuffer(memory, kChunkSize,
                                 [&](bool result) { attached = result; });
    ASSERT_TRUE(attached);

    // Fill the ring buffer with unclaimed reservations, so the drain uses its
    // whole position budget and schedules a retry.
    // Then reserve one more position without notifying the service, so only
    // the retry can read it.
    for (uint32_t i = 0; i < kNumChunks; ++i) {
      ASSERT_EQ(ring.TryReserveWritePos().result,
                Ring::ReserveResult::kReserved);
    }
    endpoint->DrainV2RingBuffer();
    EXPECT_EQ(Internals::GetReadPos(&ring), kNumChunks);
    ASSERT_EQ(ring.TryReserveWritePos().result, Ring::ReserveResult::kReserved);
    if (disconnect)
      endpoint.reset();
    task_runner.AdvanceTimeAndRunUntilIdle(1);

    // The endpoint owns the retry, so disconnecting cancels it.
    // Our |memory| keeps the mapping alive, so we can still check whether the
    // retry read the last position.
    EXPECT_EQ(Internals::GetReadPos(&ring),
              kNumChunks + (disconnect ? 0u : 1u));
  }
}

TEST_F(TracingServiceImplTest, RejectsEmptyProtocolVersionMask) {
  NiceMock<MockProducer> producer(&task_runner);
  EXPECT_CALL(producer, OnConnect()).Times(0);
  auto endpoint = svc->ConnectProducer(
      &producer, ClientIdentity(42, 1025), "no_common_version",
      /*shared_memory_size_hint_bytes=*/0, /*in_process=*/true,
      TracingService::ProducerSMBScrapingMode::kDefault,
      /*shared_memory_page_size_hint_bytes=*/0, /*shm=*/nullptr,
      /*sdk_version=*/{}, /*machine_name=*/{}, /*protocol_abi_versions=*/0);
  EXPECT_FALSE(endpoint);
  task_runner.RunUntilIdle();
}

// A v2-only producer cannot write to a v1 target. This must not stop a
// different instance of the same producer from using a v2 target.
TEST_F(TracingServiceImplTest, V2OnlyProducerNeedsV2Destination) {
  auto consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  NiceMock<MockProducer> producer(&task_runner);
  auto endpoint = svc->ConnectProducer(
      &producer, ClientIdentity(42, 1025), "v2_only",
      /*shared_memory_size_hint_bytes=*/0, /*in_process=*/true,
      TracingService::ProducerSMBScrapingMode::kDefault,
      /*shared_memory_page_size_hint_bytes=*/0, /*shm=*/nullptr,
      /*sdk_version=*/{}, /*machine_name=*/{}, kProtocolAbiV2);
  ASSERT_TRUE(endpoint);
  for (const char* name : {"v1_target", "v2_target"}) {
    DataSourceDescriptor descriptor;
    descriptor.set_name(name);
    endpoint->RegisterDataSource(descriptor);
  }

  TraceConfig config;
  auto* v1_buffer = config.add_buffers();
  v1_buffer->set_size_kb(128);
  v1_buffer->mutable_buffer_type()->mutable_v1();
  auto* v2_buffer = config.add_buffers();
  v2_buffer->set_size_kb(128);
  v2_buffer->set_experimental_mode(TraceConfig::BufferConfig::TRACE_BUFFER_V2);
  config.add_data_sources()->mutable_config()->set_name("v1_target");
  auto* v2_source = config.add_data_sources()->mutable_config();
  v2_source->set_name("v2_target");
  v2_source->set_target_buffer(1);

  EXPECT_CALL(producer, SetupDataSource(_, _))
      .WillOnce([](DataSourceInstanceID, const DataSourceConfig& setup) {
        EXPECT_EQ(setup.name(), "v2_target");
        EXPECT_TRUE(setup.supports_tracing_v2());
      });
  EXPECT_CALL(producer, StartDataSource(_, _)).Times(1);
  consumer->EnableTracing(config);
  task_runner.RunUntilIdle();

  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();
}

// One TRACE_BUFFER_V2 buffer, and one |data_source| that permits v2.
TraceConfig RingBufferConfig(const std::string& data_source) {
  TraceConfig config;
  auto* buffer = config.add_buffers();
  buffer->set_size_kb(64);
  buffer->set_experimental_mode(TraceConfig::BufferConfig::TRACE_BUFFER_V2);
  auto* source = config.add_data_sources()->mutable_config();
  source->set_name(data_source);
  source->mutable_experimental_tracing_v2()->set_use_v2_probability_percent(
      100);
  return config;
}

std::vector<std::string> TestPayloads(
    const std::vector<protos::gen::TracePacket>& packets) {
  std::vector<std::string> payloads;
  for (const auto& packet : packets) {
    if (packet.has_for_testing())
      payloads.push_back(packet.for_testing().str());
  }
  return payloads;
}

std::vector<protos::gen::ExperimentalTracingV2ProducerStats>
GetTracingV2ProducerStats(
    const std::vector<protos::gen::TracePacket>& packets) {
  std::vector<protos::gen::ExperimentalTracingV2ProducerStats> stats;
  for (const auto& packet : packets) {
    if (packet.has_experimental_tracing_v2_producer_stats()) {
      EXPECT_FALSE(packet.has_trace_stats());
      stats.push_back(packet.experimental_tracing_v2_producer_stats());
    }
  }
  return stats;
}

class TracingServiceImplSmbV2BufferTest
    : public TracingServiceImplTest,
      public testing::WithParamInterface<TraceStats::BufferStats::BufferType> {
};

// An in-process producer with v2 uses the same producer code as over IPC.
// The service shares its mapping of the ring buffer.
TEST_P(TracingServiceImplSmbV2BufferTest, InProcessWriterUsesV2) {
  NiceMock<MockProducer> producer(&task_runner);
  auto endpoint = svc->ConnectProducer(
      &producer, ClientIdentity(42, 1025), "ring_buffer",
      /*shared_memory_size_hint_bytes=*/0, /*in_process=*/true,
      TracingService::ProducerSMBScrapingMode::kDefault,
      /*shared_memory_page_size_hint_bytes=*/0, /*shm=*/nullptr,
      /*sdk_version=*/{}, /*machine_name=*/{}, kProtocolAbiV1 | kProtocolAbiV2);
  auto* impl = static_cast<ProducerEndpointImpl*>(endpoint.get());
  task_runner.RunUntilIdle();
  DataSourceDescriptor descriptor;
  descriptor.set_name("perfetto.ring_buffer_arbiter");
  endpoint->RegisterDataSource(descriptor);
  auto consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  DataSourceInstanceID instance = 0;
  BufferID target_buffer = 0;
  auto started = task_runner.CreateCheckpoint("instance_started");
  EXPECT_CALL(producer, SetupDataSource(_, _))
      .WillOnce([&](DataSourceInstanceID id, const DataSourceConfig& setup) {
        instance = id;
        target_buffer = static_cast<BufferID>(setup.target_buffer());
        EXPECT_TRUE(setup.supports_tracing_v2());
        EXPECT_NE(setup.target_buffer(), 0u);
      });
  EXPECT_CALL(producer, StartDataSource(_, _))
      .WillOnce([&](DataSourceInstanceID id, const DataSourceConfig&) {
        EXPECT_EQ(id, instance);
        started();
      });
  TraceConfig config = RingBufferConfig(descriptor.name());
  if (GetParam() == TraceStats::BufferStats::BUFFER_TYPE_V3)
    config.mutable_buffers()->at(0).mutable_buffer_type()->mutable_v3();
  consumer->EnableTracing(config);
  task_runner.RunUntilCheckpoint("instance_started");
  // The config permits v2, but setup does not allocate the ring buffer.
  EXPECT_EQ(impl->ring_buffer_size_bytes(), 0u);
  // Exercise the proxy used by producers, including its initialization call.
  ProxyProducerEndpoint proxy;
  proxy.set_backend(endpoint.get());
  // The in-process service accepts the ring buffer inline.
  proxy.InitializeV2RingBuffer({});
  EXPECT_GT(impl->ring_buffer_size_bytes(), 0u);

  auto writer =
      proxy.CreateTraceWriterV2(target_buffer, BufferExhaustedPolicy::kDrop);
  const std::string payload(12000, 'r');
  {
    auto packet = writer->NewTracePacket();
    // Only a ring buffer writer encodes nested messages as proto groups.
    EXPECT_EQ(packet->encoding(), protozero::Message::Encoding::kProtoGroup);
    packet->set_for_testing()->set_str(payload);
  }
  auto written = task_runner.CreateCheckpoint("instance_written");
  writer->Flush(written);
  task_runner.RunUntilCheckpoint("instance_written");
  if (GetParam() == TraceStats::BufferStats::BUFFER_TYPE_V3) {
    // The payload is above the 8 KiB bundle target, so the checkpoint after
    // the drain pass bundled all of it before any read.
    consumer->GetTraceStats();
    const TraceStats before_read = consumer->WaitForTraceStats(true);
    const auto& buf_stats = before_read.buffer_stats()[0];
    EXPECT_EQ(buf_stats.experimental_v3_stats().bundles_written(), 1u);
    EXPECT_GT(buf_stats.experimental_v3_stats().uncompressed_bytes_written(),
              payload.size());
  }
  EXPECT_CALL(producer, Flush(_, _, _, _))
      .WillOnce([&](FlushRequestID id, const DataSourceInstanceID* instances,
                    size_t count, FlushFlags) {
        ASSERT_EQ(count, 1u);
        EXPECT_EQ(instances[0], instance);
        writer->Flush();
        endpoint->NotifyFlushComplete(id);
      });
  ASSERT_TRUE(consumer->Flush().WaitForReply());
  const auto packets = consumer->ReadBuffers();
  EXPECT_THAT(TestPayloads(packets), ElementsAre(payload));

  const auto producer_stats_entries = GetTracingV2ProducerStats(packets);
  ASSERT_EQ(producer_stats_entries.size(), 1u);
  const auto& producer_stats = producer_stats_entries[0];
  EXPECT_EQ(producer_stats.pid(), 1025);
  EXPECT_EQ(producer_stats.producer_name(), "ring_buffer");
  EXPECT_EQ(producer_stats.chunk_size_bytes() * producer_stats.num_chunks() +
                sizeof(tracing_v2::RingBufferHeader),
            impl->ring_buffer_size_bytes());
  EXPECT_GT(producer_stats.chunks_read(), 0u);
  EXPECT_GT(producer_stats.bytes_read(), payload.size());
  EXPECT_GT(producer_stats.drain_passes(), 0u);

  // TraceStats reports the protocol of each writer.
  consumer->GetTraceStats();
  const TraceStats stats = consumer->WaitForTraceStats(/*success=*/true);
  ASSERT_EQ(stats.buffer_stats().size(), 1u);
  EXPECT_EQ(stats.buffer_stats()[0].buffer_type(), GetParam());
  ASSERT_EQ(stats.writer_stats().size(), 1u);
  EXPECT_EQ(stats.writer_stats()[0].protocol_abi_versions(), kProtocolAbiV2);

  writer.reset();
  EXPECT_CALL(producer, StopDataSource(instance));
  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();
}

const TraceStats::BufferStats::BufferType kSmbV2BufferTypes[] = {
    TraceStats::BufferStats::BUFFER_TYPE_V2,
#if PERFETTO_BUILDFLAG(PERFETTO_ZSTD)
    TraceStats::BufferStats::BUFFER_TYPE_V3,
#endif
};
INSTANTIATE_TEST_SUITE_P(All,
                         TracingServiceImplSmbV2BufferTest,
                         testing::ValuesIn(kSmbV2BufferTypes));

// Only a session with a data source of the producer lists its stats. A clone
// keeps the stats from the time of the clone.
TEST_F(TracingServiceImplTest, TracingV2ProducerStatsFollowSession) {
  NiceMock<MockProducer> producer(&task_runner);
  NiceMock<MockProducer> other_producer(&task_runner);
  // Each producer has a data source named after it and a ring buffer of four
  // chunks.
  auto connect = [&](MockProducer* mock, const std::string& name) {
    auto endpoint = svc->ConnectProducer(
        mock, ClientIdentity(42, 1025), name,
        /*shared_memory_size_hint_bytes=*/0, /*in_process=*/true,
        TracingService::ProducerSMBScrapingMode::kDefault,
        /*shared_memory_page_size_hint_bytes=*/0, /*shm=*/nullptr,
        /*sdk_version=*/"1.2.3", /*machine_name=*/{},
        kProtocolAbiV1 | kProtocolAbiV2);
    DataSourceDescriptor descriptor;
    descriptor.set_name(name);
    endpoint->RegisterDataSource(descriptor);
    endpoint->AttachV2RingBuffer(
        std::make_shared<InProcessSharedMemory>(
            sizeof(tracing_v2::RingBufferHeader) + 4 * 256),
        /*chunk_size_bytes=*/256, [](bool accepted) { EXPECT_TRUE(accepted); });
    return endpoint;
  };
  auto endpoint = connect(&producer, "in_session");
  auto other_endpoint = connect(&other_producer, "not_in_session");

  auto consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  consumer->EnableTracing(RingBufferConfig("in_session"));
  task_runner.RunUntilIdle();
  const TracingSessionID source_session_id =
      GetLastTracingSessionId(consumer.get());

  const auto stats = GetTracingV2ProducerStats(consumer->ReadBuffers());
  ASSERT_EQ(stats.size(), 1u);
  EXPECT_EQ(stats[0].producer_name(), "in_session");
  EXPECT_EQ(stats[0].num_chunks(), 4u);

  // A filter that only permits TraceStats must exclude producer identity.
  auto filtered_consumer = CreateMockConsumer();
  filtered_consumer->Connect(svc.get());
  TraceConfig filtered_config = RingBufferConfig("in_session");
  protozero::FilterBytecodeGenerator filter;
  filter.AddNestedField(1, 1);
  filter.EndMessage();
  filter.AddSimpleField(protos::pbzero::TracePacket::kTraceStatsFieldNumber);
  filter.EndMessage();
  filtered_config.mutable_trace_filter()->set_bytecode(
      filter.Serialize().bytecode);
  filtered_consumer->EnableTracing(filtered_config);
  task_runner.RunUntilIdle();
  const auto filtered_packets = filtered_consumer->ReadBuffers();
  EXPECT_TRUE(GetTracingV2ProducerStats(filtered_packets).empty());
  EXPECT_THAT(
      filtered_packets,
      Contains(Property(&protos::gen::TracePacket::has_trace_stats, true)));
  filtered_consumer->DisableTracing();
  filtered_consumer->WaitForTracingDisabled();

  // The clone flushes the session's producers first.
  auto clone_consumer = CreateMockConsumer();
  clone_consumer->Connect(svc.get());
  EXPECT_CALL(producer, Flush(_, _, _, _))
      .WillOnce([&](FlushRequestID id, const DataSourceInstanceID*, size_t,
                    FlushFlags) { endpoint->NotifyFlushComplete(id); });
  auto clone_done = task_runner.CreateCheckpoint("clone_done");
  EXPECT_CALL(*clone_consumer, OnSessionCloned(_))
      .WillOnce([&](const Consumer::OnSessionClonedArgs& args) {
        EXPECT_TRUE(args.success);
        clone_done();
      });
  clone_consumer->CloneSession(source_session_id);
  task_runner.RunUntilCheckpoint("clone_done");

  // The clone keeps its stats after the producer disconnects.
  endpoint.reset();
  task_runner.RunUntilIdle();
  const auto cloned_stats =
      GetTracingV2ProducerStats(clone_consumer->ReadBuffers());
  ASSERT_EQ(cloned_stats.size(), 1u);
  EXPECT_EQ(cloned_stats[0].producer_name(), "in_session");
  // The service drained on the attach and on the clone's flush.
  EXPECT_GE(cloned_stats[0].drain_passes(), 2u);

  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();
}

// Only InitializeV2RingBuffer() allocates the ring buffer.
// The first call attaches it, and later sessions reuse it with the first
// instance's chunk size and drain percentage.
TEST_F(TracingServiceImplTest, InProcessRingBufferIsExplicitAndReused) {
  NiceMock<MockProducer> producer(&task_runner);
  auto endpoint = svc->ConnectProducer(
      &producer, ClientIdentity(42, 1025), "ring_buffer",
      /*shared_memory_size_hint_bytes=*/0, /*in_process=*/true,
      TracingService::ProducerSMBScrapingMode::kDefault,
      /*shared_memory_page_size_hint_bytes=*/0, /*shm=*/nullptr,
      /*sdk_version=*/{}, /*machine_name=*/{}, kProtocolAbiV1 | kProtocolAbiV2);
  auto* impl = static_cast<ProducerEndpointImpl*>(endpoint.get());
  DataSourceDescriptor descriptor;
  descriptor.set_name("explicit_ring_buffer");
  endpoint->RegisterDataSource(descriptor);
  auto consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  for (uint32_t session = 0; session < 2; ++session) {
    BufferID target = 0;
    EXPECT_CALL(producer, SetupDataSource(_, _))
        .WillOnce([&](DataSourceInstanceID, const DataSourceConfig& setup) {
          target = static_cast<BufferID>(setup.target_buffer());
        });
    consumer->EnableTracing(RingBufferConfig(descriptor.name()));
    task_runner.RunUntilIdle();
    ASSERT_NE(target, 0u);
    if (session == 0) {
      EXPECT_EQ(impl->ring_buffer_size_bytes(), 0u);
      // Writer creation does not initialize the ring buffer.
      EXPECT_EQ(
          endpoint->CreateTraceWriterV2(target, BufferExhaustedPolicy::kDrop)
              ->writer_id(),
          0u);
      EXPECT_EQ(impl->ring_buffer_size_bytes(), 0u);
    }

    DataSourceConfig config;
    auto* v2_config = config.mutable_experimental_tracing_v2();
    v2_config->add_chunk_size_options()->set_size_bytes(session == 0 ? 768
                                                                     : 512);
    v2_config->set_drain_occupancy_percent(session == 0 ? -1 : 100);
    endpoint->InitializeV2RingBuffer(config);
    // The default 256 KiB size hint fits 256 chunks of 768 bytes.
    // Later initialization calls keep that layout.
    EXPECT_EQ(impl->ring_buffer_size_bytes(),
              sizeof(tracing_v2::RingBufferHeader) + 256 * 768);

    // The service attaches one ring buffer for each producer, so it would
    // reject a second one, and its writers would discard their packets.
    // A working writer shows that the endpoint kept the first ring buffer.
    auto writer =
        endpoint->CreateTraceWriterV2(target, BufferExhaustedPolicy::kDrop);
    EXPECT_NE(writer->writer_id(), 0u);
    const std::string payload = "session " + std::to_string(session);
    writer->NewTracePacket()->set_for_testing()->set_str(payload);
    // Both sessions use the first session's drain percentage, -1. So a
    // writer asks for a drain before every new chunk. The first packet of
    // |other| needs a new chunk, so the service reads |payload| without a
    // flush.
    auto other =
        endpoint->CreateTraceWriterV2(target, BufferExhaustedPolicy::kDrop);
    other->NewTracePacket()->set_for_testing()->set_str("next chunk");
    task_runner.RunUntilIdle();
    EXPECT_THAT(TestPayloads(consumer->ReadBuffers()), ElementsAre(payload));

    other.reset();
    writer.reset();
    consumer->DisableTracing();
    consumer->WaitForTracingDisabled();
    consumer->FreeBuffers();
  }
}

// A size hint below two chunks cannot hold a ring buffer.
// The failure is final, even if a later config would fit.
// v2 writers discard their packets, and do not fall back to v1.
TEST_F(TracingServiceImplTest, InProcessSizingFailureDisablesV2Writers) {
  NiceMock<MockProducer> producer(&task_runner);
  auto endpoint = svc->ConnectProducer(
      &producer, ClientIdentity(42, 1025), "ring_buffer",
      /*shared_memory_size_hint_bytes=*/2 * tracing_v2::kMinChunkSize,
      /*in_process=*/true, TracingService::ProducerSMBScrapingMode::kDefault,
      /*shared_memory_page_size_hint_bytes=*/0, /*shm=*/nullptr,
      /*sdk_version=*/{}, /*machine_name=*/{}, kProtocolAbiV1 | kProtocolAbiV2);
  auto* impl = static_cast<ProducerEndpointImpl*>(endpoint.get());
  DataSourceDescriptor descriptor;
  descriptor.set_name("small_ring_buffer");
  endpoint->RegisterDataSource(descriptor);
  auto consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  BufferID target = 0;
  EXPECT_CALL(producer, SetupDataSource(_, _))
      .WillOnce([&](DataSourceInstanceID, const DataSourceConfig& setup) {
        target = static_cast<BufferID>(setup.target_buffer());
      });
  consumer->EnableTracing(RingBufferConfig(descriptor.name()));
  task_runner.RunUntilIdle();
  ASSERT_NE(target, 0u);

  // The 512-byte hint holds only one chunk of 512 bytes.
  DataSourceConfig too_large;
  too_large.mutable_experimental_tracing_v2()
      ->add_chunk_size_options()
      ->set_size_bytes(2 * tracing_v2::kMinChunkSize);
  endpoint->InitializeV2RingBuffer(too_large);
  EXPECT_EQ(impl->ring_buffer_size_bytes(), 0u);
  // Two default 256-byte chunks would fit, but initialization must not retry.
  endpoint->InitializeV2RingBuffer({});
  EXPECT_EQ(impl->ring_buffer_size_bytes(), 0u);
  auto writer =
      endpoint->CreateTraceWriterV2(target, BufferExhaustedPolicy::kDrop);
  EXPECT_EQ(writer->writer_id(), 0u);
  writer->NewTracePacket()->set_for_testing()->set_str("discarded");

  // An explicit v1 writer still works.
  // Its packet shows that the read below can find packets.
  auto legacy =
      endpoint->CreateTraceWriter(target, BufferExhaustedPolicy::kDrop);
  legacy->NewTracePacket()->set_for_testing()->set_str("legacy");
  auto flushed = task_runner.CreateCheckpoint("legacy flushed");
  legacy->Flush(flushed);
  task_runner.RunUntilCheckpoint("legacy flushed");
  EXPECT_THAT(TestPayloads(consumer->ReadBuffers()), ElementsAre("legacy"));

  writer.reset();
  legacy.reset();
  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();
}

// TraceConfig.producers{experimental_shared_ring_buffer_size_kb} overrides
// shm_size_kb for tracing v2 without changing the v1 SMB. When the
// experimental field is unset, v2 honors shm_size_kb before the producer's
// connect-time hint and the default chunk budget.
TEST_F(TracingServiceImplTest, InProcessRingBufferSizePrecedence) {
  constexpr size_t kHeader = sizeof(tracing_v2::RingBufferHeader);
  constexpr size_t kKiB = 1024;
  constexpr size_t kMiB = 1024 * kKiB;
  struct Case {
    const char* name;
    size_t hint_bytes;
    uint32_t shm_size_kb;
    uint32_t experimental_v2_size_kb;
    size_t expected_v1_smb_bytes;
    size_t expected_v2_chunk_budget_bytes;
    bool expect_config_field_present;
  };
  const Case cases[] = {
      {"NeitherUsesDefault", 0, 0, 0, 256 * kKiB, 256 * kKiB, false},
      {"NeitherUsesHint", 2 * kMiB, 0, 0, 2 * kMiB, 2 * kMiB, false},
      {"OldOnlyOverridesDefault", 0, 512, 0, 512 * kKiB, 512 * kKiB, true},
      {"OldOnlyOverridesHint", 2 * kMiB, 512, 0, 512 * kKiB, 512 * kKiB, true},
      {"ExperimentalOnlyOverridesDefault", 0, 0, 512, 256 * kKiB, 512 * kKiB,
       true},
      {"ExperimentalOnlyOverridesHint", 2 * kMiB, 0, 512, 2 * kMiB, 512 * kKiB,
       true},
      {"BothSetExperimentalWinsLarger", 0, 256, 512, 256 * kKiB, 512 * kKiB,
       true},
      {"BothSetExperimentalWinsSmaller", 0, 1024, 512, 1024 * kKiB, 512 * kKiB,
       true},
      {"OversizedExperimentalClamps", 0, 0, 64 * 1024, 256 * kKiB, 16 * kMiB,
       true},
  };

  auto consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  for (const Case& c : cases) {
    SCOPED_TRACE(c.name);
    NiceMock<MockProducer> producer(&task_runner);
    const std::string producer_name = std::string("ring_size_") + c.name;
    auto endpoint = svc->ConnectProducer(
        &producer, ClientIdentity(42, 1025), producer_name, c.hint_bytes,
        /*in_process=*/true, TracingService::ProducerSMBScrapingMode::kDefault,
        /*shared_memory_page_size_hint_bytes=*/0, /*shm=*/nullptr,
        /*sdk_version=*/{}, /*machine_name=*/{},
        kProtocolAbiV1 | kProtocolAbiV2);
    auto* impl = static_cast<ProducerEndpointImpl*>(endpoint.get());
    DataSourceDescriptor descriptor;
    descriptor.set_name("sized_ring_buffer");
    endpoint->RegisterDataSource(descriptor);

    TraceConfig config = RingBufferConfig(descriptor.name());
    if (c.shm_size_kb != 0 || c.experimental_v2_size_kb != 0) {
      auto* producer_cfg = config.add_producers();
      producer_cfg->set_producer_name(producer_name);
      if (c.shm_size_kb != 0)
        producer_cfg->set_shm_size_kb(c.shm_size_kb);
      if (c.experimental_v2_size_kb != 0) {
        producer_cfg->set_experimental_shared_ring_buffer_size_kb(
            c.experimental_v2_size_kb);
      }
    }

    DataSourceConfig setup_config;
    EXPECT_CALL(producer, SetupDataSource(_, _))
        .WillOnce([&](DataSourceInstanceID, const DataSourceConfig& setup) {
          setup_config = setup;
        });
    consumer->EnableTracing(config);
    task_runner.RunUntilIdle();
    ASSERT_NE(setup_config.target_buffer(), 0u);
    EXPECT_EQ(setup_config.has_shared_ring_buffer_size_kb(),
              c.expect_config_field_present);
    EXPECT_EQ(endpoint->shared_memory()->size(), c.expected_v1_smb_bytes);

    endpoint->InitializeV2RingBuffer(setup_config);
    EXPECT_EQ(impl->ring_buffer_size_bytes(),
              kHeader + c.expected_v2_chunk_budget_bytes);

    auto writer = endpoint->CreateTraceWriterV2(
        static_cast<BufferID>(setup_config.target_buffer()),
        BufferExhaustedPolicy::kDrop);
    ASSERT_NE(writer->writer_id(), 0u);
    writer->NewTracePacket()->set_for_testing()->set_str(c.name);
    const std::string checkpoint = std::string("flush_") + c.name;
    auto flushed = task_runner.CreateCheckpoint(checkpoint);
    writer->Flush(flushed);
    task_runner.RunUntilCheckpoint(checkpoint);
    EXPECT_THAT(TestPayloads(consumer->ReadBuffers()), ElementsAre(c.name));

    writer.reset();
    consumer->DisableTracing();
    consumer->WaitForTracingDisabled();
    consumer->FreeBuffers();
  }
}

// Even when an earlier v1-only session already allocated the connection's v1
// SMB at the default size, a later v2 session honors TraceConfig.producers
// sizing when creating the v2 ring buffer.
TEST_F(TracingServiceImplTest, InProcessRingBufferSizeAppliesAfterV1Session) {
  NiceMock<MockProducer> producer(&task_runner);
  auto endpoint = svc->ConnectProducer(
      &producer, ClientIdentity(42, 1025), "v1_then_v2",
      /*shared_memory_size_hint_bytes=*/0, /*in_process=*/true,
      TracingService::ProducerSMBScrapingMode::kDefault,
      /*shared_memory_page_size_hint_bytes=*/0, /*shm=*/nullptr,
      /*sdk_version=*/{}, /*machine_name=*/{}, kProtocolAbiV1 | kProtocolAbiV2);
  auto* impl = static_cast<ProducerEndpointImpl*>(endpoint.get());
  DataSourceDescriptor descriptor;
  descriptor.set_name("v1_then_v2_ds");
  endpoint->RegisterDataSource(descriptor);
  auto consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  // Session 1 uses v1 only with no producer config, fixing the v1 SMB at 256
  // KiB.
  TraceConfig v1_config;
  v1_config.add_buffers()->set_size_kb(64);
  v1_config.add_data_sources()->mutable_config()->set_name(descriptor.name());
  EXPECT_CALL(producer, SetupDataSource(_, _));
  consumer->EnableTracing(v1_config);
  task_runner.RunUntilIdle();
  ASSERT_EQ(endpoint->shared_memory()->size(), TracingService::kDefaultShmSize);
  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();
  consumer->FreeBuffers();

  // Session 2 is the first v2 session and requests a 512 KiB ring buffer.
  TraceConfig v2_config = RingBufferConfig(descriptor.name());
  auto* producer_cfg = v2_config.add_producers();
  producer_cfg->set_producer_name("v1_then_v2");
  producer_cfg->set_shm_size_kb(512);
  DataSourceConfig setup_config;
  EXPECT_CALL(producer, SetupDataSource(_, _))
      .WillOnce([&](DataSourceInstanceID, const DataSourceConfig& setup) {
        setup_config = setup;
      });
  consumer->EnableTracing(v2_config);
  task_runner.RunUntilIdle();

  EXPECT_EQ(endpoint->shared_memory()->size(), TracingService::kDefaultShmSize);
  endpoint->InitializeV2RingBuffer(setup_config);
  EXPECT_EQ(impl->ring_buffer_size_bytes(),
            sizeof(tracing_v2::RingBufferHeader) + 512 * 1024);

  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();
}

// The service endpoint allocates a ring buffer only for an in-process
// producer with v2 in its common mask.
// Over IPC, ProducerIPCClientImpl allocates it in the producer process.
TEST_F(TracingServiceImplTest, RingBufferNeedsInProcessV2Connection) {
  NiceMock<MockProducer> v1_producer(&task_runner);
  auto v1_endpoint = svc->ConnectProducer(
      &v1_producer, ClientIdentity(42, 1025), "v1_only",
      /*shared_memory_size_hint_bytes=*/0, /*in_process=*/true,
      TracingService::ProducerSMBScrapingMode::kDefault,
      /*shared_memory_page_size_hint_bytes=*/0, /*shm=*/nullptr,
      /*sdk_version=*/{}, /*machine_name=*/{}, kProtocolAbiV1);
  NiceMock<MockProducer> ipc_producer(&task_runner);
  auto ipc_endpoint = svc->ConnectProducer(
      &ipc_producer, ClientIdentity(42, 1025), "ipc",
      /*shared_memory_size_hint_bytes=*/0, /*in_process=*/false,
      TracingService::ProducerSMBScrapingMode::kDefault,
      /*shared_memory_page_size_hint_bytes=*/0, /*shm=*/nullptr,
      /*sdk_version=*/{}, /*machine_name=*/{}, kProtocolAbiV1 | kProtocolAbiV2);
  DataSourceDescriptor descriptor;
  descriptor.set_name("no_ring_buffer");
  v1_endpoint->RegisterDataSource(descriptor);
  ipc_endpoint->RegisterDataSource(descriptor);
  auto consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  // Both instances write to the one buffer of the config.
  BufferID target = 0;
  size_t num_setups = 0;
  auto on_setup = [&](DataSourceInstanceID, const DataSourceConfig& setup) {
    target = static_cast<BufferID>(setup.target_buffer());
    ++num_setups;
  };
  EXPECT_CALL(v1_producer, SetupDataSource(_, _)).WillOnce(on_setup);
  EXPECT_CALL(ipc_producer, SetupDataSource(_, _)).WillOnce(on_setup);
  consumer->EnableTracing(RingBufferConfig(descriptor.name()));
  task_runner.RunUntilIdle();
  ASSERT_EQ(num_setups, 2u);

  for (TracingService::ProducerEndpoint* endpoint :
       {v1_endpoint.get(), ipc_endpoint.get()}) {
    endpoint->InitializeV2RingBuffer({});
    EXPECT_EQ(
        static_cast<ProducerEndpointImpl*>(endpoint)->ring_buffer_size_bytes(),
        0u);
    EXPECT_EQ(
        endpoint->CreateTraceWriterV2(target, BufferExhaustedPolicy::kDrop)
            ->writer_id(),
        0u);
  }
  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();
}

// A v2-only connection must reject explicit requests for v1 writers.
TEST_F(TracingServiceImplTest, InProcessV2OnlyRejectsV1Writers) {
  auto consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  NiceMock<MockProducer> producer(&task_runner);
  auto endpoint = svc->ConnectProducer(
      &producer, ClientIdentity(42, 1025), "v2_only",
      /*shared_memory_size_hint_bytes=*/0, /*in_process=*/true,
      TracingService::ProducerSMBScrapingMode::kDefault,
      /*shared_memory_page_size_hint_bytes=*/0, /*shm=*/nullptr,
      /*sdk_version=*/{}, /*machine_name=*/{}, kProtocolAbiV2);

  DataSourceDescriptor descriptor;
  descriptor.set_name("selected");
  endpoint->RegisterDataSource(descriptor);

  DataSourceInstanceID selected = 0;
  BufferID target = 0;
  EXPECT_CALL(producer, SetupDataSource(_, _))
      .WillOnce([&](DataSourceInstanceID id, const DataSourceConfig& setup) {
        selected = id;
        target = static_cast<BufferID>(setup.target_buffer());
      });
  EXPECT_CALL(producer, StartDataSource(_, _));
  consumer->EnableTracing(RingBufferConfig(descriptor.name()));
  task_runner.RunUntilIdle();
  ASSERT_NE(selected, 0u);

  auto legacy =
      endpoint->CreateTraceWriter(target, BufferExhaustedPolicy::kDrop);
  EXPECT_EQ(legacy->writer_id(), 0u);
  legacy->NewTracePacket()->set_for_testing()->set_str("forbidden v1");

  endpoint->InitializeV2RingBuffer({});
  auto writer =
      endpoint->CreateTraceWriterV2(target, BufferExhaustedPolicy::kDrop);
  EXPECT_NE(writer->writer_id(), 0u);
  writer->NewTracePacket()->set_for_testing()->set_str("selected");
  auto flushed = task_runner.CreateCheckpoint("selected_flushed");
  writer->Flush(flushed);
  task_runner.RunUntilCheckpoint("selected_flushed");
  EXPECT_THAT(TestPayloads(consumer->ReadBuffers()), ElementsAre("selected"));

  writer.reset();
  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();
}

// Tracing v2 does not support a ProtoVM on the same buffer, so the service
// rejects a config with both on one resolved target buffer.
TEST_F(TracingServiceImplTest, RejectsProtoVmAndTracingV2OnOneBuffer) {
  // Two buffers. The second one has a name.
  auto make_config = [] {
    TraceConfig config;
    config.add_buffers()->set_size_kb(64);
    auto* named = config.add_buffers();
    named->set_size_kb(64);
    named->set_name("named");
    return config;
  };
  auto add_source = [](TraceConfig* config, const char* name) {
    auto* source = config->add_data_sources()->mutable_config();
    source->set_name(name);
    return source;
  };
  auto add_protovm = [](DataSourceConfig* source) {
    source->mutable_protovm_config()->set_memory_limit_kb(64);
  };
  auto add_v2 = [](DataSourceConfig* source, uint32_t probability) {
    source->mutable_experimental_tracing_v2()->set_use_v2_probability_percent(
        probability);
  };

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  auto expect_result = [&](const TraceConfig& config, bool accepted) {
    consumer->EnableTracing(config);
    if (accepted) {
      consumer->DisableTracing();
      consumer->WaitForTracingDisabledWithError(IsEmpty());
      consumer->FreeBuffers();
    } else {
      consumer->WaitForTracingDisabledWithError(HasSubstr("ProtoVM"));
    }
  };

  // Different sources on buffer 0, in either order.
  // Each source is complete before the next one, because adding a source can
  // move the earlier ones.
  for (bool protovm_first : {true, false}) {
    TraceConfig config = make_config();
    for (bool protovm : {protovm_first, !protovm_first}) {
      auto* source = add_source(&config, protovm ? "protovm" : "v2");
      if (protovm) {
        add_protovm(source);
      } else {
        add_v2(source, 1);
      }
    }
    expect_result(config, /*accepted=*/false);
  }
  {
    // One source with both.
    TraceConfig config = make_config();
    auto* source = add_source(&config, "both");
    add_protovm(source);
    add_v2(source, 100);
    expect_result(config, /*accepted=*/false);
  }
  {
    // target_buffer_name and target_buffer resolve to the same buffer.
    TraceConfig config = make_config();
    auto* protovm = add_source(&config, "protovm");
    protovm->set_target_buffer_name("named");
    add_protovm(protovm);
    auto* v2 = add_source(&config, "v2");
    v2->set_target_buffer(1);
    add_v2(v2, 1);
    expect_result(config, /*accepted=*/false);
  }
  {
    // Separate buffers are allowed.
    TraceConfig config = make_config();
    add_protovm(add_source(&config, "protovm"));
    auto* v2 = add_source(&config, "v2");
    v2->set_target_buffer_name("named");
    add_v2(v2, 100);
    expect_result(config, /*accepted=*/true);
  }
  {
    // A zero probability does not use v2, so a ProtoVM is allowed.
    TraceConfig config = make_config();
    auto* source = add_source(&config, "both");
    add_protovm(source);
    add_v2(source, 0);
    add_v2(add_source(&config, "v2_off"), 0);
    expect_result(config, /*accepted=*/true);
  }
}

// The service rejects experimental_tracing_v2 settings that the producer
// cannot use, so that no producer latches a bad config.
TEST_F(TracingServiceImplTest, RejectsInvalidTracingV2Settings) {
  auto make_config = [](uint32_t probability) {
    TraceConfig config;
    config.add_buffers()->set_size_kb(64);
    auto* source = config.add_data_sources()->mutable_config();
    source->set_name("v2_source");
    source->mutable_experimental_tracing_v2()->set_use_v2_probability_percent(
        probability);
    return config;
  };

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  consumer->EnableTracing(make_config(/*probability=*/101));
  consumer->WaitForTracingDisabledWithError(
      HasSubstr("use_v2_probability_percent"));

  consumer->EnableTracing(make_config(/*probability=*/100));
  consumer->DisableTracing();
  consumer->WaitForTracingDisabledWithError(IsEmpty());
}

// A chunk size must be valid for the ring buffer ABI.
// The service checks every option, including those with weight 0.
TEST_F(TracingServiceImplTest, RejectsInvalidChunkSizeOptions) {
  auto make_config = [](uint32_t size,
                        std::optional<uint32_t> weight = std::nullopt) {
    TraceConfig config;
    config.add_buffers()->set_size_kb(64);
    auto* ds_config = config.add_data_sources()->mutable_config();
    ds_config->set_name("data_source");
    auto* option =
        ds_config->mutable_experimental_tracing_v2()->add_chunk_size_options();
    option->set_size_bytes(size);
    if (weight)
      option->set_weight(*weight);
    return config;
  };

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  for (uint32_t size : {0u, 255u, 258u, 65540u}) {
    consumer->EnableTracing(make_config(size));
    consumer->WaitForTracingDisabledWithError(HasSubstr("chunk_size_options"));
  }
  consumer->EnableTracing(make_config(258, /*weight=*/0));
  consumer->WaitForTracingDisabledWithError(HasSubstr("chunk_size_options"));
  for (uint32_t size : {256u, 65536u}) {
    consumer->EnableTracing(make_config(size));
    consumer->DisableTracing();
    consumer->WaitForTracingDisabledWithError(IsEmpty());
    consumer->FreeBuffers();
  }
}

// drain_occupancy_percent must be -1 to 100.
TEST_F(TracingServiceImplTest, RejectsInvalidDrainOccupancyPercent) {
  auto make_config = [](int32_t percent) {
    TraceConfig config;
    config.add_buffers()->set_size_kb(64);
    auto* ds_config = config.add_data_sources()->mutable_config();
    ds_config->set_name("data_source");
    ds_config->mutable_experimental_tracing_v2()->set_drain_occupancy_percent(
        percent);
    return config;
  };

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  for (int32_t percent : {-2, 101}) {
    consumer->EnableTracing(make_config(percent));
    consumer->WaitForTracingDisabledWithError(
        HasSubstr("drain_occupancy_percent"));
  }
  for (int32_t percent : {-1, 100}) {
    consumer->EnableTracing(make_config(percent));
    consumer->DisableTracing();
    consumer->WaitForTracingDisabledWithError(IsEmpty());
    consumer->FreeBuffers();
  }
}

// The consumer cannot set supports_tracing_v2. The service overwrites the
// field, also for a producer without tracing v2.
TEST_F(TracingServiceImplTest, ServiceOverwritesSupportsTracingV2) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  auto* buffer = trace_config.add_buffers();
  buffer->set_size_kb(128);
  buffer->set_experimental_mode(TraceConfig::BufferConfig::TRACE_BUFFER_V2);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_supports_tracing_v2(true);

  DataSourceConfig setup_config;
  auto on_setup = task_runner.CreateCheckpoint("on_setup");
  EXPECT_CALL(*producer, SetupDataSource(_, _))
      .WillOnce([&](DataSourceInstanceID, const DataSourceConfig& cfg) {
        setup_config = cfg;
        on_setup();
      });
  EXPECT_CALL(*producer, StartDataSource(_, _));
  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  task_runner.RunUntilCheckpoint("on_setup");

  EXPECT_TRUE(setup_config.has_supports_tracing_v2());
  EXPECT_FALSE(setup_config.supports_tracing_v2());

  consumer->DisableTracing();
  EXPECT_CALL(*producer, StopDataSource(_));
  consumer->WaitForTracingDisabled();
}

// The consumer cannot set shared_ring_buffer_size_kb directly. The service
// overwrites it to 0 when v2 is unavailable or no producer size is configured,
// and to the resolved TraceConfig.producers size otherwise.
TEST_F(TracingServiceImplTest, ServiceOverwritesSharedRingBufferSizeKb) {
  auto consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  // A v1-only producer gets 0 even when TraceConfig.producers specifies a size.
  {
    NiceMock<MockProducer> producer(&task_runner);
    auto endpoint = svc->ConnectProducer(
        &producer, ClientIdentity(42, 1025), "v1_spoof",
        /*shared_memory_size_hint_bytes=*/0, /*in_process=*/true,
        TracingService::ProducerSMBScrapingMode::kDefault,
        /*shared_memory_page_size_hint_bytes=*/0, /*shm=*/nullptr,
        /*sdk_version=*/{}, /*machine_name=*/{}, kProtocolAbiV1);
    DataSourceDescriptor descriptor;
    descriptor.set_name("spoof_ds");
    endpoint->RegisterDataSource(descriptor);

    TraceConfig config = RingBufferConfig(descriptor.name());
    config.mutable_data_sources()
        ->at(0)
        .mutable_config()
        ->set_shared_ring_buffer_size_kb(1024);
    auto* producer_cfg = config.add_producers();
    producer_cfg->set_producer_name("v1_spoof");
    producer_cfg->set_experimental_shared_ring_buffer_size_kb(512);

    DataSourceConfig setup_config;
    EXPECT_CALL(producer, SetupDataSource(_, _))
        .WillOnce([&](DataSourceInstanceID, const DataSourceConfig& setup) {
          setup_config = setup;
        });
    consumer->EnableTracing(config);
    task_runner.RunUntilIdle();
    EXPECT_TRUE(setup_config.has_shared_ring_buffer_size_kb());
    EXPECT_EQ(setup_config.shared_ring_buffer_size_kb(), 0u);

    consumer->DisableTracing();
    consumer->WaitForTracingDisabled();
    consumer->FreeBuffers();
  }

  // A v2 producer gets 0 when TraceConfig.producers has no size, and the
  // configured size when it does.
  for (uint32_t configured_kb : {0u, 512u}) {
    SCOPED_TRACE(configured_kb);
    NiceMock<MockProducer> producer(&task_runner);
    auto endpoint = svc->ConnectProducer(
        &producer, ClientIdentity(42, 1025), "v2_spoof",
        /*shared_memory_size_hint_bytes=*/0, /*in_process=*/true,
        TracingService::ProducerSMBScrapingMode::kDefault,
        /*shared_memory_page_size_hint_bytes=*/0, /*shm=*/nullptr,
        /*sdk_version=*/{}, /*machine_name=*/{},
        kProtocolAbiV1 | kProtocolAbiV2);
    DataSourceDescriptor descriptor;
    descriptor.set_name("spoof_ds");
    endpoint->RegisterDataSource(descriptor);

    TraceConfig config = RingBufferConfig(descriptor.name());
    config.mutable_data_sources()
        ->at(0)
        .mutable_config()
        ->set_shared_ring_buffer_size_kb(1024);
    if (configured_kb != 0) {
      auto* producer_cfg = config.add_producers();
      producer_cfg->set_producer_name("v2_spoof");
      producer_cfg->set_experimental_shared_ring_buffer_size_kb(configured_kb);
    }

    DataSourceConfig setup_config;
    EXPECT_CALL(producer, SetupDataSource(_, _))
        .WillOnce([&](DataSourceInstanceID, const DataSourceConfig& setup) {
          setup_config = setup;
        });
    consumer->EnableTracing(config);
    task_runner.RunUntilIdle();
    EXPECT_TRUE(setup_config.has_shared_ring_buffer_size_kb());
    EXPECT_EQ(setup_config.shared_ring_buffer_size_kb(), configured_kb);

    consumer->DisableTracing();
    consumer->WaitForTracingDisabled();
    consumer->FreeBuffers();
  }
}

TEST_F(TracingServiceImplTest, AtMostOneConfig) {
  std::unique_ptr<MockConsumer> consumer_a = CreateMockConsumer();
  std::unique_ptr<MockConsumer> consumer_b = CreateMockConsumer();

  consumer_a->Connect(svc.get());
  consumer_b->Connect(svc.get());

  TraceConfig trace_config_a;
  trace_config_a.add_buffers()->set_size_kb(128);
  trace_config_a.set_duration_ms(0);
  trace_config_a.set_unique_session_name("foo");

  TraceConfig trace_config_b;
  trace_config_b.add_buffers()->set_size_kb(128);
  trace_config_b.set_duration_ms(0);
  trace_config_b.set_unique_session_name("foo");

  consumer_a->EnableTracing(trace_config_a);
  consumer_b->EnableTracing(trace_config_b);

  // This will stop immediately since it has the same unique session name.
  consumer_b->WaitForTracingDisabled();

  consumer_a->DisableTracing();
  consumer_a->WaitForTracingDisabled();

  EXPECT_THAT(consumer_b->ReadBuffers(), IsEmpty());
}

TEST_F(TracingServiceImplTest, CantBackToBackConfigsForWithExtraGuardrails) {
  {
    std::unique_ptr<MockConsumer> consumer_a = CreateMockConsumer();
    consumer_a->Connect(svc.get());

    TraceConfig trace_config_a;
    trace_config_a.add_buffers()->set_size_kb(128);
    trace_config_a.set_duration_ms(0);
    trace_config_a.set_enable_extra_guardrails(true);
    trace_config_a.set_unique_session_name("foo");

    consumer_a->EnableTracing(trace_config_a);
    consumer_a->DisableTracing();
    consumer_a->WaitForTracingDisabled();
    EXPECT_THAT(consumer_a->ReadBuffers(), Not(IsEmpty()));
  }

  {
    std::unique_ptr<MockConsumer> consumer_b = CreateMockConsumer();
    consumer_b->Connect(svc.get());

    TraceConfig trace_config_b;
    trace_config_b.add_buffers()->set_size_kb(128);
    trace_config_b.set_duration_ms(10000);
    trace_config_b.set_enable_extra_guardrails(true);
    trace_config_b.set_unique_session_name("foo");

    consumer_b->EnableTracing(trace_config_b);
    consumer_b->WaitForTracingDisabled(2000);
    EXPECT_THAT(consumer_b->ReadBuffers(), IsEmpty());
  }
}

TEST_F(TracingServiceImplTest, RegisterAndUnregister) {
  std::unique_ptr<MockProducer> mock_producer_1 = CreateMockProducer();
  std::unique_ptr<MockProducer> mock_producer_2 = CreateMockProducer();

  mock_producer_1->Connect(svc.get(), "mock_producer_1", 123u /* uid */);
  mock_producer_2->Connect(svc.get(), "mock_producer_2", 456u /* uid */);

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  TracingServiceState svc_state = consumer->QueryServiceState();
  ASSERT_EQ(svc_state.producers_size(), 2);
  EXPECT_EQ(svc_state.producers().at(0).id(), 1);
  EXPECT_EQ(svc_state.producers().at(0).uid(), 123);
  EXPECT_EQ(svc_state.producers().at(1).id(), 2);
  EXPECT_EQ(svc_state.producers().at(1).uid(), 456);

  mock_producer_1->RegisterDataSource("foo");
  mock_producer_2->RegisterDataSource("bar");

  mock_producer_1->UnregisterDataSource("foo");
  mock_producer_2->UnregisterDataSource("bar");

  mock_producer_1.reset();

  svc_state = consumer->QueryServiceState();
  ASSERT_EQ(svc_state.producers_size(), 1);
  EXPECT_EQ(svc_state.producers().at(0).id(), 2);

  mock_producer_2.reset();

  svc_state = consumer->QueryServiceState();
  ASSERT_EQ(svc_state.producers_size(), 0);
}

TEST_F(TracingServiceImplTest, QueryServiceStateReportsMachine) {
  std::unique_ptr<MockProducer> host_producer = CreateMockProducer();
  std::unique_ptr<MockProducer> guest_producer = CreateMockProducer();

  host_producer->Connect(svc.get(), "host_producer", /*uid=*/123, /*pid=*/100);
  guest_producer->Connect(svc.get(), "guest_producer", /*uid=*/42, /*pid=*/1025,
                          /*machine_id=*/1234, "guest_machine");

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  TracingServiceState svc_state = consumer->QueryServiceState();
  ASSERT_EQ(svc_state.producers_size(), 2);

  // The host producer must report no machine_id and no machine_name (so callers
  // can distinguish host from relay-connected producers without parsing
  // strings).
  const auto& host = svc_state.producers().at(0);
  EXPECT_EQ(host.name(), "host_producer");
  EXPECT_FALSE(host.has_machine_id());
  EXPECT_FALSE(host.has_machine_name());

  const auto& guest = svc_state.producers().at(1);
  EXPECT_EQ(guest.name(), "guest_producer");
  EXPECT_EQ(guest.machine_id(), 1234u);
  EXPECT_EQ(guest.machine_name(), "guest_machine");
}

// When an in-process producer connects with a non-default machine id, the
// service attributes its own packets (clock snapshot, trace config, service
// events) to that machine (see ConnectProducer / SetServiceTracePacketHeader),
// so the trace has no separate empty host machine.
TEST_F(TracingServiceImplTest, InProcessMachineIdStampsServicePackets) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer", /*uid=*/42, /*pid=*/1025,
                    /*machine_id=*/1234);
  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  // The producer is on a non-default machine; without this its data source
  // wouldn't match (a config with no machine filter targets the host only).
  trace_config.set_trace_all_machines(true);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();

  auto packets = consumer->ReadBuffers();

  bool saw_clock_snapshot = false;
  bool saw_trace_config = false;
  for (const auto& packet : packets) {
    if (packet.has_clock_snapshot()) {
      saw_clock_snapshot = true;
      EXPECT_EQ(packet.machine_id(), 1234u);
    }
    if (packet.has_trace_config()) {
      saw_trace_config = true;
      EXPECT_EQ(packet.machine_id(), 1234u);
    }
    if (packet.has_service_event())
      EXPECT_EQ(packet.machine_id(), 1234u);
  }
  EXPECT_TRUE(saw_clock_snapshot);
  EXPECT_TRUE(saw_trace_config);
}

// A default (host) in-process producer is the common case: the service's own
// packets stay on the host machine (no machine_id), unaffected by the
// in-process machine-id adoption above.
TEST_F(TracingServiceImplTest, HostProducerKeepsServicePacketsOnHost) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");  // kDefaultMachineID
  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();

  auto packets = consumer->ReadBuffers();

  bool saw_clock_snapshot = false;
  bool saw_trace_config = false;
  for (const auto& packet : packets) {
    if (packet.has_clock_snapshot()) {
      saw_clock_snapshot = true;
      EXPECT_FALSE(packet.has_machine_id());
    }
    if (packet.has_trace_config()) {
      saw_trace_config = true;
      EXPECT_FALSE(packet.has_machine_id());
    }
  }
  EXPECT_TRUE(saw_clock_snapshot);
  EXPECT_TRUE(saw_trace_config);
}

TEST_F(TracingServiceImplTest, EnableAndDisableTracing) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds = trace_config.add_data_sources();
  *ds->add_producer_name_regex_filter() = "mock_[p]roducer";
  auto* ds_config = ds->mutable_config();
  ds_config->set_name("data_source");
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  // Calling StartTracing() should be a noop (% a DLOG statement) because the
  // trace config didn't have the |deferred_start| flag set.
  consumer->StartTracing();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
}

// Collects (state, session_name, session_id) tuples from
// ConcurrentSessionEvent packets.
std::vector<std::tuple<int, std::string, uint64_t>>
CollectConcurrentSessionEvents(
    const std::vector<protos::gen::TracePacket>& packets) {
  std::vector<std::tuple<int, std::string, uint64_t>> events;
  for (const auto& packet : packets) {
    if (!packet.has_concurrent_session_event())
      continue;
    const auto& ev = packet.concurrent_session_event();
    events.emplace_back(ev.state(), ev.session_name(), ev.session_id());
  }
  return events;
}

// Checks that each tracing session records the state changes of the *other*
// tracing sessions that overlapped with it, as ConcurrentSessionEvent packets:
// sessions already in the service when one starts are snapshotted in their
// current state (including ended-but-not-yet-freed ones, as DISABLED), and
// later state changes are recorded as they happen.
TEST_F(TracingServiceImplTest, ConcurrentSessionEvents) {
  auto make_config = [](const char* name) {
    TraceConfig cfg;
    cfg.add_buffers()->set_size_kb(128);
    cfg.set_unique_session_name(name);
    cfg.mutable_builtin_data_sources()->set_enable_concurrent_session_events(
        true);
    return cfg;
  };

  std::unique_ptr<MockConsumer> consumer_a = CreateMockConsumer();
  consumer_a->Connect(svc.get());
  consumer_a->EnableTracing(make_config("session_a"));

  // While |session_a| is running, |session_b| starts and then stops.
  constexpr uid_t kConsumerBUid = 2001;
  std::unique_ptr<MockConsumer> consumer_b = CreateMockConsumer();
  consumer_b->Connect(svc.get(), kConsumerBUid);
  consumer_b->EnableTracing(make_config("session_b"));

  consumer_b->DisableTracing();
  consumer_b->WaitForTracingDisabled();

  // |session_b| only sees |session_a| as an already-running session,
  // snapshotted as a STARTED event at |session_b|'s creation. Session ids are
  // assigned incrementally from 1.
  EXPECT_THAT(CollectConcurrentSessionEvents(consumer_b->ReadBuffers()),
              ElementsAre(std::make_tuple(
                  protos::gen::ConcurrentSessionEvent::STATE_STARTED,
                  "session_a", 1u)));

  // |session_b| has ended but its consumer hasn't freed it yet, so it lingers
  // in the DISABLED state. |session_c| starts now: its snapshot contains both
  // the running |session_a| and the lingering |session_b|.
  constexpr uid_t kConsumerCUid = 2002;
  std::unique_ptr<MockConsumer> consumer_c = CreateMockConsumer();
  consumer_c->Connect(svc.get(), kConsumerCUid);
  consumer_c->EnableTracing(make_config("session_c"));
  consumer_c->DisableTracing();
  consumer_c->WaitForTracingDisabled();
  EXPECT_THAT(
      CollectConcurrentSessionEvents(consumer_c->ReadBuffers()),
      ElementsAre(
          std::make_tuple(protos::gen::ConcurrentSessionEvent::STATE_STARTED,
                          "session_a", 1u),
          std::make_tuple(protos::gen::ConcurrentSessionEvent::STATE_DISABLED,
                          "session_b", 2u)));

  consumer_a->DisableTracing();
  consumer_a->WaitForTracingDisabled();

  // |session_a| observed the full lifecycle of both |session_b| and
  // |session_c|. With no data sources to wait for,
  // DISABLING_WAITING_STOP_ACKS is skipped.
  auto packets_a = consumer_a->ReadBuffers();
  EXPECT_THAT(
      CollectConcurrentSessionEvents(packets_a),
      ElementsAre(
          std::make_tuple(protos::gen::ConcurrentSessionEvent::STATE_CONFIGURED,
                          "session_b", 2u),
          std::make_tuple(protos::gen::ConcurrentSessionEvent::STATE_STARTED,
                          "session_b", 2u),
          std::make_tuple(protos::gen::ConcurrentSessionEvent::STATE_DISABLED,
                          "session_b", 2u),
          std::make_tuple(protos::gen::ConcurrentSessionEvent::STATE_CONFIGURED,
                          "session_c", 3u),
          std::make_tuple(protos::gen::ConcurrentSessionEvent::STATE_STARTED,
                          "session_c", 3u),
          std::make_tuple(protos::gen::ConcurrentSessionEvent::STATE_DISABLED,
                          "session_c", 3u)));

  // Events carry the source session's consumer uid and data source count.
  for (const auto& packet : packets_a) {
    if (!packet.has_concurrent_session_event())
      continue;
    const auto& ev = packet.concurrent_session_event();
    EXPECT_EQ(ev.consumer_uid(),
              static_cast<int32_t>(ev.session_id() == 2u ? kConsumerBUid
                                                         : kConsumerCUid));
    EXPECT_EQ(ev.num_data_sources(), 0u);
  }
}

// Concurrent session events are opt-in and applied per-session: a session that
// doesn't enable them records nothing, even if another session that enabled
// them does.
TEST_F(TracingServiceImplTest, ConcurrentSessionEventsAreOptIn) {
  // |session_a| opts in, |session_b| does not.
  TraceConfig cfg_a;
  cfg_a.add_buffers()->set_size_kb(128);
  cfg_a.set_unique_session_name("session_a");
  cfg_a.mutable_builtin_data_sources()->set_enable_concurrent_session_events(
      true);

  TraceConfig cfg_b;
  cfg_b.add_buffers()->set_size_kb(128);
  cfg_b.set_unique_session_name("session_b");

  std::unique_ptr<MockConsumer> consumer_a = CreateMockConsumer();
  consumer_a->Connect(svc.get());
  consumer_a->EnableTracing(cfg_a);

  std::unique_ptr<MockConsumer> consumer_b = CreateMockConsumer();
  consumer_b->Connect(svc.get());
  consumer_b->EnableTracing(cfg_b);

  consumer_b->DisableTracing();
  consumer_b->WaitForTracingDisabled();

  // |session_b| opted out: its trace contains no events.
  EXPECT_THAT(CollectConcurrentSessionEvents(consumer_b->ReadBuffers()),
              IsEmpty());

  consumer_a->DisableTracing();
  consumer_a->WaitForTracingDisabled();

  // |session_a| opted in, so it still observes |session_b|'s state changes.
  EXPECT_THAT(
      CollectConcurrentSessionEvents(consumer_a->ReadBuffers()),
      ElementsAre(
          std::make_tuple(protos::gen::ConcurrentSessionEvent::STATE_CONFIGURED,
                          "session_b", 2u),
          std::make_tuple(protos::gen::ConcurrentSessionEvent::STATE_STARTED,
                          "session_b", 2u),
          std::make_tuple(protos::gen::ConcurrentSessionEvent::STATE_DISABLED,
                          "session_b", 2u)));
}

// Creates a tracing session with a START_TRACING trigger and checks that data
// sources are started only after the service receives a trigger.
TEST_F(TracingServiceImplTest, StartTracingTriggerDeferredStart) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  // Create two data sources but enable only one of them.
  producer->RegisterDataSource("ds_1");
  producer->RegisterDataSource("ds_2");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::START_TRACING);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  trigger->set_stop_delay_ms(1);

  trigger_config->set_trigger_timeout_ms(8.64e+7);

  // Make sure we don't get unexpected DataSourceStart() notifications yet.
  EXPECT_CALL(*producer, StartDataSource(_, _)).Times(0);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_1");

  // The trace won't start until we send the trigger. since we have a
  // START_TRACING trigger defined.
  std::vector<std::string> req;
  req.push_back("trigger_name");
  producer->endpoint()->ActivateTriggers(req);

  producer->WaitForDataSourceStart("ds_1");

  auto writer1 = producer->CreateTraceWriter("ds_1");
  producer->ExpectFlush(writer1.get());

  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();

  std::vector<protos::gen::TracePacket> trace = consumer->ReadBuffers();
  EXPECT_THAT(
      trace,
      HasTriggerMode(protos::gen::TraceConfig::TriggerConfig::START_TRACING));
  EXPECT_THAT(
      trace,
      Contains(Property(
          &protos::gen::TracePacket::trigger,
          AllOf(
              Property(&protos::gen::Trigger::trigger_name, Eq("trigger_name")),
              Property(&protos::gen::Trigger::stop_delay_ms, Eq(1u)),
              Property(&protos::gen::Trigger::trigger_mode,
                       Eq(static_cast<int32_t>(
                           TraceConfig::TriggerConfig::START_TRACING)))))));
}

// Creates a tracing session with a START_TRACING trigger and checks that the
// session is cleaned up when no trigger is received after |trigger_timeout_ms|.
TEST_F(TracingServiceImplTest, StartTracingTriggerTimeOut) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  // Create two data sources but enable only one of them.
  producer->RegisterDataSource("ds_1");
  producer->RegisterDataSource("ds_2");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::START_TRACING);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  trigger->set_stop_delay_ms(8.64e+7);

  trigger_config->set_trigger_timeout_ms(1);

  // Make sure we don't get unexpected DataSourceStart() notifications yet.
  EXPECT_CALL(*producer, StartDataSource(_, _)).Times(0);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_1");

  // The trace won't start until we send the trigger. since we have a
  // START_TRACING trigger defined. This is where we'd expect to have an
  // ActivateTriggers call to the producer->endpoint().

  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();
  EXPECT_THAT(consumer->ReadBuffers(), IsEmpty());
}

// PeriodicTask uses a CLOCK_BOOTTIME timerfd only on these platforms.
// Elsewhere it falls back to PostDelayedTask(), which follows the task runner
// clock, so AdvanceTimeAndRunUntilIdle() below would fire the timeout.
#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX_BUT_NOT_QNX) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
TEST_F(TracingServiceImplTest, StartTracingTriggerTimeoutUsesSuspendClock) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("ds_1");

  constexpr uint32_t kTriggerTimeoutMs = 60 * 60 * 1000;
  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  trace_config.set_prefer_suspend_clock_for_duration(true);
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::START_TRACING);
  trigger_config->set_trigger_timeout_ms(kTriggerTimeoutMs);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  trigger->set_stop_delay_ms(1);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");

  // Only the task runner clock moves here. A PostDelayedTask() timeout would
  // disable the session, and the StrictMock producer and consumer would fail
  // on the unexpected stop.
  AdvanceTimeAndRunUntilIdle(kTriggerTimeoutMs);

  // The session is still waiting for its trigger.
  producer->endpoint()->ActivateTriggers({"trigger_name"});
  producer->WaitForDataSourceStart("ds_1");

  auto writer = producer->CreateTraceWriter("ds_1");
  producer->ExpectFlush(writer.get());
  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();
}
#endif  // PERFETTO_OS_LINUX_BUT_NOT_QNX || PERFETTO_OS_ANDROID

// Regression test for b/274931668. An unknown trigger should not cause a trace
// that runs indefinitely.
TEST_F(TracingServiceImplTest, FailOnUnknownTrigger) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(
      static_cast<TraceConfig::TriggerConfig::TriggerMode>(
          TraceConfig::TriggerConfig::TriggerMode_MAX + 1));
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_from_the_future");
  trigger_config->set_trigger_timeout_ms(1);

  consumer->EnableTracing(trace_config);
  consumer->WaitForTracingDisabled();
}

// Creates a tracing session with a START_TRACING trigger and checks that
// the session is not started when the configured trigger producer is different
// than the producer that sent the trigger.
TEST_F(TracingServiceImplTest, StartTracingTriggerDifferentProducer) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  // Create two data sources but enable only one of them.
  producer->RegisterDataSource("ds_1");
  producer->RegisterDataSource("ds_2");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::START_TRACING);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  trigger->set_stop_delay_ms(8.64e+7);
  trigger->set_producer_name_regex("correct_name");

  trigger_config->set_trigger_timeout_ms(1);

  // Make sure we don't get unexpected DataSourceStart() notifications yet.
  EXPECT_CALL(*producer, StartDataSource(_, _)).Times(0);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_1");

  // The trace won't start until we send the trigger called "trigger_name"
  // coming from a producer called "correct_name", since we have a
  // START_TRACING trigger defined. This is where we'd expect to have an
  // ActivateTriggers call to the producer->endpoint(), but we send the trigger
  // from a different producer so it is ignored.
  std::vector<std::string> req;
  req.push_back("trigger_name");
  producer->endpoint()->ActivateTriggers(req);

  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();
  EXPECT_THAT(consumer->ReadBuffers(), IsEmpty());
}

// Creates a tracing session with a START_TRACING trigger and checks that the
// session is started when the trigger is received from the correct producer.
TEST_F(TracingServiceImplTest, StartTracingTriggerCorrectProducer) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  // Create two data sources but enable only one of them.
  producer->RegisterDataSource("ds_1");
  producer->RegisterDataSource("ds_2");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::START_TRACING);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  trigger->set_stop_delay_ms(1);
  trigger->set_producer_name_regex("mock_produc[e-r]+");

  trigger_config->set_trigger_timeout_ms(8.64e+7);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_1");

  // Start the trace at this point with ActivateTriggers.
  std::vector<std::string> req;
  req.push_back("trigger_name");
  producer->endpoint()->ActivateTriggers(req);

  producer->WaitForDataSourceStart("ds_1");

  auto writer = producer->CreateTraceWriter("ds_1");
  producer->ExpectFlush(writer.get());

  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();
  EXPECT_THAT(
      consumer->ReadBuffers(),
      HasTriggerMode(protos::gen::TraceConfig::TriggerConfig::START_TRACING));
}

// Creates a tracing session with a START_TRACING trigger and checks that the
// session is cleaned up even when a different trigger is received.
TEST_F(TracingServiceImplTest, StartTracingTriggerDifferentTrigger) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  // Create two data sources but enable only one of them.
  producer->RegisterDataSource("ds_1");
  producer->RegisterDataSource("ds_2");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::START_TRACING);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  trigger->set_stop_delay_ms(8.64e+7);

  trigger_config->set_trigger_timeout_ms(1);

  // Make sure we don't get unexpected DataSourceStart() notifications yet.
  EXPECT_CALL(*producer, StartDataSource(_, _)).Times(0);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_1");

  // The trace won't start until we send the trigger called "trigger_name",
  // since we have a START_TRACING trigger defined. This is where we'd expect to
  // have an ActivateTriggers call to the producer->endpoint(), but we send a
  // different trigger.
  std::vector<std::string> req;
  req.push_back("not_correct_trigger");
  producer->endpoint()->ActivateTriggers(req);

  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();
  EXPECT_THAT(consumer->ReadBuffers(), IsEmpty());
}

// Creates a tracing session with a START_TRACING trigger and checks that any
// trigger can start the TracingSession.
TEST_F(TracingServiceImplTest, StartTracingTriggerMultipleTriggers) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  // Create two data sources but enable only one of them.
  producer->RegisterDataSource("ds_1");
  producer->RegisterDataSource("ds_2");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::START_TRACING);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  trigger->set_stop_delay_ms(1);

  trigger_config->set_trigger_timeout_ms(8.64e+7);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_1");

  std::vector<std::string> req;
  req.push_back("not_correct_trigger");
  req.push_back("trigger_name");
  producer->endpoint()->ActivateTriggers(req);

  producer->WaitForDataSourceStart("ds_1");

  auto writer = producer->CreateTraceWriter("ds_1");
  producer->ExpectFlush(writer.get());

  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();
  EXPECT_THAT(
      consumer->ReadBuffers(),
      HasTriggerMode(protos::gen::TraceConfig::TriggerConfig::START_TRACING));
}

// Creates two tracing sessions with a START_TRACING trigger and checks that
// both are able to be triggered simultaneously.
TEST_F(TracingServiceImplTest, StartTracingTriggerMultipleTraces) {
  std::unique_ptr<MockConsumer> consumer_1 = CreateMockConsumer();
  consumer_1->Connect(svc.get());
  std::unique_ptr<MockConsumer> consumer_2 = CreateMockConsumer();
  consumer_2->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  // Create two data sources but each TracingSession will only enable one of
  // them.
  producer->RegisterDataSource("ds_1");
  producer->RegisterDataSource("ds_2");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::START_TRACING);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  trigger->set_stop_delay_ms(1);

  trigger_config->set_trigger_timeout_ms(8.64e+7);

  consumer_1->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_1");

  (*trace_config.mutable_data_sources())[0].mutable_config()->set_name("ds_2");
  trigger = trace_config.mutable_trigger_config()->add_triggers();
  trigger->set_name("trigger_name_2");
  trigger->set_stop_delay_ms(8.64e+7);

  consumer_2->EnableTracing(trace_config);

  producer->WaitForDataSourceSetup("ds_2");

  const DataSourceInstanceID id1 = producer->GetDataSourceInstanceId("ds_1");
  const DataSourceInstanceID id2 = producer->GetDataSourceInstanceId("ds_2");

  std::vector<std::string> req;
  req.push_back("not_correct_trigger");
  req.push_back("trigger_name");
  req.push_back("trigger_name_2");
  producer->endpoint()->ActivateTriggers(req);

  // The order has to be the same as the triggers or else we're incorrectly wait
  // on the wrong checkpoint in the |task_runner|.
  producer->WaitForDataSourceStart("ds_1");
  producer->WaitForDataSourceStart("ds_2");

  auto writer1 = producer->CreateTraceWriter("ds_1");
  auto writer2 = producer->CreateTraceWriter("ds_2");

  // We can't use the standard WaitForX in the MockProducer and MockConsumer
  // because they assume only a single trace is going on. So we perform our own
  // expectations and wait at the end for the two consumers to receive
  // OnTracingDisabled.
  bool flushed_writer_1 = false;
  bool flushed_writer_2 = false;
  auto flush_correct_writer = [&](FlushRequestID flush_req_id,
                                  const DataSourceInstanceID* id, size_t,
                                  FlushFlags) {
    if (*id == id1) {
      flushed_writer_1 = true;
      writer1->Flush();
      producer->endpoint()->NotifyFlushComplete(flush_req_id);
    } else if (*id == id2) {
      flushed_writer_2 = true;
      writer2->Flush();
      producer->endpoint()->NotifyFlushComplete(flush_req_id);
    }
  };
  FlushFlags flush_flags(FlushFlags::Initiator::kTraced,
                         FlushFlags::Reason::kTraceStop);
  EXPECT_CALL(*producer, Flush(_, _, _, flush_flags))
      .WillOnce(flush_correct_writer)
      .WillOnce(flush_correct_writer);

  auto checkpoint_name = "on_tracing_disabled_consumer_1_and_2";
  auto on_tracing_disabled = task_runner.CreateCheckpoint(checkpoint_name);
  std::atomic<size_t> counter(0);
  EXPECT_CALL(*consumer_1, OnTracingDisabled(_)).WillOnce([&]() {
    if (++counter == 2u) {
      on_tracing_disabled();
    }
  });
  EXPECT_CALL(*consumer_2, OnTracingDisabled(_)).WillOnce([&]() {
    if (++counter == 2u) {
      on_tracing_disabled();
    }
  });

  EXPECT_CALL(*producer, StopDataSource(id1));
  EXPECT_CALL(*producer, StopDataSource(id2));

  task_runner.RunUntilCheckpoint(checkpoint_name, 1000);

  EXPECT_TRUE(flushed_writer_1);
  EXPECT_TRUE(flushed_writer_2);

  std::vector<protos::gen::TracePacket> trace1 = consumer_1->ReadBuffers();
  EXPECT_THAT(
      trace1,
      HasTriggerMode(protos::gen::TraceConfig::TriggerConfig::START_TRACING));
  EXPECT_THAT(GetReceivedTriggers(trace1), ElementsAre("trigger_name"));
  std::vector<protos::gen::TracePacket> trace2 = consumer_2->ReadBuffers();
  EXPECT_THAT(
      trace2,
      HasTriggerMode(protos::gen::TraceConfig::TriggerConfig::START_TRACING));
  EXPECT_THAT(GetReceivedTriggers(trace2),
              UnorderedElementsAre("trigger_name", "trigger_name_2"));
}

// Creates a tracing session with a START_TRACING trigger and checks that the
// received_triggers are emitted as packets.
TEST_F(TracingServiceImplTest, EmitTriggersWithStartTracingTrigger) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer", /* uid = */ 123u);

  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::START_TRACING);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  trigger->set_stop_delay_ms(1);
  trigger->set_producer_name_regex("mock_produc[e-r]+");

  trigger_config->set_trigger_timeout_ms(30000);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");

  // The trace won't start until we send the trigger since we have a
  // START_TRACING trigger defined.
  std::vector<std::string> req;
  req.push_back("trigger_name");
  req.push_back("trigger_name_2");
  req.push_back("trigger_name_3");
  producer->endpoint()->ActivateTriggers(req);

  producer->WaitForDataSourceStart("ds_1");
  auto writer1 = producer->CreateTraceWriter("ds_1");
  producer->ExpectFlush(writer1.get());
  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();

  auto packets = consumer->ReadBuffers();
  EXPECT_THAT(
      packets,
      HasTriggerMode(protos::gen::TraceConfig::TriggerConfig::START_TRACING));
  EXPECT_THAT(GetReceivedTriggers(packets), ElementsAre("trigger_name"));
  EXPECT_THAT(GetAuthoritativeTriggers(packets), ElementsAre("trigger_name"));
}

// Creates a tracing session with a STOP_TRACING trigger and checks that the
// received_triggers are emitted as packets.
TEST_F(TracingServiceImplTest, EmitTriggersWithStopTracingTrigger) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer", /* uid = */ 321u);

  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::STOP_TRACING);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  trigger->set_stop_delay_ms(1);
  trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name_3");
  trigger->set_stop_delay_ms(30000);

  trigger_config->set_trigger_timeout_ms(30000);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  // The trace won't start until we send the trigger since we have a
  // START_TRACING trigger defined.
  std::vector<std::string> req;
  req.push_back("trigger_name");
  req.push_back("trigger_name_2");
  req.push_back("trigger_name_3");
  producer->endpoint()->ActivateTriggers(req);

  auto writer1 = producer->CreateTraceWriter("ds_1");
  producer->ExpectFlush(writer1.get());
  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();

  auto packets = consumer->ReadBuffers();
  EXPECT_THAT(
      packets,
      HasTriggerMode(protos::gen::TraceConfig::TriggerConfig::STOP_TRACING));
  EXPECT_THAT(GetReceivedTriggers(packets),
              UnorderedElementsAre("trigger_name", "trigger_name_3"));
  // Only the first trigger is the one that stopped the trace.
  EXPECT_THAT(
      packets,
      Contains(Property(
          &protos::gen::TracePacket::authoritative_trigger,
          AllOf(
              Property(&protos::gen::Trigger::trigger_name, Eq("trigger_name")),
              Property(&protos::gen::Trigger::producer_name,
                       Eq("mock_producer")),
              Property(&protos::gen::Trigger::trusted_producer_uid, Eq(321)),
              Property(&protos::gen::Trigger::stop_delay_ms, Eq(1u)),
              Property(&protos::gen::Trigger::trigger_mode,
                       Eq(static_cast<int32_t>(
                           TraceConfig::TriggerConfig::STOP_TRACING)))))));
  EXPECT_THAT(GetAuthoritativeTriggers(packets), ElementsAre("trigger_name"));

  EXPECT_THAT(packets,
              IsSupersetOf(
                  {Property(&protos::gen::TracePacket::trigger,
                            AllOf(Property(&protos::gen::Trigger::trigger_name,
                                           Eq("trigger_name")),
                                  Property(&protos::gen::Trigger::stop_delay_ms,
                                           Eq(1u)))),
                   Property(&protos::gen::TracePacket::trigger,
                            AllOf(Property(&protos::gen::Trigger::trigger_name,
                                           Eq("trigger_name_3")),
                                  Property(&protos::gen::Trigger::stop_delay_ms,
                                           Eq(30000u))))}));
}

// Creates a tracing session with a STOP_TRACING trigger and checks that the
// received_triggers are emitted as packets even ones after the initial
// ReadBuffers() call.
TEST_F(TracingServiceImplTest, EmitTriggersRepeatedly) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  // Create two data sources but enable only one of them.
  producer->RegisterDataSource("ds_1");
  producer->RegisterDataSource("ds_2");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::STOP_TRACING);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  trigger->set_stop_delay_ms(1);
  trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name_2");
  trigger->set_stop_delay_ms(1);

  trigger_config->set_trigger_timeout_ms(30000);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  // The trace won't start until we send the trigger. since we have a
  // START_TRACING trigger defined.
  producer->endpoint()->ActivateTriggers({"trigger_name"});

  auto packets = consumer->ReadBuffers();
  EXPECT_THAT(
      packets,
      HasTriggerMode(protos::gen::TraceConfig::TriggerConfig::STOP_TRACING));
  EXPECT_THAT(GetReceivedTriggers(packets), ElementsAre("trigger_name"));
  EXPECT_THAT(GetAuthoritativeTriggers(packets), ElementsAre("trigger_name"));

  // Send a new trigger.
  producer->endpoint()->ActivateTriggers({"trigger_name_2"});

  auto writer1 = producer->CreateTraceWriter("ds_1");
  producer->ExpectFlush(writer1.get());
  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();

  packets = consumer->ReadBuffers();
  // We don't rewrite the old trigger.
  EXPECT_THAT(GetReceivedTriggers(packets), ElementsAre("trigger_name_2"));
  // The authoritative trigger is emitted only once and doesn't change.
  EXPECT_THAT(GetAuthoritativeTriggers(packets), IsEmpty());
}

// Creates a tracing session with a STOP_TRACING trigger and checks that the
// session is cleaned up after |trigger_timeout_ms|.
TEST_F(TracingServiceImplTest, StopTracingTriggerTimeout) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::STOP_TRACING);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");

  trigger_config->set_trigger_timeout_ms(1);

  consumer->EnableTracing(trace_config);

  // The trace won't return data because there has been no trigger
  EXPECT_THAT(consumer->ReadBuffers(), IsEmpty());

  consumer->WaitForTracingDisabled();

  // The trace won't return data because there has been no trigger
  EXPECT_THAT(consumer->ReadBuffers(), IsEmpty());
}

// Creates a tracing session with a STOP_TRACING trigger and checks that the
// session returns data after a trigger is received, but only what is currently
// in the buffer.
TEST_F(TracingServiceImplTest, StopTracingTriggerRingBuffer) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  // Create two data sources but enable only one of them.
  producer->RegisterDataSource("ds_1");
  producer->RegisterDataSource("ds_2");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::STOP_TRACING);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  trigger->set_stop_delay_ms(1);

  trigger_config->set_trigger_timeout_ms(8.64e+7);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  // The trace won't return data until unless we send a trigger at this point.
  EXPECT_THAT(consumer->ReadBuffers(), IsEmpty());

  // We write into the buffer a large packet which takes up the whole buffer. We
  // then add a bunch of smaller ones which causes the larger packet to be
  // dropped. After we activate the session we should only see a bunch of the
  // smaller ones.
  static const size_t kNumTestPackets = 10;
  static const char kPayload[] = "1234567890abcdef-";

  auto writer = producer->CreateTraceWriter("ds_1");
  // Buffer is 1kb so we write a packet which is slightly smaller so it fits in
  // the buffer.
  const std::string large_payload(1024 * 128 - 20, 'a');
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str(large_payload.c_str(), large_payload.size());
  }

  // Now we add a bunch of data before the trigger and after.
  for (size_t i = 0; i < kNumTestPackets; i++) {
    if (i == kNumTestPackets / 2) {
      std::vector<std::string> req;
      req.push_back("trigger_name");
      producer->endpoint()->ActivateTriggers(req);
    }
    auto tp = writer->NewTracePacket();
    std::string payload(kPayload);
    payload.append(std::to_string(i));
    tp->set_for_testing()->set_str(payload.c_str(), payload.size());
  }
  producer->ExpectFlush(writer.get());

  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();

  auto packets = consumer->ReadBuffers();
  EXPECT_THAT(GetReceivedTriggers(packets), ElementsAre("trigger_name"));
  EXPECT_LT(kNumTestPackets, packets.size());
  // We expect for the TraceConfig preamble packet to be there correctly and
  // then we expect each payload to be there, but not the |large_payload|
  // packet.
  EXPECT_THAT(
      packets,
      HasTriggerMode(protos::gen::TraceConfig::TriggerConfig::STOP_TRACING));
  for (size_t i = 0; i < kNumTestPackets; i++) {
    std::string payload = kPayload;
    payload += std::to_string(i);
    EXPECT_THAT(packets,
                Contains(Property(
                    &protos::gen::TracePacket::for_testing,
                    Property(&protos::gen::TestEvent::str, Eq(payload)))));
  }

  // The large payload was overwritten before we trigger and ReadBuffers so it
  // should not be in the returned data.
  EXPECT_THAT(packets,
              Not(Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq(large_payload))))));
}

// Creates a tracing session with a STOP_TRACING trigger and checks that the
// session only cleans up once even with multiple triggers.
TEST_F(TracingServiceImplTest, StopTracingTriggerMultipleTriggers) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  // Create two data sources but enable only one of them.
  producer->RegisterDataSource("ds_1");
  producer->RegisterDataSource("ds_2");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::STOP_TRACING);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  trigger->set_stop_delay_ms(1);
  trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name_2");
  trigger->set_stop_delay_ms(8.64e+7);

  trigger_config->set_trigger_timeout_ms(8.64e+7);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  // The trace won't return data until unless we send a trigger at this point.
  EXPECT_THAT(consumer->ReadBuffers(), IsEmpty());

  std::vector<std::string> req;
  req.push_back("trigger_name");
  req.push_back("trigger_name_3");
  req.push_back("trigger_name_2");
  producer->endpoint()->ActivateTriggers(req);

  auto writer = producer->CreateTraceWriter("ds_1");
  producer->ExpectFlush(writer.get());

  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();
  std::vector<protos::gen::TracePacket> packets = consumer->ReadBuffers();
  EXPECT_THAT(
      packets,
      HasTriggerMode(protos::gen::TraceConfig::TriggerConfig::STOP_TRACING));
  EXPECT_THAT(GetReceivedTriggers(packets),
              UnorderedElementsAre("trigger_name", "trigger_name_2"));
}

TEST_F(TracingServiceImplTest, SecondTriggerHitsLimit) {
  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);

  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::STOP_TRACING);
  trigger_config->set_trigger_timeout_ms(8.64e+7);

  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  trigger->set_stop_delay_ms(1);
  trigger->set_max_per_24_h(1);

  auto* ds = trace_config.add_data_sources()->mutable_config();

  // First session.
  {
    std::unique_ptr<MockProducer> producer = CreateMockProducer();
    producer->Connect(svc.get(), "mock_producer_a");
    producer->RegisterDataSource("data_source_a");

    std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
    consumer->Connect(svc.get());

    ds->set_name("data_source_a");
    consumer->EnableTracing(trace_config);
    producer->WaitForTracingSetup();

    producer->WaitForDataSourceSetup("data_source_a");
    producer->WaitForDataSourceStart("data_source_a");

    std::vector<std::string> req;
    req.push_back("trigger_name");
    producer->endpoint()->ActivateTriggers(req);

    auto writer = producer->CreateTraceWriter("data_source_a");
    producer->ExpectFlush(writer.get());

    producer->WaitForDataSourceStop("data_source_a");
    consumer->WaitForTracingDisabled();
    std::vector<protos::gen::TracePacket> packets = consumer->ReadBuffers();
    EXPECT_THAT(
        packets,
        HasTriggerMode(protos::gen::TraceConfig::TriggerConfig::STOP_TRACING));
    EXPECT_THAT(GetReceivedTriggers(packets), ElementsAre("trigger_name"));
  }

  AdvanceTimeAndRunUntilIdle(23 * 60 * 60 * 1000);  // 23h

  // Second session.
  {
    std::unique_ptr<MockProducer> producer = CreateMockProducer();
    producer->Connect(svc.get(), "mock_producer_b");
    producer->RegisterDataSource("data_source_b");

    std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
    consumer->Connect(svc.get());

    ds->set_name("data_source_b");
    consumer->EnableTracing(trace_config);
    producer->WaitForTracingSetup();

    producer->WaitForDataSourceSetup("data_source_b");
    producer->WaitForDataSourceStart("data_source_b");

    std::vector<std::string> req;
    req.push_back("trigger_name");
    producer->endpoint()->ActivateTriggers(req);

    consumer->DisableTracing();

    producer->WaitForDataSourceStop("data_source_b");
    consumer->WaitForTracingDisabled();
    // When triggers are not hit, the tracing session doesn't return any data.
    EXPECT_THAT(consumer->ReadBuffers(), IsEmpty());

    consumer->FreeBuffers();
  }
}

TEST_F(TracingServiceImplTest, SecondTriggerDoesntHitLimit) {
  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);

  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::STOP_TRACING);
  trigger_config->set_trigger_timeout_ms(8.64e+7);

  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  trigger->set_stop_delay_ms(1);
  trigger->set_max_per_24_h(1);

  auto* ds = trace_config.add_data_sources()->mutable_config();

  // First session.
  {
    std::unique_ptr<MockProducer> producer = CreateMockProducer();
    producer->Connect(svc.get(), "mock_producer_a");
    producer->RegisterDataSource("data_source_a");

    std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
    consumer->Connect(svc.get());

    ds->set_name("data_source_a");
    consumer->EnableTracing(trace_config);
    producer->WaitForTracingSetup();

    producer->WaitForDataSourceSetup("data_source_a");
    producer->WaitForDataSourceStart("data_source_a");

    std::vector<std::string> req;
    req.push_back("trigger_name");
    producer->endpoint()->ActivateTriggers(req);

    auto writer = producer->CreateTraceWriter("data_source_a");
    producer->ExpectFlush(writer.get());

    producer->WaitForDataSourceStop("data_source_a");
    consumer->WaitForTracingDisabled();
    std::vector<protos::gen::TracePacket> packets = consumer->ReadBuffers();
    EXPECT_THAT(
        packets,
        HasTriggerMode(protos::gen::TraceConfig::TriggerConfig::STOP_TRACING));
    EXPECT_THAT(GetReceivedTriggers(packets), ElementsAre("trigger_name"));
  }

  AdvanceTimeAndRunUntilIdle(24 * 60 * 60 * 1000);  // 24h

  // Second session.
  {
    std::unique_ptr<MockProducer> producer = CreateMockProducer();
    producer->Connect(svc.get(), "mock_producer_b");
    producer->RegisterDataSource("data_source_b");

    std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
    consumer->Connect(svc.get());

    ds->set_name("data_source_b");
    consumer->EnableTracing(trace_config);
    producer->WaitForTracingSetup();

    producer->WaitForDataSourceSetup("data_source_b");
    producer->WaitForDataSourceStart("data_source_b");

    std::vector<std::string> req;
    req.push_back("trigger_name");
    producer->endpoint()->ActivateTriggers(req);

    auto writer = producer->CreateTraceWriter("data_source_b");
    producer->ExpectFlush(writer.get());

    producer->WaitForDataSourceStop("data_source_b");
    consumer->WaitForTracingDisabled();
    std::vector<protos::gen::TracePacket> packets = consumer->ReadBuffers();
    EXPECT_THAT(
        packets,
        HasTriggerMode(protos::gen::TraceConfig::TriggerConfig::STOP_TRACING));
    EXPECT_THAT(GetReceivedTriggers(packets), ElementsAre("trigger_name"));
  }
}

TEST_F(TracingServiceImplTest, SkipProbability) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("data_source");
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::STOP_TRACING);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  trigger->set_stop_delay_ms(1);
  trigger->set_skip_probability(0.15);

  trigger_config->set_trigger_timeout_ms(8.64e+7);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::vector<std::string> req;
  req.push_back("trigger_name");

  // This is below the probability of 0.15 so should be skipped.
  EXPECT_CALL(*mock_random_, GetValue).WillOnce(Return(0.14));
  producer->endpoint()->ActivateTriggers(req);

  // When triggers are not hit, the tracing session doesn't return any data.
  EXPECT_THAT(consumer->ReadBuffers(), IsEmpty());

  // This is above the probability of 0.15 so should be allowed.
  EXPECT_CALL(*mock_random_, GetValue).WillOnce(Return(0.16));
  producer->endpoint()->ActivateTriggers(req);

  auto writer = producer->CreateTraceWriter("data_source");
  producer->ExpectFlush(writer.get());

  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
  std::vector<protos::gen::TracePacket> packets = consumer->ReadBuffers();
  EXPECT_THAT(
      packets,
      HasTriggerMode(protos::gen::TraceConfig::TriggerConfig::STOP_TRACING));
  EXPECT_THAT(GetReceivedTriggers(packets), ElementsAre("trigger_name"));
}

// Creates a tracing session with a CLONE_SNAPSHOT trigger and checks that
// ReadBuffer calls on it return consistently no data (as in the case of
// STOP_TRACING with no triggers hit) to avoid double uploads (b/290799105 and
// b/290798988).
TEST_F(TracingServiceImplTest, CloneSnapshotTriggers) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::CLONE_SNAPSHOT);
  trigger_config->set_trigger_timeout_ms(8.64e+7);
  for (int i = 0; i < 3; i++) {
    auto* trigger = trigger_config->add_triggers();
    trigger->set_name("trigger_" + std::to_string(i));
    trigger->set_stop_delay_ms(1);
  }

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  EXPECT_THAT(consumer->ReadBuffers(), IsEmpty());

  auto writer = producer->CreateTraceWriter("ds_1");

  std::optional<TracingSessionID> orig_tsid;

  // Iterate over a sequence of trigger + CloneSession, to emulate a long trace
  // receiving different triggers and being cloned several times.
  for (int iter = 0; iter < 3; iter++) {
    std::string trigger_name = "trigger_" + std::to_string(iter);
    producer->endpoint()->ActivateTriggers({trigger_name});

    // Reading the original trace session should always return nothing. Only the
    // cloned sessions should return data.
    EXPECT_THAT(consumer->ReadBuffers(), IsEmpty());

    // Now clone the session and check that the cloned session has the triggers.
    std::unique_ptr<MockConsumer> clone_cons = CreateMockConsumer();
    clone_cons->Connect(svc.get());
    if (!orig_tsid) {
      orig_tsid = GetLastTracingSessionId(clone_cons.get());
    }

    std::string checkpoint_name = "clone_done_" + std::to_string(iter);
    auto clone_done = task_runner.CreateCheckpoint(checkpoint_name);
    EXPECT_CALL(*clone_cons, OnSessionCloned(_)).WillOnce(clone_done);
    clone_cons->CloneSession(*orig_tsid);
    // CloneSession() will implicitly issue a flush. Linearize with that.
    producer->ExpectFlush(writer.get());
    task_runner.RunUntilCheckpoint(checkpoint_name);

    // Read the cloned session and ensure it only contains the last trigger
    // (i.e. check that the trigger history is reset after each clone and
    // doesn't pile up).
    auto packets = clone_cons->ReadBuffers();
    auto expect_received_trigger = [](const std::string& name) {
      return Contains(
          Property(&protos::gen::TracePacket::trigger,
                   Property(&protos::gen::Trigger::trigger_name, Eq(name))));
    };
    EXPECT_THAT(packets, expect_received_trigger(trigger_name));
    EXPECT_THAT(
        packets,
        Not(expect_received_trigger("trigger_" + std::to_string(iter - 1))));

    // The clone was not requested with a clone trigger, so it doesn't have
    // an authoritative trigger.
    EXPECT_THAT(GetAuthoritativeTriggers(packets), IsEmpty());
  }  // for (iter)

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, LockdownMode) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer_sameuid",
                    base::GetCurrentUserId());
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  trace_config.set_lockdown_mode(TraceConfig::LOCKDOWN_SET);
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<MockProducer> producer_otheruid = CreateMockProducer();
  auto x = svc->ConnectProducer(
      producer_otheruid.get(),
      ClientIdentity(base::GetCurrentUserId() + 1, base::GetProcessId()),
      "mock_producer_ouid");
  EXPECT_CALL(*producer_otheruid, OnConnect()).Times(0);
  task_runner.RunUntilIdle();
  Mock::VerifyAndClearExpectations(producer_otheruid.get());

  consumer->DisableTracing();
  consumer->FreeBuffers();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  trace_config.set_lockdown_mode(TraceConfig::LOCKDOWN_CLEAR);
  consumer->EnableTracing(trace_config);
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<MockProducer> producer_otheruid2 = CreateMockProducer();
  producer_otheruid->Connect(svc.get(), "mock_producer_ouid2",
                             base::GetCurrentUserId() + 1);

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, MachineNameFilter) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer1 = CreateMockProducer();
  producer1->Connect(svc.get(), "mock_producer_1");
  producer1->RegisterDataSource("data_source");

  std::unique_ptr<MockProducer> producer2 = CreateMockProducer();
  producer2->Connect(svc.get(), "mock_producer_2", /*uid=*/42, /*pid=*/1025,
                     /*machine_id=*/1234, "machine2");
  producer2->RegisterDataSource("data_source");

  std::unique_ptr<MockProducer> producer3 = CreateMockProducer();
  producer3->Connect(svc.get(), "mock_producer_3", /*uid=*/42, /*pid=*/1025,
                     /*machine_id=*/5678, "machine3");
  producer3->RegisterDataSource("data_source");
  producer3->RegisterDataSource("unused_data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* data_source = trace_config.add_data_sources();
  data_source->mutable_config()->set_name("data_source");
  *data_source->add_machine_name_filter() = "host";

  // Enable tracing with only mock_producer_1 enabled;
  // the rest should not start up.
  consumer->EnableTracing(trace_config);

  producer1->WaitForTracingSetup();
  producer1->WaitForDataSourceSetup("data_source");
  producer1->WaitForDataSourceStart("data_source");

  EXPECT_CALL(*producer2, OnConnect()).Times(0);
  EXPECT_CALL(*producer3, OnConnect()).Times(0);
  task_runner.RunUntilIdle();
  Mock::VerifyAndClearExpectations(producer2.get());
  Mock::VerifyAndClearExpectations(producer3.get());

  consumer->DisableTracing();
  consumer->FreeBuffers();
  producer1->WaitForDataSourceStop("data_source");

  consumer->WaitForTracingDisabled();

  task_runner.RunUntilIdle();
}

TEST_F(TracingServiceImplTest, MachineNameFilterWithTwoMachines) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer1 = CreateMockProducer();
  producer1->Connect(svc.get(), "mock_producer_1");
  producer1->RegisterDataSource("data_source");

  std::unique_ptr<MockProducer> producer2 = CreateMockProducer();
  producer2->Connect(svc.get(), "mock_producer_2", /*uid=*/42, /*pid=*/1025,
                     /*machine_id=*/1234, "machine2");
  producer2->RegisterDataSource("data_source");

  std::unique_ptr<MockProducer> producer3 = CreateMockProducer();
  producer3->Connect(svc.get(), "mock_producer_3", /*uid=*/42, /*pid=*/1025,
                     /*machine_id=*/5678, "machine3");
  producer3->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* data_source = trace_config.add_data_sources();
  data_source->mutable_config()->set_name("data_source");
  *data_source->add_machine_name_filter() = "host";
  *data_source->add_machine_name_filter() = "machine2";

  // Enable tracing with only mock_producer_1 enabled;
  // the rest should not start up.
  consumer->EnableTracing(trace_config);

  producer1->WaitForTracingSetup();
  producer1->WaitForDataSourceSetup("data_source");

  producer2->WaitForTracingSetup();
  producer2->WaitForDataSourceSetup("data_source");

  producer1->WaitForDataSourceStart("data_source");
  producer2->WaitForDataSourceStart("data_source");

  EXPECT_CALL(*producer3, OnConnect()).Times(0);
  task_runner.RunUntilIdle();
  Mock::VerifyAndClearExpectations(producer2.get());
  Mock::VerifyAndClearExpectations(producer3.get());

  consumer->DisableTracing();
  consumer->FreeBuffers();
  producer1->WaitForDataSourceStop("data_source");
  producer2->WaitForDataSourceStop("data_source");

  consumer->WaitForTracingDisabled();

  task_runner.RunUntilIdle();
}

TEST_F(TracingServiceImplTest, MachineNameFilterWithHostExternalName) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer1 = CreateMockProducer();
  producer1->Connect(svc.get(), "mock_producer_1", /*uid=*/42, /*pid=*/1025,
                     kDefaultMachineID, "machine1");
  producer1->RegisterDataSource("data_source");

  std::unique_ptr<MockProducer> producer2 = CreateMockProducer();
  producer2->Connect(svc.get(), "mock_producer_2", /*uid=*/42, /*pid=*/1025,
                     /*machine_id=*/1234, "machine2");
  producer2->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* data_source = trace_config.add_data_sources();
  data_source->mutable_config()->set_name("data_source");
  *data_source->add_machine_name_filter() = "machine1";

  // Enable tracing with only mock_producer_1 enabled;
  // the rest should not start up.
  consumer->EnableTracing(trace_config);

  producer1->WaitForTracingSetup();
  producer1->WaitForDataSourceSetup("data_source");
  producer1->WaitForDataSourceStart("data_source");

  EXPECT_CALL(*producer2, OnConnect()).Times(0);
  task_runner.RunUntilIdle();
  Mock::VerifyAndClearExpectations(producer2.get());

  consumer->DisableTracing();
  consumer->FreeBuffers();
  producer1->WaitForDataSourceStop("data_source");

  consumer->WaitForTracingDisabled();

  task_runner.RunUntilIdle();
  base::UnsetEnv("PERFETTO_MACHINE_NAME");
}

TEST_F(TracingServiceImplTest, MachineFilterDefault) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer_host = CreateMockProducer();
  producer_host->Connect(svc.get(), "producer_host");
  producer_host->RegisterDataSource("data_source");

  std::unique_ptr<MockProducer> producer_m2 = CreateMockProducer();
  producer_m2->Connect(svc.get(), "producer_m2", /*uid=*/42, /*pid=*/1025,
                       /*machine_id=*/1234, "machine2");
  producer_m2->RegisterDataSource("data_source");

  std::unique_ptr<MockProducer> producer_m3 = CreateMockProducer();
  producer_m3->Connect(svc.get(), "producer_m3", /*uid=*/42, /*pid=*/1025,
                       /*machine_id=*/5678, "machine3");
  producer_m3->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* data_source = trace_config.add_data_sources();
  data_source->mutable_config()->set_name("data_source");

  //
  // No machine_name_filter, only the host machine producer should match
  // (default changed in perfetto v54).
  //

  consumer->EnableTracing(trace_config);

  producer_host->WaitForTracingSetup();
  producer_host->WaitForDataSourceSetup("data_source");
  producer_host->WaitForDataSourceStart("data_source");

  // Remote producers should not be started
  EXPECT_CALL(*producer_m2, OnConnect()).Times(0);
  EXPECT_CALL(*producer_m3, OnConnect()).Times(0);

  task_runner.RunUntilIdle();
  Mock::VerifyAndClearExpectations(producer_m2.get());
  Mock::VerifyAndClearExpectations(producer_m3.get());

  consumer->DisableTracing();
  consumer->FreeBuffers();
  producer_host->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  task_runner.RunUntilIdle();
}

TEST_F(TracingServiceImplTest, MachineFilterDefaultOverride) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer_host = CreateMockProducer();
  producer_host->Connect(svc.get(), "producer_host");
  producer_host->RegisterDataSource("data_source");

  std::unique_ptr<MockProducer> producer_m2 = CreateMockProducer();
  producer_m2->Connect(svc.get(), "producer_m2", /*uid=*/42, /*pid=*/1025,
                       /*machine_id=*/1234, "machine2");
  producer_m2->RegisterDataSource("data_source");

  std::unique_ptr<MockProducer> producer_m3 = CreateMockProducer();
  producer_m3->Connect(svc.get(), "producer_m3", /*uid=*/42, /*pid=*/1025,
                       /*machine_id=*/5678, "machine3");
  producer_m3->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* data_source = trace_config.add_data_sources();
  data_source->mutable_config()->set_name("data_source");
  trace_config.set_trace_all_machines(true);

  //
  // Expect all producers to match due to |trace_all_machines: true|.
  //

  consumer->EnableTracing(trace_config);

  producer_host->WaitForTracingSetup();
  producer_host->WaitForDataSourceSetup("data_source");
  producer_m2->WaitForTracingSetup();
  producer_m2->WaitForDataSourceSetup("data_source");
  producer_m3->WaitForTracingSetup();
  producer_m3->WaitForDataSourceSetup("data_source");

  producer_host->WaitForDataSourceStart("data_source");
  producer_m2->WaitForDataSourceStart("data_source");
  producer_m3->WaitForDataSourceStart("data_source");

  consumer->DisableTracing();
  consumer->FreeBuffers();
  producer_host->WaitForDataSourceStop("data_source");
  producer_m2->WaitForDataSourceStop("data_source");
  producer_m3->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  task_runner.RunUntilIdle();
}

TEST_F(TracingServiceImplTest, ProducerNameFilterChange) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer1 = CreateMockProducer();
  producer1->Connect(svc.get(), "mock_producer_1");
  producer1->RegisterDataSource("data_source");

  std::unique_ptr<MockProducer> producer2 = CreateMockProducer();
  producer2->Connect(svc.get(), "mock_producer_2");
  producer2->RegisterDataSource("data_source");

  std::unique_ptr<MockProducer> producer3 = CreateMockProducer();
  producer3->Connect(svc.get(), "mock_producer_3");
  producer3->RegisterDataSource("data_source");
  producer3->RegisterDataSource("unused_data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* data_source = trace_config.add_data_sources();
  data_source->mutable_config()->set_name("data_source");
  *data_source->add_producer_name_filter() = "mock_producer_1";

  // Enable tracing with only mock_producer_1 enabled;
  // the rest should not start up.
  consumer->EnableTracing(trace_config);

  producer1->WaitForTracingSetup();
  producer1->WaitForDataSourceSetup("data_source");
  producer1->WaitForDataSourceStart("data_source");

  EXPECT_CALL(*producer2, OnConnect()).Times(0);
  EXPECT_CALL(*producer3, OnConnect()).Times(0);
  task_runner.RunUntilIdle();
  Mock::VerifyAndClearExpectations(producer2.get());
  Mock::VerifyAndClearExpectations(producer3.get());

  // Enable mock_producer_2, the third one should still
  // not get connected.
  *data_source->add_producer_name_regex_filter() = ".*_producer_[2]";
  consumer->ChangeTraceConfig(trace_config);

  producer2->WaitForTracingSetup();
  producer2->WaitForDataSourceSetup("data_source");
  producer2->WaitForDataSourceStart("data_source");

  // Enable mock_producer_3 but also try to do an
  // unsupported change (adding a new data source);
  // mock_producer_3 should get enabled but not
  // for the new data source.
  *data_source->add_producer_name_filter() = "mock_producer_3";
  auto* dummy_data_source = trace_config.add_data_sources();
  dummy_data_source->mutable_config()->set_name("unused_data_source");
  *dummy_data_source->add_producer_name_filter() = "mock_producer_3";

  consumer->ChangeTraceConfig(trace_config);

  producer3->WaitForTracingSetup();
  EXPECT_CALL(*producer3, SetupDataSource(_, _)).Times(1);
  EXPECT_CALL(*producer3, StartDataSource(_, _)).Times(1);
  task_runner.RunUntilIdle();
  Mock::VerifyAndClearExpectations(producer3.get());

  consumer->DisableTracing();
  consumer->FreeBuffers();
  producer1->WaitForDataSourceStop("data_source");
  producer2->WaitForDataSourceStop("data_source");

  EXPECT_CALL(*producer3, StopDataSource(_)).Times(1);

  consumer->WaitForTracingDisabled();

  task_runner.RunUntilIdle();
  Mock::VerifyAndClearExpectations(producer3.get());
}

TEST_F(TracingServiceImplTest, ProducerNameFilterChangeTwoDataSources) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer1 = CreateMockProducer();
  producer1->Connect(svc.get(), "mock_producer_1");
  producer1->RegisterDataSource("data_source");

  std::unique_ptr<MockProducer> producer2 = CreateMockProducer();
  producer2->Connect(svc.get(), "mock_producer_2");
  producer2->RegisterDataSource("data_source");
  producer2->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* data_source = trace_config.add_data_sources();
  data_source->mutable_config()->set_name("data_source");
  *data_source->add_producer_name_filter() = "mock_producer_1";

  // Enable tracing with only mock_producer_1 enabled;
  // the rest should not start up.
  consumer->EnableTracing(trace_config);

  producer1->WaitForTracingSetup();
  EXPECT_CALL(*producer1, SetupDataSource(_, _)).Times(1);
  EXPECT_CALL(*producer1, StartDataSource(_, _)).Times(1);

  task_runner.RunUntilIdle();
  Mock::VerifyAndClearExpectations(producer1.get());
  Mock::VerifyAndClearExpectations(producer2.get());

  // Enable mock_producer_2, both instances of "data_source" should start
  *data_source->add_producer_name_regex_filter() = ".*_producer_[2]";
  consumer->ChangeTraceConfig(trace_config);

  producer2->WaitForTracingSetup();
  EXPECT_CALL(*producer2, SetupDataSource(_, _)).Times(2);
  EXPECT_CALL(*producer2, StartDataSource(_, _)).Times(2);

  task_runner.RunUntilIdle();
  Mock::VerifyAndClearExpectations(producer1.get());
  Mock::VerifyAndClearExpectations(producer2.get());

  consumer->DisableTracing();
  consumer->FreeBuffers();

  EXPECT_CALL(*producer1, StopDataSource(_)).Times(1);
  EXPECT_CALL(*producer2, StopDataSource(_)).Times(2);

  consumer->WaitForTracingDisabled();

  task_runner.RunUntilIdle();
  Mock::VerifyAndClearExpectations(producer1.get());
  Mock::VerifyAndClearExpectations(producer2.get());
}

TEST_F(TracingServiceImplTest, DisconnectConsumerWhileTracing) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  // Disconnecting the consumer while tracing should trigger data source
  // teardown.
  consumer.reset();
  producer->WaitForDataSourceStop("data_source");
}

TEST_F(TracingServiceImplTest, ReconnectProducerWhileTracing) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  // Disconnecting and reconnecting a producer with a matching data source.
  // The Producer should see that data source getting enabled again.
  producer.reset();
  producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer_2");
  producer->RegisterDataSource("data_source");
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");
}

// With no codec compiled in, a config that asks for compression must degrade to
// an uncompressed trace rather than dropping data.
#if !PERFETTO_BUILDFLAG(PERFETTO_ZLIB) && !PERFETTO_BUILDFLAG(PERFETTO_ZSTD)
TEST_F(TracingServiceImplTest, CompressionConfiguredButUnsupported) {
  InitializeSvcWithOpts({});

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4096);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  // Ask for compression in the config.
  trace_config.set_compression_type(TraceConfig::COMPRESSION_TYPE_DEFLATE);
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload-1");
  }
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload-2");
  }

  writer->Flush();
  writer.reset();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  // The packets should NOT be compressed.
  std::vector<protos::gen::TracePacket> packets = consumer->ReadBuffers();
  EXPECT_THAT(packets, Not(IsEmpty()));
  EXPECT_THAT(
      packets,
      Each(Property(&protos::gen::TracePacket::has_compressed_packets, false)));
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("payload-1")))));
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("payload-2")))));
}
#endif  // !PERFETTO_BUILDFLAG(PERFETTO_ZLIB) &&
        // !PERFETTO_BUILDFLAG(PERFETTO_ZSTD)

#if PERFETTO_BUILDFLAG(PERFETTO_ZLIB)
TEST_F(TracingServiceImplTest, CompressionReadIpc) {
  TracingService::InitOpts init_opts;
  InitializeSvcWithOpts(init_opts);

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4096);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  trace_config.set_compression_type(TraceConfig::COMPRESSION_TYPE_DEFLATE);
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload-1");
  }
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload-2");
  }

  writer->Flush();
  writer.reset();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  std::vector<protos::gen::TracePacket> compressed_packets =
      consumer->ReadBuffers();
  EXPECT_THAT(compressed_packets, Not(IsEmpty()));
  EXPECT_THAT(compressed_packets, Each(PacketIsCompressed()));
  EXPECT_THAT(compressed_packets,
              Contains(Property(&protos::gen::TracePacket::compressed_packets,
                                Not(IsEmpty()))));

  // Test that the clock snapshot, trace config and trace uuid are NOT
  // compressed and can be read in clear.
  EXPECT_THAT(
      compressed_packets,
      Contains(Property(&protos::gen::TracePacket::has_clock_snapshot, true)));
  EXPECT_THAT(
      compressed_packets,
      Contains(Property(&protos::gen::TracePacket::trace_config,
                        Property(&protos::gen::TraceConfig::compression_type,
                                 Eq(TraceConfig::COMPRESSION_TYPE_DEFLATE)))));
  EXPECT_THAT(
      compressed_packets,
      Contains(Property(&protos::gen::TracePacket::has_trace_uuid, true)));

  // Test that system_info, trace_provenance, and data packets
  // ARE compressed (not in clear).
  EXPECT_THAT(
      compressed_packets,
      Each(Property(&protos::gen::TracePacket::has_system_info, false)));
  EXPECT_THAT(
      compressed_packets,
      Each(Property(&protos::gen::TracePacket::has_trace_provenance, false)));
  EXPECT_THAT(
      compressed_packets,
      Each(Property(&protos::gen::TracePacket::has_for_testing, false)));

  std::vector<protos::gen::TracePacket> decompressed_packets =
      DecompressTraceZlib(compressed_packets);
  EXPECT_THAT(
      decompressed_packets,
      Contains(Property(&protos::gen::TracePacket::has_system_info, true)));
  EXPECT_THAT(decompressed_packets,
              Contains(Property(&protos::gen::TracePacket::has_trace_provenance,
                                true)));
  EXPECT_THAT(decompressed_packets,
              Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload-1")))));
  EXPECT_THAT(decompressed_packets,
              Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload-2")))));
}

// Checks that the authoritative trigger is not compressed, while the other
// trigger packets are.
TEST_F(TracingServiceImplTest, CompressionAuthoritativeTriggerInClear) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  trace_config.set_compression_type(TraceConfig::COMPRESSION_TYPE_DEFLATE);
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::STOP_TRACING);
  trigger_config->set_trigger_timeout_ms(30000);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  trigger->set_stop_delay_ms(1);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  producer->endpoint()->ActivateTriggers({"trigger_name"});

  auto writer = producer->CreateTraceWriter("ds_1");
  producer->ExpectFlush(writer.get());
  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();

  std::vector<protos::gen::TracePacket> compressed_packets =
      consumer->ReadBuffers();
  EXPECT_THAT(GetAuthoritativeTriggers(compressed_packets),
              ElementsAre("trigger_name"));
}

// A config that selects zstd via `compression` but is served by a build without
// zstd must fall back to the legacy compression_type (DEFLATE), not emit an
// uncompressed trace. The output is therefore deflate-compressed.
#if !PERFETTO_BUILDFLAG(PERFETTO_ZSTD)
TEST_F(TracingServiceImplTest, CompressionConfigZstdFallsBackToLegacyDeflate) {
  InitializeSvcWithOpts({});

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4096);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  trace_config.set_compression_type(TraceConfig::COMPRESSION_TYPE_DEFLATE);
  trace_config.mutable_compression()->mutable_zstd();
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload-1");
  }
  writer->Flush();
  writer.reset();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  std::vector<protos::gen::TracePacket> compressed_packets =
      consumer->ReadBuffers();
  EXPECT_THAT(compressed_packets, Not(IsEmpty()));
  EXPECT_THAT(compressed_packets, Each(PacketIsCompressed()));
  // Decodes with the zlib (deflate) decompressor, proving the fall-through.
  std::vector<protos::gen::TracePacket> decompressed_packets =
      DecompressTraceZlib(compressed_packets);
  EXPECT_THAT(decompressed_packets,
              Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload-1")))));
}
#endif  // !PERFETTO_BUILDFLAG(PERFETTO_ZSTD)

// Deflate can be selected directly via the new config (compression.deflate),
// with no legacy compression_type set. The output is deflate-compressed.
TEST_F(TracingServiceImplTest, CompressionConfigDeflate) {
  TracingService::InitOpts init_opts;
  InitializeSvcWithOpts(init_opts);

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4096);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  trace_config.mutable_compression()->mutable_deflate();
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload-1");
  }
  writer->Flush();
  writer.reset();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  std::vector<protos::gen::TracePacket> compressed_packets =
      consumer->ReadBuffers();
  EXPECT_THAT(compressed_packets, Not(IsEmpty()));
  EXPECT_THAT(compressed_packets, Each(PacketIsCompressed()));
  std::vector<protos::gen::TracePacket> decompressed_packets =
      DecompressTraceZlib(compressed_packets);
  EXPECT_THAT(decompressed_packets,
              Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload-1")))));
}

// A compression field naming no codec this service understands (e.g. a newer
// config with a future codec) must not crash: it degrades to no compression.
TEST_F(TracingServiceImplTest, CompressionConfigUnknownCodecDoesNotCrash) {
  TracingService::InitOpts init_opts;
  InitializeSvcWithOpts(init_opts);

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4096);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  // compression is set but names no codec this service understands (as
  // an old service would observe a future codec's sub-message). No legacy
  // compression_type is set, so this degrades to no compression, not a crash.
  trace_config.mutable_compression();
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload-1");
  }
  writer->Flush();
  writer.reset();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  // No compression was applied; the packet is readable as-is (no crash).
  std::vector<protos::gen::TracePacket> packets = consumer->ReadBuffers();
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("payload-1")))));
}

TEST_F(TracingServiceImplTest, CompressionWriteIntoFile) {
  TracingService::InitOpts init_opts;
  InitializeSvcWithOpts(init_opts);

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4096);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  trace_config.set_write_into_file(true);
  trace_config.set_compression_type(TraceConfig::COMPRESSION_TYPE_DEFLATE);
  base::TempFile tmp_file = base::TempFile::Create().ValueOrDie();
  consumer->EnableTracing(trace_config, base::ScopedFile(dup(tmp_file.fd())));

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload-1");
  }
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload-2");
  }

  writer->Flush();
  writer.reset();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  // Verify the contents of the file.
  std::string trace_raw;
  ASSERT_TRUE(base::ReadFile(tmp_file.path().c_str(), &trace_raw));
  protos::gen::Trace trace;
  ASSERT_TRUE(trace.ParseFromString(trace_raw));
  EXPECT_THAT(trace.packet(), Not(IsEmpty()));
  EXPECT_THAT(trace.packet(), Each(PacketIsCompressed()));
  std::vector<protos::gen::TracePacket> decompressed_packets =
      DecompressTraceZlib(trace.packet());
  EXPECT_THAT(decompressed_packets,
              Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload-1")))));
  EXPECT_THAT(decompressed_packets,
              Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload-2")))));
}

TEST_F(TracingServiceImplTest, CloneSessionWithCompression) {
  TracingService::InitOpts init_opts;
  InitializeSvcWithOpts(init_opts);

  // The consumer the creates the initial tracing session.
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  // The consumer that clones it and reads back the data.
  std::unique_ptr<MockConsumer> consumer2 = CreateMockConsumer();
  consumer2->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(32);
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_1");
  trace_config.set_compression_type(TraceConfig::COMPRESSION_TYPE_DEFLATE);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_1");

  producer->WaitForDataSourceStart("ds_1");

  std::unique_ptr<TraceWriter> writer = producer->CreateTraceWriter("ds_1");

  // Add some data.
  static constexpr size_t kNumTestPackets = 20;
  for (size_t i = 0; i < kNumTestPackets; i++) {
    auto tp = writer->NewTracePacket();
    std::string payload("payload" + std::to_string(i));
    tp->set_for_testing()->set_str(payload.c_str(), payload.size());
    tp->set_timestamp(static_cast<uint64_t>(i));
  }

  auto clone_done = task_runner.CreateCheckpoint("clone_done");
  EXPECT_CALL(*consumer2, OnSessionCloned(_))
      .WillOnce(
          [clone_done](const Consumer::OnSessionClonedArgs&) { clone_done(); });
  consumer2->CloneSession(1);
  // CloneSession() will implicitly issue a flush. Linearize with that.
  FlushFlags expected_flags(FlushFlags::Initiator::kTraced,
                            FlushFlags::Reason::kTraceClone);
  producer->ExpectFlush(writer.get(), /*reply=*/true, expected_flags);
  task_runner.RunUntilCheckpoint("clone_done");

  // Delete the initial tracing session.
  consumer->DisableTracing();
  consumer->FreeBuffers();
  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();

  // Read back the cloned trace and check that it's compressed
  std::vector<protos::gen::TracePacket> compressed_packets =
      consumer2->ReadBuffers();
  EXPECT_THAT(compressed_packets, Not(IsEmpty()));
  EXPECT_THAT(compressed_packets, Each(PacketIsCompressed()));
}

#endif  // PERFETTO_BUILDFLAG(PERFETTO_ZLIB)

#if PERFETTO_BUILDFLAG(PERFETTO_ZSTD)
TEST_F(TracingServiceImplTest, CompressionZstdReadIpc) {
  TracingService::InitOpts init_opts;
  InitializeSvcWithOpts(init_opts);

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4096);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  trace_config.mutable_compression()->mutable_zstd();
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload-1");
  }
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload-2");
  }

  writer->Flush();
  writer.reset();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  std::vector<protos::gen::TracePacket> compressed_packets =
      consumer->ReadBuffers();
  EXPECT_THAT(compressed_packets, Not(IsEmpty()));
  EXPECT_THAT(compressed_packets, Each(PacketIsCompressed()));
  EXPECT_THAT(
      compressed_packets,
      Contains(Property(&protos::gen::TracePacket::zstd_compressed_packets,
                        Not(IsEmpty()))));
  EXPECT_THAT(
      compressed_packets,
      Contains(Property(&protos::gen::TracePacket::has_trace_uuid, true)));
  std::vector<protos::gen::TracePacket> decompressed_packets =
      DecompressTraceZstd(compressed_packets);
  EXPECT_THAT(decompressed_packets,
              Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload-1")))));
  EXPECT_THAT(decompressed_packets,
              Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload-2")))));
}

// An explicit zstd compression level from the TraceConfig must be plumbed
// through to the compressor and still produce a decodable trace.
TEST_F(TracingServiceImplTest, CompressionZstdConfiguredLevel) {
  TracingService::InitOpts init_opts;
  InitializeSvcWithOpts(init_opts);

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4096);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  trace_config.mutable_compression()->mutable_zstd()->set_level(19);
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload-1");
  }
  writer->Flush();
  writer.reset();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  std::vector<protos::gen::TracePacket> compressed_packets =
      consumer->ReadBuffers();
  EXPECT_THAT(compressed_packets, Not(IsEmpty()));
  EXPECT_THAT(compressed_packets, Each(PacketIsCompressed()));
  std::vector<protos::gen::TracePacket> decompressed_packets =
      DecompressTraceZstd(compressed_packets);
  EXPECT_THAT(decompressed_packets,
              Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload-1")))));
}
#endif  // PERFETTO_BUILDFLAG(PERFETTO_ZSTD)

#if PERFETTO_BUILDFLAG(PERFETTO_ZLIB) && PERFETTO_BUILDFLAG(PERFETTO_ZSTD)
// When both compressors are available, the zstd compression is used in
// preference to the legacy compression_type (deflate). The output is therefore
// zstd-compressed.
TEST_F(TracingServiceImplTest, CompressionConfigZstdUsedWhenAvailable) {
  TracingService::InitOpts init_opts;
  InitializeSvcWithOpts(init_opts);

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4096);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  trace_config.set_compression_type(TraceConfig::COMPRESSION_TYPE_DEFLATE);
  trace_config.mutable_compression()->mutable_zstd();
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload-1");
  }
  writer->Flush();
  writer.reset();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  std::vector<protos::gen::TracePacket> compressed_packets =
      consumer->ReadBuffers();
  EXPECT_THAT(compressed_packets, Not(IsEmpty()));
  EXPECT_THAT(compressed_packets, Each(PacketIsCompressed()));
  // Decodes with the zstd decompressor, proving the preference won.
  std::vector<protos::gen::TracePacket> decompressed_packets =
      DecompressTraceZstd(compressed_packets);
  EXPECT_THAT(decompressed_packets,
              Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload-1")))));
}
#endif  // PERFETTO_ZLIB && PERFETTO_ZSTD

TEST_F(TracingServiceImplTest, FlushStrategies) {
  constexpr uint32_t kDefaultWriteIntoFilePeriodMs = 5000;

  auto run_strategy_test = [&](const std::string& producer_name,
                               TraceConfig cfg, auto test_body) {
    InitializeSvcWithOpts({});
    ON_CALL(*mock_clock_, GetWallTimeNs).WillByDefault([&] {
      return mock_clock_displacement_;
    });

    std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
    consumer->Connect(svc.get());
    std::unique_ptr<MockProducer> producer = CreateMockProducer();
    producer->Connect(svc.get(), producer_name);
    producer->RegisterDataSource("data_source");

    base::TempFile tmp_file = base::TempFile::Create().ValueOrDie();
    consumer->EnableTracing(cfg, base::ScopedFile(dup(tmp_file.fd())));
    producer->WaitForTracingSetup();
    producer->WaitForDataSourceSetup("data_source");
    producer->WaitForDataSourceStart("data_source");

    test_body(producer.get());

    consumer->DisableTracing();
    producer->WaitForDataSourceStop("data_source");
    consumer->WaitForTracingDisabled();
  };

  // 1) Strategy: kOnWrite (via WRITE_FLUSH_ENABLED).
  // Verify that flush happens on every write period.
  {
    constexpr uint32_t kShortWritePeriodMs = 100;
    TraceConfig cfg;
    cfg.add_buffers()->set_size_kb(128);
    cfg.add_data_sources()->mutable_config()->set_name("data_source");
    cfg.set_write_into_file(true);
    cfg.set_file_write_period_ms(kShortWritePeriodMs);
    cfg.set_write_flush_mode(TraceConfig::WRITE_FLUSH_ENABLED);

    run_strategy_test(
        "mock_producer_on_write", cfg, [&](MockProducer* producer) {
          int flushes_seen = 0;
          auto checkpoint = task_runner.CreateCheckpoint("flushes_on_write");
          EXPECT_CALL(*producer, Flush(_, _, _, _))
              .WillRepeatedly([&](FlushRequestID flush_req_id,
                                  const DataSourceInstanceID*, size_t,
                                  FlushFlags flags) {
                EXPECT_EQ(flags.reason(), FlushFlags::Reason::kPeriodic);
                producer->endpoint()->NotifyFlushComplete(flush_req_id);
                if (++flushes_seen == 3)
                  checkpoint();
              });

          AdvanceTimeAndRunUntilIdle(kShortWritePeriodMs);
          EXPECT_EQ(flushes_seen, 1);
          AdvanceTimeAndRunUntilIdle(kShortWritePeriodMs);
          EXPECT_EQ(flushes_seen, 2);
          AdvanceTimeAndRunUntilIdle(kShortWritePeriodMs);
          task_runner.RunUntilCheckpoint("flushes_on_write");
          EXPECT_EQ(flushes_seen, 3);
        });
  }

  // 2) Strategy: kPeriodic (via WRITE_FLUSH_AUTO and period <= 5s).
  // Verify that flushes do NOT happen on write, but only periodically (every
  // 5s).
  {
    constexpr uint32_t kWritePeriodMs = 1000;
    TraceConfig cfg;
    cfg.add_buffers()->set_size_kb(128);
    cfg.add_data_sources()->mutable_config()->set_name("data_source");
    cfg.set_write_into_file(true);
    cfg.set_write_flush_mode(TraceConfig::WRITE_FLUSH_AUTO);
    cfg.set_file_write_period_ms(kWritePeriodMs);

    run_strategy_test(
        "mock_producer_periodic", cfg, [&](MockProducer* producer) {
          int flushes_seen = 0;
          auto checkpoint = task_runner.CreateCheckpoint("flushes_periodic");
          EXPECT_CALL(*producer, Flush(_, _, _, _))
              .WillRepeatedly([&](FlushRequestID flush_req_id,
                                  const DataSourceInstanceID*, size_t,
                                  FlushFlags flags) {
                EXPECT_EQ(flags.reason(), FlushFlags::Reason::kPeriodic);
                producer->endpoint()->NotifyFlushComplete(flush_req_id);
                if (++flushes_seen == 2)
                  checkpoint();
              });

          // Advance by write periods until we are just before the default 5s
          // threshold.
          for (uint32_t ms = kWritePeriodMs; ms < kDefaultWriteIntoFilePeriodMs;
               ms += kWritePeriodMs) {
            AdvanceTimeAndRunUntilIdle(kWritePeriodMs);
            EXPECT_EQ(flushes_seen, 0);
          }

          // Reaching the kDefaultWriteIntoFilePeriodMs threshold should trigger
          // the periodic flush.
          AdvanceTimeAndRunUntilIdle(kWritePeriodMs);
          EXPECT_EQ(flushes_seen, 1);

          // Advance another kDefaultWriteIntoFilePeriodMs
          AdvanceTimeAndRunUntilIdle(kDefaultWriteIntoFilePeriodMs);
          task_runner.RunUntilCheckpoint("flushes_periodic");
          EXPECT_EQ(flushes_seen, 2);
        });
  }
}

// Note: file_write_period_ms is set to a large enough to have exactly one flush
// of the tracing buffers (and therefore at most one synchronization section),
// unless the test runs unrealistically slowly, or the implementation of the
// tracing snapshot packets changes.
TEST_F(TracingServiceImplTest, WriteIntoFileAndStopOnMaxSize) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4096);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  trace_config.set_write_into_file(true);
  trace_config.set_file_write_period_ms(100000);  // 100s
  const uint64_t kMaxFileSize = 1024;
  trace_config.set_max_file_size_bytes(kMaxFileSize);
  base::TempFile tmp_file = base::TempFile::Create().ValueOrDie();
  consumer->EnableTracing(trace_config, base::ScopedFile(dup(tmp_file.fd())));

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  // The preamble packets are:
  // Trace start clock snapshot
  // Trace most recent clock snapshot
  // Trace synchronisation
  // TraceUuid
  // Config
  // SystemInfo
  // TraceProvenance
  // Tracing started (TracingServiceEvent)
  // All data source started (TracingServiceEvent)
  // Tracing disabled (TracingServiceEvent)
  static const int kNumPreamblePackets = 10;
  static const int kNumTestPackets = 9;
  static const char kPayload[] = "1234567890abcdef-";

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  // Tracing service will emit a preamble of packets (a synchronization section,
  // followed by a tracing config packet). The preamble and these test packets
  // should fit within kMaxFileSize.
  for (int i = 0; i < kNumTestPackets; i++) {
    auto tp = writer->NewTracePacket();
    std::string payload(kPayload);
    payload.append(std::to_string(i));
    tp->set_for_testing()->set_str(payload.c_str(), payload.size());
  }

  // Finally add a packet that overflows kMaxFileSize. This should cause the
  // implicit stop of the trace and should *not* be written in the trace.
  {
    auto tp = writer->NewTracePacket();
    char big_payload[kMaxFileSize] = "BIG!";
    tp->set_for_testing()->set_str(big_payload, sizeof(big_payload));
  }
  writer->Flush();
  writer.reset();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  // Verify the contents of the file.
  std::string trace_raw;
  ASSERT_TRUE(base::ReadFile(tmp_file.path().c_str(), &trace_raw));
  protos::gen::Trace trace;
  ASSERT_TRUE(trace.ParseFromString(trace_raw));

  ASSERT_EQ(trace.packet_size(), kNumPreamblePackets + kNumTestPackets);
  for (size_t i = 0; i < kNumTestPackets; i++) {
    const protos::gen::TracePacket& tp =
        trace.packet()[kNumPreamblePackets + i];
    ASSERT_EQ(kPayload + std::to_string(i++), tp.for_testing().str());
  }
}

TEST_F(TracingServiceImplTest, WriteIntoFileWithPath) {
  auto tmp_file = base::TempFile::Create().ValueOrDie();
  // Deletes the file (the service would refuse to overwrite an existing file)
  // without telling it to the underlying TempFile, so that its dtor will
  // unlink the file created by the service.
  unlink(tmp_file.path().c_str());

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4096);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  trace_config.set_write_into_file(true);
  trace_config.set_output_path(tmp_file.path());
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");
  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");

  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload");
  }
  writer->Flush();
  writer.reset();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  // Verify the contents of the file.
  std::string trace_raw;
  ASSERT_TRUE(base::ReadFile(tmp_file.path(), &trace_raw));
  protos::gen::Trace trace;
  ASSERT_TRUE(trace.ParseFromString(trace_raw));
  // ASSERT_EQ(trace.packet_size(), 33);
  EXPECT_THAT(trace.packet(),
              Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload")))));
}

TEST_F(TracingServiceImplTest, FlushBeforeWriteIntoFile) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("data_source");
  trace_config.set_write_into_file(true);
  trace_config.set_file_write_period_ms(10000);  // 10s
  // Flush before write into file is turned on by default.

  auto write_into_file_session_file = base::TempFile::Create().ValueOrDie();
  consumer->EnableTracing(
      trace_config, base::ScopedFile(dup(write_into_file_session_file.fd())));

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload #1");
  }
  // Don't manually flush writer, keep data in the producer buffer.

  producer->ExpectFlush(writer.get());
  AdvanceTimeAndRunUntilIdle(trace_config.file_write_period_ms());

  {
    protos::gen::Trace trace;
    ASSERT_TRUE(
        ParseNotEmptyTraceFromFile(write_into_file_session_file, trace));
    EXPECT_THAT(GetForTestingStrings(trace.packet()),
                ElementsAre("payload #1"));
  }
}

TEST_F(TracingServiceImplTest, NoFlushBeforeWriteIntoFile) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("data_source");
  trace_config.set_write_into_file(true);
  trace_config.set_file_write_period_ms(10000);  // 10s
  trace_config.set_write_flush_mode(TraceConfig::WRITE_FLUSH_DISABLED);

  auto write_into_file_session_file = base::TempFile::Create().ValueOrDie();
  consumer->EnableTracing(
      trace_config, base::ScopedFile(dup(write_into_file_session_file.fd())));

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload #1");
  }
  // Don't manually flush writer, keep data in the producer buffer.

  AdvanceTimeAndRunUntilIdle(trace_config.file_write_period_ms());

  {
    protos::gen::Trace trace;
    ASSERT_TRUE(
        ParseNotEmptyTraceFromFile(write_into_file_session_file, trace));
    EXPECT_THAT(GetForTestingStrings(trace.packet()), IsEmpty());
  }
}

TEST_F(TracingServiceImplTest, WriteIntoFileCloneSessionBeforeWrite) {
  if (!PERFETTO_FLAGS(BUFFER_CLONE_PRESERVE_READ_ITER)) {
    GTEST_SKIP() << "This test requires buffer_clone_preserve_read_iter=true";
  }

  auto write_into_file_session_file = base::TempFile::Create().ValueOrDie();
  auto cloned_session_file = base::TempFile::Create().ValueOrDie();

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockConsumer> clone_consumer = CreateMockConsumer();
  clone_consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("data_source");
  trace_config.set_write_into_file(true);
  trace_config.set_file_write_period_ms(100000);  // 100s

  consumer->EnableTracing(
      trace_config, base::ScopedFile(dup(write_into_file_session_file.fd())));

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload #1");
  }
  // Don't flush, keep data in the producer buffer.

  auto clone_done = task_runner.CreateCheckpoint("clone_done");
  EXPECT_CALL(*clone_consumer, OnSessionCloned(_))
      .WillOnce([clone_done](const Consumer::OnSessionClonedArgs& args) {
        ASSERT_TRUE(args.success);
        ASSERT_TRUE(args.error.empty());
        clone_done();
      });
  ConsumerEndpoint::CloneSessionArgs clone_args;
  clone_args.tsid = GetLastTracingSessionId(consumer.get());
  clone_args.output_file_fd = base::ScopedFile(dup(cloned_session_file.fd()));
  clone_consumer->endpoint()->CloneSession(std::move(clone_args));
  producer->ExpectFlush(writer.get());
  task_runner.RunUntilCheckpoint("clone_done");

  // Assert that clone doesn't trigger 'write_into_file' session to write it
  // buffers to file.
  ASSERT_EQ(base::GetFileSize(write_into_file_session_file.path()).value_or(-1),
            0ul);

  // ReadBuffers returns single service event, all the data is already written
  // into the file.
  auto clone_consumer_buffers = clone_consumer->ReadBuffers();
  EXPECT_EQ(clone_consumer_buffers.size(), 1ul);
  EXPECT_THAT(
      clone_consumer_buffers,
      HasLifecycleField(
          &protos::gen::TracingServiceEvent::read_tracing_buffers_completed));

  // Verify the content of the cloned session output file.
  {
    protos::gen::Trace trace;
    ASSERT_TRUE(ParseNotEmptyTraceFromFile(cloned_session_file, trace));
    EXPECT_THAT(GetForTestingStrings(trace.packet()),
                ElementsAre("payload #1"));
  }

  // Write more data to the 'write_into_file' session after the clone.
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload #2");
  }
  writer->Flush();
  writer.reset();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  {
    protos::gen::Trace trace;
    ASSERT_TRUE(
        ParseNotEmptyTraceFromFile(write_into_file_session_file, trace));
    EXPECT_THAT(GetForTestingStrings(trace.packet()),
                ElementsAre("payload #1", "payload #2"));
  }
}

TEST_F(TracingServiceImplTest, WriteIntoFileCloneSessionAfterWrite) {
  if (!PERFETTO_FLAGS(BUFFER_CLONE_PRESERVE_READ_ITER)) {
    GTEST_SKIP() << "This test requires buffer_clone_preserve_read_iter=true";
  }

  auto write_into_file_session_file = base::TempFile::Create().ValueOrDie();
  auto cloned_session_file = base::TempFile::Create().ValueOrDie();

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockConsumer> clone_consumer = CreateMockConsumer();
  clone_consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("data_source");
  trace_config.set_write_into_file(true);
  trace_config.set_file_write_period_ms(100000);  // 100s

  consumer->EnableTracing(
      trace_config, base::ScopedFile(dup(write_into_file_session_file.fd())));

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload #1");
  }
  writer->Flush();

  // Advance timer, traced should write the data to the 'write_into_file'
  // session output file.
  // ReadBuffersIntoFile() will implicitly issue a flush.
  producer->ExpectFlush(writer.get());
  AdvanceTimeAndRunUntilIdle(trace_config.file_write_period_ms());

  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload #2");
  }
  writer->Flush();

  // At this moment we have only 'payload #1' written into file.
  {
    protos::gen::Trace trace;
    ASSERT_TRUE(
        ParseNotEmptyTraceFromFile(write_into_file_session_file, trace));
    EXPECT_THAT(GetForTestingStrings(trace.packet()),
                ElementsAre("payload #1"));
  }

  // Now do the clone, cloned session should contains data both from the
  // 'write_into_file' session output file and the session buffers.
  auto clone_done = task_runner.CreateCheckpoint("clone_done");
  EXPECT_CALL(*clone_consumer, OnSessionCloned(_))
      .WillOnce([clone_done](const Consumer::OnSessionClonedArgs& args) {
        ASSERT_TRUE(args.success);
        ASSERT_TRUE(args.error.empty());
        clone_done();
      });
  ConsumerEndpoint::CloneSessionArgs clone_args;
  clone_args.tsid = GetLastTracingSessionId(consumer.get());
  clone_args.output_file_fd = base::ScopedFile(dup(cloned_session_file.fd()));
  clone_consumer->endpoint()->CloneSession(std::move(clone_args));
  producer->ExpectFlush(writer.get());
  task_runner.RunUntilCheckpoint("clone_done");

  // ReadBuffers returns single service event, all the data is already written
  // into the file.
  auto clone_consumer_buffers = clone_consumer->ReadBuffers();
  EXPECT_EQ(clone_consumer_buffers.size(), 1ul);
  EXPECT_THAT(
      clone_consumer_buffers,
      HasLifecycleField(
          &protos::gen::TracingServiceEvent::read_tracing_buffers_completed));

  // Verify the content of the cloned session output file.
  {
    protos::gen::Trace trace;
    ASSERT_TRUE(ParseNotEmptyTraceFromFile(cloned_session_file, trace));
    EXPECT_THAT(GetForTestingStrings(trace.packet()),
                ElementsAre("payload #1", "payload #2"));
  }
  clone_consumer->FreeBuffers();

  writer.reset();
  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  {
    protos::gen::Trace trace;
    ASSERT_TRUE(
        ParseNotEmptyTraceFromFile(write_into_file_session_file, trace));
    EXPECT_THAT(GetForTestingStrings(trace.packet()),
                ElementsAre("payload #1", "payload #2"));
  }
}

// In this test we check that all the lifecycle events that we expect to have in
// the regular clone session are also present in the cloned 'write_into_file'
// session. This is test is needed, because we have a slightly different code
// path when we clone the 'write_into_file' session.
TEST_F(TracingServiceImplTest, WriteIntoFileCloneSessionLifecycleEvents) {
  if (!PERFETTO_FLAGS(BUFFER_CLONE_PRESERVE_READ_ITER)) {
    GTEST_SKIP() << "This test requires buffer_clone_preserve_read_iter=true";
  }

  using TracingServiceEvent = protos::gen::TracingServiceEvent;
  std::unique_ptr<MockProducer> producer;
  std::unique_ptr<MockConsumer> consumer;
  std::unique_ptr<MockConsumer> clone_consumer;
  std::unique_ptr<TraceWriter> writer;

  base::TempFile write_into_file_session_file =
      base::TempFile::Create().ValueOrDie();
  base::TempFile cloned_session_file = base::TempFile::Create().ValueOrDie();

  auto create_trace_config_fn = []() {
    TraceConfig trace_config;
    trace_config.add_buffers()->set_size_kb(128);
    trace_config.add_data_sources()->mutable_config()->set_name("data_source");
    return trace_config;
  };

  auto clone_session_fn = [&](base::ScopedFile clone_fd = base::ScopedFile()) {
    static int i = 0;
    auto checkpoint_name = "on_clone_done_" + std::to_string(i++);
    auto clone_done = task_runner.CreateCheckpoint(checkpoint_name);
    EXPECT_CALL(*clone_consumer, OnSessionCloned(_))
        .WillOnce([clone_done](const Consumer::OnSessionClonedArgs& args) {
          ASSERT_TRUE(args.success);
          ASSERT_TRUE(args.error.empty());
          clone_done();
        });
    ConsumerEndpoint::CloneSessionArgs clone_args;
    clone_args.tsid = GetLastTracingSessionId(consumer.get());
    clone_args.output_file_fd = std::move(clone_fd);
    clone_consumer->endpoint()->CloneSession(std::move(clone_args));
    producer->ExpectFlush(writer.get());
    task_runner.RunUntilCheckpoint(checkpoint_name);
  };

  auto shutdown_producer_and_consumers_fn = [&]() {
    writer.reset();
    clone_consumer->FreeBuffers();
    consumer->FreeBuffers();
    producer->WaitForDataSourceStop("data_source");
    clone_consumer.reset();
    consumer.reset();
    producer.reset();
  };

  auto assert_packets_fn =
      [&](const std::vector<protos::gen::TracePacket>& packets) {
        EXPECT_THAT(GetForTestingStrings(packets), ElementsAre("payload"));
        EXPECT_THAT(packets, Contains(Property(
                                 &protos::gen::TracePacket::has_trace_config,
                                 Eq(true))));
        EXPECT_THAT(packets,
                    HasLifecycleField(&TracingServiceEvent::tracing_started));
        EXPECT_THAT(
            packets,
            HasLifecycleField(&TracingServiceEvent::all_data_sources_started));
        EXPECT_THAT(packets,
                    HasLifecycleField(&TracingServiceEvent::clone_started));
        EXPECT_THAT(packets,
                    HasLifecycleField(&TracingServiceEvent::flush_started));
        EXPECT_THAT(packets,
                    HasLifecycleField(&TracingServiceEvent::has_buffer_cloned));
        EXPECT_THAT(
            packets,
            Contains(Property(
                &protos::gen::TracePacket::trace_stats,
                Property(&protos::gen::TraceStats::final_flush_outcome,
                         Eq(protos::gen::TraceStats::FINAL_FLUSH_SUCCEEDED)))));
      };

  // Clone the regular session.
  {
    producer = CreateMockProducer();
    producer->Connect(svc.get(), "mock_producer");
    producer->RegisterDataSource("data_source");

    consumer = CreateMockConsumer();
    consumer->Connect(svc.get());
    TraceConfig trace_config = create_trace_config_fn();
    consumer->EnableTracing(trace_config);

    producer->WaitForTracingSetup();
    producer->WaitForDataSourceSetup("data_source");
    producer->WaitForDataSourceStart("data_source");

    clone_consumer = CreateMockConsumer();
    clone_consumer->Connect(svc.get());

    writer = producer->CreateTraceWriter("data_source");
    {
      auto tp = writer->NewTracePacket();
      tp->set_for_testing()->set_str("payload");
    }

    clone_session_fn();

    const auto& packets = clone_consumer->ReadBuffers();
    assert_packets_fn(packets);

    shutdown_producer_and_consumers_fn();
  }

  // Clone the 'write_into_file' session.
  {
    producer = CreateMockProducer();
    producer->Connect(svc.get(), "mock_producer_1");
    producer->RegisterDataSource("data_source");

    consumer = CreateMockConsumer();
    consumer->Connect(svc.get());
    TraceConfig trace_config = create_trace_config_fn();
    trace_config.set_write_into_file(true);
    // Large period so the periodic drain/flush timers don't race the clone.
    trace_config.set_file_write_period_ms(100000);  // 100s
    // Freeze wall time so the write timer fires a full period after start.
    ON_CALL(*mock_clock_, GetWallTimeNs).WillByDefault([&] {
      return mock_clock_displacement_;
    });
    consumer->EnableTracing(
        trace_config, base::ScopedFile(dup(write_into_file_session_file.fd())));

    producer->WaitForTracingSetup();
    producer->WaitForDataSourceSetup("data_source");
    producer->WaitForDataSourceStart("data_source");

    clone_consumer = CreateMockConsumer();
    clone_consumer->Connect(svc.get());

    writer = producer->CreateTraceWriter("data_source");
    {
      auto tp = writer->NewTracePacket();
      tp->set_for_testing()->set_str("payload");
    }

    clone_session_fn(base::ScopedFile(dup(cloned_session_file.fd())));

    // ReadBuffers returns single service event, all the data is already written
    // into the file.
    auto clone_consumer_buffers = clone_consumer->ReadBuffers();
    EXPECT_EQ(clone_consumer_buffers.size(), 1ul);
    EXPECT_THAT(
        clone_consumer_buffers,
        HasLifecycleField(
            &protos::gen::TracingServiceEvent::read_tracing_buffers_completed));

    {
      // Verify the content of the cloned session output file.
      protos::gen::Trace trace;
      ASSERT_TRUE(ParseNotEmptyTraceFromFile(cloned_session_file, trace));
      assert_packets_fn(trace.packet());
    }

    shutdown_producer_and_consumers_fn();
    {
      // Just in case, also verify that 'write_into_file' session write the
      // payload to the file when stopped.
      protos::gen::Trace trace;
      ASSERT_TRUE(
          ParseNotEmptyTraceFromFile(write_into_file_session_file, trace));
      EXPECT_THAT(GetForTestingStrings(trace.packet()), ElementsAre("payload"));
    }
  }
}

TEST_F(TracingServiceImplTest, WriteIntoFileFilterMultipleChunks) {
  static const size_t kNumTestPackets = 5;
  static const size_t kPayloadSize = 500 * 1024UL;
  static_assert(kNumTestPackets * kPayloadSize >
                    TracingServiceImpl::kWriteIntoFileChunkSize,
                "This test covers filtering multiple chunks");

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4096);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  trace_config.set_write_into_file(true);
  trace_config.set_file_write_period_ms(100000);  // 100s

  protozero::FilterBytecodeGenerator filt;
  // Message 0: root Trace proto.
  filt.AddNestedField(1 /* root trace.packet*/, 1);
  filt.EndMessage();
  // Message 1: TracePacket proto. Allow all fields.
  filt.AddSimpleFieldRange(1, 1000);
  filt.EndMessage();
  trace_config.mutable_trace_filter()->set_bytecode(filt.Serialize().bytecode);

  base::TempFile tmp_file = base::TempFile::Create().ValueOrDie();
  consumer->EnableTracing(trace_config, base::ScopedFile(dup(tmp_file.fd())));

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  for (size_t i = 0; i < kNumTestPackets; i++) {
    auto tp = writer->NewTracePacket();
    std::string payload(kPayloadSize, 'c');
    tp->set_for_testing()->set_str(payload.c_str(), payload.size());
  }

  writer->Flush();
  writer.reset();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  consumer->GetTraceStats();
  TraceStats stats = consumer->WaitForTraceStats(true);

  std::string trace_raw;
  ASSERT_TRUE(base::ReadFile(tmp_file.path().c_str(), &trace_raw));
  protozero::ProtoDecoder dec(trace_raw.data(), trace_raw.size());
  size_t total_size = 0;
  for (auto field = dec.ReadField(); field.valid(); field = dec.ReadField()) {
    total_size += field.size();
  }
  EXPECT_EQ(total_size, stats.filter_stats().output_bytes());
  EXPECT_GT(total_size, kNumTestPackets * kPayloadSize);
}

TEST_F(TracingServiceImplTest, WriteIntoFileFinalStats) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(1024);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  trace_config.set_write_into_file(true);
  trace_config.set_file_write_period_ms(5000);  // 5 seconds period

  base::TempFile tmp_file = base::TempFile::Create().ValueOrDie();
  consumer->EnableTracing(trace_config, base::ScopedFile(dup(tmp_file.fd())));

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  // Advance time to run the first periodic ReadBuffersIntoFile task.
  // This consumes the initial should_emit_stats (writing a stats packet with
  // chunks_written = 0).
  producer->ExpectFlush(nullptr);
  task_runner.AdvanceTimeAndRunUntilIdle(5000);

  // Write a packet from the producer.
  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload");
  }
  writer->Flush();
  writer.reset();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  protos::gen::Trace trace;
  ASSERT_TRUE(ParseNotEmptyTraceFromFile(tmp_file, trace));

  // Find the last stats packet in the file.
  const protos::gen::TracePacket* last_stats_packet = nullptr;
  for (const auto& packet : trace.packet()) {
    if (packet.has_trace_stats()) {
      last_stats_packet = &packet;
    }
  }

  ASSERT_NE(last_stats_packet, nullptr);
  // Verify that the final stats show that chunks were written.
  // On TOT (before our changes), this expectation fails because the last
  // stats packet is the one from startup (where chunks_written was 0).
  ASSERT_EQ(last_stats_packet->trace_stats().buffer_stats().size(), 1u);
  EXPECT_GT(last_stats_packet->trace_stats().buffer_stats()[0].chunks_written(),
            0u);
}

// Test the logic that allows the trace config to set the shm total size and
// page size from the trace config. Also check that, if the config doesn't
// specify a value we fall back on the hint provided by the producer.
TEST_F(TracingServiceImplTest, ProducerShmAndPageSizeOverriddenByTraceConfig) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  const size_t kMaxPageSizeKb = 32;

  struct ConfiguredAndExpectedSizes {
    size_t config_page_size_kb;
    size_t hint_page_size_kb;
    size_t expected_page_size_kb;

    size_t config_size_kb;
    size_t hint_size_kb;
    size_t expected_size_kb;
  };

  ConfiguredAndExpectedSizes kSizes[] = {
      // Config and hint are 0, fallback to default values.
      {0, 0, kDefaultShmPageSizeKb, 0, 0, kDefaultShmSizeKb},
      // Use configured sizes.
      {16, 0, 16, 16, 0, 16},
      // Config is 0, use hint.
      {0, 4, 4, 0, 16, 16},
      // Config takes precedence over hint.
      {4, 8, 4, 16, 32, 16},
      // Config takes precedence over hint, even if it's larger.
      {8, 4, 8, 32, 16, 32},
      // Config page size % 4 != 0, fallback to defaults.
      {3, 0, kDefaultShmPageSizeKb, 0, 0, kDefaultShmSizeKb},
      // Config page size less than system page size, fallback to defaults.
      {2, 0, kDefaultShmPageSizeKb, 0, 0, kDefaultShmSizeKb},
      // Config sizes too large, use max.
      {4096, 0, kMaxPageSizeKb, 4096000, 0, kMaxShmSizeKb},
      // Hint sizes too large, use max.
      {0, 4096, kMaxPageSizeKb, 0, 4096000, kMaxShmSizeKb},
      // Config buffer size isn't a multiple of 4KB, fallback to defaults.
      {0, 0, kDefaultShmPageSizeKb, 18, 0, kDefaultShmSizeKb},
      // Invalid page size -> also ignore buffer size config.
      {2, 0, kDefaultShmPageSizeKb, 32, 0, kDefaultShmSizeKb},
      // Invalid buffer size -> also ignore page size config.
      {16, 0, kDefaultShmPageSizeKb, 18, 0, kDefaultShmSizeKb},
      // Config page size % buffer size != 0, fallback to defaults.
      {8, 0, kDefaultShmPageSizeKb, 20, 0, kDefaultShmSizeKb},
      // Config page size % default buffer size != 0, fallback to defaults.
      {28, 0, kDefaultShmPageSizeKb, 0, 0, kDefaultShmSizeKb},
  };

  const size_t kNumProducers = base::ArraySize(kSizes);
  std::unique_ptr<MockProducer> producer[kNumProducers];
  for (size_t i = 0; i < kNumProducers; i++) {
    auto name = "mock_producer_" + std::to_string(i);
    producer[i] = CreateMockProducer();
    producer[i]->Connect(svc.get(), name, base::GetCurrentUserId(),
                         base::GetProcessId(), kDefaultMachineID,
                         /*machine_name=*/{}, kSizes[i].hint_size_kb * 1024,
                         kSizes[i].hint_page_size_kb * 1024);
    producer[i]->RegisterDataSource("data_source");
  }

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  for (size_t i = 0; i < kNumProducers; i++) {
    auto* producer_config = trace_config.add_producers();
    producer_config->set_producer_name("mock_producer_" + std::to_string(i));
    producer_config->set_shm_size_kb(
        static_cast<uint32_t>(kSizes[i].config_size_kb));
    producer_config->set_page_size_kb(
        static_cast<uint32_t>(kSizes[i].config_page_size_kb));
  }

  consumer->EnableTracing(trace_config);
  size_t expected_shm_sizes_kb[kNumProducers]{};
  size_t expected_page_sizes_kb[kNumProducers]{};
  size_t actual_shm_sizes_kb[kNumProducers]{};
  size_t actual_page_sizes_kb[kNumProducers]{};
  for (size_t i = 0; i < kNumProducers; i++) {
    expected_shm_sizes_kb[i] = kSizes[i].expected_size_kb;
    expected_page_sizes_kb[i] = kSizes[i].expected_page_size_kb;

    producer[i]->WaitForTracingSetup();
    producer[i]->WaitForDataSourceSetup("data_source");
    actual_shm_sizes_kb[i] =
        producer[i]->endpoint()->shared_memory()->size() / 1024;
    actual_page_sizes_kb[i] =
        producer[i]->endpoint()->shared_buffer_page_size_kb();
  }
  for (size_t i = 0; i < kNumProducers; i++) {
    producer[i]->WaitForDataSourceStart("data_source");
  }
  ASSERT_THAT(actual_page_sizes_kb, ElementsAreArray(expected_page_sizes_kb));
  ASSERT_THAT(actual_shm_sizes_kb, ElementsAreArray(expected_shm_sizes_kb));
}

TEST_F(TracingServiceImplTest, ExplicitFlush) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload");
  }

  auto flush_request = consumer->Flush();
  FlushFlags expected_flags(FlushFlags::Initiator::kConsumerSdk,
                            FlushFlags::Reason::kExplicit);
  producer->ExpectFlush(writer.get(), /*reply=*/true, expected_flags);
  ASSERT_TRUE(flush_request.WaitForReply());

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
  EXPECT_THAT(consumer->ReadBuffers(),
              Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload")))));
}

TEST_F(TracingServiceImplTest, ImplicitFlushOnTimedTraces) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  trace_config.set_duration_ms(1);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload");
  }

  FlushFlags expected_flags(FlushFlags::Initiator::kTraced,
                            FlushFlags::Reason::kTraceStop);
  producer->ExpectFlush(writer.get(), /*reply=*/true, expected_flags);

  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  EXPECT_THAT(consumer->ReadBuffers(),
              Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload")))));
}

// Tests the monotonic semantic of flush request IDs, i.e., once a producer
// acks flush request N, all flush requests <= N are considered successful and
// acked to the consumer.
TEST_F(TracingServiceImplTest, BatchFlushes) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload");
  }

  FlushRequestID third_flush_id;
  auto checkpoint = task_runner.CreateCheckpoint("all_flushes_received");
  EXPECT_CALL(*producer, Flush)
      .WillOnce(Return())
      .WillOnce(Return())
      .WillOnce(SaveArg<0>(&third_flush_id))
      .WillOnce([checkpoint] { checkpoint(); });

  auto flush_req_1 = consumer->Flush();
  auto flush_req_2 = consumer->Flush();
  auto flush_req_3 = consumer->Flush();

  // We'll deliberately let the 4th flush request timeout. Use a lower timeout
  // to keep test time short.
  auto flush_req_4 = consumer->Flush(/*timeout_ms=*/10);

  task_runner.RunUntilCheckpoint("all_flushes_received");

  writer->Flush();
  // Reply only to flush 3. Do not reply to 1,2 and 4.
  producer->endpoint()->NotifyFlushComplete(third_flush_id);

  // Even if the producer explicitly replied only to flush ID == 3, all the
  // previous flushed < 3 should be implicitly acked.
  ASSERT_TRUE(flush_req_1.WaitForReply());
  ASSERT_TRUE(flush_req_2.WaitForReply());
  ASSERT_TRUE(flush_req_3.WaitForReply());

  // At this point flush id == 4 should still be pending and should fail because
  // of reaching its timeout.
  ASSERT_FALSE(flush_req_4.WaitForReply());

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
  EXPECT_THAT(consumer->ReadBuffers(),
              Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload")))));
}

TEST_F(TracingServiceImplTest, PeriodicFlush) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.set_flush_period_ms(1);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");

  const int kNumFlushes = 3;
  auto checkpoint = task_runner.CreateCheckpoint("all_flushes_done");
  int flushes_seen = 0;
  FlushFlags flush_flags(FlushFlags::Initiator::kTraced,
                         FlushFlags::Reason::kPeriodic);
  EXPECT_CALL(*producer, Flush(_, _, _, flush_flags))
      .WillRepeatedly([&producer, &writer, &flushes_seen, checkpoint](
                          FlushRequestID flush_req_id,
                          const DataSourceInstanceID*, size_t, FlushFlags) {
        {
          auto tp = writer->NewTracePacket();
          char payload[32];
          base::SprintfTrunc(payload, sizeof(payload), "f_%d", flushes_seen);
          tp->set_for_testing()->set_str(payload);
        }
        writer->Flush();
        producer->endpoint()->NotifyFlushComplete(flush_req_id);
        if (++flushes_seen == kNumFlushes)
          checkpoint();
      });
  task_runner.RunUntilCheckpoint("all_flushes_done");

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
  auto trace_packets = consumer->ReadBuffers();
  for (int i = 0; i < kNumFlushes; i++) {
    EXPECT_THAT(trace_packets,
                Contains(Property(&protos::gen::TracePacket::for_testing,
                                  Property(&protos::gen::TestEvent::str,
                                           Eq("f_" + std::to_string(i))))));
  }
}

TEST_F(TracingServiceImplTest, NoFlush) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer_1 = CreateMockProducer();
  producer_1->Connect(svc.get(), "mock_producer_1");
  producer_1->RegisterDataSource("ds_flush");
  producer_1->RegisterDataSource("ds_noflush", false, false, false, true);

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_flush");
  trace_config.add_data_sources()->mutable_config()->set_name("ds_noflush");

  consumer->EnableTracing(trace_config);
  producer_1->WaitForTracingSetup();
  producer_1->WaitForDataSourceSetup("ds_flush");
  producer_1->WaitForDataSourceSetup("ds_noflush");
  producer_1->WaitForDataSourceStart("ds_flush");
  producer_1->WaitForDataSourceStart("ds_noflush");

  std::unique_ptr<MockProducer> producer_2 = CreateMockProducer();
  producer_2->Connect(svc.get(), "mock_producer_2");
  producer_2->RegisterDataSource("ds_noflush", false, false, false,
                                 /*no_flush=*/true);
  producer_2->WaitForTracingSetup();
  producer_2->WaitForDataSourceSetup("ds_noflush");
  producer_2->WaitForDataSourceStart("ds_noflush");

  auto wr_p1_ds1 = producer_1->CreateTraceWriter("ds_flush");
  producer_1->ExpectFlush(wr_p1_ds1.get());

  EXPECT_CALL(*producer_2, Flush(_, _, _, _)).Times(0);

  auto flush_request = consumer->Flush();
  ASSERT_TRUE(flush_request.WaitForReply());

  consumer->DisableTracing();
}

TEST_F(TracingServiceImplTest, PeriodicClearIncrementalState) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  // Incremental data source that expects to receive the clear.
  producer->RegisterDataSource("ds_incremental1", false, false,
                               /*handles_incremental_state_clear=*/true);

  // Incremental data source that expects to receive the clear.
  producer->RegisterDataSource("ds_incremental2", false, false,
                               /*handles_incremental_state_clear=*/true);

  // Data source that does *not* advertise itself as supporting incremental
  // state clears.
  producer->RegisterDataSource("ds_selfcontained", false, false,
                               /*handles_incremental_state_clear=*/false);

  // Incremental data source that is registered, but won't be active within the
  // test's tracing session.
  producer->RegisterDataSource("ds_inactive", false, false,
                               /*handles_incremental_state_clear=*/true);

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.mutable_incremental_state_config()->set_clear_period_ms(1);
  trace_config.add_data_sources()->mutable_config()->set_name(
      "ds_selfcontained");
  trace_config.add_data_sources()->mutable_config()->set_name(
      "ds_incremental1");
  trace_config.add_data_sources()->mutable_config()->set_name(
      "ds_incremental2");

  // note: the mocking is very brittle, and has to assume a specific order of
  // the data sources' setup/start.
  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_selfcontained");
  producer->WaitForDataSourceSetup("ds_incremental1");
  producer->WaitForDataSourceSetup("ds_incremental2");
  producer->WaitForDataSourceStart("ds_selfcontained");
  producer->WaitForDataSourceStart("ds_incremental1");
  producer->WaitForDataSourceStart("ds_incremental2");

  DataSourceInstanceID ds_incremental1 =
      producer->GetDataSourceInstanceId("ds_incremental1");
  DataSourceInstanceID ds_incremental2 =
      producer->GetDataSourceInstanceId("ds_incremental2");

  const size_t kNumClears = 3;
  std::function<void()> checkpoint =
      task_runner.CreateCheckpoint("clears_received");
  std::vector<std::vector<DataSourceInstanceID>> clears_seen;
  EXPECT_CALL(*producer, ClearIncrementalState(_, _))
      .WillRepeatedly([&clears_seen, &checkpoint](
                          const DataSourceInstanceID* data_source_ids,
                          size_t num_data_sources) {
        std::vector<DataSourceInstanceID> ds_ids;
        for (size_t i = 0; i < num_data_sources; i++) {
          ds_ids.push_back(*data_source_ids++);
        }
        clears_seen.push_back(ds_ids);
        if (clears_seen.size() >= kNumClears)
          checkpoint();
      });
  task_runner.RunUntilCheckpoint("clears_received");

  consumer->DisableTracing();

  // Assert that the clears were only for the active incremental data sources.
  ASSERT_EQ(clears_seen.size(), kNumClears);
  for (const std::vector<DataSourceInstanceID>& ds_ids : clears_seen) {
    ASSERT_THAT(ds_ids, ElementsAreArray({ds_incremental1, ds_incremental2}));
  }
}

// Creates a tracing session where some of the data sources set the
// |will_notify_on_stop| flag and checks that the OnTracingDisabled notification
// to the consumer is delayed until the acks are received.
TEST_F(TracingServiceImplTest, OnTracingDisabledWaitsForDataSourceStopAcks) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("ds_will_ack_1", /*ack_stop=*/true,
                               /*ack_start=*/true);
  producer->RegisterDataSource("ds_wont_ack");
  producer->RegisterDataSource("ds_will_ack_2", /*ack_stop=*/true,
                               /*ack_start=*/false);

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_will_ack_1");
  trace_config.add_data_sources()->mutable_config()->set_name("ds_wont_ack");
  trace_config.add_data_sources()->mutable_config()->set_name("ds_will_ack_2");
  trace_config.set_duration_ms(1);
  trace_config.set_deferred_start(true);

  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_will_ack_1");
  producer->WaitForDataSourceSetup("ds_wont_ack");
  producer->WaitForDataSourceSetup("ds_will_ack_2");

  DataSourceInstanceID id1 = producer->GetDataSourceInstanceId("ds_will_ack_1");
  DataSourceInstanceID id2 = producer->GetDataSourceInstanceId("ds_will_ack_2");

  consumer->StartTracing();

  producer->WaitForDataSourceStart("ds_will_ack_1");
  producer->WaitForDataSourceStart("ds_wont_ack");
  producer->WaitForDataSourceStart("ds_will_ack_2");

  producer->endpoint()->NotifyDataSourceStarted(id1);

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("ds_wont_ack");
  producer->ExpectFlush(writer.get());

  producer->WaitForDataSourceStop("ds_will_ack_1");
  producer->WaitForDataSourceStop("ds_wont_ack");
  producer->WaitForDataSourceStop("ds_will_ack_2");

  producer->endpoint()->NotifyDataSourceStopped(id1);
  producer->endpoint()->NotifyDataSourceStopped(id2);

  // Wait for at most half of the service timeout, so that this test fails if
  // the service falls back on calling the OnTracingDisabled() because some of
  // the expected acks weren't received.
  consumer->WaitForTracingDisabled(kDataSourceStopTimeoutMs / 2);
}

// Creates a tracing session where a second data source
// is added while the service is waiting for DisableTracing
// acks; the service should not enable the new datasource
// and should not hit any asserts when the consumer is
// subsequently destroyed.
TEST_F(TracingServiceImplTest, OnDataSourceAddedWhilePendingDisableAcks) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("ds_will_ack", /*ack_stop=*/true);

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_will_ack");
  trace_config.add_data_sources()->mutable_config()->set_name("ds_wont_ack");

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  consumer->DisableTracing();

  producer->RegisterDataSource("ds_wont_ack");

  consumer.reset();
}

// Similar to OnTracingDisabledWaitsForDataSourceStopAcks, but deliberately
// skips the ack and checks that the service invokes the OnTracingDisabled()
// after the timeout.
TEST_F(TracingServiceImplTest, OnTracingDisabledCalledAnywaysInCaseOfTimeout) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source", /*ack_stop=*/true);

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("data_source");
  trace_config.set_duration_ms(1);
  trace_config.set_data_source_stop_timeout_ms(1);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  producer->ExpectFlush(writer.get());

  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
}

// Tests the session_id logic. Two data sources in the same tracing session
// should see the same session id.
TEST_F(TracingServiceImplTest, SessionId) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer1 = CreateMockProducer();
  producer1->Connect(svc.get(), "mock_producer1");
  producer1->RegisterDataSource("ds_1A");
  producer1->RegisterDataSource("ds_1B");

  std::unique_ptr<MockProducer> producer2 = CreateMockProducer();
  producer2->Connect(svc.get(), "mock_producer2");
  producer2->RegisterDataSource("ds_2A");

  InSequence seq;
  TracingSessionID last_session_id = 0;
  for (int i = 0; i < 3; i++) {
    TraceConfig trace_config;
    trace_config.add_buffers()->set_size_kb(128);
    trace_config.add_data_sources()->mutable_config()->set_name("ds_1A");
    trace_config.add_data_sources()->mutable_config()->set_name("ds_1B");
    trace_config.add_data_sources()->mutable_config()->set_name("ds_2A");
    trace_config.set_duration_ms(1);

    consumer->EnableTracing(trace_config);

    if (i == 0)
      producer1->WaitForTracingSetup();

    producer1->WaitForDataSourceSetup("ds_1A");
    producer1->WaitForDataSourceSetup("ds_1B");
    if (i == 0)
      producer2->WaitForTracingSetup();
    producer2->WaitForDataSourceSetup("ds_2A");

    producer1->WaitForDataSourceStart("ds_1A");
    producer1->WaitForDataSourceStart("ds_1B");
    producer2->WaitForDataSourceStart("ds_2A");

    auto* ds1 = producer1->GetDataSourceInstance("ds_1A");
    auto* ds2 = producer1->GetDataSourceInstance("ds_1B");
    auto* ds3 = producer2->GetDataSourceInstance("ds_2A");
    ASSERT_EQ(ds1->session_id, ds2->session_id);
    ASSERT_EQ(ds1->session_id, ds3->session_id);
    ASSERT_NE(ds1->session_id, last_session_id);
    last_session_id = ds1->session_id;

    auto writer1 = producer1->CreateTraceWriter("ds_1A");
    producer1->ExpectFlush(writer1.get());

    auto writer2 = producer2->CreateTraceWriter("ds_2A");
    producer2->ExpectFlush(writer2.get());

    producer1->WaitForDataSourceStop("ds_1A");
    producer1->WaitForDataSourceStop("ds_1B");
    producer2->WaitForDataSourceStop("ds_2A");
    consumer->WaitForTracingDisabled();
    consumer->FreeBuffers();
  }
}

// Writes a long trace and then tests that the trace parsed in partitions
// derived by the synchronization markers is identical to the whole trace parsed
// in one go.
TEST_F(TracingServiceImplTest, ResynchronizeTraceStreamUsingSyncMarker) {
  // Setup tracing.
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");
  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4096);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  trace_config.set_write_into_file(true);
  trace_config.set_write_flush_mode(TraceConfig::WRITE_FLUSH_ENABLED);
  trace_config.set_file_write_period_ms(100);
  trace_config.mutable_builtin_data_sources()->set_snapshot_interval_ms(100);
  base::TempFile tmp_file = base::TempFile::Create().ValueOrDie();
  consumer->EnableTracing(trace_config, base::ScopedFile(dup(tmp_file.fd())));
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  // Write some variable length payload, waiting for sync markers every now
  // and then.
  const int kNumMarkers = 5;
  auto writer = producer->CreateTraceWriter("data_source");
  for (int i = 1; i <= 100; i++) {
    std::string payload(static_cast<size_t>(i),
                        'A' + static_cast<char>(i % 25));
    writer->NewTracePacket()->set_for_testing()->set_str(payload.c_str());
    if (i % (100 / kNumMarkers) == 0) {
      writer->Flush();
      // The snapshot will happen every 100ms
      // Each ReadBuffersIntoFile() will implicitly issue a flush.
      producer->ExpectFlush(writer.get());
      AdvanceTimeAndRunUntilIdle(100);
    }
  }
  writer->Flush();
  writer.reset();
  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  std::string trace_raw;
  ASSERT_TRUE(base::ReadFile(tmp_file.path().c_str(), &trace_raw));

  const auto kMarkerSize = sizeof(TracingServiceImpl::kSyncMarker);
  const std::string kSyncMarkerStr(
      reinterpret_cast<const char*>(TracingServiceImpl::kSyncMarker),
      kMarkerSize);

  // Read back the trace in partitions derived from the marker.
  // The trace should look like this:
  // [uid, marker] [event] [event] [uid, marker] [event] [event]
  size_t num_markers = 0;
  size_t start = 0;
  size_t end = 0;
  std::string merged_trace_raw;
  for (size_t pos = 0; pos != std::string::npos; start = end) {
    pos = trace_raw.find(kSyncMarkerStr, pos + 1);
    num_markers++;
    end = (pos == std::string::npos) ? trace_raw.size() : pos + kMarkerSize;
    size_t size = end - start;
    ASSERT_GT(size, 0u);
    std::string trace_partition_raw = trace_raw.substr(start, size);
    protos::gen::Trace trace_partition;
    ASSERT_TRUE(trace_partition.ParseFromString(trace_partition_raw));
    merged_trace_raw += trace_partition_raw;
  }
  EXPECT_GE(num_markers, static_cast<size_t>(kNumMarkers));

  protos::gen::Trace whole_trace;
  ASSERT_TRUE(whole_trace.ParseFromString(trace_raw));

  protos::gen::Trace merged_trace;
  merged_trace.ParseFromString(merged_trace_raw);

  ASSERT_EQ(whole_trace.packet_size(), merged_trace.packet_size());
  EXPECT_EQ(whole_trace.SerializeAsString(), merged_trace.SerializeAsString());
}

// Creates a tracing session with |deferred_start| and checks that data sources
// are started only after calling StartTracing().
TEST_F(TracingServiceImplTest, DeferredStart) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  // Create two data sources but enable only one of them.
  producer->RegisterDataSource("ds_1");
  producer->RegisterDataSource("ds_2");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  trace_config.set_deferred_start(true);
  trace_config.set_duration_ms(1);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_1");

  // Make sure we don't get unexpected DataSourceStart() notifications yet.
  task_runner.RunUntilIdle();

  consumer->StartTracing();

  producer->WaitForDataSourceStart("ds_1");

  auto writer = producer->CreateTraceWriter("ds_1");
  producer->ExpectFlush(writer.get());

  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, ProducerUIDsAndPacketSequenceIDs) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer1 = CreateMockProducer();
  producer1->Connect(svc.get(), "mock_producer1", 123u /* uid */,
                     1001 /* pid */);
  producer1->RegisterDataSource("data_source");

  std::unique_ptr<MockProducer> producer2 = CreateMockProducer();
  producer2->Connect(svc.get(), "mock_producer2", 456u /* uid */,
                     2002 /* pid */);
  producer2->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");

  consumer->EnableTracing(trace_config);
  producer1->WaitForTracingSetup();
  producer1->WaitForDataSourceSetup("data_source");
  producer2->WaitForTracingSetup();
  producer2->WaitForDataSourceSetup("data_source");
  producer1->WaitForDataSourceStart("data_source");
  producer2->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer1a =
      producer1->CreateTraceWriter("data_source");
  std::unique_ptr<TraceWriter> writer1b =
      producer1->CreateTraceWriter("data_source");
  std::unique_ptr<TraceWriter> writer2a =
      producer2->CreateTraceWriter("data_source");
  {
    auto tp = writer1a->NewTracePacket();
    tp->set_for_testing()->set_str("payload1a1");
    tp = writer1b->NewTracePacket();
    tp->set_for_testing()->set_str("payload1b1");
    tp = writer1a->NewTracePacket();
    tp->set_for_testing()->set_str("payload1a2");
    tp = writer2a->NewTracePacket();
    tp->set_for_testing()->set_str("payload2a1");
    tp = writer1b->NewTracePacket();
    tp->set_for_testing()->set_str("payload1b2");
  }

  auto flush_request = consumer->Flush();
  producer1->ExpectFlush({writer1a.get(), writer1b.get()});
  producer2->ExpectFlush(writer2a.get());
  ASSERT_TRUE(flush_request.WaitForReply());

  consumer->DisableTracing();
  producer1->WaitForDataSourceStop("data_source");
  producer2->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
  auto packets = consumer->ReadBuffers();
  EXPECT_THAT(
      packets,
      Contains(AllOf(
          Property(&protos::gen::TracePacket::for_testing,
                   Property(&protos::gen::TestEvent::str, Eq("payload1a1"))),
          Property(&protos::gen::TracePacket::trusted_uid, Eq(123)),
          Property(&protos::gen::TracePacket::trusted_pid, Eq(1001)),
          Property(&protos::gen::TracePacket::trusted_packet_sequence_id,
                   Eq(2u)))));
  EXPECT_THAT(
      packets,
      Contains(AllOf(
          Property(&protos::gen::TracePacket::for_testing,
                   Property(&protos::gen::TestEvent::str, Eq("payload1a2"))),
          Property(&protos::gen::TracePacket::trusted_uid, Eq(123)),
          Property(&protos::gen::TracePacket::trusted_pid, Eq(1001)),
          Property(&protos::gen::TracePacket::trusted_packet_sequence_id,
                   Eq(2u)))));
  EXPECT_THAT(
      packets,
      Contains(AllOf(
          Property(&protos::gen::TracePacket::for_testing,
                   Property(&protos::gen::TestEvent::str, Eq("payload1b1"))),
          Property(&protos::gen::TracePacket::trusted_uid, Eq(123)),
          Property(&protos::gen::TracePacket::trusted_pid, Eq(1001)),
          Property(&protos::gen::TracePacket::trusted_packet_sequence_id,
                   Eq(3u)))));
  EXPECT_THAT(
      packets,
      Contains(AllOf(
          Property(&protos::gen::TracePacket::for_testing,
                   Property(&protos::gen::TestEvent::str, Eq("payload1b2"))),
          Property(&protos::gen::TracePacket::trusted_uid, Eq(123)),
          Property(&protos::gen::TracePacket::trusted_pid, Eq(1001)),
          Property(&protos::gen::TracePacket::trusted_packet_sequence_id,
                   Eq(3u)))));
  EXPECT_THAT(
      packets,
      Contains(AllOf(
          Property(&protos::gen::TracePacket::for_testing,
                   Property(&protos::gen::TestEvent::str, Eq("payload2a1"))),
          Property(&protos::gen::TracePacket::trusted_uid, Eq(456)),
          Property(&protos::gen::TracePacket::trusted_pid, Eq(2002)),
          Property(&protos::gen::TracePacket::trusted_packet_sequence_id,
                   Eq(4u)))));
}

#if !PERFETTO_DCHECK_IS_ON()
TEST_F(TracingServiceImplTest, CommitToForbiddenBufferIsDiscarded) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  std::unique_ptr<MockProducer> producer2 = CreateMockProducer();
  producer2->Connect(svc.get(), "mock_producer_2");
  producer2->RegisterDataSource("data_source_2");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source_2");
  ds_config->set_target_buffer(1);
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");

  producer2->WaitForTracingSetup();
  producer2->WaitForDataSourceSetup("data_source_2");

  producer->WaitForDataSourceStart("data_source");
  producer2->WaitForDataSourceStart("data_source_2");

  const auto* ds1 = producer->GetDataSourceInstance("data_source");
  ASSERT_NE(ds1, nullptr);
  const auto* ds2 = producer2->GetDataSourceInstance("data_source_2");
  ASSERT_NE(ds2, nullptr);
  BufferID buf0 = ds1->target_buffer;
  BufferID buf1 = ds2->target_buffer;

  // Try to write to the correct buffer.
  std::unique_ptr<TraceWriter> writer = producer->endpoint()->CreateTraceWriter(
      buf0, BufferExhaustedPolicy::kStall);
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("good_payload");
  }

  auto flush_request = consumer->Flush();
  EXPECT_CALL(*producer, Flush)
      .WillOnce([&](FlushRequestID flush_req_id, const DataSourceInstanceID*,
                    size_t, FlushFlags) {
        writer->Flush();
        producer->endpoint()->NotifyFlushComplete(flush_req_id);
      });
  EXPECT_CALL(*producer2, Flush)
      .WillOnce([&](FlushRequestID flush_req_id, const DataSourceInstanceID*,
                    size_t, FlushFlags) {
        producer2->endpoint()->NotifyFlushComplete(flush_req_id);
      });
  ASSERT_TRUE(flush_request.WaitForReply());

  // Try to write to the wrong buffer.
  writer = producer->endpoint()->CreateTraceWriter(
      buf1, BufferExhaustedPolicy::kStall);
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("bad_payload");
  }

  flush_request = consumer->Flush();
  EXPECT_CALL(*producer, Flush)
      .WillOnce([&](FlushRequestID flush_req_id, const DataSourceInstanceID*,
                    size_t, FlushFlags) {
        writer->Flush();
        producer->endpoint()->NotifyFlushComplete(flush_req_id);
      });
  EXPECT_CALL(*producer2, Flush)
      .WillOnce([&](FlushRequestID flush_req_id, const DataSourceInstanceID*,
                    size_t, FlushFlags) {
        producer2->endpoint()->NotifyFlushComplete(flush_req_id);
      });

  ASSERT_TRUE(flush_request.WaitForReply());

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  producer2->WaitForDataSourceStop("data_source_2");
  consumer->WaitForTracingDisabled();

  auto packets = consumer->ReadBuffers();
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("good_payload")))));
  EXPECT_THAT(packets,
              Not(Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("bad_payload"))))));

  consumer->FreeBuffers();
}
#endif  // !PERFETTO_DCHECK_IS_ON()

#if PERFETTO_BUILDFLAG(PERFETTO_ZSTD)
TEST_F(TracingServiceImplTest, TraceBufferV3CheckpointAfterPatches) {
  auto consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  auto producer = CreateMockProducer();
  producer->Connect(svc.get(), "checkpoint_producer");
  producer->RegisterDataSource("data_source");
  TraceConfig config = RingBufferConfig("data_source");
  config.mutable_buffers()->at(0).mutable_buffer_type()->mutable_v3();
  consumer->EnableTracing(config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");
  auto writer = producer->CreateTraceWriter("data_source");

  // The nested message crosses SMB chunks and needs patches.
  // The commit checkpoint must bundle it after those patches, before the read.
  const std::string payload(20000, 'p');
  writer->NewTracePacket()->set_for_testing()->set_str(payload);
  writer->Flush();
  task_runner.RunUntilIdle();
  consumer->GetTraceStats();
  const TraceStats stats = consumer->WaitForTraceStats(true);
  const auto& buf_stats = stats.buffer_stats()[0];
  const auto& v3_stats = buf_stats.experimental_v3_stats();
  EXPECT_GT(buf_stats.patches_succeeded(), 0u);
  // The packet is above the 8 KiB bundle target, so it fills one bundle by
  // itself.
  EXPECT_EQ(v3_stats.bundles_written(), 1u);
  EXPECT_GT(v3_stats.uncompressed_bytes_written(), payload.size());
  EXPECT_THAT(TestPayloads(consumer->ReadBuffers()), ElementsAre(payload));

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, TraceBufferV3RejectsEmulatedProducer) {
  auto consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  // A producer on another machine uses shared memory emulation.
  NiceMock<MockProducer> producer(&task_runner);
  auto endpoint = svc->ConnectProducer(
      &producer, ClientIdentity(42, 1025, 1234), "remote",
      /*shared_memory_size_hint_bytes=*/0, /*in_process=*/false);
  ASSERT_TRUE(endpoint);
  for (const char* name : {"v3_source", "v2_source"}) {
    DataSourceDescriptor descriptor;
    descriptor.set_name(name);
    endpoint->RegisterDataSource(descriptor);
  }

  TraceConfig config = RingBufferConfig("v3_source");
  config.set_trace_all_machines(true);
  config.mutable_buffers()->at(0).mutable_buffer_type()->mutable_v3();
  auto* v2_buffer = config.add_buffers();
  v2_buffer->set_size_kb(64);
  v2_buffer->set_experimental_mode(TraceConfig::BufferConfig::TRACE_BUFFER_V2);
  auto* source = config.add_data_sources()->mutable_config();
  source->set_name("v2_source");
  source->set_target_buffer(1);

  // Reject the TBv3 instance while allowing the same producer to use TBv2.
  EXPECT_CALL(producer, SetupDataSource(_, _))
      .WillOnce([](DataSourceInstanceID, const DataSourceConfig& setup) {
        EXPECT_EQ(setup.name(), "v2_source");
      });
  EXPECT_CALL(producer, StartDataSource(_, _)).Times(1);
  consumer->EnableTracing(config);
  task_runner.RunUntilIdle();
  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, TraceBufferV3RejectsInlineChunkData) {
  auto consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  auto producer = CreateMockProducer();
  producer->Connect(svc.get(), "producer");
  producer->RegisterDataSource("data_source");
  TraceConfig config = RingBufferConfig("data_source");
  config.mutable_buffers()->at(0).mutable_buffer_type()->mutable_v3();
  consumer->EnableTracing(config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  // Send valid emulated chunk data through an otherwise supported endpoint.
  ProxyProducerEndpoint proxy;
  proxy.set_backend(producer->endpoint());
  InProcessSharedMemory memory(256 * 1024);
  SharedMemoryArbiterImpl arbiter(memory.start(), memory.size(),
                                  SharedMemoryABI::ShmemMode::kShmemEmulation,
                                  4096, &proxy, &task_runner);
  const BufferID target =
      producer->GetDataSourceInstance("data_source")->target_buffer;
  auto writer = arbiter.CreateTraceWriter(target, BufferExhaustedPolicy::kDrop);
  writer->NewTracePacket()->set_for_testing()->set_str("rejected");
  writer->Flush();
  task_runner.RunUntilIdle();
  EXPECT_THAT(TestPayloads(consumer->ReadBuffers()), IsEmpty());
  consumer->GetTraceStats();
  EXPECT_EQ(consumer->WaitForTraceStats(true).chunks_discarded(), 1u);
  writer.reset();
  task_runner.RunUntilIdle();
  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
}
#endif  // PERFETTO_BUILDFLAG(PERFETTO_ZSTD)

TEST_F(TracingServiceImplTest, ScrapeBuffersOnFlush) {
  svc->SetSMBScrapingEnabled(true);

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  // Wait for the writer to be registered.
  task_runner.RunUntilIdle();

  // Write a few trace packets.
  writer->NewTracePacket()->set_for_testing()->set_str("payload1");
  writer->NewTracePacket()->set_for_testing()->set_str("payload2");
  writer->NewTracePacket()->set_for_testing()->set_str("payload3");

  // Flush but don't actually flush the chunk from TraceWriter.
  auto flush_request = consumer->Flush();
  producer->ExpectFlush(nullptr, /*reply=*/true);
  ASSERT_TRUE(flush_request.WaitForReply());

  // Chunk with the packets should have been scraped.
  auto packets = consumer->ReadBuffers();
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("payload1")))));
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("payload2")))));
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("payload3")))));

  // Write some more packets.
  writer->NewTracePacket()->set_for_testing()->set_str("payload4");
  writer->NewTracePacket()->set_for_testing()->set_str("payload5");

  // Don't reply to flush, causing a timeout. This should scrape again.
  flush_request = consumer->Flush(/*timeout=*/100);
  producer->ExpectFlush(nullptr, /*reply=*/false);
  ASSERT_FALSE(flush_request.WaitForReply());

  // Chunk with the packets should have been scraped again, overriding the
  // original one. The first three should not be read twice.
  packets = consumer->ReadBuffers();
  EXPECT_THAT(packets,
              Not(Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload1"))))));
  EXPECT_THAT(packets,
              Not(Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload2"))))));
  EXPECT_THAT(packets,
              Not(Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload3"))))));
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("payload4")))));
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("payload5")))));

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, ScrapeBuffersFromAnotherThread) {
  // This test verifies that there are no reported TSAN races while scraping
  // buffers from a producer which is actively writing more trace data
  // concurrently.
  svc->SetSMBScrapingEnabled(true);

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source", BufferExhaustedPolicy::kDrop);
  // Wait for the writer to be registered.
  task_runner.RunUntilIdle();

  std::atomic<bool> packets_written = false;
  std::atomic<bool> quit = false;
  std::thread writer_thread([&] {
    while (!quit.load(std::memory_order_acquire)) {
      writer->NewTracePacket()->set_for_testing()->set_str("payload");
      packets_written.store(true, std::memory_order_release);
      std::this_thread::yield();
    }
  });

  // Wait until the thread has had some time to write some packets.
  while (packets_written.load(std::memory_order_acquire) == false)
    std::this_thread::yield();

  // Disabling tracing will trigger scraping.
  consumer->DisableTracing();

  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
  quit.store(true, std::memory_order_release);
  writer_thread.join();

  // Because we don't synchronize with the producer thread, we can't make any
  // guarantees about the number of packets we will successfully read. We just
  // verify that no TSAN races are reported.
  std::vector<protos::gen::TracePacket> packets = consumer->ReadBuffers();
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("payload")))));
}

// Test scraping on producer disconnect.
TEST_F(TracingServiceImplTest, ScrapeBuffersOnProducerDisconnect) {
  svc->SetSMBScrapingEnabled(true);

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();

  static constexpr size_t kShmSizeBytes = 1024 * 1024;
  static constexpr size_t kShmPageSizeBytes = 4 * 1024;

  TestSharedMemory::Factory factory;
  auto shm = factory.CreateSharedMemory(kShmSizeBytes);

  // Service should adopt the SMB provided by the producer.
  producer->Connect(svc.get(), "mock_producer", /*uid=*/42, /*pid=*/1025,
                    kDefaultMachineID, /*machine_name=*/{},
                    /*shared_memory_size_hint_bytes=*/0, kShmPageSizeBytes,
                    TestRefSharedMemory::Create(shm.get()),
                    /*in_process=*/false);

  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  auto client_producer_endpoint = std::make_unique<ProxyProducerEndpoint>();
  client_producer_endpoint->set_backend(producer->endpoint());

  auto shmem_arbiter = std::make_unique<SharedMemoryArbiterImpl>(
      shm->start(), shm->size(), SharedMemoryABI::ShmemMode::kDefault,
      kShmPageSizeBytes, client_producer_endpoint.get(), &task_runner);
  shmem_arbiter->SetDirectSMBPatchingSupportedByService();

  const auto* ds_inst = producer->GetDataSourceInstance("data_source");
  ASSERT_NE(nullptr, ds_inst);
  std::unique_ptr<TraceWriter> writer = shmem_arbiter->CreateTraceWriter(
      ds_inst->target_buffer, BufferExhaustedPolicy::kStall);
  // Wait for the TraceWriter to be registered.
  task_runner.RunUntilIdle();

  // Write a few trace packets.
  writer->NewTracePacket()->set_for_testing()->set_str("payload1");
  writer->NewTracePacket()->set_for_testing()->set_str("payload2");
  writer->NewTracePacket()->set_for_testing()->set_str("payload3");

  // Disconnect the producer without committing the chunk. This should cause a
  // scrape of the SMB.
  client_producer_endpoint->set_backend(nullptr);
  producer.reset();

  // Chunk with the packets should have been scraped.
  auto packets = consumer->ReadBuffers();
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("payload1")))));
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("payload2")))));
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("payload3")))));

  writer.reset();
  shmem_arbiter.reset();

  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, ScrapeBuffersOnDisable) {
  svc->SetSMBScrapingEnabled(true);

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  // Wait for the TraceWriter to be registered.
  task_runner.RunUntilIdle();

  // Write a few trace packets.
  writer->NewTracePacket()->set_for_testing()->set_str("payload1");
  writer->NewTracePacket()->set_for_testing()->set_str("payload2");
  writer->NewTracePacket()->set_for_testing()->set_str("payload3");

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  // Chunk with the packets should have been scraped.
  auto packets = consumer->ReadBuffers();
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("payload1")))));
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("payload2")))));
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("payload3")))));
}

// Fixture for testing scraping from a single data source that writes directly
// to the shared memory, to cover all cases.
class TracingServiceImplScrapingWithSmbTest : public TracingServiceImplTest {
 public:
  void SetUp() override {
    TracingServiceImplTest::SetUp();
    svc->SetSMBScrapingEnabled(true);

    consumer_ = CreateMockConsumer();
    consumer_->Connect(svc.get());
    producer_ = CreateMockProducer();

    static constexpr size_t kShmSizeBytes = 1024 * 1024;
    static constexpr size_t kShmPageSizeBytes = 4 * 1024;

    TestSharedMemory::Factory factory;
    shm_ = factory.CreateSharedMemory(kShmSizeBytes);

    // Service should adopt the SMB provided by the producer.
    producer_->Connect(svc.get(), "mock_producer", /*uid=*/42, /*pid=*/1025,
                       kDefaultMachineID, /*machine_name=*/{},
                       /*shared_memory_size_hint_bytes=*/0, kShmPageSizeBytes,
                       TestRefSharedMemory::Create(shm_.get()),
                       /*in_process=*/false);

    producer_->RegisterDataSource("data_source");

    TraceConfig trace_config;
    trace_config.add_buffers()->set_size_kb(128);
    auto* ds_config = trace_config.add_data_sources()->mutable_config();
    ds_config->set_name("data_source");
    ds_config->set_target_buffer(0);
    consumer_->EnableTracing(trace_config);

    producer_->WaitForTracingSetup();
    producer_->WaitForDataSourceSetup("data_source");
    producer_->WaitForDataSourceStart("data_source");

    arbiter_ = std::make_unique<SharedMemoryArbiterImpl>(
        shm_->start(), shm_->size(), SharedMemoryABI::ShmemMode::kDefault,
        kShmPageSizeBytes, producer_->endpoint(), &task_runner);
    arbiter_->SetDirectSMBPatchingSupportedByService();

    const auto* ds = producer_->GetDataSourceInstance("data_source");
    ASSERT_NE(ds, nullptr);

    target_buffer_ = ds->target_buffer;

    writer_ = arbiter_->CreateTraceWriter(target_buffer_,
                                          BufferExhaustedPolicy::kStall);
    // Wait for the writer to be registered.
    task_runner.RunUntilIdle();
  }

  void TearDown() override {
    TracingServiceImplTest::TearDown();

    consumer_->DisableTracing();
    producer_->WaitForDataSourceStop("data_source");
    consumer_->WaitForTracingDisabled();
  }

 protected:
  std::optional<std::vector<protos::gen::TracePacket>> FlushAndRead() {
    // Scrape: ask the service to flush but don't flush the chunk.
    auto flush_request = consumer_->Flush();

    EXPECT_CALL(*producer_, Flush)
        .WillOnce([&](FlushRequestID flush_req_id, const DataSourceInstanceID*,
                      size_t, FlushFlags) {
          arbiter_->NotifyFlushComplete(flush_req_id);
        });
    if (flush_request.WaitForReply()) {
      return consumer_->ReadBuffers();
    }
    return std::nullopt;
  }
  std::unique_ptr<MockConsumer> consumer_;
  std::unique_ptr<SharedMemory> shm_;
  std::unique_ptr<SharedMemoryArbiterImpl> arbiter_;
  std::unique_ptr<MockProducer> producer_;
  std::unique_ptr<TraceWriter> writer_;
  BufferID target_buffer_{};

  struct : public protozero::ScatteredStreamWriter::Delegate {
    protozero::ContiguousMemoryRange GetNewBuffer() override {
      PERFETTO_FATAL("Unreachable");
    }

    uint8_t* AnnotatePatch(uint8_t*) override { PERFETTO_FATAL("Unreachable"); }
  } empty_delegate_;
  PatchList empty_patch_list_;
};

TEST_F(TracingServiceImplScrapingWithSmbTest, ScrapeAfterInflatedCount) {
  SharedMemoryABI::ChunkHeader header = {};
  header.writer_id.store(writer_->writer_id(), std::memory_order_relaxed);
  header.chunk_id.store(0, std::memory_order_relaxed);
  header.packets.store({}, std::memory_order_relaxed);

  SharedMemoryABI::Chunk chunk =
      arbiter_->GetNewChunk(header, BufferExhaustedPolicy::kDrop);
  ASSERT_TRUE(chunk.is_valid());

  protozero::ScatteredStreamWriter stream_writer(&empty_delegate_);
  stream_writer.Reset({chunk.payload_begin(), chunk.end()});

  chunk.IncrementPacketCount();

  perfetto::protos::pbzero::TracePacket trace_packet;
  protozero::MessageArena arena;
  trace_packet.Reset(&stream_writer, &arena);
  trace_packet.set_size_field(stream_writer.ReserveBytes(4));

  trace_packet.set_for_testing()->set_str("payload1");

  trace_packet.Finalize();

  auto packets = FlushAndRead();
  ASSERT_TRUE(packets.has_value());
  // The scraping should not have seen the packet.
  EXPECT_THAT(*packets,
              Not(Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload1"))))));

  // Inflate the packet count: this is what
  // TraceWriterImpl::FinishTracePacket() does.
  chunk.IncrementPacketCount();

  packets = FlushAndRead();
  ASSERT_TRUE(packets.has_value());
  // The scraping now should see the packet.
  EXPECT_THAT(*packets,
              Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload1")))));

  // Before marking the chunk as complete, the trace writer writes an empty
  // trace packet (a single byte with zero size), to account for the inflated
  // trace count.
  ASSERT_GT(stream_writer.bytes_available(), 0u);
  uint8_t zero_size = 0;
  stream_writer.WriteBytesUnsafe(&zero_size, sizeof zero_size);

  packets = FlushAndRead();
  ASSERT_TRUE(packets.has_value());
  // The past scraping has already seen the packet.
  EXPECT_THAT(*packets,
              Not(Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload1"))))));

  arbiter_->ReturnCompletedChunk(std::move(chunk), target_buffer_,
                                 &empty_patch_list_);

  packets = FlushAndRead();
  ASSERT_TRUE(packets.has_value());
  // The past scraping has already seen the packet.
  EXPECT_THAT(*packets,
              Not(Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload1"))))));
}

TEST_F(TracingServiceImplScrapingWithSmbTest, ScrapeAfterCompleteChunk) {
  SharedMemoryABI::ChunkHeader header = {};
  header.writer_id.store(writer_->writer_id(), std::memory_order_relaxed);
  header.chunk_id.store(0, std::memory_order_relaxed);
  header.packets.store({}, std::memory_order_relaxed);

  SharedMemoryABI::Chunk chunk =
      arbiter_->GetNewChunk(header, BufferExhaustedPolicy::kDrop);
  ASSERT_TRUE(chunk.is_valid());

  protozero::ScatteredStreamWriter stream_writer(&empty_delegate_);
  stream_writer.Reset({chunk.payload_begin(), chunk.end()});

  chunk.IncrementPacketCount();

  perfetto::protos::pbzero::TracePacket trace_packet;
  protozero::MessageArena arena;
  trace_packet.Reset(&stream_writer, &arena);
  trace_packet.set_size_field(stream_writer.ReserveBytes(4));

  trace_packet.set_for_testing()->set_str("payload1");

  trace_packet.Finalize();

  auto packets = FlushAndRead();
  ASSERT_TRUE(packets.has_value());
  // The scraping should not have seen the packet.
  EXPECT_THAT(*packets,
              Not(Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload1"))))));

  // Inflate the packet count: this is what
  // TraceWriterImpl::FinishTracePacket() does.
  chunk.IncrementPacketCount();

  // Before marking the chunk as complete, the trace writer writes an empty
  // trace packet (a single byte with zero size), to account for the inflated
  // trace count.
  ASSERT_GT(stream_writer.bytes_available(), 0u);
  uint8_t zero_size = 0;
  stream_writer.WriteBytesUnsafe(&zero_size, sizeof zero_size);

  arbiter_->ReturnCompletedChunk(std::move(chunk), target_buffer_,
                                 &empty_patch_list_);

  packets = FlushAndRead();
  ASSERT_TRUE(packets.has_value());
  // The chunk has been marked as completed. Flushing should see the packet.
  EXPECT_THAT(*packets,
              Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload1")))));
}

TEST_F(TracingServiceImplTest, AbortIfTraceDurationIsTooLong) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("datasource");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("datasource");
  trace_config.set_duration_ms(0x7fffffff);

  EXPECT_CALL(*producer, SetupDataSource(_, _)).Times(0);
  consumer->EnableTracing(trace_config);

  // The trace is aborted immediately, the default timeout here is just some
  // slack for the thread ping-pongs for slow devices.
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, GetTraceStats) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  consumer->GetTraceStats();
  consumer->WaitForTraceStats(false);

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  consumer->GetTraceStats();
  consumer->WaitForTraceStats(true);

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, TraceBufferV2Compaction) {
  // MockProducer::Connect() names a checkpoint after the producer, so each
  // connection needs a new producer name.
  uint32_t num_producers = 0;
  for (bool write_into_file : {false, true}) {
    SCOPED_TRACE(write_into_file);
    auto consumer = CreateMockConsumer();
    consumer->Connect(svc.get());
    auto producer = CreateMockProducer();
    producer->Connect(svc.get(),
                      "mock_producer_" + std::to_string(num_producers++));
    producer->RegisterDataSource("data_source");

    TraceConfig trace_config;
    // One V1 buffer, two V2 ring buffers, and one V2 discard buffer.
    for (uint32_t i = 0; i < 4; ++i) {
      auto* buffer = trace_config.add_buffers();
      buffer->set_size_kb(128);
      // V2 is the default, so select V1 explicitly.
      if (i == 0) {
        buffer->mutable_buffer_type()->mutable_v1();
      } else {
        buffer->set_experimental_mode(
            TraceConfig::BufferConfig::TRACE_BUFFER_V2);
      }
      if (i == 3)
        buffer->set_fill_policy(TraceConfig::BufferConfig::DISCARD);
    }
    auto* ds_config = trace_config.add_data_sources()->mutable_config();
    ds_config->set_name("data_source");
    ds_config->set_target_buffer(1);

    auto trace_file = base::TempFile::Create().ValueOrDie();
    if (write_into_file) {
      trace_config.set_write_into_file(true);
      trace_config.set_file_write_period_ms(10000);
      trace_config.set_write_flush_mode(TraceConfig::WRITE_FLUSH_DISABLED);
      consumer->EnableTracing(trace_config,
                              base::ScopedFile(dup(trace_file.fd())));
    } else {
      consumer->EnableTracing(trace_config);
    }
    producer->WaitForTracingSetup();
    producer->WaitForDataSourceSetup("data_source");
    producer->WaitForDataSourceStart("data_source");
    auto writer = producer->CreateTraceWriter("data_source");

    // The second cycle also checks writes after compaction.
    for (uint64_t cycle = 1; cycle <= 2; ++cycle) {
      const std::string payload = "packet " + std::to_string(cycle);
      writer->NewTracePacket()->set_for_testing()->set_str(payload);
      writer->Flush();
      task_runner.RunUntilIdle();

      if (write_into_file) {
        AdvanceTimeAndRunUntilIdle(trace_config.file_write_period_ms());
        protos::gen::Trace trace;
        ASSERT_TRUE(ParseNotEmptyTraceFromFile(trace_file, trace));
        EXPECT_THAT(GetForTestingStrings(trace.packet()), Contains(payload));
      } else {
        EXPECT_THAT(GetForTestingStrings(consumer->ReadBuffers()),
                    ElementsAre(payload));
        task_runner.RunUntilIdle();  // Complete the deferred MaybeCompact().
      }

      consumer->GetTraceStats();
      const auto stats = consumer->WaitForTraceStats(true);
      ASSERT_EQ(4u, stats.buffer_stats().size());
      EXPECT_GT(stats.buffer_stats()[1].bytes_read(), 0u);
      for (size_t i = 0; i < 4; ++i) {
        const uint64_t expected = i > 0 ? cycle : 0;
        EXPECT_EQ(expected, stats.buffer_stats()[i].compactions());
        EXPECT_EQ(0u, stats.buffer_stats()[i].compactions_skipped());
      }
    }

    consumer->DisableTracing();
    producer->WaitForDataSourceStop("data_source");
    consumer->WaitForTracingDisabled();
  }
}

#if PERFETTO_BUILDFLAG(PERFETTO_ZSTD)
// A TraceBufferV3 session that writes into a file.
TEST_F(TracingServiceImplTest, TraceBufferV3WriteIntoFile) {
  auto consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  auto producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  auto* buffer = trace_config.add_buffers();
  buffer->set_size_kb(256);
  buffer->mutable_buffer_type()->mutable_v3();
  trace_config.add_data_sources()->mutable_config()->set_name("data_source");
  trace_config.set_write_into_file(true);
  trace_config.set_file_write_period_ms(10000);
  trace_config.set_write_flush_mode(TraceConfig::WRITE_FLUSH_DISABLED);

  auto trace_file = base::TempFile::Create().ValueOrDie();
  consumer->EnableTracing(trace_config, base::ScopedFile(dup(trace_file.fd())));
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");
  auto writer = producer->CreateTraceWriter("data_source");

  // Each cycle spans several bundles.
  // Packet 7 of each cycle is larger than an IPC slice.
  std::vector<std::string> expected;
  for (int cycle = 0; cycle < 2; cycle++) {
    for (int n = 0; n < 8; n++) {
      std::minstd_rand rnd(static_cast<uint32_t>(cycle * 100 + n));
      std::string payload =
          std::to_string(cycle) + "-" + std::to_string(n) + "-";
      const size_t payload_size = n == 7 ? 140 * 1024 : 24 * 1024;
      while (payload.size() < payload_size)
        payload += static_cast<char>('a' + rnd() % 16);
      writer->NewTracePacket()->set_for_testing()->set_str(payload);
      expected.push_back(std::move(payload));
    }
    writer->Flush();
    task_runner.RunUntilIdle();
    AdvanceTimeAndRunUntilIdle(trace_config.file_write_period_ms());

    protos::gen::Trace trace;
    ASSERT_TRUE(ParseNotEmptyTraceFromFile(trace_file, trace));
    EXPECT_THAT(GetForTestingStrings(trace.packet()),
                ElementsAreArray(expected));
  }

  consumer->GetTraceStats();
  const TraceStats stats = consumer->WaitForTraceStats(true);
  const auto& buf_stats = stats.buffer_stats()[0];
  const auto& v3_stats = buf_stats.experimental_v3_stats();
  EXPECT_GT(v3_stats.bundles_written(), 2u);
  // The two cycles stored more than the buffer holds, so the second one would
  // overwrite the first if reads didn't free what they used.
  EXPECT_GT(v3_stats.compressed_bytes_written(), buf_stats.buffer_size());
  EXPECT_EQ(v3_stats.bundles_overwritten(), 0u);
  EXPECT_EQ(buf_stats.chunks_overwritten(), 0u);
  // Staging read each chunk once.
  EXPECT_EQ(buf_stats.bytes_read(), buf_stats.bytes_written());

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
}

// Scraping copies chunks that the producer hasn't committed, including the
// chunk that the writer is still filling.
// A later scrape of the same chunk has more packets.
// The buffer bundles after each scrape and returns each packet once.
TEST_F(TracingServiceImplTest, TraceBufferV3Scraping) {
  svc->SetSMBScrapingEnabled(true);
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  auto* buffer = trace_config.add_buffers();
  // The bundle target of the smallest buffer is 512 bytes. A scraped chunk
  // reserves its whole size, so each scrape reaches the target.
  buffer->set_size_kb(4);
  buffer->mutable_buffer_type()->mutable_v3();
  trace_config.add_data_sources()->mutable_config()->set_name("data_source");
  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");
  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  // Wait for the writer to be registered.
  task_runner.RunUntilIdle();

  writer->NewTracePacket()->set_for_testing()->set_str("payload1");
  writer->NewTracePacket()->set_for_testing()->set_str("payload2");
  // Flush but don't actually flush the chunk from TraceWriter.
  auto flush_request = consumer->Flush();
  producer->ExpectFlush(nullptr, /*reply=*/true);
  ASSERT_TRUE(flush_request.WaitForReply());

  // The scrape was one write batch and the buffer bundled at its end.
  consumer->GetTraceStats();
  EXPECT_EQ(consumer->WaitForTraceStats(true)
                .buffer_stats()[0]
                .experimental_v3_stats()
                .bundles_written(),
            1u);
  EXPECT_THAT(GetForTestingStrings(consumer->ReadBuffers()),
              ElementsAre("payload1", "payload2"));

  // The writer continues in the same chunk and the service scrapes again.
  writer->NewTracePacket()->set_for_testing()->set_str("payload3");
  flush_request = consumer->Flush(/*timeout=*/100);
  producer->ExpectFlush(nullptr, /*reply=*/false);
  ASSERT_FALSE(flush_request.WaitForReply());
  std::vector<protos::gen::TracePacket> packets = consumer->ReadBuffers();
  EXPECT_THAT(GetForTestingStrings(packets), ElementsAre("payload3"));
  for (const auto& packet : packets)
    EXPECT_FALSE(packet.previous_packet_dropped());

  // The producer commits the chunk that was scraped twice.
  writer->NewTracePacket()->set_for_testing()->set_str("payload4");
  writer->Flush();
  task_runner.RunUntilIdle();
  packets = consumer->ReadBuffers();
  EXPECT_THAT(GetForTestingStrings(packets), ElementsAre("payload4"));
  for (const auto& packet : packets)
    EXPECT_FALSE(packet.previous_packet_dropped());

  consumer->GetTraceStats();
  const TraceStats stats = consumer->WaitForTraceStats(true);
  EXPECT_EQ(stats.buffer_stats()[0].chunks_discarded(), 0u);
  EXPECT_EQ(stats.buffer_stats()[0].abi_violations(), 0u);

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
}

// Clones a session with two TraceBufferV3 buffers.
// - Buffer 0 is copied, and the clone and the source then read independently.
// - Buffer 1 has transfer_on_clone and clear_before_clone, so the session gets
//   a new buffer when it clears and again when it transfers.
//   Both must be TraceBufferV3 buffers of the same size.
TEST_F(TracingServiceImplTest, TraceBufferV3CloneSession) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("ds_1");
  producer->RegisterDataSource("ds_2");

  TraceConfig trace_config;
  for (uint32_t i = 0; i < 2; i++) {
    auto* buffer = trace_config.add_buffers();
    buffer->set_size_kb(i == 0 ? 256 : 64);
    buffer->mutable_buffer_type()->mutable_v3();
    if (i == 1) {
      buffer->set_transfer_on_clone(true);
      buffer->set_clear_before_clone(true);
    }
    auto* ds_config = trace_config.add_data_sources()->mutable_config();
    ds_config->set_name(i == 0 ? "ds_1" : "ds_2");
    ds_config->set_target_buffer(i);
  }
  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceSetup("ds_2");
  producer->WaitForDataSourceStart("ds_1");
  producer->WaitForDataSourceStart("ds_2");
  std::unique_ptr<TraceWriter> writers[] = {
      producer->CreateTraceWriter("ds_1"),
      producer->CreateTraceWriter("ds_2"),
  };

  // Buffer 0 gets packets in bundles, and some that are still in staging when
  // the clone happens.
  // Buffer 1 gets a packet that the clone clears.
  std::vector<std::string> persistent;
  for (int n = 0; n < 200; n++) {
    persistent.push_back("persistent_" + std::to_string(n) +
                         std::string(500, 'p'));
    writers[0]->NewTracePacket()->set_for_testing()->set_str(persistent.back());
  }
  writers[1]->NewTracePacket()->set_for_testing()->set_str("stale");
  auto flush_request = consumer->Flush();
  producer->ExpectFlush({writers[0].get(), writers[1].get()});
  ASSERT_TRUE(flush_request.WaitForReply());

  std::unique_ptr<MockConsumer> clone_consumer = CreateMockConsumer();
  clone_consumer->Connect(svc.get());
  auto clone_done = task_runner.CreateCheckpoint("clone_done");
  EXPECT_CALL(*clone_consumer, OnSessionCloned(_)).WillOnce(clone_done);
  clone_consumer->CloneSession(1);
  // The clone flushes the two groups of buffers one after the other.
  EXPECT_CALL(
      *producer,
      Flush(_, Pointee(producer->GetDataSourceInstanceId("ds_1")), 1, _))
      .WillOnce([&](FlushRequestID flush_req_id, const DataSourceInstanceID*,
                    size_t, FlushFlags) {
        persistent.push_back("persistent_last");
        writers[0]->NewTracePacket()->set_for_testing()->set_str(
            persistent.back());
        writers[0]->Flush();
        producer->endpoint()->NotifyFlushComplete(flush_req_id);
      });
  EXPECT_CALL(
      *producer,
      Flush(_, Pointee(producer->GetDataSourceInstanceId("ds_2")), 1, _))
      .WillOnce([&](FlushRequestID flush_req_id, const DataSourceInstanceID*,
                    size_t, FlushFlags) {
        writers[1]->NewTracePacket()->set_for_testing()->set_str("fresh");
        writers[1]->Flush();
        producer->endpoint()->NotifyFlushComplete(flush_req_id);
      });
  task_runner.RunUntilCheckpoint("clone_done");

  // The source goes on after the clone.
  writers[0]->NewTracePacket()->set_for_testing()->set_str("only_in_source");
  writers[1]->NewTracePacket()->set_for_testing()->set_str("after_transfer");
  flush_request = consumer->Flush();
  producer->ExpectFlush({writers[0].get(), writers[1].get()});
  ASSERT_TRUE(flush_request.WaitForReply());

  std::vector<std::string> expected_in_clone = persistent;
  expected_in_clone.push_back("fresh");
  EXPECT_THAT(GetForTestingStrings(clone_consumer->ReadBuffers()),
              ElementsAreArray(expected_in_clone));
  clone_consumer->GetTraceStats();
  TraceStats clone_stats = clone_consumer->WaitForTraceStats(true);
  ASSERT_EQ(clone_stats.buffer_stats().size(), 2u);
  EXPECT_EQ(clone_stats.buffer_stats()[1].buffer_type(),
            TraceStats::BufferStats::BUFFER_TYPE_V3);
  EXPECT_EQ(clone_stats.buffer_stats()[1].buffer_size(), 64 * 1024u);

  std::vector<std::string> expected_in_source = persistent;
  expected_in_source.push_back("only_in_source");
  expected_in_source.push_back("after_transfer");
  EXPECT_THAT(GetForTestingStrings(consumer->ReadBuffers()),
              ElementsAreArray(expected_in_source));
  consumer->GetTraceStats();
  TraceStats stats = consumer->WaitForTraceStats(true);
  ASSERT_EQ(stats.buffer_stats().size(), 2u);
  EXPECT_EQ(stats.buffer_stats()[1].buffer_type(),
            TraceStats::BufferStats::BUFFER_TYPE_V3);
  EXPECT_EQ(stats.buffer_stats()[1].buffer_size(), 64 * 1024u);

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("ds_1");
  producer->WaitForDataSourceStop("ds_2");
  consumer->WaitForTracingDisabled();
}
#endif  // PERFETTO_BUILDFLAG(PERFETTO_ZSTD)

TEST_F(TracingServiceImplTest, TraceWriterStats) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source_1");
  producer->RegisterDataSource("data_source_2");

  TraceConfig trace_config;
  for (uint32_t i = 0; i < 3; i++)
    trace_config.add_buffers()->set_size_kb(512);
  for (uint32_t i = 1; i <= 2; i++) {
    auto* ds_config = trace_config.add_data_sources()->mutable_config();
    ds_config->set_name("data_source_" + std::to_string(i));
    ds_config->set_target_buffer(i);  // DS1 : buf[1], DS2: buf[2].
    // buf[0] is deliberately unused, to check we get the buffer_idx right.
  }

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source_1");
  producer->WaitForDataSourceSetup("data_source_2");
  producer->WaitForDataSourceStart("data_source_1");
  producer->WaitForDataSourceStart("data_source_2");

  const std::string payload_128(128 - 32, 'a');
  const std::string payload_512(512 - 32, 'b');
  const std::string payload_1k(1024 - 32, 'c');
  const std::string payload_2k(2048 - 32, 'd');

  auto writer1 = producer->CreateTraceWriter("data_source_1");
  auto writer2 = producer->CreateTraceWriter("data_source_2");

  // Flush after each packet to create chunks that match packets.
  writer1->NewTracePacket()->set_for_testing()->set_str(payload_128);
  writer1->Flush();

  writer1->NewTracePacket()->set_for_testing()->set_str(payload_1k);
  writer1->Flush();

  writer2->NewTracePacket()->set_for_testing()->set_str(payload_512);
  writer2->Flush();

  writer2->NewTracePacket()->set_for_testing()->set_str(payload_2k);
  writer2->Flush();

  writer2->NewTracePacket()->set_for_testing()->set_str(payload_2k);
  writer2->Flush();

  auto flush_request = consumer->Flush();
  producer->ExpectFlush({writer1.get(), writer2.get()});
  ASSERT_TRUE(flush_request.WaitForReply());

  writer1.reset();
  writer2.reset();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source_1");
  producer->WaitForDataSourceStop("data_source_2");
  consumer->WaitForTracingDisabled();

  auto packets = consumer->ReadBuffers();
  EXPECT_THAT(
      packets,
      Contains(Property(&protos::gen::TracePacket::has_trace_stats, Eq(true))));
  for (const auto& packet : packets) {
    if (!packet.has_trace_stats())
      continue;

    EXPECT_GT(packet.trace_stats().writer_stats().size(), 0u);
    for (const auto& wri : packet.trace_stats().writer_stats()) {
      for (size_t i = 0; i < wri.chunk_payload_histogram_counts().size() - 1;
           i++) {
        PERFETTO_DLOG(
            "Seq=%" PRIu64 ", %" PRIu64 " : %" PRIu64, wri.sequence_id(),
            static_cast<uint64_t>(
                packet.trace_stats().chunk_payload_histogram_def()[i]),
            wri.chunk_payload_histogram_counts()[i]);
      }
      // Both writers use the SMB.
      EXPECT_EQ(wri.protocol_abi_versions(), kProtocolAbiV1);

      switch (wri.sequence_id()) {
        case 1:  // Ignore service-generated packets.
          continue;
        case 2:  // writer1
          EXPECT_EQ(wri.buffer(), 1u);
          EXPECT_THAT(wri.chunk_payload_histogram_counts(),
                      ElementsAreArray({0 /*8*/, 0 /*32*/, 1 /*128*/, 0 /*512*/,
                                        1 /*1K*/, 0 /*2K*/, 0 /*4K*/, 0 /*8K*/,
                                        0 /*12K*/, 0 /*16K*/, 0 /*>16K*/}));
          continue;
        case 3:  // writer2
          EXPECT_EQ(wri.buffer(), 2u);
          EXPECT_THAT(wri.chunk_payload_histogram_counts(),
                      ElementsAreArray({0 /*8*/, 0 /*32*/, 0 /*128*/, 1 /*512*/,
                                        0 /*1K*/, 2 /*2K*/, 0 /*4K*/, 0 /*8K*/,
                                        0 /*12K*/, 0 /*16K*/, 0 /*>16K*/}));
          continue;
        default:
          ASSERT_TRUE(false) << "Unexpected sequence " << wri.sequence_id();
      }
    }
  }
}

TEST_F(TracingServiceImplTest, ObserveEventsDataSourceInstances) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");

  // Start tracing before the consumer is interested in events. The consumer's
  // OnObservableEvents() should not be called yet.
  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  // Calling ObserveEvents should cause an event for the initial instance state.
  auto on_observable_events =
      task_runner.CreateCheckpoint("on_observable_events");
  EXPECT_CALL(*consumer, OnObservableEvents)
      .WillOnce([on_observable_events](const ObservableEvents& events) {
        ObservableEvents::DataSourceInstanceStateChange change;
        change.set_producer_name("mock_producer");
        change.set_data_source_name("data_source");
        change.set_state(ObservableEvents::DATA_SOURCE_INSTANCE_STATE_STARTED);
        EXPECT_THAT(events.instance_state_changes(), ElementsAre(change));
        on_observable_events();
      });

  consumer->ObserveEvents(ObservableEvents::TYPE_DATA_SOURCES_INSTANCES);

  task_runner.RunUntilCheckpoint("on_observable_events");

  // Disabling should cause an instance state change to STOPPED.
  on_observable_events = task_runner.CreateCheckpoint("on_observable_events_2");
  EXPECT_CALL(*consumer, OnObservableEvents)
      .WillOnce([on_observable_events](const ObservableEvents& events) {
        ObservableEvents::DataSourceInstanceStateChange change;
        change.set_producer_name("mock_producer");
        change.set_data_source_name("data_source");
        change.set_state(ObservableEvents::DATA_SOURCE_INSTANCE_STATE_STOPPED);
        EXPECT_THAT(events.instance_state_changes(), ElementsAre(change));
        on_observable_events();
      });
  consumer->DisableTracing();

  producer->WaitForDataSourceStop("data_source");

  consumer->WaitForTracingDisabled();
  task_runner.RunUntilCheckpoint("on_observable_events_2");

  consumer->FreeBuffers();

  // Enable again, this should cause a state change for a new instance to
  // its initial state STOPPED.
  on_observable_events = task_runner.CreateCheckpoint("on_observable_events_3");
  EXPECT_CALL(*consumer, OnObservableEvents)
      .WillOnce([on_observable_events](const ObservableEvents& events) {
        ObservableEvents::DataSourceInstanceStateChange change;
        change.set_producer_name("mock_producer");
        change.set_data_source_name("data_source");
        change.set_state(ObservableEvents::DATA_SOURCE_INSTANCE_STATE_STOPPED);
        EXPECT_THAT(events.instance_state_changes(), ElementsAre(change));
        on_observable_events();
      });

  trace_config.set_deferred_start(true);
  consumer->EnableTracing(trace_config);

  producer->WaitForDataSourceSetup("data_source");
  task_runner.RunUntilCheckpoint("on_observable_events_3");

  // Should move the instance into STARTED state and thus cause an event.
  on_observable_events = task_runner.CreateCheckpoint("on_observable_events_4");
  EXPECT_CALL(*consumer, OnObservableEvents)
      .WillOnce([on_observable_events](const ObservableEvents& events) {
        ObservableEvents::DataSourceInstanceStateChange change;
        change.set_producer_name("mock_producer");
        change.set_data_source_name("data_source");
        change.set_state(ObservableEvents::DATA_SOURCE_INSTANCE_STATE_STARTED);
        EXPECT_THAT(events.instance_state_changes(), ElementsAre(change));
        on_observable_events();
      });
  consumer->StartTracing();

  producer->WaitForDataSourceStart("data_source");
  task_runner.RunUntilCheckpoint("on_observable_events_4");

  // Stop observing events.
  consumer->ObserveEvents(0);

  // Disabling should now no longer cause events to be sent to the consumer.
  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, ObserveEventsDataSourceInstancesUnregister) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");

  // Start tracing before the consumer is interested in events. The consumer's
  // OnObservableEvents() should not be called yet.
  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  // Calling ObserveEvents should cause an event for the initial instance state.
  consumer->ObserveEvents(ObservableEvents::TYPE_DATA_SOURCES_INSTANCES);
  {
    ObservableEvents event;
    ObservableEvents::DataSourceInstanceStateChange* change =
        event.add_instance_state_changes();
    change->set_producer_name("mock_producer");
    change->set_data_source_name("data_source");
    change->set_state(ObservableEvents::DATA_SOURCE_INSTANCE_STATE_STARTED);
    EXPECT_CALL(*consumer, OnObservableEvents(Eq(event)))
        .WillOnce(task_runner.CreateCheckpoint("data_source_started"));

    task_runner.RunUntilCheckpoint("data_source_started");
  }
  {
    ObservableEvents event;
    ObservableEvents::DataSourceInstanceStateChange* change =
        event.add_instance_state_changes();
    change->set_producer_name("mock_producer");
    change->set_data_source_name("data_source");
    change->set_state(ObservableEvents::DATA_SOURCE_INSTANCE_STATE_STOPPED);
    EXPECT_CALL(*consumer, OnObservableEvents(Eq(event)))
        .WillOnce(task_runner.CreateCheckpoint("data_source_stopped"));
  }
  producer->UnregisterDataSource("data_source");
  producer->WaitForDataSourceStop("data_source");
  task_runner.RunUntilCheckpoint("data_source_stopped");

  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, ObserveAllDataSourceStarted) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("ds1", /*ack_stop=*/false, /*ack_start=*/true);
  producer->RegisterDataSource("ds2", /*ack_stop=*/false, /*ack_start=*/true);

  TraceConfig trace_config;
  trace_config.set_deferred_start(true);
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("ds1");
  ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("ds2");

  for (int repetition = 0; repetition < 3; repetition++) {
    consumer->EnableTracing(trace_config);

    if (repetition == 0)
      producer->WaitForTracingSetup();

    producer->WaitForDataSourceSetup("ds1");
    producer->WaitForDataSourceSetup("ds2");
    task_runner.RunUntilIdle();

    consumer->ObserveEvents(ObservableEvents::TYPE_ALL_DATA_SOURCES_STARTED);
    consumer->StartTracing();
    producer->WaitForDataSourceStart("ds1");
    producer->WaitForDataSourceStart("ds2");

    DataSourceInstanceID id1 = producer->GetDataSourceInstanceId("ds1");
    producer->endpoint()->NotifyDataSourceStarted(id1);

    // The notification shouldn't happen yet, ds2 has not acked.
    task_runner.RunUntilIdle();
    Mock::VerifyAndClearExpectations(consumer.get());

    EXPECT_THAT(
        consumer->ReadBuffers(),
        Contains(Property(
            &protos::gen::TracePacket::service_event,
            Property(
                &protos::gen::TracingServiceEvent::all_data_sources_started,
                Eq(false)))));

    DataSourceInstanceID id2 = producer->GetDataSourceInstanceId("ds2");
    producer->endpoint()->NotifyDataSourceStarted(id2);

    // Now the |all_data_sources_started| notification should be sent.

    auto events = consumer->WaitForObservableEvents();
    ObservableEvents::DataSourceInstanceStateChange change;
    EXPECT_TRUE(events.all_data_sources_started());

    // Disabling should cause an instance state change to STOPPED.
    consumer->DisableTracing();
    producer->WaitForDataSourceStop("ds1");
    producer->WaitForDataSourceStop("ds2");
    consumer->WaitForTracingDisabled();

    EXPECT_THAT(
        consumer->ReadBuffers(),
        Contains(Property(
            &protos::gen::TracePacket::service_event,
            Property(
                &protos::gen::TracingServiceEvent::all_data_sources_started,
                Eq(true)))));
    consumer->FreeBuffers();

    task_runner.RunUntilIdle();

    Mock::VerifyAndClearExpectations(consumer.get());
    Mock::VerifyAndClearExpectations(producer.get());
  }
}

TEST_F(TracingServiceImplTest,
       ObserveAllDataSourceStartedWithoutMatchingInstances) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);

  consumer->ObserveEvents(ObservableEvents::TYPE_ALL_DATA_SOURCES_STARTED);

  // EnableTracing() should immediately cause ALL_DATA_SOURCES_STARTED, because
  // there aren't any matching data sources registered.
  consumer->EnableTracing(trace_config);

  auto events = consumer->WaitForObservableEvents();
  ObservableEvents::DataSourceInstanceStateChange change;
  EXPECT_TRUE(events.all_data_sources_started());

  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();

  EXPECT_THAT(
      consumer->ReadBuffers(),
      Contains(Property(
          &protos::gen::TracePacket::service_event,
          Property(&protos::gen::TracingServiceEvent::all_data_sources_started,
                   Eq(true)))));
  consumer->FreeBuffers();

  task_runner.RunUntilIdle();

  Mock::VerifyAndClearExpectations(consumer.get());
}

// Similar to ObserveAllDataSourceStarted, but covers the case of some data
// sources not supporting the |notify_on_start|.
TEST_F(TracingServiceImplTest, ObserveAllDataSourceStartedOnlySomeWillAck) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("ds1", /*ack_stop=*/false, /*ack_start=*/true);
  producer->RegisterDataSource("ds2_no_ack");

  TraceConfig trace_config;
  trace_config.set_deferred_start(true);
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("ds1");
  ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("ds2_no_ack");

  for (int repetition = 0; repetition < 3; repetition++) {
    consumer->EnableTracing(trace_config);

    if (repetition == 0)
      producer->WaitForTracingSetup();

    producer->WaitForDataSourceSetup("ds1");
    producer->WaitForDataSourceSetup("ds2_no_ack");
    task_runner.RunUntilIdle();

    consumer->ObserveEvents(ObservableEvents::TYPE_ALL_DATA_SOURCES_STARTED);
    consumer->StartTracing();
    producer->WaitForDataSourceStart("ds1");
    producer->WaitForDataSourceStart("ds2_no_ack");

    DataSourceInstanceID id1 = producer->GetDataSourceInstanceId("ds1");
    producer->endpoint()->NotifyDataSourceStarted(id1);

    auto events = consumer->WaitForObservableEvents();
    ObservableEvents::DataSourceInstanceStateChange change;
    EXPECT_TRUE(events.all_data_sources_started());

    // Disabling should cause an instance state change to STOPPED.
    consumer->DisableTracing();
    producer->WaitForDataSourceStop("ds1");
    producer->WaitForDataSourceStop("ds2_no_ack");
    consumer->FreeBuffers();
    consumer->WaitForTracingDisabled();

    task_runner.RunUntilIdle();
    Mock::VerifyAndClearExpectations(consumer.get());
    Mock::VerifyAndClearExpectations(producer.get());
  }
}

// Similar to ObserveAllDataSourceStarted, but covers the case of no data
// sources supporting the |notify_on_start|. In this case the
// TYPE_ALL_DATA_SOURCES_STARTED notification should be sent immediately after
// calling Start().
TEST_F(TracingServiceImplTest, ObserveAllDataSourceStartedNoAck) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("ds1_no_ack");
  producer->RegisterDataSource("ds2_no_ack");

  TraceConfig trace_config;
  trace_config.set_deferred_start(true);
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("ds1_no_ack");
  ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("ds2_no_ack");

  for (int repetition = 0; repetition < 3; repetition++) {
    consumer->EnableTracing(trace_config);

    if (repetition == 0)
      producer->WaitForTracingSetup();

    producer->WaitForDataSourceSetup("ds1_no_ack");
    producer->WaitForDataSourceSetup("ds2_no_ack");
    task_runner.RunUntilIdle();

    consumer->ObserveEvents(ObservableEvents::TYPE_ALL_DATA_SOURCES_STARTED);
    consumer->StartTracing();
    producer->WaitForDataSourceStart("ds1_no_ack");
    producer->WaitForDataSourceStart("ds2_no_ack");

    auto events = consumer->WaitForObservableEvents();
    ObservableEvents::DataSourceInstanceStateChange change;
    EXPECT_TRUE(events.all_data_sources_started());

    // Disabling should cause an instance state change to STOPPED.
    consumer->DisableTracing();
    producer->WaitForDataSourceStop("ds1_no_ack");
    producer->WaitForDataSourceStop("ds2_no_ack");
    consumer->FreeBuffers();
    consumer->WaitForTracingDisabled();

    task_runner.RunUntilIdle();
    Mock::VerifyAndClearExpectations(consumer.get());
    Mock::VerifyAndClearExpectations(producer.get());
  }
}

TEST_F(TracingServiceImplTest, LifecycleEventSmoke) {
  using TracingServiceEvent = protos::gen::TracingServiceEvent;
  using TracingServiceEventFnPtr = bool (TracingServiceEvent::*)() const;
  auto has_lifecycle_field = [](TracingServiceEventFnPtr ptr) {
    return Contains(Property(&protos::gen::TracePacket::service_event,
                             Property(ptr, Eq(true))));
  };
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("data_source");

  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");
  task_runner.RunUntilIdle();

  auto packets = consumer->ReadBuffers();
  EXPECT_THAT(packets,
              has_lifecycle_field(&TracingServiceEvent::tracing_started));
  EXPECT_THAT(packets, has_lifecycle_field(
                           &TracingServiceEvent::all_data_sources_started));
  EXPECT_THAT(packets,
              has_lifecycle_field(
                  &TracingServiceEvent::read_tracing_buffers_completed));

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload");
  }

  auto flush_request = consumer->Flush();
  producer->ExpectFlush(writer.get());
  ASSERT_TRUE(flush_request.WaitForReply());

  packets = consumer->ReadBuffers();
  EXPECT_THAT(packets, has_lifecycle_field(
                           &TracingServiceEvent::all_data_sources_flushed));
  EXPECT_THAT(packets,
              has_lifecycle_field(
                  &TracingServiceEvent::read_tracing_buffers_completed));

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  packets = consumer->ReadBuffers();
  EXPECT_THAT(packets,
              has_lifecycle_field(&TracingServiceEvent::tracing_disabled));
  EXPECT_THAT(packets,
              has_lifecycle_field(
                  &TracingServiceEvent::read_tracing_buffers_completed));
}

TEST_F(TracingServiceImplTest, LifecycleMultipleFlushEventsQueued) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("data_source");

  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");
  task_runner.RunUntilIdle();

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload");
  }

  auto flush_request = consumer->Flush();
  producer->ExpectFlush(writer.get());
  ASSERT_TRUE(flush_request.WaitForReply());

  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload");
  }

  flush_request = consumer->Flush();
  producer->ExpectFlush(writer.get());
  ASSERT_TRUE(flush_request.WaitForReply());

  auto packets = consumer->ReadBuffers();
  uint32_t flush_started_count = 0;
  uint32_t flush_done_count = 0;
  for (const auto& packet : packets) {
    flush_started_count += packet.service_event().flush_started();
    flush_done_count += packet.service_event().all_data_sources_flushed();
  }
  EXPECT_EQ(flush_started_count, 2u);
  EXPECT_EQ(flush_done_count, 2u);

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, LifecycleEventsCloneStarted) {
  // The consumer the creates the initial tracing session.
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  // The consumer that clones it and reads back the data.
  std::unique_ptr<MockConsumer> consumer2 = CreateMockConsumer();
  consumer2->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(32);
  trace_config.set_unique_session_name("my_unique_session_name");
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_1");
  ds_cfg->set_target_buffer(0);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  // CloneSession() will implicitly issue a flush. Linearize with that.
  FlushRequestID flush_req_id;
  auto flush_requested = task_runner.CreateCheckpoint("flush_requested");
  auto producer_flush_cb = [&](FlushRequestID req_id,
                               const DataSourceInstanceID*, size_t,
                               FlushFlags) {
    flush_req_id = req_id;
    flush_requested();
  };
  EXPECT_CALL(*producer, Flush(_, _, _, _)).WillOnce(producer_flush_cb);

  consumer2->CloneSession(GetLastTracingSessionId(consumer.get()));
  task_runner.RunUntilCheckpoint("flush_requested");

  // Pretend that the flush takes 1000 ms.
  AdvanceTimeAndRunUntilIdle(1000 /* ms */);

  auto clone_done = task_runner.CreateCheckpoint("clone_done");
  EXPECT_CALL(*consumer2, OnSessionCloned(_))
      .WillOnce([clone_done](const Consumer::OnSessionClonedArgs& args) {
        ASSERT_TRUE(args.success);
        ASSERT_TRUE(args.error.empty());
        clone_done();
      });

  // Notify the tracing service that the flush is complete.
  producer->endpoint()->NotifyFlushComplete(flush_req_id);
  task_runner.RunUntilCheckpoint("clone_done");

  // Disable the initial tracing session.
  consumer->DisableTracing();
  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();

  // Read back the cloned trace and the original trace.
  auto original_trace = consumer->ReadBuffers();
  auto cloned_trace = consumer2->ReadBuffers();

  EXPECT_THAT(original_trace,
              Not(Contains(Property(
                  &protos::gen::TracePacket::service_event,
                  Property(&protos::gen::TracingServiceEvent::has_clone_started,
                           Eq(true))))));

  std::optional<uint64_t> disabled_timestamp;
  std::optional<uint64_t> clone_started_timestamp;
  for (const auto& packet : cloned_trace) {
    if (packet.service_event().has_clone_started()) {
      EXPECT_EQ(clone_started_timestamp, std::nullopt);
      clone_started_timestamp = packet.timestamp();
    }
    if (packet.service_event().has_tracing_disabled()) {
      EXPECT_EQ(disabled_timestamp, std::nullopt);
      disabled_timestamp = packet.timestamp();
    }
  }
  ASSERT_TRUE(disabled_timestamp.has_value());
  ASSERT_TRUE(clone_started_timestamp.has_value());
  // The difference between these two timestamps should be greater than the
  // (fake) time it took us to flush.
  int64_t time_to_flush_before_clone =
      static_cast<int64_t>(disabled_timestamp.value()) -
      static_cast<int64_t>(clone_started_timestamp.value());
  EXPECT_GE(time_to_flush_before_clone, 1000 /*ms*/ * 1000 * 1000);
  EXPECT_LE(time_to_flush_before_clone, 2000 /*ms*/ * 1000 * 1000);
}

TEST_F(TracingServiceImplTest, LifecycleEventCloneMultipleBuffers) {
  // The consumer the creates the initial tracing session.
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer1 = CreateMockProducer();
  producer1->Connect(svc.get(), "mock_producer1");
  producer1->RegisterDataSource("ds_1");

  std::unique_ptr<MockProducer> producer2 = CreateMockProducer();
  producer2->Connect(svc.get(), "mock_producer2");
  producer2->RegisterDataSource("ds_2");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(1024);  // Buf 0.
  auto* buf1_cfg = trace_config.add_buffers();    // Buf 1 (transfer_on_clone).
  buf1_cfg->set_size_kb(1024);
  // Transfer on clone buffers are flushed separately.
  buf1_cfg->set_transfer_on_clone(true);
  buf1_cfg->set_clear_before_clone(true);
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_1");
  ds_cfg->set_target_buffer(0);
  ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_2");
  ds_cfg->set_target_buffer(1);

  consumer->EnableTracing(trace_config);
  producer1->WaitForTracingSetup();
  producer1->WaitForDataSourceSetup("ds_1");

  producer2->WaitForTracingSetup();
  producer2->WaitForDataSourceSetup("ds_2");

  producer1->WaitForDataSourceStart("ds_1");
  producer2->WaitForDataSourceStart("ds_2");

  std::unique_ptr<TraceWriter> writer1 = producer1->CreateTraceWriter("ds_1");
  std::unique_ptr<TraceWriter> writer2 = producer2->CreateTraceWriter("ds_2");

  {
    std::unique_ptr<MockConsumer> clone_consumer = CreateMockConsumer();
    clone_consumer->Connect(svc.get());

    std::string clone_checkpoint_name = "clone";
    auto clone_done = task_runner.CreateCheckpoint(clone_checkpoint_name);
    EXPECT_CALL(*clone_consumer, OnSessionCloned(_)).WillOnce(clone_done);

    std::string producer1_flush_checkpoint_name = "producer1_flush_requested";
    FlushRequestID flush1_req_id;
    auto flush1_requested =
        task_runner.CreateCheckpoint(producer1_flush_checkpoint_name);
    std::string producer2_flush_checkpoint_name = "producer2_flush_requested";
    FlushRequestID flush2_req_id;
    auto flush2_requested =
        task_runner.CreateCheckpoint(producer2_flush_checkpoint_name);

    // CloneSession() will issue a flush.
    EXPECT_CALL(*producer1, Flush(_, _, _, _))
        .WillOnce([&](FlushRequestID req_id, const DataSourceInstanceID*,
                      size_t, FlushFlags) {
          flush1_req_id = req_id;
          flush1_requested();
        });
    EXPECT_CALL(*producer2, Flush(_, _, _, _))
        .WillOnce([&](FlushRequestID req_id, const DataSourceInstanceID*,
                      size_t, FlushFlags) {
          flush2_req_id = req_id;
          flush2_requested();
        });

    clone_consumer->CloneSession(1);

    task_runner.RunUntilCheckpoint(producer1_flush_checkpoint_name);
    task_runner.RunUntilCheckpoint(producer2_flush_checkpoint_name);

    // producer1 is fast and replies to the Flush request immediately.
    producer1->endpoint()->NotifyFlushComplete(flush1_req_id);
    task_runner.RunUntilIdle();

    AdvanceTimeAndRunUntilIdle(1000 /*ms*/);

    // producer2 replies to the Flush request
    producer2->endpoint()->NotifyFlushComplete(flush2_req_id);
    task_runner.RunUntilCheckpoint(clone_checkpoint_name);

    auto packets = clone_consumer->ReadBuffers();

    std::optional<uint64_t> buf0_cloned_timestamp;
    std::optional<uint64_t> buf1_cloned_timestamp;
    for (const auto& packet : packets) {
      if (packet.service_event().has_buffer_cloned()) {
        uint32_t buf_idx = packet.service_event().buffer_cloned();
        if (buf_idx == 0) {
          EXPECT_FALSE(buf0_cloned_timestamp.has_value());
          buf0_cloned_timestamp = packet.timestamp();
        } else if (buf_idx == 1) {
          EXPECT_FALSE(buf1_cloned_timestamp.has_value());
          buf1_cloned_timestamp = packet.timestamp();
        } else {
          FAIL() << "Unexpected buffer number: " << buf_idx;
        }
      }
    }
    ASSERT_TRUE(buf0_cloned_timestamp.has_value());
    ASSERT_TRUE(buf1_cloned_timestamp.has_value());
    // The difference between these two timestamps should be greater than the
    // time it took producer2 to flush.
    int64_t buf_flush_difference =
        static_cast<int64_t>(buf1_cloned_timestamp.value()) -
        static_cast<int64_t>(buf0_cloned_timestamp.value());
    EXPECT_GE(buf_flush_difference, 1000 /*ms*/ * 1000 * 1000);
    EXPECT_LE(buf_flush_difference, 2000 /*ms*/ * 1000 * 1000);
  }

  consumer->DisableTracing();
  auto packets = consumer->ReadBuffers();
  EXPECT_THAT(packets,
              Not(Contains(Property(
                  &protos::gen::TracePacket::service_event,
                  Property(&protos::gen::TracingServiceEvent::has_buffer_cloned,
                           Eq(true))))));
  producer1->WaitForDataSourceStop("ds_1");
  producer2->WaitForDataSourceStop("ds_2");
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, QueryServiceState) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer1 = CreateMockProducer();
  producer1->Connect(svc.get(), "producer1", /*uid=*/0);

  std::unique_ptr<MockProducer> producer2 = CreateMockProducer();
  producer2->Connect(svc.get(), "producer2", /*uid=*/1002);

  producer1->RegisterDataSource("common_ds");
  producer2->RegisterDataSource("common_ds");

  producer1->RegisterDataSource("p1_ds");
  producer2->RegisterDataSource("p2_ds");

  producer2->RegisterDataSource("common_ds");

  TracingServiceState svc_state = consumer->QueryServiceState();

  EXPECT_EQ(svc_state.producers_size(), 2);
  EXPECT_EQ(svc_state.producers().at(0).id(), 1);
  EXPECT_EQ(svc_state.producers().at(0).name(), "producer1");
  EXPECT_EQ(svc_state.producers().at(0).uid(), 0);
  EXPECT_EQ(svc_state.producers().at(1).id(), 2);
  EXPECT_EQ(svc_state.producers().at(1).name(), "producer2");
  EXPECT_EQ(svc_state.producers().at(1).uid(), 1002);

  EXPECT_EQ(svc_state.data_sources_size(), 5);

  auto count_ds = [&](int32_t producer_id, const std::string& ds_name) {
    int count = 0;
    for (const auto& ds : svc_state.data_sources()) {
      if (ds.producer_id() == producer_id &&
          ds.ds_descriptor().name() == ds_name)
        ++count;
    }
    return count;
  };

  EXPECT_EQ(count_ds(1, "common_ds"), 1);
  EXPECT_EQ(count_ds(1, "p1_ds"), 1);
  EXPECT_EQ(count_ds(2, "common_ds"), 2);
  EXPECT_EQ(count_ds(2, "p2_ds"), 1);

  // Test that descriptors are cleared when a producer disconnects.
  producer1.reset();
  svc_state = consumer->QueryServiceState();

  EXPECT_EQ(svc_state.producers_size(), 1);
  EXPECT_EQ(svc_state.data_sources_size(), 3);

  EXPECT_EQ(count_ds(1, "common_ds"), 0);
  EXPECT_EQ(count_ds(1, "p1_ds"), 0);
  EXPECT_EQ(count_ds(2, "common_ds"), 2);
  EXPECT_EQ(count_ds(2, "p2_ds"), 1);
}

TEST_F(TracingServiceImplTest, UpdateDataSource) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer1 = CreateMockProducer();
  producer1->Connect(svc.get(), "producer1", /*uid=*/0);

  std::unique_ptr<MockProducer> producer2 = CreateMockProducer();
  producer2->Connect(svc.get(), "producer2", /*uid=*/1002);

  producer1->RegisterTrackEventDataSource({"cat1"}, 1);
  producer2->RegisterTrackEventDataSource({}, 1);
  producer2->RegisterTrackEventDataSource({}, 2);

  // This request should fail because ID=2 is already registered.
  producer2->RegisterTrackEventDataSource({"this_should_fail"}, 2);

  TracingServiceState svc_state = consumer->QueryServiceState();

  auto parse_desc = [](const perfetto::protos::gen::DataSourceDescriptor& dsd) {
    perfetto::protos::gen::TrackEventDescriptor desc;
    auto desc_raw = dsd.track_event_descriptor_raw();
    EXPECT_TRUE(desc.ParseFromArray(desc_raw.data(), desc_raw.size()));
    return desc;
  };

  EXPECT_EQ(svc_state.data_sources_size(), 3);

  EXPECT_EQ(svc_state.data_sources().at(0).producer_id(), 1);
  EXPECT_EQ(svc_state.data_sources().at(0).ds_descriptor().name(),
            "track_event");
  EXPECT_EQ(svc_state.data_sources().at(0).ds_descriptor().id(), 1u);
  auto ted = parse_desc(svc_state.data_sources().at(0).ds_descriptor());
  EXPECT_EQ(ted.available_categories_size(), 1);
  EXPECT_EQ(ted.available_categories()[0].name(), "cat1");

  EXPECT_EQ(svc_state.data_sources().at(1).producer_id(), 2);
  EXPECT_EQ(svc_state.data_sources().at(1).ds_descriptor().name(),
            "track_event");
  EXPECT_EQ(svc_state.data_sources().at(1).ds_descriptor().id(), 1u);
  ted = parse_desc(svc_state.data_sources().at(1).ds_descriptor());
  EXPECT_EQ(ted.available_categories_size(), 0);

  EXPECT_EQ(svc_state.data_sources().at(2).ds_descriptor().id(), 2u);

  // Test that TrackEvent DataSource is updated.
  producer2->UpdateTrackEventDataSource({"cat1", "cat2"}, 2);

  svc_state = consumer->QueryServiceState();

  EXPECT_EQ(svc_state.data_sources_size(), 3);

  EXPECT_EQ(svc_state.data_sources().at(0).producer_id(), 1);
  EXPECT_EQ(svc_state.data_sources().at(0).ds_descriptor().id(), 1u);
  ted = parse_desc(svc_state.data_sources().at(0).ds_descriptor());
  EXPECT_EQ(ted.available_categories_size(), 1);

  EXPECT_EQ(svc_state.data_sources().at(1).ds_descriptor().id(), 1u);
  ted = parse_desc(svc_state.data_sources().at(1).ds_descriptor());
  EXPECT_EQ(ted.available_categories_size(), 0);

  EXPECT_EQ(svc_state.data_sources().at(2).producer_id(), 2);
  EXPECT_EQ(svc_state.data_sources().at(2).ds_descriptor().id(), 2u);
  ted = parse_desc(svc_state.data_sources().at(2).ds_descriptor());
  EXPECT_EQ(ted.available_categories_size(), 2);
  EXPECT_EQ(ted.available_categories()[0].name(), "cat1");
  EXPECT_EQ(ted.available_categories()[1].name(), "cat2");

  // Test removal of a category.
  producer2->UpdateTrackEventDataSource({"cat2"}, 2);

  svc_state = consumer->QueryServiceState();

  EXPECT_EQ(svc_state.data_sources_size(), 3);
  EXPECT_EQ(svc_state.data_sources().at(2).ds_descriptor().id(), 2u);
  ted = parse_desc(svc_state.data_sources().at(2).ds_descriptor());
  EXPECT_EQ(ted.available_categories_size(), 1);
  EXPECT_EQ(ted.available_categories()[0].name(), "cat2");

  // Test adding a category to the first data source.
  producer2->UpdateTrackEventDataSource({"cat3"}, 1);

  svc_state = consumer->QueryServiceState();

  EXPECT_EQ(svc_state.data_sources_size(), 3);
  EXPECT_EQ(svc_state.data_sources().at(1).ds_descriptor().id(), 1u);
  ted = parse_desc(svc_state.data_sources().at(1).ds_descriptor());
  EXPECT_EQ(ted.available_categories_size(), 1);
  EXPECT_EQ(ted.available_categories()[0].name(), "cat3");
}

TEST_F(TracingServiceImplTest, LimitSessionsPerUid) {
  std::vector<std::unique_ptr<MockConsumer>> consumers;

  auto start_new_session = [&](uid_t uid) -> MockConsumer* {
    TraceConfig trace_config;
    trace_config.add_buffers()->set_size_kb(128);
    trace_config.set_duration_ms(0);  // Unlimited.
    consumers.emplace_back(CreateMockConsumer());
    consumers.back()->Connect(svc.get(), uid);
    consumers.back()->EnableTracing(trace_config);
    return &*consumers.back();
  };

  const int kMaxConcurrentTracingSessionsPerUid = 5;
  const int kUids = 2;

  // Create a bunch of legit sessions (2 uids * 5 sessions).
  for (int i = 0; i < kMaxConcurrentTracingSessionsPerUid * kUids; i++) {
    start_new_session(/*uid=*/static_cast<uid_t>(i) % kUids);
  }

  // Any other session now should fail for the two uids.
  for (int i = 0; i <= kUids; i++) {
    auto* consumer = start_new_session(/*uid=*/static_cast<uid_t>(i) % kUids);
    auto on_fail = task_runner.CreateCheckpoint("uid_" + std::to_string(i));
    EXPECT_CALL(*consumer, OnTracingDisabled(StrNe(""))).WillOnce(on_fail);
  }

  // Wait for failure (only after both attempts).
  for (int i = 0; i <= kUids; i++) {
    task_runner.RunUntilCheckpoint("uid_" + std::to_string(i));
  }

  // The destruction of |consumers| will tear down and stop the good sessions.
}

TEST_F(TracingServiceImplTest, ProducerProvidedSMB) {
  static constexpr size_t kShmSizeBytes = 1024 * 1024;
  static constexpr size_t kShmPageSizeBytes = 4 * 1024;

  std::unique_ptr<MockProducer> producer = CreateMockProducer();

  TestSharedMemory::Factory factory;
  auto shm = factory.CreateSharedMemory(kShmSizeBytes);
  SharedMemory* shm_raw = shm.get();

  // Service should adopt the SMB provided by the producer.
  producer->Connect(svc.get(), "mock_producer", /*uid=*/42, /*pid=*/1025,
                    kDefaultMachineID, /*machine_name=*/{},
                    /*shared_memory_size_hint_bytes=*/0, kShmPageSizeBytes,
                    std::move(shm));
  EXPECT_TRUE(producer->endpoint()->IsShmemProvidedByProducer());
  EXPECT_NE(producer->endpoint()->MaybeSharedMemoryArbiter(), nullptr);
  EXPECT_EQ(producer->endpoint()->shared_memory(), shm_raw);

  producer->WaitForTracingSetup();
  producer->RegisterDataSource("data_source");

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");

  consumer->EnableTracing(trace_config);
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  // Verify that data written to the producer-provided SMB ends up in trace
  // buffer correctly.
  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload");
  }

  auto flush_request = consumer->Flush();
  producer->ExpectFlush(writer.get());
  ASSERT_TRUE(flush_request.WaitForReply());

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
  EXPECT_THAT(consumer->ReadBuffers(),
              Contains(Property(
                  &protos::gen::TracePacket::for_testing,
                  Property(&protos::gen::TestEvent::str, Eq("payload")))));
}

TEST_F(TracingServiceImplTest, ProducerProvidedSMBInvalidSizes) {
  static constexpr size_t kShmSizeBytes = 1024 * 1024;
  static constexpr size_t kShmPageSizeBytes = 20 * 1024;

  std::unique_ptr<MockProducer> producer = CreateMockProducer();

  TestSharedMemory::Factory factory;
  auto shm = factory.CreateSharedMemory(kShmSizeBytes);

  // Service should not adopt the SMB provided by the producer, because the SMB
  // size isn't a multiple of the page size.
  producer->Connect(svc.get(), "mock_producer", /*uid=*/42, /*pid=*/1025,
                    kDefaultMachineID, /*machine_name=*/{},
                    /*shared_memory_size_hint_bytes=*/0, kShmPageSizeBytes,
                    std::move(shm));
  EXPECT_FALSE(producer->endpoint()->IsShmemProvidedByProducer());
  EXPECT_EQ(producer->endpoint()->shared_memory(), nullptr);
}

// If the consumer specifies a UUID in the TraceConfig, the TraceUuid packet
// must match that.
TEST_F(TracingServiceImplTest, UuidPacketMatchesConfigUuid) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  TraceConfig trace_config;
  trace_config.set_trace_uuid_lsb(1);
  trace_config.set_trace_uuid_msb(2);
  trace_config.add_buffers()->set_size_kb(8);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");

  consumer->EnableTracing(trace_config);
  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();

  auto packets = consumer->ReadBuffers();

  EXPECT_THAT(
      packets,
      Contains(Property(&protos::gen::TracePacket::trace_uuid,
                        AllOf(Property(&protos::gen::TraceUuid::lsb, Eq(1)),
                              Property(&protos::gen::TraceUuid::msb, Eq(2))))));
}

// If the consumer does not specify any UUID in the TraceConfig, a random
// UUID must be generated and reported in the TraceUuid packet.
TEST_F(TracingServiceImplTest, RandomUuidIfNoConfigUuid) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(8);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");

  consumer->EnableTracing(trace_config);
  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();

  auto packets = consumer->ReadBuffers();

  EXPECT_THAT(packets,
              Contains(Property(
                  &protos::gen::TracePacket::trace_uuid,
                  Not(AnyOf(Property(&protos::gen::TraceUuid::lsb, Eq(0)),
                            Property(&protos::gen::TraceUuid::msb, Eq(0)))))));
}

TEST_F(TracingServiceImplTest, CloneSession) {
  // The consumer the creates the initial tracing session.
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  // The consumer that clones it and reads back the data.
  std::unique_ptr<MockConsumer> consumer2 = CreateMockConsumer();
  consumer2->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  // Create two data sources, as we'll write on two distinct buffers.
  producer->RegisterDataSource("ds_1");
  producer->RegisterDataSource("ds_2");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(32);  // Buf 0.
  trace_config.add_buffers()->set_size_kb(32);  // Buf 1.
  trace_config.set_trace_uuid_lsb(4242);
  trace_config.set_trace_uuid_msb(3737);
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_1");
  ds_cfg->set_target_buffer(0);
  ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_2");
  ds_cfg->set_target_buffer(1);

  // Add a filter and check that the filter is propagated to the cloned session.
  // The filter allows the `for_testing` field but not the root `timestamp`.
  protozero::FilterBytecodeGenerator filt;
  // Message 0: root Trace proto.
  filt.AddNestedField(1 /* root trace.packet*/, 1);
  filt.EndMessage();
  // Message 1: TracePacket proto. Allow only the `for_testing` and `trace_uuid`
  // sub-fields.
  filt.AddSimpleField(protos::pbzero::TracePacket::kTraceUuidFieldNumber);
  filt.AddSimpleField(protos::pbzero::TracePacket::kForTestingFieldNumber);
  filt.EndMessage();
  trace_config.mutable_trace_filter()->set_bytecode(filt.Serialize().bytecode);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceSetup("ds_2");

  producer->WaitForDataSourceStart("ds_1");
  producer->WaitForDataSourceStart("ds_2");

  std::unique_ptr<TraceWriter> writers[] = {
      producer->CreateTraceWriter("ds_1"),
      producer->CreateTraceWriter("ds_2"),
  };

  // Add some data to both buffers.
  static constexpr size_t kNumTestPackets = 20;
  for (size_t i = 0; i < kNumTestPackets; i++) {
    auto tp = writers[i % 1]->NewTracePacket();
    std::string payload("payload" + std::to_string(i));
    tp->set_for_testing()->set_str(payload.c_str(), payload.size());
    tp->set_timestamp(static_cast<uint64_t>(i));
  }

  auto clone_done = task_runner.CreateCheckpoint("clone_done");
  base::Uuid clone_uuid;
  EXPECT_CALL(*consumer2, OnSessionCloned(_))
      .WillOnce(
          [clone_done, &clone_uuid](const Consumer::OnSessionClonedArgs& args) {
            ASSERT_TRUE(args.success);
            ASSERT_TRUE(args.error.empty());
            // Ensure the LSB is preserved, but the MSB is different. See
            // comments in tracing_service_impl.cc and perfetto_cmd.cc around
            // triggering_subscription_id().
            ASSERT_EQ(args.uuid.lsb(), 4242);
            ASSERT_NE(args.uuid.msb(), 3737);
            clone_uuid = args.uuid;
            clone_done();
          });
  consumer2->CloneSession(1);
  // CloneSession() will implicitly issue a flush. Linearize with that.
  producer->ExpectFlush({writers[0].get(), writers[1].get()});
  task_runner.RunUntilCheckpoint("clone_done");

  // Overwrite the ring buffer of the original session to check that clone
  // actually returns a copy.
  for (size_t i = 0; i < 1000; i++) {
    auto tp = writers[i % 2]->NewTracePacket();
    std::string payload(1000u, 'x');
    tp->set_for_testing()->set_str(payload.c_str(), payload.size());
  }

  auto flush_request = consumer->Flush();
  producer->ExpectFlush({writers[0].get(), writers[1].get()});
  ASSERT_TRUE(flush_request.WaitForReply());

  // Delete the initial tracing session.
  consumer->DisableTracing();
  consumer->FreeBuffers();
  producer->WaitForDataSourceStop("ds_1");
  producer->WaitForDataSourceStop("ds_2");
  consumer->WaitForTracingDisabled();

  // Read back the cloned trace and check the contents.
  auto packets = consumer2->ReadBuffers();
  for (size_t i = 0; i < kNumTestPackets; i++) {
    std::string payload = "payload" + std::to_string(i);
    EXPECT_THAT(packets,
                Contains(Property(
                    &protos::gen::TracePacket::for_testing,
                    Property(&protos::gen::TestEvent::str, Eq(payload)))));
  }

  // Check that the "x" payload written after cloning the session is not there.
  EXPECT_THAT(packets,
              Not(Contains(Property(&protos::gen::TracePacket::for_testing,
                                    Property(&protos::gen::TestEvent::str,
                                             testing::StartsWith("x"))))));

  // Check that the `timestamp` field is filtered out.
  EXPECT_THAT(packets,
              Each(Property(&protos::gen::TracePacket::has_timestamp, false)));

  // Check that the UUID in the trace matches the UUID passed to to the
  // OnCloneSession consumer API.
  EXPECT_THAT(
      packets,
      Contains(Property(
          &protos::gen::TracePacket::trace_uuid,
          AllOf(
              Property(&protos::gen::TraceUuid::msb, Eq(clone_uuid.msb())),
              Property(&protos::gen::TraceUuid::lsb, Eq(clone_uuid.lsb()))))));
}

// Test that a consumer cannot clone a session from a consumer with a different
// uid (unless it's marked as eligible for bugreport, see next test).
TEST_F(TracingServiceImplTest, CloneSessionAcrossUidDenied) {
  // The consumer the creates the initial tracing session.
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  // The consumer that clones it and reads back the data.
  std::unique_ptr<MockConsumer> consumer2 = CreateMockConsumer();
  consumer2->Connect(svc.get(), 1234);

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(32);

  consumer->EnableTracing(trace_config);
  auto flush_request = consumer->Flush();
  ASSERT_TRUE(flush_request.WaitForReply());

  auto clone_done = task_runner.CreateCheckpoint("clone_done");
  EXPECT_CALL(*consumer2, OnSessionCloned(_))
      .WillOnce([clone_done](const Consumer::OnSessionClonedArgs& args) {
        clone_done();
        ASSERT_FALSE(args.success);
        ASSERT_TRUE(base::Contains(args.error, "session from another UID"));
      });
  consumer2->CloneSession(1);
  task_runner.RunUntilCheckpoint("clone_done");
}

// Test that a consumer can clone a session from the shell uid if the trace is
// marked as eligible for bugreport. Android only.
#if PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
TEST_F(TracingServiceImplTest, CloneSessionAcrossUidForBugreport) {
  // The consumer the creates the initial tracing session.
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("ds_1");

  // The consumer that clones it and reads back the data.
  std::unique_ptr<MockConsumer> clone_consumer = CreateMockConsumer();
  clone_consumer->Connect(svc.get(), AID_SHELL);

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(32);
  trace_config.set_bugreport_score(1);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");

  // Add a trace filter and ensure it's ignored for bugreports (b/317065412).
  protozero::FilterBytecodeGenerator filt;
  filt.AddNestedField(1 /* root trace.packet*/, 1);
  filt.EndMessage();
  // Add a random field to keep the generator happy. This technically still
  // filters out the for_testing packet that we are using below.
  filt.AddSimpleField(protos::pbzero::TracePacket::kTraceUuidFieldNumber);
  filt.EndMessage();
  trace_config.mutable_trace_filter()->set_bytecode_v2(
      filt.Serialize().bytecode);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");
  std::unique_ptr<TraceWriter> writer = producer->CreateTraceWriter("ds_1");
  writer->NewTracePacket()->set_for_testing()->set_str("payload");
  writer.reset();

  auto flush_request = consumer->Flush();
  FlushFlags flush_flags(FlushFlags::Initiator::kConsumerSdk,
                         FlushFlags::Reason::kExplicit);
  producer->ExpectFlush({}, /*reply=*/true, flush_flags);
  ASSERT_TRUE(flush_request.WaitForReply());

  auto clone_done = task_runner.CreateCheckpoint("clone_done");
  EXPECT_CALL(*clone_consumer, OnSessionCloned(_))
      .WillOnce([clone_done](const Consumer::OnSessionClonedArgs& args) {
        clone_done();
        ASSERT_TRUE(args.success);
      });

  FlushFlags flush_flags2(FlushFlags::Initiator::kTraced,
                          FlushFlags::Reason::kTraceClone,
                          FlushFlags::CloneTarget::kBugreport);
  producer->ExpectFlush({}, /*reply=*/true, flush_flags2);

  clone_consumer->CloneSession(kBugreportSessionId);
  task_runner.RunUntilCheckpoint("clone_done");

  auto packets = clone_consumer->ReadBuffers();
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  HasSubstr("payload")))));
}
#endif  // OS_ANDROID

TEST_F(TracingServiceImplTest, TransferOnClone) {
  // The consumer the creates the initial tracing session.
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  // Create two data sources, as we'll write on two distinct buffers.
  producer->RegisterDataSource("ds_1");
  producer->RegisterDataSource("ds_2");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(1024);  // Buf 0.
  auto* buf1_cfg = trace_config.add_buffers();    // Buf 1 (transfer_on_clone).
  buf1_cfg->set_size_kb(1024);
  buf1_cfg->set_transfer_on_clone(true);
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_1");
  ds_cfg->set_target_buffer(0);
  ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_2");
  ds_cfg->set_target_buffer(1);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceSetup("ds_2");

  producer->WaitForDataSourceStart("ds_1");
  producer->WaitForDataSourceStart("ds_2");

  std::unique_ptr<TraceWriter> writers[] = {
      producer->CreateTraceWriter("ds_1"),
      producer->CreateTraceWriter("ds_2"),
  };

  // Write once in the first buffer. This is expected persist across clones.
  static constexpr int kNumTestPackets = 10;
  for (int n = 0; n < kNumTestPackets; n++) {
    auto tp = writers[0]->NewTracePacket();
    base::StackString<64> payload("persistent_%d", n);
    tp->set_for_testing()->set_str(payload.c_str(), payload.len());
  }

  const int kLastIteration = 3;
  for (int iteration = 1; iteration <= kLastIteration; iteration++) {
    // The consumer the creates the initial tracing session.
    std::unique_ptr<MockConsumer> clone_consumer = CreateMockConsumer();
    clone_consumer->Connect(svc.get());

    // Add some new data to the 2nd buffer, which is transferred.
    // Omit the writing the last iteration to test we get an empty buffer.
    for (int n = 0; n < kNumTestPackets && iteration != kLastIteration; n++) {
      auto tp = writers[1]->NewTracePacket();
      base::StackString<64> payload("transferred_%d_%d", iteration, n);
      tp->set_for_testing()->set_str(payload.c_str(), payload.len());
    }

    std::string clone_checkpoint_name = "clone_" + std::to_string(iteration);
    auto clone_done = task_runner.CreateCheckpoint(clone_checkpoint_name);
    base::Uuid clone_uuid;
    EXPECT_CALL(*clone_consumer, OnSessionCloned(_)).WillOnce(clone_done);
    clone_consumer->CloneSession(1);

    // CloneSession() will implicitly issue a flush. Linearize with that.
    EXPECT_CALL(
        *producer,
        Flush(_, Pointee(producer->GetDataSourceInstanceId("ds_1")), 1, _))
        .WillOnce([&](FlushRequestID flush_req_id, const DataSourceInstanceID*,
                      size_t, FlushFlags) {
          writers[0]->Flush();
          producer->endpoint()->NotifyFlushComplete(flush_req_id);
        });
    EXPECT_CALL(
        *producer,
        Flush(_, Pointee(producer->GetDataSourceInstanceId("ds_2")), 1, _))
        .WillOnce([&](FlushRequestID flush_req_id, const DataSourceInstanceID*,
                      size_t, FlushFlags) {
          writers[1]->Flush();
          producer->endpoint()->NotifyFlushComplete(flush_req_id);
        });
    task_runner.RunUntilCheckpoint(clone_checkpoint_name);

    auto packets = clone_consumer->ReadBuffers();
    std::vector<std::string> actual_payloads;
    for (const auto& packet : packets) {
      if (packet.has_for_testing())
        actual_payloads.emplace_back(packet.for_testing().str());
    }
    std::vector<std::string> expected_payloads;
    for (int n = 0; n < kNumTestPackets; n++) {
      base::StackString<64> expected_payload("persistent_%d", n);
      expected_payloads.emplace_back(expected_payload.ToStdString());
    }
    for (int n = 0; n < kNumTestPackets && iteration != kLastIteration; n++) {
      base::StackString<64> expected_payload("transferred_%d_%d", iteration, n);
      expected_payloads.emplace_back(expected_payload.ToStdString());
    }
    ASSERT_THAT(actual_payloads, ElementsAreArray(expected_payloads));
  }  // for (iteration)

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("ds_1");
  producer->WaitForDataSourceStop("ds_2");
  consumer->WaitForTracingDisabled();

  // Read the data from the primary (non-cloned) tracing session. Check that
  // it doesn't have any "transferred_xxx" payload but only the "persistent_xxx"
  // coming from the standard non-transferred buffer.
  auto packets = consumer->ReadBuffers();
  EXPECT_THAT(packets,
              Not(Contains(Property(&protos::gen::TracePacket::for_testing,
                                    Property(&protos::gen::TestEvent::str,
                                             HasSubstr("transferred_"))))));
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  HasSubstr("persistent_")))));
}

TEST_F(TracingServiceImplTest, ClearBeforeClone) {
  // The consumer that creates the initial tracing session.
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  // Unused. This buffer is created only to make the test less trivial and cover
  // the case of the clear-bufferd to be the beyond the 0th entry.
  trace_config.add_buffers()->set_size_kb(32);

  auto* buf_cfg = trace_config.add_buffers();
  buf_cfg->set_size_kb(1024);
  buf_cfg->set_clear_before_clone(true);
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_1");
  ds_cfg->set_target_buffer(1);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  std::unique_ptr<TraceWriter> writer = producer->CreateTraceWriter("ds_1");

  // These packets, emitted before the clone, should be dropped.
  for (int i = 0; i < 3; i++) {
    writer->NewTracePacket()->set_for_testing()->set_str("before_clone");
  }
  auto flush_request = consumer->Flush();
  producer->ExpectFlush(writer.get());
  ASSERT_TRUE(flush_request.WaitForReply());

  // The consumer the creates the initial tracing session.
  std::unique_ptr<MockConsumer> clone_consumer = CreateMockConsumer();
  clone_consumer->Connect(svc.get());

  auto clone_done = task_runner.CreateCheckpoint("clone_done");
  EXPECT_CALL(*clone_consumer, OnSessionCloned(_)).WillOnce(clone_done);
  clone_consumer->CloneSession(1);

  // CloneSession() will implicitly issue a flush. Write some other packets
  // in that callback. Those are the only ones that should survive in the cloned
  // session.
  FlushFlags flush_flags(FlushFlags::Initiator::kTraced,
                         FlushFlags::Reason::kTraceClone);
  EXPECT_CALL(*producer, Flush(_, _, _, flush_flags))
      .WillOnce([&](FlushRequestID flush_req_id, const DataSourceInstanceID*,
                    size_t, FlushFlags) {
        writer->NewTracePacket()->set_for_testing()->set_str("after_clone");
        writer->Flush(
            [&] { producer->endpoint()->NotifyFlushComplete(flush_req_id); });
      });

  task_runner.RunUntilCheckpoint("clone_done");

  auto packets = clone_consumer->ReadBuffers();
  EXPECT_THAT(packets,
              Not(Contains(Property(&protos::gen::TracePacket::for_testing,
                                    Property(&protos::gen::TestEvent::str,
                                             HasSubstr("before_clone"))))));
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  HasSubstr("after_clone")))));
}

TEST_F(TracingServiceImplTest, CloneMainSessionStopped) {
  // The consumer that creates the initial tracing session.
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer1");
  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(1024);  // Buf 0.
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_1");
  ds_cfg->set_target_buffer(0);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  std::unique_ptr<TraceWriter> writer = producer->CreateTraceWriter("ds_1");
  {
    auto packet = writer->NewTracePacket();
    packet->set_for_testing()->set_str("before_clone");
  }
  writer->Flush();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();

  // The tracing session is disabled, but it's still there. We can still clone
  // it.
  std::unique_ptr<MockConsumer> clone_consumer = CreateMockConsumer();
  clone_consumer->Connect(svc.get());

  auto clone_done = task_runner.CreateCheckpoint("clone_done");
  EXPECT_CALL(*clone_consumer, OnSessionCloned(_)).WillOnce(clone_done);
  clone_consumer->CloneSession(1);

  auto packets = clone_consumer->ReadBuffers();
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  HasSubstr("before_clone")))));
}

TEST_F(TracingServiceImplTest, CloneConsumerDisconnect) {
  // The consumer that creates the initial tracing session.
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer1");
  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(1024);  // Buf 0.
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_1");
  ds_cfg->set_target_buffer(0);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  std::unique_ptr<TraceWriter> writer1 = producer->CreateTraceWriter("ds_1");

  std::unique_ptr<MockConsumer> clone_consumer = CreateMockConsumer();
  clone_consumer->Connect(svc.get());

  // CloneSession() will issue a flush.
  std::string producer1_flush_checkpoint_name = "producer1_flush_requested";
  FlushRequestID flush1_req_id;
  auto flush1_requested =
      task_runner.CreateCheckpoint(producer1_flush_checkpoint_name);
  EXPECT_CALL(*producer, Flush(_, _, _, _))
      .WillOnce([&](FlushRequestID req_id, const DataSourceInstanceID*, size_t,
                    FlushFlags) {
        flush1_req_id = req_id;
        flush1_requested();
      });
  clone_consumer->CloneSession(1);

  task_runner.RunUntilCheckpoint(producer1_flush_checkpoint_name);

  // producer hasn't replied to the flush yet, so the clone operation is still
  // pending.

  // The clone_consumer disconnect and goes away.
  clone_consumer.reset();

  // producer replies to the flush request now.
  writer1->Flush();
  producer->endpoint()->NotifyFlushComplete(flush1_req_id);
  task_runner.RunUntilIdle();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, CloneMainSessionGoesAwayDuringFlush) {
  // The consumer that creates the initial tracing session.
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer1 = CreateMockProducer();
  producer1->Connect(svc.get(), "mock_producer1");
  producer1->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(1024);  // Buf 0.
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_1");
  ds_cfg->set_target_buffer(0);

  consumer->EnableTracing(trace_config);
  producer1->WaitForTracingSetup();
  producer1->WaitForDataSourceSetup("ds_1");
  producer1->WaitForDataSourceStart("ds_1");

  std::unique_ptr<TraceWriter> writer1 = producer1->CreateTraceWriter("ds_1");

  {
    auto tp = writer1->NewTracePacket();
    tp->set_for_testing()->set_str("buf1_beforeflush");
  }
  writer1->Flush();

  std::unique_ptr<MockConsumer> clone_consumer = CreateMockConsumer();
  clone_consumer->Connect(svc.get());

  std::string clone_done_name = "consumer1_clone_done";
  auto clone_done = task_runner.CreateCheckpoint(clone_done_name);
  EXPECT_CALL(*clone_consumer, OnSessionCloned)
      .Times(1)
      .WillOnce([&](const Consumer::OnSessionClonedArgs& args) {
        EXPECT_FALSE(args.success);
        EXPECT_THAT(args.error, HasSubstr("Original session ended"));
        clone_done();
      });
  clone_consumer->CloneSession(1);

  std::string producer1_flush_checkpoint_name = "producer1_flush_requested";
  auto flush1_requested =
      task_runner.CreateCheckpoint(producer1_flush_checkpoint_name);
  FlushRequestID flush1_req_id;

  // CloneSession() will issue a flush.
  EXPECT_CALL(*producer1, Flush(_, _, _, _))
      .WillOnce([&](FlushRequestID flush_id, const DataSourceInstanceID*,
                    size_t, FlushFlags) {
        flush1_req_id = flush_id;
        flush1_requested();
      });

  task_runner.RunUntilCheckpoint(producer1_flush_checkpoint_name);

  // The main session goes away.
  consumer->DisableTracing();
  producer1->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();
  consumer.reset();

  task_runner.RunUntilCheckpoint(clone_done_name);

  // producer1 replies to flush much later.
  producer1->endpoint()->NotifyFlushComplete(flush1_req_id);
  task_runner.RunUntilIdle();
}

TEST_F(TracingServiceImplTest, CloneTransferFlush) {
  // The consumer the creates the initial tracing session.
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer1 = CreateMockProducer();
  producer1->Connect(svc.get(), "mock_producer1");
  producer1->RegisterDataSource("ds_1");

  std::unique_ptr<MockProducer> producer2 = CreateMockProducer();
  producer2->Connect(svc.get(), "mock_producer2");
  producer2->RegisterDataSource("ds_2");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(1024);  // Buf 0.
  auto* buf1_cfg = trace_config.add_buffers();    // Buf 1 (transfer_on_clone).
  buf1_cfg->set_size_kb(1024);
  buf1_cfg->set_transfer_on_clone(true);
  buf1_cfg->set_clear_before_clone(true);
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_1");
  ds_cfg->set_target_buffer(0);
  ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_2");
  ds_cfg->set_target_buffer(1);

  consumer->EnableTracing(trace_config);
  producer1->WaitForTracingSetup();
  producer1->WaitForDataSourceSetup("ds_1");

  producer2->WaitForTracingSetup();
  producer2->WaitForDataSourceSetup("ds_2");

  producer1->WaitForDataSourceStart("ds_1");
  producer2->WaitForDataSourceStart("ds_2");

  std::unique_ptr<TraceWriter> writer1 = producer1->CreateTraceWriter("ds_1");
  std::unique_ptr<TraceWriter> writer2 = producer2->CreateTraceWriter("ds_2");

  {
    auto tp = writer1->NewTracePacket();
    tp->set_for_testing()->set_str("buf1_beforeflush");
  }

  {
    std::unique_ptr<MockConsumer> clone_consumer = CreateMockConsumer();
    clone_consumer->Connect(svc.get());

    {
      auto tp = writer2->NewTracePacket();
      tp->set_for_testing()->set_str("buf2_beforeflush");
    }

    std::string clone_checkpoint_name = "clone";
    auto clone_done = task_runner.CreateCheckpoint(clone_checkpoint_name);
    EXPECT_CALL(*clone_consumer, OnSessionCloned(_)).WillOnce(clone_done);
    clone_consumer->CloneSession(1);

    std::string producer1_flush_checkpoint_name = "producer1_flush_requested";
    FlushRequestID flush1_req_id;
    auto flush1_requested =
        task_runner.CreateCheckpoint(producer1_flush_checkpoint_name);
    std::string producer2_flush_checkpoint_name = "producer2_flush_requested";
    FlushRequestID flush2_req_id;
    auto flush2_requested =
        task_runner.CreateCheckpoint(producer2_flush_checkpoint_name);

    // CloneSession() will issue a flush.
    EXPECT_CALL(*producer1, Flush(_, _, _, _))
        .WillOnce([&](FlushRequestID req_id, const DataSourceInstanceID*,
                      size_t, FlushFlags) {
          flush1_req_id = req_id;
          flush1_requested();
        });
    EXPECT_CALL(*producer2, Flush(_, _, _, _))
        .WillOnce([&](FlushRequestID req_id, const DataSourceInstanceID*,
                      size_t, FlushFlags) {
          flush2_req_id = req_id;
          flush2_requested();
        });

    task_runner.RunUntilCheckpoint(producer1_flush_checkpoint_name);
    task_runner.RunUntilCheckpoint(producer2_flush_checkpoint_name);

    // producer1 is fast and replies to the Flush request immediately.
    writer1->Flush();
    producer1->endpoint()->NotifyFlushComplete(flush1_req_id);
    task_runner.RunUntilIdle();

    // producer1 writes another packet, after acking the flush.
    {
      auto tp = writer1->NewTracePacket();
      tp->set_for_testing()->set_str("buf1_afterflush");
    }
    writer1->Flush();

    // producer2 is slower and is still writing data.
    {
      auto tp = writer2->NewTracePacket();
      tp->set_for_testing()->set_str("buf2_afterflush");
    }

    // now producer2 replies to the Flush request.
    writer2->Flush();
    producer2->endpoint()->NotifyFlushComplete(flush2_req_id);
    task_runner.RunUntilCheckpoint(clone_checkpoint_name);

    auto packets = clone_consumer->ReadBuffers();
    std::vector<std::string> actual_payloads;
    for (const auto& packet : packets) {
      if (packet.has_for_testing())
        actual_payloads.emplace_back(packet.for_testing().str());
    }
    EXPECT_THAT(actual_payloads, Contains("buf1_beforeflush"));
    EXPECT_THAT(actual_payloads, Contains("buf2_beforeflush"));
    // This packet was sent after producer1 acked the flush. producer2 hadn't
    // acked the flush yet, but producer2's buffer is on a separate flush group.
    EXPECT_THAT(actual_payloads, Not(Contains("buf1_afterflush")));
    EXPECT_THAT(actual_payloads, Contains("buf2_afterflush"));
  }

  consumer->DisableTracing();
  producer1->WaitForDataSourceStop("ds_1");
  producer2->WaitForDataSourceStop("ds_2");
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, CloneSessionByName) {
  // The consumer the creates the initial tracing session.
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  // The consumer that clones it and reads back the data.
  std::unique_ptr<MockConsumer> consumer2 = CreateMockConsumer();
  consumer2->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(32);
  trace_config.set_unique_session_name("my_unique_session_name");
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_1");
  ds_cfg->set_target_buffer(0);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  std::unique_ptr<TraceWriter> writer = producer->CreateTraceWriter("ds_1");

  static constexpr size_t kNumTestPackets = 20;
  for (size_t i = 0; i < kNumTestPackets; i++) {
    auto tp = writer->NewTracePacket();
    std::string payload("payload" + std::to_string(i));
    tp->set_for_testing()->set_str(payload.c_str(), payload.size());
    tp->set_timestamp(static_cast<uint64_t>(i));
  }

  {
    auto clone_done = task_runner.CreateCheckpoint("clone_done");
    EXPECT_CALL(*consumer2, OnSessionCloned(_))
        .WillOnce([clone_done](const Consumer::OnSessionClonedArgs& args) {
          ASSERT_TRUE(args.success);
          ASSERT_TRUE(args.error.empty());
          clone_done();
        });
    ConsumerEndpoint::CloneSessionArgs args;
    args.unique_session_name = "my_unique_session_name";
    consumer2->endpoint()->CloneSession(std::move(args));
    // CloneSession() will implicitly issue a flush. Linearize with that.
    producer->ExpectFlush(writer.get());
    task_runner.RunUntilCheckpoint("clone_done");
  }

  // Disable the initial tracing session.
  consumer->DisableTracing();
  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();

  // Read back the cloned trace and the original trace.
  auto packets = consumer->ReadBuffers();
  auto cloned_packets = consumer2->ReadBuffers();
  for (size_t i = 0; i < kNumTestPackets; i++) {
    std::string payload = "payload" + std::to_string(i);
    EXPECT_THAT(packets,
                Contains(Property(
                    &protos::gen::TracePacket::for_testing,
                    Property(&protos::gen::TestEvent::str, Eq(payload)))));
    EXPECT_THAT(cloned_packets,
                Contains(Property(
                    &protos::gen::TracePacket::for_testing,
                    Property(&protos::gen::TestEvent::str, Eq(payload)))));
  }

  // Delete the original tracing session.
  consumer->FreeBuffers();

  {
    std::unique_ptr<MockConsumer> consumer3 = CreateMockConsumer();
    consumer3->Connect(svc.get());

    // The original session is gone. The cloned session is still there. It
    // should not be possible to clone that by name.

    auto clone_failed = task_runner.CreateCheckpoint("clone_failed");
    EXPECT_CALL(*consumer3, OnSessionCloned(_))
        .WillOnce([clone_failed](const Consumer::OnSessionClonedArgs& args) {
          EXPECT_FALSE(args.success);
          EXPECT_THAT(args.error, HasSubstr("Tracing session not found"));
          clone_failed();
        });
    ConsumerEndpoint::CloneSessionArgs args_f;
    args_f.unique_session_name = "my_unique_session_name";
    consumer3->endpoint()->CloneSession(std::move(args_f));
    task_runner.RunUntilCheckpoint("clone_failed");

    // But it should be possible to clone that by id.
    auto clone_success = task_runner.CreateCheckpoint("clone_success");
    EXPECT_CALL(*consumer3, OnSessionCloned(_))
        .WillOnce([clone_success](const Consumer::OnSessionClonedArgs& args) {
          EXPECT_TRUE(args.success);
          clone_success();
        });
    ConsumerEndpoint::CloneSessionArgs args_s;
    args_s.tsid = GetLastTracingSessionId(consumer3.get());
    consumer3->endpoint()->CloneSession(std::move(args_s));
    task_runner.RunUntilCheckpoint("clone_success");
  }
}

TEST_F(TracingServiceImplTest, CloneSnapshotTriggerProducesEvent) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  constexpr uid_t kMockProducerUid = 77777;
  constexpr auto kMockProducerName = "mock_producer";
  producer->Connect(svc.get(), kMockProducerName, kMockProducerUid);
  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("ds_1");
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::CLONE_SNAPSHOT);
  trigger_config->set_trigger_timeout_ms(8.64e+7);
  auto* trigger = trigger_config->add_triggers();
  static constexpr auto kCloneTriggerName = "clone_trigger_name";
  trigger->set_name(kCloneTriggerName);
  trigger->set_stop_delay_ms(1);

  consumer->ObserveEvents(ObservableEvents::TYPE_CLONE_TRIGGER_HIT);
  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  producer->endpoint()->ActivateTriggers({"clone_trigger_name"});

  const auto events = consumer->WaitForObservableEvents();
  ASSERT_TRUE(events.has_clone_trigger_hit());
  const auto& trigger_hit_event = events.clone_trigger_hit();
  EXPECT_EQ(trigger_hit_event.trigger_name(), kCloneTriggerName);
  EXPECT_EQ(trigger_hit_event.producer_name(), kMockProducerName);
  EXPECT_EQ(trigger_hit_event.producer_uid(), kMockProducerUid);
  EXPECT_GT(trigger_hit_event.boot_time_ns(), 0ul);
  EXPECT_EQ(trigger_hit_event.trigger_delay_ms(), 1u);

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, CloneSessionEmitsTrigger) {
  // The consumer the creates the initial tracing session.
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  // The consumer that clones and read the trace.
  std::unique_ptr<MockConsumer> consumer2 = CreateMockConsumer();
  consumer2->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(32);
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_1");
  ds_cfg->set_target_buffer(0);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  std::unique_ptr<TraceWriter> writer = producer->CreateTraceWriter("ds_1");

  static constexpr auto kTestPayload = "test_payload_string";
  writer->NewTracePacket()->set_for_testing()->set_str(kTestPayload);

  static constexpr auto kCloneTriggerName = "trigger_name";
  static constexpr auto kCloneTriggerProducerName = "trigger_producer_name";
  static constexpr uid_t kCloneTriggerProducerUid = 42;
  static constexpr uint64_t kCloneTriggerTimestamp = 456789123;
  static constexpr uint64_t kCloneTriggerDelayMs = 104;
  {
    auto clone_done = task_runner.CreateCheckpoint("clone_done");
    EXPECT_CALL(*consumer2, OnSessionCloned(_))
        .WillOnce([clone_done](const Consumer::OnSessionClonedArgs& args) {
          ASSERT_TRUE(args.success);
          ASSERT_TRUE(args.error.empty());
          clone_done();
        });
    ConsumerEndpoint::CloneSessionArgs args;
    args.tsid = GetLastTracingSessionId(consumer2.get());
    args.clone_trigger_name = kCloneTriggerName;
    args.clone_trigger_producer_name = kCloneTriggerProducerName;
    args.clone_trigger_trusted_producer_uid = kCloneTriggerProducerUid;
    args.clone_trigger_boot_time_ns = kCloneTriggerTimestamp;
    args.clone_trigger_delay_ms = kCloneTriggerDelayMs;
    consumer2->endpoint()->CloneSession(std::move(args));
    // CloneSession() will implicitly issue a flush. Linearize with that.
    producer->ExpectFlush(writer.get());
    task_runner.RunUntilCheckpoint("clone_done");
  }

  // Disable the initial tracing session.
  consumer->DisableTracing();
  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();

  // Read back the cloned trace and the original trace.
  auto packets = consumer->ReadBuffers();
  auto cloned_packets = consumer2->ReadBuffers();

  const auto test_payload_matcher =
      Property(&protos::gen::TracePacket::for_testing,
               Property(&protos::gen::TestEvent::str, Eq(kTestPayload)));

  EXPECT_THAT(packets, Contains(test_payload_matcher));
  // Assert original trace doesn't contain "clone_snapshot_trigger" packet.
  EXPECT_THAT(
      packets,
      Not(Contains(Property(
          &protos::gen::TracePacket::has_clone_snapshot_trigger, Eq(true)))));

  EXPECT_THAT(cloned_packets, Contains(test_payload_matcher));
  std::vector<protos::gen::TracePacket> clone_trigger_packets;
  for (const auto& packet : cloned_packets) {
    if (packet.has_clone_snapshot_trigger()) {
      clone_trigger_packets.push_back(packet);
    }
  }
  ASSERT_EQ(clone_trigger_packets.size(), 1ul);
  EXPECT_EQ(clone_trigger_packets[0].timestamp(), kCloneTriggerTimestamp);

  const auto trigger = clone_trigger_packets[0].clone_snapshot_trigger();
  EXPECT_EQ(trigger.trigger_name(), kCloneTriggerName);
  EXPECT_EQ(trigger.producer_name(), kCloneTriggerProducerName);
  EXPECT_EQ(trigger.trusted_producer_uid(),
            static_cast<int32_t>(kCloneTriggerProducerUid));
  EXPECT_EQ(trigger.stop_delay_ms(), kCloneTriggerDelayMs);
  EXPECT_EQ(trigger.trigger_mode(),
            static_cast<int32_t>(TraceConfig::TriggerConfig::CLONE_SNAPSHOT));

  EXPECT_THAT(GetAuthoritativeTriggers(packets), IsEmpty());
  EXPECT_THAT(GetAuthoritativeTriggers(cloned_packets),
              ElementsAre(kCloneTriggerName));

  // A second ReadBuffers() should not reemit the clone_snapshot_trigger.
  cloned_packets = consumer2->ReadBuffers();
  EXPECT_THAT(GetAuthoritativeTriggers(cloned_packets), IsEmpty());
  EXPECT_THAT(
      cloned_packets,
      Not(Contains(Property(
          &protos::gen::TracePacket::has_clone_snapshot_trigger, Eq(true)))));
}

TEST_F(TracingServiceImplTest, CloneWithFileDescriptorNoWriteIntoFile) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockConsumer> clone_consumer = CreateMockConsumer();
  clone_consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("data_source");

  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload");
  }
  writer->Flush();

  base::TempFile cloned_session_file = base::TempFile::Create().ValueOrDie();

  auto clone_done = task_runner.CreateCheckpoint("clone_done");
  EXPECT_CALL(*clone_consumer, OnSessionCloned(_))
      .WillOnce([clone_done](const Consumer::OnSessionClonedArgs& args) {
        ASSERT_TRUE(args.success);
        ASSERT_TRUE(args.error.empty());
        clone_done();
      });
  ConsumerEndpoint::CloneSessionArgs clone_args;
  clone_args.tsid = GetLastTracingSessionId(consumer.get());
  clone_args.output_file_fd = base::ScopedFile(dup(cloned_session_file.fd()));
  clone_consumer->endpoint()->CloneSession(std::move(clone_args));
  producer->ExpectFlush(writer.get());
  task_runner.RunUntilCheckpoint("clone_done");

  // Assert traced doesn't write buffers to the file descriptor if session to
  // clone is not the 'write_into_file' session.
  EXPECT_EQ(base::GetFileSize(cloned_session_file.path()).value_or(-1), 0ul);
  auto clone_consumer_buffers = clone_consumer->ReadBuffers();
  EXPECT_THAT(GetForTestingStrings(clone_consumer_buffers),
              ElementsAre("payload"));

  auto consumer_buffers = consumer->ReadBuffers();
  EXPECT_THAT(GetForTestingStrings(consumer_buffers), ElementsAre("payload"));
}

TEST_F(TracingServiceImplTest,
       BufferTypeSelectsHighestSupportedImplementation) {
  auto consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  TraceConfig trace_config;
  auto* v1_buffer = trace_config.add_buffers();
  v1_buffer->set_size_kb(128);
  v1_buffer->set_experimental_mode(TraceConfig::BufferConfig::TRACE_BUFFER_V2);
  v1_buffer->mutable_buffer_type()->mutable_v1();

  auto* v2_buffer = trace_config.add_buffers();
  v2_buffer->set_size_kb(128);
  v2_buffer->mutable_buffer_type()->mutable_v1();
  v2_buffer->mutable_buffer_type()->mutable_v2();

  auto* v3_buffer = trace_config.add_buffers();
  v3_buffer->set_size_kb(128);
  v3_buffer->mutable_buffer_type()->mutable_v1();
  v3_buffer->mutable_buffer_type()->mutable_v2();
  v3_buffer->mutable_buffer_type()->mutable_v3();

  // Without zstd, none of the listed types is supported, so this one gets V2.
  auto* v3_only_buffer = trace_config.add_buffers();
  v3_only_buffer->set_size_kb(128);
  v3_only_buffer->set_experimental_mode(
      TraceConfig::BufferConfig::TRACE_BUFFER_V2);
  v3_only_buffer->mutable_buffer_type()->mutable_v3();

  consumer->EnableTracing(trace_config);
  consumer->GetTraceStats();
  const TraceStats stats = consumer->WaitForTraceStats(/*success=*/true);
  ASSERT_EQ(stats.buffer_stats().size(), 4u);
  EXPECT_EQ(stats.buffer_stats()[0].buffer_type(),
            TraceStats::BufferStats::BUFFER_TYPE_V1);
  EXPECT_EQ(stats.buffer_stats()[1].buffer_type(),
            TraceStats::BufferStats::BUFFER_TYPE_V2);
  EXPECT_EQ(stats.buffer_stats()[2].buffer_type(),
            PERFETTO_BUILDFLAG(PERFETTO_ZSTD)
                ? TraceStats::BufferStats::BUFFER_TYPE_V3
                : TraceStats::BufferStats::BUFFER_TYPE_V2);
  EXPECT_EQ(stats.buffer_stats()[3].buffer_type(),
            PERFETTO_BUILDFLAG(PERFETTO_ZSTD)
                ? TraceStats::BufferStats::BUFFER_TYPE_V3
                : TraceStats::BufferStats::BUFFER_TYPE_V2);

  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, BufferTypeUsesLegacyModeOnlyWhenAbsent) {
  auto consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  TraceConfig trace_config;
  // No buffer_type and no mode, so the service creates the default.
  trace_config.add_buffers()->set_size_kb(128);

  // A newer client can list a type this service doesn't know yet. It arrives
  // as an unknown field, so the service falls back to V2 and ignores
  // experimental_mode. If it read the removed mode 2, tracing would fail.
  protozero::HeapBuffered<protozero::Message> unknown_type;
  unknown_type->AppendBytes(999, "", 0);
  auto* unknown = trace_config.add_buffers();
  unknown->set_size_kb(128);
  unknown->set_experimental_mode(
      static_cast<TraceConfig::BufferConfig::ExperimentalMode>(2));
  ASSERT_TRUE(unknown->mutable_buffer_type()->ParseFromString(
      unknown_type.SerializeAsString()));

  consumer->EnableTracing(trace_config);
  consumer->GetTraceStats();
  const TraceStats stats = consumer->WaitForTraceStats(/*success=*/true);
  ASSERT_EQ(stats.buffer_stats().size(), 2u);
  EXPECT_EQ(stats.buffer_stats()[0].buffer_type(),
            TraceStats::BufferStats::BUFFER_TYPE_V2);
  EXPECT_EQ(stats.buffer_stats()[1].buffer_type(),
            TraceStats::BufferStats::BUFFER_TYPE_V2);

  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, InvalidBufferSizes) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_buffers()->set_size_kb(256);
  trace_config.add_buffers()->set_size_kb(4 * 1024 * 1024);
  auto* ds = trace_config.add_data_sources();
  auto* ds_config = ds->mutable_config();
  ds_config->set_name("data_source");
  consumer->EnableTracing(trace_config);

  std::string error;
  auto checkpoint = task_runner.CreateCheckpoint("tracing_disabled");
  EXPECT_CALL(*consumer, OnTracingDisabled(_))
      .WillOnce(DoAll(SaveArg<0>(&error), checkpoint));
  task_runner.RunUntilCheckpoint("tracing_disabled");
  EXPECT_THAT(error, HasSubstr("buffers[2]: size_kb must be nonzero"));
}

TEST_F(TracingServiceImplTest, UnknownBufferExperimentalMode) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  TraceConfig trace_config;
  auto* buffer = trace_config.add_buffers();
  buffer->set_size_kb(128);
  // experimental_mode 2 is reserved and unknown to the service.
  buffer->set_experimental_mode(
      static_cast<TraceConfig::BufferConfig::ExperimentalMode>(2));
  consumer->EnableTracing(trace_config);

  std::string error;
  auto checkpoint = task_runner.CreateCheckpoint("tracing_disabled");
  EXPECT_CALL(*consumer, OnTracingDisabled(_))
      .WillOnce(DoAll(SaveArg<0>(&error), checkpoint));
  task_runner.RunUntilCheckpoint("tracing_disabled");
  EXPECT_THAT(error, HasSubstr("buffers[0]: Unknown experimental_mode 2"));
}

TEST_F(TracingServiceImplTest, StringFiltering) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(32);  // Buf 0.
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_1");
  ds_cfg->set_target_buffer(0);

  protozero::FilterBytecodeGenerator filt;
  // Message 0: root Trace proto.
  filt.AddNestedField(1 /* root trace.packet*/, 1);
  filt.EndMessage();
  // Message 1: TracePacket proto. Allow only the `for_testing` sub-field.
  filt.AddNestedField(protos::pbzero::TracePacket::kForTestingFieldNumber, 2);
  filt.EndMessage();
  // Message 2: TestEvent proto. Allow only the `str` sub-field as a string.
  filt.AddFilterStringField(protos::pbzero::TestEvent::kStrFieldNumber,
                            /*semantic_type=*/0, /*allow_in_v1=*/false,
                            /*allow_in_v2=*/false);
  filt.EndMessage();
  trace_config.mutable_trace_filter()->set_bytecode_v2(
      filt.Serialize().bytecode);

  auto* chain =
      trace_config.mutable_trace_filter()->mutable_string_filter_chain();
  auto* rule = chain->add_rules();
  rule->set_policy(
      protos::gen::TraceConfig::TraceFilter::SFP_ATRACE_MATCH_REDACT_GROUPS);
  rule->set_atrace_payload_starts_with("payload1");
  rule->set_regex_pattern(R"(B\|\d+\|pay(lo)ad1(\d*))");

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  std::unique_ptr<TraceWriter> writer = producer->CreateTraceWriter("ds_1");
  static constexpr size_t kNumTestPackets = 20;
  for (size_t i = 0; i < kNumTestPackets; i++) {
    auto tp = writer->NewTracePacket();
    std::string payload("B|1023|payload" + std::to_string(i));
    tp->set_for_testing()->set_str(payload.c_str(), payload.size());
  }

  auto flush_request = consumer->Flush();
  producer->ExpectFlush(writer.get());
  ASSERT_TRUE(flush_request.WaitForReply());

  const DataSourceInstanceID id1 = producer->GetDataSourceInstanceId("ds_1");
  EXPECT_CALL(*producer, StopDataSource(id1));

  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();

  auto packets = consumer->ReadBuffers();
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("B|1023|payP6ad1")))));
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("B|1023|payP6ad1P")))));
}

// Comprehensive test for UNSPECIFIED semantic type handling.
// UNSPECIFIED (0) is treated as its own distinct category.
//
// We use two sessions (one per bytecode semantic type) with multiple rules
// and packets per session to minimize setup/teardown overhead.
TEST_F(TracingServiceImplTest, StringFilteringSemanticTypeUnspecified) {
  // Runs a session with given bytecode semantic type and multiple rules,
  // returning a map of string prefix -> output string.
  auto run_session = [this](uint32_t bytecode_semantic_type)
      -> std::map<std::string, std::string> {
    std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
    consumer->Connect(svc.get());

    std::unique_ptr<MockProducer> producer = CreateMockProducer();
    std::string producer_name =
        "mock_producer_" + std::to_string(bytecode_semantic_type);
    producer->Connect(svc.get(), producer_name);
    producer->RegisterDataSource("ds_1");

    TraceConfig trace_config;
    trace_config.add_buffers()->set_size_kb(32);
    auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
    ds_cfg->set_name("ds_1");
    ds_cfg->set_target_buffer(0);

    protozero::FilterBytecodeGenerator filt;
    filt.AddNestedField(1, 1);
    filt.EndMessage();
    filt.AddNestedField(protos::pbzero::TracePacket::kForTestingFieldNumber, 2);
    filt.EndMessage();
    filt.AddFilterStringField(protos::pbzero::TestEvent::kStrFieldNumber,
                              bytecode_semantic_type, /*allow_in_v1=*/false,
                              /*allow_in_v2=*/false);
    filt.EndMessage();
    trace_config.mutable_trace_filter()->set_bytecode_v2(
        filt.Serialize().bytecode);

    // Add multiple rules with different semantic type configurations.
    // Each rule matches a unique prefix so we can identify which rule fired.
    auto* chain =
        trace_config.mutable_trace_filter()->mutable_string_filter_chain();

    // Rule 1: empty semantic_type (defaults to UNSPECIFIED only)
    auto* rule1 = chain->add_rules();
    rule1->set_policy(
        protos::gen::TraceConfig::TraceFilter::SFP_MATCH_REDACT_GROUPS);
    rule1->set_regex_pattern(R"(empty:(.*))");

    // Rule 2: [UNSPECIFIED]
    auto* rule2 = chain->add_rules();
    rule2->set_policy(
        protos::gen::TraceConfig::TraceFilter::SFP_MATCH_REDACT_GROUPS);
    rule2->set_regex_pattern(R"(unspec:(.*))");
    rule2->add_semantic_type(protos::gen::SEMANTIC_TYPE_UNSPECIFIED);

    // Rule 3: [ATRACE]
    auto* rule3 = chain->add_rules();
    rule3->set_policy(
        protos::gen::TraceConfig::TraceFilter::SFP_MATCH_REDACT_GROUPS);
    rule3->set_regex_pattern(R"(atrace:(.*))");
    rule3->add_semantic_type(protos::gen::SEMANTIC_TYPE_ATRACE);

    // Rule 4: [UNSPECIFIED, ATRACE]
    auto* rule4 = chain->add_rules();
    rule4->set_policy(
        protos::gen::TraceConfig::TraceFilter::SFP_MATCH_REDACT_GROUPS);
    rule4->set_regex_pattern(R"(both:(.*))");
    rule4->add_semantic_type(protos::gen::SEMANTIC_TYPE_UNSPECIFIED);
    rule4->add_semantic_type(protos::gen::SEMANTIC_TYPE_ATRACE);

    consumer->EnableTracing(trace_config);
    producer->WaitForTracingSetup();
    producer->WaitForDataSourceSetup("ds_1");
    producer->WaitForDataSourceStart("ds_1");

    std::unique_ptr<TraceWriter> writer = producer->CreateTraceWriter("ds_1");

    // Write packets with strings matching each rule
    for (const char* s :
         {"empty:data", "unspec:data", "atrace:data", "both:data"}) {
      auto tp = writer->NewTracePacket();
      tp->set_for_testing()->set_str(s);
    }

    auto flush_request = consumer->Flush();
    producer->ExpectFlush(writer.get());
    EXPECT_TRUE(flush_request.WaitForReply());

    const DataSourceInstanceID id1 = producer->GetDataSourceInstanceId("ds_1");
    EXPECT_CALL(*producer, StopDataSource(id1));

    consumer->DisableTracing();
    consumer->WaitForTracingDisabled();

    // Collect results keyed by prefix
    std::map<std::string, std::string> results;
    for (const auto& packet : consumer->ReadBuffers()) {
      if (packet.has_for_testing() && !packet.for_testing().str().empty()) {
        const std::string& s = packet.for_testing().str();
        auto colon = s.find(':');
        if (colon != std::string::npos) {
          results[s.substr(0, colon)] = s;
        }
      }
    }
    return results;
  };

  // Session 1: bytecode=UNSPECIFIED(0)
  // Rules that include bit 0 should match, others should not.
  {
    auto r = run_session(0);
    EXPECT_EQ(r["empty"], "empty:P60R");    // empty -> UNSPECIFIED, MATCH
    EXPECT_EQ(r["unspec"], "unspec:P60R");  // [UNSPECIFIED], MATCH
    EXPECT_EQ(r["atrace"], "atrace:data");  // [ATRACE], NO MATCH
    EXPECT_EQ(r["both"], "both:P60R");      // [UNSPECIFIED,ATRACE], MATCH
  }

  // Session 2: bytecode=ATRACE(1)
  // Rules that include bit 1 should match, others should not.
  {
    auto r = run_session(1);
    EXPECT_EQ(r["empty"], "empty:data");    // empty -> UNSPECIFIED, NO MATCH
    EXPECT_EQ(r["unspec"], "unspec:data");  // [UNSPECIFIED], NO MATCH
    EXPECT_EQ(r["atrace"], "atrace:P60R");  // [ATRACE], MATCH
    EXPECT_EQ(r["both"], "both:P60R");      // [UNSPECIFIED,ATRACE], MATCH
  }
}

// Regression test: the service was ignoring the bytecode_overlay_v54 field
// from the trace config, so semantic types carried in the overlay were lost.
//
// Setup: generate v2 bytecode with an ATRACE semantic type on the str field.
// Because the target is v2, the semantic type goes into the v54 overlay
// (v2 bytecode only gets a plain FilterString for that field). A string
// filter rule scoped to SEMANTIC_TYPE_ATRACE is added.
//
// If the overlay is loaded correctly, the str field carries the ATRACE
// semantic type, the rule matches, and the string is redacted.
// If the overlay is NOT loaded, the field has no semantic type, the
// ATRACE rule is skipped, and the string passes through unchanged.
TEST_F(TracingServiceImplTest, StringFilteringWithV54Overlay) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(32);
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_1");
  ds_cfg->set_target_buffer(0);

  protozero::FilterBytecodeGenerator filt(
      protozero::FilterBytecodeGenerator::BytecodeVersion::kV2);
  filt.AddNestedField(1 /* root trace.packet*/, 1);
  filt.EndMessage();
  filt.AddNestedField(protos::pbzero::TracePacket::kForTestingFieldNumber, 2);
  filt.EndMessage();
  filt.AddFilterStringField(protos::pbzero::TestEvent::kStrFieldNumber,
                            /*semantic_type=*/1, /*allow_in_v1=*/false,
                            /*allow_in_v2=*/true);
  filt.EndMessage();
  auto serialized = filt.Serialize();
  ASSERT_FALSE(serialized.bytecode.empty());
  ASSERT_FALSE(serialized.v54_overlay.empty());

  trace_config.mutable_trace_filter()->set_bytecode_v2(serialized.bytecode);
  trace_config.mutable_trace_filter()->set_bytecode_overlay_v54(
      serialized.v54_overlay);

  auto* chain =
      trace_config.mutable_trace_filter()->mutable_string_filter_chain();
  auto* rule = chain->add_rules();
  rule->set_policy(
      protos::gen::TraceConfig::TraceFilter::SFP_ATRACE_MATCH_REDACT_GROUPS);
  rule->set_atrace_payload_starts_with("payload");
  rule->set_regex_pattern(R"(B\|\d+\|pay(lo)ad(\d*))");
  rule->add_semantic_type(protos::gen::SEMANTIC_TYPE_ATRACE);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  std::unique_ptr<TraceWriter> writer = producer->CreateTraceWriter("ds_1");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("B|1023|payload1");
  }

  auto flush_request = consumer->Flush();
  producer->ExpectFlush(writer.get());
  ASSERT_TRUE(flush_request.WaitForReply());

  const DataSourceInstanceID id1 = producer->GetDataSourceInstanceId("ds_1");
  EXPECT_CALL(*producer, StopDataSource(id1));

  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();

  auto packets = consumer->ReadBuffers();
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("B|1023|payP6adP")))));
}

// Test: with v2 bytecode and no v54 overlay, a field with no explicit
// semantic type (plain FilterString opcode) is still redacted by rules
// targeting SEMANTIC_TYPE_UNSPECIFIED. Also verifies that a rule scoped
// to ATRACE does NOT match such a field.
TEST_F(TracingServiceImplTest, StringFilteringV2BytecodeUnspecifiedRedaction) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(32);
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_1");
  ds_cfg->set_target_buffer(0);

  protozero::FilterBytecodeGenerator filt;
  filt.AddNestedField(1, 1);
  filt.EndMessage();
  filt.AddNestedField(protos::pbzero::TracePacket::kForTestingFieldNumber, 2);
  filt.EndMessage();
  filt.AddFilterStringField(protos::pbzero::TestEvent::kStrFieldNumber,
                            /*semantic_type=*/0, /*allow_in_v1=*/false,
                            /*allow_in_v2=*/false);
  filt.EndMessage();
  trace_config.mutable_trace_filter()->set_bytecode_v2(
      filt.Serialize().bytecode);

  auto* chain =
      trace_config.mutable_trace_filter()->mutable_string_filter_chain();

  // Rule 1: targets UNSPECIFIED — should match and redact.
  auto* rule1 = chain->add_rules();
  rule1->set_policy(
      protos::gen::TraceConfig::TraceFilter::SFP_MATCH_REDACT_GROUPS);
  rule1->set_regex_pattern(R"(unspec:(.*))");
  rule1->add_semantic_type(protos::gen::SEMANTIC_TYPE_UNSPECIFIED);

  // Rule 2: targets ATRACE — should NOT match an UNSPECIFIED field.
  auto* rule2 = chain->add_rules();
  rule2->set_policy(
      protos::gen::TraceConfig::TraceFilter::SFP_MATCH_REDACT_GROUPS);
  rule2->set_regex_pattern(R"(atrace:(.*))");
  rule2->add_semantic_type(protos::gen::SEMANTIC_TYPE_ATRACE);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  std::unique_ptr<TraceWriter> writer = producer->CreateTraceWriter("ds_1");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("unspec:secret");
  }
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("atrace:secret");
  }

  auto flush_request = consumer->Flush();
  producer->ExpectFlush(writer.get());
  ASSERT_TRUE(flush_request.WaitForReply());

  const DataSourceInstanceID id1 = producer->GetDataSourceInstanceId("ds_1");
  EXPECT_CALL(*producer, StopDataSource(id1));

  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();

  auto packets = consumer->ReadBuffers();
  // UNSPECIFIED rule redacts the "unspec:" packet.
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("unspec:P60RED")))));
  // ATRACE rule does NOT match — field is UNSPECIFIED, not ATRACE.
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("atrace:secret")))));
}

TEST_F(TracingServiceImplTest, StringFilteringAndCloneSession) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(32);  // Buf 0.
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_1");
  ds_cfg->set_target_buffer(0);

  protozero::FilterBytecodeGenerator filt;
  // Message 0: root Trace proto.
  filt.AddNestedField(1 /* root trace.packet*/, 1);
  filt.EndMessage();
  // Message 1: TracePacket proto. Allow only the `for_testing` sub-field.
  filt.AddNestedField(protos::pbzero::TracePacket::kForTestingFieldNumber, 2);
  filt.EndMessage();
  // Message 2: TestEvent proto. Allow only the `str` sub-field as a string.
  filt.AddFilterStringField(protos::pbzero::TestEvent::kStrFieldNumber,
                            /*semantic_type=*/0, /*allow_in_v1=*/false,
                            /*allow_in_v2=*/false);
  filt.EndMessage();
  trace_config.mutable_trace_filter()->set_bytecode_v2(
      filt.Serialize().bytecode);

  auto* chain =
      trace_config.mutable_trace_filter()->mutable_string_filter_chain();
  auto* rule = chain->add_rules();
  rule->set_policy(
      protos::gen::TraceConfig::TraceFilter::SFP_ATRACE_MATCH_REDACT_GROUPS);
  rule->set_atrace_payload_starts_with("payload");
  rule->set_regex_pattern(R"(B\|\d+\|pay(lo)ad(\d*))");

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();

  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  std::unique_ptr<TraceWriter> writer = producer->CreateTraceWriter("ds_1");

  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("B|1023|payload");
  }

  std::unique_ptr<MockConsumer> consumer2 = CreateMockConsumer();
  consumer2->Connect(svc.get());

  auto clone_done = task_runner.CreateCheckpoint("clone_done");
  EXPECT_CALL(*consumer2, OnSessionCloned(_))
      .WillOnce(
          [clone_done](const Consumer::OnSessionClonedArgs&) { clone_done(); });
  consumer2->CloneSession(1);
  // CloneSession() will implicitly issue a flush. Linearize with that.
  producer->ExpectFlush(std::vector<TraceWriter*>{writer.get()});
  task_runner.RunUntilCheckpoint("clone_done");

  const DataSourceInstanceID id1 = producer->GetDataSourceInstanceId("ds_1");
  EXPECT_CALL(*producer, StopDataSource(id1));

  consumer->DisableTracing();
  consumer->WaitForTracingDisabled();

  auto packets = consumer->ReadBuffers();
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("B|1023|payP6ad")))));
  EXPECT_THAT(packets,
              Not(Contains(Property(&protos::gen::TracePacket::for_testing,
                                    Property(&protos::gen::TestEvent::str,
                                             Eq("B|1023|payload"))))));

  auto cloned_packets = consumer2->ReadBuffers();
  EXPECT_THAT(cloned_packets,
              Contains(Property(&protos::gen::TracePacket::for_testing,
                                Property(&protos::gen::TestEvent::str,
                                         Eq("B|1023|payP6ad")))));
  EXPECT_THAT(cloned_packets,
              Not(Contains(Property(&protos::gen::TracePacket::for_testing,
                                    Property(&protos::gen::TestEvent::str,
                                             Eq("B|1023|payload"))))));
}

// This is a regression test for https://b.corp.google.com/issues/307601836. The
// test covers the case of a consumer disconnecting while the tracing session is
// executing the final flush.
TEST_F(TracingServiceImplTest, ConsumerDisconnectionRacesFlushAndDisable) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  producer->RegisterDataSource("ds");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* trigger_config = trace_config.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::STOP_TRACING);
  trigger_config->set_trigger_timeout_ms(100000);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_name("trigger_name");
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds");

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds");
  producer->WaitForDataSourceStart("ds");

  auto writer1 = producer->CreateTraceWriter("ds");

  auto producer_flush_cb = [&](FlushRequestID flush_req_id,
                               const DataSourceInstanceID* /*id*/, size_t,
                               FlushFlags) {
    // Notify the tracing service that the flush is complete.
    producer->endpoint()->NotifyFlushComplete(flush_req_id);
    // Also disconnect the consumer (this terminates the tracing session). The
    // consumer disconnection is postponed with a PostTask(). The goal is to run
    // the lambda inside TracingServiceImpl::FlushAndDisableTracing() with an
    // empty `tracing_sessions_` map.
    task_runner.PostTask([&]() { consumer.reset(); });
  };
  EXPECT_CALL(*producer, Flush(_, _, _, _)).WillOnce(producer_flush_cb);

  // Cause the tracing session to stop. Note that
  // TracingServiceImpl::FlushAndDisableTracing() is also called when
  // duration_ms expires, but in a test it's faster to use a trigger.
  producer->endpoint()->ActivateTriggers({"trigger_name"});
  producer->WaitForDataSourceStop("ds");

  task_runner.RunUntilIdle();
}

TEST_F(TracingServiceImplTest, RelayEndpointClockSync) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  auto relay_client = svc->ConnectRelayClient(
      std::make_pair<uint32_t, uint64_t>(/*base::MachineID=*/0x103, 1));

  uint32_t clock_id =
      static_cast<uint32_t>(protos::gen::BuiltinClock::BUILTIN_CLOCK_BOOTTIME);

  relay_client->SyncClocks(RelayEndpoint::SyncMode::PING,
                           /*client_clocks=*/{{clock_id, 100}},
                           /*host_clocks=*/{{clock_id, 1000}});
  relay_client->SyncClocks(RelayEndpoint::SyncMode::UPDATE,
                           /*client_clocks=*/{{clock_id, 300}},
                           /*host_clocks=*/{{clock_id, 1200}});

  producer->RegisterDataSource("ds");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds");

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds");
  producer->WaitForDataSourceStart("ds");

  auto writer1 = producer->CreateTraceWriter("ds");

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("ds");
  consumer->WaitForTracingDisabled();

  task_runner.RunUntilIdle();

  auto trace_packets = consumer->ReadBuffers();
  bool clock_sync_packet_seen = false;
  for (auto& packet : trace_packets) {
    if (!packet.has_remote_clock_sync())
      continue;
    clock_sync_packet_seen = true;

    auto& remote_clock_sync = packet.remote_clock_sync();
    ASSERT_EQ(remote_clock_sync.synced_clocks_size(), 2);

    auto& snapshots = remote_clock_sync.synced_clocks();
    ASSERT_TRUE(snapshots[0].has_client_clocks());
    auto* snapshot = &snapshots[0].client_clocks();
    ASSERT_EQ(snapshot->clocks_size(), 1);
    ASSERT_EQ(snapshot->clocks()[0].clock_id(), clock_id);
    ASSERT_EQ(snapshot->clocks()[0].timestamp(), 100u);

    snapshot = &snapshots[0].host_clocks();
    ASSERT_EQ(snapshot->clocks_size(), 1);
    ASSERT_EQ(snapshot->clocks()[0].clock_id(), clock_id);
    ASSERT_EQ(snapshot->clocks()[0].timestamp(), 1000u);

    snapshot = &snapshots[1].client_clocks();
    ASSERT_EQ(snapshot->clocks_size(), 1);
    ASSERT_EQ(snapshot->clocks()[0].clock_id(), clock_id);
    ASSERT_EQ(snapshot->clocks()[0].timestamp(), 300u);

    snapshot = &snapshots[1].host_clocks();
    ASSERT_EQ(snapshot->clocks_size(), 1);
    ASSERT_EQ(snapshot->clocks()[0].clock_id(), clock_id);
    ASSERT_EQ(snapshot->clocks()[0].timestamp(), 1200u);
  }
  ASSERT_TRUE(clock_sync_packet_seen);
}

TEST_F(TracingServiceImplTest, RelayEndpointDisconnect) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  auto relay_client = svc->ConnectRelayClient(
      std::make_pair<uint32_t, uint64_t>(/*base::MachineID=*/0x103, 1));
  uint32_t clock_id =
      static_cast<uint32_t>(protos::gen::BuiltinClock::BUILTIN_CLOCK_BOOTTIME);

  relay_client->SyncClocks(RelayEndpoint::SyncMode::PING,
                           /*client_clocks=*/{{clock_id, 100}},
                           /*host_clocks=*/{{clock_id, 1000}});
  relay_client->SyncClocks(RelayEndpoint::SyncMode::UPDATE,
                           /*client_clocks=*/{{clock_id, 300}},
                           /*host_clocks=*/{{clock_id, 1200}});

  relay_client->Disconnect();

  producer->RegisterDataSource("ds");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds");

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds");
  producer->WaitForDataSourceStart("ds");

  auto writer1 = producer->CreateTraceWriter("ds");

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("ds");
  consumer->WaitForTracingDisabled();

  task_runner.RunUntilIdle();

  auto trace_packets = consumer->ReadBuffers();
  bool clock_sync_packet_seen = false;
  for (auto& packet : trace_packets) {
    if (!packet.has_remote_clock_sync())
      continue;
    clock_sync_packet_seen = true;
  }
  ASSERT_FALSE(clock_sync_packet_seen);
}

TEST_F(TracingServiceImplTest, SessionSemaphoreMutexSingleSession) {
  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(32);  // Buf 0.
  trace_config.add_session_semaphores()->set_name("mutex");

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  consumer->EnableTracing(trace_config);
  consumer->DisableTracing();
  consumer->WaitForTracingDisabledWithError(IsEmpty());
}

TEST_F(TracingServiceImplTest, SessionSemaphoreMutexMultipleSession) {
  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(32);
  trace_config.add_session_semaphores()->set_name("mutex");

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  consumer->EnableTracing(trace_config);

  std::unique_ptr<MockConsumer> consumer2 = CreateMockConsumer();
  consumer2->Connect(svc.get());
  consumer2->EnableTracing(trace_config);
  consumer2->WaitForTracingDisabledWithError(LowerCase(HasSubstr("semaphore")));

  consumer->DisableTracing();
  consumer->WaitForTracingDisabledWithError(IsEmpty());
}

TEST_F(TracingServiceImplTest, SessionSemaphoreHigherCurrentFails) {
  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(32);

  auto* session_semaphore = trace_config.add_session_semaphores();
  session_semaphore->set_name("diff_value_semaphore");
  session_semaphore->set_max_other_session_count(0);

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  consumer->EnableTracing(trace_config);

  // The second consumer sets a higher count.
  session_semaphore->set_max_other_session_count(1);

  std::unique_ptr<MockConsumer> consumer2 = CreateMockConsumer();
  consumer2->Connect(svc.get());
  consumer2->EnableTracing(trace_config);
  consumer2->WaitForTracingDisabledWithError(LowerCase(HasSubstr("semaphore")));

  consumer->DisableTracing();
  consumer->WaitForTracingDisabledWithError(IsEmpty());
}

TEST_F(TracingServiceImplTest, SessionSemaphoreHigherPreviousFails) {
  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(32);

  auto* session_semaphore = trace_config.add_session_semaphores();
  session_semaphore->set_name("diff_value_semaphore");
  session_semaphore->set_max_other_session_count(1);

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  consumer->EnableTracing(trace_config);

  // The second consumer sets a lower count.
  session_semaphore->set_max_other_session_count(0);

  std::unique_ptr<MockConsumer> consumer2 = CreateMockConsumer();
  consumer2->Connect(svc.get());
  consumer2->EnableTracing(trace_config);
  consumer2->WaitForTracingDisabledWithError(LowerCase(HasSubstr("semaphore")));

  consumer->DisableTracing();
  consumer->WaitForTracingDisabledWithError(IsEmpty());
}

TEST_F(TracingServiceImplTest, SessionSemaphoreAllowedUpToLimit) {
  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(32);

  auto* session_semaphore = trace_config.add_session_semaphores();
  session_semaphore->set_name("multi_semaphore");
  session_semaphore->set_max_other_session_count(3);

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());
  consumer->EnableTracing(trace_config);

  std::unique_ptr<MockConsumer> consumer2 = CreateMockConsumer();
  consumer2->Connect(svc.get());
  consumer2->EnableTracing(trace_config);

  std::unique_ptr<MockConsumer> consumer3 = CreateMockConsumer();
  consumer3->Connect(svc.get());
  consumer3->EnableTracing(trace_config);

  std::unique_ptr<MockConsumer> consumer4 = CreateMockConsumer();
  consumer4->Connect(svc.get());
  consumer4->EnableTracing(trace_config);

  std::unique_ptr<MockConsumer> consumer5 = CreateMockConsumer();
  consumer5->Connect(svc.get());
  consumer5->EnableTracing(trace_config);
  consumer5->WaitForTracingDisabledWithError(LowerCase(HasSubstr("semaphore")));

  consumer4->DisableTracing();
  consumer4->WaitForTracingDisabledWithError(IsEmpty());

  consumer3->DisableTracing();
  consumer3->WaitForTracingDisabledWithError(IsEmpty());

  consumer2->DisableTracing();
  consumer2->WaitForTracingDisabledWithError(IsEmpty());

  consumer->DisableTracing();
  consumer->WaitForTracingDisabledWithError(IsEmpty());
}

TEST_F(TracingServiceImplTest, DetachAttach) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::string on_detach_name = "on_detach";
  auto on_detach = task_runner.CreateCheckpoint(on_detach_name);
  EXPECT_CALL(*consumer, OnDetach(Eq(true))).WillOnce(on_detach);

  consumer->Detach("mykey");

  task_runner.RunUntilCheckpoint(on_detach_name);

  consumer.reset();

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload-1");
  }
  {
    auto tp = writer->NewTracePacket();
    tp->set_for_testing()->set_str("payload-2");
  }

  writer->Flush();
  writer.reset();

  consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  TraceConfig attached_config;
  std::string on_attach_name = "on_attach";
  auto on_attach = task_runner.CreateCheckpoint(on_attach_name);
  EXPECT_CALL(*consumer, OnAttach(Eq(true), _))
      .WillOnce([&](bool, const TraceConfig& cfg) {
        attached_config = cfg;
        on_attach();
      });

  consumer->Attach("mykey");

  task_runner.RunUntilCheckpoint(on_attach_name);

  EXPECT_EQ(attached_config, trace_config);

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  std::vector<protos::gen::TracePacket> packets = consumer->ReadBuffers();
  EXPECT_THAT(packets, Not(IsEmpty()));
  EXPECT_THAT(
      packets,
      Each(Property(&protos::gen::TracePacket::has_compressed_packets, false)));
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("payload-1")))));
  EXPECT_THAT(packets, Contains(Property(&protos::gen::TracePacket::for_testing,
                                         Property(&protos::gen::TestEvent::str,
                                                  Eq("payload-2")))));
}

TEST_F(TracingServiceImplTest, DetachDurationTimeoutFreeBuffers) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  trace_config.set_duration_ms(1);
  trace_config.set_write_into_file(true);
  trace_config.set_file_write_period_ms(100000);
  auto pipe_pair = base::Pipe::Create();
  consumer->EnableTracing(trace_config, std::move(pipe_pair.wr));

  std::string on_detach_name = "on_detach";
  auto on_detach = task_runner.CreateCheckpoint(on_detach_name);
  EXPECT_CALL(*consumer, OnDetach(Eq(true))).WillOnce(on_detach);

  consumer->Detach("mykey");

  task_runner.RunUntilCheckpoint(on_detach_name);

  std::string file_closed_name = "file_closed";
  auto file_closed = task_runner.CreateCheckpoint(file_closed_name);
  task_runner.AddFileDescriptorWatch(*pipe_pair.rd, [&] {
    char buf[1024];
    if (base::Read(*pipe_pair.rd, buf, sizeof(buf)) <= 0) {
      file_closed();
    }
  });
  task_runner.RunUntilCheckpoint(file_closed_name);

  // Disabled and detached tracing sessions are automatically deleted:
  // reattaching fails.
  std::string on_attach_name = "on_attach";
  auto on_attach = task_runner.CreateCheckpoint(on_attach_name);
  EXPECT_CALL(*consumer, OnAttach(Eq(false), _)).WillOnce(on_attach);
  consumer->Attach("mykey");
  task_runner.RunUntilCheckpoint(on_attach_name);
}

TEST_F(TracingServiceImplTest, SlowStartingDataSources) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source1", /*ack_stop=*/false,
                               /*ack_start=*/true);
  producer->RegisterDataSource("data_source2", /*ack_stop=*/false,
                               /*ack_start=*/true);
  producer->RegisterDataSource("data_source3", /*ack_stop=*/false,
                               /*ack_start=*/true);

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);
  trace_config.add_data_sources()->mutable_config()->set_name("data_source1");
  trace_config.add_data_sources()->mutable_config()->set_name("data_source2");
  trace_config.add_data_sources()->mutable_config()->set_name("data_source3");
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source1");
  producer->WaitForDataSourceSetup("data_source2");
  producer->WaitForDataSourceSetup("data_source3");

  producer->WaitForDataSourceStart("data_source1");
  producer->WaitForDataSourceStart("data_source2");
  producer->WaitForDataSourceStart("data_source3");

  DataSourceInstanceID id1 = producer->GetDataSourceInstanceId("data_source1");
  DataSourceInstanceID id3 = producer->GetDataSourceInstanceId("data_source3");

  producer->endpoint()->NotifyDataSourceStarted(id1);
  producer->endpoint()->NotifyDataSourceStarted(id3);

  // This matches kAllDataSourceStartedTimeout.
  AdvanceTimeAndRunUntilIdle(20000);

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source1");
  producer->WaitForDataSourceStop("data_source2");
  producer->WaitForDataSourceStop("data_source3");
  consumer->WaitForTracingDisabled();

  std::vector<protos::gen::TracePacket> packets = consumer->ReadBuffers();
  EXPECT_THAT(
      packets,
      Contains(Property(
          &protos::gen::TracePacket::service_event,
          Property(
              &protos::gen::TracingServiceEvent::slow_starting_data_sources,
              Property(
                  &protos::gen::TracingServiceEvent::DataSources::data_source,
                  ElementsAre(
                      Property(&protos::gen::TracingServiceEvent::DataSources::
                                   DataSource::data_source_name,
                               "data_source2")))))));
}

TEST_F(TracingServiceImplTest, FlushTimeoutEventsEmitted) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer1");
  producer->RegisterDataSource("ds_1");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(1024);  // Buf 0.
  auto* ds_cfg = trace_config.add_data_sources()->mutable_config();
  ds_cfg->set_name("ds_1");
  ds_cfg->set_target_buffer(0);

  consumer->EnableTracing(trace_config);
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  std::unique_ptr<TraceWriter> writer1 = producer->CreateTraceWriter("ds_1");

  // Do not reply to Flush.
  std::string producer_flush1_checkpoint_name = "producer_flush1_requested";
  auto flush1_requested =
      task_runner.CreateCheckpoint(producer_flush1_checkpoint_name);
  EXPECT_CALL(*producer, Flush).WillOnce(flush1_requested);
  consumer->Flush(5000, FlushFlags(FlushFlags::Initiator::kTraced,
                                   FlushFlags::Reason::kTraceStop));

  task_runner.RunUntilCheckpoint(producer_flush1_checkpoint_name);

  AdvanceTimeAndRunUntilIdle(5000);

  // ReadBuffers returns a last_flush_slow_data_source event.
  std::vector<protos::gen::TracePacket> packets = consumer->ReadBuffers();
  EXPECT_THAT(
      packets,
      Contains(Property(
          &protos::gen::TracePacket::service_event,
          Property(
              &protos::gen::TracingServiceEvent::last_flush_slow_data_sources,
              Property(
                  &protos::gen::TracingServiceEvent::DataSources::data_source,
                  ElementsAre(
                      Property(&protos::gen::TracingServiceEvent::DataSources::
                                   DataSource::data_source_name,
                               "ds_1")))))));

  // Reply to Flush.
  std::string producer_flush2_checkpoint_name = "producer_flush2_requested";
  auto flush2_requested =
      task_runner.CreateCheckpoint(producer_flush2_checkpoint_name);
  FlushRequestID flush2_req_id;
  EXPECT_CALL(*producer, Flush(_, _, _, _))
      .WillOnce([&](FlushRequestID req_id, const DataSourceInstanceID*, size_t,
                    FlushFlags) {
        flush2_req_id = req_id;
        flush2_requested();
      });
  consumer->Flush(5000, FlushFlags(FlushFlags::Initiator::kTraced,
                                   FlushFlags::Reason::kTraceStop));

  task_runner.RunUntilCheckpoint(producer_flush2_checkpoint_name);

  producer->endpoint()->NotifyFlushComplete(flush2_req_id);

  AdvanceTimeAndRunUntilIdle(5000);

  // ReadBuffers returns a last_flush_slow_data_source event.
  packets = consumer->ReadBuffers();
  EXPECT_THAT(
      packets,
      Not(Contains(Property(&protos::gen::TracePacket::service_event,
                            Property(&protos::gen::TracingServiceEvent::
                                         has_last_flush_slow_data_sources,
                                     Eq(true))))));

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("ds_1");
  consumer->WaitForTracingDisabled();
}

#if PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
TEST_F(TracingServiceImplTest, ExclusiveSessionInvalidUser) {
  TraceConfig exclusive_cfg;
  exclusive_cfg.add_buffers()->set_size_kb(128);
  exclusive_cfg.set_exclusive_prio(1);

  // A non-privileged user cannot start an exclusive session.
  std::unique_ptr<MockConsumer> unprivileged_consumer = CreateMockConsumer();
  unprivileged_consumer->Connect(svc.get(), 1234 /* uid */);
  unprivileged_consumer->EnableTracing(exclusive_cfg);
  unprivileged_consumer->WaitForTracingDisabledWithError(StrEq(
      "On android, exclusive mode can only be requested by root or shell."));

  // A privileged user (root) can start an exclusive session.
  std::unique_ptr<MockConsumer> root_consumer = CreateMockConsumer();
  root_consumer->Connect(svc.get(), AID_ROOT);
  root_consumer->EnableTracing(exclusive_cfg);
  root_consumer->FreeBuffers();
  root_consumer->WaitForTracingDisabled();

  // A privileged user (shell) can start an exclusive session.
  std::unique_ptr<MockConsumer> shell_consumer = CreateMockConsumer();
  shell_consumer->Connect(svc.get(), AID_SHELL);
  shell_consumer->EnableTracing(exclusive_cfg);
  shell_consumer->FreeBuffers();
  shell_consumer->WaitForTracingDisabled();
}
#endif  // OS_ANDROID

TEST_F(TracingServiceImplTest, ExclusiveSessionBlocksNewSessions) {
  TraceConfig exclusive_cfg;
  exclusive_cfg.add_buffers()->set_size_kb(128);
  exclusive_cfg.set_exclusive_prio(1);

  // Start an exclusive session.
  std::unique_ptr<MockConsumer> exclusive_consumer = CreateMockConsumer();
  exclusive_consumer->Connect(svc.get());
  exclusive_consumer->EnableTracing(exclusive_cfg);

  // Now that an exclusive session is running, a new non-exclusive one should
  // be rejected.
  TraceConfig non_exclusive_cfg;
  non_exclusive_cfg.add_buffers()->set_size_kb(128);
  std::unique_ptr<MockConsumer> non_exclusive_consumer = CreateMockConsumer();
  non_exclusive_consumer->Connect(svc.get());
  non_exclusive_consumer->EnableTracing(non_exclusive_cfg);
  non_exclusive_consumer->WaitForTracingDisabledWithError(
      StrEq("An exclusive session with priority 1 >= requested priority "
            "0 is already active."));

  // A new exclusive session with lower-or-equal priority should be rejected.
  std::unique_ptr<MockConsumer> new_exclusive_consumer = CreateMockConsumer();
  new_exclusive_consumer->Connect(svc.get());
  new_exclusive_consumer->EnableTracing(exclusive_cfg);
  new_exclusive_consumer->WaitForTracingDisabledWithError(
      StrEq("An exclusive session with priority 1 >= requested priority "
            "1 is already active."));

  exclusive_consumer->FreeBuffers();
  exclusive_consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, ExclusiveSessionAbortRunningSessions) {
  // Start a normal session.
  TraceConfig non_exclusive_cfg;
  non_exclusive_cfg.add_buffers()->set_size_kb(128);
  std::unique_ptr<MockConsumer> non_exclusive_consumer = CreateMockConsumer();
  non_exclusive_consumer->Connect(svc.get());
  non_exclusive_consumer->EnableTracing(non_exclusive_cfg);

  // Start a CLONE_SNAPSHOT session.
  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("ds_1");
  TraceConfig clone_cfg;
  clone_cfg.add_buffers()->set_size_kb(128);
  clone_cfg.add_data_sources()->mutable_config()->set_name("ds_1");
  auto* trigger_config = clone_cfg.mutable_trigger_config();
  trigger_config->set_trigger_mode(TraceConfig::TriggerConfig::CLONE_SNAPSHOT);
  trigger_config->set_trigger_timeout_ms(8.64e+7);
  auto* trigger = trigger_config->add_triggers();
  trigger->set_stop_delay_ms(1);
  std::unique_ptr<MockConsumer> clone_consumer = CreateMockConsumer();
  clone_consumer->Connect(svc.get());
  clone_consumer->EnableTracing(clone_cfg);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceStart("ds_1");

  // Start an exclusive session which should abort all other non-exclusive
  // sessions.
  TraceConfig exclusive_cfg;
  exclusive_cfg.add_buffers()->set_size_kb(128);
  exclusive_cfg.set_exclusive_prio(1);
  std::unique_ptr<MockConsumer> exclusive_consumer = CreateMockConsumer();
  exclusive_consumer->Connect(svc.get());

  const std::string abort_reason =
      "Aborted due to user requested higher-priority (1) exclusive session.";
  EXPECT_CALL(*non_exclusive_consumer,
              OnTracingDisabled(HasSubstr(abort_reason)));
  EXPECT_CALL(*clone_consumer, OnTracingDisabled(HasSubstr(abort_reason)));
  exclusive_consumer->EnableTracing(exclusive_cfg);
  producer->WaitForDataSourceStop("ds_1");
  // The aborted clone session should not have any data.
  EXPECT_THAT(clone_consumer->ReadBuffers(), IsEmpty());

  exclusive_consumer->FreeBuffers();
  exclusive_consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, ExclusiveSessionHigherPriorityAbortsLower) {
  // Start a low-priority exclusive session.
  TraceConfig exclusive_cfg_1;
  exclusive_cfg_1.add_buffers()->set_size_kb(128);
  exclusive_cfg_1.set_exclusive_prio(1);
  std::unique_ptr<MockConsumer> exclusive_consumer = CreateMockConsumer();
  exclusive_consumer->Connect(svc.get());
  exclusive_consumer->EnableTracing(exclusive_cfg_1);

  // A new exclusive session with higher priority should be accepted, and should
  // abort the existing one.
  TraceConfig exclusive_cfg_2;
  exclusive_cfg_2.add_buffers()->set_size_kb(128);
  exclusive_cfg_2.set_exclusive_prio(2);
  std::unique_ptr<MockConsumer> new_exclusive_consumer = CreateMockConsumer();
  new_exclusive_consumer->Connect(svc.get());

  EXPECT_CALL(
      *exclusive_consumer,
      OnTracingDisabled(HasSubstr("Aborted due to user requested "
                                  "higher-priority (2) exclusive session.")));
  new_exclusive_consumer->EnableTracing(exclusive_cfg_2);

  // Finally, disable the last exclusive session.
  new_exclusive_consumer->FreeBuffers();
  new_exclusive_consumer->WaitForTracingDisabled();
}

// Tests for named buffer addressing (target_buffer_name).
TEST_F(TracingServiceImplTest, NamedBufferTargeting) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  auto* buf0 = trace_config.add_buffers();
  buf0->set_size_kb(4);  // 4KB - too small to hold our data
  buf0->set_name("small_buffer");
  auto* buf1 = trace_config.add_buffers();
  buf1->set_size_kb(128);  // 128KB - large enough
  buf1->set_name("large_buffer");

  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer_name("large_buffer");

  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  // Verify the data source was assigned to the correct global buffer ID.
  // Global buffer IDs are allocated sequentially: small_buffer=1,
  // large_buffer=2.
  auto* ds_instance = producer->GetDataSourceInstance("data_source");
  ASSERT_NE(ds_instance, nullptr);
  EXPECT_EQ(ds_instance->target_buffer, 2u);  // large_buffer's global ID

  // Write ~10KB of data (10 packets x 1KB each), which exceeds the 4KB
  // small_buffer. If we were incorrectly writing to small_buffer, we'd lose
  // data.
  auto writer = producer->CreateTraceWriter("data_source");
  std::vector<std::string> expected_payloads;
  for (int i = 0; i < 10; i++) {
    std::string payload = "payload_" + std::to_string(i) + "_" +
                          std::string(1000, 'x');  // ~1KB per packet
    expected_payloads.push_back(payload);
    auto packet = writer->NewTracePacket();
    packet->set_for_testing()->set_str(payload);
  }
  writer->Flush();
  writer.reset();

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();

  auto packets = consumer->ReadBuffers();
  EXPECT_THAT(GetForTestingStrings(packets),
              ::testing::UnorderedElementsAreArray(expected_payloads));
}

// Test that both target_buffer and target_buffer_name can be specified
// if they resolve to the same buffer.
TEST_F(TracingServiceImplTest, NamedBufferWithMatchingIndex) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  auto* buf0 = trace_config.add_buffers();
  buf0->set_size_kb(128);
  buf0->set_name("buffer_zero");
  auto* buf1 = trace_config.add_buffers();
  buf1->set_size_kb(256);
  buf1->set_name("buffer_one");

  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(1);
  ds_config->set_target_buffer_name("buffer_one");

  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  // Verify the data source was assigned to the correct global buffer ID.
  // Global buffer IDs are allocated sequentially: buffer_zero=1, buffer_one=2.
  auto* ds_instance = producer->GetDataSourceInstance("data_source");
  ASSERT_NE(ds_instance, nullptr);
  EXPECT_EQ(ds_instance->target_buffer, 2u);  // buffer_one's global ID

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
}

// Test that the service rejects configs with target_buffer_name that
// doesn't match any buffer.
TEST_F(TracingServiceImplTest, NamedBufferNotFound) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(128);

  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer_name("nonexistent_buffer");

  consumer->EnableTracing(trace_config);

  auto checkpoint = task_runner.CreateCheckpoint("tracing_disabled");
  EXPECT_CALL(*consumer,
              OnTracingDisabled(HasSubstr("does not match any buffer")))
      .WillOnce(checkpoint);
  task_runner.RunUntilCheckpoint("tracing_disabled");
}

// Test that the service rejects configs where target_buffer and
// target_buffer_name resolve to different buffers.
// Note: target_buffer=0 is treated as "unset" for backwards compatibility,
// so we use non-zero indices to test the mismatch detection.
TEST_F(TracingServiceImplTest, NamedBufferIndexMismatch) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  TraceConfig trace_config;
  auto* buf0 = trace_config.add_buffers();
  buf0->set_size_kb(128);
  buf0->set_name("buffer_zero");
  auto* buf1 = trace_config.add_buffers();
  buf1->set_size_kb(128);
  buf1->set_name("buffer_one");
  auto* buf2 = trace_config.add_buffers();
  buf2->set_size_kb(128);
  buf2->set_name("buffer_two");

  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(1);                  // Points to buffer_one
  ds_config->set_target_buffer_name("buffer_two");  // Points to index 2

  consumer->EnableTracing(trace_config);

  auto checkpoint = task_runner.CreateCheckpoint("tracing_disabled");
  EXPECT_CALL(*consumer, OnTracingDisabled(HasSubstr("don't match")))
      .WillOnce(checkpoint);
  task_runner.RunUntilCheckpoint("tracing_disabled");
}

// Test that the service rejects configs with duplicate buffer names.
TEST_F(TracingServiceImplTest, DuplicateBufferNames) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  TraceConfig trace_config;
  auto* buf0 = trace_config.add_buffers();
  buf0->set_size_kb(128);
  buf0->set_name("same_name");
  auto* buf1 = trace_config.add_buffers();
  buf1->set_size_kb(256);
  buf1->set_name("same_name");  // Duplicate!

  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);

  consumer->EnableTracing(trace_config);

  auto checkpoint = task_runner.CreateCheckpoint("tracing_disabled");
  EXPECT_CALL(*consumer, OnTracingDisabled(HasSubstr("Duplicate buffer name")))
      .WillOnce(checkpoint);
  task_runner.RunUntilCheckpoint("tracing_disabled");
}

// Test that the service rejects max_retention_ms with fill_policy DISCARD.
TEST_F(TracingServiceImplTest, MaxRetentionRequiresRingBuffer) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  TraceConfig trace_config;
  auto* buffer = trace_config.add_buffers();
  buffer->set_size_kb(128);
  buffer->set_fill_policy(TraceConfig::BufferConfig::DISCARD);
  buffer->mutable_buffer_type()->mutable_v3()->set_max_retention_ms(30000);
  trace_config.add_data_sources()->mutable_config()->set_name("data_source");

  consumer->EnableTracing(trace_config);

  auto checkpoint = task_runner.CreateCheckpoint("tracing_disabled");
  EXPECT_CALL(*consumer, OnTracingDisabled(HasSubstr("max_retention_ms")))
      .WillOnce(checkpoint);
  task_runner.RunUntilCheckpoint("tracing_disabled");
}

// Test that the service rejects a ProtoVM on a buffer with max_retention_ms.
TEST_F(TracingServiceImplTest, MaxRetentionRejectsProtoVm) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  TraceConfig trace_config;
  auto* buffer = trace_config.add_buffers();
  buffer->set_size_kb(128);
  buffer->mutable_buffer_type()->mutable_v3()->set_max_retention_ms(30000);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->mutable_protovm_config()->set_memory_limit_kb(1024);

  consumer->EnableTracing(trace_config);

  auto checkpoint = task_runner.CreateCheckpoint("tracing_disabled");
  EXPECT_CALL(*consumer, OnTracingDisabled(HasSubstr("max_retention_ms")))
      .WillOnce(checkpoint);
  task_runner.RunUntilCheckpoint("tracing_disabled");
}

// Test that named and unnamed buffers can coexist in the same config.
TEST_F(TracingServiceImplTest, NamedBufferMixedWithUnnamed) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("ds_1");
  producer->RegisterDataSource("ds_2");

  TraceConfig trace_config;
  auto* buf0 = trace_config.add_buffers();
  buf0->set_size_kb(128);

  auto* buf1 = trace_config.add_buffers();
  buf1->set_size_kb(128);
  buf1->set_name("named_buffer");

  auto* buf2 = trace_config.add_buffers();
  buf2->set_size_kb(128);

  // ds_1 uses index-based addressing
  auto* ds1_config = trace_config.add_data_sources()->mutable_config();
  ds1_config->set_name("ds_1");
  ds1_config->set_target_buffer(2);

  // ds_2 uses name-based addressing
  auto* ds2_config = trace_config.add_data_sources()->mutable_config();
  ds2_config->set_name("ds_2");
  ds2_config->set_target_buffer_name("named_buffer");

  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("ds_1");
  producer->WaitForDataSourceSetup("ds_2");
  producer->WaitForDataSourceStart("ds_1");
  producer->WaitForDataSourceStart("ds_2");

  auto* ds_1 = producer->GetDataSourceInstance("ds_1");
  EXPECT_EQ(ds_1->target_buffer, 3u);  // Global ID of the third buffer

  auto* ds_2 = producer->GetDataSourceInstance("ds_2");
  EXPECT_EQ(ds_2->target_buffer, 2u);  // Global ID of the 2nd buffer.

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("ds_1");
  producer->WaitForDataSourceStop("ds_2");
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, TraceProvenance) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  // Set up tracing session
  TraceConfig trace_config;
  auto* buffer = trace_config.add_buffers();
  buffer->set_size_kb(128);
  buffer->set_experimental_mode(TraceConfig::BufferConfig::TRACE_BUFFER_V2);
  trace_config.add_data_sources()->mutable_config()->set_name("data_source");
  consumer->EnableTracing(trace_config);

  // Set up producer
  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "producer_1");
  producer->RegisterDataSource("data_source");
  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  // Set up writers
  std::unique_ptr<TraceWriter> writer_1 =
      producer->CreateTraceWriter("data_source");
  std::unique_ptr<TraceWriter> writer_2 =
      producer->CreateTraceWriter("data_source");
  task_runner.RunUntilIdle();  // Wait for the writers to be registered.

  // Write some data
  writer_1->NewTracePacket()->set_for_testing()->set_str("test_string_1");
  writer_1->Flush();
  writer_2->NewTracePacket()->set_for_testing()->set_str("test_string_2");
  writer_2->Flush();

  // Check trace provenance packet
  std::vector<protos::gen::TracePacket> packets = consumer->ReadBuffers();
  auto packet = std::find_if(packets.cbegin(), packets.cend(),
                             [](const protos::gen::TracePacket& p) {
                               return p.has_trace_provenance();
                             });
  EXPECT_NE(packet, packets.cend());
  EXPECT_THAT(
      packet->trace_provenance(),
      Property(
          &protos::gen::TraceProvenance::buffers,
          ElementsAre(Property(
              &protos::gen::TraceProvenance::Buffer::sequences,
              ElementsAre(
                  AllOf(
                      Property(&protos::gen::TraceProvenance::Sequence::id,
                               Not(Eq(0u))),
                      Property(
                          &protos::gen::TraceProvenance::Sequence::producer_id,
                          Not(Eq(0)))),
                  AllOf(
                      Property(&protos::gen::TraceProvenance::Sequence::id,
                               Not(Eq(0u))),
                      Property(
                          &protos::gen::TraceProvenance::Sequence::producer_id,
                          Not(Eq(0)))))))));
}

void WriteProtoVmPatches(TraceWriter& writer,
                         const std::vector<std::string>& field_values) {
  for (const auto& value : field_values) {
    std::string s = value + std::string(1000, '#');
    writer.NewTracePacket()
        ->set_for_testing()
        ->set_protovm_patch()
        ->set_string_to_merge(std::move(s));
    writer.Flush();
  }
}

void ExpectProtoVmPackets(
    const std::vector<protos::gen::TracePacket>& actual_packets,
    const std::vector<std::string>& expected_incremental_states,
    const std::vector<std::string>& expected_unapplied_patches) {
  auto vms_packet = std::find_if(
      actual_packets.cbegin(), actual_packets.cend(),
      [](const protos::gen::TracePacket& p) { return p.has_protovms(); });
  ASSERT_NE(vms_packet, actual_packets.cend());
  // ProtoVMs packet: check available fields
  EXPECT_THAT(
      *vms_packet,
      Property(
          &protos::gen::TracePacket::protovms,
          Property(
              &protos::gen::TracePacket::ProtoVms::instance,

              Each(AllOf(
                  Property(&protos::gen::TracePacket::ProtoVms::Instance::
                               has_program,
                           true),
                  Property(
                      &protos::gen::TracePacket::ProtoVms::Instance::has_state,
                      true),
                  Property(&protos::gen::TracePacket::ProtoVms::Instance::
                               memory_limit_kb,
                           Eq(kProtoVmMemoryLimitKb)),
                  Property(&protos::gen::TracePacket::ProtoVms::Instance::
                               producer_id,
                           Not(IsEmpty())))))));
  // ProtoVMs packet: check data of serialized incremental states
  std::vector<protos::gen::TracePacket> actual_incremental_states;
  for (const auto& instance : vms_packet->protovms().instance()) {
    actual_incremental_states.push_back(instance.state());
  }
  std::vector<::testing::Matcher<protos::gen::TracePacket>>
      incremental_state_matchers;
  for (const auto& expected : expected_incremental_states) {
    incremental_state_matchers.push_back(Property(
        &protos::gen::TracePacket::for_testing,
        Property(
            &protos::gen::TestEvent::protovm_incremental_state,
            Property(
                &protos::gen::TestEvent::ProtoVmIncrementalState::string_merged,
                HasSubstr(expected)))));
  }
  EXPECT_THAT(actual_incremental_states,
              UnorderedElementsAreArray(incremental_state_matchers));
  // Other packets: check data of unapplied patches
  std::vector<::testing::Matcher<protos::gen::TracePacket>> patch_matchers;
  for (const auto& p : expected_unapplied_patches) {
    patch_matchers.push_back(Property(
        &protos::gen::TracePacket::for_testing,
        Property(
            &protos::gen::TestEvent::protovm_patch,
            Property(&protos::gen::TestEvent::ProtoVmPatch::string_to_merge,
                     HasSubstr(p)))));
  }
  EXPECT_THAT(actual_packets, IsSupersetOf(patch_matchers));
}

TEST_F(TracingServiceImplTest, ProtoVmNoAppliedPatch) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source", false, false, false, false,
                               CreateProtoVmProgram());

  TraceConfig trace_config;
  auto* buffer = trace_config.add_buffers();
  buffer->set_size_kb(4);
  buffer->set_experimental_mode(TraceConfig::BufferConfig::TRACE_BUFFER_V2);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  ds_config->mutable_protovm_config()->set_memory_limit_kb(
      kProtoVmMemoryLimitKb);
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  // Wait for the writer to be registered.
  task_runner.RunUntilIdle();

  // Fill buffer but stop before triggering overwrites (no patch applied)
  WriteProtoVmPatches(*writer, {"patch1", "patch2", "patch3"});

  // Expect unapplied patches
  ExpectProtoVmPackets(consumer->ReadBuffers(), {""},
                       {"patch1", "patch2", "patch3"});

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, ProtoVmWithAppliedPatches) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source", false, false, false, false,
                               CreateProtoVmProgram());

  TraceConfig trace_config;
  auto* buffer = trace_config.add_buffers();
  buffer->set_size_kb(4);
  buffer->set_experimental_mode(TraceConfig::BufferConfig::TRACE_BUFFER_V2);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  ds_config->mutable_protovm_config()->set_memory_limit_kb(
      kProtoVmMemoryLimitKb);
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  // Wait for the writer to be registered.
  task_runner.RunUntilIdle();

  // Fill buffer and trigger overwrite of patch1 and patch2
  WriteProtoVmPatches(*writer,
                      {"patch1", "patch2", "patch3", "patch4", "patch5"});

  // Expect VM incremental state with applied patch2
  ExpectProtoVmPackets(consumer->ReadBuffers(), {"patch2"},
                       {"patch3", "patch4", "patch5"});

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, ProtoVmWithLateProducerRegistration) {
  // Enable tracing
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  TraceConfig trace_config;
  auto* buffer = trace_config.add_buffers();
  buffer->set_size_kb(4);
  buffer->set_experimental_mode(TraceConfig::BufferConfig::TRACE_BUFFER_V2);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  ds_config->mutable_protovm_config()->set_memory_limit_kb(
      kProtoVmMemoryLimitKb);
  consumer->EnableTracing(trace_config);

  // Register producer
  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source", false, false, false, false,
                               CreateProtoVmProgram());

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  // Wait for the writer to be registered.
  task_runner.RunUntilIdle();

  // Fill buffer and trigger overwrite of patch1 and patch2
  WriteProtoVmPatches(*writer,
                      {"patch1", "patch2", "patch3", "patch4", "patch5"});

  // Expect VM incremental state with applied patch2
  ExpectProtoVmPackets(consumer->ReadBuffers(), {"patch2"},
                       {"patch3", "patch4", "patch5"});

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, ProtoVmWithSessionClone) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source", false, false, false, false,
                               CreateProtoVmProgram());

  TraceConfig trace_config;
  auto* buffer = trace_config.add_buffers();
  buffer->set_size_kb(4);
  buffer->set_experimental_mode(TraceConfig::BufferConfig::TRACE_BUFFER_V2);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  ds_config->mutable_protovm_config()->set_memory_limit_kb(
      kProtoVmMemoryLimitKb);
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  std::unique_ptr<TraceWriter> writer =
      producer->CreateTraceWriter("data_source");
  // Wait for the writer to be registered.
  task_runner.RunUntilIdle();

  // Fill buffer and trigger overwrite of patch1
  WriteProtoVmPatches(*writer, {"patch1", "patch2", "patch3", "patch4"});

  // Clone the session and check that the packets can be read from the new
  // session.
  std::unique_ptr<MockConsumer> consumer2 = CreateMockConsumer();
  consumer2->Connect(svc.get());
  auto clone_done = task_runner.CreateCheckpoint("clone_done");
  EXPECT_CALL(*consumer2, OnSessionCloned(_))
      .WillOnce(
          [clone_done](const Consumer::OnSessionClonedArgs&) { clone_done(); });
  consumer2->CloneSession(1);
  producer->ExpectFlush(writer.get());
  task_runner.RunUntilCheckpoint("clone_done");
  std::vector<protos::gen::TracePacket> cloned_packets =
      consumer2->ReadBuffers();
  ExpectProtoVmPackets(cloned_packets, {"patch1"},
                       {"patch2", "patch3", "patch4"});

  // TraceProcessor needs the provenance to route patches to the cloned VM.
  auto provenance = std::find_if(cloned_packets.cbegin(), cloned_packets.cend(),
                                 [](const protos::gen::TracePacket& p) {
                                   return p.has_trace_provenance();
                                 });
  ASSERT_NE(provenance, cloned_packets.cend());
  EXPECT_THAT(
      provenance->trace_provenance().buffers(),
      ElementsAre(Property(
          &protos::gen::TraceProvenance::Buffer::sequences,
          ElementsAre(AllOf(
              Property(&protos::gen::TraceProvenance::Sequence::id,
                       Not(Eq(0u))),
              Property(&protos::gen::TraceProvenance::Sequence::producer_id,
                       Not(Eq(0))))))));

  // Write more patches into the original session and trigger overwrite of
  // patch2
  WriteProtoVmPatches(*writer, {"patch5"});
  ExpectProtoVmPackets(consumer->ReadBuffers(), {"patch2"},
                       {"patch3", "patch4", "patch5"});

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
}

// This test sets up a more complex scenario where the service needs to pick
// among different ProtoVMs where the packets are routed to. It involves three
// data sources:
// - ds_with_single_vm: two producers, same ProtoVM instance.
// - ds_with_multiple_vm: two producers, two ProtoVM instances (two different
// program versions).
// - ds_without_vm: one producer, no ProtoVM.
TEST_F(TracingServiceImplTest, MultiProtoVmRouting) {
  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  auto producer_single_vm_1 = CreateMockProducer();
  producer_single_vm_1->Connect(svc.get(), "producer_single_vm_1", 10, 10);
  producer_single_vm_1->RegisterDataSource(
      "ds_with_single_vm", false, false, false, false, CreateProtoVmProgram(1));

  auto producer_single_vm_2 = CreateMockProducer();
  producer_single_vm_2->Connect(svc.get(), "producer_single_vm_2", 11, 11);
  producer_single_vm_2->RegisterDataSource(
      "ds_with_single_vm", false, false, false, false, CreateProtoVmProgram(1));

  auto producer_multi_vm_1 = CreateMockProducer();
  producer_multi_vm_1->Connect(svc.get(), "producer_multi_vm_1", 12, 12);
  producer_multi_vm_1->RegisterDataSource(
      "ds_with_multi_vm", false, false, false, false, CreateProtoVmProgram(1));

  auto producer_multi_vm_2 = CreateMockProducer();
  producer_multi_vm_2->Connect(svc.get(), "producer_multi_vm_2", 13, 13);
  producer_multi_vm_2->RegisterDataSource(
      "ds_with_multi_vm", false, false, false, false, CreateProtoVmProgram(2));

  auto producer_no_vm = CreateMockProducer();
  producer_no_vm->Connect(svc.get(), "producer_no_vm", 14, 14);
  producer_no_vm->RegisterDataSource("ds_no_vm");

  TraceConfig trace_config;
  auto* buffer = trace_config.add_buffers();
  buffer->set_size_kb(4);
  buffer->set_experimental_mode(TraceConfig::BufferConfig::TRACE_BUFFER_V2);

  auto* ds_single_vm = trace_config.add_data_sources()->mutable_config();
  ds_single_vm->set_name("ds_with_single_vm");
  ds_single_vm->set_target_buffer(0);
  ds_single_vm->mutable_protovm_config()->set_memory_limit_kb(
      kProtoVmMemoryLimitKb);

  auto* ds_multi_vm = trace_config.add_data_sources()->mutable_config();
  ds_multi_vm->set_name("ds_with_multi_vm");
  ds_multi_vm->set_target_buffer(0);
  ds_multi_vm->mutable_protovm_config()->set_memory_limit_kb(
      kProtoVmMemoryLimitKb);

  // Config ds_no_vm
  auto* ds_no_vm = trace_config.add_data_sources()->mutable_config();
  ds_no_vm->set_name("ds_no_vm");
  ds_no_vm->set_target_buffer(0);

  consumer->EnableTracing(trace_config);

  // Wait for all producers and data sources to start
  producer_single_vm_1->WaitForTracingSetup();
  producer_single_vm_1->WaitForDataSourceSetup("ds_with_single_vm");

  producer_single_vm_2->WaitForTracingSetup();
  producer_single_vm_2->WaitForDataSourceSetup("ds_with_single_vm");

  producer_multi_vm_1->WaitForTracingSetup();
  producer_multi_vm_1->WaitForDataSourceSetup("ds_with_multi_vm");

  producer_multi_vm_2->WaitForTracingSetup();
  producer_multi_vm_2->WaitForDataSourceSetup("ds_with_multi_vm");

  producer_no_vm->WaitForTracingSetup();
  producer_no_vm->WaitForDataSourceSetup("ds_no_vm");

  producer_single_vm_1->WaitForDataSourceStart("ds_with_single_vm");
  producer_single_vm_2->WaitForDataSourceStart("ds_with_single_vm");
  producer_multi_vm_1->WaitForDataSourceStart("ds_with_multi_vm");
  producer_multi_vm_2->WaitForDataSourceStart("ds_with_multi_vm");
  producer_no_vm->WaitForDataSourceStart("ds_no_vm");

  auto writer_single_vm_1 =
      producer_single_vm_1->CreateTraceWriter("ds_with_single_vm");
  auto writer_single_vm_2 =
      producer_single_vm_2->CreateTraceWriter("ds_with_single_vm");
  auto writer_multi_vm_1 =
      producer_multi_vm_1->CreateTraceWriter("ds_with_multi_vm");
  auto writer_multi_vm_2 =
      producer_multi_vm_2->CreateTraceWriter("ds_with_multi_vm");
  auto writer_no_vm = producer_no_vm->CreateTraceWriter("ds_no_vm");

  task_runner.RunUntilIdle();

  // Overwritten sequence of packets:
  // - single vm 1
  // - single vm 2 (serialized incremental state of single_vm ds)
  // - multi vm 1 (serialized incremental state of multi_vm ds - program ver. 1)
  // - multi vm 2 (serialized incremental state of multi_vm ds - program ver. 2)
  // - no vm
  WriteProtoVmPatches(*writer_single_vm_1, {"single vm 1 - overwritten"});
  WriteProtoVmPatches(*writer_single_vm_2, {"single vm 2 - overwritten"});
  WriteProtoVmPatches(*writer_multi_vm_1, {"multi vm 1 - overwritten"});
  WriteProtoVmPatches(*writer_multi_vm_2, {"multi vm 2 - overwritten"});
  WriteProtoVmPatches(*writer_no_vm, {"no vm - overwritten"});

  // Remaining packets in buffer:
  WriteProtoVmPatches(*writer_single_vm_2, {"single vm 2 - in buffer"});
  WriteProtoVmPatches(*writer_multi_vm_1, {"multi vm 1 - in buffer"});
  WriteProtoVmPatches(*writer_multi_vm_2, {"multi vm 2 - in buffer"});

  ExpectProtoVmPackets(consumer->ReadBuffers(),
                       {"single vm 2 - overwritten", "multi vm 1 - overwritten",
                        "multi vm 2 - overwritten"},
                       {"single vm 2 - in buffer", "multi vm 1 - in buffer",
                        "multi vm 2 - in buffer"});

  consumer->DisableTracing();
  producer_single_vm_1->WaitForDataSourceStop("ds_with_single_vm");
  producer_single_vm_2->WaitForDataSourceStop("ds_with_single_vm");
  producer_multi_vm_1->WaitForDataSourceStop("ds_with_multi_vm");
  producer_multi_vm_2->WaitForDataSourceStop("ds_with_multi_vm");
  producer_no_vm->WaitForDataSourceStop("ds_no_vm");
  consumer->WaitForTracingDisabled();
}

TEST_F(TracingServiceImplTest, ExtensionDescriptors) {
  // Arbitrary blobs. The service just passes them through, no need for real
  // FileDescriptorSet or gzip data.
  const uint8_t kRawBlob[] = {0x0a, 0x04, 't', 'e', 's', 't'};
  const uint8_t kGzBlob[] = {0x1f, 0x8b, 0x08, 0x00, 0xde, 0xad};

  TracingService::InitOpts init_opts;
  init_opts.extension_descriptors.push_back(
      {"raw.descriptor", kRawBlob, sizeof(kRawBlob), /*gzipped=*/false});
  init_opts.extension_descriptors.push_back(
      {"gzipped.descriptor.gz", kGzBlob, sizeof(kGzBlob), /*gzipped=*/true});
  InitializeSvcWithOpts(init_opts);

  std::unique_ptr<MockConsumer> consumer = CreateMockConsumer();
  consumer->Connect(svc.get());

  std::unique_ptr<MockProducer> producer = CreateMockProducer();
  producer->Connect(svc.get(), "mock_producer");
  producer->RegisterDataSource("data_source");

  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("data_source");
  ds_config->set_target_buffer(0);
  consumer->EnableTracing(trace_config);

  producer->WaitForTracingSetup();
  producer->WaitForDataSourceSetup("data_source");
  producer->WaitForDataSourceStart("data_source");

  auto packets = consumer->ReadBuffers();

  bool found_raw = false;
  bool found_gz = false;
  for (const auto& packet : packets) {
    if (!packet.has_extension_descriptor())
      continue;
    const auto& ext = packet.extension_descriptor();
    if (ext.file_name() == "raw.descriptor") {
      found_raw = true;
      EXPECT_TRUE(ext.has_extension_set());
      EXPECT_FALSE(ext.has_extension_set_gzip());
    } else if (ext.file_name() == "gzipped.descriptor.gz") {
      found_gz = true;
      EXPECT_FALSE(ext.has_extension_set());
      EXPECT_TRUE(ext.has_extension_set_gzip());
      EXPECT_EQ(
          ext.extension_set_gzip(),
          std::string(reinterpret_cast<const char*>(kGzBlob), sizeof(kGzBlob)));
    }
  }
  EXPECT_TRUE(found_raw);
  EXPECT_TRUE(found_gz);

  consumer->DisableTracing();
  producer->WaitForDataSourceStop("data_source");
  consumer->WaitForTracingDisabled();
}

}  // namespace

}  // namespace perfetto::tracing_service
