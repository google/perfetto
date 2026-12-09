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

// A compiled GLOB pattern and its results for the strings matched so far.
struct GlobMatch {
  explicit GlobMatch(base::StringView pattern)
      : matcher(util::GlobMatcher::FromPattern(pattern)) {}

  // Matching the whole pool once costs no more than the rows matched so far.
  PERFETTO_ALWAYS_INLINE void WillMatch(uint32_t count,
                                        const StringPool& pool) {
    if (!matched_below && rows >= pool.size()) {
      MatchPool(pool);
    }
    if (!matched_below) {
      rows += count;
    }
  }

  PERFETTO_ALWAYS_INLINE bool MatchesAfterPool(StringPool::Id id,
                                               const StringPool& pool) const {
    uint32_t raw = id.raw_id();
    return id.is_large_string() || raw >= matched_below
               ? matcher.Matches(pool.Get(id))
               : matches.is_set(raw);
  }

  bool Matches(StringPool::Id id, const StringPool& pool) const {
    return matched_below ? MatchesAfterPool(id, pool)
                         : matcher.Matches(pool.Get(id));
  }

  PERFETTO_NO_INLINE void MatchPool(const StringPool& pool) {
    matched_below = filter::MatchSmallStrings(matcher, pool, &matches);
  }

  util::GlobMatcher matcher;
  uint64_t rows = 0;
  // Strings interned after the pool was matched have ids above these.
  BitVector matches;
  uint32_t matched_below = 0;
};

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_MATCH_H_
