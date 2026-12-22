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

#include "src/trace_redaction/populate_binder_anonymization.h"

#include <memory>
#include <string>

#include "perfetto/ext/base/status_macros.h"
#include "src/base/test/status_matchers.h"
#include "src/trace_redaction/binder_test_trace.h"
#include "src/trace_redaction/binder_transaction_index.h"
#include "src/trace_redaction/build_binder_transactions.h"
#include "src/trace_redaction/collect_binder_transactions.h"
#include "src/trace_redaction/collect_system_info.h"
#include "src/trace_redaction/process_thread_timeline.h"
#include "src/trace_redaction/trace_redaction_framework.h"
#include "test/gtest_and_gmock.h"

#include "protos/perfetto/trace/trace_packet.pbzero.h"

namespace perfetto::trace_redaction {
namespace {

using Event = ProcessThreadTimeline::Event;
using T = test::BinderTestTrace;

constexpr uint64_t kTargetUid = 10100;
constexpr uint64_t kOtherUid = 10200;

constexpr int32_t kTargetPid = 100;
constexpr int32_t kTargetTid = 101;
constexpr int32_t kTarget2Pid = 150;
constexpr int32_t kTarget2Tid = 151;
constexpr int32_t kServerPid = 200;
constexpr int32_t kServerTid = 201;
constexpr int32_t kServerTid2 = 202;
constexpr int32_t kOtherPid = 300;
constexpr int32_t kOtherTid = 301;

constexpr char kServerName[] = "AIDL::java::IActivityManager::getFoo::server";

class PopulateBinderAnonymizationTest : public testing::Test {
 protected:
  void SetUp() override {
    // Binder mode: one trace_config enabling the "aidl" atrace category.
    trace_.AddTraceConfig(T::V2Layout());
    context_.package_uid = kTargetUid;
    context_.timeline = std::make_unique<ProcessThreadTimeline>();
    auto& timeline = *context_.timeline;
    timeline.AppendProcessRecord(Event::Open(0, kTargetPid, 1, kTargetUid),
                                 "com.example.target");
    timeline.Append(Event::Open(0, kTargetTid, kTargetPid));
    timeline.AppendProcessRecord(Event::Open(0, kTarget2Pid, 1, kTargetUid),
                                 "com.example.target:remote");
    timeline.Append(Event::Open(0, kTarget2Tid, kTarget2Pid));
    timeline.AppendProcessRecord(Event::Open(0, kServerPid, 1, 1000),
                                 "system_server");
    timeline.Append(Event::Open(0, kServerTid, kServerPid));
    timeline.Append(Event::Open(0, kServerTid2, kServerPid));
    timeline.AppendProcessRecord(Event::Open(0, kOtherPid, 1, kOtherUid),
                                 "com.other");
    timeline.Append(Event::Open(0, kOtherTid, kOtherPid));
    timeline.Sort();

    context_.system_info.emplace();
    context_.system_info->ReserveCpu(1);
    ASSERT_OK(BuildSyntheticThreads().Build(&context_));
  }

  base::Status Run() {
    CollectBinderTransactions collect;
    RETURN_IF_ERROR(collect.Begin(&context_));
    for (const auto& packet : trace_.trace()->packet()) {
      auto bytes = packet.SerializeAsString();
      protos::pbzero::TracePacket::Decoder decoder(bytes);
      RETURN_IF_ERROR(collect.Collect(decoder, &context_));
    }
    RETURN_IF_ERROR(collect.End(&context_));
    RETURN_IF_ERROR(BuildBinderTransactions().Build(&context_));
    return PopulateBinderAnonymization().Build(&context_);
  }

  const BinderTransactionIndex::Stats& stats() const {
    return context_.binder_transactions->GetStats();
  }

  const BinderTransaction* FindTxn(int32_t debug_id) const {
    return context_.binder_transactions->FindByDebugId(debug_id);
  }

  const BinderTransaction* FindPrintTxn(int32_t tid, uint64_t ts) const {
    return context_.binder_transactions->FindByAtraceEventKey({tid, ts});
  }

  // Process synthetic thread name, or empty.
  std::string ThreadName(int32_t tid) const {
    for (const auto* thread :
         context_.synthetic_process->ProcessThreadsSortedByTid()) {
      if (thread->tid == tid) {
        return thread->name;
      }
    }
    return {};
  }

