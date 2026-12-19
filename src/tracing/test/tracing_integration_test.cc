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

#include <cinttypes>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/temp_file.h"
#include "perfetto/ext/ipc/client.h"
#include "perfetto/ext/tracing/core/consumer.h"
#include "perfetto/ext/tracing/core/producer.h"
#include "perfetto/ext/tracing/core/shared_memory.h"
#include "perfetto/ext/tracing/core/trace_packet.h"
#include "perfetto/ext/tracing/core/trace_stats.h"
#include "perfetto/ext/tracing/core/trace_writer.h"
#include "perfetto/ext/tracing/ipc/consumer_ipc_client.h"
#include "perfetto/ext/tracing/ipc/producer_ipc_client.h"
#include "perfetto/ext/tracing/ipc/service_ipc_host.h"
#include "perfetto/protozero/message.h"
#include "perfetto/tracing/core/data_source_config.h"
#include "perfetto/tracing/core/data_source_descriptor.h"
#include "perfetto/tracing/core/trace_config.h"
#include "src/base/test/test_task_runner.h"
#include "src/ipc/test/test_socket.h"
#include "src/tracing/ipc/producer/producer_ipc_client_impl.h"
#include "src/tracing/service/tracing_service_impl.h"
#include "src/tracing/v2/shared_ring_buffer_test_utils.h"
#include "test/gtest_and_gmock.h"

#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
#include <sys/resource.h>
#include <unistd.h>

#include "src/tracing/ipc/posix_shared_memory.h"
#endif

#include "protos/perfetto/config/trace_config.gen.h"
#include "protos/perfetto/ipc/producer_port.gen.h"
#include "protos/perfetto/ipc/producer_port.ipc.h"
#include "protos/perfetto/trace/clock_snapshot.gen.h"
#include "protos/perfetto/trace/perfetto/tracing_v2_producer_stats.gen.h"
#include "protos/perfetto/trace/test_event.gen.h"
#include "protos/perfetto/trace/test_event.pbzero.h"
#include "protos/perfetto/trace/trace.gen.h"
#include "protos/perfetto/trace/trace_packet.gen.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"

namespace perfetto {
namespace test {

class ProducerIPCClientTestPeer {
 public:
  static void ScheduleDisconnect(ProducerIPCClientImpl* client) {
    client->ScheduleDisconnect();
  }

  static void OnServiceRequest(
      ProducerIPCClientImpl* client,
      const protos::gen::GetAsyncCommandResponse& cmd) {
    client->OnServiceRequest(cmd);
  }

  static uint32_t protocol_abi_versions(const ProducerIPCClientImpl* client) {
    return client->protocol_abi_versions_;
  }

  // Null before the first InitializeV2RingBuffer() attempt, and after a
  // sizing or allocation failure.
  static tracing_v2::ProducerRingBufferArbiter* ring_buffer_arbiter(
      const ProducerIPCClientImpl* client) {
    return client->v2_ring_buffer_arbiter_.has_value()
               ? client->v2_ring_buffer_arbiter_.value().get()
               : nullptr;
  }

  // True after the first InitializeV2RingBuffer() attempt, also if it failed.
  static bool ring_buffer_initialization_attempted(
      const ProducerIPCClientImpl* client) {
    return client->v2_ring_buffer_arbiter_.has_value();
  }

  // Acts like an InitializeConnection reply to |offered_versions|.
  static void OnConnectionInitialized(ProducerIPCClientImpl* client,
                                      uint32_t offered_versions,
                                      uint32_t protocol_abi_versions,
                                      bool connection_succeeded = true) {
    ipc::AsyncResult<protos::gen::InitializeConnectionResponse> response;
    if (connection_succeeded) {
      response =
          ipc::AsyncResult<protos::gen::InitializeConnectionResponse>::Create();
      response->set_direct_smb_patching_supported(true);
      response->set_protocol_abi_versions(protocol_abi_versions);
    }
    client->OnConnectionInitialized(offered_versions, std::move(response));
  }
};

}  // namespace test

namespace {

using testing::_;
using tracing_service::TracingServiceImpl;

ipc::TestSocket kProducerSock{"tracing_test-producer"};
ipc::TestSocket kConsumerSock{"tracing_test-consumer"};

// TODO(rsavitski): consider using src/tracing/test/mock_producer.h.
class MockProducer : public Producer {
 public:
  ~MockProducer() override {}

  // Producer implementation.
  MOCK_METHOD(void, OnConnect, (), (override));
  MOCK_METHOD(void, OnDisconnect, (), (override));
  MOCK_METHOD(void,
              SetupDataSource,
              (DataSourceInstanceID, const DataSourceConfig&),
              (override));
  MOCK_METHOD(void,
              StartDataSource,
              (DataSourceInstanceID, const DataSourceConfig&),
              (override));
  MOCK_METHOD(void, StopDataSource, (DataSourceInstanceID), (override));
  MOCK_METHOD(void, OnTracingSetup, (), (override));
  MOCK_METHOD(void,
              Flush,
              (FlushRequestID, const DataSourceInstanceID*, size_t, FlushFlags),
              (override));
  MOCK_METHOD(void,
              ClearIncrementalState,
              (const DataSourceInstanceID*, size_t),
              (override));
};

class MockConsumer : public Consumer {
 public:
  ~MockConsumer() override {}

  // Producer implementation.
  MOCK_METHOD(void, OnConnect, (), (override));
  MOCK_METHOD(void, OnDisconnect, (), (override));
  MOCK_METHOD(void,
              OnTracingDisabled,
              (const std::string& /*error*/),
              (override));
  MOCK_METHOD(void, OnTracePackets, (std::vector<TracePacket>*, bool));
  MOCK_METHOD(void, OnDetach, (bool), (override));
  MOCK_METHOD(void, OnAttach, (bool, const TraceConfig&), (override));
  MOCK_METHOD(void, OnTraceStats, (bool, const TraceStats&), (override));
  MOCK_METHOD(void, OnObservableEvents, (const ObservableEvents&), (override));
  MOCK_METHOD(void, OnSessionCloned, (const OnSessionClonedArgs&), (override));

  // Workaround, gmock doesn't support yet move-only types, passing a pointer.
  void OnTraceData(std::vector<TracePacket> packets, bool has_more) {
    OnTracePackets(&packets, has_more);
  }
};

void CheckTraceStats(const protos::gen::TracePacket& packet) {
  EXPECT_TRUE(packet.has_trace_stats());
  EXPECT_GE(packet.trace_stats().producers_seen(), 1u);
  EXPECT_EQ(1u, packet.trace_stats().producers_connected());
  EXPECT_EQ(1u, packet.trace_stats().data_sources_registered());
  EXPECT_EQ(1u, packet.trace_stats().tracing_sessions());
  EXPECT_EQ(1u, packet.trace_stats().total_buffers());
  EXPECT_EQ(1, packet.trace_stats().buffer_stats_size());

  const auto& buf_stats = packet.trace_stats().buffer_stats()[0];
  EXPECT_GT(buf_stats.bytes_written(), 0u);
  EXPECT_GT(buf_stats.chunks_written(), 0u);
  EXPECT_EQ(0u, buf_stats.chunks_overwritten());
  EXPECT_EQ(0u, buf_stats.chunks_rewritten());
  EXPECT_EQ(0u, buf_stats.chunks_committed_out_of_order());
  EXPECT_EQ(0u, buf_stats.write_wrap_count());
  EXPECT_EQ(0u, buf_stats.patches_failed());
  EXPECT_EQ(0u, buf_stats.readaheads_failed());
  EXPECT_EQ(0u, buf_stats.abi_violations());
}

static_assert(TracingServiceImpl::kMaxTracePacketSliceSize <=
                  ipc::kIPCBufferSize - 512,
              "Tracing service max packet slice should be smaller than IPC "
              "buffer size (with some headroom)");

}  // namespace

class TracingIntegrationTest : public ::testing::Test {
 public:
  void SetUp() override {
    kProducerSock.Destroy();
    kConsumerSock.Destroy();
    task_runner_.reset(new base::TestTaskRunner());

    // Create the service host.
    svc_ = ServiceIPCHost::CreateInstance(task_runner_.get());
    svc_->Start(kProducerSock.name(), kConsumerSock.name());

    // Create and connect a Producer.
    producer_endpoint_ = ProducerIPCClient::Connect(
        kProducerSock.name(), &producer_, "perfetto.mock_producer",
        task_runner_.get(), GetProducerSMBScrapingMode());
    auto on_producer_connect =
        task_runner_->CreateCheckpoint("on_producer_connect");
    EXPECT_CALL(producer_, OnConnect()).WillOnce(on_producer_connect);
    task_runner_->RunUntilCheckpoint("on_producer_connect");

    // Register a data source.
    DataSourceDescriptor ds_desc;
    ds_desc.set_name("perfetto.test");
    producer_endpoint_->RegisterDataSource(ds_desc);

    // Create and connect a Consumer.
    consumer_endpoint_ = ConsumerIPCClient::Connect(
        kConsumerSock.name(), &consumer_, task_runner_.get());
    auto on_consumer_connect =
        task_runner_->CreateCheckpoint("on_consumer_connect");
    EXPECT_CALL(consumer_, OnConnect()).WillOnce(on_consumer_connect);
    task_runner_->RunUntilCheckpoint("on_consumer_connect");

    ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(&producer_));
    ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(&consumer_));
  }

  void TearDown() override {
    // Destroy the service and check that both Producer and Consumer see an
    // OnDisconnect() call.

    auto on_producer_disconnect =
        task_runner_->CreateCheckpoint("on_producer_disconnect");
    if (producer_endpoint_)
      EXPECT_CALL(producer_, OnDisconnect()).WillOnce(on_producer_disconnect);

    auto on_consumer_disconnect =
        task_runner_->CreateCheckpoint("on_consumer_disconnect");
    EXPECT_CALL(consumer_, OnDisconnect()).WillOnce(on_consumer_disconnect);

    svc_.reset();
    if (producer_endpoint_)
      task_runner_->RunUntilCheckpoint("on_producer_disconnect");
    task_runner_->RunUntilCheckpoint("on_consumer_disconnect");

    ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(&producer_));
    ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(&consumer_));

    task_runner_.reset();
    kProducerSock.Destroy();
    kConsumerSock.Destroy();
  }

  virtual TracingService::ProducerSMBScrapingMode GetProducerSMBScrapingMode() {
    return TracingService::ProducerSMBScrapingMode::kDefault;
  }

  std::unique_ptr<base::TestTaskRunner> task_runner_;
  std::unique_ptr<ServiceIPCHost> svc_;
  std::unique_ptr<TracingService::ProducerEndpoint> producer_endpoint_;
  MockProducer producer_;
  std::unique_ptr<TracingService::ConsumerEndpoint> consumer_endpoint_;
  MockConsumer consumer_;
};

