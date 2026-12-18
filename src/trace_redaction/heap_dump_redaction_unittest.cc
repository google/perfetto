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

#include <cstdint>
#include <string>
#include <vector>

#include "perfetto/protozero/proto_decoder.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "src/base/test/status_matchers.h"
#include "src/trace_redaction/heap_dump_util.h"
#include "src/trace_redaction/trace_redaction_test_utils.h"
#include "test/gtest_and_gmock.h"

#include "protos/perfetto/trace/ftrace/ftrace_event.pbzero.h"
#include "protos/perfetto/trace/ftrace/ftrace_event_bundle.pbzero.h"
#include "protos/perfetto/trace/ftrace/task.pbzero.h"
#include "protos/perfetto/trace/ps/process_tree.pbzero.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"

namespace perfetto::trace_redaction {
namespace {

using TracePacket = protos::pbzero::TracePacket;

constexpr char kTargetPackage[] = "com.example.target";
constexpr char kOtherPackage[] = "com.example.other";
constexpr int32_t kTargetUid = 10146;
constexpr int32_t kOtherUid = 10200;
constexpr int32_t kPhoneUid = 1001;
constexpr int32_t kTracedProbesUid = 9999;

constexpr int32_t kTargetPid = 100;
constexpr int32_t kOtherPid = 200;

// Mirrors the real APC sample: heap dumps first, then process stats, then the
// only process snapshot.
constexpr uint64_t kProcessStartTs = 50;
constexpr uint64_t kHeapDumpTs = 100;
constexpr uint64_t kProcessStatsTs = 200;
constexpr uint64_t kProcessTreeTs = 300;

// Returns the `trusted_uid` of every packet in `packets` that carries a
// `heap_graph` payload, in packet order.
std::vector<int32_t> HeapGraphWriters(const std::vector<std::string>& packets) {
  std::vector<int32_t> uids;
  for (const auto& p : packets) {
    protozero::ProtoDecoder decoder(p);
    if (decoder.FindField(kHeapGraphFieldNumber).valid()) {
      uids.push_back(
          decoder.FindField(TracePacket::kTrustedUidFieldNumber).as_int32());
    }
  }
  return uids;
}

// The multi-app trace used by the end-to-end tests. Heap dumps come before
// the package list in file order on purpose.
std::vector<std::string> MultiAppTrace() {
  return {
      // Target dump: two packets on sequence 4, complete.
      test_utils::HeapGraphPacket(kTargetUid, 4, kHeapDumpTs, kTargetPid,
                                  /*continued=*/true),
      test_utils::ArtMetadataPacket(kTargetUid, 4, kHeapDumpTs, kTargetPid,
                                    kTargetPackage),
      test_utils::HeapGraphPacket(kTargetUid, 4, kHeapDumpTs, kTargetPid,
                                  /*continued=*/false),
      // Another app's dump that claims the target's pid.
      test_utils::HeapGraphPacket(kOtherUid, 5, kHeapDumpTs, kTargetPid,
                                  /*continued=*/false),
      test_utils::ArtMetadataPacket(kOtherUid, 5, kHeapDumpTs, kOtherPid,
                                    kOtherPackage),
      // A system-uid Java process (com.android.phone) also OOMed.
      test_utils::HeapGraphPacket(kPhoneUid, 6, kHeapDumpTs, 300,
                                  /*continued=*/false),
      // An app trying to poison attribution.
      test_utils::PackagesListPacket(kOtherUid, {{kTargetPackage, kOtherUid}}),
      test_utils::ProcessTreePacket(
          kOtherUid, kProcessTreeTs,
          {{kOtherPid, kTargetUid, 1, kProcessStartTs}}),
      // The target app writing a fake process tree into its own trace.
      test_utils::ProcessTreePacket(
          kTargetUid, kProcessTreeTs,
          {{kOtherPid, kTargetUid, 1, kProcessStartTs}}),
      // System data.
      test_utils::PackagesListPacket(
          kTracedProbesUid,
          {{kTargetPackage, kTargetUid}, {kOtherPackage, kOtherUid}}),
      test_utils::TriggerPacket(kTracedProbesUid,
                                "com.android.telemetry.art-outofmemory",
                                kOtherUid, kOtherPackage),
      test_utils::ProcessStatsPacket(kTracedProbesUid, kProcessStatsTs,
                                     {kTargetPid, kOtherPid}),
      test_utils::ProcessTreePacket(
          kTracedProbesUid, kProcessTreeTs,
          {{kTargetPid, kTargetUid, 1, kProcessStartTs},
           {kOtherPid, kOtherUid, 1, kProcessStartTs}}),
      // Appended after collection (no trusted_uid).
      test_utils::DeobfuscationMappingPacket(std::nullopt, kTargetPackage),
      test_utils::DeobfuscationMappingPacket(std::nullopt, kOtherPackage),
      test_utils::ProcessTreePacket(std::nullopt, kProcessTreeTs,
                                    {{kOtherPid, kOtherUid, 1, std::nullopt}}),
  };
}

class HeapDumpRedactionTest : public TraceRedactionTestFixture {
 protected:
  base::Status Redact(const std::vector<std::string>& packets,
                      std::string* output,
                      const char* package = kTargetPackage) {
    return TraceRedactionTestFixture::Redact(packets, output, package);
  }

