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

#include "src/trace_processor/plugins/journal_text/journal_text_parser.h"

#include <cstdint>
#include <optional>

#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/process_tracker.h"
#include "src/trace_processor/plugins/journal_text/journal_text_event.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/log_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/types/variadic.h"

namespace perfetto::trace_processor::journal_text {

JournalTextParser::JournalTextParser(TraceProcessorContext* context)
    : context_(context),
      journald_source_id_(context->storage->InternString("systemd_journald")),
      hostname_key_id_(context->storage->InternString("hostname")) {}

JournalTextParser::~JournalTextParser() = default;

void JournalTextParser::Parse(int64_t ts, JournalTextEvent evt) {
  // The text carries the process id only, so the entry goes on its main
  // thread, as the data source does for an entry without a tid.
  std::optional<UniqueTid> utid;
  if (evt.pid != 0)
    utid = context_->process_tracker->UpdateThread(evt.pid, evt.pid);

  tables::LogTable::Row row;
  row.ts = ts;
  row.utid = utid;
  row.prio = evt.prio;
  row.log_source = journald_source_id_;
  if (!evt.tag.is_null())
    row.tag = evt.tag;
  row.msg = evt.msg;
  auto id = context_->storage->mutable_log_table()->Insert(row).id;

  ArgsTracker args_tracker(context_->storage.get());
  auto inserter = args_tracker.AddArgsTo(id);
  if (!evt.hostname.is_null())
    inserter.AddArg(hostname_key_id_, Variadic::String(evt.hostname));
}

}  // namespace perfetto::trace_processor::journal_text
