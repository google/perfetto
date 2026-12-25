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

#include "src/trace_processor/plugins/trace_export/trace_export.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/version.h"
#include "src/trace_processor/core/dataframe/arrow_serializer.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/exec/dataframe_scannable.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/core/parquet/parquet_serializer.h"
#include "src/trace_processor/core/plugin/plugin.h"
#include "src/trace_processor/plugins/trace_export/perfetto_export_manifest.h"
#include "src/trace_processor/plugins/trace_export/perfetto_export_reader.h"
#include "src/trace_processor/trace_reader_registry.h"
#include "src/trace_processor/util/decompressor.h"
#include "src/trace_processor/util/simple_json_serializer.h"
#include "src/trace_processor/util/tar_writer.h"

namespace perfetto::trace_processor::trace_export {
namespace {

// These tables describe the current parsing session rather than trace data.
// Restoring their rows would corrupt trackers in the loading instance. This
// filter is specific to the version-coupled kPerfetto format; kArrowTar exports
// every statically registered dataframe for external consumers.
//
// __intrinsic_histogram_bucket holds trace data, but its stat_id column
// references __intrinsic_stats, which is regenerated with fresh ids by the
// loading instance. Restoring buckets alone would leave dangling references,
// so they are skipped together with their parent table.
constexpr std::string_view kSkippedPerfettoTables[] = {
    "__intrinsic_trace_file",       "__intrinsic_trace_import_logs",
    "__intrinsic_build_flags",      "__intrinsic_modules",
    "__intrinsic_metadata",         "__intrinsic_stats",
    "__intrinsic_histogram_bucket",
};

bool IsSkippedPerfettoTable(const std::string& name) {
  return std::any_of(std::begin(kSkippedPerfettoTables),
                     std::end(kSkippedPerfettoTables),
                     [&](std::string_view skipped) { return name == skipped; });
}

class ExportTarWriterSink : public util::TarWriterSink {
 public:
  explicit ExportTarWriterSink(TraceProcessor::ExportOutput* output)
      : output_(output) {}

  base::Status Write(const void* data, size_t size) override {
    return output_->Write(data, size);
  }

  base::Status WriteFromFd(int, size_t) override {
    return base::ErrStatus("Export output does not support fd writes");
  }

 private:
  TraceProcessor::ExportOutput* output_;
};

class TraceExportPlugin : public Plugin<TraceExportPlugin> {
 public:
  ~TraceExportPlugin() override;

  void RegisterImporters(TraceReaderRegistry& registry) override {
    registry.Register(CreatePerfettoExportTableImporter(&state_));
  }

  void OnDataframesRegistered(
      const std::vector<PluginDataframe>& dataframes) override {
    state_.dataframes = &dataframes;
  }

  void CollectScannableOverrides(
      std::vector<std::pair<std::string, core::exec::Scannable*>>* out)
      override {
    for (const auto& [name, scannable] : state_.opened_scannables) {
      out->emplace_back(name, scannable.get());
    }
  }