// A protocol error in an IPC handler drops the connection in two steps. The
// producer must get OnDisconnect(), and calls between the two steps must not
// use the dropped port.
TEST_F(TracingIntegrationTest, ScheduledDisconnectCompletes) {
  auto* client = static_cast<ProducerIPCClientImpl*>(producer_endpoint_.get());
  auto disconnected = task_runner_->CreateCheckpoint("producer_disconnected");
  EXPECT_CALL(producer_, OnDisconnect()).WillOnce(disconnected);

  test::ProducerIPCClientTestPeer::ScheduleDisconnect(client);
  DataSourceDescriptor descriptor;
  descriptor.set_name("perfetto.test");
  producer_endpoint_->RegisterDataSource(descriptor);
  producer_endpoint_->UpdateDataSource(descriptor);
  producer_endpoint_->NotifyDataSourceStarted(1);

  task_runner_->RunUntilCheckpoint("producer_disconnected");
  task_runner_->RunUntilIdle();
  EXPECT_EQ(client->GetClientForTesting(), nullptr);
  producer_endpoint_.reset();
}

TEST_F(TracingIntegrationTest, DisconnectCompletesScheduledDisconnect) {
  auto* client = static_cast<ProducerIPCClientImpl*>(producer_endpoint_.get());
  bool disconnected = false;
  EXPECT_CALL(producer_, OnDisconnect()).WillOnce([&] { disconnected = true; });

  test::ProducerIPCClientTestPeer::ScheduleDisconnect(client);
  EXPECT_FALSE(disconnected);
  producer_endpoint_->Disconnect();
  EXPECT_TRUE(disconnected);
  EXPECT_EQ(client->GetClientForTesting(), nullptr);

  producer_endpoint_->Disconnect();
  task_runner_->RunUntilIdle();
  producer_endpoint_.reset();
}

TEST_F(TracingIntegrationTest, ScheduledDisconnectRejectsPendingSync) {
  auto* client = static_cast<ProducerIPCClientImpl*>(producer_endpoint_.get());
  auto disconnected = task_runner_->CreateCheckpoint("producer_disconnected");
  EXPECT_CALL(producer_, OnDisconnect()).WillOnce(disconnected);

  bool sync_called = false;
  producer_endpoint_->Sync([&] {
    sync_called = true;
    producer_endpoint_->NotifyDataSourceStarted(1);
  });
  EXPECT_FALSE(sync_called);

  // Destroying the proxy rejects Sync() before the task runner resumes.
  test::ProducerIPCClientTestPeer::ScheduleDisconnect(client);
  EXPECT_TRUE(sync_called);
  task_runner_->RunUntilCheckpoint("producer_disconnected");
  producer_endpoint_.reset();
}

TEST_F(TracingIntegrationTest, DisconnectRejectsPendingSync) {
  EXPECT_CALL(producer_, OnDisconnect()).Times(1);
  bool sync_called = false;
  producer_endpoint_->Sync([&] {
    sync_called = true;
    producer_endpoint_->NotifyDataSourceStarted(1);
  });
  EXPECT_FALSE(sync_called);

  producer_endpoint_->Disconnect();
  EXPECT_TRUE(sync_called);
  task_runner_->RunUntilIdle();
  producer_endpoint_.reset();
}

TEST_F(TracingIntegrationTest, DestroyEndpointWithScheduledDisconnect) {
  EXPECT_CALL(producer_, OnDisconnect()).Times(0);
  test::ProducerIPCClientTestPeer::ScheduleDisconnect(
      static_cast<ProducerIPCClientImpl*>(producer_endpoint_.get()));
  producer_endpoint_.reset();
  task_runner_->RunUntilIdle();
}

TEST_F(TracingIntegrationTest, SetupTracingWithoutSmbDisconnects) {
  auto* client = static_cast<ProducerIPCClientImpl*>(producer_endpoint_.get());
  ASSERT_EQ(client->shared_memory(), nullptr);
  auto disconnected = task_runner_->CreateCheckpoint("producer_disconnected");
  EXPECT_CALL(producer_, OnTracingSetup()).Times(0);
  EXPECT_CALL(producer_, OnDisconnect()).WillOnce([&] {
    EXPECT_EQ(client->GetClientForTesting(), nullptr);
    producer_endpoint_.reset();
    disconnected();
  });

  protos::gen::GetAsyncCommandResponse cmd;
  cmd.mutable_setup_tracing()->set_shared_buffer_page_size_kb(4);
  test::ProducerIPCClientTestPeer::OnServiceRequest(client, cmd);

  // The handler must return before the disconnect destroys the endpoint.
  ASSERT_TRUE(producer_endpoint_);
  EXPECT_NE(client->GetClientForTesting(), nullptr);
  task_runner_->RunUntilCheckpoint("producer_disconnected");
  task_runner_->RunUntilIdle();
  EXPECT_FALSE(producer_endpoint_);
}

#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
// Regression test for crbug.com/524470733: when the service rejects a
// producer-provided SMB during InitializeConnection, synchronously
// disconnecting and destroying the endpoint inside OnConnectionInitialized()
// (either via producer_->OnConnect() calling Disconnect(), as TracingMuxerImpl
// does, or via the adoption-failure check) must not UAF the IPC reply path.
TEST_F(TracingIntegrationTest, ProducerProvidedSmbRejectedDisconnects) {
  for (bool disconnect_in_on_connect : {false, true}) {
    // 64 KB page size exceeds the service's 32 KB max page size, causing
    // TracingServiceImpl to reject adopting the producer-provided SMB.
    constexpr size_t kInvalidPageSize = 64 * 1024;
    constexpr size_t kShmSize = 64 * 1024;
    auto shm_or = PosixSharedMemory::Create(kShmSize);
    ASSERT_TRUE(shm_or.ok());
    std::unique_ptr<PosixSharedMemory> shm = std::move(*shm_or);
    auto arbiter = SharedMemoryArbiter::CreateUnboundInstance(
        shm.get(), kInvalidPageSize, SharedMemoryABI::ShmemMode::kDefault);

    MockProducer smb_producer;
    std::unique_ptr<TracingService::ProducerEndpoint> smb_endpoint;
    const std::string suffix =
        disconnect_in_on_connect ? "_on_connect" : "_adoption_fail";
    auto connected = task_runner_->CreateCheckpoint("smb_connected" + suffix);
    auto disconnected =
        task_runner_->CreateCheckpoint("smb_disconnected" + suffix);

    EXPECT_CALL(smb_producer, OnConnect()).WillOnce([&] {
      EXPECT_FALSE(smb_endpoint->IsShmemProvidedByProducer());
      if (disconnect_in_on_connect) {
        smb_endpoint->Disconnect();
      }
      connected();
    });
    EXPECT_CALL(smb_producer, OnDisconnect()).WillOnce([&] {
      smb_endpoint.reset();
      disconnected();
    });

    smb_endpoint = ProducerIPCClient::Connect(
        kProducerSock.name(), &smb_producer, "perfetto.smb_reject_producer",
        task_runner_.get(), GetProducerSMBScrapingMode(), kShmSize,
        kInvalidPageSize, std::move(shm), std::move(arbiter));

    task_runner_->RunUntilCheckpoint("smb_connected" + suffix);
    task_runner_->RunUntilCheckpoint("smb_disconnected" + suffix);
    task_runner_->RunUntilIdle();
    EXPECT_FALSE(smb_endpoint);
  }
}
#endif

#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
// Allocates a ring buffer that the producer can attach over IPC.
static base::StatusOr<std::shared_ptr<SharedMemory>> AllocatePosixSharedMemory(
    size_t size) {
  ASSIGN_OR_RETURN(auto memory, PosixSharedMemory::Create(size));
  return std::shared_ptr<SharedMemory>(std::move(memory));
}

class RingBufferTransportIntegrationTest : public TracingIntegrationTest {
 protected:
  std::vector<DataSourceConfig> Start(TraceConfig config, size_t instances) {
    std::vector<DataSourceConfig> setups;
    auto started = task_runner_->CreateCheckpoint("ring_buffer_started");
    size_t starts = 0;
    EXPECT_CALL(producer_, OnTracingSetup());
    EXPECT_CALL(producer_, SetupDataSource(_, _))
        .Times(static_cast<int>(instances))
        .WillRepeatedly([&](DataSourceInstanceID, const DataSourceConfig& cfg) {
          setups.push_back(cfg);
        });
    EXPECT_CALL(producer_, StartDataSource(_, _))
        .Times(static_cast<int>(instances))
        .WillRepeatedly([&](DataSourceInstanceID, const DataSourceConfig&) {
          if (++starts == instances)
            started();
        });
    consumer_endpoint_->EnableTracing(config);
    task_runner_->RunUntilCheckpoint("ring_buffer_started");
    return setups;
  }

  void Attach() {
    ring_buffer_ =
        std::make_unique<tracing_v2::test::SharedRingBufferForTesting>(
            /*num_chunks=*/16, /*chunk_size=*/256, &AllocatePosixSharedMemory);
    auto attached = task_runner_->CreateCheckpoint("ring_buffer_attached");
    producer_endpoint_->AttachV2RingBuffer(ring_buffer_->arbiter()->memory(),
                                           /*chunk_size_bytes=*/256,
                                           /*drain_occupancy_threshold=*/0,
                                           [attached](bool success) {
                                             EXPECT_TRUE(success);
                                             attached();
                                           });
    task_runner_->RunUntilCheckpoint("ring_buffer_attached");
  }

  ProducerIPCClientImpl* client() {
    return static_cast<ProducerIPCClientImpl*>(producer_endpoint_.get());
  }

  uint32_t protocol_abi_versions() {
    return test::ProducerIPCClientTestPeer::protocol_abi_versions(client());
  }

  tracing_v2::ProducerRingBufferArbiter* ring_buffer_arbiter() {
    return test::ProducerIPCClientTestPeer::ring_buffer_arbiter(client());
  }

  bool ring_buffer_initialization_attempted() {
    return test::ProducerIPCClientTestPeer::
        ring_buffer_initialization_attempted(client());
  }

