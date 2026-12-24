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

#ifndef SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_TRACK_EVENT_EXTENSION_PARSER_H_
#define SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_TRACK_EVENT_EXTENSION_PARSER_H_

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/string_view.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/proto/typed_proto_field.h"
#include "src/trace_processor/storage/trace_storage.h"

namespace perfetto::trace_processor {

struct TrackEventExtensionParserContext;
class PacketSequenceStateGeneration;

// A single field of a TrackEvent handed to a parser: an in-tree field that
// is imported as args rather than into the row, or an out-of-tree extension
// (`extensions 1000 to 9999`). Decode it with the generated field metadata,
// e.g. field.Cast<FrameworksBaseTrackEvent::kProcessStart>().
using TrackEventExtensionField = TypedProtoField;

// The event a field belongs to, as far as the importer has got with it.
// Built once per event by the importer and handed to every parser.
struct TrackEventFieldContext {
  enum class RowKind : uint8_t { kNone, kSlice, kCounter, kState };
  static constexpr uint32_t kNone = std::numeric_limits<uint32_t>::max();

  int64_t ts = 0;
  PacketSequenceStateGeneration* sequence_state = nullptr;
  // kNone when the event has no thread or process association.
  UniqueTid utid = kNone;
  UniquePid upid = kNone;

  // The row the event was imported as. kNone for a legacy event imported
  // into the raw table.
  RowKind row_kind = RowKind::kNone;
  uint32_t row_id = kNone;

  // Args of that row, or null when the row takes none.
  ArgsInserter* args = nullptr;

  bool has_utid() const { return utid != kNone; }
  bool has_upid() const { return upid != kNone; }
  SliceId slice_id() const {
    PERFETTO_DCHECK(row_kind == RowKind::kSlice);
    return SliceId(row_id);
  }
  CounterId counter_id() const {
    PERFETTO_DCHECK(row_kind == RowKind::kCounter);
    return CounterId(row_id);
  }
  StateId state_id() const {
    PERFETTO_DCHECK(row_kind == RowKind::kState);
    return StateId(row_id);
  }
};

// Token for a well-known TrackDescriptor dimension registered via
// TrackEventExtensionParser::RegisterWellKnownDimension. Only an extension
// parser can construct one, ensuring every dimension emitted in
// TrackDescriptorFieldContext::dimensions has been reserved against custom
// TrackDimensions.
class WellKnownDimensionId {
 public:
  StringId string_id() const { return id_; }

 private:
  friend class TrackEventExtensionParser;
  explicit WellKnownDimensionId(StringId id) : id_(id) {}
  StringId id_ = kNullStringId;
};

// A dimension contributed by the parser of an extension of a TrackDescriptor.
// The importer treats it like the dimensions the producer declares in
// `TrackDescriptor.dimensions`: it is part of the identity of the track, it is
// inherited by the parent_uuid descendants of the track, and it becomes an arg
// of the track's dimensions, keyed by |dimension|.
struct TrackDescriptorDimension {
  WellKnownDimensionId dimension;
  int64_t value = 0;
};

// The TrackDescriptor a field belongs to, and what the parser of the field
// contributes to it.
struct TrackDescriptorFieldContext {
  uint64_t uuid = 0;
  PacketSequenceStateGeneration* sequence_state = nullptr;

  // Dimensions of the track contributed by the field.
  std::vector<TrackDescriptorDimension> dimensions;
  // Errors in the field (stats keys), recorded with the uuid of the track. Like
  // the errors in `TrackDescriptor.dimensions`, they are recorded only for the
  // first descriptor of the track, not for its re-emissions.
  std::vector<size_t> errors;
};

// Effective scope and well-known dimensions of an uninterned TrackDescriptor
// evaluated at EOF to decide whether non-TrackEvent activity warrants
// materializing it (and its parent_uuid ancestors).
class TrackDescriptorMaterializationContext {
 public:
  struct WellKnownDimension {
    StringId id;
    int64_t value;
  };

  TrackDescriptorMaterializationContext(std::optional<UniquePid> upid,
                                        std::optional<UniqueTid> utid,
                                        const WellKnownDimension* dimensions,
                                        size_t dimension_count)
      : upid_(upid),
        utid_(utid),
        dimensions_(dimensions),
        dimension_count_(dimension_count) {}

