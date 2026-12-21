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
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "perfetto/base/thread_utils.h"
#include "perfetto/ext/base/thread_task_runner.h"
#include "perfetto/ext/base/waitable_event.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "src/trace_processor/rpc/rpc_executor.h"
#include "test/gtest_and_gmock.h"

#include "protos/perfetto/trace_processor/trace_processor.pbzero.h"

namespace perfetto::trace_processor {
namespace {

using ::testing::ElementsAre;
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
                          std::function<void()> request_done_fn = {},
                          RpcExecutor* executor = nullptr)
      : transport_thread_(transport_thread) {
    transport_thread_.PostTaskAndWaitForTesting([&] {
      stream_ =
          std::make_unique<Rpc::Stream>(rpc, sink.Fn(), transport_thread_.get(),
                                        std::move(request_done_fn), executor);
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

// Records the items a stream dispatches, without running them.
class RecordingDispatcher : public Rpc::Dispatcher {
 public:
  void Dispatch(Rpc::StreamItem item) override { kinds.push_back(item.kind); }

  std::vector<Rpc::StreamItem::Kind> kinds;
};

// A stream cuts its bytes into items and hands them to its dispatcher, in
// order: the requests, a framing error, then the end of the request's
// responses.
TEST(RpcStreamTest, DispatchesItsItemsInOrder) {
  Rpc rpc;
  RecordingDispatcher dispatcher;
  Rpc::Stream stream(
      rpc, [](const void*, uint32_t) {}, /*task_runner=*/nullptr,
      /*request_done_fn=*/[] {}, &dispatcher);

  // Two requests, then field 1 with a non-length-delimited wire type.
  std::vector<uint8_t> bytes = TwoRequests();
  bytes.insert(bytes.end(), {0x08, 0x00});
  Write(stream, bytes);

  using Kind = Rpc::StreamItem::Kind;
  EXPECT_THAT(dispatcher.kinds,
              ElementsAre(Kind::kMessage, Kind::kMessage, Kind::kFramingError,
                          Kind::kRequestDone));
}

// Nobody listens for the end of a request's responses, so it isn't
// dispatched.
TEST(RpcStreamTest, DispatchesNoRequestDoneWithoutAFunction) {
  Rpc rpc;
  RecordingDispatcher dispatcher;
  Rpc::Stream stream(
      rpc, [](const void*, uint32_t) {}, /*task_runner=*/nullptr,
      /*request_done_fn=*/{}, &dispatcher);

  Write(stream, TwoRequests());

  using Kind = Rpc::StreamItem::Kind;
  EXPECT_THAT(dispatcher.kinds, ElementsAre(Kind::kMessage, Kind::kMessage));
}

// A request with |request_id| set, framed as a TraceProcessorRpcStream.msg.
// A non-empty |sql| becomes its QueryArgs.
std::vector<uint8_t> RpcRequest(int64_t seq,
                                RpcProto::TraceProcessorMethod m,
                                uint64_t request_id,
                                const std::string& sql = "") {
  protozero::HeapBuffered<protos::pbzero::TraceProcessorRpcStream> stream;
  auto* msg = stream->add_msg();
  msg->set_seq(seq);
  msg->set_request(m);
  msg->set_request_id(request_id);
  if (!sql.empty())
    msg->set_query_args()->set_sql_query(sql);
  return stream.SerializeAsArray();
}

// A TPM_CANCEL_REQUEST for |target_request_id|.
std::vector<uint8_t> CancelRequest(int64_t seq, uint64_t target_request_id) {
  protozero::HeapBuffered<protos::pbzero::TraceProcessorRpcStream> stream;
  auto* msg = stream->add_msg();
  msg->set_seq(seq);
  msg->set_request(RpcProto::TPM_CANCEL_REQUEST);
  msg->set_cancel_request_args()->set_request_id(target_request_id);
  return stream.SerializeAsArray();
}

// The envelope fields of one reply, decoded from what a Stream sent.
struct Reply {
  std::optional<uint64_t> request_id;
  int response = 0;
  int invalid_request = 0;
  std::optional<int> cancel_support;  // From a StatusResult, if any.
};

std::vector<Reply> Replies(const ResponseSink& sink) {
  std::vector<Reply> replies;
  protos::pbzero::TraceProcessorRpcStream::Decoder stream(sink.bytes.data(),
                                                          sink.bytes.size());
  for (auto it = stream.msg(); it; ++it) {
    RpcProto::Decoder rpc(*it);
    Reply reply;
    if (rpc.has_request_id())
      reply.request_id = rpc.request_id();
    reply.response = rpc.response();
    reply.invalid_request = rpc.invalid_request();
    if (rpc.has_status()) {
      protos::pbzero::StatusResult::Decoder status(rpc.status());
      if (status.has_cancel_support())
        reply.cancel_support = status.cancel_support();
    }
    replies.push_back(reply);
  }
  return replies;
}

// A request's id comes back on its reply.
TEST(RpcRequestIdTest, ReplyCarriesTheRequestId) {
  Rpc rpc;
  ResponseSink sink;
  Rpc::Stream stream(rpc, sink.Fn());

  Write(stream, RpcRequest(1, RpcProto::TPM_GET_STATUS, /*request_id=*/7));

  std::vector<Reply> replies = Replies(sink);
  ASSERT_EQ(replies.size(), 1u);
  EXPECT_EQ(replies[0].response, RpcProto::TPM_GET_STATUS);
  ASSERT_TRUE(replies[0].request_id.has_value());
  EXPECT_EQ(*replies[0].request_id, 7u);
}

// A result that spans several batches: each batch is its own reply, and each
// one carries the request's id.
TEST(RpcRequestIdTest, EveryBatchCarriesTheRequestId) {
  Rpc rpc;
  ResponseSink sink;
  Rpc::Stream stream(rpc, sink.Fn());

  // 100,000 rows: more than one batch holds.
  Write(stream, RpcRequest(1, RpcProto::TPM_QUERY_STREAMING, /*request_id=*/7,
                           "WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL "
                           "SELECT x + 1 FROM n WHERE x < 100000) "
                           "SELECT x FROM n"));

  std::vector<Reply> replies = Replies(sink);
  ASSERT_GE(replies.size(), 2u);
  for (const Reply& reply : replies) {
    EXPECT_EQ(reply.response, RpcProto::TPM_QUERY_STREAMING);
    ASSERT_TRUE(reply.request_id.has_value());
    EXPECT_EQ(*reply.request_id, 7u);
  }
}

// A method the server doesn't know: the invalid_request reply carries the id
// too.
TEST(RpcRequestIdTest, InvalidRequestCarriesTheRequestId) {
  Rpc rpc;
  ResponseSink sink;
  Rpc::Stream stream(rpc, sink.Fn());

  const auto kUnknownMethod = static_cast<RpcProto::TraceProcessorMethod>(999);
  Write(stream, RpcRequest(1, kUnknownMethod, /*request_id=*/7));

  std::vector<Reply> replies = Replies(sink);
  ASSERT_EQ(replies.size(), 1u);
  EXPECT_EQ(replies[0].invalid_request, 999);
  ASSERT_TRUE(replies[0].request_id.has_value());
  EXPECT_EQ(*replies[0].request_id, 7u);
}

// Requests without an id, as from older clients, get replies without one.
TEST(RpcRequestIdTest, RepliesHaveNoIdWhenTheRequestHasNone) {
  Rpc rpc;
  ResponseSink sink;
  Rpc::Stream stream(rpc, sink.Fn());

  Write(stream, RpcMessage(1, RpcProto::TPM_GET_STATUS));

  std::vector<Reply> replies = Replies(sink);
  ASSERT_EQ(replies.size(), 1u);
  EXPECT_EQ(replies[0].response, RpcProto::TPM_GET_STATUS);
  EXPECT_FALSE(replies[0].request_id.has_value());
}

// A cancel gets no reply of its own, but it still counts in the request
// sequence: the request after it passes the seq check.
TEST(RpcCancelTest, CancelGetsNoReplyAndKeepsTheSequence) {
  Rpc rpc;
  ResponseSink sink;
  Rpc::Stream stream(rpc, sink.Fn());

  Write(stream, RpcRequest(1, RpcProto::TPM_GET_STATUS, /*request_id=*/7));
  Write(stream, CancelRequest(2, /*target_request_id=*/7));
  Write(stream, RpcRequest(3, RpcProto::TPM_GET_STATUS, /*request_id=*/8));

  EXPECT_FALSE(sink.disconnected);
  EXPECT_THAT(sink.AsString(), ::testing::Not(HasSubstr("ERR:rpc_seq")));
  std::vector<Reply> replies = Replies(sink);
  ASSERT_EQ(replies.size(), 2u);
  ASSERT_TRUE(replies[0].request_id.has_value());
  EXPECT_EQ(*replies[0].request_id, 7u);
  ASSERT_TRUE(replies[1].request_id.has_value());
  EXPECT_EQ(*replies[1].request_id, 8u);
}

// Nothing can be cancelled yet, and the status says so.
TEST(RpcCancelTest, StatusReportsNoCancelSupport) {
  Rpc rpc;
  ResponseSink sink;
  Rpc::Stream stream(rpc, sink.Fn());

  Write(stream, RpcMessage(1, RpcProto::TPM_GET_STATUS));

  std::vector<Reply> replies = Replies(sink);
  ASSERT_EQ(replies.size(), 1u);
  ASSERT_TRUE(replies[0].cancel_support.has_value());
  EXPECT_EQ(*replies[0].cancel_support,
            protos::pbzero::StatusResult::CANCEL_SUPPORT_NONE);
}

// Streams whose requests run on an execution thread, as a server has them:
// the transport thread owns the streams and reads their bytes, and the
// execution thread runs the requests and sends their responses.
class RpcExecutorTest : public ::testing::Test {
 protected:
  // Feeds |data| to |stream| on the transport thread, as a server reading a
  // socket would. This only queues the requests.
  void WriteOnTransportThread(StreamOnTransportThread& stream,
                              const std::vector<uint8_t>& data) {
    transport_thread_.PostTaskAndWaitForTesting([&] { Write(*stream, data); });
  }

  // Waits until |n| requests have ended in all. Their responses are written
  // by then: each request's end is posted after its last drain task.
  void WaitForRequestsToEnd(uint64_t n) { requests_ended_.Wait(n); }

  // Releases |stream| and waits until the release reaches the transport
  // thread: by then, everything queued for |stream| before it is written.
  void ReleaseAndWait(StreamOnTransportThread& stream) {
    transport_thread_.PostTaskAndWaitForTesting(
        [&] { executor_.Release(&*stream); });
    released_.Wait(++releases_);
  }

  Rpc rpc_;
  base::WaitableEvent requests_ended_;
  base::PlatformThreadId request_end_thread_ = 0;
  base::WaitableEvent released_;
  uint64_t releases_ = 0;
  std::vector<Rpc::Stream*> released_streams_;
  // Runs on the transport thread when a release arrives, before released_.
  std::function<void()> on_release_;
  // Destroyed before the members above, which its tasks use.
  base::ThreadTaskRunner transport_thread_ =
      base::ThreadTaskRunner::CreateAndStart();
  // Destroyed first: it posts to the transport thread.
  RpcExecutor executor_{rpc_, transport_thread_.get(),
                        [this] {
                          request_end_thread_ = base::GetThreadId();
                          requests_ended_.Notify();
                        },
                        [this](Rpc::Stream* stream) {
                          released_streams_.push_back(stream);
                          if (on_release_)
                            on_release_();
                          released_.Notify();
                        }};
};

// Requests from two streams run one at a time, in the order they arrived.
TEST_F(RpcExecutorTest, RequestsFromTwoStreamsRunInArrivalOrder) {
  RecordingSink sink_a;
  RecordingSink sink_b;
  StreamOnTransportThread a(rpc_, sink_a, transport_thread_, {}, &executor_);
  StreamOnTransportThread b(rpc_, sink_b, transport_thread_, {}, &executor_);

  // Seqs 1, 2 and 3 across the two streams: the shared sequence check fails
  // any request which runs out of order.
  WriteOnTransportThread(a, RpcMessage(1, RpcProto::TPM_GET_STATUS));
  WriteOnTransportThread(b, RpcMessage(2, RpcProto::TPM_GET_STATUS));
  WriteOnTransportThread(a, RpcMessage(3, RpcProto::TPM_GET_STATUS));
  WaitForRequestsToEnd(3);

  // The reply seqs are shared too, so they show the order the requests ran in.
  EXPECT_THAT(ResponseSeqs(sink_a.calls()), ElementsAre(0, 2));
  EXPECT_THAT(ResponseSeqs(sink_b.calls()), ElementsAre(1));
}

// The execution thread sends the replies, and the transport thread writes
// them.
TEST_F(RpcExecutorTest, RepliesAreWrittenOnTheTransportThread) {
  RecordingSink sink;
  StreamOnTransportThread stream(rpc_, sink, transport_thread_, {}, &executor_);

  WriteOnTransportThread(stream, RpcMessage(1, RpcProto::TPM_GET_STATUS));
  WaitForRequestsToEnd(1);

  auto calls = sink.calls();
  ASSERT_FALSE(calls.empty());
  for (const auto& call : calls)
    EXPECT_EQ(call.thread, transport_thread_.GetThreadIdForTesting());
}

// A framing error is reported after the replies to the requests before it,
// and then the stream is closed.
TEST_F(RpcExecutorTest, FramingErrorFollowsEarlierReplies) {
  RecordingSink sink;
  StreamOnTransportThread stream(rpc_, sink, transport_thread_, {}, &executor_);

  // A request, then field 1 with a non-length-delimited wire type.
  std::vector<uint8_t> bytes = RpcMessage(1, RpcProto::TPM_GET_STATUS);
  bytes.insert(bytes.end(), {0x08, 0x00});
  WriteOnTransportThread(stream, bytes);
  ReleaseAndWait(stream);

  auto calls = sink.calls();
  ASSERT_FALSE(calls.empty());
  EXPECT_EQ(calls.back().kind, RecordingSink::Kind::kClose);
  std::vector<uint8_t> all = AllBytes(calls);
  protos::pbzero::TraceProcessorRpcStream::Decoder decoder(all.data(),
                                                           all.size());
  std::vector<std::string> order;
  for (auto it = decoder.msg(); it; ++it) {
    RpcProto::Decoder msg(*it);
    order.push_back(msg.has_fatal_error() ? "error" : "reply");
  }
  EXPECT_THAT(order, ElementsAre("reply", "error"));
}

// The request-done function runs after the replies to the requests that the
// request completed.
TEST_F(RpcExecutorTest, RequestDoneFollowsItsReplies) {
  RecordingSink sink;
  StreamOnTransportThread stream(rpc_, sink, transport_thread_,
                                 sink.RequestDoneFn(), &executor_);

  WriteOnTransportThread(stream, TwoRequests());
  ReleaseAndWait(stream);

  auto calls = sink.calls();
  ASSERT_FALSE(calls.empty());
  EXPECT_EQ(calls.back().kind, RecordingSink::Kind::kRequestDone);
  calls.pop_back();
  for (const auto& call : calls)
    EXPECT_EQ(call.kind, RecordingSink::Kind::kBytes);
  EXPECT_EQ(ResponseSeqs(calls).size(), 2u);
}

// A stream's release comes after the replies to all its requests, so the
// stream is no longer needed when it arrives.
TEST_F(RpcExecutorTest, ReleaseComesAfterTheLastRequest) {
  RecordingSink sink;
  StreamOnTransportThread stream(rpc_, sink, transport_thread_, {}, &executor_);
  size_t calls_at_release = 0;
  on_release_ = [&] { calls_at_release = sink.calls().size(); };

  WriteOnTransportThread(stream, TwoRequests());
  ReleaseAndWait(stream);

  EXPECT_THAT(released_streams_, ElementsAre(&*stream));
  EXPECT_EQ(ResponseSeqs(sink.calls()).size(), 2u);
  EXPECT_EQ(calls_at_release, sink.calls().size());
}

// Each request's end is posted to the transport thread, and the requests are
// no longer pending once they've all ended.
TEST_F(RpcExecutorTest, PostsEachRequestEndAndCountsPending) {
  RecordingSink sink;
  StreamOnTransportThread stream(rpc_, sink, transport_thread_, {}, &executor_);

  for (int64_t seq = 1; seq <= 3; seq++)
    WriteOnTransportThread(stream, RpcMessage(seq, RpcProto::TPM_GET_STATUS));
  WaitForRequestsToEnd(3);

  EXPECT_EQ(request_end_thread_, transport_thread_.GetThreadIdForTesting());
  EXPECT_EQ(executor_.pending(), 0u);
}

// Stop() drops the requests still queued, and waits for the running one.
TEST(RpcExecutorStopTest, StopDropsQueuedRequests) {
  Rpc rpc;
  RpcExecutor executor(rpc, nullptr, {}, {});
  base::WaitableEvent entered;
  base::WaitableEvent release;
  std::vector<uint8_t> written;
  // No task runner: the execution thread writes the replies itself, and its
  // first write blocks it, so the next requests stay queued.
  Rpc::Stream stream(
      rpc,
      [&](const void* data, uint32_t len) {
        if (!data)
          return;
        if (written.empty()) {
          entered.Notify();
          release.Wait();
        }
        auto* p = static_cast<const uint8_t*>(data);
        written.insert(written.end(), p, p + len);
      },
      nullptr, {}, &executor);

  for (int64_t seq = 1; seq <= 3; seq++)
    Write(stream, RpcMessage(seq, RpcProto::TPM_GET_STATUS));
  entered.Wait();
  EXPECT_EQ(executor.pending(), 3u);

  std::thread stopper([&] { executor.Stop(); });
  // Stop() drops the two queued requests before it waits for the running one.
  while (executor.pending() != 1)
    std::this_thread::yield();
  release.Notify();
  stopper.join();

  protos::pbzero::TraceProcessorRpcStream::Decoder decoder(written.data(),
                                                           written.size());
  int replies = 0;
  for (auto it = decoder.msg(); it; ++it)
    replies++;
  EXPECT_EQ(replies, 1);
  EXPECT_EQ(executor.pending(), 0u);
}

}  // namespace
}  // namespace perfetto::trace_processor