  // One TRACE_BUFFER_V2 buffer, and one |data_source| that permits v2.
  static TraceConfig RingBufferConfig(const std::string& data_source) {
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

  // The service handles requests from the producer in order.
  // So after this round trip, the service handled all earlier requests, and
  // the producer received their replies.
  void Sync() {
    std::string name = "sync_" + std::to_string(next_checkpoint_++);
    auto synced = task_runner_->CreateCheckpoint(name);
    producer_endpoint_->Sync(synced);
    task_runner_->RunUntilCheckpoint(name);
  }

  void Drain() {
    std::string name = "drain_" + std::to_string(next_checkpoint_++);
    auto drained = task_runner_->CreateCheckpoint(name);
    producer_endpoint_->DrainV2RingBuffer();
    producer_endpoint_->Sync(drained);
    task_runner_->RunUntilCheckpoint(name);
  }

  std::vector<protos::gen::TracePacket> Read(
      std::vector<protos::gen::ExperimentalTracingV2ProducerStats>*
          producer_stats = nullptr) {
    std::vector<protos::gen::TracePacket> result;
    const std::string name =
        "ring_buffer_read_" + std::to_string(next_checkpoint_++);
    auto read = task_runner_->CreateCheckpoint(name);
    EXPECT_CALL(consumer_, OnTracePackets(_, _))
        .WillRepeatedly([&](std::vector<TracePacket>* packets, bool more) {
          for (const auto& encoded : *packets) {
            protos::gen::TracePacket packet;
            EXPECT_TRUE(
                packet.ParseFromString(encoded.GetRawBytesForTesting()));
            if (producer_stats &&
                packet.has_experimental_tracing_v2_producer_stats()) {
              EXPECT_FALSE(packet.has_trace_stats());
              producer_stats->push_back(
                  packet.experimental_tracing_v2_producer_stats());
            }
            if (packet.has_for_testing())
              result.push_back(std::move(packet));
          }
          if (!more)
            read();
        });
    consumer_endpoint_->ReadBuffers();
    task_runner_->RunUntilCheckpoint(name);
    testing::Mock::VerifyAndClearExpectations(&consumer_);
    return result;
  }

  TraceStats GetTraceStats() {
    TraceStats result;
    auto on_stats = task_runner_->CreateCheckpoint("ring_buffer_stats");
    EXPECT_CALL(consumer_, OnTraceStats(true, _))
        .WillOnce([&](bool, const TraceStats& stats) {
          result = stats;
          on_stats();
        });
    consumer_endpoint_->GetTraceStats();
    task_runner_->RunUntilCheckpoint("ring_buffer_stats");
    return result;
  }

  static std::string Packet(const std::string& value) {
    return std::string("\xa3\x38\x0a") + static_cast<char>(value.size()) +
           value + '\x04';
  }
  // Created by Attach(). Its writers never ask for a drain, so the service
  // reads only in Drain().
  std::unique_ptr<tracing_v2::test::SharedRingBufferForTesting> ring_buffer_;
  size_t next_checkpoint_ = 0;
};

struct InstanceProtocolTestCase {
  const char* name;
  uint32_t common_versions;
  bool request_v2;
  std::optional<ProtocolAbiVersion> selected_version;
};

class InstanceProtocolIntegrationTest
    : public RingBufferTransportIntegrationTest,
      public testing::WithParamInterface<InstanceProtocolTestCase> {};

// The caller selects the writer API, and initializes the ring buffer before it
// requests a v2 writer.
// The endpoint grants a request only if the common mask has its version.
TEST_P(InstanceProtocolIntegrationTest, ExplicitWriterUsesRequestedProtocol) {
  const auto& param = GetParam();
  // Change the client's accepted set before any writers exist.
  // The service still accepts both formats, so it would expose an invalid v1
  // fallback.
  EXPECT_CALL(producer_, OnConnect());
  test::ProducerIPCClientTestPeer::OnConnectionInitialized(
      client(), kProtocolAbiV1 | kProtocolAbiV2, param.common_versions);

  DataSourceDescriptor descriptor;
  descriptor.set_name("perfetto.ring_buffer_arbiter");
  producer_endpoint_->RegisterDataSource(descriptor);

  DataSourceInstanceID instance = 0;
  BufferID target_buffer = 0;
  auto started = task_runner_->CreateCheckpoint("instance_started");
  EXPECT_CALL(producer_, OnTracingSetup());
  EXPECT_CALL(producer_, SetupDataSource(_, _))
      .WillOnce([&](DataSourceInstanceID id, const DataSourceConfig& setup) {
        instance = id;
        target_buffer = static_cast<BufferID>(setup.target_buffer());
        EXPECT_TRUE(setup.supports_tracing_v2());
        EXPECT_NE(setup.target_buffer(), 0u);
      });
  EXPECT_CALL(producer_, StartDataSource(_, _))
      .WillOnce([&](DataSourceInstanceID id, const DataSourceConfig&) {
        EXPECT_EQ(id, instance);
        started();
      });
  consumer_endpoint_->EnableTracing(RingBufferConfig(descriptor.name()));
  task_runner_->RunUntilCheckpoint("instance_started");
  // The config permits v2, but setup does not allocate the ring buffer.
  EXPECT_FALSE(ring_buffer_initialization_attempted());

  std::unique_ptr<TraceWriter> writer;
  if (param.request_v2) {
    // Writer creation does not initialize the ring buffer.
    auto early_writer = producer_endpoint_->CreateTraceWriterV2(
        target_buffer, BufferExhaustedPolicy::kDrop);
    EXPECT_EQ(early_writer->writer_id(), 0u);
    EXPECT_FALSE(ring_buffer_initialization_attempted());

    // Without v2 in the common mask, the endpoint allocates and attaches
    // nothing.
    DataSourceConfig config;
    auto* v2_config = config.mutable_experimental_tracing_v2();
    auto* chunk_size_option = v2_config->add_chunk_size_options();
    chunk_size_option->set_size_bytes(1024);
    v2_config->set_drain_occupancy_percent(-1);
    producer_endpoint_->InitializeV2RingBuffer(config);
    auto* arbiter = ring_buffer_arbiter();
    EXPECT_EQ(arbiter != nullptr, param.selected_version.has_value());
    EXPECT_EQ(ring_buffer_initialization_attempted(),
              param.selected_version.has_value());
    // A repeated call keeps the arbiter and its first settings.
    chunk_size_option->set_size_bytes(512);
    v2_config->set_drain_occupancy_percent(100);
    producer_endpoint_->InitializeV2RingBuffer(config);
    EXPECT_EQ(ring_buffer_arbiter(), arbiter);
    if (arbiter) {
      EXPECT_EQ(arbiter->ring_buffer()->chunk_size(), 1024u);
      EXPECT_EQ(arbiter->drain_occupancy_threshold(), 1u);
    }

    writer = producer_endpoint_->CreateTraceWriterV2(
        target_buffer, BufferExhaustedPolicy::kDrop);
  } else {
    writer = producer_endpoint_->CreateTraceWriter(
        target_buffer, BufferExhaustedPolicy::kDrop);
  }
  EXPECT_EQ(writer->writer_id() != 0, param.selected_version.has_value());
  const std::string payload(2000, 'r');
  {
    auto packet = writer->NewTracePacket();
    if (param.selected_version) {
      // Only a ring buffer writer encodes nested messages as proto groups.
      EXPECT_EQ(packet->encoding() == protozero::Message::Encoding::kProtoGroup,
                param.selected_version == kProtocolAbiV2);
    }
    packet->set_for_testing()->set_str(payload);
  }

  if (param.selected_version == kProtocolAbiV2) {
    // The packet was published while the attach reply was still pending. The
    // accepting reply does not detach the reader.
    auto* arbiter = ring_buffer_arbiter();
    ASSERT_TRUE(arbiter);
    Sync();
    EXPECT_FALSE(arbiter->IsReaderDetached());
  }

  // Explicit v1 requests must also respect the common mask.
  const bool supports_v1 = protocol_abi_versions() & kProtocolAbiV1;
  auto legacy = producer_endpoint_->CreateTraceWriter(
      target_buffer, BufferExhaustedPolicy::kDrop);
  EXPECT_EQ(legacy->writer_id() != 0, supports_v1);
  if (!supports_v1)
    legacy->NewTracePacket()->set_for_testing()->set_str("forbidden v1");
  legacy.reset();

  auto written = task_runner_->CreateCheckpoint("instance_written");
  writer->Flush(written);
  task_runner_->RunUntilCheckpoint("instance_written");

  EXPECT_CALL(producer_, Flush(_, _, _, _))
      .WillOnce([&](FlushRequestID id, const DataSourceInstanceID* instances,
                    size_t count, FlushFlags) {
        ASSERT_EQ(count, 1u);
        EXPECT_EQ(instances[0], instance);
        writer->Flush();
        producer_endpoint_->NotifyFlushComplete(id);
      });
  auto flushed = task_runner_->CreateCheckpoint("instance_flushed");
  consumer_endpoint_->Flush(10000, [flushed](bool success) {
    EXPECT_TRUE(success);
    flushed();
  });
  task_runner_->RunUntilCheckpoint("instance_flushed");
  std::vector<protos::gen::ExperimentalTracingV2ProducerStats> producer_stats;
  auto packets = Read(&producer_stats);
  ASSERT_EQ(packets.size(), param.selected_version ? 1u : 0u);
  if (param.selected_version)
    EXPECT_EQ(packets[0].for_testing().str(), payload);

  // TraceStats shows the writer's protocol. Only v2 has a producer stats
  // packet.
  const TraceStats stats = GetTraceStats();
  if (param.selected_version) {
    ASSERT_EQ(stats.writer_stats().size(), 1u);
    EXPECT_EQ(stats.writer_stats()[0].protocol_abi_versions(),
              *param.selected_version);
  }
  if (param.selected_version == kProtocolAbiV2) {
    ASSERT_EQ(producer_stats.size(), 1u);
    EXPECT_EQ(producer_stats[0].chunk_size_bytes(), 1024u);
    EXPECT_GT(producer_stats[0].chunks_read(), 0u);
    EXPECT_GT(producer_stats[0].bytes_read(), payload.size());
  } else {
    EXPECT_TRUE(producer_stats.empty());
  }

  writer.reset();
  auto stopped = task_runner_->CreateCheckpoint("instance_stopped");
  EXPECT_CALL(producer_, StopDataSource(instance));
  EXPECT_CALL(consumer_, OnTracingDisabled(_)).WillOnce(stopped);
  consumer_endpoint_->DisableTracing();
  task_runner_->RunUntilCheckpoint("instance_stopped");
}

INSTANTIATE_TEST_SUITE_P(
    CommonVersions,
    InstanceProtocolIntegrationTest,
    testing::Values(InstanceProtocolTestCase{"BothRequestV2",
                                             kProtocolAbiV1 | kProtocolAbiV2,
                                             true, kProtocolAbiV2},
                    InstanceProtocolTestCase{"BothRequestV1",
                                             kProtocolAbiV1 | kProtocolAbiV2,
                                             false, kProtocolAbiV1},
                    InstanceProtocolTestCase{"V1Only", kProtocolAbiV1, false,
                                             kProtocolAbiV1},
                    InstanceProtocolTestCase{"V1OnlyRejectsV2", kProtocolAbiV1,
                                             true, std::nullopt},
                    InstanceProtocolTestCase{"V2Only", kProtocolAbiV2, true,
                                             kProtocolAbiV2},
                    InstanceProtocolTestCase{"V2OnlyRejectsV1", kProtocolAbiV2,
                                             false, std::nullopt}),
    [](const testing::TestParamInfo<InstanceProtocolTestCase>& info) {
      return info.param.name;
    });

// The service rejects the ring buffer, so the endpoint detaches the reader.
// The endpoint keeps the rejected arbiter, and does not attach again or fall
// back to v1.
TEST_F(RingBufferTransportIntegrationTest, RejectionStopsV2WithoutFallback) {
  // Attach the service's one ring buffer for this producer first, so the
  // attach request from InitializeV2RingBuffer() gets a rejection.
  Attach();
  auto setups = Start(RingBufferConfig("perfetto.test"), 1);
  ASSERT_EQ(setups.size(), 1u);
  const auto target = static_cast<BufferID>(setups[0].target_buffer());

  producer_endpoint_->InitializeV2RingBuffer({});
  auto* arbiter = ring_buffer_arbiter();
  ASSERT_TRUE(arbiter);
  // A writer can publish before the reply arrives.
  auto early_writer = producer_endpoint_->CreateTraceWriterV2(
      target, BufferExhaustedPolicy::kDrop);
  EXPECT_NE(early_writer->writer_id(), 0u);
  early_writer->NewTracePacket()->set_for_testing()->set_str("early");
  Sync();
  EXPECT_TRUE(arbiter->IsReaderDetached());

  // A later instance does not attach again.
  // Its setup and a repeated InitializeV2RingBuffer() keep the rejected
  // arbiter.
  protos::gen::GetAsyncCommandResponse command;
  auto* setup = command.mutable_setup_data_source();
  setup->set_new_instance_id(100);
  setup->mutable_config()->set_target_buffer(target);
  setup->mutable_config()->set_supports_tracing_v2(true);
  setup->mutable_config()
      ->mutable_experimental_tracing_v2()
      ->set_use_v2_probability_percent(100);
  EXPECT_CALL(producer_, SetupDataSource(100, _));
  test::ProducerIPCClientTestPeer::OnServiceRequest(client(), command);
  producer_endpoint_->InitializeV2RingBuffer({});
  EXPECT_EQ(ring_buffer_arbiter(), arbiter);

  // This writer keeps the rejected mapping.
  // The service never reads it, so its packets never reach the trace.
  early_writer->NewTracePacket()->set_for_testing()->set_str("after rejection");
  // New writers of the instance are NullTraceWriters, with no v1 fallback.
  auto writer = producer_endpoint_->CreateTraceWriterV2(
      target, BufferExhaustedPolicy::kDrop);
  EXPECT_EQ(writer->writer_id(), 0u);
  writer->NewTracePacket()->set_for_testing()->set_str("no fallback");

  // The connection stays up, and v1 writers still work.
  auto legacy = producer_endpoint_->CreateTraceWriter(
      target, BufferExhaustedPolicy::kDrop);
  legacy->NewTracePacket()->set_for_testing()->set_str("legacy");
  auto committed = task_runner_->CreateCheckpoint("legacy_after_rejection");
  legacy->Flush(committed);
  task_runner_->RunUntilCheckpoint("legacy_after_rejection");
  auto packets = Read();
  ASSERT_EQ(packets.size(), 1u);
  EXPECT_EQ(packets[0].for_testing().str(), "legacy");
  EXPECT_EQ(protocol_abi_versions(), kProtocolAbiV1 | kProtocolAbiV2);
}

// Disconnect detaches the arbiter.
// The endpoint keeps the arbiter and the common mask, because writer threads
// can still use them.
TEST_F(RingBufferTransportIntegrationTest, DisconnectKeepsDetachedArbiter) {
  auto setups = Start(RingBufferConfig("perfetto.test"), 1);
  ASSERT_EQ(setups.size(), 1u);
  const auto target = static_cast<BufferID>(setups[0].target_buffer());
  producer_endpoint_->InitializeV2RingBuffer({});
  auto* arbiter = ring_buffer_arbiter();
  ASSERT_TRUE(arbiter);
  auto writer = producer_endpoint_->CreateTraceWriterV2(
      target, BufferExhaustedPolicy::kDrop);
  ASSERT_NE(writer->writer_id(), 0u);
  Sync();
  ASSERT_FALSE(arbiter->IsReaderDetached());

  EXPECT_CALL(producer_, OnDisconnect());
  producer_endpoint_->Disconnect();
  EXPECT_EQ(ring_buffer_arbiter(), arbiter);
  EXPECT_TRUE(arbiter->IsReaderDetached());
  EXPECT_EQ(protocol_abi_versions(), kProtocolAbiV1 | kProtocolAbiV2);

  // New v2 writers discard their packets.
  // The existing writer keeps its mapping, and its drain requests do nothing.
  EXPECT_EQ(producer_endpoint_
                ->CreateTraceWriterV2(target, BufferExhaustedPolicy::kDrop)
                ->writer_id(),
            0u);
  writer->NewTracePacket()->set_for_testing()->set_str("after disconnect");
  writer->Flush();
  task_runner_->RunUntilIdle();

  // A later call does not replace the arbiter that the writer uses.
  producer_endpoint_->InitializeV2RingBuffer({});
  EXPECT_EQ(ring_buffer_arbiter(), arbiter);
  writer.reset();
  producer_endpoint_.reset();
}

// The endpoint can go away before the attach reply arrives.
// Destruction of the IPC port then rejects the pending reply.
// The reply callback holds a weak pointer to the arbiter, which the endpoint
// destroyed first.
TEST_F(RingBufferTransportIntegrationTest, DestroyEndpointWithPendingAttach) {
  Start(RingBufferConfig("perfetto.test"), 1);
  producer_endpoint_->InitializeV2RingBuffer({});
  ASSERT_TRUE(ring_buffer_arbiter());
  producer_endpoint_.reset();
  task_runner_->RunUntilIdle();
}

#if defined(GTEST_HAS_DEATH_TEST)
// An allocation failure stays recorded for the connection.
// Later calls do not retry, and v2 writers discard their packets without a
// v1 fallback.
// The child process has no free file descriptors, so memfd_create() fails.
TEST_F(RingBufferTransportIntegrationTest, AllocationFailureIsNotRetried) {
  auto setups = Start(RingBufferConfig("perfetto.test"), 1);
  ASSERT_EQ(setups.size(), 1u);
  const auto target = static_cast<BufferID>(setups[0].target_buffer());
  ASSERT_EXIT(
      {
        struct rlimit limit = {};
        if (getrlimit(RLIMIT_NOFILE, &limit) != 0)
          _exit(2);
        const struct rlimit saved_limit = limit;
        limit.rlim_cur = 0;
        if (setrlimit(RLIMIT_NOFILE, &limit) != 0)
          _exit(3);
        producer_endpoint_->InitializeV2RingBuffer({});
        if (setrlimit(RLIMIT_NOFILE, &saved_limit) != 0)
          _exit(4);
        if (!ring_buffer_initialization_attempted() || ring_buffer_arbiter())
          _exit(5);

        // Allocation can succeed now, but the endpoint does not try again.
        producer_endpoint_->InitializeV2RingBuffer({});
        if (ring_buffer_arbiter())
          _exit(6);
        // A v1 writer would have a nonzero ID.
        auto writer = producer_endpoint_->CreateTraceWriterV2(
            target, BufferExhaustedPolicy::kDrop);
        if (writer->writer_id() != 0)
          _exit(7);
        _exit(0);
      },
      ::testing::ExitedWithCode(0), "");
}
#endif  // defined(GTEST_HAS_DEATH_TEST)

// A v2 packet that the producer published before its stop ack reaches the
// trace.
// Neither the writer nor the endpoint asks for a drain, because the service
// drains the ring buffer when tracing stops.
TEST_F(RingBufferTransportIntegrationTest, StopReadsUnflushedRingBufferData) {
  DataSourceDescriptor descriptor;
  descriptor.set_name("perfetto.notifies_on_stop");
  descriptor.set_will_notify_on_stop(true);
  producer_endpoint_->RegisterDataSource(descriptor);

  DataSourceInstanceID instance = 0;
  BufferID target = 0;
  auto started = task_runner_->CreateCheckpoint("stop_instance_started");
  EXPECT_CALL(producer_, OnTracingSetup());
  EXPECT_CALL(producer_, SetupDataSource(_, _))
      .WillOnce([&](DataSourceInstanceID id, const DataSourceConfig& setup) {
        instance = id;
        target = static_cast<BufferID>(setup.target_buffer());
      });
  EXPECT_CALL(producer_, StartDataSource(_, _)).WillOnce(started);
  consumer_endpoint_->EnableTracing(RingBufferConfig(descriptor.name()));
  task_runner_->RunUntilCheckpoint("stop_instance_started");

  // The service drains once when it accepts the ring buffer.
  // After this round trip, the attach and that drain are done.
  producer_endpoint_->InitializeV2RingBuffer({});
  Sync();

  // One small packet stays below the drain threshold.
  // The writer stays alive until the end, so its destructor does not flush.
  auto writer = producer_endpoint_->CreateTraceWriterV2(
      target, BufferExhaustedPolicy::kDrop);
  ASSERT_NE(writer->writer_id(), 0u);
  writer->NewTracePacket()->set_for_testing()->set_str("before stop");

  auto stopped = task_runner_->CreateCheckpoint("stop_done");
  EXPECT_CALL(producer_, StopDataSource(instance)).WillOnce([&] {
    producer_endpoint_->NotifyDataSourceStopped(instance);
  });
  EXPECT_CALL(consumer_, OnTracingDisabled(_)).WillOnce(stopped);
  consumer_endpoint_->DisableTracing();
  task_runner_->RunUntilCheckpoint("stop_done");

  auto packets = Read();
  ASSERT_EQ(packets.size(), 1u);
  EXPECT_EQ(packets[0].for_testing().str(), "before stop");
  writer.reset();
}

// Over IPC, TraceConfig.producers{experimental_shared_ring_buffer_size_kb}
// overrides shm_size_kb for the v2 ring buffer without changing the v1 SMB,
// and v2 falls back to shm_size_kb when the experimental field is unset.
TEST_F(RingBufferTransportIntegrationTest,
       RingBufferSizeFollowsProducerConfig) {
  constexpr size_t kHeader = sizeof(tracing_v2::RingBufferHeader);
  constexpr size_t kKiB = 1024;
  struct Case {
    const char* name;
    size_t hint_bytes;
    uint32_t shm_size_kb;
    uint32_t experimental_v2_size_kb;
    size_t expected_v1_smb_bytes;
    size_t expected_v2_chunk_budget_bytes;
  };
  const Case cases[] = {
      {"NeitherUsesDefault", 0, 0, 0, 256 * kKiB, 256 * kKiB},
      {"OldOnlyOverridesHint", 1024 * kKiB, 512, 0, 512 * kKiB, 512 * kKiB},
      {"ExperimentalOnlyOverridesHint", 1024 * kKiB, 0, 512, 1024 * kKiB,
       512 * kKiB},
      {"BothSetExperimentalWins", 0, 1024, 512, 1024 * kKiB, 512 * kKiB},
  };

  for (const Case& c : cases) {
    SCOPED_TRACE(c.name);
    MockProducer custom_producer;
    const std::string producer_name =
        std::string("perfetto.ipc_size_") + c.name;
    auto connected =
        task_runner_->CreateCheckpoint(std::string("connected_") + c.name);
    EXPECT_CALL(custom_producer, OnConnect()).WillOnce(connected);
    auto endpoint = ProducerIPCClient::Connect(
        kProducerSock.name(), &custom_producer, producer_name,
        task_runner_.get(), GetProducerSMBScrapingMode(), c.hint_bytes);
    task_runner_->RunUntilCheckpoint(std::string("connected_") + c.name);

    const std::string ds_name = std::string("perfetto.ipc_ds_") + c.name;
    DataSourceDescriptor descriptor;
    descriptor.set_name(ds_name);
    endpoint->RegisterDataSource(descriptor);

    TraceConfig config = RingBufferConfig(ds_name);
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
    auto started =
        task_runner_->CreateCheckpoint(std::string("started_") + c.name);
    EXPECT_CALL(custom_producer, OnTracingSetup());
    EXPECT_CALL(custom_producer, SetupDataSource(_, _))
        .WillOnce([&](DataSourceInstanceID, const DataSourceConfig& setup) {
          setup_config = setup;
        });
    EXPECT_CALL(custom_producer, StartDataSource(_, _)).WillOnce(started);
    consumer_endpoint_->EnableTracing(config);
    task_runner_->RunUntilCheckpoint(std::string("started_") + c.name);
    ASSERT_NE(setup_config.target_buffer(), 0u);
    EXPECT_EQ(endpoint->shared_memory()->size(), c.expected_v1_smb_bytes);

    endpoint->InitializeV2RingBuffer(setup_config);
    auto* ipc_client = static_cast<ProducerIPCClientImpl*>(endpoint.get());
    auto* arbiter =
        test::ProducerIPCClientTestPeer::ring_buffer_arbiter(ipc_client);
    ASSERT_TRUE(arbiter);
    EXPECT_EQ(arbiter->memory()->size(),
              kHeader + c.expected_v2_chunk_budget_bytes);

    auto writer = endpoint->CreateTraceWriterV2(
        static_cast<BufferID>(setup_config.target_buffer()),
        BufferExhaustedPolicy::kDrop);
    ASSERT_NE(writer->writer_id(), 0u);
    writer->NewTracePacket()->set_for_testing()->set_str(c.name);
    auto flushed =
        task_runner_->CreateCheckpoint(std::string("flushed_") + c.name);
    writer->Flush(flushed);
    task_runner_->RunUntilCheckpoint(std::string("flushed_") + c.name);

    auto synced =
        task_runner_->CreateCheckpoint(std::string("synced_") + c.name);
    endpoint->Sync(synced);
    task_runner_->RunUntilCheckpoint(std::string("synced_") + c.name);
    EXPECT_FALSE(arbiter->IsReaderDetached());

    auto packets = Read();
    ASSERT_EQ(packets.size(), 1u);
    EXPECT_EQ(packets[0].for_testing().str(), c.name);

    writer.reset();
    auto ds_stopped =
        task_runner_->CreateCheckpoint(std::string("ds_stopped_") + c.name);
    auto disabled =
        task_runner_->CreateCheckpoint(std::string("disabled_") + c.name);
    EXPECT_CALL(custom_producer, StopDataSource(_)).WillOnce(ds_stopped);
    EXPECT_CALL(consumer_, OnTracingDisabled(_)).WillOnce(disabled);
    consumer_endpoint_->DisableTracing();
    task_runner_->RunUntilCheckpoint(std::string("ds_stopped_") + c.name);
    task_runner_->RunUntilCheckpoint(std::string("disabled_") + c.name);
    consumer_endpoint_->FreeBuffers();
    endpoint.reset();
    task_runner_->RunUntilIdle();
  }
}

// Over IPC, a v2 ring buffer honors TraceConfig.producers sizing even when an
// earlier v1-only session already allocated the connection's v1 SMB at the
// default size.
TEST_F(RingBufferTransportIntegrationTest,
       RingBufferSizeAppliesAfterV1Session) {
  // Session 1 uses v1 only with no producer config, fixing the v1 SMB at 256
  // KiB.
  TraceConfig v1_config;
  v1_config.add_buffers()->set_size_kb(64);
  v1_config.add_data_sources()->mutable_config()->set_name("perfetto.test");
  auto v1_started = task_runner_->CreateCheckpoint("v1_started");
  EXPECT_CALL(producer_, OnTracingSetup());
  EXPECT_CALL(producer_, SetupDataSource(_, _));
  EXPECT_CALL(producer_, StartDataSource(_, _)).WillOnce(v1_started);
  consumer_endpoint_->EnableTracing(v1_config);
  task_runner_->RunUntilCheckpoint("v1_started");
  ASSERT_EQ(producer_endpoint_->shared_memory()->size(),
            TracingService::kDefaultShmSize);

  auto v1_ds_stopped = task_runner_->CreateCheckpoint("v1_ds_stopped");
  auto v1_disabled = task_runner_->CreateCheckpoint("v1_disabled");
  EXPECT_CALL(producer_, StopDataSource(_)).WillOnce(v1_ds_stopped);
  EXPECT_CALL(consumer_, OnTracingDisabled(_)).WillOnce(v1_disabled);
  consumer_endpoint_->DisableTracing();
  task_runner_->RunUntilCheckpoint("v1_ds_stopped");
  task_runner_->RunUntilCheckpoint("v1_disabled");
  consumer_endpoint_->FreeBuffers();

  // Session 2 selects v2 with a 512 KiB override for this producer.
  TraceConfig v2_config = RingBufferConfig("perfetto.test");
  auto* producer_cfg = v2_config.add_producers();
  producer_cfg->set_producer_name("perfetto.mock_producer");
  producer_cfg->set_experimental_shared_ring_buffer_size_kb(512);
  DataSourceConfig setup_config;
  auto v2_started = task_runner_->CreateCheckpoint("v2_started");
  EXPECT_CALL(producer_, SetupDataSource(_, _))
      .WillOnce([&](DataSourceInstanceID, const DataSourceConfig& setup) {
        setup_config = setup;
      });
  EXPECT_CALL(producer_, StartDataSource(_, _)).WillOnce(v2_started);
  consumer_endpoint_->EnableTracing(v2_config);
  task_runner_->RunUntilCheckpoint("v2_started");

  EXPECT_EQ(producer_endpoint_->shared_memory()->size(),
            TracingService::kDefaultShmSize);
  producer_endpoint_->InitializeV2RingBuffer(setup_config);
  auto* arbiter = ring_buffer_arbiter();
  ASSERT_TRUE(arbiter);
  EXPECT_EQ(arbiter->memory()->size(),
            sizeof(tracing_v2::RingBufferHeader) + 512 * 1024);

  auto writer = producer_endpoint_->CreateTraceWriterV2(
      static_cast<BufferID>(setup_config.target_buffer()),
      BufferExhaustedPolicy::kDrop);
  ASSERT_NE(writer->writer_id(), 0u);
  writer->NewTracePacket()->set_for_testing()->set_str("after_v1");
  auto flushed = task_runner_->CreateCheckpoint("after_v1_flushed");
  writer->Flush(flushed);
  task_runner_->RunUntilCheckpoint("after_v1_flushed");
  Sync();
  EXPECT_FALSE(arbiter->IsReaderDetached());

  auto packets = Read();
  ASSERT_EQ(packets.size(), 1u);
  EXPECT_EQ(packets[0].for_testing().str(), "after_v1");

  writer.reset();
  auto v2_ds_stopped = task_runner_->CreateCheckpoint("v2_ds_stopped");
  auto v2_disabled = task_runner_->CreateCheckpoint("v2_disabled");
  EXPECT_CALL(producer_, StopDataSource(_)).WillOnce(v2_ds_stopped);
  EXPECT_CALL(consumer_, OnTracingDisabled(_)).WillOnce(v2_disabled);
  consumer_endpoint_->DisableTracing();
  task_runner_->RunUntilCheckpoint("v2_ds_stopped");
  task_runner_->RunUntilCheckpoint("v2_disabled");
}

TEST_F(RingBufferTransportIntegrationTest, WriterLossStaysAtItsDestination) {
  TraceConfig config;
  for (uint32_t i = 0; i < 2; ++i) {
    auto* buffer = config.add_buffers();
    buffer->set_size_kb(64);
    buffer->set_experimental_mode(TraceConfig::BufferConfig::TRACE_BUFFER_V2);
    auto* source = config.add_data_sources()->mutable_config();
    source->set_name("perfetto.test");
    source->set_target_buffer(i);
  }
  auto setups = Start(config, 2);
  ASSERT_EQ(setups.size(), 2u);
  Attach();
  auto first = tracing_v2::test::MakeWriter(
      ring_buffer_->arbiter(), 1,
      static_cast<BufferID>(setups[0].target_buffer()));
  auto second = tracing_v2::test::MakeWriter(
      ring_buffer_->arbiter(), 2,
      static_cast<BufferID>(setups[1].target_buffer()));
  ASSERT_TRUE(tracing_v2::test::WriteFragment(
      &first, Packet("partial").substr(0, 3), false, true));
  ASSERT_TRUE(tracing_v2::test::WriteFragment(&second, Packet("other-before")));
  first.FinishCurrentChunk();
  second.FinishCurrentChunk();
  Drain();
  // A dropping writer marks its next chunk and counts the packet in the header.
  first.RecordDataLoss();
  ring_buffer_->get()->AddDroppedPackets(1);
  ASSERT_TRUE(tracing_v2::test::WriteFragment(&first, Packet("discarded")));
  first.FinishCurrentChunk();
  Drain();
  ASSERT_TRUE(tracing_v2::test::WriteFragment(&first, Packet("recovered")));
  ASSERT_TRUE(tracing_v2::test::WriteFragment(&second, Packet("other-after")));
  first.FinishCurrentChunk();
  second.FinishCurrentChunk();
  Drain();
  std::vector<protos::gen::ExperimentalTracingV2ProducerStats> producer_stats;
  auto packets = Read(&producer_stats);
  ASSERT_EQ(packets.size(), 3u);
  for (const auto& packet : packets) {
    if (packet.for_testing().str() == "recovered")
      EXPECT_TRUE(packet.previous_packet_dropped());
    else if (packet.for_testing().str() == "other-after")
      EXPECT_FALSE(packet.previous_packet_dropped());
    else
      EXPECT_EQ(packet.for_testing().str(), "other-before");
  }

  // The service counts the marked chunk and reads the packet count.
  ASSERT_EQ(producer_stats.size(), 1u);
  EXPECT_EQ(producer_stats[0].data_loss_chunks(), 1u);
  EXPECT_EQ(producer_stats[0].writer_dropped_packets(), 1u);
}

TEST_F(RingBufferTransportIntegrationTest,
       RejectsIncompatibleAndForbiddenDestinations) {
  TraceConfig config;
  for (uint32_t i = 0; i < 2; ++i) {
    auto* buffer = config.add_buffers();
    buffer->set_size_kb(64);
    // V2 is the default, so select V1 explicitly.
    if (i == 0)
      buffer->mutable_buffer_type()->mutable_v1();
    else
      buffer->set_experimental_mode(TraceConfig::BufferConfig::TRACE_BUFFER_V2);
    auto* source = config.add_data_sources()->mutable_config();
    source->set_name("perfetto.test");
    source->set_target_buffer(i);
  }
  auto setups = Start(config, 2);
  ASSERT_EQ(setups.size(), 2u);
  EXPECT_FALSE(setups[0].supports_tracing_v2());
  EXPECT_TRUE(setups[1].supports_tracing_v2());
  Attach();

  // The producer is allowed to write to the v1 buffer, but not through the
  // ring buffer. Buffer 0 is not a buffer of this producer.
  const BufferID v1_buffer = static_cast<BufferID>(setups[0].target_buffer());
  const BufferID targets[] = {v1_buffer, 0};
  for (size_t i = 0; i < 2; ++i) {
    auto writer = tracing_v2::test::MakeWriter(
        ring_buffer_->arbiter(), static_cast<WriterID>(i + 1), targets[i]);
    ASSERT_TRUE(tracing_v2::test::WriteFragment(&writer, Packet("rejected")));
  }
  Drain();
  EXPECT_TRUE(Read().empty());
  // The service drops both chunks before any trace buffer sees them.
  EXPECT_EQ(GetTraceStats().chunks_discarded(), 2u);
}

TEST_F(RingBufferTransportIntegrationTest,
       DisconnectRecoversUnnotifiedPublication) {
  TraceConfig config;
  auto* buffer = config.add_buffers();
  buffer->set_size_kb(64);
  buffer->set_experimental_mode(TraceConfig::BufferConfig::TRACE_BUFFER_V2);
  config.add_data_sources()->mutable_config()->set_name("perfetto.test");
  auto setups = Start(config, 1);
  ASSERT_EQ(setups.size(), 1u);
  Attach();
  {
    auto writer = tracing_v2::test::MakeWriter(
        ring_buffer_->arbiter(), 1,
        static_cast<BufferID>(setups[0].target_buffer()));
    ASSERT_TRUE(tracing_v2::test::WriteFragment(&writer, Packet("unnotified")));
  }
  EXPECT_CALL(producer_, OnDisconnect()).Times(1);
  producer_endpoint_->Disconnect();
  producer_endpoint_.reset();
  task_runner_->RunUntilIdle();
  auto packets = Read();
  ASSERT_EQ(packets.size(), 1u);
  EXPECT_EQ(packets[0].for_testing().str(), "unnotified");
}

TEST_F(RingBufferTransportIntegrationTest, CorruptRingBufferKeepsConnection) {
  TraceConfig config;
  auto* buffer = config.add_buffers();
  buffer->set_size_kb(64);
  buffer->set_experimental_mode(TraceConfig::BufferConfig::TRACE_BUFFER_V2);
  config.add_data_sources()->mutable_config()->set_name("perfetto.test");
  auto setups = Start(config, 1);
  ASSERT_EQ(setups.size(), 1u);
  const auto target = static_cast<BufferID>(setups[0].target_buffer());
  Attach();

  auto writer =
      tracing_v2::test::MakeWriter(ring_buffer_->arbiter(), 1, target);
  ASSERT_TRUE(tracing_v2::test::WriteFragment(&writer, Packet("corrupt")));
  writer.FinishCurrentChunk();
  tracing_v2::test::SharedRingBufferInternalsForTest::SetChunkStateWord(
      ring_buffer_->get(), tracing_v2::ChunkIndex::FromIndex(0),
      static_cast<uint32_t>(tracing_v2::ChunkState::kReserved5));
  Drain();

  // The service stops the reader but keeps the connection. Drain() ends with
  // a Sync() round trip, so the connection is still alive here.
  ASSERT_TRUE(tracing_v2::test::WriteFragment(&writer, Packet("ignored")));
  writer.FinishCurrentChunk();
  Drain();
  EXPECT_TRUE(Read().empty());
  EXPECT_EQ(tracing_v2::test::SharedRingBufferInternalsForTest::GetReadPos(
                ring_buffer_->get()),
            0u);

  const TraceStats stats = GetTraceStats();
  ASSERT_EQ(stats.buffer_stats_size(), 1);
  EXPECT_EQ(stats.buffer_stats()[0].abi_violations(), 1u);
}

// Each advertised version is independent. Keep all common versions, and do
// not add v1 to a v2-only offer. An old producer sends 0 and gets v1.
TEST_F(RingBufferTransportIntegrationTest, ServiceReturnsAllCommonVersions) {
  EXPECT_EQ(protocol_abi_versions(), kProtocolAbiV1 | kProtocolAbiV2);

  // Returns the common mask, or nullopt if the service rejects the request.
  auto negotiate = [&](uint32_t offered) -> std::optional<uint32_t> {
    struct Listener : public ipc::ServiceProxy::EventListener {
      std::function<void()> on_connect;
      void OnConnect() override { on_connect(); }
    } listener;
    protos::gen::ProducerPortProxy port(&listener);
    const std::string name = "raw_" + std::to_string(next_checkpoint_++);
    listener.on_connect = task_runner_->CreateCheckpoint(name + "_connected");
    auto ipc_client = ipc::Client::CreateInstance(
        {kProducerSock.name(), /*sock_retry=*/false}, task_runner_.get());
    ipc_client->BindService(port.GetWeakPtr());
    task_runner_->RunUntilCheckpoint(name + "_connected");

    protos::gen::InitializeConnectionRequest req;
    req.set_producer_name(name);
    req.set_supported_protocol_abi_versions(offered);
    std::optional<uint32_t> common;
    auto replied = task_runner_->CreateCheckpoint(name + "_replied");
    ipc::Deferred<protos::gen::InitializeConnectionResponse> reply;
    reply.Bind(
        [&](ipc::AsyncResult<protos::gen::InitializeConnectionResponse> resp) {
          if (resp)
            common = resp->protocol_abi_versions();
          replied();
        });
    port.InitializeConnection(req, std::move(reply));
    task_runner_->RunUntilCheckpoint(name + "_replied");
    return common;
  };
  const uint32_t kV1 = kProtocolAbiV1;
  const uint32_t kV2 = kProtocolAbiV2;
  const uint32_t kUnknown = 1u << 2;
  EXPECT_EQ(negotiate(kV1 | kV2 | kUnknown), kV1 | kV2);
  EXPECT_EQ(negotiate(kV2), kV2);
  EXPECT_EQ(negotiate(kV1), kV1);
  EXPECT_EQ(negotiate(0), kV1);
  EXPECT_EQ(negotiate(kUnknown | kV2), kV2);
  EXPECT_EQ(negotiate(kUnknown), std::nullopt);
}

// A reply must contain only offered versions.
TEST_F(RingBufferTransportIntegrationTest,
       DisconnectsIfServiceReturnsUnknownVersion) {
  auto disconnected = task_runner_->CreateCheckpoint("producer_disconnected");
  EXPECT_CALL(producer_, OnDisconnect()).WillOnce(disconnected);
  test::ProducerIPCClientTestPeer::OnConnectionInitialized(
      client(), kProtocolAbiV1 | kProtocolAbiV2, kProtocolAbiV2 | (1u << 2));
  task_runner_->RunUntilCheckpoint("producer_disconnected");
  producer_endpoint_.reset();
}

TEST_F(RingBufferTransportIntegrationTest,
       DisconnectsIfServiceAddsV1ToV2OnlyOffer) {
  auto disconnected = task_runner_->CreateCheckpoint("producer_disconnected");
  EXPECT_CALL(producer_, OnDisconnect()).WillOnce(disconnected);
  test::ProducerIPCClientTestPeer::OnConnectionInitialized(
      client(), kProtocolAbiV2, kProtocolAbiV1 | kProtocolAbiV2);
  task_runner_->RunUntilCheckpoint("producer_disconnected");
  producer_endpoint_.reset();
}

TEST_F(RingBufferTransportIntegrationTest, V2OnlyOfferRejectsLegacyService) {
  auto disconnected = task_runner_->CreateCheckpoint("producer_disconnected");
  EXPECT_CALL(producer_, OnDisconnect()).WillOnce(disconnected);
  test::ProducerIPCClientTestPeer::OnConnectionInitialized(client(),
                                                           kProtocolAbiV2, 0);
  task_runner_->RunUntilCheckpoint("producer_disconnected");
  producer_endpoint_.reset();
}

TEST_F(RingBufferTransportIntegrationTest, LegacyServicePermitsOnlyV1) {
  EXPECT_CALL(producer_, OnConnect());
  test::ProducerIPCClientTestPeer::OnConnectionInitialized(
      client(), kProtocolAbiV1 | kProtocolAbiV2, 0);
  EXPECT_EQ(protocol_abi_versions(), kProtocolAbiV1);
}

TEST_F(RingBufferTransportIntegrationTest, ClientKeepsOnlyCommonVersions) {
  EXPECT_CALL(producer_, OnConnect());
  test::ProducerIPCClientTestPeer::OnConnectionInitialized(
      client(), kProtocolAbiV1 | kProtocolAbiV2, kProtocolAbiV2);
  EXPECT_EQ(protocol_abi_versions(), kProtocolAbiV2);
}

TEST_F(RingBufferTransportIntegrationTest, ClientAcceptsV2OnlyOffer) {
  EXPECT_CALL(producer_, OnConnect());
  test::ProducerIPCClientTestPeer::OnConnectionInitialized(
      client(), kProtocolAbiV2, kProtocolAbiV2);
  EXPECT_EQ(protocol_abi_versions(), kProtocolAbiV2);
}

TEST_F(RingBufferTransportIntegrationTest, RejectedInitializationDisconnects) {
  auto disconnected = task_runner_->CreateCheckpoint("producer_disconnected");
  EXPECT_CALL(producer_, OnDisconnect()).WillOnce(disconnected);
  test::ProducerIPCClientTestPeer::OnConnectionInitialized(
      client(), kProtocolAbiV2, 0, /*connection_succeeded=*/false);
  task_runner_->RunUntilCheckpoint("producer_disconnected");
  producer_endpoint_.reset();
}

TEST_F(RingBufferTransportIntegrationTest, EarlyPublicationAndDrain) {
  ASSERT_EQ(protocol_abi_versions(), kProtocolAbiV1 | kProtocolAbiV2);
  TraceConfig config;
  auto* buffer = config.add_buffers();
  buffer->set_size_kb(64);
  buffer->set_experimental_mode(TraceConfig::BufferConfig::TRACE_BUFFER_V2);
  config.add_data_sources()->mutable_config()->set_name("perfetto.test");
  BufferID target = 0;
  auto started = task_runner_->CreateCheckpoint("ring_buffer_started");
  EXPECT_CALL(producer_, OnTracingSetup());
  EXPECT_CALL(producer_, SetupDataSource(_, _))
      .WillOnce([&](DataSourceInstanceID, const DataSourceConfig& cfg) {
        EXPECT_TRUE(cfg.supports_tracing_v2());
        target = static_cast<BufferID>(cfg.target_buffer());
      });
  EXPECT_CALL(producer_, StartDataSource(_, _)).WillOnce(started);
  consumer_endpoint_->EnableTracing(config);
  task_runner_->RunUntilCheckpoint("ring_buffer_started");

  tracing_v2::test::SharedRingBufferForTesting ring_buffer(
      /*num_chunks=*/4, /*chunk_size=*/256, &AllocatePosixSharedMemory);
  auto writer = tracing_v2::test::MakeWriter(ring_buffer.arbiter(), 2, target);
  // Field 900 contains TestEvent.str, with the internal bare closing marker.
  ASSERT_TRUE(tracing_v2::test::WriteFragment(&writer,
                                              "\xa3\x38\x0a\x05"
                                              "early\x04"));
  writer.FinishCurrentChunk();
  auto attached = task_runner_->CreateCheckpoint("ring_buffer_attached");
  producer_endpoint_->AttachV2RingBuffer(ring_buffer.arbiter()->memory(),
                                         /*chunk_size_bytes=*/256,
                                         /*drain_occupancy_threshold=*/0,
                                         [attached](bool success) {
                                           EXPECT_TRUE(success);
                                           attached();
                                         });
  task_runner_->RunUntilCheckpoint("ring_buffer_attached");
  EXPECT_EQ(tracing_v2::test::SharedRingBufferInternalsForTest::GetReadPos(
                ring_buffer.get()),
            1u);

  ASSERT_TRUE(tracing_v2::test::WriteFragment(&writer,
                                              "\xa3\x38\x0a\x05"
                                              "later\x04"));
  writer.FinishCurrentChunk();
  auto drained = task_runner_->CreateCheckpoint("ring_buffer_drained");
  producer_endpoint_->DrainV2RingBuffer();
  producer_endpoint_->Sync([&] {
    EXPECT_EQ(tracing_v2::test::SharedRingBufferInternalsForTest::GetReadPos(
                  ring_buffer.get()),
              2u);
    drained();
  });
  task_runner_->RunUntilCheckpoint("ring_buffer_drained");

  // The manual ring buffer writer uses ID 2. The first v1 writer receives ID
  // 1.
  auto legacy = producer_endpoint_->CreateTraceWriter(
      target, BufferExhaustedPolicy::kDrop);
  legacy->NewTracePacket()->set_for_testing()->set_str("legacy");
  auto committed = task_runner_->CreateCheckpoint("legacy_committed");
  legacy->Flush(committed);
  task_runner_->RunUntilCheckpoint("legacy_committed");
  std::vector<std::string> values;
  auto read = task_runner_->CreateCheckpoint("ring_buffer_read");
  EXPECT_CALL(consumer_, OnTracePackets(_, _))
      .WillRepeatedly([&](std::vector<TracePacket>* packets, bool more) {
        for (const auto& encoded : *packets) {
          protos::gen::TracePacket packet;
          ASSERT_TRUE(packet.ParseFromString(encoded.GetRawBytesForTesting()));
          if (packet.has_for_testing())
            values.push_back(packet.for_testing().str());
          if (packet.has_trace_config())
            EXPECT_FALSE(packet.trace_config()
                             .data_sources()[0]
                             .config()
                             .has_supports_tracing_v2());
        }
        if (!more)
          read();
      });
  consumer_endpoint_->ReadBuffers();
  task_runner_->RunUntilCheckpoint("ring_buffer_read");
  EXPECT_THAT(values,
              testing::UnorderedElementsAre("early", "later", "legacy"));
}

TEST_F(RingBufferTransportIntegrationTest,
       RejectsInvalidAndDuplicateRingBuffers) {
  auto attach = [&](size_t size, uint32_t chunk_size, bool accepted,
                    const char* checkpoint) {
    std::shared_ptr<PosixSharedMemory> memory =
        PosixSharedMemory::Create(size).ValueOrDie();
    auto done = task_runner_->CreateCheckpoint(checkpoint);
    producer_endpoint_->AttachV2RingBuffer(memory, chunk_size,
                                           /*drain_occupancy_threshold=*/0,
                                           [=](bool result) {
                                             EXPECT_EQ(result, accepted);
                                             done();
                                           });
    task_runner_->RunUntilCheckpoint(checkpoint);
  };
  // An invalid layout does not persist state on the peer. A second attach with
  // a valid layout can still succeed.
  attach(4096, 256, false, "invalid_layout");
  attach(sizeof(tracing_v2::RingBufferHeader) + 1024, 256, true, "first_valid");
  // The service attaches one ring buffer per producer. A later one is
  // rejected.
  attach(sizeof(tracing_v2::RingBufferHeader) + 1024, 256, false,
         "duplicate_ring_buffer");
  auto synced = task_runner_->CreateCheckpoint("still_connected");
  producer_endpoint_->Sync(synced);
  task_runner_->RunUntilCheckpoint("still_connected");
  EXPECT_EQ(protocol_abi_versions(), kProtocolAbiV1 | kProtocolAbiV2);
}
#endif

TEST_F(TracingIntegrationTest, WithIPCTransport) {
  // Start tracing.
  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4096 * 10);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("perfetto.test");
  ds_config->set_target_buffer(0);
  consumer_endpoint_->EnableTracing(trace_config);