  int32_t synth_tgid() const { return context_.synthetic_process->tgid(); }

  // Outgoing sync call: target -> server thread kServerTid, received at 1010,
  // replied at 1500.
  void AddOutgoingSync(protos::gen::FtraceEventBundle* b) {
    T::Send(b, 1000, kTargetTid, 11, kServerPid, 0, false, 7, 0, 777);
    T::Alloc(b, 1001, kTargetTid, 11);
    T::Recv(b, 1010, kServerTid, 11);
    T::Send(b, 1500, kServerTid, 12, kTargetPid, kTargetTid, true, 0);
    T::Alloc(b, 1501, kServerTid, 12);
    T::Recv(b, 1510, kTargetTid, 12);
  }

  Context context_;
  T trace_;
};

TEST_F(PopulateBinderAnonymizationTest, OutgoingSyncKeepsSixEventsAnonymized) {
  AddOutgoingSync(trace_.Ftrace(1));
  ASSERT_OK(Run());

  EXPECT_EQ(stats().kept_kernel_events, 6u);
  EXPECT_EQ(stats().kept_transactions, 1u);
  EXPECT_FALSE(context_.raw_binder_records.has_value());

  const BinderTransaction* txn = FindTxn(11);
  ASSERT_NE(txn, nullptr);
  EXPECT_EQ(FindTxn(12), txn);
  ASSERT_TRUE(txn->anonymized.has_value());
  const auto& anon = *txn->anonymized;

  // Target thread keeps its pid; the foreign server thread is synthetic.
  EXPECT_EQ(anon.sender_tid, kTargetTid);
  EXPECT_EQ(anon.reply_receiver_tid, kTargetTid);
  const int32_t server = anon.receiver_tid;
  EXPECT_NE(server, kServerTid);
  EXPECT_TRUE(IsProcessSyntheticTid(context_, server));
  EXPECT_EQ(ThreadName(server), "system_server");

  // Foreign to_proc -> synthetic process; target to_proc / to_thread stay.
  EXPECT_EQ(anon.to_proc, synth_tgid());
  EXPECT_EQ(anon.to_thread, 0);
  EXPECT_EQ(anon.reply_to_proc, kTargetPid);
  EXPECT_EQ(anon.reply_to_thread, kTargetTid);

  // Dense renumbering for request and reply.
  EXPECT_EQ(anon.request_debug_id, BinderTransactionIndex::kDebugIdBase);
  EXPECT_EQ(anon.reply_debug_id, BinderTransactionIndex::kDebugIdBase + 1);
}

TEST_F(PopulateBinderAnonymizationTest, OnewayKeepsRequestOnly) {
  auto* b = trace_.Ftrace(1);
  T::Send(b, 1000, kTargetTid, 11, kServerPid, 0, false, 7,
          BuildBinderTransactions::kFlagOneway);
  T::Alloc(b, 1001, kTargetTid, 11);
  T::Recv(b, 1010, kServerTid, 11);
  ASSERT_OK(Run());
  EXPECT_EQ(stats().kept_kernel_events, 3u);
  const BinderTransaction* txn = FindTxn(11);
  ASSERT_NE(txn, nullptr);
  EXPECT_TRUE(txn->anonymized.has_value());
  EXPECT_FALSE(txn->reply.has_value());
}

TEST_F(PopulateBinderAnonymizationTest, NestedCallBackIntoTarget) {
  auto* b = trace_.Ftrace(1);
  // A: target -> server.
  T::Send(b, 1000, kTargetTid, 1, kServerPid, 0, false, 5);
  T::Recv(b, 1010, kServerTid, 1);
  // B: server -> target (nested), target replies.
  T::Send(b, 1100, kServerTid, 2, kTargetPid, kTargetTid, false, 9);
  T::Recv(b, 1110, kTargetTid, 2);
  T::Send(b, 1200, kTargetTid, 3, kServerPid, kServerTid, true, 0);
  T::Recv(b, 1210, kServerTid, 3);
  // Reply to A.
  T::Send(b, 1300, kServerTid, 4, kTargetPid, kTargetTid, true, 0);
  T::Recv(b, 1310, kTargetTid, 4);
  ASSERT_OK(Run());

  EXPECT_EQ(stats().kept_transactions, 2u);
  EXPECT_EQ(stats().kept_kernel_events, 8u);
  const BinderTransaction* a = FindTxn(1);
  const BinderTransaction* b_txn = FindTxn(2);
  ASSERT_TRUE(a && b_txn && a->anonymized && b_txn->anonymized);

  // One synthetic thread for the server thread across both transactions.
  EXPECT_EQ(b_txn->anonymized->sender_tid, a->anonymized->receiver_tid);
  EXPECT_EQ(b_txn->anonymized->reply_receiver_tid, a->anonymized->receiver_tid);
  EXPECT_EQ(b_txn->anonymized->to_proc, kTargetPid);
  EXPECT_EQ(b_txn->anonymized->to_thread, kTargetTid);
  EXPECT_EQ(b_txn->anonymized->reply_to_proc, synth_tgid());
  EXPECT_EQ(b_txn->anonymized->reply_to_thread, a->anonymized->receiver_tid);
  // A: ids 1, 2; B: ids 3, 4 (request send order).
  EXPECT_EQ(a->anonymized->request_debug_id, 1);
  EXPECT_EQ(a->anonymized->reply_debug_id, 2);
  EXPECT_EQ(b_txn->anonymized->request_debug_id, 3);
  EXPECT_EQ(b_txn->anonymized->reply_debug_id, 4);
}

TEST_F(PopulateBinderAnonymizationTest, IncomingCallerMovesToSyntheticThread) {
  auto* b = trace_.Ftrace(1);
  T::Send(b, 1000, kServerTid, 1, kTargetPid, 0, false, 4);
  T::Alloc(b, 1001, kServerTid, 1);
  T::Recv(b, 1010, kTargetTid, 1);
  T::Send(b, 1100, kTargetTid, 2, kServerPid, kServerTid, true, 0);
  T::Recv(b, 1110, kServerTid, 2);
  ASSERT_OK(Run());

  const BinderTransaction* txn = FindTxn(1);
  ASSERT_TRUE(txn && txn->anonymized);
  const auto& anon = *txn->anonymized;
  const int32_t caller = anon.sender_tid;
  EXPECT_TRUE(IsProcessSyntheticTid(context_, caller));
  EXPECT_EQ(anon.reply_receiver_tid, caller);
  EXPECT_EQ(ThreadName(caller), "system_server");
  EXPECT_EQ(anon.to_proc, kTargetPid);
  EXPECT_EQ(anon.receiver_tid, kTargetTid);
  EXPECT_EQ(anon.reply_to_proc, synth_tgid());
  EXPECT_EQ(anon.reply_to_thread, caller);
}

TEST_F(PopulateBinderAnonymizationTest, TargetToTargetKeepsRealIds) {
  auto* b = trace_.Ftrace(1);
  T::Send(b, 1000, kTargetTid, 1, kTarget2Pid, 0, false, 4);
  T::Recv(b, 1010, kTarget2Tid, 1);
  T::Send(b, 1100, kTarget2Tid, 2, kTargetPid, kTargetTid, true, 0);
  T::Recv(b, 1110, kTargetTid, 2);
  ASSERT_OK(Run());
  EXPECT_EQ(stats().kept_kernel_events, 4u);
  EXPECT_EQ(context_.synthetic_process->process_thread_count(), 0u);
  const BinderTransaction* txn = FindTxn(1);
  ASSERT_TRUE(txn && txn->anonymized);
  EXPECT_EQ(txn->anonymized->to_proc, kTarget2Pid);
  EXPECT_EQ(txn->anonymized->receiver_tid, kTarget2Tid);
}

TEST_F(PopulateBinderAnonymizationTest, ForeignToForeignDropped) {
  auto* b = trace_.Ftrace(1);
  T::Send(b, 1000, kOtherTid, 1, kServerPid, 0, false, 4);
  T::Recv(b, 1010, kServerTid, 1);
  T::Send(b, 1100, kServerTid, 2, kOtherPid, kOtherTid, true, 0);
  T::Recv(b, 1110, kOtherTid, 2);
  ASSERT_OK(Run());
  EXPECT_EQ(stats().kept_kernel_events, 0u);
  EXPECT_EQ(context_.synthetic_process->process_thread_count(), 0u);
}

TEST_F(PopulateBinderAnonymizationTest, PidReuseWithConflictingUidIsNotTarget) {
  // pid 500 has a target-uid record, but a later record (pid reused while the
  // lifecycle events were lost) has another uid: conflict -> not target.
  context_.timeline = std::make_unique<ProcessThreadTimeline>();
  auto& timeline = *context_.timeline;
  timeline.AppendProcessRecord(Event::Open(0, 500, 1, kTargetUid),
                               "com.example.target");
  timeline.AppendProcessRecord(Event::Open(5000, 500, 1, kOtherUid),
                               "com.other");
  timeline.AppendProcessRecord(Event::Open(0, kServerPid, 1, 1000),
                               "system_server");
  timeline.Append(Event::Open(0, kServerTid, kServerPid));
  timeline.Sort();
  ASSERT_FALSE(PidConnectsToTargetUid(context_, 500, 1000));

  auto* b = trace_.Ftrace(1);
  T::Send(b, 1000, 500, 1, kServerPid, 0, false, 4);
  T::Recv(b, 1010, kServerTid, 1);
  ASSERT_OK(Run());
  EXPECT_EQ(stats().kept_kernel_events, 0u);
}

TEST_F(PopulateBinderAnonymizationTest,
       ToProcTargetKeepsReceiverTidUnanonymized) {
  auto* b = trace_.Ftrace(1);
  // Receiver tid 199 is not in the timeline, but kernel to_proc is kTargetPid.
  T::Send(b, 1000, kServerTid, 1, kTargetPid, 0, false, 4);
  T::Recv(b, 1010, 199, 1);
  ASSERT_OK(Run());
  const BinderTransaction* txn = FindTxn(1);
  ASSERT_TRUE(txn && txn->anonymized);
  EXPECT_TRUE(txn->receiver_is_target);
  EXPECT_EQ(txn->anonymized->receiver_tid, 199);
  EXPECT_EQ(txn->anonymized->to_proc, kTargetPid);
  EXPECT_TRUE(IsProcessSyntheticTid(context_, txn->anonymized->sender_tid));
}

// ATRACE

TEST_F(PopulateBinderAnonymizationTest,
       KeepsVerifiedServerSliceWithForgedTgid) {
  auto* b = trace_.Ftrace(1);
  AddOutgoingSync(b);
  // The text tgid is forged (kOtherPid): never trusted.
  T::Begin(b, 1020, kServerTid, kOtherPid, kServerName);
  T::End(b, 1400, kServerTid, kOtherPid);
  ASSERT_OK(Run());

  const BinderTransaction* txn = FindTxn(11);
  ASSERT_TRUE(txn && txn->anonymized && txn->server_aidl_slice.has_value());
  EXPECT_EQ(txn->receiver_tid, kServerTid);
  EXPECT_EQ(txn->server_aidl_slice->begin_ts, 1020u);
  EXPECT_EQ(txn->server_aidl_slice->end_ts, 1400u);
  EXPECT_EQ(FindPrintTxn(kServerTid, 1020), txn);
  EXPECT_EQ(FindPrintTxn(kServerTid, 1400), txn);
  EXPECT_EQ(stats().kept_aidl_slices, 1u);
}

TEST_F(PopulateBinderAnonymizationTest, CppAndNdkServerNames) {
  auto* b = trace_.Ftrace(1);
  AddOutgoingSync(b);
  T::Begin(b, 1020, kServerTid, kServerPid, "AIDL::cpp::IFoo::bar::cppServer");
  T::End(b, 1400, kServerTid, kServerPid);
  ASSERT_OK(Run());
  EXPECT_NE(FindPrintTxn(kServerTid, 1020), nullptr);
}

TEST_F(PopulateBinderAnonymizationTest, NonServerNamesAndOtherThreadsNotKept) {
  auto* b = trace_.Ftrace(1);
  AddOutgoingSync(b);
  T::Begin(b, 1020, kServerTid, kServerPid, "AIDL::java::IFoo::bar::client");
  T::End(b, 1400, kServerTid, kServerPid);
  // Server slice on another thread of the server (no kernel proof).
  T::Begin(b, 1020, kServerTid2, kServerPid, kServerName);
  T::End(b, 1400, kServerTid2, kServerPid);
  ASSERT_OK(Run());
  EXPECT_EQ(stats().kept_aidl_slices, 0u);
  EXPECT_EQ(FindPrintTxn(kServerTid, 1020), nullptr);
  EXPECT_EQ(FindPrintTxn(kServerTid2, 1020), nullptr);
}

TEST_F(PopulateBinderAnonymizationTest, EndAfterCapDropsBoth) {
  auto* b = trace_.Ftrace(1);
  AddOutgoingSync(b);
  T::Begin(b, 1020, kServerTid, kServerPid, kServerName);
  T::End(b, 1600, kServerTid, kServerPid);  // After the reply (1500).
  ASSERT_OK(Run());
  EXPECT_EQ(stats().kept_aidl_slices, 0u);
  EXPECT_EQ(stats().dropped_aidl_slices, 1u);
  EXPECT_EQ(FindPrintTxn(kServerTid, 1020), nullptr);
}

TEST_F(PopulateBinderAnonymizationTest, BeginOutsideWindowNotKept) {
  auto* b = trace_.Ftrace(1);
  AddOutgoingSync(b);
  T::Begin(b, 1005, kServerTid, kServerPid, kServerName);  // Before receive.
  T::End(b, 1400, kServerTid, kServerPid);
  ASSERT_OK(Run());
  EXPECT_EQ(stats().kept_aidl_slices, 0u);
  EXPECT_EQ(FindPrintTxn(kServerTid, 1005), nullptr);
}

TEST_F(PopulateBinderAnonymizationTest,
       InterleavedOtherCategoriesPairCorrectly) {
  auto* b = trace_.Ftrace(1);
  AddOutgoingSync(b);
  T::Begin(b, 1020, kServerTid, kServerPid, kServerName);
  T::Begin(b, 1030, kServerTid, kServerPid, "inner work");
  T::Print(b, 1035, kServerTid, "C|200|counter|5");
  T::Print(b, 1036, kServerTid, "S|200|async|1");
  T::End(b, 1040, kServerTid, kServerPid);  // Closes "inner work".
  T::End(b, 1050, kServerTid, kServerPid);  // Closes the server slice.
  ASSERT_OK(Run());
  EXPECT_EQ(stats().kept_aidl_slices, 1u);
  EXPECT_NE(FindPrintTxn(kServerTid, 1020), nullptr);
  EXPECT_NE(FindPrintTxn(kServerTid, 1050), nullptr);
  EXPECT_EQ(FindPrintTxn(kServerTid, 1030), nullptr);
  EXPECT_EQ(FindPrintTxn(kServerTid, 1040), nullptr);
  EXPECT_EQ(FindPrintTxn(kServerTid, 1035), nullptr);
}

TEST_F(PopulateBinderAnonymizationTest, FirstBeginPerTransactionOnly) {
  auto* b = trace_.Ftrace(1);
  AddOutgoingSync(b);
  T::Begin(b, 1020, kServerTid, kServerPid, kServerName);
  T::End(b, 1100, kServerTid, kServerPid);
  T::Begin(b, 1200, kServerTid, kServerPid, kServerName);
  T::End(b, 1300, kServerTid, kServerPid);
  ASSERT_OK(Run());
  EXPECT_EQ(stats().kept_aidl_slices, 1u);
  EXPECT_NE(FindPrintTxn(kServerTid, 1020), nullptr);
  EXPECT_EQ(FindPrintTxn(kServerTid, 1200), nullptr);
  EXPECT_EQ(stats().dropped_aidl_slices, 1u);
}

TEST_F(PopulateBinderAnonymizationTest, MalformedPoisonsUntilStackEmpties) {
  auto* b = trace_.Ftrace(1);
  AddOutgoingSync(b);
  // Second outgoing call to the same server thread.
  T::Send(b, 2000, kTargetTid, 21, kServerPid, 0, false, 7);
  T::Recv(b, 2010, kServerTid, 21);
  T::Send(b, 2500, kServerTid, 22, kTargetPid, kTargetTid, true, 0);

  T::Begin(b, 1020, kServerTid, kServerPid, kServerName);
  T::Print(b, 1030, kServerTid, "B|oops");  // Malformed: poisons.
  T::End(b, 1040, kServerTid, kServerPid);
  T::End(b, 1050, kServerTid, kServerPid);
  // Stack is empty again: the next transaction's slice is kept.
  T::Begin(b, 2020, kServerTid, kServerPid, kServerName);
  T::End(b, 2400, kServerTid, kServerPid);
  ASSERT_OK(Run());
  EXPECT_EQ(FindPrintTxn(kServerTid, 1020), nullptr);
  EXPECT_EQ(FindPrintTxn(kServerTid, 1050), nullptr);
  EXPECT_NE(FindPrintTxn(kServerTid, 2020), nullptr);
  EXPECT_NE(FindPrintTxn(kServerTid, 2400), nullptr);
  EXPECT_EQ(stats().dropped_aidl_slices, 1u);
}

TEST_F(PopulateBinderAnonymizationTest, UnclosedBeginDropped) {
  auto* b = trace_.Ftrace(1);
  AddOutgoingSync(b);
  T::Begin(b, 1020, kServerTid, kServerPid, kServerName);
  ASSERT_OK(Run());
  EXPECT_EQ(stats().kept_aidl_slices, 0u);
  EXPECT_EQ(stats().dropped_aidl_slices, 1u);
}

TEST_F(PopulateBinderAnonymizationTest, CounterAtSameTimestampDoesNotPoison) {
  auto* b = trace_.Ftrace(1);
  AddOutgoingSync(b);
  T::Begin(b, 1020, kServerTid, kServerPid, kServerName);
  T::Print(b, 1020, kServerTid, "C|200|counter|1");
  T::End(b, 1400, kServerTid, kServerPid);
  ASSERT_OK(Run());
  EXPECT_EQ(stats().kept_aidl_slices, 1u);
}

TEST_F(PopulateBinderAnonymizationTest, DuplicateBeTimestampDropsBoth) {
  auto* b = trace_.Ftrace(1);
  AddOutgoingSync(b);
  T::Begin(b, 1020, kServerTid, kServerPid, kServerName);
  T::Begin(b, 1020, kServerTid, kServerPid, "other");
  T::End(b, 1300, kServerTid, kServerPid);
  T::End(b, 1400, kServerTid, kServerPid);
  ASSERT_OK(Run());
  EXPECT_EQ(stats().kept_aidl_slices, 0u);
}

TEST_F(PopulateBinderAnonymizationTest, IncomingCallerAtraceNeverKept) {
  auto* b = trace_.Ftrace(1);
  T::Send(b, 1000, kServerTid, 1, kTargetPid, 0, false, 4);
  T::Recv(b, 1010, kTargetTid, 1);
  T::Send(b, 1100, kTargetTid, 2, kServerPid, kServerTid, true, 0);
  T::Recv(b, 1110, kServerTid, 2);
  // NDK client slice on the foreign caller thread.
  T::Begin(b, 990, kServerTid, kServerPid, "AIDL::ndk::IFoo::bar::server");
  T::End(b, 1120, kServerTid, kServerPid);
  // The target's own server slice: untouched (not in the keep set).
  T::Begin(b, 1020, kTargetTid, kTargetPid, kServerName);
  T::End(b, 1090, kTargetTid, kTargetPid);
  ASSERT_OK(Run());
  EXPECT_EQ(stats().kept_aidl_slices, 0u);
}

// BINDER MODE (decided from the trace_config)

TEST_F(PopulateBinderAnonymizationTest, AidlConfigEnablesBinderMode) {
  AddOutgoingSync(trace_.Ftrace(1));
  ASSERT_OK(Run());
  EXPECT_TRUE(context_.binder_enabled);
  EXPECT_EQ(stats().kept_kernel_events, 6u);
}

class BinderModeTest : public PopulateBinderAnonymizationTest {
 protected:
  // Replaces the fixture's trace (aidl config) with one without it.
  void Reset() { trace_ = T(); }

