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

#include "src/trace_redaction/prune_heap_dumps.h"

#include <cstdint>
#include <string>

#include "src/base/test/status_matchers.h"
#include "src/trace_redaction/trace_redaction_framework.h"
#include "src/trace_redaction/trace_redaction_test_utils.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_redaction {
namespace {

constexpr char kTargetPackage[] = "com.example.target";
constexpr int32_t kTargetUid = 10146;

class PruneHeapDumpsTest : public testing::Test {
 protected:
  void SetUp() override {
    context_.package_name = kTargetPackage;
    context_.package_uid = kTargetUid;
    context_.normalize_uid = true;
  }

  Context context_;
};

TEST_F(PruneHeapDumpsTest, DropsNonTargetSystemHeapPacket) {
  std::string bytes =
      test_utils::HeapGraphPacket(1000, 4, 100, 1, /*continued=*/false);

  HeapDumpKey key;
  key.writer_uid = 1000;
  key.sequence_id = 4;
  HeapDumpSequence sequence;
  sequence.heap_graph_packets = 1;
  sequence.is_complete = true;
  context_.heap_dump_sequences[key] = sequence;

  ASSERT_OK(PruneHeapDumps().Transform(context_, &bytes));
  EXPECT_TRUE(bytes.empty());
}

TEST_F(PruneHeapDumpsTest, DropsIncompleteTargetDump) {
  std::string bytes =
      test_utils::HeapGraphPacket(kTargetUid, 4, 100, 1, /*continued=*/true);

  HeapDumpKey key;
  key.writer_uid = kTargetUid;
  key.sequence_id = 4;
  HeapDumpSequence sequence;
  sequence.heap_graph_packets = 1;
  sequence.is_complete = false;
  context_.heap_dump_sequences[key] = sequence;

  ASSERT_OK(PruneHeapDumps().Transform(context_, &bytes));
  EXPECT_TRUE(bytes.empty());
}

TEST_F(PruneHeapDumpsTest, KeepsNonHeapPacketsUntouched) {
  std::string bytes = test_utils::ProcessTreePacket(
      1000, std::nullopt, {{1, 1000, 1, std::nullopt}});
  std::string original = bytes;

  ASSERT_OK(PruneHeapDumps().Transform(context_, &bytes));
  EXPECT_EQ(bytes, original);
}

TEST_F(PruneHeapDumpsTest, KeepsMappingWrittenByTargetUid) {
  std::string bytes =
      test_utils::DeobfuscationMappingPacket(kTargetUid, kTargetPackage);
  std::string original = bytes;

  ASSERT_OK(PruneHeapDumps().Transform(context_, &bytes));
  EXPECT_EQ(bytes, original);
  EXPECT_EQ(context_.stats.deobfuscation_mappings_kept, 1u);
}

TEST_F(PruneHeapDumpsTest, DropsMappingWrittenByNonTargetUid) {
  std::string bytes =
      test_utils::DeobfuscationMappingPacket(1000, kTargetPackage);

  ASSERT_OK(PruneHeapDumps().Transform(context_, &bytes));
  EXPECT_TRUE(bytes.empty());
  EXPECT_EQ(context_.stats.deobfuscation_mappings_kept, 0u);
}

TEST_F(PruneHeapDumpsTest, KeepsCompleteTargetDump) {
  std::string bytes =
      test_utils::HeapGraphPacket(kTargetUid, 4, 100, 1, /*continued=*/false);
  std::string original = bytes;

  HeapDumpKey key;
  key.writer_uid = kTargetUid;
  key.sequence_id = 4;
  HeapDumpSequence sequence;
  sequence.heap_graph_packets = 1;
  sequence.is_complete = true;
  context_.heap_dump_sequences[key] = sequence;

  ASSERT_OK(PruneHeapDumps().Transform(context_, &bytes));
  EXPECT_EQ(bytes, original);
}

TEST_F(PruneHeapDumpsTest, KeepsCompleteSystemUidTargetDump) {
  context_.package_uid = 1000;

  std::string bytes =
      test_utils::HeapGraphPacket(1000, 4, 100, 1, /*continued=*/false);
  std::string original = bytes;

  HeapDumpKey key;
  key.writer_uid = 1000;
  key.sequence_id = 4;
  HeapDumpSequence sequence;
  sequence.heap_graph_packets = 1;
  sequence.is_complete = true;
  context_.heap_dump_sequences[key] = sequence;

  ASSERT_OK(PruneHeapDumps().Transform(context_, &bytes));
  EXPECT_EQ(bytes, original);
}

}  // namespace
}  // namespace perfetto::trace_redaction