  // At this point, the Producer should be asked to turn its data source on.
  DataSourceInstanceID ds_iid = 0;

  BufferID global_buf_id = 0;
  auto on_create_ds_instance =
      task_runner_->CreateCheckpoint("on_create_ds_instance");
  EXPECT_CALL(producer_, OnTracingSetup());

  // Store the arguments passed to SetupDataSource() and later check that they
  // match the ones passed to StartDataSource().
  DataSourceInstanceID setup_id;
  DataSourceConfig setup_cfg_proto;
  EXPECT_CALL(producer_, SetupDataSource(_, _))
      .WillOnce([&setup_id, &setup_cfg_proto](DataSourceInstanceID id,
                                              const DataSourceConfig& cfg) {
        setup_id = id;
        setup_cfg_proto = cfg;
      });
  EXPECT_CALL(producer_, StartDataSource(_, _))
      .WillOnce([on_create_ds_instance, &ds_iid, &global_buf_id, &setup_id,
                 &setup_cfg_proto](DataSourceInstanceID id,
                                   const DataSourceConfig& cfg) {
        // id and config should match the ones passed to SetupDataSource.
        ASSERT_EQ(id, setup_id);
        ASSERT_EQ(setup_cfg_proto, cfg);
        ASSERT_NE(0u, id);
        ds_iid = id;
        ASSERT_EQ("perfetto.test", cfg.name());
        global_buf_id = static_cast<BufferID>(cfg.target_buffer());
        ASSERT_NE(0u, global_buf_id);
        ASSERT_LE(global_buf_id, std::numeric_limits<BufferID>::max());
        on_create_ds_instance();
      });
  task_runner_->RunUntilCheckpoint("on_create_ds_instance");

