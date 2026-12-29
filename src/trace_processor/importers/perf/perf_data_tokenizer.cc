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

#include "src/trace_processor/importers/perf/perf_data_tokenizer.h"

#include <algorithm>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/flat_set.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/trace_processor/ref_counted.h"
#include "perfetto/trace_processor/trace_blob_view.h"
#include "protos/perfetto/common/builtin_clock.pbzero.h"
#include "protos/third_party/simpleperf/record_file.pbzero.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/builtin_trace_importers.h"
#include "src/trace_processor/importers/common/clock_tracker.h"
#include "src/trace_processor/importers/common/import_logs_tracker.h"
#include "src/trace_processor/importers/common/metadata_tracker.h"
#include "src/trace_processor/importers/common/process_tracker.h"
#include "src/trace_processor/importers/common/slice_tracker.h"
#include "src/trace_processor/importers/common/stats_tracker.h"
#include "src/trace_processor/importers/perf/attrs_section_reader.h"
#include "src/trace_processor/importers/perf/aux_data_tokenizer.h"
#include "src/trace_processor/importers/perf/aux_record.h"
#include "src/trace_processor/importers/perf/aux_stream_manager.h"
#include "src/trace_processor/importers/perf/auxtrace_info_record.h"
#include "src/trace_processor/importers/perf/auxtrace_record.h"
#include "src/trace_processor/importers/perf/features.h"
#include "src/trace_processor/importers/perf/itrace_start_record.h"
#include "src/trace_processor/importers/perf/perf_event.h"
#include "src/trace_processor/importers/perf/perf_event_attr.h"
#include "src/trace_processor/importers/perf/perf_file.h"
#include "src/trace_processor/importers/perf/perf_invocation.h"
#include "src/trace_processor/importers/perf/perf_tracker.h"
#include "src/trace_processor/importers/perf/reader.h"
#include "src/trace_processor/importers/perf/record.h"
#include "src/trace_processor/importers/perf/record_parser.h"
#include "src/trace_processor/importers/perf/sample_id.h"
#include "src/trace_processor/importers/perf/time_conv_record.h"
#include "src/trace_processor/sorter/trace_sorter.h"
#include "src/trace_processor/storage/metadata.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/types/variadic.h"
#include "src/trace_processor/util/build_id.h"
#include "src/trace_processor/util/clock_synchronizer.h"
#include "src/trace_processor/util/sort.h"
#include "src/trace_processor/util/trace_blob_view_reader.h"
#include "src/trace_processor/util/trace_type.h"

