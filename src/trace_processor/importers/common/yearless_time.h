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
#include <optional>

namespace perfetto::trace_processor {

class TraceProcessorContext;

// Gives a year to the wall times of a text log that prints none, such as
// logcat ("MM-DD hh:mm:ss") or journalctl ("Mon DD hh:mm:ss"). Feed it one
// file's lines in order; call Restart() before the next file or section.
//
// The log is assumed to end at the reference: no line is put more than a week
// after it. The first line gets the latest such year. Each later line gets the
// earliest year that puts it no more than a month before the line before it:
// logs run forward, across New Year or a gap of any length, with small steps
// back allowed. A line that fits no year that way (a wrong clock: early boot
// logs "01-01") gets the latest year allowed, and the lines after it recover.
// Logs over a year long get their first lines a year late.
class YearlessTimeResolver {
 public:
  // `reference_s`: local wall time at which the log ends, in seconds since
  // the epoch.
  explicit YearlessTimeResolver(int64_t reference_s);

  // The reference is the end of what was imported before this file (the
  // trace, in an archive) as REALTIME, else the current time; shifted to
  // local time by the trace's timezone offset when it has one.
  static YearlessTimeResolver FromContext(TraceProcessorContext*);

  // Local wall time with no year, in seconds since the epoch.
  int64_t ToEpochS(int month, int day, int hour, int minute, int second);

  // Forgets the lines seen so far; the next line is a first line again.
  void Restart() { year_.reset(); }

 private:
  int64_t reference_s_;
  std::optional<int32_t> year_;
  int64_t prev_s_ = 0;
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_COMMON_YEARLESS_TIME_H_