  // Now let the data source fill some pages within the same task.
  // Doing so should accumulate a bunch of chunks that will be notified by the
  // a future task in one batch.
  std::unique_ptr<TraceWriter> writer = producer_endpoint_->CreateTraceWriter(
      global_buf_id, BufferExhaustedPolicy::kStall);
  ASSERT_TRUE(writer);

  const size_t kNumPackets = 10;
  for (size_t i = 0; i < kNumPackets; i++) {
    char buf[16];
    base::SprintfTrunc(buf, sizeof(buf), "evt_%zu", i);
    writer->NewTracePacket()->set_for_testing()->set_str(buf, strlen(buf));
  }

  // Allow the service to see the CommitData() before reading back.
  auto on_data_committed = task_runner_->CreateCheckpoint("on_data_committed");
  writer->Flush(on_data_committed);
  task_runner_->RunUntilCheckpoint("on_data_committed");

  // Read the log buffer.
  consumer_endpoint_->ReadBuffers();
  size_t num_pack_rx = 0;
  bool saw_clock_snapshot = false;
  bool saw_trace_config = false;
  bool saw_trace_stats = false;
  auto all_packets_rx = task_runner_->CreateCheckpoint("all_packets_rx");
  EXPECT_CALL(consumer_, OnTracePackets(_, _))
      .WillRepeatedly([&num_pack_rx, all_packets_rx, &trace_config,
                       &saw_clock_snapshot, &saw_trace_config,
                       &saw_trace_stats](std::vector<TracePacket>* packets,
                                         bool has_more) {
#if PERFETTO_BUILDFLAG(PERFETTO_OS_APPLE)
        const int kExpectedMinNumberOfClocks = 1;
#elif PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
        const int kExpectedMinNumberOfClocks = 2;
#else
        const int kExpectedMinNumberOfClocks = 6;
#endif

        for (auto& encoded_packet : *packets) {
          protos::gen::TracePacket packet;
          ASSERT_TRUE(
              packet.ParseFromString(encoded_packet.GetRawBytesForTesting()));
          if (packet.has_for_testing()) {
            char buf[8];
            base::SprintfTrunc(buf, sizeof(buf), "evt_%zu", num_pack_rx++);
            EXPECT_EQ(std::string(buf), packet.for_testing().str());
          } else if (packet.has_clock_snapshot()) {
            EXPECT_GE(packet.clock_snapshot().clocks_size(),
                      kExpectedMinNumberOfClocks);
            saw_clock_snapshot = true;
          } else if (packet.has_trace_config()) {
            EXPECT_EQ(packet.trace_config(), trace_config);
            saw_trace_config = true;
          } else if (packet.has_trace_stats()) {
            saw_trace_stats = true;
            CheckTraceStats(packet);
          }
        }
        if (!has_more)
          all_packets_rx();
      });
  task_runner_->RunUntilCheckpoint("all_packets_rx");
  ASSERT_EQ(kNumPackets, num_pack_rx);
  EXPECT_TRUE(saw_clock_snapshot);
  EXPECT_TRUE(saw_trace_config);
  EXPECT_TRUE(saw_trace_stats);

