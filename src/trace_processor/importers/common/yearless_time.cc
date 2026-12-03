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

#include "src/trace_processor/importers/common/yearless_time.h"

#include <cstdint>
#include <ctime>

#include "src/trace_processor/importers/common/clock_converter.h"
#include "src/trace_processor/sorter/trace_sorter.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace perfetto::trace_processor {

int64_t GuessYearlessLogReferenceTimeS(TraceProcessorContext* context) {
  constexpr int64_t kNanosPerSecond = 1000ll * 1000 * 1000;
  if (context->sorter->max_timestamp() != 0) {
    auto rt =
        context->clock_converter->ToRealtime(context->sorter->max_timestamp());
    if (rt.ok())
      return *rt / kNanosPerSecond;
  }
  // Not base::GetWallTimeS(): that reads a monotonic clock, not calendar time.
  return static_cast<int64_t>(std::time(nullptr));
}

int32_t YearOfEpochS(int64_t epoch_s) {
  time_t t = static_cast<time_t>(epoch_s);
  const struct tm* tms = gmtime(&t);
  return tms ? tms->tm_year + 1900 : 1970;
}

}  // namespace perfetto::trace_processor
