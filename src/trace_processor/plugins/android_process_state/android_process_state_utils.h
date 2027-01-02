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

#ifndef SRC_TRACE_PROCESSOR_PLUGINS_ANDROID_PROCESS_STATE_ANDROID_PROCESS_STATE_UTILS_H_
#define SRC_TRACE_PROCESSOR_PLUGINS_ANDROID_PROCESS_STATE_ANDROID_PROCESS_STATE_UTILS_H_

#include <cstdint>
#include <optional>

#include "perfetto/protozero/field.h"
#include "src/trace_processor/importers/android/unknown_process_logger.h"
#include "src/trace_processor/storage/trace_storage.h"

namespace perfetto::trace_processor {
class TraceProcessorContext;
}  // namespace perfetto::trace_processor

namespace perfetto::trace_processor::android_process_state {

// Returns the live process for |pid|, or std::nullopt if |pid| <= 0 or no live
// process exists (recording an unknown-process notice in the latter case).
std::optional<UniquePid> ResolveLiveProcess(
    TraceProcessorContext* context,
    UnknownProcessLogger& unknown_process_logger,
    int64_t ts,
    const char* source,
    int64_t pid,
    protozero::ConstChars process_name = {},
    std::optional<int64_t> start_seq_id = std::nullopt);

// Converts a CLOCK_BOOTTIME start timestamp written by system_server to trace
// time. Returns std::nullopt if |boottime_ns| is 0, conversion fails,
// |boottime_ns| is negative, or the converted time is after |event_ts|.
std::optional<int64_t> StartNsToTraceTime(TraceProcessorContext* context,
                                          int64_t event_ts,
                                          const char* source,
                                          const char* field,
                                          std::optional<UniquePid> upid,
                                          int64_t raw_pid,
                                          int64_t boottime_ns);

}  // namespace perfetto::trace_processor::android_process_state

#endif  // SRC_TRACE_PROCESSOR_PLUGINS_ANDROID_PROCESS_STATE_ANDROID_PROCESS_STATE_UTILS_H_
