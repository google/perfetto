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

#include "src/trace_processor/plugins/journal_text/journal_text_tokenizer.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/base/time.h"
#include "perfetto/ext/base/string_view.h"
#include "perfetto/trace_processor/trace_blob_view.h"
#include "src/trace_processor/importers/common/clock_converter.h"
#include "src/trace_processor/importers/common/clock_tracker.h"
#include "src/trace_processor/importers/common/stats_tracker.h"
#include "src/trace_processor/plugins/journal_text/journal_text_event.h"
#include "src/trace_processor/plugins/journal_text/journal_text_parser.h"
#include "src/trace_processor/sorter/trace_sorter.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/types/trace_manifest_state.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/util/trace_type.h"

namespace perfetto::trace_processor::journal_text {
namespace {

constexpr int64_t kNanosPerSecond = 1000ll * 1000 * 1000;

// base::MkTime's lower bound.
constexpr int kMinYear = 1900;

std::string_view ToStringView(const TraceBlobView& tbv) {
  return {reinterpret_cast<const char*>(tbv.data()), tbv.size()};
}

bool StartsWith(std::string_view s, std::string_view prefix) {
  return s.substr(0, prefix.size()) == prefix;
}

bool EndsWith(std::string_view s, std::string_view suffix) {
  return s.size() >= suffix.size() &&
         s.substr(s.size() - suffix.size()) == suffix;
}

bool IsDigit(char c) {
  return c >= '0' && c <= '9';
}

class Cursor {
 public:
  explicit Cursor(std::string_view s) : s_(s) {}

  std::string_view rest() const { return s_; }

  bool Consume(char c) {
    if (s_.empty() || s_[0] != c)
      return false;
    s_.remove_prefix(1);
    return true;
  }

  // Exactly `n` digits.
  std::optional<int> Digits(size_t n) {
    if (s_.size() < n)
      return std::nullopt;
    int v = 0;
    for (size_t i = 0; i < n; ++i) {
      if (!IsDigit(s_[i]))
        return std::nullopt;
      v = v * 10 + (s_[i] - '0');
    }
    s_.remove_prefix(n);
    return v;
  }

  // A run of digits read as a fraction of a second, in ns.
  std::optional<int64_t> Fraction() {
    size_t n = 0;
    int64_t v = 0;
    int64_t scale = kNanosPerSecond;
    for (; n < s_.size() && IsDigit(s_[n]); ++n) {
      if (scale >= 10) {
        scale /= 10;
        v += (s_[n] - '0') * scale;
      }
    }
    if (n == 0)
      return std::nullopt;
    s_.remove_prefix(n);
    return v;
  }

  // Characters up to the next space, which is left in place.
  std::string_view Token() {
    size_t sp = s_.find(' ');
    if (sp == 0 || sp == std::string_view::npos)
      return {};
    std::string_view t = s_.substr(0, sp);
    s_.remove_prefix(sp);
    return t;
  }

