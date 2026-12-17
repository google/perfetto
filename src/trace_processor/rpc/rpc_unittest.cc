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

#include "src/trace_processor/rpc/rpc.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "perfetto/base/thread_utils.h"
#include "perfetto/ext/base/thread_task_runner.h"
#include "perfetto/ext/base/waitable_event.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "test/gtest_and_gmock.h"

#include "protos/perfetto/trace_processor/trace_processor.pbzero.h"

namespace perfetto::trace_processor {
namespace {

using ::testing::HasSubstr;
using RpcProto = protos::pbzero::TraceProcessorRpc;

// Collects everything a Stream sends back, and whether it was disconnected.
class ResponseSink {
 public:
  Rpc::RpcResponseFunction Fn() {
    return [this](const void* data, uint32_t len) {
      if (data == nullptr) {
        disconnected = true;
        return;
      }
      auto* p = static_cast<const uint8_t*>(data);
      bytes.insert(bytes.end(), p, p + len);
    };
  }

  // The responses concatenated, for substring assertions on error strings.
  std::string AsString() const {
    return std::string(reinterpret_cast<const char*>(bytes.data()),
                       bytes.size());
  }

  std::vector<uint8_t> bytes;
  bool disconnected = false;
};

// A TraceProcessorRpc{seq, request} framed as a TraceProcessorRpcStream.msg.
std::vector<uint8_t> RpcMessage(int64_t seq, RpcProto::TraceProcessorMethod m) {
  protozero::HeapBuffered<protos::pbzero::TraceProcessorRpcStream> stream;
  auto* msg = stream->add_msg();
  msg->set_seq(seq);
  msg->set_request(m);
  return stream.SerializeAsArray();
}

void Write(Rpc::Stream& stream, const std::vector<uint8_t>& data) {
  auto write = stream.BeginRequest(data.size());
  memcpy(write.data(), data.data(), data.size());
  write.EndRequest(data.size());
}

// The sequence ids stay shared across streams on purpose: a second peer
// numbering from its own 0 is how two clients on one TraceProcessor are
// detected. Streams must not paper over that.
TEST(RpcStreamTest, SecondPeerStillTripsTheSequenceCheck) {
  Rpc rpc;
  ResponseSink sink_a;
  ResponseSink sink_b;
  Rpc::Stream a(rpc, sink_a.Fn());
  Rpc::Stream b(rpc, sink_b.Fn());

  Write(a, RpcMessage(1, RpcProto::TPM_GET_STATUS));
  Write(a, RpcMessage(2, RpcProto::TPM_GET_STATUS));
  EXPECT_FALSE(sink_a.disconnected);
  EXPECT_THAT(sink_a.AsString(), ::testing::Not(HasSubstr("ERR:rpc_seq")));

  // |b| restarts from 1, which cannot follow |a|'s 2.
  Write(b, RpcMessage(1, RpcProto::TPM_GET_STATUS));
  EXPECT_THAT(sink_b.AsString(), HasSubstr("ERR:rpc_seq"));
  EXPECT_TRUE(sink_b.disconnected);
}

// A single peer on its own stream is undisturbed by the check.
TEST(RpcStreamTest, OnePeerRunsItsSequenceToCompletion) {
  Rpc rpc;
  ResponseSink sink;
  Rpc::Stream stream(rpc, sink.Fn());

  for (int64_t seq = 1; seq <= 3; seq++)
    Write(stream, RpcMessage(seq, RpcProto::TPM_GET_STATUS));

  EXPECT_FALSE(sink.disconnected);
  EXPECT_THAT(sink.AsString(), ::testing::Not(HasSubstr("ERR:rpc_seq")));
  EXPECT_FALSE(sink.bytes.empty());
}

// A message split across reads must not be corrupted by another stream's
// bytes landing in between: the half-received message lives in the stream.
TEST(RpcStreamTest, InterleavedPartialMessagesDoNotCorruptEachOther) {
  Rpc rpc;
  ResponseSink sink_a;
  ResponseSink sink_b;
  Rpc::Stream a(rpc, sink_a.Fn());
  Rpc::Stream b(rpc, sink_b.Fn());

  // Consecutive seq ids: the point here is framing, and the shared sequence
  // check would otherwise fire first and mask it.
  auto msg_a = RpcMessage(1, RpcProto::TPM_GET_STATUS);
  auto msg_b = RpcMessage(2, RpcProto::TPM_GET_STATUS);

  // Split both in half and interleave the halves.
  std::vector<uint8_t> a1(msg_a.begin(), msg_a.begin() + 3);
  std::vector<uint8_t> a2(msg_a.begin() + 3, msg_a.end());
  std::vector<uint8_t> b1(msg_b.begin(), msg_b.begin() + 3);
  std::vector<uint8_t> b2(msg_b.begin() + 3, msg_b.end());

  Write(a, a1);
  Write(b, b1);
  // Neither is complete yet, so nothing should have been dispatched.
  EXPECT_TRUE(sink_a.bytes.empty());
  EXPECT_TRUE(sink_b.bytes.empty());

  Write(a, a2);
  Write(b, b2);

  EXPECT_FALSE(sink_a.disconnected);
  EXPECT_FALSE(sink_b.disconnected);
  EXPECT_FALSE(sink_a.bytes.empty());
  EXPECT_FALSE(sink_b.bytes.empty());
  EXPECT_THAT(sink_a.AsString(), ::testing::Not(HasSubstr("framing error")));
  EXPECT_THAT(sink_b.AsString(), ::testing::Not(HasSubstr("framing error")));
  EXPECT_THAT(sink_b.AsString(), ::testing::Not(HasSubstr("ERR:rpc_seq")));
}

// A stream that dies mid-message takes its own framing state with it.
TEST(RpcStreamTest, ClosingStreamMidMessageLeavesOthersAlone) {
  Rpc rpc;
  ResponseSink sink_b;
  Rpc::Stream b(rpc, sink_b.Fn());

  {
    ResponseSink sink_a;
    Rpc::Stream a(rpc, sink_a.Fn());
    auto msg = RpcMessage(1, RpcProto::TPM_GET_STATUS);
    Write(a, {msg.begin(), msg.begin() + 3});  // Half a message, then gone.
  }

  Write(b, RpcMessage(1, RpcProto::TPM_GET_STATUS));
  EXPECT_FALSE(sink_b.disconnected);
  EXPECT_FALSE(sink_b.bytes.empty());
  EXPECT_THAT(sink_b.AsString(), ::testing::Not(HasSubstr("framing error")));
}

// A framing error is reported to the stream that caused it, and only it.
TEST(RpcStreamTest, FramingErrorIsScopedToOneStream) {
  Rpc rpc;
  ResponseSink sink_a;
  ResponseSink sink_b;
  Rpc::Stream a(rpc, sink_a.Fn());
  Rpc::Stream b(rpc, sink_b.Fn());

  // Field 1 with a non-length-delimited wire type: an unrecoverable framing
  // error.
  const std::vector<uint8_t> garbage{0x08, 0x00};
  Write(a, garbage);

  EXPECT_TRUE(sink_a.disconnected);
  EXPECT_THAT(sink_a.AsString(), HasSubstr("RPC framing error"));

  Write(b, RpcMessage(1, RpcProto::TPM_GET_STATUS));
  EXPECT_FALSE(sink_b.disconnected);
  EXPECT_THAT(sink_b.AsString(), ::testing::Not(HasSubstr("framing error")));
}

// A fake connection: records every call a Stream makes to it, and the thread
// that made it. With a task runner, the calls come from the transport thread,
// which owns the connection.
class RecordingSink {
 public:
  enum class Kind { kBytes, kClose, kRequestDone };
  struct Call {
    Kind kind;
    std::vector<uint8_t> bytes;
    base::PlatformThreadId thread;
  };

