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
#ifndef SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_COST_H_
#define SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_COST_H_

#include <cmath>

// Relative weights of the work each stage of a plan does, by which plans for
// the same rows are compared (see OutputProperties::cost).
namespace perfetto::trace_processor::pipeline::cost {

inline constexpr double kFixed = 5.0;
inline constexpr double kLimit = 10.0;
inline constexpr double kSmallValueLookup = 10.0;
inline constexpr double kIdOrSetIdLookup = 20.0;
inline constexpr double kListSetup = 30.0;
inline constexpr double kInSetup = 1000.0;

// SQLite stepping and reading a row costs ~40x a filter step on the same row,
// so a filter that drops rows must always be cheaper than returning them.
inline constexpr double kOutputPerRow = 40.0;
inline constexpr double kLinearFilterPerRow = 5.0;
inline constexpr double kListPerRow = 10.0;
inline constexpr double kBinarySearchLogFactor = 10.0;
inline constexpr double kInOrDistinctPerRow = 10.0;
inline constexpr double kNullPruneOrStringFilterPerRow = 15.0;
inline constexpr double kSortLogLinearFactor = 15.0;

// An estimate is counted in whole rows, and none still costs kFixed.
inline double Linear(double rows, double factor) {
  double n = std::floor(rows);
  return n <= 0 ? kFixed : factor * n;
}

inline double Log(double rows, double factor) {
  double n = std::floor(rows);
  return n <= 0 ? kFixed : factor * std::log2(n);
}

inline double LogLinear(double rows, double factor) {
  double n = std::floor(rows);
  return n <= 0 ? kFixed : factor * n * std::log2(n);
}

}  // namespace perfetto::trace_processor::pipeline::cost

#endif  // SRC_TRACE_PROCESSOR_PERFETTO_SQL_PIPELINE_COST_H_
