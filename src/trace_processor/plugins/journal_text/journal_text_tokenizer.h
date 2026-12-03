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

#ifndef SRC_TRACE_PROCESSOR_PLUGINS_JOURNAL_TEXT_JOURNAL_TEXT_TOKENIZER_H_
#define SRC_TRACE_PROCESSOR_PLUGINS_JOURNAL_TEXT_JOURNAL_TEXT_TOKENIZER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "perfetto/base/status.h"
#include "src/trace_processor/importers/common/chunked_trace_reader.h"
#include "src/trace_processor/plugins/journal_text/journal_text_event.h"
#include "src/trace_processor/sorter/trace_sorter.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/util/trace_blob_view_reader.h"

namespace perfetto::trace_processor::journal_text {

// The header of one line of `journalctl -o short-precise` or `-o short`:
//   Sep 08 12:54:45.601910 myhost sshd[1441]: msg
//   Sep 08 12:54:45 myhost kernel: msg
// It carries neither a year nor a zone: it is the local time of the machine.
struct JournalTextHeader {
  int month = 0;
  int day = 0;
  int hour = 0;
  int minute = 0;
  int second = 0;
  int64_t nanos = 0;
  std::string_view hostname;
  std::string_view tag;
  std::optional<uint32_t> pid;
  std::string_view message;
};

// Parses a line (no trailing newline) as an entry header. Returns nullopt for
// anything else, which in a journal is a continuation line of a multi-line
// message or a `-- ... --` marker.
std::optional<JournalTextHeader> ParseJournalTextHeader(std::string_view line);

// Syslog priority read from the level marker the program put at the start of
// its message ("ERR:", "[W/", glog's "E0908 ..."). The text formats drop the
// journal's PRIORITY field, so this is the only level left; unmarked messages
// get INFO, which is also journald's default for a service's stdout.
uint32_t InferPriority(std::string_view message);

// Sniffs whether a buffer starts with journal text, for trace-type detection.
bool IsJournalTextTrace(const uint8_t* data, size_t size);

class JournalTextTokenizer : public ChunkedTraceReader {
 public:
  explicit JournalTextTokenizer(TraceProcessorContext*);
  // Takes the lines' missing year from `ref_s` (seconds since the epoch).
  JournalTextTokenizer(TraceProcessorContext*, int64_t ref_s);
  ~JournalTextTokenizer() override;

  base::Status Parse(TraceBlobView) override;
  base::Status OnPushDataToSorter() override;
  void OnEventsFullyExtracted() override {}

 private:
  struct Entry {
    int64_t wall_ns = 0;
    JournalTextEvent event;
  };

  void ParseLine(std::string_view line);
  void FinishPending();
  int YearFor(const JournalTextHeader&) const;

  TraceProcessorContext* const context_;
  util::TraceBlobViewReader reader_;
  std::unique_ptr<TraceSorter::Stream<JournalTextEvent>> stream_;
  // The instant the lines' missing year is chosen around, in seconds.
  int64_t ref_s_ = 0;
  int32_t ref_year_ = 0;
  // The entry being read. Entries are held to the end of the file because the
  // zone is only known once the whole trace has been read.
  std::optional<Entry> pending_;
  std::string pending_message_;
  // Width of the pending header up to its message: journalctl indents a
  // multi-line message's later lines by exactly this much.
  size_t pending_prefix_len_ = 0;
  std::vector<Entry> entries_;
};

}  // namespace perfetto::trace_processor::journal_text

#endif  // SRC_TRACE_PROCESSOR_PLUGINS_JOURNAL_TEXT_JOURNAL_TEXT_TOKENIZER_H_
