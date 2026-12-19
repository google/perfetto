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

#include <cstring>
#include <memory>
#include <string>

#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/temp_file.h"
#include "perfetto/trace_processor/trace_processor.h"
#include "src/base/test/status_matchers.h"
#include "src/trace_redaction/binder_test_trace.h"
#include "src/trace_redaction/build_binder_transactions.h"
#include "src/trace_redaction/trace_redaction_framework.h"
#include "src/trace_redaction/trace_redactor.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_redaction {
namespace {

using T = test::BinderTestTrace;

constexpr char kTargetPackage[] = "com.example.target";
constexpr int32_t kTargetUid = 10100;
constexpr int32_t kOtherUid = 10200;
constexpr int32_t kSystemUid = 1000;
constexpr int32_t kTargetPid = 100;
constexpr int32_t kTargetTid = 101;
constexpr int32_t kServerPid = 200;
constexpr int32_t kServerTid = 201;
constexpr int32_t kServerTid2 = 202;
constexpr int32_t kOtherPid = 300;
constexpr int32_t kOtherTid = 301;

// Kernel values that must not survive redaction.
constexpr int32_t kTargetNode = 777777;
constexpr int32_t kDebugIdBase = 900000;

constexpr char kOutgoingServer[] =
    "AIDL::java::IActivityManager::getRunningAppProcesses::server";
constexpr char kIncomingServer[] = "AIDL::java::IAppCallback::onEvent::server";
constexpr char kForeignServer[] = "AIDL::java::IFoo::other::server";

// Synthetic multi-process trace: target app, system_server, another app.
//  - outgoing sync call target -> system_server, with a verified AIDL slice;
//  - incoming sync call system_server -> target, with the target's own AIDL
//    slice;
//  - a foreign <-> foreign call (other app -> system_server), with an AIDL
//    slice.
// With `aidl`, the trace_config enables the "aidl" atrace category (binder
// mode); otherwise it only has "binder_driver" (base behavior). With
// `lifecycle_layout`, lifecycle events have their own linux.ftrace instance
// and buffer (V2Layout); otherwise they are in the data buffer (BaseLayout).
std::string BuildTrace(const std::vector<std::pair<bool, bool>>& buffer_loss,
                       bool aidl = true,
                       bool lifecycle_layout = true) {
  T trace;
  auto config = lifecycle_layout ? T::V2Layout(aidl) : T::BaseLayout(aidl);
  trace.AddTraceConfig(config);
  trace.AddPackages({{kTargetPackage, kTargetUid}, {"com.other", kOtherUid}});
  trace.AddProcessTree(10,
                       {{kTargetPid, 1, kTargetUid, kTargetPackage},
                        {kServerPid, 1, kSystemUid, "system_server"},
                        {kOtherPid, 1, kOtherUid, "com.other"}},
                       {{kTargetTid, kTargetPid},
                        {kServerTid, kServerPid},
                        {kServerTid2, kServerPid},
                        {kOtherTid, kOtherPid}});
  auto* b = trace.Ftrace(1000);
  const int32_t d = kDebugIdBase;

  // Outgoing: target -> system_server.
  T::Send(b, 1000, kTargetTid, d + 1, kServerPid, 0, false, 7, 0, kTargetNode);
  T::Alloc(b, 1001, kTargetTid, d + 1);
  T::Recv(b, 1010, kServerTid, d + 1);
  T::SetPriority(b, 1011, kServerTid);
  // Forged tgid in the text (another app's pid).
  T::Begin(b, 1020, kServerTid, kOtherPid, kOutgoingServer);
  T::Print(b, 1030, kServerTid, "C|200|counter|3");
  T::End(b, 1400, kServerTid, kOtherPid);
  T::Send(b, 1500, kServerTid, d + 2, kTargetPid, kTargetTid, true, 0);
  T::Alloc(b, 1501, kServerTid, d + 2);
  T::Recv(b, 1510, kTargetTid, d + 2);

  // Incoming: system_server -> target.
  T::Begin(b, 1990, kServerTid2, kServerPid, "AIDL::ndk::IAppCallback::client");
  T::Send(b, 2000, kServerTid2, d + 3, kTargetPid, 0, false, 3, 0, kTargetNode);
  T::Alloc(b, 2001, kServerTid2, d + 3);
  T::Recv(b, 2010, kTargetTid, d + 3);
  T::Begin(b, 2020, kTargetTid, kTargetPid, kIncomingServer);
  T::End(b, 2090, kTargetTid, kTargetPid);
  T::Send(b, 2100, kTargetTid, d + 4, kServerPid, kServerTid2, true, 0);
  T::Alloc(b, 2101, kTargetTid, d + 4);
  T::Recv(b, 2110, kServerTid2, d + 4);
  T::End(b, 2120, kServerTid2, kServerPid);

  // Foreign <-> foreign: other app -> system_server.
  T::Send(b, 3000, kOtherTid, d + 5, kServerPid, 0, false, 3, 0, kTargetNode);
  T::Recv(b, 3010, kServerTid, d + 5);
  T::Begin(b, 3020, kServerTid, kServerPid, kForeignServer);
  T::End(b, 3390, kServerTid, kServerPid);
  T::Send(b, 3400, kServerTid, d + 6, kOtherPid, kOtherTid, true, 0);
  T::Recv(b, 3410, kOtherTid, d + 6);

  if (!buffer_loss.empty()) {
    trace.AddTraceStats(buffer_loss);
  }
  return trace.Serialize();
}

class RedactBinderEventsIntegrationTest : public testing::Test {
 protected:
  base::Status Redact(const std::string& serialized) {
    auto input = base::TempFile::Create().ValueOrDie();
    auto output = base::TempFile::Create().ValueOrDie();
    EXPECT_EQ(base::WriteAll(input.fd(), serialized.data(), serialized.size()),
              static_cast<ssize_t>(serialized.size()));

    TraceRedactor::Config config;
    auto redactor = TraceRedactor::CreateInstance(config);
    Context context;
    context.package_name = kTargetPackage;
    auto status = redactor->Redact(input.path(), output.path(), &context);
    if (!status.ok()) {
      return status;
    }
    binder_enabled_ = context.binder_enabled;
    synthetic_tgid_ = context.synthetic_process->tgid();

    std::string raw;
    EXPECT_TRUE(base::ReadFile(output.path(), &raw));
    trace_processor::Config tp_config;
    tp_ = trace_processor::TraceProcessor::CreateInstance(tp_config);
    auto buffer = std::make_unique<uint8_t[]>(raw.size());
    memcpy(buffer.get(), raw.data(), raw.size());
    RETURN_IF_ERROR(tp_->Parse(std::move(buffer), raw.size()));
    return tp_->NotifyEndOfFile();
  }

