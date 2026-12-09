/*
 * Copyright (C) 2022 The Android Open Source Project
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

#include "src/trace_processor/util/glob.h"

#include <cstddef>
#include <cstdint>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/string_view.h"

namespace perfetto::trace_processor::util {

namespace {

// Reads the UTF-8 character starting at |*pos| and moves |*pos| past it. As in
// SQLite, a byte which cannot start a character is read as one on its own.
uint32_t ReadUtf8(base::StringView str, size_t* pos) {
  auto c = static_cast<uint8_t>(str.at((*pos)++));
  if (c < 0xc0) {
    return c;
  }
  uint32_t cp = c >= 0xf0 ? (c & 0x07u) : c >= 0xe0 ? (c & 0x0fu) : (c & 0x1fu);
  while (*pos < str.size() &&
         (static_cast<uint8_t>(str.at(*pos)) & 0xc0) == 0x80) {
    cp = (cp << 6) | (static_cast<uint8_t>(str.at((*pos)++)) & 0x3fu);
  }
  return cp;
}

enum class ClassMatch { kMatch, kNoMatch, kUnterminated };

// Matches |c| against the character class starting just after the '[' at
// |*pos| and moves |*pos| past the closing ']'. Follows SQLite's
// patternCompare.
ClassMatch MatchCharacterClass(base::StringView pattern,
                               size_t* pos,
                               uint32_t c) {
  size_t p = *pos;
  size_t n = pattern.size();
  bool invert = false;
  bool seen = false;
  if (p < n && pattern.at(p) == '^') {
    invert = true;
    ++p;
  }
  if (p < n && pattern.at(p) == ']') {
    seen = c == ']';
    ++p;
  }
  uint32_t prior = 0;
  while (p < n && pattern.at(p) != ']') {
    uint32_t c2 = ReadUtf8(pattern, &p);
    if (c2 == '-' && p < n && pattern.at(p) != ']' && prior > 0) {
      uint32_t end = ReadUtf8(pattern, &p);
      seen |= prior <= c && c <= end;
      prior = 0;
    } else {
      seen |= c == c2;
      prior = c2;
    }
  }
  if (p >= n) {
    return ClassMatch::kUnterminated;
  }
  *pos = p + 1;
  return seen != invert ? ClassMatch::kMatch : ClassMatch::kNoMatch;
}

}  // namespace

GlobMatcher::GlobMatcher(base::StringView pattern_str)
    : pattern_(pattern_str.size() + 1) {
  base::StringCopy(pattern_.data(), pattern_str.data(), pattern_.size());

  base::StringView pattern(pattern_.data());

  // Note: see the class header for how this algorithm works.
  size_t segment_start = 0;
  auto create_segment = [this, &segment_start, &pattern](size_t i) {
    base::StringView segment = pattern.substr(segment_start, i - segment_start);
    if (!segment.empty()) {
      segments_.emplace_back(segment);
    }
    return segment.empty();
  };

  for (size_t i = 0; i < pattern.size(); ++i) {
    char c = pattern.at(i);
    contains_char_class_or_question_ |= c == '?' || c == '[';
    if (c == '*') {
      create_segment(i);
      segment_start = i + 1;
    }
  }

  // Ensure we add any remaining characters as a segment.
  bool empty_segment = create_segment(pattern.size());
  leading_star_ = !pattern.empty() && pattern.at(0) == '*';
  trailing_star_ = !pattern.empty() && empty_segment;
}

bool GlobMatcher::Matches(base::StringView in) const {
  if (contains_char_class_or_question_) {
    return MatchesByCharacter(in);
  }

  // If there are no segments, that means the pattern is either '' or '*'
  // (or '**', '***' etc which is really the same as '*'). This means
  // we are match if either a) there is a leading star (== trailing star) or
  // b) the input string is empty.
  if (segments_.empty()) {
    PERFETTO_DCHECK(leading_star_ == trailing_star_);
    return leading_star_ || in.empty();
  }

  // If there is only one segment and no stars we need an equality match.
  if (segments_.size() == 1 && !leading_star_ && !trailing_star_) {
    return in == segments_.front();
  }

  // If there's no leading star, the first segment needs to be handled
  // separately because it *needs* to be anchored to the left of the
  // string rather than appearing at some point later.
  if (!leading_star_ && !base::StartsWith(in, segments_.front())) {
    return false;
  }

  // Similarly, if there's no trailing star, the last segment needs to be
  // "anchored" to the right of the string.
  if (!trailing_star_ && !base::EndsWith(in, segments_.back())) {
    return false;
  }

  // For any segment we haven't checked, they needs to appear in the string
  // sequentially with possibly some characters separating them. To handle
  // this, we just need to iteratively find each segment, starting from the
  // previous segment.
  const base::StringView* segment_start =
      segments_.begin() + (leading_star_ ? 0 : 1);
  const base::StringView* segment_end =
      segments_.end() - (trailing_star_ ? 0 : 1);
  size_t find_idx = leading_star_ ? 0 : segments_.front().size();
  for (const base::StringView* segment = segment_start; segment < segment_end;
       ++segment) {
    size_t pos = in.find(*segment, find_idx);
    if (pos == base::StringView::npos) {
      return false;
    }
    find_idx = pos + segment->size();
  }

  // The last segment must not overlap the ones found before it.
  if (!trailing_star_ && find_idx + segments_.back().size() > in.size()) {
    return false;
  }
  return true;
}

bool GlobMatcher::MatchesByCharacter(base::StringView in) const {
  base::StringView pattern(pattern_.data());
  size_t t = 0;
  size_t p = 0;
  bool has_star = false;
  size_t star_p = 0;
  size_t star_t = 0;
  while (t < in.size()) {
    if (p < pattern.size()) {
      char pc = pattern.at(p);
      if (pc == '*') {
        has_star = true;
        star_p = ++p;
        star_t = t;
        continue;
      }
      if (pc == '?') {
        ReadUtf8(in, &t);
        ++p;
        continue;
      }
      if (pc == '[') {
        size_t next_t = t;
        uint32_t c = ReadUtf8(in, &next_t);
        size_t next_p = p + 1;
        ClassMatch m = MatchCharacterClass(pattern, &next_p, c);
        if (m == ClassMatch::kUnterminated) {
          return false;
        }
        if (m == ClassMatch::kMatch) {
          t = next_t;
          p = next_p;
          continue;
        }
      } else if (pc == in.at(t)) {
        ++t;
        ++p;
        continue;
      }
    }
    if (!has_star) {
      return false;
    }
    // Retry with the last star taking one more character.
    ReadUtf8(in, &star_t);
    t = star_t;
    p = star_p;
  }
  while (p < pattern.size() && pattern.at(p) == '*') {
    ++p;
  }
  return p == pattern.size();
}

}  // namespace perfetto::trace_processor::util