  Rpc::RpcResponseFunction Fn() {
    return [this](const void* data, uint32_t len) {
      if (data == nullptr) {
        Record(Kind::kClose, {});
        return;
      }
      auto* p = static_cast<const uint8_t*>(data);
      Record(Kind::kBytes, std::vector<uint8_t>(p, p + len));
    };
  }

  std::function<void()> RequestDoneFn() {
    return [this] { Record(Kind::kRequestDone, {}); };
  }

  std::vector<Call> calls() {
    std::lock_guard<std::mutex> lock(mutex_);
    return calls_;
  }

 private:
  void Record(Kind kind, std::vector<uint8_t> bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    calls_.push_back({kind, std::move(bytes), base::GetThreadId()});
  }

  std::mutex mutex_;
  std::vector<Call> calls_;
};

// The bytes of every kBytes call, concatenated: a TraceProcessorRpcStream.
std::vector<uint8_t> AllBytes(const std::vector<RecordingSink::Call>& calls) {
  std::vector<uint8_t> bytes;
  for (const auto& call : calls)
    bytes.insert(bytes.end(), call.bytes.begin(), call.bytes.end());
  return bytes;
}

// The seq of every response in |calls|, in the order they were written.
std::vector<int64_t> ResponseSeqs(
    const std::vector<RecordingSink::Call>& calls) {
  std::vector<uint8_t> bytes = AllBytes(calls);
  protos::pbzero::TraceProcessorRpcStream::Decoder stream(bytes.data(),
                                                          bytes.size());
  std::vector<int64_t> seqs;
  for (auto it = stream.msg(); it; ++it)
    seqs.push_back(RpcProto::Decoder(*it).seq());
  return seqs;
}

// A stream with a task runner, created and destroyed on |transport_thread|:
// the thread running the task runner owns the stream.
class StreamOnTransportThread {
 public:
  StreamOnTransportThread(Rpc& rpc,
                          RecordingSink& sink,
                          base::ThreadTaskRunner& transport_thread,
                          std::function<void()> request_done_fn = {})
      : transport_thread_(transport_thread) {
    transport_thread_.PostTaskAndWaitForTesting([&] {
      stream_ = std::make_unique<Rpc::Stream>(
          rpc, sink.Fn(), transport_thread_.get(), std::move(request_done_fn));
    });
  }
  ~StreamOnTransportThread() {
    transport_thread_.PostTaskAndWaitForTesting([this] { stream_.reset(); });
  }