  static std::vector<std::string> Trace() { return MultiAppTrace(); }
};

// Verifies only the target app's complete HeapGraph sequence is retained
// byte-identical while other apps' and system UIDs' heap dumps are dropped, and
// that Pass 2 is skipped for a pure heap dump trace.
TEST_F(HeapDumpRedactionTest, KeepsOnlyTargetHeapDump) {
  std::string output;
  ASSERT_OK(Redact(Trace(), &output));

  // Pure heap dump trace (0 ftrace events, 1 system ProcessTree): dynamic Pass
  // 2 is skipped.
  EXPECT_EQ(context_.synthetic_process, nullptr);
  EXPECT_FALSE(context_.merged_process_tree.has_value());

  auto packets = test_utils::SplitTrace(output);
  EXPECT_THAT(HeapGraphWriters(packets),
              testing::ElementsAre(kTargetUid, kTargetUid));

  // The target's heap graph packets are kept byte-identical.
  auto input = Trace();
  EXPECT_EQ(packets[0], input[0]);
  EXPECT_EQ(packets[2], input[2]);
}

// Verifies ArtProcessMetadata and uid-less DeobfuscationMapping packets are
// kept strictly for the target package and dropped for all other packages.
TEST_F(HeapDumpRedactionTest, KeepsTargetMetadataAndMappingOnly) {
  std::string output;
  ASSERT_OK(Redact(Trace(), &output));

  int art_metadata = 0;
  int mappings = 0;
  for (const auto& p : test_utils::SplitTrace(output)) {
    protozero::ProtoDecoder decoder(p);
    if (decoder.FindField(TracePacket::kArtProcessMetadataFieldNumber)
            .valid()) {
      art_metadata++;
      EXPECT_EQ(
          decoder.FindField(TracePacket::kTrustedUidFieldNumber).as_int32(),
          kTargetUid);
    }
    if (auto name = heap_dump::DeobfuscationMappingPackage(&decoder); name) {
      mappings++;
      EXPECT_EQ(name->ToStdString(), kTargetPackage);
    }
  }
  EXPECT_EQ(art_metadata, 1);
  EXPECT_EQ(mappings, 1);
}

// Verifies SummarizeHeapDumpRedaction reports accurate kept/dropped counts for
// heap graphs, untrusted app packets, uid-less packets, and mappings.
TEST_F(HeapDumpRedactionTest, Summary) {
  std::string output;
  ASSERT_OK(Redact(Trace(), &output));
  auto summary = SummarizeHeapDumpRedaction(context_);
  EXPECT_EQ(summary.heap_graph_packets_kept, 2u);
  // Other app (1) + com.android.phone (1).
  EXPECT_EQ(summary.heap_graph_packets_dropped, 2u);
  EXPECT_EQ(summary.complete_dumps_kept, 1u);
  EXPECT_EQ(summary.incomplete_dumps_dropped, 0u);
  // Other app: heap graph, art metadata, packages list, process tree.
  EXPECT_EQ(summary.untrusted_app_packets_dropped, 4u);
  // Other package mapping + uid-less process tree.
  EXPECT_EQ(summary.missing_uid_packets_dropped, 2u);
  EXPECT_EQ(summary.deobfuscation_mappings_kept, 1u);
}

// Verifies an incomplete target dump (continued=true with no terminating
// packet) is dropped without failing the overall trace redaction.
TEST_F(HeapDumpRedactionTest, IncompleteOnlyTargetDumpIsDroppedNotFailed) {
  std::vector<std::string> packets = {
      test_utils::PackagesListPacket(
          kTracedProbesUid,
          {{kTargetPackage, kTargetUid}, {kOtherPackage, kOtherUid}}),
      test_utils::HeapGraphPacket(kTargetUid, 4, kHeapDumpTs, kTargetPid,
                                  /*continued=*/true),
  };
  std::string output;
  ASSERT_OK(Redact(packets, &output));
  EXPECT_THAT(HeapGraphWriters(test_utils::SplitTrace(output)),
              testing::IsEmpty());

  auto summary = SummarizeHeapDumpRedaction(context_);
  EXPECT_EQ(summary.complete_dumps_kept, 0u);
  EXPECT_EQ(summary.incomplete_dumps_dropped, 1u);
}

// Verifies a complete target dump is preserved while an incomplete second
// sequence and orphan ArtProcessMetadata on another sequence are dropped.
TEST_F(HeapDumpRedactionTest, DropsIncompleteSecondTargetDump) {
  std::vector<std::string> packets = {
      test_utils::PackagesListPacket(
          kTracedProbesUid,
          {{kTargetPackage, kTargetUid}, {kOtherPackage, kOtherUid}}),
      test_utils::HeapGraphPacket(kTargetUid, 4, kHeapDumpTs, kTargetPid,
                                  /*continued=*/false),
      test_utils::HeapGraphPacket(kTargetUid, 7, kHeapDumpTs, kTargetPid,
                                  /*continued=*/true),
      test_utils::ArtMetadataPacket(kTargetUid, 8, kHeapDumpTs, kTargetPid,
                                    kTargetPackage),
  };
  std::string output;
  ASSERT_OK(Redact(packets, &output));

  auto out = test_utils::SplitTrace(output);
  EXPECT_THAT(HeapGraphWriters(out), testing::ElementsAre(kTargetUid));
  for (const auto& p : out) {
    // Metadata on a sequence without a heap graph is dropped.
    EXPECT_FALSE(TracePacket::Decoder(p).has_art_process_metadata());
  }
  EXPECT_EQ(SummarizeHeapDumpRedaction(context_).incomplete_dumps_dropped, 2u);
}

// Verifies redaction succeeds when targeting a system-UID Java process (e.g.
// com.android.phone), keeping only its heap dump and dropping other UIDs.
TEST_F(HeapDumpRedactionTest, RedactsForSystemUidTarget) {
  std::vector<std::string> packets = {
      test_utils::PackagesListPacket(
          kTracedProbesUid,
          {{"com.android.phone", kPhoneUid}, {kTargetPackage, kTargetUid}}),
      test_utils::HeapGraphPacket(kPhoneUid, 6, kHeapDumpTs, 300,
                                  /*continued=*/false),
      test_utils::HeapGraphPacket(1000, 7, kHeapDumpTs, 150,
                                  /*continued=*/false),
      test_utils::HeapGraphPacket(kTargetUid, 8, kHeapDumpTs, kTargetPid,
                                  /*continued=*/false),
  };
  std::string output;
  ASSERT_OK(Redact(packets, &output, "com.android.phone"));
  EXPECT_THAT(HeapGraphWriters(test_utils::SplitTrace(output)),
              testing::ElementsAre(kPhoneUid));

  auto summary = SummarizeHeapDumpRedaction(context_);
  EXPECT_EQ(summary.complete_dumps_kept, 1u);
  EXPECT_EQ(summary.heap_graph_packets_kept, 1u);
  EXPECT_EQ(summary.heap_graph_packets_dropped, 2u);
  EXPECT_EQ(summary.untrusted_app_packets_dropped, 1u);
}

// Verifies UID normalization keeps a target heap dump emitted from a secondary
// Android user profile (uid = user_id * 100000 + app_id).
TEST_F(HeapDumpRedactionTest, SecondaryUserTargetDumpKept) {
  constexpr int32_t kSecondaryUserTargetUid = 10 * 100000 + kTargetUid;
  std::vector<std::string> packets = {
      test_utils::PackagesListPacket(
          kTracedProbesUid,
          {{kTargetPackage, kTargetUid}, {kOtherPackage, kOtherUid}}),
      test_utils::HeapGraphPacket(kSecondaryUserTargetUid, 4, kHeapDumpTs,
                                  kTargetPid, /*continued=*/false),
  };
  std::string output;
  ASSERT_OK(Redact(packets, &output));
  EXPECT_THAT(HeapGraphWriters(test_utils::SplitTrace(output)),
              testing::ElementsAre(kSecondaryUserTargetUid));
}

// Verifies the unified pipeline handles a trace containing both ftrace
// scheduling events, multiple ProcessTree snapshots, and Java heap dumps,
// activating dynamic Pass 2 while preserving heap dump packets intact.
TEST_F(HeapDumpRedactionTest, RedactsCombinedSystemAndHeapDumpTrace) {
  protozero::HeapBuffered<TracePacket> ftrace_pkt;
  ftrace_pkt->set_trusted_uid(kTracedProbesUid);
  ftrace_pkt->set_timestamp(kHeapDumpTs);
  auto* bundle = ftrace_pkt->set_ftrace_events();
  bundle->set_cpu(0);
  {
    auto* e = bundle->add_event();
    e->set_timestamp(kHeapDumpTs);
    e->set_pid(kTargetPid);
    auto* rename = e->set_task_rename();
    rename->set_pid(kTargetPid);
    rename->set_oldcomm("TargetMain");
    rename->set_newcomm("TargetRenamed");
    rename->set_oom_score_adj(0);
  }
  {
    auto* e = bundle->add_event();
    e->set_timestamp(kHeapDumpTs + 1);
    e->set_pid(kOtherPid);
    auto* rename = e->set_task_rename();
    rename->set_pid(kOtherPid);
    rename->set_oldcomm("OtherMain");
    rename->set_newcomm("OtherSecret");
    rename->set_oom_score_adj(0);
  }

  auto packets = Trace();
  // Add a second system ProcessTree snapshot and an ftrace bundle so dynamic
  // Pass 2 runs both process-tree merging and synthetic sched merging.
  packets.push_back(test_utils::ProcessTreePacket(
      kTracedProbesUid, kProcessTreeTs,
      {{kTargetPid, kTargetUid, 1, kProcessStartTs}}));
  packets.push_back(ftrace_pkt.SerializeAsString());

  std::string output;
  ASSERT_OK(Redact(packets, &output));

  EXPECT_NE(context_.synthetic_process, nullptr);
  EXPECT_TRUE(context_.merged_process_tree.has_value());

  auto out_packets = test_utils::SplitTrace(output);
  EXPECT_THAT(HeapGraphWriters(out_packets),
              testing::ElementsAre(kTargetUid, kTargetUid));
  EXPECT_NE(output.find("TargetRenamed"), std::string::npos);
  EXPECT_EQ(output.find("OtherSecret"), std::string::npos);

  int process_tree_count = 0;
  for (const auto& p : out_packets) {
    TracePacket::Decoder decoder(p);
    if (decoder.has_process_tree()) {
      process_tree_count++;
      protos::pbzero::ProcessTree::Decoder tree(decoder.process_tree());
      bool found_target_start = false;
      for (auto it = tree.processes(); it; ++it) {
        protos::pbzero::ProcessTree::Process::Decoder proc(*it);
        if (proc.pid() == kTargetPid && proc.has_process_start_from_boot() &&
            proc.process_start_from_boot() == kProcessStartTs) {
          found_target_start = true;
        }
      }
      EXPECT_TRUE(found_target_start);
    }
  }
  EXPECT_EQ(process_tree_count, 1);
}

}  // namespace
}  // namespace perfetto::trace_redaction