 private:
  PerfettoExportPluginState state_;
};

TraceExportPlugin::~TraceExportPlugin() = default;

base::Status WriteArrowTable(util::TarWriter* tar,
                             const PluginDataframe& table,
                             const StringPool& pool,
                             core::dataframe::ArrowSerializer* serializer) {
  ASSIGN_OR_RETURN(size_t size, serializer->Prepare(*table.dataframe, pool));
  ASSIGN_OR_RETURN(auto file_writer,
                   tar->StreamFile(table.name + ".arrow", size));
  RETURN_IF_ERROR(serializer->Write(*table.dataframe, pool,
                                    [&](const uint8_t* data, size_t len) {
                                      return file_writer.Write(data, len);
                                    }));
  return file_writer.Finalize();
}

}  // namespace

void RegisterPlugin() {
  static PluginRegistration reg(
      []() -> std::unique_ptr<PluginBase> {
        return std::make_unique<TraceExportPlugin>();
      },
      TraceExportPlugin::kPluginId, TraceExportPlugin::kDepIds.data(),
      TraceExportPlugin::kDepIds.size());
  base::ignore_result(reg);
}

base::Status WriteExport(const std::vector<PluginDataframe>& dataframes,
                         const StringPool& pool,
                         TraceProcessor::ExportFormat format,
                         TraceProcessor::ExportOutput* output,
                         std::pair<int64_t, int64_t> trace_bounds) {
  if (!output) {
    return base::ErrStatus("Export output is null");
  }

  if (format == TraceProcessor::ExportFormat::kSqlite) {
    return base::ErrStatus("SQLite export must use random-access output");
  }
  bool compressed = format == TraceProcessor::ExportFormat::kArrowZstdTar;
  if ((compressed || format == TraceProcessor::ExportFormat::kPerfetto) &&
      !util::IsZstdSupported()) {
    return base::ErrStatus(
        "%s export requires a build of trace processor with zstd support",
        compressed ? "arrow_zstd_tar" : "perfetto");
  }

  util::TarWriter tar(std::make_unique<ExportTarWriterSink>(output));
  if (format == TraceProcessor::ExportFormat::kPerfetto) {
    std::vector<const PluginDataframe*> tables;
    for (const PluginDataframe& table : dataframes) {
      if (table.dataframe->row_count() == 0 ||
          IsSkippedPerfettoTable(table.name)) {
        continue;
      }
      tables.push_back(&table);
    }

    struct IndexEntry {
      std::string path;
      uint64_t offset;
      uint64_t size;
    };
    std::vector<IndexEntry> index_entries;
    uint64_t cur_off = 0;
    auto round_up_512 = [](uint64_t n) -> uint64_t {
      return (n + 511u) & ~uint64_t{511u};
    };
    auto add_indexed = [&](const std::string& name, const uint8_t* data,
                           size_t len) -> base::Status {
      uint64_t data_off = cur_off + 512u;
      RETURN_IF_ERROR(tar.AddFile(name, data, len));
      cur_off += 512u + round_up_512(len);
      index_entries.push_back({name, data_off, len});
      return base::OkStatus();
    };

    // 1. Write perfetto_manifest.json first so streaming readers see schemas
    //    before any table arrives.
    std::string manifest =
        SerializePerfettoExportManifest(tables, base::GetVersionString());
    RETURN_IF_ERROR(add_indexed(
        kPerfettoManifestFileName,
        reinterpret_cast<const uint8_t*>(manifest.data()), manifest.size()));

    // 2. Write each non-empty table as a .parquet member.
    std::vector<uint8_t> parquet_buf;
    for (const PluginDataframe* table : tables) {
      parquet_buf.clear();
      core::exec::DataframeScannable scannable(table->dataframe);
      RETURN_IF_ERROR(
          core::parquet::SerializeToParquet(scannable, &parquet_buf));
      RETURN_IF_ERROR(add_indexed(table->name + ".parquet", parquet_buf.data(),
                                  parquet_buf.size()));
    }

    // 3. Append hidden .perfetto_index.json (exact member offsets/sizes) and
    //    fixed 1-block .perfetto_footer.json at file_size - 2048 so random
    //    access readers locate every member without scanning tar headers.
    std::string index_json =
        json::SerializeJson([&](json::JsonValueSerializer&& root) {
          std::move(root).WriteDict([&](json::JsonDictSerializer& top) {
            if (trace_bounds.first != 0 || trace_bounds.second != 0) {
              top.AddArray("trace_bounds", [&](json::JsonArraySerializer& arr) {
                arr.AppendInt(trace_bounds.first);
                arr.AppendInt(trace_bounds.second);
              });
            }
            top.AddArray("members", [&](json::JsonArraySerializer& arr) {
              for (const IndexEntry& e : index_entries) {
                arr.AppendDict([&](json::JsonDictSerializer& d) {
                  d.AddString("path", e.path);
                  d.AddUint("offset", e.offset);
                  d.AddUint("size", e.size);
                });
              }
            });
          });
        });
    uint64_t index_offset = cur_off + 512u;
    RETURN_IF_ERROR(tar.AddFile(kPerfettoArchiveIndexFileName, index_json));
    cur_off += 512u + round_up_512(index_json.size());

    std::string footer_json =
        json::SerializeJson([&](json::JsonValueSerializer&& root) {
          std::move(root).WriteDict([&](json::JsonDictSerializer& top) {
            top.AddUint("index_offset", index_offset);
            top.AddUint("index_size", index_json.size());
          });
        });
    PERFETTO_CHECK(footer_json.size() <= 512u);
    RETURN_IF_ERROR(tar.AddFile(kPerfettoArchiveFooterFileName, footer_json));
    return tar.Finalize();
  }

  if (format == TraceProcessor::ExportFormat::kArrowTar ||
      format == TraceProcessor::ExportFormat::kArrowZstdTar) {
    core::dataframe::ArrowSerializer serializer(
        core::dataframe::ArrowSerializer::IdColumnMode::kInclude,
        compressed ? core::dataframe::ArrowCompression::kZstd
                   : core::dataframe::ArrowCompression::kNone);
    for (const PluginDataframe& table : dataframes) {
      RETURN_IF_ERROR(WriteArrowTable(&tar, table, pool, &serializer));
    }
  }
  return tar.Finalize();
}

}  // namespace perfetto::trace_processor::trace_export
