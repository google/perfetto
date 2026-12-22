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

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/variant.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/value_fetcher.h"
#include "src/trace_processor/core/dataframe/adhoc_dataframe_builder.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/dataframe_extensions.h"
#include "src/trace_processor/core/dataframe/logical_plan.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/exec/dataframe_scan.h"
#include "src/trace_processor/core/exec/expand.h"
#include "src/trace_processor/core/exec/filter.h"
#include "src/trace_processor/core/exec/index_scan.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/param_value.h"
#include "src/trace_processor/core/exec/pipeline.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/row_cursor.h"
#include "src/trace_processor/core/exec/selection.h"
#include "src/trace_processor/core/exec/sort.h"
#include "src/trace_processor/core/exec/sorted_scan.h"
#include "src/trace_processor/core/exec/test_utils.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::exec {
namespace {

using Value = std::variant<std::nullptr_t, int64_t, double, std::string>;

// Bigger than an int32, so a column holding it is stored as an int64.
constexpr int64_t kBig = int64_t{1} << 40;

// Fetches params from a vector.
struct Values : ValueFetcher {
  using Type = size_t;
  static constexpr Type kNull = base::variant_index<Value, std::nullptr_t>();
  static constexpr Type kInt64 = base::variant_index<Value, int64_t>();
  static constexpr Type kDouble = base::variant_index<Value, double>();
  static constexpr Type kString = base::variant_index<Value, std::string>();

  int64_t GetInt64Value(uint32_t i) const {
    return std::get<int64_t>(values[i]);
  }
  double GetDoubleValue(uint32_t i) const {
    return std::get<double>(values[i]);
  }
  const char* GetStringValue(uint32_t i) const {
    return std::get<std::string>(values[i]).c_str();
  }
  Type GetValueType(uint32_t i) const { return values[i].index(); }
  bool IteratorInit(uint32_t) { PERFETTO_FATAL("No IN"); }
  bool IteratorNext(uint32_t) { PERFETTO_FATAL("No IN"); }

  base::Span<const Value> values;
};

// Fetches the values of one IN list.
struct ListValues : ValueFetcher {
  using Type = Values::Type;
  static constexpr Type kNull = Values::kNull;
  static constexpr Type kInt64 = Values::kInt64;
  static constexpr Type kDouble = Values::kDouble;
  static constexpr Type kString = Values::kString;

  int64_t GetInt64Value(uint32_t) const { return std::get<int64_t>(list[pos]); }
  double GetDoubleValue(uint32_t) const { return std::get<double>(list[pos]); }
  const char* GetStringValue(uint32_t) const {
    return std::get<std::string>(list[pos]).c_str();
  }
  Type GetValueType(uint32_t) const { return list[pos].index(); }
  bool IteratorInit(uint32_t) {
    pos = 0;
    return !list.empty();
  }
  bool IteratorNext(uint32_t) { return ++pos < list.size(); }