  // Disable tracing.
  consumer_endpoint_->DisableTracing();

  auto on_tracing_disabled =
      task_runner_->CreateCheckpoint("on_tracing_disabled");
  EXPECT_CALL(producer_, StopDataSource(_));
  EXPECT_CALL(consumer_, OnTracingDisabled(_)).WillOnce(on_tracing_disabled);
  task_runner_->RunUntilCheckpoint("on_tracing_disabled");
}

// Regression test for b/172950370.
TEST_F(TracingIntegrationTest, ValidErrorOnDisconnection) {
  // Start tracing.
  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4096 * 10);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("perfetto.test");
  consumer_endpoint_->EnableTracing(trace_config);

  auto on_create_ds_instance =
      task_runner_->CreateCheckpoint("on_create_ds_instance");
  EXPECT_CALL(producer_, OnTracingSetup());

  // Store the arguments passed to SetupDataSource() and later check that they
  // match the ones passed to StartDataSource().
  EXPECT_CALL(producer_, SetupDataSource(_, _));
  EXPECT_CALL(producer_, StartDataSource(_, _)).WillOnce(on_create_ds_instance);
  task_runner_->RunUntilCheckpoint("on_create_ds_instance");

  EXPECT_CALL(consumer_, OnTracingDisabled(_))
      .WillOnce([](const std::string& err) {
        EXPECT_THAT(err,
                    testing::HasSubstr("EnableTracing IPC request rejected"));
      });

  // TearDown() will destroy the service via svc_.reset(). That will drop the
  // connection and trigger the EXPECT_CALL(OnTracingDisabled) above.
}