  int64_t Count(const std::string& query) {
    auto it = tp_->ExecuteQuery("SELECT COUNT(*) FROM (" + query + ")");
    EXPECT_TRUE(it.Next());
    int64_t count = it.Get(0).AsLong();
    EXPECT_OK(it.Status());
    return count;
  }

  void ExpectNoBinderData() {
    EXPECT_FALSE(binder_enabled_);
    EXPECT_EQ(Count("SELECT * FROM slice WHERE name GLOB 'binder*'"), 0);
    EXPECT_EQ(Count("SELECT * FROM slice WHERE name = '" +
                    std::string(kOutgoingServer) + "'"),
              0);
    // The target's own atrace is kept as before.
    EXPECT_EQ(Count("SELECT * FROM slice WHERE name = '" +
                    std::string(kIncomingServer) + "'"),
              1);
    EXPECT_EQ(Count("SELECT * FROM thread WHERE tid >= 4194304 AND name NOT "
                    "GLOB 'CPU *'"),
              0);
  }

  std::unique_ptr<trace_processor::TraceProcessor> tp_;
  int32_t synthetic_tgid_ = 0;
  bool binder_enabled_ = false;
};

TEST_F(RedactBinderEventsIntegrationTest, AndroidBinderTxnsForBothDirections) {
  ASSERT_OK(Redact(BuildTrace({})));

  auto it = tp_->ExecuteQuery(
      "INCLUDE PERFETTO MODULE android.binder; "
      "SELECT aidl_name, client_tid, client_pid, client_thread, server_tid, "
      "server_pid, server_thread, server_process, is_sync "
      "FROM android_binder_txns ORDER BY client_ts");

  ASSERT_TRUE(it.Next()) << it.Status().c_message();
  EXPECT_EQ(it.Get(0).AsString(), std::string(kOutgoingServer));
  EXPECT_EQ(it.Get(1).AsLong(), kTargetTid);
  EXPECT_EQ(it.Get(2).AsLong(), kTargetPid);
  EXPECT_GE(it.Get(4).AsLong(), 1 << 22);  // Synthetic.
  EXPECT_EQ(it.Get(5).AsLong(), synthetic_tgid_);
  EXPECT_EQ(it.Get(6).AsString(), std::string("system_server"));
  EXPECT_EQ(it.Get(7).AsString(), std::string("Other-Processes"));
  EXPECT_EQ(it.Get(8).AsLong(), 1);

  ASSERT_TRUE(it.Next());
  EXPECT_EQ(it.Get(0).AsString(), std::string(kIncomingServer));
  EXPECT_GE(it.Get(1).AsLong(), 1 << 22);  // Synthetic caller.
  EXPECT_EQ(it.Get(2).AsLong(), synthetic_tgid_);
  EXPECT_EQ(it.Get(3).AsString(), std::string("system_server"));
  EXPECT_EQ(it.Get(4).AsLong(), kTargetTid);
  EXPECT_EQ(it.Get(5).AsLong(), kTargetPid);

  ASSERT_FALSE(it.Next());
  ASSERT_OK(it.Status());
}

TEST_F(RedactBinderEventsIntegrationTest, FlowsAndNesting) {
  ASSERT_OK(Redact(BuildTrace({})));

  EXPECT_EQ(Count("SELECT * FROM flow f "
                  "JOIN slice o ON f.slice_out = o.id "
                  "JOIN slice i ON f.slice_in = i.id "
                  "WHERE o.name = 'binder transaction' "
                  "AND i.name = 'binder reply'"),
            2);

  // The kept AIDL slice is a child of 'binder reply' on the synthetic thread.
  auto it = tp_->ExecuteQuery(
      "SELECT p.name, t.tid, t.name, s.ts, s.dur FROM slice s "
      "JOIN slice p ON s.parent_id = p.id "
      "JOIN thread_track tt ON s.track_id = tt.id "
      "JOIN thread t USING (utid) "
      "WHERE s.name = '" +
      std::string(kOutgoingServer) + "'");
  ASSERT_TRUE(it.Next());
  EXPECT_EQ(it.Get(0).AsString(), std::string("binder reply"));
  EXPECT_GE(it.Get(1).AsLong(), 1 << 22);
  EXPECT_EQ(it.Get(2).AsString(), std::string("system_server"));
  EXPECT_EQ(it.Get(3).AsLong(), 1020);
  EXPECT_EQ(it.Get(4).AsLong(), 1400 - 1020);
  ASSERT_FALSE(it.Next());
}

TEST_F(RedactBinderEventsIntegrationTest, NoForeignIdentities) {
  ASSERT_OK(Redact(BuildTrace({})));

  EXPECT_EQ(Count("SELECT * FROM thread WHERE tid IN (200, 201, 202, 300, "
                  "301)"),
            0);
  EXPECT_EQ(Count("SELECT * FROM process WHERE pid IN (200, 300)"), 0);
  EXPECT_EQ(Count("SELECT * FROM process WHERE uid = 10200"), 0);
  EXPECT_EQ(Count("SELECT * FROM process WHERE uid IS NOT NULL AND uid != "
                  "10100 AND pid != " +
                  std::to_string(synthetic_tgid_)),
            0);
  // Kernel debug ids, node ids and foreign pids are not in any arg.
  EXPECT_EQ(Count("SELECT * FROM args WHERE int_value IN (200, 201, 202, 300, "
                  "301, 777777) OR (int_value >= 900000 AND int_value <= "
                  "900010)"),
            0);
  // The forged text tgid did not create a process.
  EXPECT_EQ(Count("SELECT * FROM thread t JOIN process p USING (upid) "
                  "WHERE p.pid = 300"),
            0);
}

TEST_F(RedactBinderEventsIntegrationTest, NoForeignToForeignTransactions) {
  ASSERT_OK(Redact(BuildTrace({})));
  EXPECT_EQ(Count("SELECT * FROM slice WHERE name = 'binder transaction'"), 2);
  EXPECT_EQ(Count("SELECT * FROM slice WHERE name = 'binder reply'"), 2);
  EXPECT_EQ(Count("SELECT * FROM slice WHERE name = '" +
                  std::string(kForeignServer) + "'"),
            0);
  // Foreign client atrace is never kept.
  EXPECT_EQ(Count("SELECT * FROM slice WHERE name GLOB '*client*'"), 0);
  EXPECT_EQ(Count("SELECT * FROM counter_track WHERE name = 'counter'"), 0);
}

TEST_F(RedactBinderEventsIntegrationTest, AidlConfigEnablesBinderMode) {
  ASSERT_OK(Redact(BuildTrace({})));
  EXPECT_TRUE(binder_enabled_);
}

TEST_F(RedactBinderEventsIntegrationTest, BinderDriverWithoutAidlIsBase) {
  ASSERT_OK(Redact(BuildTrace({}, /*aidl=*/false)));
  ExpectNoBinderData();
}

TEST_F(RedactBinderEventsIntegrationTest, BufferLossFailsRedaction) {
  const std::vector<std::pair<bool, bool>> loss = {
      {false, false}, {true, false}, {false, false}};
  for (bool aidl : {false, true}) {
    EXPECT_FALSE(Redact(BuildTrace(loss, aidl, /*lifecycle_layout=*/true)).ok())
        << aidl;
  }
}

TEST_F(RedactBinderEventsIntegrationTest,
       AtraceCategoriesPreferSdkFailsRedaction) {
  T trace;
  auto* p = trace.Packet(1, test::kSystemProbesUid);
  auto* ds_config =
      p->mutable_trace_config()->add_data_sources()->mutable_config();
  ds_config->set_name("linux.ftrace");
  protos::gen::FtraceConfig ftrace;
  ftrace.add_atrace_categories("aidl");
  ftrace.add_atrace_categories_prefer_sdk("aidl");
  ds_config->set_ftrace_config_raw(ftrace.SerializeAsString());
  trace.AddPackages({{kTargetPackage, kTargetUid}});
  trace.AddProcessTree(10, {{kTargetPid, 1, kTargetUid, kTargetPackage}},
                       {{kTargetTid, kTargetPid}});
  EXPECT_FALSE(Redact(trace.Serialize()).ok());
}

TEST_F(RedactBinderEventsIntegrationTest, BinderModeWithoutLifecycleLayout) {
  // Binder mode does not need a separate lifecycle buffer.
  ASSERT_OK(Redact(BuildTrace({}, /*aidl=*/true, /*lifecycle_layout=*/false)));
  EXPECT_TRUE(binder_enabled_);
  EXPECT_EQ(Count("SELECT * FROM slice WHERE name = 'binder transaction'"), 2);
}

TEST_F(RedactBinderEventsIntegrationTest, LifecycleBufferLossFails) {
  auto trace = BuildTrace({{false, false}, {false, false}, {true, false}});
  ASSERT_FALSE(Redact(trace).ok());
}

}  // namespace
}  // namespace perfetto::trace_redaction
