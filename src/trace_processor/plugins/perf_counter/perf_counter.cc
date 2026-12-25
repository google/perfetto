// Copyright (C) 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "src/trace_processor/plugins/perf_counter/perf_counter.h"

#include <cstdint>
#include <memory>
#include <optional>

#include <vector>

#include "perfetto/base/compiler.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/plugin/plugin.h"
#include "src/trace_processor/perfetto_sql/engine/perfetto_sql_connection.h"
#include "src/trace_processor/sqlite/bindings/sqlite_result.h"
#include "src/trace_processor/sqlite/bindings/sqlite_type.h"
#include "src/trace_processor/sqlite/bindings/sqlite_value.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/tables/counter_tables_py.h"
#include "src/trace_processor/tables/profiler_tables_py.h"
#include "src/trace_processor/tables/track_tables_py.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace perfetto::trace_processor {

// A reusable cursor for looking up perf counters by counter_set_id.
// This avoids creating a new cursor for each lookup.
class PerfCounterExtractor {
 public:
  explicit PerfCounterExtractor(PerfettoSqlConnection* conn)
      : sample_cursor_(tables::ProfilerSampleTable::CreateCursor(
            conn->GetScannable(tables::ProfilerSampleTable::Name()),
            {dataframe::FilterSpec{tables::ProfilerSampleTable::ColumnIndex::id,
                                   0, dataframe::Eq{}, std::nullopt}},
            {},
            {tables::ProfilerSampleTable::ColumnIndex::counter_set_id})),
        counter_set_cursor_(tables::ProfilerCounterSetTable::CreateCursor(
            conn->GetScannable(tables::ProfilerCounterSetTable::Name()),
            {dataframe::FilterSpec{
                tables::ProfilerCounterSetTable::ColumnIndex::counter_set_id, 0,
                dataframe::Eq{}, std::nullopt}},
            {},
            {tables::ProfilerCounterSetTable::ColumnIndex::counter_id})),
        counter_cursor_(tables::CounterTable::CreateCursor(
            conn->GetScannable(tables::CounterTable::Name()),
            {dataframe::FilterSpec{tables::CounterTable::ColumnIndex::id, 0,
                                   dataframe::Eq{}, std::nullopt}},
            {},
            {tables::CounterTable::ColumnIndex::track_id,
             tables::CounterTable::ColumnIndex::value})),
        track_cursor_(tables::TrackTable::CreateCursor(
            conn->GetScannable(tables::TrackTable::Name()),
            {dataframe::FilterSpec{tables::TrackTable::ColumnIndex::id, 0,
                                   dataframe::Eq{}, std::nullopt}},
            {},
            {tables::TrackTable::ColumnIndex::name})) {}

  tables::ProfilerSampleTable::ConstCursor sample_cursor_;
  tables::ProfilerCounterSetTable::ConstCursor counter_set_cursor_;
  tables::CounterTable::ConstCursor counter_cursor_;
  tables::TrackTable::ConstCursor track_cursor_;
};

// Context constructor - defined here where PerfCounterExtractor is complete.
PerfCounterForSampleFunction::Context::Context(PerfettoSqlConnection* conn,
                                               TraceStorage* s)
    : storage(s), extractor(std::make_unique<PerfCounterExtractor>(conn)) {}

// Context destructor - must be defined here where PerfCounterExtractor is
// complete.
PerfCounterForSampleFunction::Context::~Context() = default;

// static
void PerfCounterForSampleFunction::Step(sqlite3_context* ctx,
                                        int,
                                        sqlite3_value** argv) {
  sqlite::Type sample_id_type = sqlite::value::Type(argv[0]);
  sqlite::Type counter_name_type = sqlite::value::Type(argv[1]);

  // If the sample_id is null, return null.
  if (sample_id_type == sqlite::Type::kNull) {
    return;
  }

  if (sample_id_type != sqlite::Type::kInteger) {
    return sqlite::result::Error(ctx,
                                 "__intrinsic_perf_counter_for_sample: 1st "
                                 "argument should be sample id");
  }

  if (counter_name_type != sqlite::Type::kText) {
    return sqlite::result::Error(
        ctx,
        "__intrinsic_perf_counter_for_sample: 2nd argument should be counter "
        "name");
  }

  auto sample_id = static_cast<uint32_t>(sqlite::value::Int64(argv[0]));
  const char* counter_name = sqlite::value::Text(argv[1]);

  auto* user_data = GetUserData(ctx);
  auto* storage = user_data->storage;
  auto* ext = user_data->extractor.get();

  auto& sample_cursor = ext->sample_cursor_;
  sample_cursor.SetFilterValueUnchecked(0, sample_id);
  sample_cursor.Execute();
  if (sample_cursor.Eof()) {
    return sqlite::result::Error(
        ctx, "__intrinsic_perf_counter_for_sample: invalid sample id");
  }

  auto counter_set_id = sample_cursor.counter_set_id();
  if (!counter_set_id.has_value()) {
    // No counter set for this sample.
    return;
  }

  // Look up the counter name in the string pool first.
  // If it's not in the pool, no track can have this name.
  std::optional<StringPool::Id> counter_name_id =
      storage->string_pool().GetId(counter_name);
  if (!counter_name_id.has_value()) {
    // Name not in pool, so no match possible.
    return;
  }

  auto& counter_set_cursor = ext->counter_set_cursor_;
  auto& counter_cursor = ext->counter_cursor_;
  auto& track_cursor = ext->track_cursor_;
  PERFETTO_DCHECK(track_cursor.scannable()->string_pool() ==
                  &storage->string_pool());

  counter_set_cursor.SetFilterValueUnchecked(0, *counter_set_id);
  counter_set_cursor.Execute();
  for (; !counter_set_cursor.Eof(); counter_set_cursor.Next()) {
    CounterId counter_id = counter_set_cursor.counter_id();
    counter_cursor.SetFilterValueUnchecked(0, counter_id.value);
    counter_cursor.Execute();
    if (counter_cursor.Eof()) {
      continue;
    }

    TrackId track_id = counter_cursor.track_id();
    track_cursor.SetFilterValueUnchecked(0, track_id.value);
    track_cursor.Execute();
    if (track_cursor.Eof()) {
      continue;
    }

    // Compare string IDs directly (O(1) instead of string comparison).
    if (track_cursor.name() == *counter_name_id) {
      return sqlite::result::Double(ctx, counter_cursor.value());
    }
  }

  // No matching counter found.
  return;
}

namespace perf_counter {
namespace {

class PerfCounterPlugin : public Plugin<PerfCounterPlugin> {
 public:
  ~PerfCounterPlugin() override;
  void RegisterFunctions(PerfettoSqlConnection* connection,
                         std::vector<FunctionRegistration>& out) override {
    auto* s = trace_context_->storage.get();
    out.push_back(MakeFunctionRegistration<PerfCounterForSampleFunction>(
        std::make_unique<PerfCounterForSampleFunction::Context>(connection,
                                                                s)));
  }
};
PerfCounterPlugin::~PerfCounterPlugin() = default;

}  // namespace

void RegisterPlugin() {
  static PluginRegistration reg(
      []() -> std::unique_ptr<PluginBase> {
        return std::make_unique<PerfCounterPlugin>();
      },
      PerfCounterPlugin::kPluginId, PerfCounterPlugin::kDepIds.data(),
      PerfCounterPlugin::kDepIds.size());
  base::ignore_result(reg);
}

}  // namespace perf_counter
}  // namespace perfetto::trace_processor
