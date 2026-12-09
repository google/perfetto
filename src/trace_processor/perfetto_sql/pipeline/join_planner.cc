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

#include "src/trace_processor/perfetto_sql/pipeline/join_planner.h"

#include <algorithm>
#include <cstdint>
#include <tuple>
#include <vector>

#include "perfetto/ext/base/span.h"

namespace perfetto::trace_processor::pipeline::join_planner {
namespace {

// Hashing a row costs about ten times probing one; a sequence is only copied.
constexpr double kHashBuildCost = 10;

// Past this many times its largest domain, a composite key's cap is taken to
// be between broad tables, not a key.
constexpr double kCapRatioMax = 8;

}  // namespace

uint32_t ChooseBuildSide(const JoinSide& left, const JoinSide& right) {
  auto rank = [](const JoinSide& side) {
    return std::make_tuple(-BuildCost(side), side.unique);
  };
  return rank(left) > rank(right) ? 0 : 1;
}

double BuildCost(const JoinSide& side) {
  return side.rows * (side.width + 1) * (side.sequence ? 1 : kHashBuildCost);
}

double Domain(base::Span<const double> distinct, double fallback) {
  double domain = 0;
  for (double d : distinct) {
    domain = std::max(domain, d);
  }
  return std::max(domain > 0 ? domain : fallback, 1.0);
}

double EstimateJoinRows(JoinKind kind,
                        double left,
                        double right,
                        base::Span<const double> domains,
                        double cap) {
  double rows = left * right;
  double largest = 0;
  for (double domain : domains) {
    rows /= domain;
    largest = std::max(largest, domain);
  }
  cap = std::max(cap, 1.0);
  if (domains.size() > 1 && cap <= largest * kCapRatioMax) {
    rows = left * right / cap;
  }
  return kind == JoinKind::kLeft ? std::max(rows, left) : rows;
}

}  // namespace perfetto::trace_processor::pipeline::join_planner
