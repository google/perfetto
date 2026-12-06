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

#include "src/trace_processor/plugins/journal_text/journal_text.h"

#include <cstddef>
#include <cstdint>
#include <memory>

#include "perfetto/base/compiler.h"
#include "src/trace_processor/core/plugin/plugin.h"
#include "src/trace_processor/importers/common/chunked_trace_reader.h"
#include "src/trace_processor/plugins/journal_text/journal_text_tokenizer.h"
#include "src/trace_processor/trace_reader_registry.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/util/trace_type.h"

namespace perfetto::trace_processor::journal_text {
namespace {

// systemd journal as text: `journalctl -o short` / `-o short-precise` output.
class JournalTextImporter : public TraceImporter<JournalTextImporter> {
 public:
  JournalTextImporter() : TraceImporter(MakeDescriptor()) {}

  SniffResult Sniff(const uint8_t* data, size_t size) const override {
    return {IsJournalTextTrace(data, size)};
  }

  base::StatusOr<std::unique_ptr<ChunkedTraceReader>> CreateReader(
      TraceProcessorContext* context,
      uint32_t) const override {
    return std::unique_ptr<ChunkedTraceReader>(
        std::make_unique<JournalTextTokenizer>(context));
  }

 private:
  static TraceTypeDescriptor MakeDescriptor() {
    TraceTypeDescriptor d;
    d.name = "journal_text";
    d.clock_policy = TraceClockPolicy::kRealtime;
    // After logcat (185), whose lines start with digits, and before the
    // collapsed-stack (190) and systrace (200) fallbacks.
    d.detection_priority = 188;
    return d;
  }
};

class JournalTextPlugin : public Plugin<JournalTextPlugin> {
 public:
  ~JournalTextPlugin() override;

  void RegisterImporters(TraceReaderRegistry& registry) override {
    registry.Register(std::make_unique<JournalTextImporter>());
  }
};

JournalTextPlugin::~JournalTextPlugin() = default;

}  // namespace

void RegisterPlugin() {
  static PluginRegistration reg(
      []() -> std::unique_ptr<PluginBase> {
        return std::make_unique<JournalTextPlugin>();
      },
      JournalTextPlugin::kPluginId, JournalTextPlugin::kDepIds.data(),
      JournalTextPlugin::kDepIds.size());
  base::ignore_result(reg);
}

}  // namespace perfetto::trace_processor::journal_text
