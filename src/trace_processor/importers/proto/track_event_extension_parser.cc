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

#include "src/trace_processor/importers/proto/track_event_extension_parser.h"

#include "perfetto/base/logging.h"

namespace perfetto::trace_processor {

TrackEventExtensionParser::TrackEventExtensionParser(
    TrackEventExtensionParserContext* context)
    : context_(context) {}

TrackEventExtensionParser::~TrackEventExtensionParser() = default;

TrackEventExtensionParser::Result TrackEventExtensionParser::OnTrackEventField(
    const TrackEventExtensionField&,
    const TrackEventFieldContext&) {
  return Result::kIgnored;
}

void TrackEventExtensionParser::OnTrackDescriptorField(
    const TypedProtoField&,
    TrackDescriptorFieldContext*) {}

bool TrackEventExtensionParser::ShouldMaterializeDescriptor(
    const TrackDescriptorMaterializationContext&) {
  return false;
}

void TrackEventExtensionParser::RegisterTrackEventExtension(uint32_t field_id) {
  PERFETTO_CHECK(!context_->parsers_by_field.Find(field_id));
  context_->parsers_by_field.Insert(field_id, this);
}

void TrackEventExtensionParser::RegisterTrackDescriptorExtension(
    uint32_t field_id) {
  PERFETTO_CHECK(!context_->descriptor_parsers_by_field.Find(field_id));
  context_->descriptor_parsers_by_field.Insert(field_id, this);
}

WellKnownDimensionId TrackEventExtensionParser::RegisterWellKnownDimension(
    TraceStorage* storage,
    base::StringView name) {
  PERFETTO_CHECK(!name.empty());
  PERFETTO_CHECK(!TrackEventExtensionParserContext::IsCoreDimensionName(name));
  StringId id = storage->InternString(name);
  PERFETTO_CHECK(!context_->parsers_by_dimension.Find(id));
  context_->parsers_by_dimension.Insert(id, this);
  return WellKnownDimensionId(id);
}

bool TrackEventExtensionParserContext::IsCoreDimensionName(
    base::StringView name) {
  return name == "machine" || name == "cpu" || name == "process" ||
         name == "thread";
}

bool TrackEventExtensionParserContext::IsReservedDimensionName(
    const TraceStorage* storage,
    base::StringView name,
    std::optional<StringId>* resolved_id) const {
  if (IsCoreDimensionName(name)) {
    return true;
  }
  std::optional<StringId> id = (resolved_id && *resolved_id)
                                   ? *resolved_id
                                   : storage->string_pool().GetId(name);
  if (resolved_id) {
    *resolved_id = id;
  }
  return id && parsers_by_dimension.Find(*id) != nullptr;
}

}  // namespace perfetto::trace_processor
