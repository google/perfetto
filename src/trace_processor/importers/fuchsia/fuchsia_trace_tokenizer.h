/*
 * Copyright (C) 2019 The Android Open Source Project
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

#ifndef SRC_TRACE_PROCESSOR_IMPORTERS_FUCHSIA_FUCHSIA_TRACE_TOKENIZER_H_
#define SRC_TRACE_PROCESSOR_IMPORTERS_FUCHSIA_FUCHSIA_TRACE_TOKENIZER_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "perfetto/base/status.h"
#include "src/trace_processor/importers/common/chunked_trace_reader.h"
#include "src/trace_processor/importers/common/clock_tracker.h"
#include "src/trace_processor/importers/fuchsia/fuchsia_record.h"
#include "src/trace_processor/importers/fuchsia/fuchsia_trace_parser.h"
#include "src/trace_processor/importers/fuchsia/fuchsia_trace_utils.h"
#include "src/trace_processor/importers/proto/proto_trace_reader.h"
#include "src/trace_processor/sorter/trace_sorter.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/util/trace_type.h"

namespace perfetto::trace_processor {

class TraceProcessorContext;

// The Fuchsia trace format is documented at
// https://fuchsia.googlesource.com/fuchsia/+/HEAD/docs/development/tracing/trace-format/README.md
class FuchsiaTraceTokenizer : public ChunkedTraceReader {
 public:
  explicit FuchsiaTraceTokenizer(TraceProcessorContext*);
  ~FuchsiaTraceTokenizer() override;

  // ChunkedTraceReader implementation
  base::Status Parse(TraceBlobView) override;
  base::Status OnPushDataToSorter() override;
  void OnEventsFullyExtracted() override;

 private:
  struct ProviderInfo {
    std::string name;

    std::unordered_map<uint64_t, StringId> string_table;
    std::unordered_map<uint64_t, FuchsiaThreadInfo> thread_table;

    // Returns a StringId for the given FXT string ref id.
    StringId GetString(uint64_t string_ref) {
      auto search = string_table.find(string_ref);
      if (search != string_table.end()) {
        return search->second;
      }
      return kNullStringId;
    }

    // Returns a FuchsiaThreadInfo for the given FXT thread ref id.
    FuchsiaThreadInfo GetThread(uint64_t thread_ref) {
      auto search = thread_table.find(thread_ref);
      if (search != thread_table.end()) {
        return search->second;
      }
      return {0, 0};
    }

    uint64_t ticks_per_second = 1000000000;
  };

  void ParseRecord(TraceBlobView);
  void RegisterProvider(uint32_t, std::string);

  // Handles a KernelObject record whose header word has been read from
  // |cursor|. Only process and thread objects are imported.
  void ParseKernelObject(uint64_t header,
                         fuchsia_trace_utils::RecordCursor& cursor,
                         TraceBlobView tbv);

  // Advances |cursor| past |n_args| arguments without parsing them. Returns
  // false, having recorded the error in stats, if an argument is malformed.
  bool SkipArgs(fuchsia_trace_utils::RecordCursor& cursor, uint32_t n_args);

  // Parses |n_args| arguments, leaving |cursor| just past them, and returns
  // the koid of the "process" argument (0 if there is none). Returns
  // nullopt, having recorded the error in stats, if the arguments are
  // malformed.
  std::optional<uint64_t> ParseProcessKoidArg(
      fuchsia_trace_utils::RecordCursor& cursor,
      uint32_t n_args);

  // Reads, validates, and converts the trailing timestamp of a KernelObject
  // record to trace time. Returns nullopt, having recorded any error in stats,
  // on read error, overflow, or clock conversion failure.
  std::optional<int64_t> ReadKernelObjectTimestamp(
      fuchsia_trace_utils::RecordCursor& cursor);

  TraceProcessorContext* const context_;
  std::unique_ptr<TraceSorter::Stream<FuchsiaRecord>> stream_;
  FuchsiaTraceParser* parser_;
  std::vector<uint8_t> leftover_bytes_;

  ProtoTraceReader proto_trace_reader_;
  std::vector<uint8_t> proto_trace_data_;

  std::unordered_map<uint32_t, std::unique_ptr<ProviderInfo>> providers_;
  ProviderInfo* current_provider_;

  // Interned string ids for record arguments.
  StringId process_id_;

  // Whether a process or thread KernelObject record with, and without, a
  // timestamp has been seen.
  bool seen_timestamped_kernel_object_ = false;
  bool seen_legacy_kernel_object_ = false;
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_FUCHSIA_FUCHSIA_TRACE_TOKENIZER_H_
