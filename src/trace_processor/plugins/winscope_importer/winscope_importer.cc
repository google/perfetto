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

#include "src/trace_processor/plugins/winscope_importer/winscope_importer.h"

#include <memory>
#include <vector>

#include "perfetto/base/compiler.h"
#include "src/trace_processor/core/plugin/plugin.h"
#include "src/trace_processor/importers/proto/proto_importer_module.h"
#include "src/trace_processor/plugins/winscope_importer/tables_py.h"
#include "src/trace_processor/plugins/winscope_importer/winscope_module.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace perfetto::trace_processor::winscope_importer {

class WinscopeImporter : public Plugin<WinscopeImporter> {
 public:
  ~WinscopeImporter() override;

  void RegisterDataframes(std::vector<PluginDataframe>& out) override {
    EnsureTable();
    out.push_back({&buffer_stats_table_->dataframe(),
                   tables::WinscopeBufferStatsTable::Name(),
                   {}});
  }

  void RegisterProtoImporterModules(
      ProtoImporterModuleContext* module_context,
      TraceProcessorContext* trace_context) override {
    EnsureTable();
    module_context->modules.emplace_back(new WinscopeModule(
        module_context, trace_context, buffer_stats_table_.get()));
  }

 private:
  void EnsureTable() {
    if (!buffer_stats_table_) {
      buffer_stats_table_ = std::make_unique<tables::WinscopeBufferStatsTable>(
          trace_context_->storage->mutable_string_pool());
    }
  }

  std::unique_ptr<tables::WinscopeBufferStatsTable> buffer_stats_table_;
};

WinscopeImporter::~WinscopeImporter() = default;

void RegisterPlugin() {
  static PluginRegistration reg(
      []() -> std::unique_ptr<PluginBase> {
        return std::make_unique<WinscopeImporter>();
      },
      WinscopeImporter::kPluginId, WinscopeImporter::kDepIds.data(),
      WinscopeImporter::kDepIds.size());
  base::ignore_result(reg);
}

}  // namespace perfetto::trace_processor::winscope_importer
