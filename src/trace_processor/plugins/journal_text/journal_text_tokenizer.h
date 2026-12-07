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

#include "perfetto/base/status.h"
#include "src/trace_processor/importers/common/chunked_trace_reader.h"
#include "src/trace_processor/importers/common/yearless_time.h"
#include "src/trace_processor/plugins/journal_text/journal_text_event.h"
#include "src/trace_processor/sorter/trace_sorter.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/util/trace_blob_view_reader.h"

namespace perfetto::trace_processor::journal_text {

// Sniffs whether a buffer starts with journal text, for trace-type detection.
bool IsJournalTextTrace(const uint8_t* data, size_t size);

class JournalTextTokenizer : public ChunkedTraceReader {
 public:
  explicit JournalTextTokenizer(TraceProcessorContext*);
  // `years` gives the lines their year; tests pass one with a fixed reference.
  JournalTextTokenizer(TraceProcessorContext*, YearlessTimeResolver years);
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

  TraceProcessorContext* const context_;
  util::TraceBlobViewReader reader_;
  std::unique_ptr<TraceSorter::Stream<JournalTextEvent>> stream_;
  // Gives the lines their missing year, in file order.
  YearlessTimeResolver years_;
  // Local time minus this is UTC: the zone the trace recorded (SystemInfo
  // timezone_off_mins).
  const int64_t tz_ns_;
  // The entry being read; it ends at the next header or marker line.
  std::optional<Entry> pending_;
  std::string pending_message_;
  // Width of the pending header up to its message: journalctl indents a
  // multi-line message's later lines by exactly this much.
  size_t pending_prefix_len_ = 0;
};

}  // namespace perfetto::trace_processor::journal_text

#endif  // SRC_TRACE_PROCESSOR_PLUGINS_JOURNAL_TEXT_JOURNAL_TEXT_TOKENIZER_H_
