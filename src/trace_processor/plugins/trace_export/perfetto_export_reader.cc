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

#include "src/trace_processor/plugins/trace_export/perfetto_export_reader.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/trace_processor/io.h"
#include "perfetto/trace_processor/trace_blob.h"
#include "perfetto/trace_processor/trace_blob_view.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/core/parquet/parquet_scannable.h"
#include "src/trace_processor/importers/common/trace_file_tracker.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/metadata_tables_py.h"
#include "src/trace_processor/types/trace_manifest_state.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/util/json_value.h"
#include "src/trace_processor/util/trace_type.h"

namespace perfetto::trace_processor::trace_export {
namespace {

class TraceBlobViewRandomAccessReader final : public io::RandomAccessReader {
 public:
  explicit TraceBlobViewRandomAccessReader(util::TraceBlobViewReader reader)
      : reader_(std::move(reader)),
        base_off_(reader_.start_offset()),
        size_(reader_.avail()) {}

  base::Status ReadAt(uint64_t offset,
                      void* dst,
                      size_t size,
                      size_t* bytes_read) override {
    if (offset >= size_) {
      *bytes_read = 0;
      return base::OkStatus();
    }
    size_t n = std::min(size, size_ - static_cast<size_t>(offset));
    auto slice = reader_.SliceOff(base_off_ + static_cast<size_t>(offset), n);
    if (!slice.has_value()) {
      return base::ErrStatus("perfetto_export: failed to slice buffered table");
    }
    memcpy(dst, slice->data(), n);
    *bytes_read = n;
    return base::OkStatus();
  }

  base::Status GetSize(uint64_t* size) override {
    *size = size_;
    return base::OkStatus();
  }

