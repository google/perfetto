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

#ifndef SRC_TRACE_REDACTION_TRACE_REDACTION_TEST_UTILS_H_
#define SRC_TRACE_REDACTION_TRACE_REDACTION_TEST_UTILS_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "src/trace_redaction/trace_redaction_framework.h"
#include "src/trace_redaction/trace_redactor.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_redaction {
namespace test_utils {

struct TestProcess {
  int32_t pid = 0;
  int32_t uid = 0;
  int32_t ppid = 1;
  std::optional<uint64_t> process_start_from_boot;
};

// Serializes `packets` into a Trace protobuf message.
std::string BuildTrace(const std::vector<std::string>& packets);

// Splits a serialized Trace protobuf message into raw TracePacket payloads.
std::vector<std::string> SplitTrace(const std::string& trace);

// Builds a TracePacket containing a PackagesList message.
std::string PackagesListPacket(
    int32_t trusted_uid,
    const std::vector<std::pair<std::string, uint64_t>>& packages);

// Builds a TracePacket containing a ProcessTree message. When `trusted_uid` is
// nullopt, the packet is emitted without a trusted_uid.
std::string ProcessTreePacket(std::optional<int32_t> trusted_uid,
                              std::optional<uint64_t> timestamp,
                              const std::vector<TestProcess>& procs);

// Builds a TracePacket containing a ProcessStats message.
std::string ProcessStatsPacket(int32_t trusted_uid,
                               uint64_t timestamp,
                               const std::vector<int32_t>& pids);

// Builds a TracePacket containing a Trigger message.
std::string TriggerPacket(int32_t trusted_uid,
                          const std::string& trigger_name,
                          int32_t producer_uid,
                          const std::string& producer_name);

// Builds a TracePacket containing an ART HeapGraph message.
std::string HeapGraphPacket(int32_t trusted_uid,
                            uint32_t sequence_id,
                            uint64_t timestamp,
                            int32_t pid,
                            bool continued);

// Builds a TracePacket containing an ArtProcessMetadata message.
std::string ArtMetadataPacket(int32_t trusted_uid,
                              uint32_t sequence_id,
                              uint64_t timestamp,
                              int32_t pid,
                              const std::string& package_name);

// Builds a TracePacket containing a DeobfuscationMapping message. When
// `trusted_uid` is nullopt, the packet is emitted without a trusted_uid.
std::string DeobfuscationMappingPacket(std::optional<int32_t> trusted_uid,
                                       const std::string& package_name);

}  // namespace test_utils

// Base fixture for in-memory end-to-end TraceRedactor unit tests.
class TraceRedactionTestFixture : public testing::Test {
 protected:
  base::Status Redact(const std::vector<std::string>& packets,
                      std::string* output,
                      std::string_view package_name,
                      const TraceRedactor::Config& config = {});

  Context context_;
};

}  // namespace perfetto::trace_redaction

#endif  // SRC_TRACE_REDACTION_TRACE_REDACTION_TEST_UTILS_H_
