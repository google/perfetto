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

#include "src/trace_redaction/trace_redaction_test_utils.h"

#include "perfetto/protozero/scattered_heap_buffer.h"

#include "protos/perfetto/trace/android/packages_list.pbzero.h"
#include "protos/perfetto/trace/profiling/art_process_metadata.pbzero.h"
#include "protos/perfetto/trace/profiling/deobfuscation.pbzero.h"
#include "protos/perfetto/trace/ps/process_stats.pbzero.h"
#include "protos/perfetto/trace/ps/process_tree.pbzero.h"
#include "protos/perfetto/trace/trace.pbzero.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"
#include "protos/perfetto/trace/trigger.pbzero.h"
#include "protos/third_party/android/art/heap_graph.pbzero.h"

namespace perfetto::trace_redaction {
namespace test_utils {

using TracePacket = protos::pbzero::TracePacket;
using ArtHeapGraphTracePacket =
    com::android::art::tracing::pbzero::ArtHeapGraphTracePacket;

std::string BuildTrace(const std::vector<std::string>& packets) {
  protozero::HeapBuffered<protos::pbzero::Trace> trace;
  for (const auto& p : packets) {
    trace->add_packet()->AppendRawProtoBytes(p.data(), p.size());
  }
  return trace.SerializeAsString();
}

std::vector<std::string> SplitTrace(const std::string& trace) {
  std::vector<std::string> packets;
  protos::pbzero::Trace::Decoder decoder(trace);
  for (auto it = decoder.packet(); it; ++it) {
    packets.push_back(it->as_std_string());
  }
  return packets;
}

std::string PackagesListPacket(
    int32_t trusted_uid,
    const std::vector<std::pair<std::string, uint64_t>>& packages) {
  protozero::HeapBuffered<TracePacket> packet;
  packet->set_trusted_uid(trusted_uid);
  auto* list = packet->set_packages_list();
  for (const auto& [name, uid] : packages) {
    auto* entry = list->add_packages();
    entry->set_name(name);
    entry->set_uid(uid);
  }
  return packet.SerializeAsString();
}

std::string ProcessTreePacket(std::optional<int32_t> trusted_uid,
                              std::optional<uint64_t> timestamp,
                              const std::vector<TestProcess>& procs) {
  protozero::HeapBuffered<TracePacket> packet;
  if (trusted_uid.has_value()) {
    packet->set_trusted_uid(*trusted_uid);
  }
  if (timestamp.has_value()) {
    packet->set_timestamp(*timestamp);
  }
  auto* tree = packet->set_process_tree();
  for (const auto& proc : procs) {
    auto* process = tree->add_processes();
    process->set_pid(proc.pid);
    process->set_ppid(proc.ppid);
    process->set_uid(proc.uid);
    if (proc.process_start_from_boot.has_value()) {
      process->set_process_start_from_boot(*proc.process_start_from_boot);
    }
  }
  return packet.SerializeAsString();
}

std::string ProcessStatsPacket(int32_t trusted_uid,
                               uint64_t timestamp,
                               const std::vector<int32_t>& pids) {
  protozero::HeapBuffered<TracePacket> packet;
  packet->set_trusted_uid(trusted_uid);
  packet->set_timestamp(timestamp);
  auto* stats = packet->set_process_stats();
  for (int32_t pid : pids) {
    stats->add_processes()->set_pid(pid);
  }
  return packet.SerializeAsString();
}

std::string TriggerPacket(int32_t trusted_uid,
                          const std::string& trigger_name,
                          int32_t producer_uid,
                          const std::string& producer_name) {
  protozero::HeapBuffered<TracePacket> packet;
  packet->set_trusted_uid(trusted_uid);
  auto* trigger = packet->set_trigger();
  trigger->set_trigger_name(trigger_name);
  trigger->set_producer_name(producer_name);
  trigger->set_trusted_producer_uid(producer_uid);
  return packet.SerializeAsString();
}

std::string HeapGraphPacket(int32_t trusted_uid,
                            uint32_t sequence_id,
                            uint64_t timestamp,
                            int32_t pid,
                            bool continued) {
  protozero::HeapBuffered<ArtHeapGraphTracePacket> packet;
  packet->set_trusted_uid(trusted_uid);
  packet->set_trusted_packet_sequence_id(sequence_id);
  packet->set_timestamp(timestamp);
  auto* graph = packet->set_heap_graph();
  graph->set_pid(pid);
  graph->add_objects()->set_id(1);
  if (continued) {
    graph->set_continued(true);
  }
  return packet.SerializeAsString();
}

std::string ArtMetadataPacket(int32_t trusted_uid,
                              uint32_t sequence_id,
                              uint64_t timestamp,
                              int32_t pid,
                              const std::string& package_name) {
  protozero::HeapBuffered<TracePacket> packet;
  packet->set_trusted_uid(trusted_uid);
  packet->set_trusted_packet_sequence_id(sequence_id);
  packet->set_timestamp(timestamp);
  auto* metadata = packet->set_art_process_metadata();
  metadata->set_pid(pid);
  metadata->set_uid(trusted_uid);
  metadata->set_package_name(package_name);
  return packet.SerializeAsString();
}

std::string DeobfuscationMappingPacket(std::optional<int32_t> trusted_uid,
                                       const std::string& package_name) {
  protozero::HeapBuffered<TracePacket> packet;
  if (trusted_uid.has_value()) {
    packet->set_trusted_uid(*trusted_uid);
  }
  auto* mapping = packet->set_deobfuscation_mapping();
  mapping->set_package_name(package_name);
  auto* cls = mapping->add_obfuscated_classes();
  cls->set_obfuscated_name("a");
  cls->set_deobfuscated_name("com.example.Real");
  return packet.SerializeAsString();
}

}  // namespace test_utils

base::Status TraceRedactionTestFixture::Redact(
    const std::vector<std::string>& packets,
    std::string* output,
    std::string_view package_name,
    const TraceRedactor::Config& config) {
  auto redactor = TraceRedactor::CreateInstance(config);
  context_.package_name = std::string(package_name);
  return redactor->RedactBuffer(test_utils::BuildTrace(packets), output,
                                &context_);
}

}  // namespace perfetto::trace_redaction
