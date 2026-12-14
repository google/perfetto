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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_MATCH_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_MATCH_H_

#include <cstdint>

#include "perfetto/base/compiler.h"
#include "perfetto/ext/base/string_view.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/filter_kernels.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/util/glob.h"

namespace perfetto::trace_processor::core::exec {

// A compiled GLOB pattern and, if every string in the pool has been matched
// with it, the results. Matching the pool first pays off when at least as many
// rows as it has strings are to be read, which a plan decides before running.
struct GlobMatch {
  explicit GlobMatch(base::StringView pattern)
      : matcher(util::GlobMatcher::FromPattern(pattern)) {}

  void MatchPool(const StringPool& pool) {
    matched_below = filter::MatchSmallStrings(matcher, pool, &matches);
  }

  PERFETTO_ALWAYS_INLINE bool Matches(StringPool::Id id,
                                      const StringPool& pool) const {
    // A large string's id has the top bit set, so it is never below.
    uint32_t raw = id.raw_id();
    return PERFETTO_LIKELY(raw < matched_below) ? matches.is_set(raw)
                                                : matcher.Matches(pool.Get(id));
  }

  util::GlobMatcher matcher;
  // Strings interned after the pool was matched have ids above these.
  BitVector matches;
  uint32_t matched_below = 0;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_MATCH_H_
