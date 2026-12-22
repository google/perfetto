/*
 * Copyright (C) 2024 The Android Open Source Project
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

#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "perfetto/base/build_config.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "src/trace_redaction/heap_dump_util.h"
#include "src/trace_redaction/trace_redaction_framework.h"
#include "src/trace_redaction/trace_redactor.h"
#include "src/trace_redaction/trace_redactor_options.h"

#if PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID) && \
    PERFETTO_BUILDFLAG(PERFETTO_ANDROID_BUILD)
#include <sys/resource.h>
#endif

namespace perfetto::trace_redaction {

// Logs a one-line binder redaction summary via PERFETTO_LOG (stderr on host,
// logcat on Android).
static void PrintBinderSummary(const Context& context) {
  BinderTransactionIndex::Stats stats;
  if (context.binder_transactions.has_value()) {
    stats = context.binder_transactions->GetStats();
  }
  const size_t synthetic_threads =
      context.synthetic_process
          ? context.synthetic_process->process_thread_count()
          : 0;
  PERFETTO_LOG("binder: binder_enabled=%d kept_txns=%" PRIu64
               " kept_kernel_events=%" PRIu64 " kept_aidl_slices=%" PRIu64
               " dropped_aidl_slices=%" PRIu64 " debug_id_exhausted=%" PRIu64
               " synthetic_threads=%zu",
               context.binder_enabled ? 1 : 0, stats.kept_transactions,
               stats.kept_kernel_events, stats.kept_aidl_slices,
               stats.dropped_aidl_slices, stats.debug_id_exhausted,
               synthetic_threads);
}

// Builds and runs a trace redactor.
static base::Status Main(std::string_view input,
                         std::string_view output,
                         std::string_view package_name,
                         std::optional<uint64_t> target_uid) {
  // Redaction is a low priority task as users are asynchronously informed
  // when redaction finishes so we can keep it as a lower priority for now, if
  // this requirement ever changes, then consider modifying redactor to let
  // caller specify process level thread priority.
#if PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID) && \
    PERFETTO_BUILDFLAG(PERFETTO_ANDROID_BUILD)
  // This will only occur for builds from android repository.
  setpriority(PRIO_PROCESS, 0, 19);
#endif

  TraceRedactor::Config config;
  auto redactor = TraceRedactor::CreateInstance(config);

  Context context;
  context.package_name = package_name;
  if (target_uid.has_value()) {
    context.package_uid = *target_uid;
  } else {
    context.normalize_uid = true;
  }

  base::Status status = redactor->Redact(input, output, &context);

  const bool has_heap_dump_activity =
      context.heap_dump_sequences.size() > 0 ||
      context.stats.deobfuscation_mappings_kept > 0;
  if (status.ok() && has_heap_dump_activity) {
    HeapDumpRedactionSummary summary = SummarizeHeapDumpRedaction(context);
    PERFETTO_LOG(
        "Heap dump redaction: complete_dumps_kept=%u "
        "incomplete_dumps_dropped=%u heap_graph_packets_kept=%u "
        "heap_graph_packets_dropped=%u untrusted_app_packets_dropped=%u "
        "missing_uid_packets_dropped=%u deobfuscation_mappings_kept=%u",
        summary.complete_dumps_kept, summary.incomplete_dumps_dropped,
        summary.heap_graph_packets_kept, summary.heap_graph_packets_dropped,
        summary.untrusted_app_packets_dropped,
        summary.missing_uid_packets_dropped,
        summary.deobfuscation_mappings_kept);
    if (context.heap_dump_sequences.size() > 0 &&
        summary.complete_dumps_kept == 0) {
      PERFETTO_ELOG(
          "Warning: no complete heap dump for %.*s; the output has no heap "
          "data.",
          static_cast<int>(package_name.size()), package_name.data());
    }
  }

  // Like the heap dump summary, only printed when there is binder activity
  // (binder mode, i.e. the trace_config enabled "aidl") and only for a
  // completed redaction (a failed one may stop before binder mode is decided).
  if (status.ok() && context.binder_enabled) {
    PrintBinderSummary(context);
  }
  return status;
}

static void PrintUsage(const char* bin_name) {
  PERFETTO_ELOG(
      "Usage: %s <input file> <output file> <package name> "
      "[--uid <target uid>]",
      bin_name);
}

}  // namespace perfetto::trace_redaction

int main(int argc, char** argv) {
  constexpr int kSuccess = 0;
  constexpr int kFailure = 1;
  constexpr int kInvalidArgs = 2;

  if (argc < 4) {
    perfetto::trace_redaction::PrintUsage(argv[0]);
    return kInvalidArgs;
  }

  perfetto::trace_redaction::TraceRedactorOptions options;
  if (!perfetto::trace_redaction::ParseOptionalArgs(argc, argv, 4, &options)) {
    perfetto::trace_redaction::PrintUsage(argv[0]);
    return kInvalidArgs;
  }

  auto result = perfetto::trace_redaction::Main(argv[1], argv[2], argv[3],
                                                options.target_uid);

  if (result.ok()) {
    return kSuccess;
  }

  PERFETTO_ELOG("Unexpected error: %s", result.c_message());
  return kFailure;
}