  base::Span<const Value> list;
  size_t pos = 0;
};

enum Col : uint32_t {
  kTs,
  kSet,
  kSmall,
  kNeg,
  kDbl,
  kName,
  kDur,
  kMaybe,
  kTag,
  kId
};

class SearchScansDiffTest : public ::testing::Test {
 protected:
  void Build(uint32_t rows) {
    dataframe::AdhocDataframeBuilder builder(
        {"ts", "set", "small", "neg", "dbl", "name", "dur", "maybe", "tag"},
        &pool_);
    int64_t ts = int64_t{1} << 33;
    uint32_t set = 0;
    uint32_t small = 1;
    int64_t neg = -1000;
    double dbl = 0;
    uint32_t name = 0;
    maybe_.clear();
    for (uint32_t i = 0; i < rows; ++i) {
      ts += rng_() % 3;
      // A SetId column holds, for each run of rows, the first row of the run.
      if (rng_() % 3 == 0) {
        set = i;
      }
      small += 1 + rng_() % 3;
      neg += rng_() % 2;
      dbl += (rng_() % 2) * 0.5;
      name += rng_() % 2;
      PERFETTO_CHECK(builder.PushNonNull(kTs, ts));
      PERFETTO_CHECK(builder.PushNonNull(kSet, int64_t{set}));
      PERFETTO_CHECK(builder.PushNonNull(kSmall, int64_t{small}));
      PERFETTO_CHECK(builder.PushNonNull(kNeg, neg));
      PERFETTO_CHECK(builder.PushNonNull(kDbl, dbl));
      PERFETTO_CHECK(builder.PushNonNull(
          kName, pool_.InternString(
                     base::StackString<16>("s%05u", name).string_view())));
      PERFETTO_CHECK(builder.PushNonNull(kDur, int64_t(rng_() % 1000)));
      if (rng_() % 4 == 0) {
        builder.PushNull(kMaybe);
        maybe_.emplace_back(std::nullopt);
      } else {
        maybe_.emplace_back(kBig + int64_t(rng_() % 50));
        PERFETTO_CHECK(builder.PushNonNull(kMaybe, *maybe_.back()));
      }
      PERFETTO_CHECK(builder.PushNonNull(
          kTag,
          pool_.InternString(
              base::StackString<16>("t%u", static_cast<uint32_t>(rng_() % 20))
                  .string_view())));
    }
    auto df = std::move(builder).Build();
    PERFETTO_CHECK(df.ok());
    // Indexes on unsorted columns of each kind: an integer, a sparse nullable
    // integer, and a string, the last two with a second column.
    for (std::vector<uint32_t> cols : std::vector<std::vector<uint32_t>>{
             {kDur}, {kMaybe, kDur}, {kTag, kDur}}) {
      auto index =
          dataframe::BuildIndex(*df, cols.data(), cols.data() + cols.size());
      PERFETTO_CHECK(index.ok());
      *df = df->AddIndex(std::move(*index));
    }
    df_ = std::make_unique<dataframe::Dataframe>(std::move(*df));
    PERFETTO_CHECK(df_->column_names()[kId] == dataframe::kAutoIdColumnName);
  }

  // A value near one in a random row of `col`, sometimes of another type.
  Value RandomValue(uint32_t col) {
    uint32_t row = static_cast<uint32_t>(rng_() % df_->row_count());
    if (col == kMaybe) {
      // A sparse column without a popcount has no random access.
      return maybe_[row] ? Value(*maybe_[row]) : Value(nullptr);
    }
    struct Cell : dataframe::CellCallback {
      void OnCell(int64_t v) { out = v; }
      void OnCell(double v) { out = v; }
      void OnCell(NullTermStringView v) { out = std::string(v.c_str()); }
      void OnCell(std::nullptr_t) { out = nullptr; }
      void OnCell(uint32_t v) { out = int64_t{v}; }
      void OnCell(int32_t v) { out = int64_t{v}; }
      Value out;
    } cell;
    df_->GetCell(row, col, cell);
    switch (rng_() % 8) {
      case 0:
        // Between two integers, or two doubles.
        if (auto* i = std::get_if<int64_t>(&cell.out)) {
          return static_cast<double>(*i) + 0.5;
        }
        if (auto* d = std::get_if<double>(&cell.out)) {
          return *d + 0.25;
        }
        return std::string("s00000x");
      case 1:
        // The wrong type.
        return std::holds_alternative<std::string>(cell.out)
                   ? Value(int64_t{3})
                   : Value(std::string("s00001"));
      case 2:
        // Out of range either way.
        return rng_() % 2 ? Value(int64_t{-(int64_t{1} << 40)})
                          : Value(int64_t{1} << 40);
      case 3:
        if (auto* i = std::get_if<int64_t>(&cell.out)) {
          return *i + 1;
        }
        return cell.out;
      default:
        return cell.out;
    }
  }

  // Lowers a filter-only logical plan to a scan and a Filter, reading the
  // scan in `direction`. An index is only read forwards.
  struct ExecPlan {
    const Source* scan = nullptr;
    const Pipeline* pipeline = nullptr;
    std::vector<std::optional<ParamCaster<Values>>> casters;
    bool uses_index = false;
  };
  // Params are cast for the type a column is read as: an id is a Uint32.
  static StorageType ReadAs(StorageType type) {
    return type.Is<Id>() ? StorageType{Uint32{}} : type;
  }

