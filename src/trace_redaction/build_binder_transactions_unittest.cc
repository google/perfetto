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

#include "src/trace_redaction/build_binder_transactions.h"

#include <memory>
#include <string>

#include "perfetto/ext/base/status_macros.h"
#include "src/base/test/status_matchers.h"
#include "src/trace_redaction/binder_test_trace.h"
#include "src/trace_redaction/binder_transaction_index.h"
#include "src/trace_redaction/collect_binder_transactions.h"
#include "src/trace_redaction/process_thread_timeline.h"
#include "src/trace_redaction/trace_redaction_framework.h"
#include "test/gtest_and_gmock.h"

#include "protos/perfetto/trace/trace_packet.pbzero.h"

namespace perfetto::trace_redaction {
namespace {

using Event = ProcessThreadTimeline::Event;

constexpr uint64_t kTargetUid = 10100;
constexpr uint64_t kOtherUid = 10200;

constexpr int32_t kTargetPid = 100;
constexpr int32_t kTargetTid = 101;
constexpr int32_t kServerPid = 200;
constexpr int32_t kServerTid = 201;
constexpr int32_t kOtherPid = 300;
constexpr int32_t kOtherTid = 301;

class BuildBinderTransactionsTest : public testing::Test {
 protected:
  void SetUp() override {
    // Binder mode: one trace_config enabling the "aidl" atrace category.
    trace_.AddTraceConfig(test::BinderTestTrace::V2Layout());
    context_.package_uid = kTargetUid;
    context_.timeline = std::make_unique<ProcessThreadTimeline>();
    context_.timeline->AppendProcessRecord(
        Event::Open(0, kTargetPid, 1, kTargetUid), "com.example.target");
    context_.timeline->Append(Event::Open(0, kTargetTid, kTargetPid));
    context_.timeline->AppendProcessRecord(Event::Open(0, kServerPid, 1, 1000),
                                           "system_server");
    context_.timeline->Append(Event::Open(0, kServerTid, kServerPid));
    context_.timeline->AppendProcessRecord(
        Event::Open(0, kOtherPid, 1, kOtherUid), "com.other");
    context_.timeline->Append(Event::Open(0, kOtherTid, kOtherPid));
    context_.timeline->Sort();
  }

  // Runs the collector over the test trace and the builder.
  base::Status Run() {
    CollectBinderTransactions collect;
    RETURN_IF_ERROR(collect.Begin(&context_));
    protos::gen::Trace* trace = trace_.trace();
    for (const auto& packet : trace->packet()) {
      auto bytes = packet.SerializeAsString();
      protos::pbzero::TracePacket::Decoder decoder(bytes);
      RETURN_IF_ERROR(collect.Collect(decoder, &context_));
    }
    RETURN_IF_ERROR(collect.End(&context_));
    BuildBinderTransactions build;
    return build.Build(&context_);
  }

