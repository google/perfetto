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

#ifndef SRC_TRACE_PROCESSOR_PLUGINS_JOURNAL_TEXT_JOURNAL_TEXT_EVENT_H_
#define SRC_TRACE_PROCESSOR_PLUGINS_JOURNAL_TEXT_JOURNAL_TEXT_EVENT_H_

#include <cstdint>

#include "src/trace_processor/containers/string_pool.h"

namespace perfetto::trace_processor::journal_text {

// One journal entry, handed from the tokenizer to the parser via the sorter.
struct alignas(8) JournalTextEvent {
  // 0 when the line carried no "[pid]".
  uint32_t pid = 0;
  // Syslog priority, 0 = EMERG .. 7 = DEBUG.
  uint32_t prio = 6;
  StringPool::Id tag = StringPool::Id::Null();
  StringPool::Id msg = StringPool::Id::Null();
  StringPool::Id hostname = StringPool::Id::Null();
};

}  // namespace perfetto::trace_processor::journal_text

#endif  // SRC_TRACE_PROCESSOR_PLUGINS_JOURNAL_TEXT_JOURNAL_TEXT_EVENT_H_
