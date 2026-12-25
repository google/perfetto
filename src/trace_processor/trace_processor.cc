/*
 * Copyright (C) 2018 The Android Open Source Project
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

#include "perfetto/trace_processor/trace_processor.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

#include "perfetto/base/status.h"
#include "perfetto/ext/trace_processor/export_json.h"
#include "perfetto/trace_processor/basic_types.h"
#include "perfetto/trace_processor/trace_processor_storage.h"
#include "src/trace_processor/export_json.h"
#include "src/trace_processor/trace_processor_impl.h"

namespace perfetto::trace_processor {

TraceProcessor::MetatraceConfig::MetatraceConfig() = default;

// static
std::unique_ptr<TraceProcessor> TraceProcessor::CreateInstance(
    const Config& config) {
  return CreateInstance(config, nullptr);
}

// static
std::unique_ptr<TraceProcessor> TraceProcessor::CreateInstance(
    const Config& config,
    PlatformInterface* platform) {
  return std::unique_ptr<TraceProcessor>(
      new TraceProcessorImpl(config, platform));
}

// static
base::Status TraceProcessor::OpenFile(
    const Config& config,
    std::unique_ptr<io::RandomAccessReader> reader,
    std::unique_ptr<TraceProcessor>* out,
    const OpenFileOptions& options) {
  return OpenFile(config, nullptr, std::move(reader), out, options);
}

// static
base::Status TraceProcessor::OpenFile(
    const Config& config,
    PlatformInterface* platform,
    std::unique_ptr<io::RandomAccessReader> reader,
    std::unique_ptr<TraceProcessor>* out,
    const OpenFileOptions& options) {
  return TraceProcessorImpl::CreateFromFile(config, platform, std::move(reader),
                                            out, options);
}

TraceProcessor::~TraceProcessor() = default;

TraceProcessor::ExportOutput::ExportOutput() = default;
TraceProcessor::ExportOutput::~ExportOutput() = default;

std::optional<std::string> TraceProcessor::ExportOutput::GetFilePath() const {
  return std::nullopt;
}

base::Status TraceProcessor::Parse(std::unique_ptr<uint8_t[]> buf,
                                   size_t size) {
  return TraceProcessorStorage::Parse(std::move(buf), size);
}

namespace json {

base::Status ExportJson(TraceProcessor* tp,
                        OutputWriter* output,
                        ArgumentFilterPredicate argument_filter,
                        MetadataFilterPredicate metadata_filter,
                        LabelFilterPredicate label_filter) {
  const TraceStorage* storage =
      static_cast<TraceProcessorImpl*>(tp)->context()->storage.get();
  return ExportJson(storage, output, std::move(argument_filter),
                    std::move(metadata_filter), std::move(label_filter));
}

}  // namespace json

}  // namespace perfetto::trace_processor