 private:
  std::string_view s_;
};

std::optional<int> MonthFromAbbrev(std::string_view s) {
  static constexpr std::array<std::string_view, 12> kMonths = {
      "Jan", "Feb", "Mar", "Apr", "May", "Jun",
      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  for (size_t i = 0; i < kMonths.size(); ++i) {
    if (s == kMonths[i])
      return static_cast<int>(i + 1);
  }
  return std::nullopt;
}

// HH:MM:SS with an optional fraction.
bool ParseClock(Cursor& c, JournalTextHeader& h) {
  auto hour = c.Digits(2);
  if (!hour || !c.Consume(':'))
    return false;
  auto minute = c.Digits(2);
  if (!minute || !c.Consume(':'))
    return false;
  auto second = c.Digits(2);
  if (!second)
    return false;
  h.hour = *hour;
  h.minute = *minute;
  h.second = *second;
  if (c.Consume('.')) {
    auto nanos = c.Fraction();
    if (!nanos)
      return false;
    h.nanos = *nanos;
  }
  return h.hour < 24 && h.minute < 60 && h.second <= 60;
}

// "Sep 08 12:54:45.601910" / "Sep 08 12:54:45".
bool ParseTimestamp(Cursor& c, JournalTextHeader& h) {
  std::string_view rest = c.rest();
  if (rest.size() < 4 || rest[3] != ' ')
    return false;
  auto month = MonthFromAbbrev(rest.substr(0, 3));
  if (!month)
    return false;
  c = Cursor(rest.substr(4));
  auto day = c.Digits(2);
  if (!day || !c.Consume(' '))
    return false;
  h.month = *month;
  h.day = *day;
  return ParseClock(c, h);
}

std::optional<JournalTextHeader> ParseHeader(std::string_view line,
                                             bool allow_truncated) {
  JournalTextHeader h;
  Cursor c(line);
  if (!ParseTimestamp(c, h) || h.month < 1 || h.month > 12 || h.day < 1 ||
      h.day > 31 || !c.Consume(' ')) {
    return std::nullopt;
  }
  h.hostname = c.Token();
  if (h.hostname.empty() || !c.Consume(' '))
    return std::nullopt;

  // "tag[pid]: message", "tag: message", or "tag:" with an empty message.
  std::string_view rest = c.rest();
  std::string_view tag_part;
  size_t sep = rest.find(": ");
  if (sep != std::string_view::npos) {
    tag_part = rest.substr(0, sep);
    h.message = rest.substr(sep + 2);
  } else if (EndsWith(rest, ":")) {
    tag_part = rest.substr(0, rest.size() - 1);
  } else if (allow_truncated) {
    tag_part = rest;
  } else {
    return std::nullopt;
  }
  size_t open = tag_part.rfind('[');
  if (open != std::string_view::npos && EndsWith(tag_part, "]")) {
    std::string_view digits =
        tag_part.substr(open + 1, tag_part.size() - open - 2);
    // At most 9 digits, so the value fits in a uint32_t.
    uint32_t pid = 0;
    bool all_digits = !digits.empty() && digits.size() <= 9;
    for (char ch : digits) {
      all_digits = all_digits && IsDigit(ch);
      pid = pid * 10 + static_cast<uint32_t>(ch - '0');
    }
    if (all_digits) {
      h.pid = pid;
      tag_part = tag_part.substr(0, open);
    }
  }
  if (tag_part.empty())
    return std::nullopt;
  h.tag = tag_part;
  return h;
}

std::optional<uint32_t> LevelLetter(char c) {
  switch (c) {
    case 'V':
    case 'D':
      return 7;
    case 'I':
      return 6;
    case 'W':
      return 4;
    case 'E':
      return 3;
    case 'F':
      return 2;
    default:
      return std::nullopt;
  }
}

}  // namespace

std::optional<JournalTextHeader> ParseJournalTextHeader(std::string_view line) {
  return ParseHeader(line, /*allow_truncated=*/false);
}

uint32_t InferPriority(std::string_view m) {
  // "[I/tag] ...".
  if (m.size() >= 3 && m[0] == '[' && m[2] == '/') {
    if (auto p = LevelLetter(m[1]))
      return *p;
  }
  // glog: "E0908 12:54:45.123456 ..." or "W20260908 12:54:45.123456 ...".
  if (m.size() >= 6 &&
      (m[0] == 'I' || m[0] == 'W' || m[0] == 'E' || m[0] == 'F')) {
    size_t n = 1;
    while (n < m.size() && IsDigit(m[n]))
      ++n;
    if ((n == 5 || n == 9) && n < m.size() && m[n] == ' ')
      return *LevelLetter(m[0]);
  }
  // "ERR: ...", "WARNING: ...", "W: ...".
  static constexpr std::array<std::pair<std::string_view, uint32_t>, 16>
      kWords = {{{"FATAL", 2},
                 {"CRIT", 2},
                 {"ERROR", 3},
                 {"ERR", 3},
                 {"E", 3},
                 {"WARNING", 4},
                 {"WARN", 4},
                 {"W", 4},
                 {"INFO", 6},
                 {"I", 6},
                 {"DEBUG", 7},
                 {"DBG", 7},
                 {"D", 7},
                 {"VERBOSE", 7},
                 {"VERB", 7},
                 {"V", 7}}};
  size_t colon = m.find(':');
  if (colon != std::string_view::npos && colon <= 7) {
    std::string_view word = m.substr(0, colon);
    for (const auto& [w, p] : kWords) {
      if (word == w)
        return p;
    }
  }
  return 6;
}

bool IsJournalTextTrace(const uint8_t* data, size_t size) {
  std::string_view s(reinterpret_cast<const char*>(data),
                     std::min(size, kGuessTraceMaxLookahead));
  // journalctl's own banner.
  if (StartsWith(s, "-- Logs begin at ") ||
      StartsWith(s, "-- Journal begins at ")) {
    return true;
  }
  size_t nl = s.find('\n');
  bool truncated = nl == std::string_view::npos;
  std::string_view line = truncated ? s : s.substr(0, nl);
  if (!line.empty() && line.back() == '\r')
    line.remove_suffix(1);
  return ParseHeader(line, /*allow_truncated=*/truncated).has_value();
}

JournalTextTokenizer::JournalTextTokenizer(TraceProcessorContext* ctx)
    : context_(ctx),
      stream_(
          ctx->sorter->CreateStream(std::make_unique<JournalTextParser>(ctx))) {
  // The lines have no year: take it from the end of whatever was read
  // before this file (the trace, in an archive), else from the calendar now
  // (base::GetWallTimeS() is a monotonic clock, not calendar time).
  int64_t ref_s = static_cast<int64_t>(std::time(nullptr));
  if (ctx->sorter->max_timestamp() != 0) {
    auto rt = ctx->clock_converter->ToRealtime(ctx->sorter->max_timestamp());
    if (rt.ok())
      ref_s = *rt / kNanosPerSecond;
  }
  time_t t = static_cast<time_t>(ref_s);
  const struct tm* tm = gmtime(&t);
  ref_s_ = ref_s;
  ref_year_ = tm ? tm->tm_year + 1900 : 1970;
}

JournalTextTokenizer::~JournalTextTokenizer() = default;

int JournalTextTokenizer::YearFor(const JournalTextHeader& h) const {
  // The year that puts the entry nearest the reference, so a journal that
  // crosses New Year on either side of it stays in one piece.
  int best = std::max(ref_year_, kMinYear);
  int64_t best_dist = -1;
  for (int y = std::max(ref_year_ - 1, kMinYear); y <= ref_year_ + 1; ++y) {
    int64_t s = base::MkTime(y, h.month, h.day, h.hour, h.minute, h.second);
    int64_t dist = s > ref_s_ ? s - ref_s_ : ref_s_ - s;
    if (best_dist < 0 || dist < best_dist) {
      best = y;
      best_dist = dist;
    }
  }
  return best;
}

base::Status JournalTextTokenizer::Parse(TraceBlobView blob) {
  reader_.PushBack(std::move(blob));
  for (;;) {
    auto it = reader_.GetIterator();
    auto r = it.MaybeFindAndRead('\n');
    if (!r)
      return base::OkStatus();
    std::string_view line = ToStringView(*r);
    reader_.PopFrontUntil(it.file_offset());
    ParseLine(line);
  }
}

void JournalTextTokenizer::ParseLine(std::string_view line) {
  if (!line.empty() && line.back() == '\r')
    line.remove_suffix(1);
  if (line.empty())
    return;

  // journalctl's markers: "-- Boot <id> --", "-- Reboot --",
  // "-- Logs begin at ... --", "-- No entries --".
  if (StartsWith(line, "-- ") && EndsWith(line, " --")) {
    FinishPending();
    return;
  }

  std::optional<JournalTextHeader> h = ParseJournalTextHeader(line);
  if (!h) {
    bool indented = pending_ && line.size() >= pending_prefix_len_ &&
                    line.find_first_not_of(' ') >= pending_prefix_len_;
    if (indented) {
      pending_message_ += '\n';
      pending_message_.append(line.substr(pending_prefix_len_));
    } else {
      context_->stats_tracker->IncrementStats(
          stats::systemd_journal_num_failed);
    }
    return;
  }

  FinishPending();
  Entry e;
  e.wall_ns = base::MkTime(YearFor(*h), h->month, h->day, h->hour, h->minute,
                           h->second) *
                  kNanosPerSecond +
              h->nanos;
  e.event.pid = h->pid.value_or(0);
  e.event.tag = context_->storage->InternString(
      base::StringView(h->tag.data(), h->tag.size()));
  e.event.hostname = context_->storage->InternString(
      base::StringView(h->hostname.data(), h->hostname.size()));
  pending_ = e;
  pending_message_.assign(h->message);
  pending_prefix_len_ = line.size() - h->message.size();
}

void JournalTextTokenizer::FinishPending() {
  if (!pending_)
    return;
  pending_->event.msg =
      context_->storage->InternString(base::StringView(pending_message_));
  pending_->event.prio = InferPriority(pending_message_);
  entries_.push_back(*pending_);
  pending_.reset();
}

base::Status JournalTextTokenizer::OnPushDataToSorter() {
  // The last line may have no trailing newline.
  if (reader_.avail() > 0) {
    auto rest = reader_.SliceOff(reader_.start_offset(), reader_.avail());
    if (rest)
      ParseLine(ToStringView(*rest));
    reader_.PopFrontBytes(reader_.avail());
  }
  FinishPending();

  // Local time becomes UTC through the zone the trace recorded (SystemInfo
  // timezone_off_mins). With no trace alongside, the zone is unknown and the
  // file's times are taken as UTC.
  const int64_t tz_ns = context_->clock_tracker->timezone_offset().value_or(0);

  for (Entry& e : entries_) {
    int64_t utc_ns = e.wall_ns - tz_ns;
    std::optional<int64_t> trace_ts =
        context_->clock_tracker->ConvertDefaultClockToTraceTime(utc_ns);
    if (!trace_ts) {
      context_->stats_tracker->IncrementStats(
          stats::systemd_journal_num_failed);
      continue;
    }
    context_->stats_tracker->IncrementStats(stats::systemd_journal_num_total);
    stream_->Push(*trace_ts, e.event);
  }
  entries_.clear();
  entries_.shrink_to_fit();
  return base::OkStatus();
}

}  // namespace perfetto::trace_processor::journal_text