  Rpc::Stream& operator*() { return *stream_; }
  Rpc::Stream* operator->() { return stream_.get(); }

 private:
  base::ThreadTaskRunner& transport_thread_;
  std::unique_ptr<Rpc::Stream> stream_;
};

// With a task runner, replies sent from another thread (here, the test's own)
// are written on the transport thread, in the order they were sent.
TEST(RpcStreamTest, RepliesAreWrittenOnTheTransportThreadInOrder) {
  Rpc rpc;
  RecordingSink sink;
  auto transport_thread = base::ThreadTaskRunner::CreateAndStart();
  StreamOnTransportThread stream(rpc, sink, transport_thread);

  for (int64_t seq = 1; seq <= 3; seq++)
    Write(*stream, RpcMessage(seq, RpcProto::TPM_GET_STATUS));
  transport_thread.PostTaskAndWaitForTesting([] {});

  auto calls = sink.calls();
  ASSERT_FALSE(calls.empty());
  for (const auto& call : calls) {
    EXPECT_EQ(call.kind, RecordingSink::Kind::kBytes);
    EXPECT_EQ(call.thread, transport_thread.GetThreadIdForTesting());
  }
  auto seqs = ResponseSeqs(calls);
  ASSERT_EQ(seqs.size(), 3u);
  EXPECT_LT(seqs[0], seqs[1]);
  EXPECT_LT(seqs[1], seqs[2]);
}

// The close after a framing error's fatal_error response goes through the
// outbox like any other item, so it is written after that response.
TEST(RpcStreamTest, CloseFollowsTheErrorResponse) {
  Rpc rpc;
  RecordingSink sink;
  auto transport_thread = base::ThreadTaskRunner::CreateAndStart();
  StreamOnTransportThread stream(rpc, sink, transport_thread);

  // Field 1 with a non-length-delimited wire type: a fatal framing error.
  Write(*stream, {0x08, 0x00});
  transport_thread.PostTaskAndWaitForTesting([] {});

  auto calls = sink.calls();
  ASSERT_GE(calls.size(), 2u);
  EXPECT_EQ(calls.back().kind, RecordingSink::Kind::kClose);
  calls.pop_back();
  for (const auto& call : calls)
    EXPECT_EQ(call.kind, RecordingSink::Kind::kBytes);
  std::vector<uint8_t> bytes = AllBytes(calls);
  EXPECT_THAT(std::string(bytes.begin(), bytes.end()),
              HasSubstr("RPC framing error"));
}

// A drain task that runs after the stream is gone does nothing.
TEST(RpcStreamTest, NothingIsWrittenAfterTheStreamIsDestroyed) {
  Rpc rpc;
  RecordingSink sink;
  auto transport_thread = base::ThreadTaskRunner::CreateAndStart();
  std::unique_ptr<Rpc::Stream> stream;
  transport_thread.PostTaskAndWaitForTesting([&] {
    stream =
        std::make_unique<Rpc::Stream>(rpc, sink.Fn(), transport_thread.get());
  });

  // Park the transport thread. Once released, it destroys the stream, before
  // the drain task posted by the send below can run.
  base::WaitableEvent release;
  transport_thread.PostTask([&] {
    release.Wait();
    stream.reset();
  });
  Write(*stream, RpcMessage(1, RpcProto::TPM_GET_STATUS));
  release.Notify();
  transport_thread.PostTaskAndWaitForTesting([] {});

  EXPECT_TRUE(sink.calls().empty());
}

// Two TPM_GET_STATUS requests, in one write.
std::vector<uint8_t> TwoRequests() {
  std::vector<uint8_t> bytes = RpcMessage(1, RpcProto::TPM_GET_STATUS);
  std::vector<uint8_t> second = RpcMessage(2, RpcProto::TPM_GET_STATUS);
  bytes.insert(bytes.end(), second.begin(), second.end());
  return bytes;
}

// The request-done function runs after the responses to the messages each
// EndRequest() completed. Without a task runner, it runs inline, before
// EndRequest() returns.
TEST(RpcStreamTest, RequestDoneRunsInlineAfterTheResponses) {
  Rpc rpc;
  RecordingSink sink;
  Rpc::Stream stream(rpc, sink.Fn(), /*task_runner=*/nullptr,
                     sink.RequestDoneFn());

  Write(stream, TwoRequests());

  auto calls = sink.calls();
  ASSERT_GE(calls.size(), 3u);
  EXPECT_EQ(calls.back().kind, RecordingSink::Kind::kRequestDone);
  calls.pop_back();
  for (const auto& call : calls) {
    EXPECT_EQ(call.kind, RecordingSink::Kind::kBytes);
    EXPECT_EQ(call.thread, base::GetThreadId());
  }
  EXPECT_EQ(ResponseSeqs(calls).size(), 2u);
}

// With a task runner, the end of a request goes through the outbox behind its
// responses, so it still comes after them.
TEST(RpcStreamTest, RequestDoneFollowsItsResponses) {
  Rpc rpc;
  RecordingSink sink;
  auto transport_thread = base::ThreadTaskRunner::CreateAndStart();
  StreamOnTransportThread stream(rpc, sink, transport_thread,
                                 sink.RequestDoneFn());

  Write(*stream, TwoRequests());
  transport_thread.PostTaskAndWaitForTesting([] {});

  auto calls = sink.calls();
  ASSERT_GE(calls.size(), 3u);
  for (const auto& call : calls)
    EXPECT_EQ(call.thread, transport_thread.GetThreadIdForTesting());
  EXPECT_EQ(calls.back().kind, RecordingSink::Kind::kRequestDone);
  calls.pop_back();
  for (const auto& call : calls)
    EXPECT_EQ(call.kind, RecordingSink::Kind::kBytes);
  EXPECT_EQ(ResponseSeqs(calls).size(), 2u);
}

// The outbox holds one reply: a second send waits until the transport thread
// has taken the first one out.
TEST(RpcStreamTest, ASenderWaitsWhileTheOutboxIsFull) {
  Rpc rpc;
  RecordingSink sink;
  auto transport_thread = base::ThreadTaskRunner::CreateAndStart();
  auto execution_thread = base::ThreadTaskRunner::CreateAndStart();
  StreamOnTransportThread stream(rpc, sink, transport_thread);

  // Park the transport thread, so that nothing is taken out of the outbox.
  base::WaitableEvent release;
  std::atomic<bool> released{false};
  transport_thread.PostTask([&release] { release.Wait(); });

  base::WaitableEvent first_sent;
  base::WaitableEvent sends_done;
  std::atomic<bool> released_when_second_send_returned{false};
  execution_thread.PostTask([&] {
    Write(*stream, RpcMessage(1, RpcProto::TPM_GET_STATUS));  // Fills it.
    first_sent.Notify();
    Write(*stream, RpcMessage(2, RpcProto::TPM_GET_STATUS));  // Waits.
    released_when_second_send_returned = released.load();
    sends_done.Notify();
  });

  first_sent.Wait();
  released = true;
  release.Notify();
  sends_done.Wait();
  transport_thread.PostTaskAndWaitForTesting([] {});

  // The second reply could only go in once a drain had taken the first one
  // out, and no drain could run before the transport thread was released.
  // An outbox that doesn't wait at all fails this only when the sender reads
  // the flag before it's set: the usual order, not a guaranteed one. One that
  // overwrites the first reply fails the count below every time.
  EXPECT_TRUE(released_when_second_send_returned);
  auto calls = sink.calls();
  for (const auto& call : calls)
    EXPECT_EQ(call.thread, transport_thread.GetThreadIdForTesting());
  auto seqs = ResponseSeqs(calls);
  ASSERT_EQ(seqs.size(), 2u);
  EXPECT_LT(seqs[0], seqs[1]);
}

// When the connection goes away, Disconnect() drops the reply waiting in the
// outbox, and wakes a sender waiting for room. That sender's reply is dropped
// too.
TEST(RpcStreamTest, DisconnectWakesAWaitingSenderAndDropsItsReply) {
  Rpc rpc;
  RecordingSink sink;
  auto transport_thread = base::ThreadTaskRunner::CreateAndStart();
  auto execution_thread = base::ThreadTaskRunner::CreateAndStart();
  StreamOnTransportThread stream(rpc, sink, transport_thread);

  // Park the transport thread. Once released, it disconnects the stream,
  // before any drain task can run.
  base::WaitableEvent release;
  transport_thread.PostTask([&] {
    release.Wait();
    stream->Disconnect();
  });

  base::WaitableEvent first_sent;
  base::WaitableEvent sends_done;
  execution_thread.PostTask([&] {
    Write(*stream, RpcMessage(1, RpcProto::TPM_GET_STATUS));  // Fills it.
    first_sent.Notify();
    Write(*stream, RpcMessage(2, RpcProto::TPM_GET_STATUS));  // Waits.
    sends_done.Notify();
  });

  first_sent.Wait();
  release.Notify();
  // Usually the sender is already waiting, and the disconnect wakes it. If it
  // gets there after the disconnect, it returns without waiting: the test
  // passes either way, so it checks the wake-up only in the usual order.
  sends_done.Wait();
  transport_thread.PostTaskAndWaitForTesting([] {});

  EXPECT_TRUE(sink.calls().empty());
}

}  // namespace
}  // namespace perfetto::trace_processor