#if !PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
TEST_F(TracingIntegrationTest, WriteIntoFile) {
  // Start tracing.
  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4096 * 10);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("perfetto.test");
  ds_config->set_target_buffer(0);
  trace_config.set_write_into_file(true);
  base::TempFile tmp_file =
      base::TempFile::Create(base::TempFile::LinkMode::kUnlinked).ValueOrDie();
  consumer_endpoint_->EnableTracing(trace_config,
                                    base::ScopedFile(dup(tmp_file.fd())));

  // At this point, the producer_ should be asked to turn its data source on.
  BufferID global_buf_id = 0;
  auto on_create_ds_instance =
      task_runner_->CreateCheckpoint("on_create_ds_instance");
  EXPECT_CALL(producer_, OnTracingSetup());
  EXPECT_CALL(producer_, SetupDataSource(_, _));
  EXPECT_CALL(producer_, StartDataSource(_, _))
      .WillOnce([on_create_ds_instance, &global_buf_id](
                    DataSourceInstanceID, const DataSourceConfig& cfg) {
        global_buf_id = static_cast<BufferID>(cfg.target_buffer());
        on_create_ds_instance();
      });
  task_runner_->RunUntilCheckpoint("on_create_ds_instance");

  std::unique_ptr<TraceWriter> writer = producer_endpoint_->CreateTraceWriter(
      global_buf_id, BufferExhaustedPolicy::kStall);
  ASSERT_TRUE(writer);

  const size_t kNumPackets = 10;
  for (size_t i = 0; i < kNumPackets; i++) {
    char buf[16];
    base::SprintfTrunc(buf, sizeof(buf), "evt_%zu", i);
    writer->NewTracePacket()->set_for_testing()->set_str(buf, strlen(buf));
  }
  auto on_data_committed = task_runner_->CreateCheckpoint("on_data_committed");
  writer->Flush(on_data_committed);
  task_runner_->RunUntilCheckpoint("on_data_committed");

  // Will disable tracing and will force the buffers to be written into the
  // file before destroying them.
  consumer_endpoint_->FreeBuffers();

  auto on_tracing_disabled =
      task_runner_->CreateCheckpoint("on_tracing_disabled");
  EXPECT_CALL(producer_, StopDataSource(_));
  EXPECT_CALL(consumer_, OnTracingDisabled(_)).WillOnce(on_tracing_disabled);
  task_runner_->RunUntilCheckpoint("on_tracing_disabled");

  // Check that |tmp_file| contains a valid trace.proto message.
  ASSERT_EQ(0, lseek(tmp_file.fd(), 0, SEEK_SET));
  std::string trace_contents;
  ASSERT_TRUE(base::ReadFileDescriptor(tmp_file.fd(), &trace_contents));
  protos::gen::Trace tmp_trace;
  ASSERT_TRUE(tmp_trace.ParseFromString(trace_contents));
  size_t num_test_packet = 0;
  size_t num_clock_snapshot_packet = 0;
  size_t num_system_info_packet = 0;
  bool saw_trace_stats = false;
  for (int i = 0; i < tmp_trace.packet_size(); i++) {
    const auto& packet = tmp_trace.packet()[static_cast<size_t>(i)];
    if (packet.has_for_testing()) {
      ASSERT_EQ("evt_" + std::to_string(num_test_packet++),
                packet.for_testing().str());
    } else if (packet.has_trace_stats()) {
      saw_trace_stats = true;
      CheckTraceStats(packet);
    } else if (packet.has_clock_snapshot()) {
      num_clock_snapshot_packet++;
    } else if (packet.has_system_info()) {
      num_system_info_packet++;
    }
  }
  ASSERT_TRUE(saw_trace_stats);
  ASSERT_GT(num_clock_snapshot_packet, 0u);
  ASSERT_GT(num_system_info_packet, 0u);
}
#endif

