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

#ifndef SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_YEARLESS_TIME_H_
#define SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_YEARLESS_TIME_H_

#include <cstdint>

namespace perfetto::trace_processor {

class TraceProcessorContext;

// Text log formats such as logcat and journalctl print a wall time with no
// year. Their importers take the year from this reference: the end of
// whatever was imported before (the trace, in an archive) as REALTIME, else
// the current calendar time. In seconds since the epoch.
int64_t GuessYearlessLogReferenceTimeS(TraceProcessorContext*);

// The UTC calendar year of `epoch_s`.
int32_t YearOfEpochS(int64_t epoch_s);

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_YEARLESS_TIME_H_
