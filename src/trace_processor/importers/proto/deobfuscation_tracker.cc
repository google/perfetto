/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include "src/trace_processor/importers/proto/deobfuscation_tracker.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/string_view.h"
#include "perfetto/protozero/field.h"
#include "perfetto/trace_processor/trace_blob.h"
#include "protos/perfetto/trace/profiling/deobfuscation.pbzero.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/importers/common/args_tracker.h"
#include "src/trace_processor/importers/common/global_import_logs_tracker.h"
#include "src/trace_processor/importers/common/stack_profile_tracker.h"
#include "src/trace_processor/importers/proto/heap_graph_tracker.h"
#include "src/trace_processor/storage/stats.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/metadata_tables_py.h"
#include "src/trace_processor/tables/profiler_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"
#include "src/trace_processor/types/variadic.h"
#include "src/trace_processor/util/profiler_util.h"

namespace perfetto::trace_processor {
namespace {
using ::perfetto::protos::pbzero::DeobfuscationMapping;
using ::perfetto::protos::pbzero::ObfuscatedClass;
using ::perfetto::protos::pbzero::ObfuscatedMember;
using ::protozero::ConstBytes;

// Returns true if `line` falls within the optional range [start, end].
// Missing bounds are treated as unbounded (always match).
bool LineInRange(uint32_t line,
                 std::optional<uint32_t> start,
                 std::optional<uint32_t> end) {
  if (start.has_value() && line < *start) {
    return false;
  }
  if (end.has_value() && line > *end) {
    return false;
  }
  return true;
}

}  // namespace

DeobfuscationTracker::DeobfuscationTracker(TraceProcessorContext* context)
    : context_(context) {}

DeobfuscationTracker::~DeobfuscationTracker() = default;

void DeobfuscationTracker::AddJavaFrame(JavaFrameMap& java_frames_for_name,
                                        StringId name,
                                        StringId package,
                                        FrameId frame_id) {
  std::vector<FramesInPackage>& by_package = java_frames_for_name[name];
  auto it = std::find_if(
      by_package.begin(), by_package.end(),
      [package](const FramesInPackage& p) { return p.package == package; });
  if (it == by_package.end()) {
    it = by_package.insert(it, FramesInPackage{package, {}});
  }
  it->frames.push_back(frame_id);
}

void DeobfuscationTracker::BuildJavaFrameMaps(
    JavaFrameMap& java_frames_for_name,
    std::unordered_set<FrameId>& frames_needing_package_guess) {
  // Iterate over all frames in the table (names are now finalized)
  const auto& frame_table = context_->storage->stack_profile_frame_table();
  const auto& mapping_table = context_->storage->stack_profile_mapping_table();

  for (auto frame_it = frame_table.IterateRows(); frame_it; ++frame_it) {
    const FrameId frame_id = frame_it.id();
    const StringId name_id = frame_it.name();
    const base::StringView function_name =
        context_->storage->GetString(name_id);

    // Only process Java frames (must contain '.')
    if (function_name.find('.') == base::StringView::npos) {
      continue;
    }

    // Extract package from mapping
    const MappingId mapping_id = frame_it.mapping();
    const auto mapping = mapping_table[mapping_id];
    const base::StringView mapping_name =
        context_->storage->GetString(mapping.name());

    std::optional<std::string> package =
        PackageFromLocation(context_->global_stats_tracker.get(), mapping_name);

    if (package) {
      // Found package from mapping path
      StringId package_id =
          context_->storage->InternString(base::StringView(*package));
      AddJavaFrame(java_frames_for_name, name_id, package_id, frame_id);
    } else if (mapping_name.find("/memfd:") == 0) {
      // Special case: memfd mappings
      StringId memfd_id = context_->storage->InternString("memfd");
      AddJavaFrame(java_frames_for_name, name_id, memfd_id, frame_id);
    } else {
      // Package unknown - will need guessing from process info
      frames_needing_package_guess.insert(frame_id);
    }
  }
}

void DeobfuscationTracker::AddDeobfuscationMapping(ConstBytes blob) {
  packets_.emplace_back(TraceBlob::CopyFrom(blob.data, blob.size));
}

void DeobfuscationTracker::OnEventsFullyExtracted() {
  // Maps (name, package) -> set of FrameIds for deobfuscation
  JavaFrameMap java_frames_for_name;

  // Frames needing package guessing (temporary during EOF processing)
  std::unordered_set<FrameId> frames_needing_package_guess;

  // Step 1: Build Java frame maps from complete frame table
  BuildJavaFrameMaps(java_frames_for_name, frames_needing_package_guess);

  // Step 2: Guess packages for frames that couldn't be determined from mappings
  if (!frames_needing_package_guess.empty()) {
    GuessPackages(java_frames_for_name, frames_needing_package_guess);
  }

  // Step 3: Perform deobfuscation using the built maps
  for (const auto& packet : packets_) {
    DeobfuscationMapping::Decoder mapping(packet.data(), packet.size());
    DeobfuscateProfiles(java_frames_for_name, mapping);
    DeobfuscateHeapGraph(mapping);
  }
}

void DeobfuscationTracker::DeobfuscateProfiles(
    const JavaFrameMap& java_frames_for_name,
    const DeobfuscationMapping::Decoder& deobfuscation_mapping) {
  // A mapping without a package name (e.g. an auto-discovered Gradle
  // mapping.txt) applies to Java frames in every package.
  bool any_package = deobfuscation_mapping.package_name().size == 0;
  std::optional<StringId> package_name_id;
  if (!any_package) {
    package_name_id = context_->storage->string_pool().GetId(
        deobfuscation_mapping.package_name());
  }
  std::optional<StringId> memfd_id =
      context_->storage->string_pool().GetId("memfd");
  if (!any_package && !package_name_id && !memfd_id)
    return;

  // Collect all method mappings with line info for inline support.
  // Key: merged_obfuscated_id (e.g., "a.b") -> vector of mappings
  struct MethodMappingInfo {
    StringId deobfuscated_name;
    std::optional<uint32_t> obfuscated_line_start;
    std::optional<uint32_t> obfuscated_line_end;
    std::optional<uint32_t> source_line_start;
  };
  base::FlatHashMap<StringId, std::vector<MethodMappingInfo>> method_mappings;

  for (auto class_it = deobfuscation_mapping.obfuscated_classes(); class_it;
       ++class_it) {
    ObfuscatedClass::Decoder cls(*class_it);
    for (auto member_it = cls.obfuscated_methods(); member_it; ++member_it) {
      ObfuscatedMember::Decoder member(*member_it);

      std::string merged_obfuscated = cls.obfuscated_name().ToStdString() +
                                      "." +
                                      member.obfuscated_name().ToStdString();
      StringId merged_obfuscated_id =
          context_->storage->InternString(base::StringView(merged_obfuscated));

      std::string merged_deobfuscated =
          FullyQualifiedDeobfuscatedName(cls, member);
      StringId deobfuscated_id = context_->storage->InternString(
          base::StringView(merged_deobfuscated));

      MethodMappingInfo info;
      info.deobfuscated_name = deobfuscated_id;
      if (member.has_obfuscated_line_start()) {
        info.obfuscated_line_start = member.obfuscated_line_start();
      }
      if (member.has_obfuscated_line_end()) {
        info.obfuscated_line_end = member.obfuscated_line_end();
      }
      if (member.has_source_line_start()) {
        info.source_line_start = member.source_line_start();
      }
      method_mappings[merged_obfuscated_id].push_back(info);
    }
  }

  auto symbol_cursor = context_->storage->symbol_table().CreateCursor({
      dataframe::FilterSpec{
          tables::SymbolTable::ColumnIndex::symbol_set_id,
          0,
          dataframe::Eq{},
          {},
      },
      dataframe::FilterSpec{
          tables::SymbolTable::ColumnIndex::line_number,
          1,
          dataframe::IsNotNull{},
          {},
      },
  });
  // Deobfuscate frames using the collected mappings.
  auto* frames_tbl = context_->storage->mutable_stack_profile_frame_table();
  for (auto it = method_mappings.GetIterator(); it; ++it) {
    StringId merged_obfuscated_id = it.key();
    const auto& mappings = it.value();

    // Look up frames with this obfuscated name in a package this mapping
    // applies to.
    std::vector<FrameId> frames;
    const auto* by_package = java_frames_for_name.Find(merged_obfuscated_id);
    if (!by_package) {
      continue;
    }
    for (const FramesInPackage& p : *by_package) {
      if (any_package || p.package == package_name_id ||
          p.package == memfd_id) {
        frames.insert(frames.end(), p.frames.begin(), p.frames.end());
      }
    }

    for (FrameId frame_id : frames) {
      auto frame = (*frames_tbl)[frame_id];

      // Try to get line number from existing symbol entry. Note that the
      // symbol table is not just populated during symbolization, it's also
      // populated by simpleperf, pprof, V8 JIT inside the trace itself.
      std::optional<uint32_t> obfuscated_line;
      if (frame.symbol_set_id().has_value()) {
        symbol_cursor.SetFilterValueUnchecked(0, *frame.symbol_set_id());
        symbol_cursor.Execute();
        if (!symbol_cursor.Eof()) {
          obfuscated_line = symbol_cursor.line_number();
        }
      }

      // Find mappings matching this line number (forms the inline chain).
      std::vector<const MethodMappingInfo*> chain;
      if (obfuscated_line.has_value()) {
        for (const auto& info : mappings) {
          if (LineInRange(*obfuscated_line, info.obfuscated_line_start,
                          info.obfuscated_line_end)) {
            chain.push_back(&info);
          }
        }
      }

      if (!chain.empty()) {
        // Create symbol entries for the deobfuscated inline chain.
        auto* symbol_tbl = context_->storage->mutable_symbol_table();
        uint32_t new_symbol_set_id =
            context_->storage->symbol_table().row_count();

        for (size_t i = 0; i < chain.size(); ++i) {
          symbol_tbl->Insert({new_symbol_set_id, chain[i]->deobfuscated_name,
                              kNullStringId,  // source_file
                              chain[i]->source_line_start,
                              (i < chain.size() - 1)});  // inlined
        }

        auto rr = (*frames_tbl)[frame_id];
        rr.set_symbol_set_id(new_symbol_set_id);
        rr.set_deobfuscated_name(chain.back()->deobfuscated_name);
      } else {
        // Fallback: check if all mappings resolve to the same name.
        // If not, mark as ambiguous following existing convention.
        auto rr = (*frames_tbl)[frame_id];

        // Collect unique deobfuscated names (sorted for deterministic output).
        std::set<std::string> unique_names;
        for (const auto& m : mappings) {
          unique_names.insert(
              context_->storage->GetString(m.deobfuscated_name).ToStdString());
        }

        if (unique_names.size() == 1) {
          // All mappings agree on the same name.
          rr.set_deobfuscated_name(mappings.front().deobfuscated_name);
        } else {
          // Ambiguous: multiple distinct names, can't disambiguate without
          // line number. Build "Name1 | Name2" string following existing
          // convention from FlattenClasses() in deobfuscator.cc.
          std::string ambiguous_str;
          bool first = true;
          for (const std::string& name : unique_names) {
            if (!first) {
              ambiguous_str += " | ";
            }
            ambiguous_str += name;
            first = false;
          }
          rr.set_deobfuscated_name(
              context_->storage->InternString(base::StringView(ambiguous_str)));
        }
      }
    }
  }
}

void DeobfuscationTracker::DeobfuscateHeapGraph(
    const DeobfuscationMapping::Decoder& deobfuscation_mapping) {
  using ReferenceTable = tables::HeapGraphReferenceTable;

  auto* heap_graph_tracker = HeapGraphTracker::Get(context_);

  // A mapping without a package name (e.g. an auto-discovered Gradle
  // mapping.txt) applies to classes and fields in every package.
  bool any_package = deobfuscation_mapping.package_name().size == 0;
  std::optional<StringId> package_name_id;
  if (!any_package) {
    package_name_id = context_->storage->string_pool().GetId(
        deobfuscation_mapping.package_name());
  }

  // Rows without a package come from HPROF dumps, or from classes with no
  // usable location in a process with no package. Match them against every
  // mapping.
  auto matches_package =
      [any_package, package_name_id](std::optional<StringId> row_package) {
        return any_package || !row_package || row_package == package_name_id;
      };

  auto record_field_not_found = [&](base::StringView field_name) {
    context_->global_import_logs_tracker->RecordGlobalAnalysisLog(
        stats::deobfuscation_field_not_found, [&](ArgsInserter& inserter) {
          inserter.AddArg(
              context_->storage->InternString("field_name"),
              Variadic::String(context_->storage->InternString(field_name)));
          if (!any_package) {
            inserter.AddArg(context_->storage->InternString("package_name"),
                            Variadic::String(context_->storage->InternString(
                                deobfuscation_mapping.package_name())));
          }
        });
  };

  auto* reference_table =
      context_->storage->mutable_heap_graph_reference_table();
  for (auto class_it = deobfuscation_mapping.obfuscated_classes(); class_it;
       ++class_it) {
    ObfuscatedClass::Decoder cls(*class_it);
    auto obfuscated_class_name_id =
        context_->storage->string_pool().GetId(cls.obfuscated_name());
    const std::vector<HeapGraphTracker::ClassRows>* by_package =
        obfuscated_class_name_id
            ? heap_graph_tracker->RowsForType(*obfuscated_class_name_id)
            : nullptr;
    if (by_package) {
      for (const HeapGraphTracker::ClassRows& c : *by_package) {
        if (matches_package(c.package)) {
          DeobfuscateHeapGraphClass(c.rows, cls);
        }
      }
    } else {
      PERFETTO_DLOG("Class %s not found",
                    cls.obfuscated_name().ToStdString().c_str());
    }

    for (auto member_it = cls.obfuscated_members(); member_it; ++member_it) {
      ObfuscatedMember::Decoder member(*member_it);

      std::string merged_obfuscated = cls.obfuscated_name().ToStdString() +
                                      "." +
                                      member.obfuscated_name().ToStdString();
      base::StringView merged_obfuscated_view(merged_obfuscated);
      auto obfuscated_field_name_id =
          context_->storage->string_pool().GetId(merged_obfuscated_view);
      const std::vector<HeapGraphTracker::FieldRows>* field_by_package =
          obfuscated_field_name_id
              ? heap_graph_tracker->RowsForField(*obfuscated_field_name_id)
              : nullptr;
      if (!field_by_package) {
        record_field_not_found(merged_obfuscated_view);
        continue;
      }

      std::optional<StringId> interned_deobfuscated_name;
      for (const HeapGraphTracker::FieldRows& f : *field_by_package) {
        if (!matches_package(f.package)) {
          continue;
        }
        // Intern lazily so names that match no package stay out of the string
        // pool.
        if (!interned_deobfuscated_name) {
          std::string merged_deobfuscated =
              FullyQualifiedDeobfuscatedName(cls, member);
          interned_deobfuscated_name = context_->storage->InternString(
              base::StringView(merged_deobfuscated));
        }
        for (ReferenceTable::RowNumber row_number : f.rows) {
          auto row_ref = row_number.ToRowReference(reference_table);
          row_ref.set_deobfuscated_field_name(*interned_deobfuscated_name);
        }
      }
      if (!interned_deobfuscated_name) {
        record_field_not_found(merged_obfuscated_view);
      }
    }
  }
}

void DeobfuscationTracker::DeobfuscateHeapGraphClass(
    const std::vector<tables::HeapGraphClassTable::RowNumber>& rows,
    const ObfuscatedClass::Decoder& cls) {
  auto* class_table = context_->storage->mutable_heap_graph_class_table();
  bool potentially_merged = false;
  if (cls.has_merged_classes()) {
    ObfuscatedClass::MergedClasses::Decoder mcs(cls.merged_classes());
    potentially_merged =
        mcs.unknown_merged_classes() || static_cast<bool>(mcs.merged_classes());
  }
  for (tables::HeapGraphClassTable::RowNumber row : rows) {
    auto class_ref = row.ToRowReference(class_table);
    const base::StringView obfuscated_type_name =
        context_->storage->GetString(class_ref.name());
    NormalizedType normalized_type = GetNormalizedType(obfuscated_type_name);
    std::string deobfuscated_type_name =
        DenormalizeTypeName(normalized_type, cls.deobfuscated_name());
    class_ref.set_deobfuscated_name(context_->storage->InternString(
        base::StringView(deobfuscated_type_name)));
    if (potentially_merged) {
      class_ref.set_potentially_merged(true);
    }
  }
}

void DeobfuscationTracker::GuessPackageForCallsite(
    JavaFrameMap& java_frames_for_name,
    tables::ProcessTable::Id upid,
    tables::StackProfileCallsiteTable::Id callsite_id,
    std::unordered_set<FrameId>& frames_needing_package_guess) {
  const auto& process_table = context_->storage->process_table();

  auto process = process_table[upid];

  if (!process.android_appid().has_value()) {
    return;
  }

  // Find package from package_list_table
  std::optional<StringId> package;
  for (auto it = context_->storage->package_list_table().IterateRows(); it;
       ++it) {
    if (it.uid() == *process.android_appid()) {
      package = it.package_name();
      break;
    }
  }

  if (!package.has_value()) {
    return;
  }

  // Walk callsite chain and assign package to frames that need it
  const auto& callsite_table =
      context_->storage->stack_profile_callsite_table();
  std::optional<tables::StackProfileCallsiteTable::Id> current_id = callsite_id;
  while (current_id.has_value()) {
    auto callsite = callsite_table[*current_id];
    const FrameId frame_id = callsite.frame_id();

    // Check if this frame needs package guessing
    if (frames_needing_package_guess.count(frame_id) != 0) {
      // Add frame to map with guessed package
      auto frame = context_->storage->stack_profile_frame_table()[frame_id];
      AddJavaFrame(java_frames_for_name, frame.name(), *package, frame_id);

      // Remove from set (package now known)
      frames_needing_package_guess.erase(frame_id);
    }

    current_id = callsite.parent_id();
  }
}

void DeobfuscationTracker::GuessPackages(
    JavaFrameMap& java_frames_for_name,
    std::unordered_set<FrameId>& frames_needing_package_guess) {
  const auto& heap_profile_allocation_table =
      context_->storage->heap_profile_allocation_table();
  for (auto allocation = heap_profile_allocation_table.IterateRows();
       allocation; ++allocation) {
    auto upid = tables::ProcessTable::Id(allocation.upid());
    auto callsite_id = allocation.callsite_id();

    GuessPackageForCallsite(java_frames_for_name, upid, callsite_id,
                            frames_needing_package_guess);
  }

  const auto& profiler_sample_table =
      context_->storage->profiler_sample_table();
  const auto& task_context_table =
      context_->storage->profiler_task_context_table();
  for (auto sample = profiler_sample_table.IterateRows(); sample; ++sample) {
    if (!sample.task_context_id() || !sample.callsite_id()) {
      continue;
    }
    auto task_context = task_context_table[*sample.task_context_id()];
    if (!task_context.upid()) {
      continue;
    }
    GuessPackageForCallsite(
        java_frames_for_name, tables::ProcessTable::Id(*task_context.upid()),
        *sample.callsite_id(), frames_needing_package_guess);
  }

  const auto& callsite_table =
      context_->storage->heap_graph_thread_callsite_table();
  const auto& heap_graph_table = context_->storage->heap_graph_table();
  for (auto it = callsite_table.IterateRows(); it; ++it) {
    auto heap_graph_id = it.heap_graph_id();
    auto upid_val = heap_graph_table[heap_graph_id].upid();
    auto upid = tables::ProcessTable::Id(upid_val);
    auto callsite_id = it.callsite_id();
    if (!callsite_id.has_value()) {
      continue;
    }
    GuessPackageForCallsite(java_frames_for_name, upid, *callsite_id,
                            frames_needing_package_guess);
  }
}

}  // namespace perfetto::trace_processor