  base::StatusOr<dataframe::LogicalPlan> PlanLogical(
      std::vector<dataframe::FilterSpec>* specs) {
    std::vector<std::shared_ptr<dataframe::Column>> columns;
    for (uint32_t i = 0; i < df_->column_names().size(); ++i) {
      columns.push_back(
          std::const_pointer_cast<dataframe::Column>(df_->shared_column(i)));
    }
    return dataframe::LogicalPlanner::Plan(df_->row_count(), columns,
                                           df_->indexes(), *specs, {}, {}, {},
                                           uint64_t{1} << kMaybe);
  }

  // Reference plan: a DataframeScan and a Filter testing every row, with no
  // sorted or index search.
  ExecPlan BuildReferenceScan(base::Span<const dataframe::FilterSpec> specs) {
    FlexVector<const dataframe::Column*> columns;
    FlexVector<uint32_t> sparse;
    for (uint32_t i = 0; i < df_->column_names().size(); ++i) {
      columns.push_back(&df_->column(i));
      if (!df_->column(i).null_storage.nullability().Is<NonNull>()) {
        sparse.push_back(i);
      }
    }
    ExecPlan out;
    out.casters.resize(specs.size());
    FlexVector<Filter::Condition> conditions;
    for (uint32_t i = 0; i < specs.size(); ++i) {
      const auto& s = specs[i];
      if (!s.op.IsAnyOf<NullOp>()) {
        out.casters[i] =
            GetParamCaster<Values>(ReadAs(df_->column_type(s.col)), s.op);
      }
      conditions.push_back({s.col, s.op, i});
    }
    out.scan = arena_.New<DataframeScan>(std::move(columns), df_->row_count(),
                                         ReadDirection::kForwards);
    FlexVector<Pipeline::Step> steps;
    if (!sparse.empty()) {
      steps.push_back(arena_.New<Expand>(std::move(sparse)));
    }
    if (!conditions.empty()) {
      steps.push_back(arena_.New<Filter>(std::move(conditions), &pool_,
                                         std::vector<ExprProgram>()));
    }
    out.pipeline = arena_.New<Pipeline>(*out.scan, std::move(steps));
    return out;
  }

  // The ids of the rows `specs`, comparing with `values` by source index,
  // keep when every row is tested.
  std::vector<uint32_t> RunReference(
      base::Span<const dataframe::FilterSpec> specs,
      base::Span<const Value> values) {
    ExecPlan reference = BuildReferenceScan(specs);
    Values fetcher;
    fetcher.values = values;
    std::vector<ParamValue> cast(values.size());
    for (uint32_t i = 0; i < values.size(); ++i) {
      if (reference.casters[i]) {
        (*reference.casters[i])(fetcher, i, pool_, &cast[i]);
      }
    }
    RowCursor cursor(*reference.pipeline);
    std::vector<uint32_t> rows;
    for (bool ok = cursor.Open(base::Span<const ParamValue>(
             cast.data(), cast.data() + cast.size()));
         ok; ok = cursor.Next()) {
      rows.push_back(cursor.Value<uint32_t>(kId));
    }
    PERFETTO_CHECK(cursor.status().ok());
    return rows;
  }