namespace perfetto::trace_processor::perf_importer {
namespace {

void AddIds(uint8_t id_offset,
            uint64_t flags,
            base::FlatSet<uint8_t>& feature_ids) {
  for (size_t i = 0; i < sizeof(flags) * 8; ++i) {
    if (flags & 1) {
      feature_ids.insert(id_offset);
    }
    flags >>= 1;
    ++id_offset;
  }
}

base::FlatSet<uint8_t> ExtractFeatureIds(const uint64_t& flags,
                                         const uint64_t (&flags1)[3]) {
  base::FlatSet<uint8_t> feature_ids;
  AddIds(0, flags, feature_ids);
  AddIds(64, flags1[0], feature_ids);
  AddIds(128, flags1[1], feature_ids);
  AddIds(192, flags1[2], feature_ids);
  return feature_ids;
}

bool ReadTime(const Record& record, std::optional<uint64_t>& time) {
  if (!record.attr) {
    time = std::nullopt;
    return true;
  }
  Reader reader(record.payload.copy(), record.session->byte_order());
  if (record.header.type != PERF_RECORD_SAMPLE) {
    std::optional<size_t> offset = record.attr->time_offset_from_end();
    if (!offset.has_value()) {
      if (record.header.type == PERF_RECORD_FORK ||
          record.header.type == PERF_RECORD_EXIT) {
        return reader.Skip(4 * sizeof(uint32_t)) && reader.ReadOptional(time);
      }
      time = std::nullopt;
      return true;
    }
    if (*offset > reader.size_left()) {
      return false;
    }
    return reader.Skip(reader.size_left() - *offset) &&
           reader.ReadOptional(time);
  }
  std::optional<size_t> offset = record.attr->time_offset_from_start();
  if (!offset.has_value()) {
    time = std::nullopt;
    return true;
  }
  return reader.Skip(*offset) && reader.ReadOptional(time);
}

struct IdIndexEntry {
  uint64_t id;
  uint64_t idx;
  int64_t cpu;
  int64_t tid;
};

IdIndexEntry ByteSwap(IdIndexEntry v) {
  return {base::ByteSwap(v.id), base::ByteSwap(v.idx), base::ByteSwap(v.cpu),
          base::ByteSwap(v.tid)};
}

}  // namespace

PerfDataTokenizer::PerfDataTokenizer(TraceProcessorContext* ctx)
    : context_(ctx),
      perf_tracker_(ctx, ctx->perf_aux_tokenizer_registrations),
      stream_(ctx->sorter->CreateStream(
          std::make_unique<RecordParser>(context_, &perf_tracker_))),
      aux_manager_(ctx, &perf_tracker_) {}

PerfDataTokenizer::~PerfDataTokenizer() = default;

// A normal perf.data consts of:
// [ header ]
// [ attr section ]
// [ data section ]
// [ optional feature sections ]
//
// Where each "attr" describes one event type recorded in the file.
//
// Most file format documentation is outdated or misleading, instead see
// perf_session__do_write_header() in linux/tools/perf/util/header.c.
base::Status PerfDataTokenizer::Parse(TraceBlobView blob) {
  buffer_.PushBack(std::move(blob));

  base::StatusOr<ParsingResult> result = ParsingResult::kSuccess;
  while (result.ok() && result.value() != ParsingResult::kMoreDataNeeded) {
    switch (parsing_state_) {
      case ParsingState::kParseHeader:
        result = ParseHeader();
        break;

      case ParsingState::kParseAttrs:
        result = ParseAttrs();
        break;

      case ParsingState::kSeekRecords:
        result = SeekRecords();
        break;

      case ParsingState::kParseRecords:
        result = ParseRecords();
        break;

      case ParsingState::kParseAuxtraceData:
        result = ParseAuxtraceData();
        break;

      case ParsingState::kParseFeatures:
        result = ParseFeatures();
        break;

      case ParsingState::kParseFeatureSections:
        result = ParseFeatureSections();
        break;

      case ParsingState::kDone:
        if (!buffer_.empty()) {
          // Bytes after the last section aren't referenced by the header,
          // and `simpleperf report` ignores them too.
          StringId bytes_key = context_->storage->InternString("bytes");
          uint64_t bytes = buffer_.avail();
          context_->import_logs_tracker->RecordTokenizationLog(
              stats::perf_trailing_bytes_ignored, buffer_.start_offset(),
              [bytes_key, bytes](ArgsInserter& inserter) {
                inserter.AddArg(bytes_key, Variadic::UnsignedInteger(bytes));
              });
          buffer_.PopFrontUntil(buffer_.end_offset());
        }
        return base::OkStatus();
    }
  }
  return result.status();
}

base::StatusOr<PerfDataTokenizer::ParsingResult>
PerfDataTokenizer::ParseHeader() {
  auto tbv = buffer_.SliceOff(0, sizeof(header_));
  if (!tbv) {
    return ParsingResult::kMoreDataNeeded;
  }
  std::optional<ByteOrder> order =
      PerfFile::ByteOrderFromMagic(tbv->data(), tbv->size());
  if (!order) {
    return base::ErrStatus("Invalid magic string");
  }
  byte_order_ = *order;
  PERFETTO_CHECK(Reader(std::move(*tbv), byte_order_).Read(header_));

  if (header_.size != sizeof(PerfFile::Header)) {
    return base::ErrStatus(
        "Failed to perf file header size. Expected %zu"
        ", found %" PRIu64,
        sizeof(PerfFile::Header), header_.size);
  }

  feature_ids_ = ExtractFeatureIds(header_.flags, header_.flags1);
  feature_headers_section_ = {header_.data.end(),
                              feature_ids_.size() * sizeof(PerfFile::Section)};
  PERFETTO_CHECK(buffer_.PopFrontUntil(sizeof(PerfFile::Header)));
  parsing_state_ = ParsingState::kParseAttrs;
  return ParsingResult::kSuccess;
}

// Rejects a section whose attacker-controlled `offset + size` overflows or
// whose `offset` is in data which was already dropped from `buffer`. Such a
// range can never be satisfied by more data, so it must reject the trace rather
// than be treated as "more data needed" (an empty/absent slice).
static base::Status CheckSectionInBounds(
    const PerfFile::Section& section,
    const util::TraceBlobViewReader& buffer,
    const char* name) {
  if (section.size > std::numeric_limits<uint64_t>::max() - section.offset) {
    return base::ErrStatus("Invalid %s section: offset (%" PRIu64
                           ") + size (%" PRIu64 ") exceeds uint64 max",
                           name, section.offset, section.size);
  }
  if (section.offset < buffer.start_offset()) {
    return base::ErrStatus("Invalid %s section: offset (%" PRIu64
                           ") is before the end of already parsed data (%zu)",
                           name, section.offset, buffer.start_offset());
  }
  return base::OkStatus();
}

base::StatusOr<PerfDataTokenizer::ParsingResult>
PerfDataTokenizer::ParseAttrs() {
  RETURN_IF_ERROR(CheckSectionInBounds(header_.attrs, buffer_, "attrs"));
  std::optional<TraceBlobView> tbv =
      buffer_.SliceOff(header_.attrs.offset, header_.attrs.size);
  if (!tbv) {
    return ParsingResult::kMoreDataNeeded;
  }

  ASSIGN_OR_RETURN(
      AttrsSectionReader attr_reader,
      AttrsSectionReader::Create(header_, std::move(*tbv), byte_order_));

  PerfInvocation::Builder builder(context_);
  while (attr_reader.CanReadNext()) {
    PerfFile::AttrsEntry entry;
    RETURN_IF_ERROR(attr_reader.ReadNext(entry));

    if (entry.ids.size % sizeof(uint64_t) != 0) {
      return base::ErrStatus("Invalid id section size: %" PRIu64,
                             entry.ids.size);
    }
    // An event without ids can leave the offset unset.
    if (entry.ids.size != 0) {
      RETURN_IF_ERROR(CheckSectionInBounds(entry.ids, buffer_, "id"));
    }

    tbv = buffer_.SliceOff(entry.ids.offset, entry.ids.size);
    if (!tbv) {
      return ParsingResult::kMoreDataNeeded;
    }

    std::vector<uint64_t> ids(entry.ids.size / sizeof(uint64_t));
    PERFETTO_CHECK(Reader(std::move(*tbv), byte_order_).ReadVector(ids));
    builder.AddAttrAndIds(entry.attr, std::move(ids));
  }

  ASSIGN_OR_RETURN(perf_invocation_, builder.Build());
  perf_invocation_->SetByteOrder(byte_order_);
  // When the events use the perf clock, it replaces MONOTONIC as this file's
  // default clock (the one bridged to trace time on the first conversion) and
  // is claimed as the trace time clock.
  if (perf_invocation_->HasPerfClock()) {
    ClockId perf_clock = ClockId::Machine(protos::pbzero::BUILTIN_CLOCK_PERF);
    context_->clock_tracker->SetTraceDefaultClock(perf_clock);
    context_->clock_tracker->SetGlobalClock(perf_clock);
  }
  parsing_state_ = ParsingState::kSeekRecords;
  return ParsingResult::kSuccess;
}

base::StatusOr<PerfDataTokenizer::ParsingResult>
PerfDataTokenizer::SeekRecords() {
  if (!buffer_.PopFrontUntil(header_.data.offset)) {
    return ParsingResult::kMoreDataNeeded;
  }
  parsing_state_ = ParsingState::kParseRecords;
  return ParsingResult::kSuccess;
}

base::StatusOr<PerfDataTokenizer::ParsingResult>
PerfDataTokenizer::ParseRecords() {
  while (buffer_.start_offset() < header_.data.end()) {
    size_t record_offset = buffer_.start_offset();
    Record record;

    if (auto res = ParseRecord(record);
        !res.ok() || *res != ParsingResult::kSuccess) {
      return res;
    }

    if (record.header.type == PERF_RECORD_AUXTRACE) {
      PERFETTO_CHECK(!current_auxtrace_.has_value());
      current_auxtrace_.emplace();
      RETURN_IF_ERROR(current_auxtrace_->Parse(record));
      parsing_state_ = ParsingState::kParseAuxtraceData;
      return ParsingResult::kSuccess;
    }

    RETURN_IF_ERROR(ProcessRecord(std::move(record), record_offset));
  }

  RETURN_IF_ERROR(aux_manager_.FinalizeStreams());

  parsing_state_ = ParsingState::kParseFeatureSections;
  return ParsingResult::kSuccess;
}

base::Status PerfDataTokenizer::ProcessRecord(Record record,
                                              size_t byte_offset) {
  const uint32_t type = record.header.type;
  switch (type) {
    case PERF_RECORD_AUXTRACE:
      PERFETTO_FATAL("Unreachable");

    case PERF_RECORD_AUXTRACE_INFO:
      return ProcessAuxtraceInfoRecord(std::move(record));

    case PERF_RECORD_ID_INDEX:
      return ProcessIdIndexRecord(std::move(record));

    case PERF_RECORD_AUX:
      return ProcessAuxRecord(std::move(record));

    case PERF_RECORD_TIME_CONV:
      return ProcessTimeConvRecord(std::move(record));

    case PERF_RECORD_ITRACE_START:
      return ProcessItraceStartRecord(std::move(record), byte_offset);

    case PERF_RECORD_MMAP:
    case PERF_RECORD_MMAP2:
    case PERF_RECORD_COMM:
    case PERF_RECORD_FORK:
    case PERF_RECORD_EXIT:
    case PERF_RECORD_SAMPLE:
    case PERF_RECORD_SWITCH:
    case PERF_RECORD_SWITCH_CPU_WIDE:
    case PERF_RECORD_LOST:
    case PERF_RECORD_LOST_SAMPLES:
      MaybePushRecord(std::move(record), byte_offset);
      return base::OkStatus();

    default:
      // Records which carry nothing trace processor imports (e.g. the
      // FINISHED_ROUND and CPU_MAP bookkeeping records perf writes). This is
      // not an import error: no data in them is shown anywhere.
      context_->import_logs_tracker->RecordTokenizationLog(
          stats::perf_unknown_record_type, byte_offset,
          [this, type](ArgsInserter& inserter) {
            inserter.AddArg(context_->storage->InternString("record_type"),
                            Variadic::UnsignedInteger(type));
          });
      return base::OkStatus();
  }
}

base::StatusOr<PerfDataTokenizer::ParsingResult> PerfDataTokenizer::ParseRecord(
    Record& record) {
  record.session = perf_invocation_;
  std::optional<TraceBlobView> tbv =
      buffer_.SliceOff(buffer_.start_offset(), sizeof(record.header));
  if (!tbv) {
    return ParsingResult::kMoreDataNeeded;
  }
  PERFETTO_CHECK(Reader(std::move(*tbv), byte_order_).Read(record.header));

  if (record.header.size < sizeof(record.header)) {
    return base::ErrStatus("Invalid record size: %" PRIu16, record.header.size);
  }

  tbv = buffer_.SliceOff(buffer_.start_offset() + sizeof(record.header),
                         record.header.size - sizeof(record.header));
  if (!tbv) {
    return ParsingResult::kMoreDataNeeded;
  }

  record.payload = std::move(*tbv);

  base::StatusOr<RefPtr<PerfEventAttr>> attr =
      perf_invocation_->FindAttrForRecord(record.header, record.payload);
  if (!attr.ok()) {
    return base::ErrStatus("Unable to determine perf_event_attr for record. %s",
                           attr.status().c_message());
  }
  record.attr = *attr;

  buffer_.PopFrontBytes(record.header.size);
  return ParsingResult::kSuccess;
}

std::optional<int64_t> PerfDataTokenizer::ExtractTraceTimestamp(
    const Record& record) {
  std::optional<uint64_t> time;
  if (!ReadTime(record, time)) {
    return std::nullopt;
  }
  if (!time || *time == 0) {
    // Record has no timestamp - return nullopt to signal it should be buffered
    return std::nullopt;
  }
  return context_->clock_tracker->ToTraceTime(record.attr->clock_id(),
                                              static_cast<int64_t>(*time));
}

void PerfDataTokenizer::MaybePushRecord(Record record, size_t byte_offset) {
  std::optional<int64_t> trace_ts = ExtractTraceTimestamp(record);
  if (trace_ts) {
    stream_->Push(*trace_ts, std::move(record));
    return;
  }
  ProcessUntimestampedRecord(std::move(record), byte_offset);
}

void PerfDataTokenizer::ProcessUntimestampedRecord(Record record,
                                                   size_t byte_offset) {
  const uint32_t type = record.header.type;
  base::Status status;
  switch (type) {
    case PERF_RECORD_MMAP: {
      MmapRecord mmap;
      status = mmap.Parse(record);
      if (status.ok()) {
        untimestamped_records_.emplace_back(std::move(mmap));
      }
      break;
    }
    case PERF_RECORD_MMAP2: {
      Mmap2Record mmap2;
      status = mmap2.Parse(record);
      if (status.ok()) {
        untimestamped_records_.emplace_back(std::move(mmap2));
      }
      break;
    }
    case PERF_RECORD_COMM: {
      CommRecord comm;
      status = comm.Parse(record);
      if (status.ok()) {
        untimestamped_records_.emplace_back(std::move(comm));
      }
      break;
    }
    case PERF_RECORD_FORK: {
      ForkRecord fork;
      status = fork.Parse(record);
      if (status.ok()) {
        untimestamped_records_.emplace_back(std::move(fork));
      }
      break;
    }
    case PERF_RECORD_ITRACE_START:
      // Already handled in ProcessItraceStartRecord.
      return;

    case PERF_RECORD_LOST: {
      Reader reader(record.payload.copy(), record.session->byte_order());
      uint64_t id;
      uint64_t lost;
      if (!reader.Read(id) || !reader.Read(lost)) {
        status = base::ErrStatus("Failed to parse PERF_RECORD_LOST");
      } else {
        context_->stats_tracker->IncrementStats(stats::perf_records_lost,
                                                static_cast<int64_t>(lost));
        return;
      }
      break;
    }
    case PERF_RECORD_LOST_SAMPLES: {
      Reader reader(record.payload.copy(), record.session->byte_order());
      uint64_t lost;
      if (!reader.Read(lost)) {
        status = base::ErrStatus("Failed to parse PERF_RECORD_LOST_SAMPLES");
      } else {
        context_->stats_tracker->IncrementStats(stats::perf_records_lost,
                                                static_cast<int64_t>(lost));
        return;
      }
      break;
    }
    case PERF_RECORD_SAMPLE:
    case PERF_RECORD_EXIT:
    case PERF_RECORD_SWITCH:
    case PERF_RECORD_SWITCH_CPU_WIDE:
      status =
          base::ErrStatus("Untimestamped PERF_RECORD with type %" PRIu32, type);
      break;

    default:
      PERFETTO_FATAL("Unexpected untimestamped record type: %" PRIu32, type);
  }
  if (!status.ok()) {
    context_->import_logs_tracker->RecordTokenizationLog(
        stats::perf_record_skipped, byte_offset,
        [this, type, &status](ArgsInserter& inserter) {
          inserter.AddArg(context_->storage->InternString("record_type"),
                          Variadic::UnsignedInteger(type));
          inserter.AddArg(context_->storage->InternString("error"),
                          Variadic::String(context_->storage->InternString(
                              status.c_message())));
        });
  }
}

base::StatusOr<PerfDataTokenizer::ParsingResult>
PerfDataTokenizer::ParseFeatureSections() {
  PERFETTO_CHECK(buffer_.start_offset() == header_.data.end());
  RETURN_IF_ERROR(CheckSectionInBounds(feature_headers_section_, buffer_,
                                       "feature headers"));
  auto tbv = buffer_.SliceOff(feature_headers_section_.offset,
                              feature_headers_section_.size);
  if (!tbv) {
    return ParsingResult::kMoreDataNeeded;
  }

  Reader reader(std::move(*tbv), byte_order_);
  for (auto feature_id : feature_ids_) {
    feature_sections_.emplace_back(std::piecewise_construct,
                                   std::forward_as_tuple(feature_id),
                                   std::forward_as_tuple());
    PERFETTO_CHECK(reader.Read(feature_sections_.back().second));
  }

  // Sorts by offset, then size, both descending: a stable sort by size, then
  // by offset. Some sections have 0 length and thus there can be offset
  // collisions. To make sure we parse sections by increasing offset parse
  // empty sections first.
  SortByKeyDescending(feature_sections_.begin(), feature_sections_.end(),
                      [](const std::pair<uint8_t, PerfFile::Section>& s) {
                        return s.second.size;
                      });
  StableSortByKeyDescending(feature_sections_.begin(), feature_sections_.end(),
                            [](const std::pair<uint8_t, PerfFile::Section>& s) {
                              return s.second.offset;
                            });

  buffer_.PopFrontUntil(feature_headers_section_.end());
  parsing_state_ = feature_sections_.empty() ? ParsingState::kDone
                                             : ParsingState::kParseFeatures;
  return ParsingResult::kSuccess;
}

base::StatusOr<PerfDataTokenizer::ParsingResult>
PerfDataTokenizer::ParseFeatures() {
  while (!feature_sections_.empty()) {
    const auto feature_id = feature_sections_.back().first;
    const auto& section = feature_sections_.back().second;
    RETURN_IF_ERROR(CheckSectionInBounds(section, buffer_, "feature"));
    auto tbv = buffer_.SliceOff(section.offset, section.size);
    if (!tbv) {
      return ParsingResult::kMoreDataNeeded;
    }

    RETURN_IF_ERROR(ParseFeature(feature_id, std::move(*tbv)));
    buffer_.PopFrontUntil(section.end());
    feature_sections_.pop_back();
  }

  parsing_state_ = ParsingState::kDone;
  return ParsingResult::kSuccess;
}

base::Status PerfDataTokenizer::ParseFeature(uint8_t feature_id,
                                             TraceBlobView data) {
  switch (feature_id) {
    case feature::ID_OS_RELEASE: {
      ASSIGN_OR_RETURN(std::string os_release,
                       feature::ParseOsRelease(std::move(data), byte_order_));
      context_->metadata_tracker->SetMetadata(
          metadata::system_release,
          Variadic::String(context_->storage->InternString(os_release)));
      return base::OkStatus();
    }

    case feature::ID_CMD_LINE: {
      ASSIGN_OR_RETURN(std::vector<std::string> args,
                       feature::ParseCmdline(std::move(data), byte_order_));
      perf_invocation_->SetCmdline(args);
      return base::OkStatus();
    }

    case feature::ID_EVENT_DESC:
      return feature::EventDescription::Parse(
          std::move(data), byte_order_, [&](feature::EventDescription desc) {
            for (auto id : desc.ids) {
              perf_invocation_->SetEventName(id, desc.event_string);
            }
            return base::OkStatus();
          });

    case feature::ID_BUILD_ID:
      return feature::BuildId::Parse(
          std::move(data), byte_order_, [&](feature::BuildId build_id) {
            perf_invocation_->AddBuildId(
                build_id.pid, std::move(build_id.filename),
                BuildId::FromRaw(std::move(build_id.build_id)));
            return base::OkStatus();
          });

    case feature::ID_GROUP_DESC: {
      feature::HeaderGroupDesc group_desc;
      RETURN_IF_ERROR(feature::HeaderGroupDesc::Parse(std::move(data),
                                                      byte_order_, group_desc));
      // TODO(carlscab): Do someting
      break;
    }

    case feature::ID_SIMPLEPERF_META_INFO: {
      perf_invocation_->SetIsSimpleperf();
      feature::SimpleperfMetaInfo meta_info;
      RETURN_IF_ERROR(feature::SimpleperfMetaInfo::Parse(data, meta_info));
      perf_invocation_->SetSimpleperfCounterScope(meta_info.entries);
      for (auto it = meta_info.event_type_info.GetIterator(); it; ++it) {
        perf_invocation_->SetEventName(it.key().type, it.key().config,
                                       it.value());
      }
      break;
    }
    case feature::ID_SIMPLEPERF_FILE2: {
      perf_invocation_->SetIsSimpleperf();
      RETURN_IF_ERROR(feature::ParseSimpleperfFile2(
          std::move(data), byte_order_, [&](TraceBlobView blob) {
            third_party::simpleperf::proto::pbzero::FileFeature::Decoder file(
                blob.data(), blob.length());
            perf_tracker_.AddSimpleperfFile2(file);
          }));

      break;
    }
    default:
      context_->stats_tracker->IncrementIndexedStats(
          stats::perf_features_skipped, feature_id);
  }

  return base::OkStatus();
}

base::Status PerfDataTokenizer::ProcessIdIndexRecord(Record record) {
  Reader reader(std::move(record.payload), record.session->byte_order());
  uint64_t nr = 0;
  if (!reader.Read(nr)) {
    return base::ErrStatus("Failed to parse PERF_RECORD_ID_INDEX");
  }
  for (uint64_t i = 0; i < nr; ++i) {
    IdIndexEntry entry;
    if (!reader.Read(entry)) {
      return base::ErrStatus("Failed to parse PERF_RECORD_ID_INDEX entry");
    }
    perf_invocation_->SetEventIdBinding(entry.id, entry.cpu, entry.tid);
  }
  return base::OkStatus();
}

base::Status PerfDataTokenizer::ProcessAuxtraceInfoRecord(Record record) {
  AuxtraceInfoRecord auxtrace_info;
  RETURN_IF_ERROR(auxtrace_info.Parse(record));
  return aux_manager_.OnAuxtraceInfoRecord(std::move(auxtrace_info));
}

base::Status PerfDataTokenizer::ProcessAuxRecord(Record record) {
  AuxRecord aux;
  RETURN_IF_ERROR(aux.Parse(record));
  return aux_manager_.OnAuxRecord(std::move(aux));
}

base::Status PerfDataTokenizer::ProcessTimeConvRecord(Record record) {
  Reader reader(std::move(record.payload), record.session->byte_order());
  TimeConvRecord time_conv;
  if (!reader.Read(time_conv)) {
    return base::ErrStatus("Failed to parse PERF_RECORD_TIME_CONV");
  }
  return aux_manager_.OnTimeConvRecord(time_conv);
}

base::StatusOr<PerfDataTokenizer::ParsingResult>
PerfDataTokenizer::ParseAuxtraceData() {
  PERFETTO_CHECK(current_auxtrace_.has_value());
  const uint64_t size = current_auxtrace_->size;
  if (buffer_.avail() < size) {
    return ParsingResult::kMoreDataNeeded;
  }

  // TODO(carlscab): We could make this more efficient and avoid the copies by
  // passing several chunks instead.
  std::optional<TraceBlobView> data =
      buffer_.SliceOff(buffer_.start_offset(), size);
  buffer_.PopFrontBytes(size);
  PERFETTO_CHECK(data.has_value());
  base::Status status =
      aux_manager_.OnAuxtraceRecord(*current_auxtrace_, std::move(*data));
  current_auxtrace_.reset();
  parsing_state_ = ParsingState::kParseRecords;
  RETURN_IF_ERROR(status);
  return ParseRecords();
}

base::Status PerfDataTokenizer::ProcessItraceStartRecord(Record record,
                                                         size_t byte_offset) {
  ItraceStartRecord start;
  RETURN_IF_ERROR(start.Parse(record));
  context_->process_tracker->UpdateThread(start.tid, start.pid);
  aux_manager_.OnItraceStartRecord(std::move(start));
  MaybePushRecord(std::move(record), byte_offset);
  return base::OkStatus();
}

base::Status PerfDataTokenizer::OnPushDataToSorter() {
  // Phase 1: Validate parsing is complete
  if (parsing_state_ != ParsingState::kDone) {
    return base::ErrStatus("Premature end of perf file. (ERR:tp-corrupt)");
  }

  // Apply non-timestamped records now that feature sections (including
  // ID_BUILD_ID) have been parsed, and before any timestamped records are
  // extracted from the sorter.
  for (const auto& rec : untimestamped_records_) {
    if (const auto* mmap = std::get_if<MmapRecord>(&rec)) {
      perf_tracker_.AddMmapRecord(0, *perf_invocation_, *mmap);
    } else if (const auto* mmap2 = std::get_if<Mmap2Record>(&rec)) {
      perf_tracker_.AddMmap2Record(0, *perf_invocation_, *mmap2);
    } else if (const auto* comm = std::get_if<CommRecord>(&rec)) {
      perf_tracker_.AddCommRecord(*comm);
    } else if (const auto* fork = std::get_if<ForkRecord>(&rec)) {
      perf_tracker_.AddForkRecord(*fork);
    }
  }
  untimestamped_records_.clear();

  return base::OkStatus();
}

void PerfDataTokenizer::OnEventsFullyExtracted() {
  aux_manager_.OnEventsFullyExtracted();
}

}  // namespace perfetto::trace_processor::perf_importer

namespace perfetto::trace_processor {
namespace {

// Linux perf.data format.
class PerfDataImporter : public TraceImporter<PerfDataImporter> {
 public:
  PerfDataImporter() : TraceImporter(MakeDescriptor()) {}
  ~PerfDataImporter() override;

  SniffResult Sniff(const uint8_t* data, size_t size) const override {
    using perf_importer::PerfFile;
    return {PerfFile::ByteOrderFromMagic(data, size).has_value()};
  }

  base::StatusOr<std::unique_ptr<ChunkedTraceReader>> CreateReader(
      TraceProcessorContext* context,
      uint32_t) const override {
    return std::unique_ptr<ChunkedTraceReader>(
        std::make_unique<perf_importer::PerfDataTokenizer>(context));
  }

 private:
  static TraceTypeDescriptor MakeDescriptor() {
    TraceTypeDescriptor d;
    d.name = "perf";
    d.clock_policy = TraceClockPolicy::kMonotonic;
    d.detection_priority = 30;
    return d;
  }
};

PerfDataImporter::~PerfDataImporter() = default;

}  // namespace

std::unique_ptr<TraceImporterBase> CreatePerfDataImporter() {
  return std::make_unique<PerfDataImporter>();
}

}  // namespace perfetto::trace_processor
