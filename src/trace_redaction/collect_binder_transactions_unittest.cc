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

#include "src/trace_redaction/collect_binder_transactions.h"

#include <string>

#include "protos/perfetto/config/data_source_config.gen.h"
#include "protos/perfetto/config/ftrace/ftrace_config.gen.h"
#include "protos/perfetto/config/trace_config.gen.h"
#include "protos/perfetto/trace/ftrace/binder.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event_bundle.gen.h"
#include "protos/perfetto/trace/trace_packet.gen.h"
#include "src/base/test/status_matchers.h"
#include "src/trace_redaction/binder_transaction_index.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_redaction {
namespace {

using PrintKind = RawBinderPrint::Kind;

protos::gen::TracePacket MakeConfigPacket(
    const std::vector<std::string>& atrace_categories,
    const std::vector<std::string>& prefer_sdk = {},
    int32_t trusted_uid = 0) {
  protos::gen::TracePacket packet;
  packet.set_trusted_uid(trusted_uid);
  auto* ds = packet.mutable_trace_config()->add_data_sources();
  auto* cfg = ds->mutable_config();
  cfg->set_name("linux.ftrace");
  protos::gen::FtraceConfig ftrace;
  for (const auto& cat : atrace_categories) {
    ftrace.add_atrace_categories(cat);
  }
  for (const auto& cat : prefer_sdk) {
    ftrace.add_atrace_categories_prefer_sdk(cat);
  }
  cfg->set_ftrace_config_raw(ftrace.SerializeAsString());
  return packet;
}

base::Status FeedPacket(const CollectBinderTransactions& collector,
                        const protos::gen::TracePacket& packet,
                        Context* context) {
  std::string bytes = packet.SerializeAsString();
  protos::pbzero::TracePacket::Decoder decoder(bytes);
  return collector.Collect(decoder, context);
}

TEST(RawBinderPrintTest, ParsesValidAndMalformedPrints) {
  auto aidl = RawBinderPrint::Parse("B|200|AIDL::java::IFoo::bar::server\n",
                                    /*ts=*/100);
  EXPECT_EQ(aidl.kind(), PrintKind::kAidlBegin);
  EXPECT_EQ(aidl.ts(), 100u);

  auto non_aidl = RawBinderPrint::Parse("B|200|inner_work\n", /*ts=*/101);
  EXPECT_EQ(non_aidl.kind(), PrintKind::kBegin);
  EXPECT_EQ(non_aidl.ts(), 101u);

  EXPECT_EQ(RawBinderPrint::Parse("E").kind(), PrintKind::kEnd);
  EXPECT_EQ(RawBinderPrint::Parse("E|200\n").kind(), PrintKind::kEnd);
  EXPECT_EQ(RawBinderPrint::Parse("E|200|extra").kind(), PrintKind::kEnd);

  EXPECT_EQ(RawBinderPrint::Parse("C|200|counter|1\n").kind(),
            PrintKind::kOther);
  EXPECT_EQ(RawBinderPrint::Parse("S|200|async|1").kind(), PrintKind::kOther);
  EXPECT_EQ(RawBinderPrint::Parse("free text").kind(), PrintKind::kOther);
  EXPECT_EQ(RawBinderPrint::Parse("").kind(), PrintKind::kOther);

  EXPECT_EQ(RawBinderPrint::Parse("B|abc|name").kind(), PrintKind::kMalformed);
  EXPECT_EQ(RawBinderPrint::Parse("B|200").kind(), PrintKind::kMalformed);
  EXPECT_EQ(RawBinderPrint::Parse("BadLine").kind(), PrintKind::kMalformed);
  EXPECT_EQ(RawBinderPrint::Parse("E|abc").kind(), PrintKind::kMalformed);
  EXPECT_EQ(RawBinderPrint::Parse("Extra").kind(), PrintKind::kMalformed);
}

TEST(RawBinderPrintTest, RequiresAidlOrHidlServerPrefixAndSuffix) {
  EXPECT_TRUE(
      RawBinderPrint::IsAidlServerSlice("AIDL::java::IFoo::bar::server"));
  EXPECT_TRUE(
      RawBinderPrint::IsAidlServerSlice("AIDL::cpp::IFoo::bar::cppServer"));
  EXPECT_TRUE(RawBinderPrint::IsAidlServerSlice("HIDL::IFoo::bar::server"));

  // Missing AIDL:: / HIDL:: prefix must be rejected.
  EXPECT_FALSE(RawBinderPrint::IsAidlServerSlice("IFoo::bar::server"));
  EXPECT_FALSE(RawBinderPrint::IsAidlServerSlice("MySecretServer"));
  EXPECT_FALSE(RawBinderPrint::IsAidlServerSlice("::server"));
  EXPECT_FALSE(RawBinderPrint::IsAidlServerSlice("Server"));

  // Client slices, wrong HIDL suffix, pipes, empty, and oversized names.
  EXPECT_FALSE(
      RawBinderPrint::IsAidlServerSlice("AIDL::cpp::IFoo::bar::cppClient"));
  EXPECT_FALSE(RawBinderPrint::IsAidlServerSlice("HIDL::IFoo::bar::Server"));
  EXPECT_FALSE(
      RawBinderPrint::IsAidlServerSlice("AIDL::java::IFoo|bar::server"));
  EXPECT_FALSE(RawBinderPrint::IsAidlServerSlice(""));
  std::string oversized = "AIDL::" + std::string(300, 'a') + "::server";
  EXPECT_FALSE(RawBinderPrint::IsAidlServerSlice(oversized));
}

TEST(CollectBinderTransactionsTest, RejectsAtraceCategoriesPreferSdk) {
  CollectBinderTransactions collector;
  Context context;
  ASSERT_OK(collector.Begin(&context));

  auto packet = MakeConfigPacket({"aidl"}, {"aidl"});
  auto status = FeedPacket(collector, packet, &context);
  EXPECT_FALSE(status.ok());

  // Also rejected even when "aidl" is not in atrace_categories.
  Context context2;
  ASSERT_OK(collector.Begin(&context2));
  auto packet2 = MakeConfigPacket({"view"}, {"view"});
  EXPECT_FALSE(FeedPacket(collector, packet2, &context2).ok());
}

TEST(CollectBinderTransactionsTest, CollectsKernelAndAtracePrintsInSinglePass) {
  CollectBinderTransactions collector;
  Context context;
  ASSERT_OK(collector.Begin(&context));

  ASSERT_OK(FeedPacket(collector, MakeConfigPacket({"aidl"}), &context));
  EXPECT_TRUE(context.binder_enabled);

  protos::gen::TracePacket ftrace_pkt;
  ftrace_pkt.set_trusted_uid(Context::kTracedProbesUid);
  auto* bundle = ftrace_pkt.mutable_ftrace_events();

  auto* send = bundle->add_event();
  send->set_timestamp(1000);
  send->set_pid(101);
  auto* txn = send->mutable_binder_transaction();
  txn->set_debug_id(42);
  txn->set_to_proc(200);

  auto* aidl_begin = bundle->add_event();
  aidl_begin->set_timestamp(1020);
  aidl_begin->set_pid(201);
  aidl_begin->mutable_print()->set_buf("B|200|AIDL::java::IFoo::bar::server\n");

  auto* counter = bundle->add_event();
  counter->set_timestamp(1020);
  counter->set_pid(201);
  counter->mutable_print()->set_buf("C|200|some_counter|1\n");

  auto* non_aidl_begin = bundle->add_event();
  non_aidl_begin->set_timestamp(1030);
  non_aidl_begin->set_pid(201);
  non_aidl_begin->mutable_print()->set_buf("B|200|inner_work\n");

  auto* end1 = bundle->add_event();
  end1->set_timestamp(1040);
  end1->set_pid(201);
  end1->mutable_print()->set_buf("E|200\n");

  auto* malformed = bundle->add_event();
  malformed->set_timestamp(1050);
  malformed->set_pid(201);
  malformed->mutable_print()->set_buf("B|bad\n");

  ASSERT_OK(FeedPacket(collector, ftrace_pkt, &context));
  ASSERT_OK(collector.End(&context));

  ASSERT_TRUE(context.raw_binder_records.has_value());
  const auto& raw = *context.raw_binder_records;
  EXPECT_EQ(raw.messages_by_debug_id.count(42), 1u);

  auto it = raw.raw_atrace_prints_by_tid.find(201);
  ASSERT_NE(it, raw.raw_atrace_prints_by_tid.end());
  // Counter C| is ignored; only B/kAidlBegin/E/kMalformed are buffered.
  ASSERT_EQ(it->second.size(), 4u);
  EXPECT_EQ(it->second[0].kind(), PrintKind::kAidlBegin);
  EXPECT_EQ(it->second[0].ts(), 1020u);
  EXPECT_EQ(it->second[1].kind(), PrintKind::kBegin);
  EXPECT_EQ(it->second[1].ts(), 1030u);
  EXPECT_EQ(it->second[2].kind(), PrintKind::kEnd);
  EXPECT_EQ(it->second[2].ts(), 1040u);
  EXPECT_EQ(it->second[3].kind(), PrintKind::kMalformed);
  EXPECT_EQ(it->second[3].ts(), 1050u);
}

TEST(CollectBinderTransactionsTest, FastSkipsAndClearsWhenAidlDisabled) {
  CollectBinderTransactions collector;
  Context context;
  ASSERT_OK(collector.Begin(&context));

  // Pre-config event gets cleared once non-aidl config arrives.
  protos::gen::TracePacket pre_pkt;
  pre_pkt.set_trusted_uid(Context::kTracedProbesUid);
  auto* pre_ev = pre_pkt.mutable_ftrace_events()->add_event();
  pre_ev->set_timestamp(500);
  pre_ev->set_pid(201);
  pre_ev->mutable_print()->set_buf("B|200|AIDL::java::IFoo::bar::server\n");
  ASSERT_OK(FeedPacket(collector, pre_pkt, &context));

  ASSERT_OK(FeedPacket(collector, MakeConfigPacket({"view"}), &context));
  EXPECT_FALSE(context.binder_enabled);
  ASSERT_TRUE(context.raw_binder_records.has_value());
  EXPECT_TRUE(context.raw_binder_records->config_seen);
  EXPECT_TRUE(context.raw_binder_records->raw_atrace_prints_by_tid.empty());

  // Subsequent ftrace events are fast-skipped.
  ASSERT_OK(FeedPacket(collector, pre_pkt, &context));
  EXPECT_TRUE(context.raw_binder_records->raw_atrace_prints_by_tid.empty());

  ASSERT_OK(collector.End(&context));
  EXPECT_FALSE(context.raw_binder_records.has_value());
}

}  // namespace
}  // namespace perfetto::trace_redaction
