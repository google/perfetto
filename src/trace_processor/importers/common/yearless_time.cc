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

#include <algorithm>
#include <cstdint>
#include <ctime>

#include "perfetto/base/time.h"
#include "src/trace_processor/importers/common/clock_converter.h"
#include "src/trace_processor/importers/common/clock_tracker.h"
#include "src/trace_processor/sorter/trace_sorter.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace perfetto::trace_processor {
namespace {

constexpr int64_t kNanosPerSecond = 1000ll * 1000 * 1000;
constexpr int64_t kDayS = 24ll * 60 * 60;
// How far past the reference a log may start and still keep its year.
constexpr int64_t kAfterReferenceSlackS = 7 * kDayS;
// How far a line may step back from the line before it and keep its year.
constexpr int64_t kStepBackS = 31 * kDayS;
// Never earlier: the sorter drops negative timestamps, and a device clock
// near the epoch would otherwise put the log in 1969.
constexpr int32_t kMinYear = 1970;

int32_t UtcYearOf(int64_t epoch_s) {
  time_t t = static_cast<time_t>(epoch_s);
  const struct tm* tms = gmtime(&t);
  return tms ? tms->tm_year + 1900 : kMinYear;
}

}  // namespace

YearlessTimeResolver::YearlessTimeResolver(int64_t reference_s)
    : reference_s_(reference_s) {}

YearlessTimeResolver YearlessTimeResolver::FromContext(
    TraceProcessorContext* context) {
  const int64_t tz_s =
      context->clock_tracker->timezone_offset().value_or(0) / kNanosPerSecond;
  if (context->sorter->max_timestamp() != 0) {
    auto rt =
        context->clock_converter->ToRealtime(context->sorter->max_timestamp());
    if (rt.ok())
      return YearlessTimeResolver(*rt / kNanosPerSecond + tz_s);
  }
  // Not base::GetWallTimeS(): that reads a monotonic clock, not calendar time.
  return YearlessTimeResolver(static_cast<int64_t>(std::time(nullptr)) + tz_s);
}

int64_t YearlessTimeResolver::ToEpochS(int month,
                                       int day,
                                       int hour,
                                       int minute,
                                       int second) {
  const int64_t latest_s = reference_s_ + kAfterReferenceSlackS;
  auto in_year = [&](int32_t y) {
    return base::MkTime(y, month, day, hour, minute, second);
  };
  int32_t year;
  if (!year_) {
    year = std::max(UtcYearOf(latest_s), kMinYear);
    if (year > kMinYear && in_year(year) > latest_s)
      --year;
  } else {
    // The earliest year that puts this line at most kStepBackS before the
    // line before it, else the latest one; never after `latest_s`.
    year = std::max(*year_ - 1, kMinYear);
    for (int32_t y = year; y <= *year_ + 1; ++y) {
      int64_t t = in_year(y);
      if (t > latest_s)
        break;
      year = y;
      if (t >= prev_s_ - kStepBackS)
        break;
    }
  }
  year_ = year;
  prev_s_ = in_year(year);
  return prev_s_;
}

}  // namespace perfetto::trace_processor
