/*
 * Copyright (C) 2023 The Android Open Source Project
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

#ifndef SRC_TRACE_PROCESSOR_IMPORTERS_PERF_PERF_DATA_TOKENIZER_H_
#define SRC_TRACE_PROCESSOR_IMPORTERS_PERF_PERF_DATA_TOKENIZER_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/flat_set.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/trace_processor/ref_counted.h"
#include "perfetto/trace_processor/trace_blob_view.h"
#include "src/trace_processor/importers/common/chunked_trace_reader.h"
#include "src/trace_processor/importers/perf/aux_data_tokenizer.h"
#include "src/trace_processor/importers/perf/aux_stream_manager.h"
#include "src/trace_processor/importers/perf/auxtrace_info_record.h"
#include "src/trace_processor/importers/perf/auxtrace_record.h"
#include "src/trace_processor/importers/perf/perf_file.h"
#include "src/trace_processor/importers/perf/perf_invocation.h"
#include "src/trace_processor/importers/perf/perf_tracker.h"
#include "src/trace_processor/sorter/trace_sorter.h"
#include "src/trace_processor/util/trace_blob_view_reader.h"

namespace perfetto::trace_processor::perf_importer {

class AuxDataTokenizer;
class AuxDataTokenizerFactory;
struct Record;
class SampleId;
struct AuxRecord;

class PerfDataTokenizer : public ChunkedTraceReader {
 public:
  explicit PerfDataTokenizer(TraceProcessorContext*);
  ~PerfDataTokenizer() override;
  PerfDataTokenizer(const PerfDataTokenizer&) = delete;
  PerfDataTokenizer& operator=(const PerfDataTokenizer&) = delete;

  // ChunkedTraceReader implementation
  base::Status Parse(TraceBlobView) override;
  base::Status OnPushDataToSorter() override;
  void OnEventsFullyExtracted() override;

 private:
  enum class ParsingState : uint8_t {
    kParseHeader,
    kParseAttrs,
    kSeekRecords,
    kParseRecords,
    kParseAuxtraceData,
    kParseFeatureSections,
    kParseFeatures,
    kDone,
  };
  enum class ParsingResult : uint8_t { kMoreDataNeeded = 0, kSuccess = 1 };

  base::StatusOr<ParsingResult> ParseHeader();
  base::StatusOr<ParsingResult> ParseAttrs();
  base::StatusOr<ParsingResult> SeekRecords();
  base::StatusOr<ParsingResult> ParseRecords();
  base::StatusOr<ParsingResult> ParseAuxtraceData();
  base::StatusOr<ParsingResult> ParseFeatureSections();
  base::StatusOr<ParsingResult> ParseFeatures();

  base::StatusOr<PerfDataTokenizer::ParsingResult> ParseRecord(Record& record);
  void MaybePushRecord(Record record, size_t byte_offset);
  void ProcessUntimestampedRecord(Record record, size_t byte_offset);
  base::Status ParseFeature(uint8_t feature_id, TraceBlobView payload);

  base::Status ProcessRecord(Record record, size_t byte_offset);
  base::Status ProcessIdIndexRecord(Record record);
  base::Status ProcessAuxRecord(Record record);
  base::Status ProcessAuxtraceInfoRecord(Record record);
  base::Status ProcessTimeConvRecord(Record record);
  base::Status ProcessItraceStartRecord(Record record, size_t byte_offset);

  std::optional<int64_t> ExtractTraceTimestamp(const Record& record);

  TraceProcessorContext* context_;
  PerfTracker perf_tracker_;

  std::unique_ptr<TraceSorter::Stream<Record>> stream_;

  ParsingState parsing_state_ = ParsingState::kParseHeader;

  PerfFile::Header header_;
  ByteOrder byte_order_ = ByteOrder::kLittleEndian;
  base::FlatSet<uint8_t> feature_ids_;
  PerfFile::Section feature_headers_section_;
  // Sections for the features present in the perf file sorted by descending
  // section offset. This is done so that we can pop from the back as we process
  // the sections.
  std::vector<std::pair<uint8_t, PerfFile::Section>> feature_sections_;

  RefPtr<PerfInvocation> perf_invocation_;

  util::TraceBlobViewReader buffer_;

  // Non-timestamped records (e.g. synthesized MMAP, MMAP2, COMM, FORK) are
  // decoded at tokenization time and applied in file order at
  // OnPushDataToSorter(), after feature sections (including ID_BUILD_ID) have
  // been parsed and before any timestamped records are extracted by the sorter.
  using UntimestampedRecord =
      std::variant<MmapRecord, Mmap2Record, CommRecord, ForkRecord>;
  std::vector<UntimestampedRecord> untimestamped_records_;

  std::optional<AuxtraceRecord> current_auxtrace_;
  AuxStreamManager aux_manager_;
};

}  // namespace perfetto::trace_processor::perf_importer

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_PERF_PERF_DATA_TOKENIZER_H_