  std::optional<ExecPlan> Lower(const dataframe::LogicalPlan& plan,
                                ReadDirection direction) {
    FlexVector<const dataframe::Column*> columns;
    for (uint32_t i = 0; i < df_->column_names().size(); ++i) {
      columns.push_back(&df_->column(i));
    }
    ExecPlan out;
    out.casters.resize(plan.filter_value_count);
    FlexVector<SortedScan::Search> searches;
    FlexVector<Filter::Condition> conditions;
    FlexVector<IndexScan::Equality> equalities;
    const dataframe::Index* index = nullptr;
    bool empty = false;
    for (const auto& op : plan.ops) {
      if (const auto* f = std::get_if<dataframe::logical::Filter>(&op)) {
        if (!f->op.IsAnyOf<NonStringOp>() && !f->op.IsAnyOf<NullOp>()) {
          return std::nullopt;
        }
        if (f->value_index && !f->op.IsAnyOf<NullOp>()) {
          out.casters[*f->value_index] =
              GetParamCaster<Values>(ReadAs(f->storage), f->op);
        }
        using K = SortedScan::Search::Kind;
        std::optional<K> kind;
        switch (f->strategy.index()) {
          case base::variant_index<dataframe::logical::FilterStrategy,
                                   dataframe::logical::BinarySearch>():
            kind = K::kBinarySearch;
            ++binary_searches_;
            break;
          case base::variant_index<dataframe::logical::FilterStrategy,
                                   dataframe::logical::SetIdSortedSearch>():
            kind = K::kSetIdEq;
            ++setid_searches_;
            break;
          case base::variant_index<dataframe::logical::FilterStrategy,
                                   dataframe::logical::SmallValueLookup>():
            kind = K::kSmallValueEq;
            ++small_value_searches_;
            break;
          default:
            break;
        }
        if (kind) {
          searches.push_back(
              {&df_->column(f->col), *kind, f->op, *f->value_index});
        } else {
          conditions.push_back({f->col, f->op, f->value_index.value_or(0)});
        }
      } else if (const auto* idx =
                     std::get_if<dataframe::logical::IndexFilter>(&op)) {
        for (const auto& p : idx->predicates) {
          if (!p.op.Is<Eq>()) {
            return std::nullopt;
          }
          out.casters[*p.value_index] =
              GetParamCaster<Values>(ReadAs(p.storage), p.op);
          equalities.push_back({&df_->column(p.col), *p.value_index});
        }
        index = &df_->indexes()[idx->index];
      } else if (std::holds_alternative<dataframe::logical::Empty>(op)) {
        empty = true;
      } else if (!std::holds_alternative<dataframe::logical::Scan>(op) &&
                 !std::holds_alternative<dataframe::logical::Output>(op)) {
        return std::nullopt;
      }
    }
    uint32_t rows = empty ? 0 : df_->row_count();
    if (empty) {
      // Provably empty, whatever else the plan does.
      out.scan = arena_.New<DataframeScan>(std::move(columns), 0u, direction);
    } else if (index) {
      if (direction == ReadDirection::kBackwards) {
        return std::nullopt;
      }
      // Searches of sorted columns cut the index's rows to their range.
      out.scan = arena_.New<IndexScan>(std::move(columns), *index,
                                       std::move(equalities),
                                       std::move(searches), &pool_);
      out.uses_index = true;
      ++index_scans_;
    } else if (searches.empty()) {
      out.scan = arena_.New<DataframeScan>(std::move(columns), rows, direction);
    } else {
      out.scan = arena_.New<SortedScan>(std::move(columns), rows,
                                        std::move(searches), &pool_, direction);
      ++sorted_scans_;
    }
    FlexVector<Pipeline::Step> steps;
    // A scan lends nullable columns sparse; lay them out before anything
    // reads them, as lowering would.
    FlexVector<uint32_t> sparse;
    for (uint32_t i = 0; i < df_->column_names().size(); ++i) {
      if (!df_->column(i).null_storage.nullability().Is<NonNull>()) {
        sparse.push_back(i);
      }
    }
    if (!sparse.empty()) {
      steps.push_back(arena_.New<Expand>(std::move(sparse)));
    }
    if (!conditions.empty()) {
      steps.push_back(arena_.New<Filter>(std::move(conditions), &pool_,
                                         std::vector<ExprProgram>()));
    }
    out.pipeline = arena_.New<Pipeline>(*out.scan, std::move(steps));
    return out;
  }

