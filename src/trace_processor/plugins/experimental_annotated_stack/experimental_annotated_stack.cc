/*
 * Copyright (C) 2021 The Android Open Source Project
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

#include "src/trace_processor/plugins/experimental_annotated_stack/experimental_annotated_stack.h"

#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/string_view.h"
#include "perfetto/trace_processor/basic_types.h"
#include "src/trace_processor/containers/null_term_string_view.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/core/plugin/plugin.h"
#include "src/trace_processor/core/plugin/registration.h"
#include "src/trace_processor/perfetto_sql/engine/perfetto_sql_connection.h"
#include "src/trace_processor/plugins/experimental_annotated_stack/tables_py.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/profiler_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace perfetto::trace_processor::experimental_annotated_stack {

namespace {

enum class MapType : uint8_t {
  kArtInterp,
  kArtJit,
  kArtAot,
  kNativeLibart,
  kNativeOther,
  kOther
};

// Mapping examples:
//   /system/lib64/libc.so
//   /system/framework/framework.jar
//   /memfd:jit-cache (deleted)
//   /data/dalvik-cache/arm64/<snip>.apk@classes.dex
//   /data/app/<snip>/base.apk!libmonochrome_64.so
//   [vdso]
// TODO(rsavitski): consider moving this to a hidden column on
// stack_profile_mapping.
MapType ClassifyMap(NullTermStringView map) {
  if (map.empty())
    return MapType::kOther;

  // Primary mapping where modern ART puts jitted code.
  // The Zygote's JIT region is inherited by all descendant apps, so it can
  // still appear in their callstacks.
  if (base::StartsWith(map, "/memfd:jit-cache") ||
      base::StartsWith(map, "/memfd:jit-zygote-cache")) {
    return MapType::kArtJit;
  }

  size_t last_slash_pos = map.rfind('/');
  if (last_slash_pos != NullTermStringView::npos) {
    base::StringView suffix = map.substr(last_slash_pos);
    if (base::StartsWith(suffix, "/libart.so") ||
        base::StartsWith(suffix, "/libartd.so"))
      return MapType::kNativeLibart;
  }
  size_t extension_pos = map.rfind('.');
  if (extension_pos != NullTermStringView::npos) {
    base::StringView suffix = map.substr(extension_pos);
    if (base::StartsWith(suffix, ".so"))
      return MapType::kNativeOther;
    // unqualified dex
    if (base::StartsWith(suffix, ".dex"))
      return MapType::kArtInterp;
    // dex with verification speedup info, produced by dex2oat
    if (base::StartsWith(suffix, ".vdex"))
      return MapType::kArtInterp;
    // possibly uncompressed dex in a jar archive
    if (base::StartsWith(suffix, ".jar"))
      return MapType::kArtInterp;
    // android package (zip file), this can contain uncompressed dexes or
    // native libraries that are mmap'd directly into the process. We rely on
    // libunwindstack's MapInfo::GetFullName, which suffixes the mapping with
    // "!lib.so" if it knows that the referenced piece of the archive is an
    // uncompressed ELF file. So an unadorned ".apk" is assumed to be a dex
    // file.
    if (base::StartsWith(suffix, ".apk"))
      return MapType::kArtInterp;
    // ahead of time compiled ELFs
    if (base::StartsWith(suffix, ".oat"))
      return MapType::kArtAot;
    // older/alternative name for .oat
    if (base::StartsWith(suffix, ".odex"))
      return MapType::kArtAot;
  }
  return MapType::kOther;
}

// The "experimental_annotated_callstack" dynamic table.
//
// Given a leaf callsite id, returns the full callstack (including the leaf),
// with optional (currently Android-specific) annotations. A given callsite will
// always have the same annotation.
class ExperimentalAnnotatedStack : public StaticTableFunction {
 public:
  class Cursor : public StaticTableFunction::Cursor {
   public:
    Cursor(StringPool* pool,
           const core::exec::Scannable& callsites,
           const core::exec::Scannable& frames,
           const core::exec::Scannable& mappings);
    bool Run(const std::vector<SqlValue>& arguments) override;

   private:
    StringPool* pool_ = nullptr;
    tables::StackProfileCallsiteTable::ConstCursor cs_cursor_;
    tables::StackProfileFrameTable::ConstCursor f_cursor_;
    tables::StackProfileMappingTable::ConstCursor m_cursor_;
    tables::ExperimentalAnnotatedCallstackTable table_;
  };

  ExperimentalAnnotatedStack(StringPool* pool,
                             const PerfettoSqlConnection* conn)
      : pool_(pool), conn_(conn) {}

  std::unique_ptr<StaticTableFunction::Cursor> MakeCursor() override;
  dataframe::DataframeSpec CreateSpec() override;
  std::string TableName() override;
  uint32_t GetArgumentCount() const override;

 private:
  StringPool* pool_ = nullptr;
  const PerfettoSqlConnection* conn_ = nullptr;
};

ExperimentalAnnotatedStack::Cursor::Cursor(
    StringPool* pool,
    const core::exec::Scannable& callsites,
    const core::exec::Scannable& frames,
    const core::exec::Scannable& mappings)
    : pool_(pool),
      cs_cursor_(tables::StackProfileCallsiteTable::CreateCursor(
          callsites,
          {dataframe::FilterSpec{
              tables::StackProfileCallsiteTable::ColumnIndex::id, 0,
              dataframe::Eq{}, std::nullopt}},
          {},
          {tables::StackProfileCallsiteTable::ColumnIndex::id,
           tables::StackProfileCallsiteTable::ColumnIndex::depth,
           tables::StackProfileCallsiteTable::ColumnIndex::parent_id,
           tables::StackProfileCallsiteTable::ColumnIndex::frame_id})),
      f_cursor_(tables::StackProfileFrameTable::CreateCursor(
          frames,
          {dataframe::FilterSpec{
              tables::StackProfileFrameTable::ColumnIndex::id, 0,
              dataframe::Eq{}, std::nullopt}},
          {},
          {tables::StackProfileFrameTable::ColumnIndex::name,
           tables::StackProfileFrameTable::ColumnIndex::mapping})),
      m_cursor_(tables::StackProfileMappingTable::CreateCursor(
          mappings,
          {dataframe::FilterSpec{
              tables::StackProfileMappingTable::ColumnIndex::id, 0,
              dataframe::Eq{}, std::nullopt}},
          {},
          {tables::StackProfileMappingTable::ColumnIndex::name})),
      table_(pool) {
  PERFETTO_DCHECK(callsites.string_pool() == pool);
  PERFETTO_DCHECK(frames.string_pool() == pool);
  PERFETTO_DCHECK(mappings.string_pool() == pool);
}

bool ExperimentalAnnotatedStack::Cursor::Run(
    const std::vector<SqlValue>& arguments) {
  PERFETTO_DCHECK(arguments.size() == 1);
  table_.Clear();

  if (arguments[0].is_null()) {
    return OnSuccess(&table_.dataframe());
  }
  if (arguments[0].type != SqlValue::Type::kLong) {
    return OnFailure(base::ErrStatus("invalid input callsite id"));
  }

  int64_t raw_id = arguments[0].AsLong();
  cs_cursor_.SetFilterValueUnchecked(0, raw_id);
  cs_cursor_.Execute();
  if (cs_cursor_.Eof()) {
    return OnFailure(
        base::ErrStatus("callsite with id %" PRId64 " not found", raw_id));
  }

  struct CallsiteEntry {
    CallsiteId id;
    uint32_t depth;
    std::optional<CallsiteId> parent_id;
    FrameId frame_id;
  };

  // Iteratively walk the parent_id chain to construct the list of callstack
  // entries, each pointing at a frame.
  std::vector<CallsiteEntry> cs_rows;
  cs_rows.push_back(CallsiteEntry{cs_cursor_.id(), cs_cursor_.depth(),
                                  cs_cursor_.parent_id(),
                                  cs_cursor_.frame_id()});
  std::optional<CallsiteId> maybe_parent_id = cs_rows.back().parent_id;
  while (maybe_parent_id) {
    cs_cursor_.SetFilterValueUnchecked(0, maybe_parent_id->value);
    cs_cursor_.Execute();
    PERFETTO_CHECK(!cs_cursor_.Eof());
    cs_rows.push_back(CallsiteEntry{cs_cursor_.id(), cs_cursor_.depth(),
                                    cs_cursor_.parent_id(),
                                    cs_cursor_.frame_id()});
    maybe_parent_id = cs_rows.back().parent_id;
  }

  // Walk the callsites root-to-leaf, annotating:
  // * managed frames with their execution state (interpreted/jit/aot)
  // * common ART frames, which are usually not relevant to
  //   visualisation/inspection
  //
  // This is not a per-frame decision, because we do not want to filter out ART
  // frames immediately after a JNI transition (such frames are often relevant).
  //
  // As a consequence of the logic being based on a root-to-leaf walk, a given
  // callsite will always have the same annotation, as the parent path is always
  // the same, and children callsites do not affect their parents' annotations.
  StringId art_jni_trampoline = pool_->InternString("art_jni_trampoline");

  StringId common_frame = pool_->InternString("common-frame");
  StringId common_frame_interp = pool_->InternString("common-frame-interp");
  StringId art_interp = pool_->InternString("interp");
  StringId art_jit = pool_->InternString("jit");
  StringId art_aot = pool_->InternString("aot");

  // Annotation FSM states:
  // * kInitial: default, native-only callstacks never leave this state.
  // * kEraseLibart: we've seen a managed frame, and will now "erase" (i.e. tag
  //                 as a common-frame) frames belonging to the ART runtime.
  // * kKeepNext: we've seen a special JNI trampoline for managed->native
  //              transition, keep the immediate child (even if it is in ART),
  //              and then go back to kEraseLibart.
  // Regardless of the state, managed frames get annotated with their execution
  // mode, based on the mapping.
  enum class State : uint8_t { kInitial, kEraseLibart, kKeepNext };
  State annotation_state = State::kInitial;

  std::vector<StringPool::Id> annotations_reversed;
  for (auto it = cs_rows.rbegin(); it != cs_rows.rend(); ++it) {
    f_cursor_.SetFilterValueUnchecked(0, it->frame_id.value);
    f_cursor_.Execute();
    PERFETTO_CHECK(!f_cursor_.Eof());
    StringId fname_id = f_cursor_.name();
    MappingId mapping_id = f_cursor_.mapping();

    m_cursor_.SetFilterValueUnchecked(0, mapping_id.value);
    m_cursor_.Execute();
    PERFETTO_CHECK(!m_cursor_.Eof());
    StringId map_name_id = m_cursor_.name();

    // Keep immediate callee of a JNI trampoline, but keep tagging all
    // successive libart frames as common.
    if (annotation_state == State::kKeepNext) {
      annotations_reversed.push_back(kNullStringId);
      annotation_state = State::kEraseLibart;
      continue;
    }

    // Special-case "art_jni_trampoline" frames, keeping their immediate callee
    // even if it is in libart, as it could be a native implementation of a
    // managed method. Example for "java.lang.reflect.Method.Invoke":
    //   art_jni_trampoline
    //   art::Method_invoke(_JNIEnv*, _jobject*, _jobject*, _jobjectArray*)
    //
    // Simpleperf also relies on this frame name, so it should be fairly stable.
    // TODO(rsavitski): consider detecting standard JNI upcall entrypoints -
    // _JNIEnv::Call*. These are sometimes inlined into other DSOs, so erasing
    // only the libart frames does not clean up all of the JNI-related frames.
    if (fname_id == art_jni_trampoline) {
      annotations_reversed.push_back(common_frame);
      annotation_state = State::kKeepNext;
      continue;
    }

    NullTermStringView map_view = pool_->Get(map_name_id);
    MapType map_type = ClassifyMap(map_view);

    // Annotate managed frames.
    if (map_type == MapType::kArtInterp ||  //
        map_type == MapType::kArtJit ||     //
        map_type == MapType::kArtAot) {
      if (map_type == MapType::kArtInterp)
        annotations_reversed.push_back(art_interp);
      else if (map_type == MapType::kArtJit)
        annotations_reversed.push_back(art_jit);
      else if (map_type == MapType::kArtAot)
        annotations_reversed.push_back(art_aot);

      // Now know to be in a managed callstack - erase subsequent ART frames.
      if (annotation_state == State::kInitial)
        annotation_state = State::kEraseLibart;
      continue;
    }

    // Mixed callstack, tag libart frames as uninteresting (common-frame).
    // Special case a subset of interpreter implementation frames as
    // "common-frame-interp" using frame name prefixes. Those functions are
    // actually executed, whereas the managed "interp" frames are synthesised as
    // their caller by the unwinding library (based on the dex_pc virtual
    // register restored using the libart's DWARF info). The heuristic covers
    // the "nterp" and "switch" interpreter implementations.
    //
    // Example:
    //  <towards root>
    //  android.view.WindowLayout.computeFrames [interp]
    //  nterp_op_iget_object_slow_path [common-frame-interp]
    //
    // This annotation is helpful when trying to answer "what mode was the
    // process in?" based on the leaf frame of the callstack. As we want to
    // classify such cases as interpreted, even though the leaf frame is
    // libart.so.
    //
    // For "switch" interpreter, we match any frame starting with
    // "art::interpreter::" according to itanium mangling.
    if (annotation_state == State::kEraseLibart &&
        map_type == MapType::kNativeLibart) {
      NullTermStringView fname = pool_->Get(fname_id);
      if (base::StartsWith(fname, "nterp_") ||
          base::StartsWith(fname, "Nterp") ||
          base::StartsWith(fname, "ExecuteNterp") ||
          base::StartsWith(fname, "ExecuteSwitchImpl") ||
          base::StartsWith(fname, "_ZN3art11interpreter")) {
        annotations_reversed.push_back(common_frame_interp);
        continue;
      }
      annotations_reversed.push_back(common_frame);
      continue;
    }

    // default - no special annotation
    annotations_reversed.push_back(kNullStringId);
  }

  // Build the dynamic table.
  PERFETTO_DCHECK(cs_rows.size() == annotations_reversed.size());
  for (size_t row_idx = 0; row_idx < cs_rows.size(); ++row_idx) {
    const CallsiteEntry& cs = cs_rows[row_idx];
    table_.Insert(tables::ExperimentalAnnotatedCallstackTable::Row{
        cs.id, cs.depth, cs.parent_id, cs.frame_id,
        annotations_reversed[annotations_reversed.size() - 1 - row_idx]});
  }
  return OnSuccess(&table_.dataframe());
}

std::unique_ptr<StaticTableFunction::Cursor>
ExperimentalAnnotatedStack::MakeCursor() {
  return std::make_unique<Cursor>(
      pool_, conn_->GetScannable(tables::StackProfileCallsiteTable::Name()),
      conn_->GetScannable(tables::StackProfileFrameTable::Name()),
      conn_->GetScannable(tables::StackProfileMappingTable::Name()));
}

dataframe::DataframeSpec ExperimentalAnnotatedStack::CreateSpec() {
  return tables::ExperimentalAnnotatedCallstackTable::kSpec
      .ToUntypedDataframeSpec();
}

std::string ExperimentalAnnotatedStack::TableName() {
  return tables::ExperimentalAnnotatedCallstackTable::Name();
}

uint32_t ExperimentalAnnotatedStack::GetArgumentCount() const {
  return 1;
}

class ExperimentalAnnotatedStackPlugin
    : public Plugin<ExperimentalAnnotatedStackPlugin> {
 public:
  ~ExperimentalAnnotatedStackPlugin() override;

  void RegisterStaticTableFunctions(
      PerfettoSqlConnection* connection,
      std::vector<std::unique_ptr<StaticTableFunction>>& fns) override {
    fns.emplace_back(std::make_unique<ExperimentalAnnotatedStack>(
        trace_context_->storage->mutable_string_pool(), connection));
  }
};

ExperimentalAnnotatedStackPlugin::~ExperimentalAnnotatedStackPlugin() = default;

}  // namespace

void RegisterPlugin() {
  static PluginRegistration reg(
      []() -> std::unique_ptr<PluginBase> {
        return std::make_unique<ExperimentalAnnotatedStackPlugin>();
      },
      ExperimentalAnnotatedStackPlugin::kPluginId,
      ExperimentalAnnotatedStackPlugin::kDepIds.data(),
      ExperimentalAnnotatedStackPlugin::kDepIds.size());
  base::ignore_result(reg);
}

}  // namespace perfetto::trace_processor::experimental_annotated_stack
