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

#ifndef SRC_TRACE_PROCESSOR_PLUGINS_JOURNAL_TEXT_JOURNAL_TEXT_PARSER_H_
#define SRC_TRACE_PROCESSOR_PLUGINS_JOURNAL_TEXT_JOURNAL_TEXT_PARSER_H_

#include <cstdint>

#include "src/trace_processor/plugins/journal_text/journal_text_event.h"
#include "src/trace_processor/sorter/trace_sorter.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace perfetto::trace_processor::journal_text {

// Writes journal text entries into the logs table as log_source
// 'systemd_journald', the same rows the linux.systemd_journald data source
// produces, so the Journald logs track and the stdlib views over `logs` read
// them unchanged.
class JournalTextParser
    : public TraceSorter::Sink<JournalTextEvent, JournalTextParser> {
 public:
  explicit JournalTextParser(TraceProcessorContext*);
  ~JournalTextParser() override;

  void Parse(int64_t ts, JournalTextEvent);

 private:
  TraceProcessorContext* const context_;
  StringPool::Id journald_source_id_;
  StringPool::Id hostname_key_id_;
};

}  // namespace perfetto::trace_processor::journal_text

#endif  // SRC_TRACE_PROCESSOR_PLUGINS_JOURNAL_TEXT_JOURNAL_TEXT_PARSER_H_