class TracingIntegrationTestWithSMBScrapingProducer
    : public TracingIntegrationTest {
 public:
  TracingService::ProducerSMBScrapingMode GetProducerSMBScrapingMode()
      override {
    return TracingService::ProducerSMBScrapingMode::kEnabled;
  }
};

TEST_F(TracingIntegrationTestWithSMBScrapingProducer, ScrapeOnFlush) {
  // Start tracing.
  TraceConfig trace_config;
  trace_config.add_buffers()->set_size_kb(4096 * 10);
  auto* ds_config = trace_config.add_data_sources()->mutable_config();
  ds_config->set_name("perfetto.test");
  ds_config->set_target_buffer(0);
  consumer_endpoint_->EnableTracing(trace_config);

  // At this point, the Producer should be asked to turn its data source on.

  BufferID global_buf_id = 0;
  auto on_create_ds_instance =
      task_runner_->CreateCheckpoint("on_create_ds_instance");
  EXPECT_CALL(producer_, OnTracingSetup());

  EXPECT_CALL(producer_, SetupDataSource(_, _));
  EXPECT_CALL(producer_, StartDataSource(_, _))
      .WillOnce([on_create_ds_instance, &global_buf_id](
                    DataSourceInstanceID, const DataSourceConfig& cfg) {
        global_buf_id = static_cast<BufferID>(cfg.target_buffer());
        on_create_ds_instance();
      });
  task_runner_->RunUntilCheckpoint("on_create_ds_instance");

  // Create writer, which will post a task to register the writer with the
  // service.
  std::unique_ptr<TraceWriter> writer = producer_endpoint_->CreateTraceWriter(
      global_buf_id, BufferExhaustedPolicy::kStall);
  ASSERT_TRUE(writer);

  // Wait for the writer to be registered.
  task_runner_->RunUntilIdle();

  // Write a few trace packets.
  writer->NewTracePacket()->set_for_testing()->set_str("payload1");
  writer->NewTracePacket()->set_for_testing()->set_str("payload2");
  writer->NewTracePacket()->set_for_testing()->set_str("payload3");

  // Ask the service to flush, but don't flush our trace writer. This should
  // cause our uncommitted SMB chunk to be scraped.
  auto on_flush_complete = task_runner_->CreateCheckpoint("on_flush_complete");
  FlushFlags flush_flags(FlushFlags::Initiator::kConsumerSdk,
                         FlushFlags::Reason::kExplicit);
  consumer_endpoint_->Flush(
      5000,
      [on_flush_complete](bool success) {
        EXPECT_TRUE(success);
        on_flush_complete();
      },
      flush_flags);
  EXPECT_CALL(producer_, Flush(_, _, _, flush_flags))
      .WillOnce([this](FlushRequestID flush_req_id, const DataSourceInstanceID*,
                       size_t, FlushFlags) {
        producer_endpoint_->NotifyFlushComplete(flush_req_id);
      });
  task_runner_->RunUntilCheckpoint("on_flush_complete");

  // Read the log buffer. We should see all the packets.
  consumer_endpoint_->ReadBuffers();

  size_t num_test_pack_rx = 0;
  auto all_packets_rx = task_runner_->CreateCheckpoint("all_packets_rx");
  EXPECT_CALL(consumer_, OnTracePackets(_, _))
      .WillRepeatedly([&num_test_pack_rx, all_packets_rx](
                          std::vector<TracePacket>* packets, bool has_more) {
        for (auto& encoded_packet : *packets) {
          protos::gen::TracePacket packet;
          ASSERT_TRUE(
              packet.ParseFromString(encoded_packet.GetRawBytesForTesting()));
          if (packet.has_for_testing()) {
            num_test_pack_rx++;
          }
        }
        if (!has_more)
          all_packets_rx();
      });
  task_runner_->RunUntilCheckpoint("all_packets_rx");
  ASSERT_EQ(3u, num_test_pack_rx);

  // Disable tracing.
  consumer_endpoint_->DisableTracing();

  auto on_tracing_disabled =
      task_runner_->CreateCheckpoint("on_tracing_disabled");
  auto on_stop_ds = task_runner_->CreateCheckpoint("on_stop_ds");
  EXPECT_CALL(producer_, StopDataSource(_)).WillOnce(on_stop_ds);
  EXPECT_CALL(consumer_, OnTracingDisabled(_)).WillOnce(on_tracing_disabled);
  task_runner_->RunUntilCheckpoint("on_stop_ds");
  task_runner_->RunUntilCheckpoint("on_tracing_disabled");
}

// TODO(primiano): add tests to cover:
// - unknown fields preserved end-to-end.
// - >1 data source.
// - >1 data consumer sharing the same data source, with different TraceBuffers.
// - >1 consumer with > 1 buffer each.
// - Consumer disconnecting in the middle of a ReadBuffers() call.
// - Multiple calls to DisableTracing.
// - Out of order Enable/Disable/FreeBuffers calls.
// - DisableTracing does actually freeze the buffers.

}  // namespace perfetto