  // Owns the scans and pipelines, so is declared first.
  ObjectArena arena_;
  StringPool pool_;
  std::minstd_rand rng_{42};
  std::unique_ptr<dataframe::Dataframe> df_;
  // What each row of column kMaybe holds.
  std::vector<std::optional<int64_t>> maybe_;
  uint32_t binary_searches_ = 0;
  uint32_t setid_searches_ = 0;
  uint32_t small_value_searches_ = 0;
  uint32_t sorted_scans_ = 0;
  uint32_t index_scans_ = 0;
};

TEST_F(SearchScansDiffTest, FindsWhatLinearScanFinds) {
  const std::vector<Op> kOps = {Eq{}, Ne{}, Lt{},     Le{},
                                Gt{}, Ge{}, IsNull{}, IsNotNull{}};
  uint32_t compared = 0;
  uint32_t found = 0;
  uint32_t compared_backwards = 0;
  for (uint32_t table = 0; table < 8; ++table) {
    // Small tables, and tables spanning several batches.
    Build(table % 2 ? 1 + rng_() % 50 : kMaxBatchRows * 2 + rng_() % 3000);
    for (uint32_t query = 0; query < 250; ++query) {
      std::vector<dataframe::FilterSpec> specs;
      std::vector<std::pair<uint32_t, Op>> shape;
      uint32_t filters = 1 + rng_() % 3;
      for (uint32_t i = 0; i < filters; ++i) {
        // Favour the sorted and indexed columns: they are what is searched.
        static constexpr uint32_t kSorted[] = {kTs,  kSet,  kSmall, kNeg,
                                               kDbl, kName, kId};
        static constexpr uint32_t kIndexed[] = {kDur, kMaybe, kTag};
        uint32_t col;
        switch (rng_() % 4) {
          case 0:
          case 1:
            col = kSorted[rng_() % 7];
            break;
          case 2:
            col = kIndexed[rng_() % 3];
            break;
          default:
            col = static_cast<uint32_t>(rng_() % 10);
            break;
        }
        Op op = kOps[rng_() % (rng_() % 4 ? 6 : kOps.size())];
        specs.push_back({col, i, op, std::nullopt});
        shape.emplace_back(col, op);
      }
      std::vector<dataframe::FilterSpec> planned = specs;
      auto logical = PlanLogical(&planned);
      ASSERT_TRUE(logical.ok());
      std::optional<ExecPlan> exec = Lower(*logical, ReadDirection::kForwards);
      if (!exec) {
        continue;
      }
      // Reuse one cursor across runs, as a query does.
      RowCursor cursor(*exec->pipeline);
      // Read backwards, the same rows come out in reverse.
      std::optional<ExecPlan> backwards =
          Lower(*logical, ReadDirection::kBackwards);
      std::unique_ptr<RowCursor> backwards_cursor;
      if (backwards) {
        backwards_cursor = std::make_unique<RowCursor>(*backwards->pipeline);
      }
      for (uint32_t run = 0; run < 3; ++run) {
        std::vector<Value> by_source;
        for (const auto& [col, op] : shape) {
          by_source.push_back(RandomValue(col));
        }
        std::vector<uint32_t> expected = RunReference(specs, by_source);
        // The planner numbers the values in the order it applies them.
        std::vector<Value> slots(logical->filter_value_count);
        for (const auto& spec : planned) {
          if (spec.value_index) {
            slots[*spec.value_index] = by_source[spec.source_index];
          }
        }

        Values fetcher;
        fetcher.values = slots;
        std::vector<ParamValue> cast(slots.size());
        for (uint32_t i = 0; i < slots.size(); ++i) {
          if (exec->casters[i]) {
            (*exec->casters[i])(fetcher, i, pool_, &cast[i]);
          }
        }
        // Whoever casts values can move them afterwards, as lowering does.
        std::vector<ParamValue> moved;
        for (ParamValue& value : cast) {
          moved.push_back(std::move(value));
        }
        std::vector<uint32_t> actual;
        for (bool ok = cursor.Open(base::Span<const ParamValue>(
                 moved.data(), moved.data() + moved.size()));
             ok; ok = cursor.Next()) {
          uint32_t row = cursor.Value<uint32_t>(kId);
          actual.push_back(row);
          // Sparse columns must read their own row's value.
          std::optional<int64_t> maybe;
          if (cursor.batch().IsValid(kMaybe, cursor.row())) {
            maybe = cursor.Value<int64_t>(kMaybe);
          }
          ASSERT_EQ(maybe, maybe_[row]) << row;
        }
        ASSERT_TRUE(cursor.status().ok());
        if (exec->uses_index) {
          // IndexScan returns rows in index order rather than row-id order.
          std::sort(actual.begin(), actual.end());
        }
        ASSERT_EQ(actual, expected) << logical->ToString();
        ++compared;
        found += !expected.empty();
        if (!backwards_cursor) {
          continue;
        }
        std::vector<uint32_t> reversed;
        for (bool ok = backwards_cursor->Open(base::Span<const ParamValue>(
                 moved.data(), moved.data() + moved.size()));
             ok; ok = backwards_cursor->Next()) {
          reversed.push_back(backwards_cursor->Value<uint32_t>(kId));
        }
        ASSERT_TRUE(backwards_cursor->status().ok());
        std::reverse(reversed.begin(), reversed.end());
        ASSERT_EQ(reversed, expected) << "backwards " << logical->ToString();
        ++compared_backwards;
      }
    }
  }
  // Check the comparison was meaningful.
  EXPECT_GT(found, compared / 4);
  EXPECT_GT(compared_backwards, compared / 2);
  EXPECT_GT(binary_searches_, 0u);
  EXPECT_GT(setid_searches_, 0u);
  EXPECT_GT(small_value_searches_, 0u);
  EXPECT_GT(sorted_scans_, 0u);
  EXPECT_GT(index_scans_, 0u);
}

// An index scan whose sorted searches can't cut its entries copies the rows
// into its state, which is gone once its run ends. A breaker reading its
// batches after that must still see the right ids.
TEST_F(SearchScansDiffTest, IndexScanBatchesOutliveItsRun) {
  ObjectArena arena;
  // Enough rows of one tag that the copy is freed, not cleared, at run end.
  Build(500000);
  std::vector<const dataframe::Column*> columns;
  for (uint32_t i = 0; i < df_->column_names().size(); ++i) {
    columns.push_back(&df_->column(i));
  }
  // The {tag, dur} index, searched by tag alone.
  const dataframe::Index& index = df_->indexes()[2];
  ASSERT_EQ(index.columns().size(), 2u);
  ASSERT_EQ(index.columns()[0], kTag);
  IndexScan scan(
      FlexVector<const dataframe::Column*>::CopyOf(columns), index,
      {{&df_->column(kTag), 0}},
      {{&df_->column(kTs), SortedScan::Search::Kind::kBinarySearch, Ge{}, 1}},
      &pool_);
  test::AfterBreaker run(scan, {}, arena.New<Sort>(SortSpec{{{kId, true}}}));

  std::vector<Value> slots = {std::string("t0"), int64_t{0}};
  Values fetcher;
  fetcher.values = slots;
  std::vector<ParamValue> params(2);
  GetParamCaster<Values>(StorageType{String{}}, Eq{})(fetcher, 0, pool_,
                                                      &params[0]);
  GetParamCaster<Values>(StorageType{Int64{}}, Ge{})(fetcher, 1, pool_,
                                                     &params[1]);
  run.context().SetParams(base::Span<const ParamValue>(
      params.data(), params.data() + params.size()));

  dataframe::FilterSpec spec{kTag, 0, Eq{}, std::nullopt};
  std::vector<uint32_t> expected =
      RunReference(base::Span<const dataframe::FilterSpec>(&spec, &spec + 1),
                   base::MakeSpan(slots).subspan(0, 1));
  ASSERT_GT(expected.size() * sizeof(uint32_t), kRunKeptBytes);
  std::sort(expected.rbegin(), expected.rend());
  std::vector<uint32_t> actual;
  base::Status status = run.Drain([&](const RowBatch& batch) {
    for (uint32_t id : test::ReadColumn<uint32_t>(batch, kId)) {
      actual.push_back(id);
    }
  });
  ASSERT_TRUE(status.ok()) << status.message();
  ASSERT_EQ(actual, expected);
}

// An IN searched through an index, alone or after an equality, and with a
// sorted search cutting its rows or not, keeps the rows a Filter testing every
// row keeps. Short lists are searched value by value, long ones tested row by
// row.
TEST_F(SearchScansDiffTest, IndexScanFindsInLists) {
  Build(kMaxBatchRows * 2 + 1000);
  std::vector<const dataframe::Column*> columns;
  std::vector<uint32_t> sparse;
  for (uint32_t i = 0; i < df_->column_names().size(); ++i) {
    columns.push_back(&df_->column(i));
    if (!df_->column(i).null_storage.nullability().Is<NonNull>()) {
      sparse.push_back(i);
    }
  }
  // The sorted ids of the rows `scan`, followed by `conditions`, keeps.
  auto ids = [&](const Source& scan, FlexVector<Filter::Condition> conditions,
                 base::Span<const ParamValue> params) {
    FlexVector<Pipeline::Step> steps;
    steps.push_back(arena_.New<Expand>(FlexVector<uint32_t>::CopyOf(sparse)));
    if (!conditions.empty()) {
      steps.push_back(arena_.New<Filter>(std::move(conditions), &pool_,
                                         std::vector<ExprProgram>()));
    }
    RowCursor cursor(*arena_.New<Pipeline>(scan, std::move(steps)));
    std::vector<uint32_t> out;
    for (bool ok = cursor.Open(params); ok; ok = cursor.Next()) {
      out.push_back(cursor.Value<uint32_t>(kId));
    }
    PERFETTO_CHECK(cursor.status().ok());
    std::sort(out.begin(), out.end());
    return out;
  };
  uint32_t compared = 0;
  uint32_t found = 0;
  for (uint32_t size : {3u, 200u}) {
    for (const dataframe::Index& index : df_->indexes()) {
      for (bool after_eq : {false, true}) {
        if (after_eq && index.columns().size() < 2) {
          continue;
        }
        for (bool cut : {false, true}) {
          uint32_t first = index.columns()[0];
          uint32_t in_col = index.columns()[after_eq ? 1 : 0];
          std::vector<Value> eq = {RandomValue(first)};
          std::vector<Value> list;
          for (uint32_t v = 0; v < size; ++v) {
            list.push_back(RandomValue(in_col));
          }
          std::vector<Value> ge = {RandomValue(kTs)};
          std::vector<ParamValue> params(3);
          Values fetcher;
          fetcher.values = eq;
          GetParamCaster<Values>(ReadAs(df_->column_type(first)), Eq{})(
              fetcher, 0, pool_, &params[0]);
          ListValues lists;
          lists.list = list;
          GetParamListCaster<ListValues>(ReadAs(df_->column_type(in_col)))(
              lists, 1, pool_, &params[1]);
          fetcher.values = ge;
          GetParamCaster<Values>(StorageType{Int64{}}, Ge{})(fetcher, 0, pool_,
                                                             &params[2]);
          base::Span<const ParamValue> p(params.data(),
                                         params.data() + params.size());

          FlexVector<IndexScan::Equality> equalities;
          FlexVector<Filter::Condition> conditions;
          if (after_eq) {
            equalities.push_back({&df_->column(first), 0, false});
            conditions.push_back({first, Eq{}, 0});
          }
          equalities.push_back({&df_->column(in_col), 1, true});
          conditions.push_back({in_col, In{}, 1});
          FlexVector<SortedScan::Search> searches;
          if (cut) {
            searches.push_back({&df_->column(kTs),
                                SortedScan::Search::Kind::kBinarySearch, Ge{},
                                2});
            conditions.push_back({kTs, Ge{}, 2});
          }
          const auto* scan = arena_.New<IndexScan>(
              FlexVector<const dataframe::Column*>::CopyOf(columns), index,
              std::move(equalities), std::move(searches), &pool_);
          const auto* all = arena_.New<DataframeScan>(
              FlexVector<const dataframe::Column*>::CopyOf(columns),
              df_->row_count(), ReadDirection::kForwards);
          std::vector<uint32_t> expected = ids(*all, std::move(conditions), p);
          ASSERT_EQ(ids(*scan, {}, p), expected)
              << "size " << size << " index on " << first << " after_eq "
              << after_eq << " cut " << cut;
          ++compared;
          found += !expected.empty();
        }
      }
    }
  }
  EXPECT_GT(found, compared / 4);
}

}  // namespace
}  // namespace perfetto::trace_processor::core::exec