  std::optional<UniquePid> upid() const { return upid_; }
  std::optional<UniqueTid> utid() const { return utid_; }

  std::optional<int64_t> GetDimension(WellKnownDimensionId dim) const {
    for (size_t i = 0; i < dimension_count_; ++i) {
      if (dimensions_[i].id == dim.string_id()) {
        return dimensions_[i].value;
      }
    }
    return std::nullopt;
  }

 private:
  std::optional<UniquePid> upid_;
  std::optional<UniqueTid> utid_;
  const WellKnownDimension* dimensions_;
  size_t dimension_count_;
};

// Parses the TrackEvent fields it registered for. Every field of an event
// that the importer does not consume for the row itself is dispatched, in
// order, to the parser registered for its id and then reflected into the
// args table unless the parser claimed it. In-tree fields such as
// task_execution and out-of-tree extensions are handled alike; plugins
// register theirs via PluginBase::RegisterProtoImporterModules (using
// ProtoImporterModuleContext::track_event_extension_parser_context).
//
// Each field id is owned by exactly one parser. Dispatch happens after the
// row has been inserted, so the parser receives its id.
class TrackEventExtensionParser {
 public:
  // kHandled skips the reflection of the field into the args table;
  // kIgnored leaves it to happen.
  enum class Result { kHandled, kIgnored };

  explicit TrackEventExtensionParser(TrackEventExtensionParserContext* context);
  virtual ~TrackEventExtensionParser();

  virtual Result OnTrackEventField(const TrackEventExtensionField& field,
                                   const TrackEventFieldContext& event);

  // Parses a field of a TrackDescriptor this parser registered for: an
  // out-of-tree extension of TrackDescriptor (`extensions 1000 to 9999`).
  // Called when the descriptor is tokenized, before its track is reserved.
  virtual void OnTrackDescriptorField(const TypedProtoField& field,
                                      TrackDescriptorFieldContext* descriptor);

  // Returns whether an uninterned TrackDescriptor (and its parent_uuid
  // ancestors) should be materialized at EOF because non-TrackEvent data
  // matching its well-known dimensions was parsed.
  virtual bool ShouldMaterializeDescriptor(
      const TrackDescriptorMaterializationContext& descriptor);

 protected:
  // Registers this parser as the owner of |field_id| (CHECKs if already
  // owned).
  void RegisterTrackEventExtension(uint32_t field_id);

  // Registers this parser as the owner of the TrackDescriptor field |field_id|
  // (CHECKs if already owned).
  void RegisterTrackDescriptorExtension(uint32_t field_id);

  // Registers |name| as a well-known TrackDescriptor dimension owned by this
  // parser (CHECKs if |name| is empty, a core built-in dimension, or already
  // owned). Producers cannot declare a custom TrackDimension with a registered
  // name.
  WellKnownDimensionId RegisterWellKnownDimension(TraceStorage* storage,
                                                  base::StringView name);

  TrackEventExtensionParserContext* context_;
};

// Per-trace registry of TrackEvent field parsers, mirroring
// ProtoImporterModuleContext: |parsers| owns them, |parsers_by_field| maps
// each registered TrackEvent field id to its owner,
// |descriptor_parsers_by_field| each registered TrackDescriptor field id, and
// |parsers_by_dimension| each registered well-known TrackDescriptor dimension.
struct TrackEventExtensionParserContext {
  static bool IsCoreDimensionName(base::StringView name);

  bool IsReservedDimensionName(
      const TraceStorage* storage,
      base::StringView name,
      std::optional<StringId>* resolved_id = nullptr) const;

  std::vector<std::unique_ptr<TrackEventExtensionParser>> parsers;
  base::FlatHashMap<uint32_t, TrackEventExtensionParser*> parsers_by_field;
  base::FlatHashMap<uint32_t, TrackEventExtensionParser*>
      descriptor_parsers_by_field;
  base::FlatHashMap<StringId, TrackEventExtensionParser*> parsers_by_dimension;
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_TRACK_EVENT_EXTENSION_PARSER_H_
