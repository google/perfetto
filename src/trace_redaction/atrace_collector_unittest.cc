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

#include "src/trace_redaction/atrace_collector.h"

#include <cstdint>
#include <string>
#include <string_view>

#include "perfetto/ext/base/string_utils.h"
#include "protos/perfetto/trace/ftrace/ftrace.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event_bundle.gen.h"
#include "protos/perfetto/trace/trace_packet.gen.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"
#include "src/base/test/status_matchers.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_redaction {
namespace {

using Kind = RawAtracePrint::Kind;

bool MatchFoo(std::string_view name) {
  return base::StartsWith(name, "FOO::");
}

void AddPrint(protos::gen::FtraceEventBundle* bundle,
              uint64_t ts,
              int32_t tid,
              const std::string& buf) {
  auto* e = bundle->add_event();
  e->set_timestamp(ts);
  e->set_pid(static_cast<uint32_t>(tid));
  e->mutable_print()->set_buf(buf);
}

base::Status FeedPacket(const AtraceCollector& collector,
                        const protos::gen::TracePacket& packet,
                        Context* context) {
  std::string bytes = packet.SerializeAsString();
  protos::pbzero::TracePacket::Decoder decoder(bytes);
  return collector.Collect(decoder, context);
}

TEST(ParseAtracePrintTest, Formats) {
  auto parse = [](std::string_view s) {
    return ParseAtracePrint(s.data(), s.size());
  };
  auto b = parse("B|123|AIDL::java::IFoo::bar::server\n");
  EXPECT_EQ(b.kind, Kind::kBegin);
  EXPECT_EQ(b.name, "AIDL::java::IFoo::bar::server");

  auto b_no_nl = parse("B|123|mySlice");
  EXPECT_EQ(b_no_nl.kind, Kind::kBegin);
  EXPECT_EQ(b_no_nl.name, "mySlice");

  EXPECT_EQ(parse("E|123").kind, Kind::kEnd);
  EXPECT_EQ(parse("E|123\n").kind, Kind::kEnd);
  EXPECT_EQ(parse("E|123|ignored").kind, Kind::kEnd);
  EXPECT_EQ(parse("E").kind, Kind::kEnd);
  EXPECT_EQ(parse("E\n").kind, Kind::kEnd);

  EXPECT_EQ(parse("C|123|counter|5").kind, Kind::kOther);
  EXPECT_EQ(parse("S|123|async|1").kind, Kind::kOther);
  EXPECT_EQ(parse("").kind, Kind::kOther);

  EXPECT_EQ(parse("B|abc|name").kind, Kind::kMalformed);
  EXPECT_EQ(parse("B|123").kind, Kind::kMalformed);
  EXPECT_EQ(parse("Bfoo").kind, Kind::kMalformed);
  EXPECT_EQ(parse("E|abc").kind, Kind::kMalformed);
  EXPECT_EQ(parse("Efoo").kind, Kind::kMalformed);
}

TEST(RewriteAtraceBufTest, RewritesBeginAndEndWithTgid) {
  std::string out;
  EXPECT_TRUE(RewriteAtraceBuf("B|12|name", true, 7, &out));
  EXPECT_EQ(out, "B|7|name");
  EXPECT_TRUE(RewriteAtraceBuf("E", false, 7, &out));
  EXPECT_EQ(out, "E|7");
  EXPECT_TRUE(RewriteAtraceBuf("E|12\n", false, 7, &out));
  EXPECT_EQ(out, "E|7\n");
  EXPECT_FALSE(RewriteAtraceBuf("E|12", true, 7, &out));
  EXPECT_FALSE(RewriteAtraceBuf("B|12|name", false, 7, &out));
}

TEST(AtraceCollectorTest, PairsNestedAndOutOfOrderCpuBundles) {
  AtraceCollector collector;
  collector.Includes(&MatchFoo, AtraceEventType::kBinder);

  Context ctx;
  ASSERT_OK(collector.Begin(&ctx));

  // CPU 5 packet arrives FIRST with the END event (ts=1180).
  protos::gen::TracePacket cpu5;
  cpu5.set_trusted_uid(Context::kTracedProbesUid);
  cpu5.mutable_ftrace_events()->set_cpu(5);
  AddPrint(cpu5.mutable_ftrace_events(), 1090, 201, "E|200\n");
  AddPrint(cpu5.mutable_ftrace_events(), 1180, 201, "E|200\n");
  ASSERT_OK(FeedPacket(collector, cpu5, &ctx));

  // CPU 2 packet arrives SECOND with outer FOO::slice and inner non-matching
  // slice.
  protos::gen::TracePacket cpu2;
  cpu2.set_trusted_uid(Context::kTracedProbesUid);
  cpu2.mutable_ftrace_events()->set_cpu(2);
  AddPrint(cpu2.mutable_ftrace_events(), 1020, 201, "B|200|FOO::outer\n");
  AddPrint(cpu2.mutable_ftrace_events(), 1050, 201, "B|200|acquireLock\n");
  ASSERT_OK(FeedPacket(collector, cpu2, &ctx));

  ASSERT_OK(collector.End(&ctx));
  ASSERT_TRUE(ctx.atrace_events.has_value());
  EXPECT_TRUE(ctx.atrace_events->raw_prints.empty());
  const auto& slices =
      ctx.atrace_events->GetAtraceEventsByType(AtraceEventType::kBinder);
  ASSERT_EQ(slices.size(), 1u);
  EXPECT_EQ(slices[0].tid, 201);
  EXPECT_EQ(slices[0].begin_ts, 1020u);
  EXPECT_EQ(slices[0].end_ts, 1180u);
  EXPECT_EQ(ctx.atrace_events->GetAtraceEventFor({201, 1020}), &slices[0]);
  EXPECT_EQ(ctx.atrace_events->GetAtraceEventFor({201, 1180}), &slices[0]);
  EXPECT_EQ(ctx.atrace_events->GetAtraceEventFor({201, 1050}), nullptr);
}

TEST(AtraceCollectorTest, PoisonsOnMalformedAndRecoversWhenStackEmpties) {
  AtraceCollector collector;
  collector.Includes(&MatchFoo, AtraceEventType::kBinder);

  Context ctx;
  ASSERT_OK(collector.Begin(&ctx));

  protos::gen::TracePacket pkt;
  pkt.set_trusted_uid(Context::kTracedProbesUid);
  auto* b = pkt.mutable_ftrace_events();
  AddPrint(b, 100, 201, "B|200|FOO::poisoned");
  AddPrint(b, 110, 201, "B|bad");
  AddPrint(b, 120, 201, "E|200");
  // Stack is now empty -> recovers for the next slice.
  AddPrint(b, 200, 201, "B|200|FOO::clean");
  AddPrint(b, 250, 201, "E|200");
  ASSERT_OK(FeedPacket(collector, pkt, &ctx));
  ASSERT_OK(collector.End(&ctx));

  const auto& slices =
      ctx.atrace_events->GetAtraceEventsByType(AtraceEventType::kBinder);
  ASSERT_EQ(slices.size(), 1u);
  EXPECT_EQ(slices[0].begin_ts, 200u);
  EXPECT_EQ(slices[0].end_ts, 250u);
  EXPECT_EQ(ctx.atrace_events->GetEventsDroppedByType(AtraceEventType::kBinder),
            1u);
}

TEST(AtraceCollectorTest, RespectsFilterStateAndIgnoresUntrustedWriters) {
  static AtraceCollector::FilterState current_state =
      AtraceCollector::FilterState::kUndecided;
  auto test_state = [](const Context&) { return current_state; };

  AtraceCollector collector;
  collector.Includes(&MatchFoo, AtraceEventType::kBinder, test_state);

  // Known disabled -> fast-skips scanning ftrace bundles during Collect().
  {
    Context ctx;
    current_state = AtraceCollector::FilterState::kDisabled;
    ASSERT_OK(collector.Begin(&ctx));
    protos::gen::TracePacket pkt;
    pkt.set_trusted_uid(Context::kTracedProbesUid);
    AddPrint(pkt.mutable_ftrace_events(), 100, 201, "B|200|FOO::x");
    AddPrint(pkt.mutable_ftrace_events(), 200, 201, "E|200");
    ASSERT_OK(FeedPacket(collector, pkt, &ctx));
    EXPECT_TRUE(ctx.atrace_events->raw_prints.empty());
    ASSERT_OK(collector.End(&ctx));
    EXPECT_TRUE(ctx.atrace_events->events.empty());
  }

  // Undecided during Collect() -> scans defensively, then fails closed in
  // End() if still undecided.
  {
    Context ctx;
    current_state = AtraceCollector::FilterState::kUndecided;
    ASSERT_OK(collector.Begin(&ctx));
    protos::gen::TracePacket pkt;
    pkt.set_trusted_uid(Context::kTracedProbesUid);
    AddPrint(pkt.mutable_ftrace_events(), 100, 201, "B|200|FOO::x");
    AddPrint(pkt.mutable_ftrace_events(), 200, 201, "E|200");
    ASSERT_OK(FeedPacket(collector, pkt, &ctx));
    EXPECT_EQ(ctx.atrace_events->raw_prints.size(), 2u);
    ASSERT_OK(collector.End(&ctx));
    EXPECT_TRUE(ctx.atrace_events->events.empty());
    EXPECT_TRUE(ctx.atrace_events->raw_prints.empty());
  }

  // Undecided during Collect(), then enabled before End() -> materializes
  // slices cleanly (handles out-of-order trace_config).
  {
    Context ctx;
    current_state = AtraceCollector::FilterState::kUndecided;
    ASSERT_OK(collector.Begin(&ctx));
    protos::gen::TracePacket pkt;
    pkt.set_trusted_uid(Context::kTracedProbesUid);
    AddPrint(pkt.mutable_ftrace_events(), 100, 201, "B|200|FOO::x");
    AddPrint(pkt.mutable_ftrace_events(), 200, 201, "E|200");
    ASSERT_OK(FeedPacket(collector, pkt, &ctx));
    current_state = AtraceCollector::FilterState::kEnabled;
    ASSERT_OK(collector.End(&ctx));
    EXPECT_EQ(ctx.atrace_events->GetAtraceEventsByType(AtraceEventType::kBinder)
                  .size(),
              1u);
  }

  // Untrusted writer -> ignored even when enabled.
  {
    Context ctx;
    current_state = AtraceCollector::FilterState::kEnabled;
    ASSERT_OK(collector.Begin(&ctx));
    protos::gen::TracePacket pkt;
    pkt.set_trusted_uid(10100);  // App writer, not traced_probes.
    AddPrint(pkt.mutable_ftrace_events(), 100, 201, "B|200|FOO::x");
    AddPrint(pkt.mutable_ftrace_events(), 200, 201, "E|200");
    ASSERT_OK(FeedPacket(collector, pkt, &ctx));
    ASSERT_OK(collector.End(&ctx));
    EXPECT_TRUE(ctx.atrace_events->events.empty());
  }
}

}  // namespace
}  // namespace perfetto::trace_redaction