 private:
  util::TraceBlobViewReader reader_;
  size_t base_off_;
  size_t size_;
};

struct ArchiveMemberRange {
  uint64_t offset = 0;
  uint64_t size = 0;
};

bool ManifestHasExportedTables(const TraceManifestState* manifest) {
  return manifest &&
         std::any_of(manifest->files.begin(), manifest->files.end(),
                     [](const TraceManifestState::FileEntry& entry) {
                       return entry.exported_table_schema.has_value();
                     });
}

std::vector<core::parquet::ParquetColumnSpec> ToParquetColumnSpecs(
    const core::dataframe::DataframeSpec& spec,
    uint32_t row_count) {
  std::vector<core::parquet::ParquetColumnSpec> cols;
  cols.reserve(spec.column_names.size());
  for (size_t i = 0; i < spec.column_names.size(); ++i) {
    const auto& cs = spec.column_specs[i];
    core::exec::ScannableColumn sc;
    sc.type = cs.type;
    sc.nullability = cs.nullability;
    sc.sort_state = cs.sort_state;
    sc.duplicate_state = cs.duplicate_state;
    sc.estimated_distinct = row_count;
    cols.push_back({spec.column_names[i], sc});
  }
  return cols;
}

base::StatusOr<std::unique_ptr<core::exec::Scannable>> OpenValidatedExportTable(
    TraceProcessorContext* context,
    const ResolvedPerfettoExportTable& table,
    io::RandomAccessReader* reader,
    uint64_t base_offset,
    uint64_t size) {
  const TraceManifestState::PerfettoExportTable& schema =
      *table.entry->exported_table_schema;
  auto col_specs =
      ToParquetColumnSpecs(table.dataframe->CreateSpec(), schema.row_count);
  ASSIGN_OR_RETURN(
      auto scannable,
      core::parquet::ParquetScannable::Open(
          reader, base_offset, size, context->storage->mutable_string_pool(),
          base::Span<const core::parquet::ParquetColumnSpec>(
              col_specs.data(), col_specs.data() + col_specs.size())));
  if (scannable->row_count() != schema.row_count) {
    return base::ErrStatus(
        "perfetto_export: table '%s' has %u rows but the manifest declares %u",
        schema.name.c_str(), scannable->row_count(), schema.row_count);
  }
  return std::unique_ptr<core::exec::Scannable>(std::move(scannable));
}

// A Parquet file ("PAR1" magic). Only meaningful to Trace Processor when a
// kPerfetto manifest declares it; standalone Parquet files are rejected.
class PerfettoExportTableImporter
    : public TraceImporter<PerfettoExportTableImporter> {
 public:
  explicit PerfettoExportTableImporter(PerfettoExportPluginState* state)
      : TraceImporter(MakeDescriptor()), state_(state) {}
  ~PerfettoExportTableImporter() override;

  SniffResult Sniff(const uint8_t* data, size_t size) const override {
    static constexpr char kMagic[] = {'P', 'A', 'R', '1'};
    return {size >= sizeof(kMagic) &&
            memcmp(data, kMagic, sizeof(kMagic)) == 0};
  }

  base::StatusOr<std::unique_ptr<ChunkedTraceReader>> CreateReader(
      TraceProcessorContext* context,
      uint32_t file_id) const override {
    return std::unique_ptr<ChunkedTraceReader>(
        std::make_unique<PerfettoExportTableReader>(context, state_, file_id));
  }

 private:
  static TraceTypeDescriptor MakeDescriptor() {
    TraceTypeDescriptor d;
    d.name = "parquet";
    d.sort_policy = TraceSortPolicy::kNone;
    d.clock_policy = TraceClockPolicy::kNone;
    d.sets_default_clock = false;
    d.claims_global_clock = false;
    d.forks_context = false;
    d.detection_priority = 15;
    return d;
  }

  PerfettoExportPluginState* const state_;
};

PerfettoExportTableImporter::~PerfettoExportTableImporter() = default;

}  // namespace

PerfettoExportTableReader::PerfettoExportTableReader(
    TraceProcessorContext* context,
    PerfettoExportPluginState* state,
    uint32_t file_id)
    : context_(context), state_(state), file_id_(file_id) {}

PerfettoExportTableReader::~PerfettoExportTableReader() = default;

base::Status PerfettoExportTableReader::Parse(TraceBlobView blob) {
  buffer_.PushBack(std::move(blob));
  return base::OkStatus();
}

base::Status PerfettoExportTableReader::OnPushDataToSorter() {
  TraceManifestState* manifest = context_->trace_manifest_state.get();
  if (!ManifestHasExportedTables(manifest)) {
    return base::ErrStatus(
        "Parquet files can only be loaded from a Perfetto export whose "
        "perfetto_manifest declares each member's "
        "__exported_table_schema");
  }

  if (!state_->validated) {
    if (!state_->dataframes) {
      return base::ErrStatus(
          "perfetto_export: dataframe registry not initialized");
    }
    ASSIGN_OR_RETURN(state_->tables, ValidatePerfettoExportTables(
                                         manifest->files, *state_->dataframes));
    state_->seen.assign(state_->tables.size(), false);
    state_->validated = true;
  }

  auto row =
      (*context_->storage
            ->mutable_trace_file_table())[tables::TraceFileTable::Id(file_id_)];
  if (!row.name()) {
    return base::ErrStatus("perfetto_export: cannot resolve member file name");
  }
  std::string path =
      context_->storage->string_pool().Get(*row.name()).ToStdString();

  auto table = std::find_if(state_->tables.begin(), state_->tables.end(),
                            [&](const ResolvedPerfettoExportTable& candidate) {
                              return candidate.entry->path == path;
                            });
  if (table == state_->tables.end()) {
    return base::ErrStatus(
        "perfetto_export: archive member '%s' has no "
        "__exported_table_schema declaration in the perfetto_manifest",
        path.c_str());
  }
  size_t table_idx = static_cast<size_t>(table - state_->tables.begin());
  if (state_->seen[table_idx]) {
    return base::ErrStatus("perfetto_export: duplicate archive member '%s'",
                           path.c_str());
  }
  state_->seen[table_idx] = true;

  uint64_t size = buffer_.avail();
  auto reader =
      std::make_unique<TraceBlobViewRandomAccessReader>(std::move(buffer_));
  buffer_ = util::TraceBlobViewReader();
  ASSIGN_OR_RETURN(
      auto scannable,
      OpenValidatedExportTable(context_, *table, reader.get(), 0, size));
  state_->opened_readers.push_back(std::move(reader));
  state_->opened_scannables.emplace_back(
      table->entry->exported_table_schema->name, std::move(scannable));
  return base::OkStatus();
}

std::unique_ptr<TraceImporterBase> CreatePerfettoExportTableImporter(
    PerfettoExportPluginState* state) {
  return std::make_unique<PerfettoExportTableImporter>(state);
}

base::StatusOr<RemotePerfettoArchiveResult> TryOpenRemotePerfettoArchive(
    TraceProcessorContext* context,
    const std::vector<PluginDataframe>& dataframes,
    io::RandomAccessReader* reader,
    std::function<base::Status(TraceBlobView)> parse_manifest_fn) {
  RemotePerfettoArchiveResult res;
  if (!reader) {
    return res;
  }
  uint64_t file_size = 0;
  RETURN_IF_ERROR(reader->GetSize(&file_size));
  if (file_size < kPerfettoArchiveFooterTailSize) {
    return res;
  }

  uint8_t tail[kPerfettoArchiveFooterTailSize];
  RETURN_IF_ERROR(reader->ReadExact(file_size - kPerfettoArchiveFooterTailSize,
                                    tail, kPerfettoArchiveFooterTailSize));

  // Deterministic tar header for `.perfetto_footer.json` sits at
  // file_size - 2048.
  if (memcmp(tail, kPerfettoArchiveFooterFileName,
             sizeof(kPerfettoArchiveFooterFileName)) != 0) {
    return res;
  }
  const char* size_field = reinterpret_cast<const char*>(tail + 124);
  std::optional<uint64_t> footer_size = base::StringToUInt64(
      base::TrimWhitespace(std::string(size_field, strnlen(size_field, 12))),
      /*base=*/8);
  if (!footer_size || *footer_size == 0 || *footer_size > 512) {
    return res;
  }

  std::string_view footer_str(reinterpret_cast<const char*>(tail + 512),
                              static_cast<size_t>(*footer_size));
  ASSIGN_OR_RETURN(json::Dom footer_dom, json::Parse(footer_str));
  const json::Dom& idx_off = footer_dom["index_offset"];
  const json::Dom& idx_sz = footer_dom["index_size"];
  if (!idx_off.IsIntegral() || !idx_sz.IsIntegral()) {
    return base::ErrStatus(
        "perfetto_export: invalid .perfetto_footer.json index bounds");
  }
  uint64_t index_offset = idx_off.AsUint64();
  uint64_t index_size = idx_sz.AsUint64();
  if (index_size == 0 || index_offset > file_size ||
      index_size > file_size - index_offset) {
    return base::ErrStatus(
        "perfetto_export: invalid .perfetto_footer.json index bounds");
  }

  std::string index_buf(static_cast<size_t>(index_size), '\0');
  RETURN_IF_ERROR(
      reader->ReadExact(index_offset, index_buf.data(), index_buf.size()));

  ASSIGN_OR_RETURN(json::Dom index_dom, json::Parse(index_buf));
  std::optional<std::pair<int64_t, int64_t>> trace_bounds;
  if (const json::Dom& tb = index_dom["trace_bounds"];
      tb.IsArray() && tb.size() == 2 && tb[0].IsIntegral() &&
      tb[1].IsIntegral()) {
    trace_bounds = {tb[0].AsInt64(), tb[1].AsInt64()};
  }

  base::FlatHashMapV2<std::string, ArchiveMemberRange> members;
  if (const json::Dom& ms = index_dom["members"]; ms.IsArray()) {
    for (const json::Dom& m : ms) {
      if (m["path"].IsString() && m["offset"].IsIntegral() &&
          m["size"].IsIntegral()) {
        members[m["path"].AsString()] =
            ArchiveMemberRange{m["offset"].AsUint64(), m["size"].AsUint64()};
      }
    }
  }

  ArchiveMemberRange* manifest_range = members.Find(kPerfettoManifestFileName);
  if (!manifest_range || manifest_range->offset > file_size ||
      manifest_range->size > file_size - manifest_range->offset) {
    return base::ErrStatus("perfetto_export: archive index missing %s",
                           kPerfettoManifestFileName);
  }

  // Register every indexed member in trace_file_tracker before parsing the
  // manifest so PerfettoManifestReader's presence validation sees the archive
  // contents (matching TarTraceReader).
  for (auto it = members.GetIterator(); it; ++it) {
    if (it.key() == kPerfettoManifestFileName) {
      continue;
    }
    auto fid = context->trace_file_tracker->AddFile(it.key());
    context->trace_file_tracker->SetSize(fid, it.value().size);
  }

  TraceBlob manifest_blob =
      TraceBlob::Allocate(static_cast<size_t>(manifest_range->size));
  RETURN_IF_ERROR(reader->ReadExact(manifest_range->offset,
                                    manifest_blob.mutable_data(),
                                    manifest_blob.size()));
  RETURN_IF_ERROR(parse_manifest_fn(TraceBlobView(std::move(manifest_blob))));

  TraceManifestState* manifest = context->trace_manifest_state.get();
  if (!ManifestHasExportedTables(manifest)) {
    return base::ErrStatus(
        "perfetto_export: manifest does not declare any exported tables");
  }

  ASSIGN_OR_RETURN(std::vector<ResolvedPerfettoExportTable> tables,
                   ValidatePerfettoExportTables(manifest->files, dataframes));

  for (const ResolvedPerfettoExportTable& table : tables) {
    ArchiveMemberRange* member = members.Find(table.entry->path);
    if (!member || member->offset > file_size ||
        member->size > file_size - member->offset) {
      return base::ErrStatus(
          "perfetto_export: archive index missing member '%s'",
          table.entry->path.c_str());
    }
    ASSIGN_OR_RETURN(auto scannable,
                     OpenValidatedExportTable(context, table, reader,
                                              member->offset, member->size));
    res.scannables.emplace_back(table.entry->exported_table_schema->name,
                                std::move(scannable));
  }

  res.opened = true;
  res.trace_bounds = trace_bounds;
  return res;
}

}  // namespace perfetto::trace_processor::trace_export
