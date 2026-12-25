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

#ifndef SRC_TRACE_PROCESSOR_PLUGINS_TRACE_EXPORT_PERFETTO_EXPORT_READER_H_
#define SRC_TRACE_PROCESSOR_PLUGINS_TRACE_EXPORT_PERFETTO_EXPORT_READER_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/trace_processor/io.h"
#include "perfetto/trace_processor/trace_blob_view.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/core/plugin/registration.h"
#include "src/trace_processor/importers/common/chunked_trace_reader.h"
#include "src/trace_processor/plugins/trace_export/perfetto_export_manifest.h"
#include "src/trace_processor/util/trace_blob_view_reader.h"

namespace perfetto::trace_processor {
class TraceProcessorContext;
class TraceImporterBase;
}  // namespace perfetto::trace_processor

namespace perfetto::trace_processor::trace_export {

struct PerfettoExportPluginState {
  const std::vector<PluginDataframe>* dataframes = nullptr;
  bool validated = false;
  std::vector<ResolvedPerfettoExportTable> tables;
  std::vector<bool> seen;
  // Streaming Parse() owns the buffered readers and ParquetScannables here.
  // Declared in destruction order: opened_scannables destroyed before
  // opened_readers.
  std::vector<std::unique_ptr<io::RandomAccessReader>> opened_readers;
  std::vector<std::pair<std::string, std::unique_ptr<core::exec::Scannable>>>
      opened_scannables;
};

// Creates the importer for Parquet members declared by a kPerfetto archive's
// perfetto_manifest. Standalone Parquet files are rejected.
std::unique_ptr<TraceImporterBase> CreatePerfettoExportTableImporter(
    PerfettoExportPluginState* state);

struct RemotePerfettoArchiveResult {
  bool opened = false;
  std::optional<std::pair<int64_t, int64_t>> trace_bounds;
  std::vector<std::pair<std::string, std::unique_ptr<core::exec::Scannable>>>
      scannables;
};

// Probes |reader| for a kPerfetto tar archive footer (`.perfetto_footer.json`
// at `file_size - 2048`). If present, reads only `.perfetto_index.json`,
// `perfetto_manifest.json`, and each table's Parquet footer, opening lazy
// ParquetScannables backed by |reader| (which the caller must keep alive).
//
// Returns `opened = false` (with OkStatus) if |reader| is not a kPerfetto
// random-access archive so the caller can fall back to streaming Parse().
base::StatusOr<RemotePerfettoArchiveResult> TryOpenRemotePerfettoArchive(
    TraceProcessorContext* context,
    const std::vector<PluginDataframe>& dataframes,
    io::RandomAccessReader* reader,
    std::function<base::Status(TraceBlobView)> parse_manifest_fn);

class PerfettoExportTableReader : public ChunkedTraceReader {
 public:
  PerfettoExportTableReader(TraceProcessorContext* context,
                            PerfettoExportPluginState* state,
                            uint32_t file_id);
  ~PerfettoExportTableReader() override;

  base::Status Parse(TraceBlobView) override;
  base::Status OnPushDataToSorter() override;
  void OnEventsFullyExtracted() override {}

 private:
  TraceProcessorContext* const context_;
  PerfettoExportPluginState* const state_;
  const uint32_t file_id_;
  util::TraceBlobViewReader buffer_;
};

}  // namespace perfetto::trace_processor::trace_export

#endif  // SRC_TRACE_PROCESSOR_PLUGINS_TRACE_EXPORT_PERFETTO_EXPORT_READER_H_
