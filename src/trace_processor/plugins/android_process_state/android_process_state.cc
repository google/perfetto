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

#include "src/trace_processor/plugins/android_process_state/android_process_state.h"

#include <memory>
#include <utility>
#include <vector>

#include "src/trace_processor/core/plugin/plugin.h"
#include "src/trace_processor/core/plugin/registration.h"
#include "src/trace_processor/importers/proto/proto_importer_module.h"
#include "src/trace_processor/importers/proto/track_event_extension_parser.h"
#include "src/trace_processor/importers/proto/track_event_module.h"
#include "src/trace_processor/plugins/android_process_state/android_process_state_module.h"
#include "src/trace_processor/plugins/android_process_state/android_process_state_tracker.h"
#include "src/trace_processor/plugins/android_process_state/tables_py.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace perfetto::trace_processor::android_process_state {
namespace {

using tables::AndroidFreezerStateTable;
using tables::AndroidProcessGroupTable;
using tables::AndroidProcessStateTable;

class AndroidProcessState : public Plugin<AndroidProcessState> {
 public:
  ~AndroidProcessState() override;

  void RegisterDataframes(std::vector<PluginDataframe>& out) override {
    EnsureTables();
    out.push_back({&process_state_table_->dataframe(),
                   AndroidProcessStateTable::Name(),
                   {}});
    out.push_back({&freezer_state_table_->dataframe(),
                   AndroidFreezerStateTable::Name(),
                   {}});
    out.push_back({&process_group_table_->dataframe(),
                   AndroidProcessGroupTable::Name(),
                   {}});
  }

  void RegisterProtoImporterModules(
      ProtoImporterModuleContext* module_context,
      TraceProcessorContext* trace_context) override {
    EnsureTables();
    // One tracker per reader: its state belongs to one machine and is owned by
    // AndroidProcessStateModule for the lifetime of the reader.
    auto tracker = std::make_unique<AndroidProcessStateTracker>(
        trace_context, process_state_table_.get(), freezer_state_table_.get(),
        process_group_table_.get());
    auto* tracker_ptr = tracker.get();
    module_context->modules.emplace_back(
        std::make_unique<AndroidProcessStateModule>(module_context,
                                                    std::move(tracker)));
    if (module_context->track_module) {
      TrackEventExtensionParserContext* extension_parser_context =
          module_context->track_module->mutable_extension_parser_context();
      extension_parser_context->parsers.emplace_back(
          std::make_unique<AndroidProcessStateExtensionParser>(
              extension_parser_context, tracker_ptr));
    }
  }

 private:
  void EnsureTables() {
    if (!process_state_table_) {
      process_state_table_ = std::make_unique<AndroidProcessStateTable>(
          trace_context_->storage->mutable_string_pool());
    }
    if (!freezer_state_table_) {
      freezer_state_table_ = std::make_unique<AndroidFreezerStateTable>(
          trace_context_->storage->mutable_string_pool());
    }
    if (!process_group_table_) {
      process_group_table_ = std::make_unique<AndroidProcessGroupTable>(
          trace_context_->storage->mutable_string_pool());
    }
  }

  std::unique_ptr<AndroidProcessStateTable> process_state_table_;
  std::unique_ptr<AndroidFreezerStateTable> freezer_state_table_;
  std::unique_ptr<AndroidProcessGroupTable> process_group_table_;
};

AndroidProcessState::~AndroidProcessState() = default;

}  // namespace

void RegisterPlugin() {
  PERFETTO_TP_REGISTER_PLUGIN(AndroidProcessState);
}

}  // namespace perfetto::trace_processor::android_process_state