  Context context_;
  test::BinderTestTrace trace_;
};

TEST_F(BuildBinderTransactionsTest, KeepsOnlyTargetInvolvedTransactions) {
  auto* b = trace_.Ftrace(1);
  // Target -> system_server (sync), with reply.
  test::BinderTestTrace::Send(b, 1000, kTargetTid, 11, kServerPid, 0, false, 7);
  test::BinderTestTrace::Alloc(b, 1001, kTargetTid, 11);
  test::BinderTestTrace::Recv(b, 1010, kServerTid, 11);
  test::BinderTestTrace::Send(b, 1500, kServerTid, 12, kTargetPid, kTargetTid,
                              true, 0);
  test::BinderTestTrace::Alloc(b, 1501, kServerTid, 12);
  test::BinderTestTrace::Recv(b, 1510, kTargetTid, 12);
  // Other app -> system_server: foreign <-> foreign.
  test::BinderTestTrace::Send(b, 3000, kOtherTid, 21, kServerPid, 0, false, 3);
  test::BinderTestTrace::Recv(b, 3010, kServerTid, 21);

  ASSERT_OK(Run());
  ASSERT_TRUE(context_.binder_transactions.has_value());
  // Raw kernel binder records are freed once the transaction index is built.
  EXPECT_FALSE(context_.raw_binder_records.has_value());

  const auto& index = *context_.binder_transactions;
  ASSERT_EQ(index.size(), 1u);
  const auto* txn = index.Get(0);
  ASSERT_TRUE(txn);
  EXPECT_EQ(txn->debug_id, 11);
  EXPECT_EQ(txn->sender_tid, kTargetTid);
  EXPECT_EQ(txn->sent_ts, 1000u);
  EXPECT_EQ(txn->code, 7u);
  EXPECT_FALSE(txn->oneway);
  EXPECT_TRUE(txn->sender_is_target);
  EXPECT_FALSE(txn->receiver_is_target);
  ASSERT_TRUE(txn->alloc_ts.has_value());
  EXPECT_EQ(*txn->alloc_ts, 1001u);
  EXPECT_EQ(txn->receiver_pid, kServerPid);
  EXPECT_EQ(txn->receiver_tid, kServerTid);
  EXPECT_EQ(txn->received_ts, 1010u);
  EXPECT_EQ(txn->next_received_ts, 3010u);
  ASSERT_TRUE(txn->reply.has_value());
  EXPECT_EQ(txn->reply->sent_ts, 1500u);
  EXPECT_EQ(txn->reply->debug_id, 12);
  EXPECT_EQ(txn->reply->to_proc, kTargetPid);
  EXPECT_EQ(txn->reply->to_thread, kTargetTid);
  ASSERT_TRUE(txn->reply->alloc_ts.has_value());
  EXPECT_EQ(*txn->reply->alloc_ts, 1501u);
  ASSERT_TRUE(txn->reply->received_tid.has_value());
  EXPECT_EQ(*txn->reply->received_tid, kTargetTid);
  EXPECT_EQ(txn->reply->received_ts, 1510u);
  EXPECT_EQ(txn->server_end_cap(), std::optional<uint64_t>(1500u));

  EXPECT_EQ(index.FindReceiverAt(kServerPid, kServerTid, 1020), txn);
  EXPECT_EQ(index.FindReceiverAt(kServerPid, kServerTid, 1005), nullptr);
  EXPECT_EQ(index.FindReceiverAt(kServerPid, kServerTid, 1600), nullptr);
  EXPECT_EQ(index.FindReceiverAt(kServerPid, kServerTid, 3010), nullptr);
  EXPECT_EQ(index.FindReceiverAt(kOtherPid, kServerTid, 1020), nullptr);
}

TEST_F(BuildBinderTransactionsTest, KeepsIncomingAndTargetToTarget) {
  // A second process with the target uid.
  context_.timeline = std::make_unique<ProcessThreadTimeline>();
  context_.timeline->AppendProcessRecord(
      Event::Open(0, kTargetPid, 1, kTargetUid), "com.example.target");
  context_.timeline->Append(Event::Open(0, kTargetTid, kTargetPid));
  context_.timeline->AppendProcessRecord(Event::Open(0, 150, 1, kTargetUid),
                                         "com.example.target:remote");
  context_.timeline->Append(Event::Open(0, 151, 150));
  context_.timeline->AppendProcessRecord(Event::Open(0, kServerPid, 1, 1000),
                                         "system_server");
  context_.timeline->Append(Event::Open(0, kServerTid, kServerPid));
  context_.timeline->Sort();

  auto* b = trace_.Ftrace(1);
  // system_server -> target (incoming).
  test::BinderTestTrace::Send(b, 1000, kServerTid, 1, kTargetPid, 0, false, 4);
  test::BinderTestTrace::Recv(b, 1010, kTargetTid, 1);
  test::BinderTestTrace::Send(b, 1100, kTargetTid, 2, kServerPid, kServerTid,
                              true, 0);
  test::BinderTestTrace::Recv(b, 1110, kServerTid, 2);
  // target -> target:remote.
  test::BinderTestTrace::Send(b, 2000, kTargetTid, 3, 150, 0, false, 5);
  test::BinderTestTrace::Recv(b, 2010, 151, 3);

  ASSERT_OK(Run());
  const auto& index = *context_.binder_transactions;
  ASSERT_EQ(index.size(), 2u);
  // Sorted by (sender_tid, sent_ts).
  const auto* t2t = index.Get(0);
  const auto* incoming = index.Get(1);
  EXPECT_EQ(t2t->sender_tid, kTargetTid);
  EXPECT_TRUE(t2t->sender_is_target);
  EXPECT_TRUE(t2t->receiver_is_target);
  EXPECT_EQ(incoming->sender_tid, kServerTid);
  EXPECT_FALSE(incoming->sender_is_target);
  EXPECT_TRUE(incoming->receiver_is_target);
  ASSERT_TRUE(incoming->reply.has_value());
  EXPECT_EQ(incoming->reply->sent_ts, 1100u);
  EXPECT_EQ(*incoming->reply->received_tid, kServerTid);
}

TEST_F(BuildBinderTransactionsTest, AllocOnOtherThreadIsNotJoined) {
  auto* b = trace_.Ftrace(1);
  test::BinderTestTrace::Send(b, 1000, kTargetTid, 11, kServerPid, 0, false, 7);
  test::BinderTestTrace::Alloc(b, 1001, kOtherTid, 11);
  test::BinderTestTrace::Recv(b, 1010, kServerTid, 11);
  ASSERT_OK(Run());
  ASSERT_EQ(context_.binder_transactions->size(), 1u);
  EXPECT_FALSE(context_.binder_transactions->Get(0)->alloc_ts.has_value());
}

TEST_F(BuildBinderTransactionsTest, NestedRepliesMatchedWithStack) {
  auto* b = trace_.Ftrace(1);
  // Target calls server (A). While handling A, the server calls back into
  // the target (B, target replies), then the server replies to A.
  test::BinderTestTrace::Send(b, 1000, kTargetTid, 1, kServerPid, 0, false, 5);
  test::BinderTestTrace::Recv(b, 1010, kServerTid, 1);
  test::BinderTestTrace::Send(b, 1100, kServerTid, 2, kTargetPid, 0, false, 9);
  test::BinderTestTrace::Recv(b, 1110, kTargetTid, 2);
  // Nested: target replies to B.
  test::BinderTestTrace::Send(b, 1200, kTargetTid, 3, kServerPid, kServerTid,
                              true, 0);
  test::BinderTestTrace::Recv(b, 1210, kServerTid, 3);
  // Server replies to A.
  test::BinderTestTrace::Send(b, 1300, kServerTid, 4, kTargetPid, kTargetTid,
                              true, 0);
  test::BinderTestTrace::Recv(b, 1310, kTargetTid, 4);

  ASSERT_OK(Run());
  const auto& index = *context_.binder_transactions;
  // A (target -> server) and B (server -> target) both involve the target.
  ASSERT_EQ(index.size(), 2u);
  const auto* a = index.Get(0);
  EXPECT_EQ(a->sender_tid, kTargetTid);
  ASSERT_TRUE(a->reply.has_value());
  EXPECT_EQ(a->reply->sent_ts, 1300u);
  // The reply receipt (1210) does not end A's window.
  EXPECT_EQ(a->next_received_ts, BinderTransaction::kNoTimestamp);
  const auto* nested = index.Get(1);
  EXPECT_EQ(nested->sender_tid, kServerTid);
  ASSERT_TRUE(nested->reply.has_value());
  EXPECT_EQ(nested->reply->sent_ts, 1200u);
}

TEST_F(BuildBinderTransactionsTest, OnewayHasNoReplyAndIsNotPushed) {
  auto* b = trace_.Ftrace(1);
  // Oneway A from target, then sync B from target, server replies to B.
  test::BinderTestTrace::Send(b, 1000, kTargetTid, 1, kServerPid, 0, false, 5,
                              BuildBinderTransactions::kFlagOneway);
  test::BinderTestTrace::Recv(b, 1010, kServerTid, 1);
  test::BinderTestTrace::Send(b, 2000, kTargetTid, 2, kServerPid, 0, false, 6);
  test::BinderTestTrace::Recv(b, 2010, kServerTid, 2);
  test::BinderTestTrace::Send(b, 2100, kServerTid, 3, kTargetPid, kTargetTid,
                              true, 0);

  ASSERT_OK(Run());
  const auto& index = *context_.binder_transactions;
  ASSERT_EQ(index.size(), 2u);
  const auto* oneway = index.Get(0);
  const auto* sync = index.Get(1);
  EXPECT_TRUE(oneway->oneway);
  EXPECT_FALSE(oneway->reply.has_value());
  EXPECT_EQ(oneway->next_received_ts, 2010u);
  EXPECT_EQ(oneway->server_end_cap(), std::optional<uint64_t>(2010u));
  EXPECT_EQ(index.FindReceiverAt(kServerPid, kServerTid, 1020), oneway);
  EXPECT_EQ(index.FindReceiverAt(kServerPid, kServerTid, 2010), sync);
  ASSERT_TRUE(sync->reply.has_value());
  EXPECT_EQ(sync->reply->sent_ts, 2100u);
  EXPECT_FALSE(sync->reply->received_tid.has_value());
}

TEST_F(BuildBinderTransactionsTest, MissingSendInvalidatesStackUntilEmpty) {
  auto* b = trace_.Ftrace(1);
  test::BinderTestTrace::Send(b, 1000, kTargetTid, 1, kServerPid, 0, false, 5);
  test::BinderTestTrace::Recv(b, 1010, kServerTid, 1);
  // A receive whose send record was evicted.
  test::BinderTestTrace::Recv(b, 1100, kServerTid, 99);
  test::BinderTestTrace::Send(b, 1200, kServerTid, 2, kTargetPid, kTargetTid,
                              true, 0);
  // Later, a clean transaction on the same thread gets its reply.
  test::BinderTestTrace::Send(b, 2000, kTargetTid, 3, kServerPid, 0, false, 5);
  test::BinderTestTrace::Recv(b, 2010, kServerTid, 3);
  test::BinderTestTrace::Send(b, 2200, kServerTid, 4, kTargetPid, kTargetTid,
                              true, 0);

  ASSERT_OK(Run());
  const auto& index = *context_.binder_transactions;
  ASSERT_EQ(index.size(), 2u);
  EXPECT_FALSE(index.Get(0)->reply.has_value());
  // The unknown receive bounds the first window (conservative).
  EXPECT_EQ(index.Get(0)->next_received_ts, 1100u);
  ASSERT_TRUE(index.Get(1)->reply.has_value());
  EXPECT_EQ(index.Get(1)->reply->sent_ts, 2200u);
}

TEST_F(BuildBinderTransactionsTest, AmbiguousDebugIdsAreNotJoined) {
  auto* b = trace_.Ftrace(1);
  test::BinderTestTrace::Send(b, 1000, kTargetTid, 5, kServerPid, 0, false, 5);
  test::BinderTestTrace::Send(b, 1001, kTargetTid, 5, kServerPid, 0, false, 5);
  test::BinderTestTrace::Recv(b, 1010, kServerTid, 5);
  ASSERT_OK(Run());
  EXPECT_EQ(context_.binder_transactions->size(), 0u);
}

TEST_F(BuildBinderTransactionsTest, ForkedTargetThreadClassifiedByInstance) {
  // Rebuild the timeline: target process 400 forked from zygote (pid 2) at
  // ts 50; its uid is only recorded at ts 5000 (after the send).
  context_.timeline = std::make_unique<ProcessThreadTimeline>();
  context_.timeline->AppendProcessRecord(Event::Open(0, 2, 1, 0), "zygote64");
  Event fork = Event::Open(50, 400, 2);
  fork.source = Event::Source::kNewTask;
  context_.timeline->Append(fork);
  Event thread = Event::Open(60, 401, 400);
  thread.source = Event::Source::kNewTask;
  context_.timeline->Append(thread);
  // Pre-specialization record (zygote uid / cmdline): ignored.
  context_.timeline->AppendProcessRecord(Event::Open(70, 400, 2, 0),
                                         "<pre-initialized>");
  context_.timeline->AppendProcessRecord(Event::Open(5000, 400, 2, kTargetUid),
                                         "com.example.target");
  context_.timeline->AppendProcessRecord(Event::Open(0, kServerPid, 1, 1000),
                                         "system_server");
  context_.timeline->Sort();

  auto* b = trace_.Ftrace(1);
  test::BinderTestTrace::Send(b, 1000, 401, 1, kServerPid, 0, false, 5);
  test::BinderTestTrace::Recv(b, 1010, kServerTid, 1);
  ASSERT_OK(Run());
  EXPECT_EQ(context_.binder_transactions->size(), 1u);
}

TEST(BinderTransactionIndexTest, EmptyIndex) {
  BinderTransactionIndex index;
  EXPECT_EQ(index.FindReceiverAt(1, 2, 3), nullptr);
  EXPECT_EQ(index.Get(0), nullptr);
}

TEST(IsBinderAidlServerSliceTest, Formats) {
  EXPECT_TRUE(
      RawBinderPrint::IsAidlServerSlice("AIDL::java::IFoo::bar::server"));
  EXPECT_TRUE(
      RawBinderPrint::IsAidlServerSlice("AIDL::cpp::IFoo::bar::cppServer"));
  EXPECT_TRUE(RawBinderPrint::IsAidlServerSlice("HIDL::IFoo::bar::server"));
  EXPECT_FALSE(
      RawBinderPrint::IsAidlServerSlice("AIDL::java::IFoo::bar::client"));
  EXPECT_FALSE(RawBinderPrint::IsAidlServerSlice("IFoo::bar::server"));
  EXPECT_FALSE(RawBinderPrint::IsAidlServerSlice("a|b::server"));
  EXPECT_FALSE(RawBinderPrint::IsAidlServerSlice(""));
  EXPECT_FALSE(RawBinderPrint::IsAidlServerSlice(
      "AIDL::" + std::string(257 - 14, 'x') + "::server"));
  EXPECT_TRUE(RawBinderPrint::IsAidlServerSlice(
      "AIDL::" + std::string(256 - 14, 'x') + "::server"));
}

TEST_F(BuildBinderTransactionsTest, ToProcTargetSetsReceiverIsTarget) {
  // Receiver tid 199 is not in the timeline, but kernel to_proc is kTargetPid.
  auto* b = trace_.Ftrace(1);
  test::BinderTestTrace::Send(b, 1000, kServerTid, 1, kTargetPid, 0, false, 4);
  test::BinderTestTrace::Recv(b, 1010, 199, 1);

  ASSERT_OK(Run());
  const auto& index = *context_.binder_transactions;
  ASSERT_EQ(index.size(), 1u);
  EXPECT_FALSE(index.Get(0)->sender_is_target);
  EXPECT_TRUE(index.Get(0)->receiver_is_target);
}

TEST_F(BuildBinderTransactionsTest,
       AttachesDirectChildAidlSliceAndDropsNested) {
  auto* b = trace_.Ftrace(1);
  // Txn 1 (sync with reply): direct child AIDL slice + nested inner AIDL slice.
  test::BinderTestTrace::Send(b, 1000, kTargetTid, 1, kServerPid, 0, false, 7);
  test::BinderTestTrace::Recv(b, 1010, kServerTid, 1);
  test::BinderTestTrace::Print(b, 1020, kServerTid,
                               "B|200|AIDL::java::IFoo::outer::server\n");
  test::BinderTestTrace::Print(b, 1020, kServerTid, "C|200|counter|1\n");
  test::BinderTestTrace::Print(b, 1030, kServerTid,
                               "B|200|AIDL::java::IBar::inner::server\n");
  test::BinderTestTrace::Print(b, 1040, kServerTid, "E|200\n");
  test::BinderTestTrace::Print(b, 1080, kServerTid, "E|200\n");
  test::BinderTestTrace::Send(b, 1100, kServerTid, 2, kTargetPid, kTargetTid,
                              true, 0);

  // Txn 2 (sync with reply): AIDL slice wrapped inside a non-AIDL slice inside
  // the reply window (depth 1 -> must NOT attach).
  test::BinderTestTrace::Send(b, 2000, kTargetTid, 3, kServerPid, 0, false, 8);
  test::BinderTestTrace::Recv(b, 2010, kServerTid, 3);
  test::BinderTestTrace::Print(b, 2020, kServerTid, "B|200|wrapper\n");
  test::BinderTestTrace::Print(b, 2030, kServerTid,
                               "B|200|AIDL::java::IFoo::wrapped::server\n");
  test::BinderTestTrace::Print(b, 2040, kServerTid, "E|200\n");
  test::BinderTestTrace::Print(b, 2050, kServerTid, "E|200\n");
  test::BinderTestTrace::Send(b, 2100, kServerTid, 4, kTargetPid, kTargetTid,
                              true, 0);

  // Txn 3 (sync without reply): open-ended window must NOT attach AIDL slice.
  test::BinderTestTrace::Send(b, 3000, kTargetTid, 5, kServerPid, 0, false, 9);
  test::BinderTestTrace::Recv(b, 3010, kServerTid, 5);
  test::BinderTestTrace::Print(b, 3020, kServerTid,
                               "B|200|AIDL::java::IFoo::noreply::server\n");
  test::BinderTestTrace::Print(b, 3050, kServerTid, "E|200\n");

  ASSERT_OK(Run());
  const auto& index = *context_.binder_transactions;
  ASSERT_EQ(index.size(), 3u);

  // Txn 1 attaches the direct-child outer slice (counter at 1020 does not
  // poison it) and ignores the nested inner slice.
  const auto* txn1 = index.Get(0);
  ASSERT_TRUE(txn1->server_aidl_slice.has_value());
  EXPECT_EQ(txn1->server_aidl_slice->begin_ts, 1020u);
  EXPECT_EQ(txn1->server_aidl_slice->end_ts, 1080u);
  EXPECT_EQ(index.FindByAtraceEventKey({kServerTid, 1020}), txn1);
  EXPECT_EQ(index.FindByAtraceEventKey({kServerTid, 1080}), txn1);
  EXPECT_EQ(index.FindByAtraceEventKey({kServerTid, 1030}), nullptr);

  // Txn 2 drops the depth-1 wrapped AIDL slice.
  EXPECT_FALSE(index.Get(1)->server_aidl_slice.has_value());
  EXPECT_EQ(index.FindByAtraceEventKey({kServerTid, 2030}), nullptr);

  // Txn 3 has no reply so no AIDL slice attaches.
  EXPECT_FALSE(index.Get(2)->server_aidl_slice.has_value());
  EXPECT_EQ(index.FindByAtraceEventKey({kServerTid, 3020}), nullptr);

  EXPECT_EQ(index.GetStats().kept_aidl_slices, 1u);
  EXPECT_EQ(index.GetStats().dropped_aidl_slices, 2u);
}

TEST_F(BuildBinderTransactionsTest,
       OnewayAttachesDirectChildAidlSliceBoundedByNextReceive) {
  auto* b = trace_.Ftrace(1);
  // Oneway 1: AIDL slice completes before next non-reply receive at 2010.
  test::BinderTestTrace::Send(b, 1000, kTargetTid, 1, kServerPid, 0, false, 5,
                              BuildBinderTransactions::kFlagOneway);
  test::BinderTestTrace::Recv(b, 1010, kServerTid, 1);
  test::BinderTestTrace::Print(b, 1020, kServerTid,
                               "B|200|AIDL::java::IFoo::async1::server\n");
  test::BinderTestTrace::Print(b, 1080, kServerTid, "E|200\n");

  // Oneway 2: AIDL slice spills past next non-reply receive at 3010 -> dropped.
  test::BinderTestTrace::Send(b, 2000, kTargetTid, 2, kServerPid, 0, false, 6,
                              BuildBinderTransactions::kFlagOneway);
  test::BinderTestTrace::Recv(b, 2010, kServerTid, 2);
  test::BinderTestTrace::Print(b, 2020, kServerTid,
                               "B|200|AIDL::java::IFoo::spill::server\n");

  // Oneway 3 (last receive on thread, next_received_ts == kNoTimestamp):
  // closes Oneway 2's spilled slice after 3010 (so Oneway 2 drops), and
  // attaches Oneway 3's own depth-0 AIDL slice cleanly.
  test::BinderTestTrace::Send(b, 3000, kTargetTid, 3, kServerPid, 0, false, 7,
                              BuildBinderTransactions::kFlagOneway);
  test::BinderTestTrace::Recv(b, 3010, kServerTid, 3);
  test::BinderTestTrace::Print(b, 3020, kServerTid, "E|200\n");
  test::BinderTestTrace::Print(b, 3030, kServerTid,
                               "B|200|AIDL::java::IFoo::asyncLast::server\n");
  test::BinderTestTrace::Print(b, 3090, kServerTid, "E|200\n");

  ASSERT_OK(Run());
  const auto& index = *context_.binder_transactions;
  ASSERT_EQ(index.size(), 3u);

  ASSERT_TRUE(index.Get(0)->server_aidl_slice.has_value());
  EXPECT_EQ(index.Get(0)->server_aidl_slice->begin_ts, 1020u);
  EXPECT_EQ(index.Get(0)->server_aidl_slice->end_ts, 1080u);

  EXPECT_FALSE(index.Get(1)->server_aidl_slice.has_value());

  EXPECT_EQ(index.Get(2)->next_received_ts, BinderTransaction::kNoTimestamp);
  EXPECT_EQ(index.Get(2)->server_end_cap(),
            std::optional<uint64_t>(BinderTransaction::kNoTimestamp));
  ASSERT_TRUE(index.Get(2)->server_aidl_slice.has_value());
  EXPECT_EQ(index.Get(2)->server_aidl_slice->begin_ts, 3030u);
  EXPECT_EQ(index.Get(2)->server_aidl_slice->end_ts, 3090u);

  EXPECT_EQ(index.GetStats().kept_aidl_slices, 2u);
  EXPECT_EQ(index.GetStats().dropped_aidl_slices, 1u);
}

TEST_F(BuildBinderTransactionsTest,
       PreWindowEnclosingSliceStillAllowsDirectChildOfReply) {
  auto* b = trace_.Ftrace(1);
  // Outer slice opened before binder_transaction_received (e.g. thread loop).
  test::BinderTestTrace::Print(b, 900, kServerTid, "B|200|BinderLoop\n");
  test::BinderTestTrace::Send(b, 1000, kTargetTid, 1, kServerPid, 0, false, 7);
  test::BinderTestTrace::Recv(b, 1010, kServerTid, 1);
  test::BinderTestTrace::Print(b, 1020, kServerTid,
                               "B|200|AIDL::java::IFoo::bar::server\n");
  test::BinderTestTrace::Print(b, 1080, kServerTid, "E|200\n");
  test::BinderTestTrace::Send(b, 1100, kServerTid, 2, kTargetPid, kTargetTid,
                              true, 0);
  test::BinderTestTrace::Print(b, 1200, kServerTid, "E|200\n");

  ASSERT_OK(Run());
  const auto& index = *context_.binder_transactions;
  ASSERT_EQ(index.size(), 1u);
  ASSERT_TRUE(index.Get(0)->server_aidl_slice.has_value());
  EXPECT_EQ(index.Get(0)->server_aidl_slice->begin_ts, 1020u);
  EXPECT_EQ(index.Get(0)->server_aidl_slice->end_ts, 1080u);
}

TEST_F(BuildBinderTransactionsTest,
       MalformedAndDuplicateTimestampPoisonStackUntilDrained) {
  auto* b = trace_.Ftrace(1);
  // Txn 1: poisoned by malformed print inside slice.
  test::BinderTestTrace::Send(b, 1000, kTargetTid, 1, kServerPid, 0, false, 7);
  test::BinderTestTrace::Recv(b, 1010, kServerTid, 1);
  test::BinderTestTrace::Print(b, 1020, kServerTid,
                               "B|200|AIDL::java::IFoo::bad::server\n");
  test::BinderTestTrace::Print(b, 1030, kServerTid, "B|corrupt\n");
  test::BinderTestTrace::Print(b, 1080, kServerTid, "E|200\n");
  test::BinderTestTrace::Send(b, 1100, kServerTid, 2, kTargetPid, kTargetTid,
                              true, 0);

  // Txn 2: poisoned by duplicate B/E timestamp on the same thread.
  test::BinderTestTrace::Send(b, 2000, kTargetTid, 3, kServerPid, 0, false, 8);
  test::BinderTestTrace::Recv(b, 2010, kServerTid, 3);
  test::BinderTestTrace::Print(b, 2020, kServerTid,
                               "B|200|AIDL::java::IFoo::dup::server\n");
  test::BinderTestTrace::Print(b, 2020, kServerTid, "B|200|other\n");
  test::BinderTestTrace::Print(b, 2040, kServerTid, "E|200\n");
  test::BinderTestTrace::Print(b, 2080, kServerTid, "E|200\n");
  test::BinderTestTrace::Send(b, 2100, kServerTid, 4, kTargetPid, kTargetTid,
                              true, 0);

  // Txn 3: after stack drained, pairing recovers cleanly.
  test::BinderTestTrace::Send(b, 3000, kTargetTid, 5, kServerPid, 0, false, 9);
  test::BinderTestTrace::Recv(b, 3010, kServerTid, 5);
  test::BinderTestTrace::Print(b, 3020, kServerTid,
                               "B|200|AIDL::java::IFoo::good::server\n");
  test::BinderTestTrace::Print(b, 3080, kServerTid, "E|200\n");
  test::BinderTestTrace::Send(b, 3100, kServerTid, 6, kTargetPid, kTargetTid,
                              true, 0);

  ASSERT_OK(Run());
  const auto& index = *context_.binder_transactions;
  ASSERT_EQ(index.size(), 3u);
  EXPECT_FALSE(index.Get(0)->server_aidl_slice.has_value());
  EXPECT_FALSE(index.Get(1)->server_aidl_slice.has_value());
  ASSERT_TRUE(index.Get(2)->server_aidl_slice.has_value());
  EXPECT_EQ(index.Get(2)->server_aidl_slice->begin_ts, 3020u);
  EXPECT_EQ(index.Get(2)->server_aidl_slice->end_ts, 3080u);
  EXPECT_EQ(index.GetStats().kept_aidl_slices, 1u);
  EXPECT_EQ(index.GetStats().dropped_aidl_slices, 2u);
}

// PROCESS INSTANCES (ProcessThreadTimeline)

TEST(TaskLifecycleTest, ForkBeforeUidRecorded) {
  ProcessThreadTimeline timeline;
  Event fork = Event::Open(50, 400, 2);
  fork.source = Event::Source::kNewTask;
  timeline.Append(fork);
  timeline.AppendProcessRecord(Event::Open(5000, 400, 2, kTargetUid),
                               "com.example.target");
  timeline.Sort();

  EXPECT_EQ(timeline.ProcessOf(400, 10), nullptr);  // Before fork.
  const auto* inst = timeline.ProcessOf(400, 100);
  ASSERT_NE(inst, nullptr);
  EXPECT_EQ(inst->Uid(), kTargetUid);
  EXPECT_EQ(inst->Name(), "com.example.target");
  // PidConnectsToUid now uses TaskLifecycle and also sees the retroactive uid
  // (fixes b/446994151).
  EXPECT_TRUE(timeline.PidConnectsToUid(100, 400, kTargetUid));
}

TEST(TaskLifecycleTest, PidReuseStartsNewInstance) {
  ProcessThreadTimeline timeline;
  timeline.AppendProcessRecord(Event::Open(10, 500, 2, kTargetUid), "target");
  timeline.Append(Event::Close(2000, 500));
  Event fork = Event::Open(2100, 500, 2);
  fork.source = Event::Source::kNewTask;
  timeline.Append(fork);
  timeline.AppendProcessRecord(Event::Open(2200, 500, 2, kOtherUid), "other");
  timeline.Sort();

  const auto* first = timeline.ProcessOf(500, 1000);
  ASSERT_NE(first, nullptr);
  EXPECT_EQ(first->Uid(), kTargetUid);
  EXPECT_EQ(timeline.ProcessOf(500, 2000), first);  // Inclusive.
  EXPECT_EQ(timeline.ProcessOf(500, 2050), nullptr);
  const auto* second = timeline.ProcessOf(500, 2150);
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(second->Uid(), kOtherUid);
  EXPECT_NE(first, second);
  EXPECT_EQ(second->Name(), "other");
}

TEST(TaskLifecycleTest, ZygoteRecordsIgnored) {
  ProcessThreadTimeline timeline;
  timeline.AppendProcessRecord(Event::Open(10, 600, 2, 0), "zygote64");
  timeline.AppendProcessRecord(Event::Open(20, 600, 2, kTargetUid), "target");
  timeline.Sort();
  const auto* inst = timeline.ProcessOf(600, 15);
  ASSERT_NE(inst, nullptr);
  EXPECT_EQ(inst->Uid(), kTargetUid);
  EXPECT_EQ(inst->Name(), "target");
}

TEST(TaskLifecycleTest, ConflictingUidsAreNotClassified) {
  ProcessThreadTimeline timeline;
  timeline.AppendProcessRecord(Event::Open(10, 700, 2, kTargetUid), "a");
  timeline.AppendProcessRecord(Event::Open(20, 700, 2, kOtherUid), "b");
  timeline.Sort();
  const auto* inst = timeline.ProcessOf(700, 15);
  ASSERT_NE(inst, nullptr);
  EXPECT_FALSE(inst->Uid().has_value());
  EXPECT_TRUE(inst->HasUidConflict());
  EXPECT_TRUE(inst->Name().empty());
  Context context;
  context.package_uid = kTargetUid;
  context.timeline = std::make_unique<ProcessThreadTimeline>();
  context.timeline->AppendProcessRecord(Event::Open(10, 700, 2, kTargetUid),
                                        "a");
  context.timeline->AppendProcessRecord(Event::Open(20, 700, 2, kOtherUid),
                                        "b");
  context.timeline->Sort();
  EXPECT_FALSE(PidConnectsToTargetUid(context, 700, 15));
}

TEST(TaskLifecycleTest, ThreadsBelongToTheirProcess) {
  ProcessThreadTimeline timeline;
  timeline.AppendProcessRecord(Event::Open(0, 100, 1, kTargetUid), "target");
  timeline.AppendProcessRecord(Event::Open(0, 200, 1, 1000), "system_server");
  timeline.Append(Event::Open(0, 101, 100));
  timeline.Append(Event::Open(0, 102, 101));  // Created by thread 101.
  timeline.Append(Event::Open(0, 201, 200));
  timeline.Sort();

  const auto* p100 = timeline.ProcessOf(100, 5);
  const auto* p200 = timeline.ProcessOf(200, 5);
  ASSERT_NE(p100, nullptr);
  ASSERT_NE(p200, nullptr);
  EXPECT_EQ(p100->pid, 100);
  EXPECT_EQ(p200->pid, 200);
  EXPECT_EQ(timeline.ProcessOf(101, 5), p100);
  EXPECT_EQ(timeline.ProcessOf(102, 5), p100);
  EXPECT_EQ(timeline.ProcessOf(201, 5), p200);
  EXPECT_EQ(timeline.ProcessOf(999, 5), nullptr);
}

}  // namespace
}  // namespace perfetto::trace_redaction