  void ExpectDisabled() {
    AddOutgoingSync(trace_.Ftrace(1));
    ASSERT_OK(Run());
    EXPECT_FALSE(context_.binder_enabled);
    EXPECT_FALSE(context_.raw_binder_records.has_value());
    EXPECT_EQ(context_.binder_transactions->size(), 0u);
    EXPECT_EQ(context_.synthetic_process->process_thread_count(), 0u);
  }
};

TEST_F(BinderModeTest, NoTraceConfigDisables) {
  Reset();
  ExpectDisabled();
}

TEST_F(BinderModeTest, BinderDriverWithoutAidlDisables) {
  Reset();
  trace_.AddTraceConfig(T::V2Layout(/*aidl=*/false));
  ExpectDisabled();
}

TEST_F(BinderModeTest, FastSkipsFtraceOnceNoAidlConfigSeen) {
  Reset();
  trace_.AddTraceConfig(T::V2Layout(/*aidl=*/false));
  auto* b = trace_.Ftrace(1);
  AddOutgoingSync(b);
  T::Begin(b, 1020, kServerTid, kServerPid, kServerName);
  T::End(b, 1490, kServerTid, kServerPid);

  CollectBinderTransactions collect;
  ASSERT_OK(collect.Begin(&context_));
  for (const auto& packet : trace_.trace()->packet()) {
    auto bytes = packet.SerializeAsString();
    protos::pbzero::TracePacket::Decoder decoder(bytes);
    ASSERT_OK(collect.Collect(decoder, &context_));
  }
  // Collector skipped decoding the ftrace packet before End() even ran.
  ASSERT_TRUE(context_.raw_binder_records.has_value());
  EXPECT_TRUE(context_.raw_binder_records->config_seen);
  EXPECT_FALSE(context_.binder_enabled);
  EXPECT_TRUE(context_.raw_binder_records->messages_by_debug_id.empty());
  EXPECT_TRUE(context_.raw_binder_records->raw_atrace_prints_by_tid.empty());
  ASSERT_OK(collect.End(&context_));
  EXPECT_FALSE(context_.raw_binder_records.has_value());
}

TEST_F(BinderModeTest, AidlTraceConfigAfterFtraceStillEnables) {
  Reset();
  auto* b = trace_.Ftrace(1);
  AddOutgoingSync(b);
  T::Begin(b, 1020, kServerTid, kServerPid, kServerName);
  T::End(b, 1490, kServerTid, kServerPid);
  trace_.AddTraceConfig(T::V2Layout(/*aidl=*/true));
  ASSERT_OK(Run());
  EXPECT_TRUE(context_.binder_enabled);
  EXPECT_EQ(stats().kept_kernel_events, 6u);
  EXPECT_EQ(stats().kept_aidl_slices, 1u);
}

TEST_F(BinderModeTest, AidlOutsideLinuxFtraceDisables) {
  Reset();
  trace_.AddTraceConfig({{"linux.process_stats", 0, {}, {}},
                         {"linux.ftrace", 1, {"sched/sched_switch"}, {}}});
  ExpectDisabled();
}

TEST_F(BinderModeTest, UntrustedTraceConfigDoesNotEnable) {
  Reset();
  trace_.AddTraceConfig(T::V2Layout());
  trace_.trace()->mutable_packet()->back().set_trusted_uid(10100);
  ExpectDisabled();
}

TEST_F(BinderModeTest, AppTraceConfigCannotDisable) {
  // A second trace_config written by an app is ignored (not counted).
  trace_.AddTraceConfig(T::V2Layout(/*aidl=*/false));
  trace_.trace()->mutable_packet()->back().set_trusted_uid(10100);
  AddOutgoingSync(trace_.Ftrace(1));
  ASSERT_OK(Run());
  EXPECT_TRUE(context_.binder_enabled);
}

TEST_F(BinderModeTest, OnlyTracedProbesFtraceIsCollected) {
  // The same kernel events written by another system uid are ignored.
  AddOutgoingSync(trace_.Ftrace(1));
  for (auto& packet : *trace_.trace()->mutable_packet()) {
    if (packet.has_ftrace_events()) {
      packet.set_trusted_uid(1000);
    }
  }
  ASSERT_OK(Run());
  EXPECT_TRUE(context_.binder_enabled);
  EXPECT_EQ(stats().kept_kernel_events, 0u);
}

TEST(TraceConfigRequestsAidlTest, OnlyLinuxFtraceAtraceCategories) {
  auto requests = [](const std::vector<test::TestDataSource>& sources) {
    T trace;
    trace.AddTraceConfig(sources);
    auto bytes = trace.trace()->packet()[0].trace_config().SerializeAsString();
    return TraceConfigRequestsAidl(protozero::ConstBytes{
        reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()});
  };
  EXPECT_TRUE(requests(T::V2Layout()));
  EXPECT_FALSE(requests(T::V2Layout(/*aidl=*/false)));
  EXPECT_FALSE(requests({{"linux.ftrace", 1, {"aidl"}, {}}}));
  EXPECT_TRUE(requests(
      {{"linux.ftrace", 2, {}, {"gfx"}}, {"linux.ftrace", 1, {}, {"aidl"}}}));
}

}  // namespace
}  // namespace perfetto::trace_redaction
