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

#include "src/trace_processor/core/common/filter_kernels.h"

#include <cstddef>
#include <cstdint>
#include <optional>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/regex.h"
#include "perfetto/ext/base/string_view.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/util/glob.h"

namespace perfetto::trace_processor::core::filter {
namespace {

struct GlobComparator {
  bool operator()(StringPool::Id lhs, const util::GlobMatcher& m) const {
    return m.Matches(pool->Get(lhs));
  }
  const StringPool* pool;
};

struct BitVectorComparator {
  bool operator()(StringPool::Id lhs, const BitVector& m) const {
    return m.is_set(lhs.raw_id());
  }
};

struct RegexComparator {
  bool operator()(StringPool::Id lhs, const base::Regex& r) const {
    return r.PartialMatch(pool->Get(lhs));
  }
  const StringPool* pool;
};

}  // namespace

uint32_t MatchSmallStrings(const util::GlobMatcher& matcher,
                           const StringPool& pool,
                           BitVector* matches) {
  uint32_t ids = pool.MaxSmallStringId().raw_id() + 1;
  *matches = BitVector::CreateWithSize(ids);
  uint32_t below = 0;
  for (auto it = pool.CreateSmallStringIterator(); it; ++it) {
    uint32_t raw = it.StringId().raw_id();
    // Strings interned since `ids` was read are matched one at a time.
    if (raw >= ids) {
      break;
    }
    if (matcher.Matches(it.StringView())) {
      matches->set(raw);
    }
    below = raw + 1;
  }
  return below;
}

uint32_t* StringFilterGlob(const StringPool* string_pool,
                           const StringPool::Id* data,
                           const char* pattern,
                           const uint32_t* begin,
                           const uint32_t* end,
                           uint32_t* output) {
  auto matcher = util::GlobMatcher::FromPattern(pattern);

  // If glob pattern doesn't involve any special characters, use equality.
  if (matcher.IsEquality()) {
    std::optional<StringPool::Id> id =
        string_pool->GetId(base::StringView(pattern));
    if (!id) {
      return output;
    }
    const uint32_t* o_read = output;
    uint32_t* o_write = output;
    uint32_t id_raw = id->raw_id();
    for (const uint32_t* it = begin; it != end; ++it, ++o_read) {
      if (data[*it].raw_id() == id_raw) {
        *o_write++ = *o_read;
      }
    }
    return o_write;
  }

  // For very big string pools (or small ranges) or pools with large
  // strings run a standard glob function.
  if (size_t(end - begin) < string_pool->size() ||
      string_pool->HasLargeString()) {
    return Filter(data, begin, end, output, matcher,
                  GlobComparator{string_pool});
  }

  PERFETTO_DCHECK(!string_pool->HasLargeString());
  BitVector matches;
  MatchSmallStrings(matcher, *string_pool, &matches);

  return Filter(data, begin, end, output, matches, BitVectorComparator{});
}

uint32_t* StringFilterRegex(const StringPool* string_pool,
                            const StringPool::Id* data,
                            const base::Regex& regex,
                            const uint32_t* begin,
                            const uint32_t* end,
                            uint32_t* output) {
  return Filter(data, begin, end, output, regex, RegexComparator{string_pool});
}

}  // namespace perfetto::trace_processor::core::filter
