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

#include "src/trace_processor/core/parquet/parquet_scannable.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/base/endian.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_view.h"
#include "perfetto/ext/base/variant.h"
#include "perfetto/trace_processor/io.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/duplicate_types.h"
#include "src/trace_processor/core/common/filter_value_cast.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/sort_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/filter.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/core/parquet/parquet_codec.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/object_arena.h"
#include "src/trace_processor/util/decompressor.h"

namespace perfetto::trace_processor::core::parquet {
namespace {

constexpr uint64_t kCoalesceGapBytes = 64u * 1024u;

std::optional<StorageType> InferStorageType(const ParquetSchemaColumn& col) {
  switch (col.physical_type) {
    case kTypeInt32:
      if (col.converted_type == kConvertedUint32) {
        return StorageType{Uint32{}};
      }
      return StorageType{Int32{}};
    case kTypeInt64:
      return StorageType{Int64{}};
    case kTypeDouble:
      return StorageType{Double{}};
    case kTypeByteArray:
      return StorageType{String{}};
    default:
      return std::nullopt;
  }
}

bool CompatiblePhysicalType(StorageType st, const ParquetSchemaColumn& col) {
  if (st.Is<Int32>() || st.Is<Uint32>()) {
    return col.physical_type == kTypeInt32;
  }
  if (st.Is<Int64>()) {
    return col.physical_type == kTypeInt64;
  }
  if (st.Is<Double>()) {
    return col.physical_type == kTypeDouble;
  }
  if (st.Is<String>()) {
    return col.physical_type == kTypeByteArray;
  }
  return false;
}

template <typename T>
bool RangeOverlapsScalar(T lo, T hi, Op op, T val) {
  if (op.Is<Eq>()) {
    return val >= lo && val <= hi;
  }
  if (op.Is<Ge>()) {
    return hi >= val;
  }
  if (op.Is<Gt>()) {
    return hi > val;
  }
  if (op.Is<Le>()) {
    return lo <= val;
  }
  if (op.Is<Lt>()) {
    return lo < val;
  }
  return true;
}

template <typename T>
T DecodeBits(uint64_t bits) {
  T v;
  memcpy(&v, &bits, sizeof(T));
  return v;
}

bool StatsOverlapCondition(StorageType type,
                           const ParquetChunkMeta& cm,
                           uint32_t rg_rows,
                           Op op,
                           const exec::ParamValue& param) {
  using V = filter::CastFilterValueResult::Validity;
  if (param.validity == V::kNoneMatch) {
    return false;
  }
  if (param.validity == V::kAllMatch) {
    return true;
  }
  if (cm.has_null_count && cm.null_count >= rg_rows) {
    return false;
  }
  if (!cm.has_min_max) {
    return true;
  }

  if (op.Is<In>()) {
    const auto& list = param.list();
    if (type.Is<Int32>()) {
      auto lo = DecodeBits<int32_t>(cm.min_bits);
      auto hi = DecodeBits<int32_t>(cm.max_bits);
      const auto& vals =
          base::unchecked_get<FlexVector<int32_t>>(list.value_list);
      for (int32_t v : vals) {
        if (v >= lo && v <= hi) {
          return true;
        }
      }
      return false;
    }
    if (type.Is<Uint32>()) {
      auto lo = DecodeBits<uint32_t>(cm.min_bits);
      auto hi = DecodeBits<uint32_t>(cm.max_bits);
      const auto& vals =
          base::unchecked_get<FlexVector<uint32_t>>(list.value_list);
      for (uint32_t v : vals) {
        if (v >= lo && v <= hi) {
          return true;
        }
      }
      return false;
    }
    if (type.Is<Int64>()) {
      auto lo = DecodeBits<int64_t>(cm.min_bits);
      auto hi = DecodeBits<int64_t>(cm.max_bits);
      const auto& vals =
          base::unchecked_get<FlexVector<int64_t>>(list.value_list);
      for (int64_t v : vals) {
        if (v >= lo && v <= hi) {
          return true;
        }
      }
      return false;
    }
    if (type.Is<Double>()) {
      auto lo = DecodeBits<double>(cm.min_bits);
      auto hi = DecodeBits<double>(cm.max_bits);
      const auto& vals =
          base::unchecked_get<FlexVector<double>>(list.value_list);
      for (double v : vals) {
        if (v >= lo && v <= hi) {
          return true;
        }
      }
      return false;
    }
    return true;
  }

  if (type.Is<Int32>()) {
    auto v = base::unchecked_get<int32_t>(param.value);
    return RangeOverlapsScalar(DecodeBits<int32_t>(cm.min_bits),
                               DecodeBits<int32_t>(cm.max_bits), op, v);
  }
  if (type.Is<Uint32>()) {
    auto v = base::unchecked_get<uint32_t>(param.value);
    return RangeOverlapsScalar(DecodeBits<uint32_t>(cm.min_bits),
                               DecodeBits<uint32_t>(cm.max_bits), op, v);
  }
  if (type.Is<Int64>()) {
    auto v = base::unchecked_get<int64_t>(param.value);
    return RangeOverlapsScalar(DecodeBits<int64_t>(cm.min_bits),
                               DecodeBits<int64_t>(cm.max_bits), op, v);
  }
  if (type.Is<Double>()) {
    auto v = base::unchecked_get<double>(param.value);
    if (std::isnan(v)) {
      return true;
    }
    return RangeOverlapsScalar(DecodeBits<double>(cm.min_bits),
                               DecodeBits<double>(cm.max_bits), op, v);
  }
  return true;
}

bool IdRangeOverlapsInList(uint32_t lo,
                           uint32_t hi_excl,
                           const exec::ParamValue& param) {
  using V = filter::CastFilterValueResult::Validity;
  if (param.validity == V::kNoneMatch) {
    return false;
  }
  if (param.validity == V::kAllMatch) {
    return true;
  }
  const auto& vals =
      base::unchecked_get<FlexVector<filter::CastFilterValueResult::Id>>(
          param.list().value_list);
  for (filter::CastFilterValueResult::Id v : vals) {
    if (v.value >= lo && v.value < hi_excl) {
      return true;
    }
  }
  return false;
}

}  // namespace

class ParquetScannable::ParquetSource final : public exec::Source {
 public:
  static constexpr char kType = 0;
  const void* type() const override;

  ParquetSource(const ParquetScannable* owner,
                std::vector<uint32_t> cols,
                std::vector<uint32_t> phys_cols,
                exec::ReadDirection direction,
                std::vector<exec::BoundSearchCondition> conditions)
      : owner_(owner),
        cols_(std::move(cols)),
        phys_cols_(std::move(phys_cols)),
        direction_(direction),
        conditions_(std::move(conditions)) {}

  exec::OperatorState* MakeState(exec::Context& ctx) const override {
    auto* st = ctx.NewState<State>();
    st->buffers = &ctx.NewForState<FlexVector<exec::ColumnBuffer>>();
    st->buffers->resize(cols_.size());
    st->views = &ctx.NewForState<FlexVector<exec::ColumnView>>();
    st->views->resize(cols_.size());
    return st;
  }

  void Rewind(exec::OperatorState& raw) const override {
    auto& st = raw.Cast<State>();
    st.initialized = false;
  }

  bool GetData(exec::RowBatch& out, exec::OperatorState& raw) const override {
    auto& st = raw.Cast<State>();
    exec::Context& ctx = raw.context();
    if (!st.initialized) {
      InitRun(ctx, &st);
    }
    while (st.rg_pos < st.rg_end) {
      uint32_t rg = direction_.Is<exec::Forwards>()
                        ? st.rg_pos
                        : (st.rg_lo + (st.rg_end - 1 - st.rg_pos));
      uint32_t rg_start = owner_->rg_starts_[rg];
      uint32_t rg_rows = owner_->meta_.row_groups[rg].num_rows;
      uint32_t rg_end = rg_start + rg_rows;

      if (!st.rg_loaded) {
        if (!RowGroupMatches(rg, rg_start, rg_rows, ctx.params())) {
          ++st.rg_pos;
          continue;
        }
        uint32_t slice_lo = std::max(st.row_lo, rg_start) - rg_start;
        uint32_t slice_hi = std::min(st.row_hi, rg_end) - rg_start;
        if (slice_lo >= slice_hi) {
          ++st.rg_pos;
          continue;
        }
        if (!phys_cols_.empty()) {
          base::Status load_st = owner_->EnsureLoaded(
              rg,
              base::Span<const uint32_t>(
                  phys_cols_.data(), phys_cols_.data() + phys_cols_.size()));
          if (!load_st.ok()) {
            ctx.Fail(std::move(load_st));
            return false;
          }
        }
        st.rg_loaded = true;
        st.slice_lo = slice_lo;
        st.slice_hi = slice_hi;
        st.cursor = direction_.Is<exec::Forwards>() ? slice_lo : slice_hi;
      }

      uint32_t chunk_lo = 0;
      uint32_t count = 0;
      if (direction_.Is<exec::Forwards>()) {
        if (st.cursor >= st.slice_hi) {
          st.rg_loaded = false;
          ++st.rg_pos;
          continue;
        }
        uint32_t sub = st.cursor >> kChunkBits;
        uint32_t sub_end = std::min(st.slice_hi, (sub + 1u) << kChunkBits);
        chunk_lo = st.cursor;
        count = sub_end - st.cursor;
        st.cursor = sub_end;
      } else {
        if (st.cursor <= st.slice_lo) {
          st.rg_loaded = false;
          ++st.rg_pos;
          continue;
        }
        uint32_t last = st.cursor - 1u;
        uint32_t sub = last >> kChunkBits;
        uint32_t sub_lo = std::max(st.slice_lo, sub << kChunkBits);
        chunk_lo = sub_lo;
        count = st.cursor - sub_lo;
        st.cursor = sub_lo;
      }

      EmitSlice(rg, rg_start, chunk_lo, count, ctx, &st, out);
      if (direction_.Is<exec::Backwards>()) {
        out.mutable_selection().Reverse();
      }
      return true;
    }
    return false;
  }

 private:
  struct State final : exec::OperatorState {
    explicit State(exec::Context& ctx) : OperatorState(ctx) {}
    FlexVector<exec::ColumnBuffer>* buffers = nullptr;
    FlexVector<exec::ColumnView>* views = nullptr;
    bool initialized = false;
    bool rg_loaded = false;
    uint32_t row_lo = 0;
    uint32_t row_hi = 0;
    uint32_t rg_lo = 0;
    uint32_t rg_pos = 0;
    uint32_t rg_end = 0;
    uint32_t slice_lo = 0;
    uint32_t slice_hi = 0;
    uint32_t cursor = 0;
  };

  void InitRun(exec::Context& ctx, State* st) const {
    st->initialized = true;
    st->rg_loaded = false;
    uint32_t lo = 0;
    uint32_t hi = owner_->meta_.num_rows;
    base::Span<const exec::ParamValue> params = ctx.params();
    using V = filter::CastFilterValueResult::Validity;

    for (const exec::BoundSearchCondition& cond : conditions_) {
      const exec::ParamValue& p = params[cond.param];
      if (p.validity == V::kNoneMatch) {
        lo = hi = 0;
        break;
      }
      if (p.validity == V::kAllMatch) {
        continue;
      }
      const ColumnBinding& binding = owner_->columns_[cond.table_col];
      if (binding.phys_col != kVirtualIdCol || cond.pruning_only) {
        continue;
      }
      uint32_t id =
          base::unchecked_get<filter::CastFilterValueResult::Id>(p.value).value;
      if (cond.op.Is<Eq>()) {
        lo = std::max(lo, id);
        hi = std::min(hi, id < hi ? id + 1u : hi);
      } else if (cond.op.Is<Ge>()) {
        lo = std::max(lo, id);
      } else if (cond.op.Is<Gt>()) {
        lo = id == UINT32_MAX ? hi : std::max(lo, id + 1u);
      } else if (cond.op.Is<Le>()) {
        hi = id < hi ? id + 1u : hi;
      } else if (cond.op.Is<Lt>()) {
        hi = std::min(hi, id);
      }
    }

    st->row_lo = lo;
    st->row_hi = hi;
    if (lo >= hi || owner_->meta_.row_groups.empty()) {
      st->rg_lo = 0;
      st->rg_pos = 0;
      st->rg_end = 0;
      return;
    }

    const auto& starts = owner_->rg_starts_;
    auto it_lo = std::upper_bound(starts.begin(), starts.end(), lo);
    uint32_t rg_lo = it_lo == starts.begin()
                         ? 0u
                         : static_cast<uint32_t>((it_lo - starts.begin()) - 1);
    auto it_hi = std::lower_bound(starts.begin(), starts.end(), hi);
    uint32_t rg_end = static_cast<uint32_t>(it_hi - starts.begin());
    st->rg_lo = rg_lo;
    st->rg_pos = rg_lo;
    st->rg_end = rg_end;
  }

  bool RowGroupMatches(uint32_t rg,
                       uint32_t rg_start,
                       uint32_t rg_rows,
                       base::Span<const exec::ParamValue> params) const {
    const ParquetRgMeta& rgm = owner_->meta_.row_groups[rg];
    for (const exec::BoundSearchCondition& cond : conditions_) {
      if (!cond.pruning_only) {
        continue;
      }
      const ColumnBinding& binding = owner_->columns_[cond.table_col];
      const exec::ParamValue& p = params[cond.param];
      if (binding.phys_col == kVirtualIdCol) {
        if (cond.op.Is<In>() &&
            !IdRangeOverlapsInList(rg_start, rg_start + rg_rows, p)) {
          return false;
        }
        continue;
      }
      if (!StatsOverlapCondition(binding.info.type,
                                 rgm.columns[binding.phys_col], rg_rows,
                                 cond.op, p)) {
        return false;
      }
    }
    return true;
  }

  void EmitSlice(uint32_t rg,
                 uint32_t rg_start,
                 uint32_t chunk_lo,
                 uint32_t count,
                 exec::Context& ctx,
                 State* st,
                 exec::RowBatch& out) const {
    uint32_t sub = chunk_lo >> kChunkBits;
    uint32_t sub_off = chunk_lo & kChunkMask;
    auto& buffers = *st->buffers;
    auto& views = *st->views;

    for (size_t i = 0; i < cols_.size(); ++i) {
      const ColumnBinding& binding = owner_->columns_[cols_[i]];
      if (binding.phys_col == kVirtualIdCol) {
        if (buffers[i].unshared()) {
          buffers[i] = exec::ColumnBuffer();
        }
        views[i] = exec::ColumnView::Sequence(nullptr, rg_start + chunk_lo);
        continue;
      }
      const DecodedColumn* dec = owner_->FindCached(rg, binding.phys_col);
      PERFETTO_DCHECK(dec != nullptr);
      StorageType type = binding.info.type;
      uint32_t width = exec::ValueWidth(type);
      exec::ColumnBuffer& buf = buffers[i];
      if (!buf.unshared()) {
        buf = ctx.TakeBuffer(width);
      }
      exec::ColumnChunk& chunk = buf.chunk();
      memcpy(chunk.storage.data(),
             dec->data.data() + static_cast<size_t>(chunk_lo) * width,
             static_cast<size_t>(count) * width);
      const ChunkBits* valid = nullptr;
      if (!dec->validity.empty()) {
        chunk.validity.ClearAllBits();
        chunk.validity.OrBitsFrom(0, dec->validity[sub], sub_off, count);
        valid = &chunk.validity;
      }
      views[i] =
          exec::ColumnView::Reference(type, chunk.storage.data(), valid, 0);
    }

    out.SetColumns(views.span(), buffers);
    out.SetRowCount(count);
  }

  const ParquetScannable* owner_;
  std::vector<uint32_t> cols_;
  std::vector<uint32_t> phys_cols_;
  exec::ReadDirection direction_;
  std::vector<exec::BoundSearchCondition> conditions_;
};

const void* ParquetScannable::ParquetSource::type() const {
  return &kType;
}

ParquetScannable::ParquetScannable(io::RandomAccessReader* reader,
                                   uint64_t base_offset,
                                   StringPool* pool,
                                   ParquetFileMeta meta,
                                   std::vector<ColumnBinding> columns,
                                   std::vector<uint32_t> rg_starts)
    : reader_(reader),
      base_offset_(base_offset),
      pool_(pool),
      meta_(std::move(meta)),
      columns_(std::move(columns)),
      phys_to_logical_(meta_.schema.size(), kVirtualIdCol),
      rg_starts_(std::move(rg_starts)),
      cache_(kCacheSlots) {
  for (size_t i = 0; i < columns_.size(); ++i) {
    if (columns_[i].phys_col != kVirtualIdCol) {
      phys_to_logical_[columns_[i].phys_col] = static_cast<uint32_t>(i);
    }
  }
  if (util::IsZstdSupported()) {
    decomp_ = util::CreateDecompressor(util::CompressionType::kZstd);
  }
}

ParquetScannable::~ParquetScannable() = default;

base::StatusOr<std::unique_ptr<ParquetScannable>> ParquetScannable::Open(
    io::RandomAccessReader* reader,
    uint64_t base_offset,
    uint64_t file_size,
    StringPool* pool,
    base::Span<const ParquetColumnSpec> spec) {
  ParquetFileMeta meta;
  RETURN_IF_ERROR(ReadParquetFooter(reader, base_offset, file_size, &meta));

  // Validate row groups and compute cumulative row offsets.
  std::vector<uint32_t> rg_starts;
  rg_starts.reserve(meta.row_groups.size());
  uint64_t sum_rows = 0;
  for (const ParquetRgMeta& rg : meta.row_groups) {
    if (rg.columns.size() != meta.schema.size()) {
      return base::ErrStatus(
          "parquet: row group column count mismatch (%zu vs %zu)",
          rg.columns.size(), meta.schema.size());
    }
    for (const ParquetChunkMeta& cm : rg.columns) {
      if (cm.file_offset > file_size ||
          cm.total_comp > file_size - cm.file_offset) {
        return base::ErrStatus("parquet: column chunk exceeds file bounds");
      }
    }
    rg_starts.push_back(static_cast<uint32_t>(sum_rows));
    sum_rows += rg.num_rows;
  }
  if (sum_rows != meta.num_rows) {
    return base::ErrStatus("parquet: row group row count mismatch");
  }

  std::vector<ColumnBinding> columns;
  if (spec.empty()) {
    columns.reserve(meta.schema.size());
    for (size_t p = 0; p < meta.schema.size(); ++p) {
      const ParquetSchemaColumn& sc = meta.schema[p];
      std::optional<StorageType> st = InferStorageType(sc);
      if (!st) {
        return base::ErrStatus("parquet: unsupported physical type %d for %s",
                               sc.physical_type, sc.name.c_str());
      }
      ColumnBinding b;
      b.name = sc.name;
      b.info.type = *st;
      b.info.nullability = sc.repetition_type == kRepOptional
                               ? Nullability{Nullable{}}
                               : Nullability{NonNull{}};
      b.info.sort_state = SortState{Unsorted{}};
      b.info.duplicate_state = DuplicateState{HasDuplicates{}};
      b.info.estimated_distinct = meta.num_rows;
      b.phys_col = static_cast<uint32_t>(p);
      columns.push_back(std::move(b));
    }
  } else {
    base::FlatHashMapV2<std::string_view, uint32_t> by_name;
    for (size_t p = 0; p < meta.schema.size(); ++p) {
      by_name.Insert(meta.schema[p].name, static_cast<uint32_t>(p));
    }
    columns.reserve(spec.size());
    for (const ParquetColumnSpec& cs : spec) {
      ColumnBinding b;
      b.name = cs.name;
      b.info = cs.info;
      if (!cs.info.type.Is<Id>()) {
        uint32_t* found = by_name.Find(cs.name);
        if (!found) {
          return base::ErrStatus("parquet: missing column '%s'",
                                 cs.name.c_str());
        }
        if (!CompatiblePhysicalType(cs.info.type, meta.schema[*found])) {
          return base::ErrStatus("parquet: incompatible type for column '%s'",
                                 cs.name.c_str());
        }
        b.phys_col = *found;
      }
      columns.push_back(std::move(b));
    }
  }

  for (ColumnBinding& b : columns) {
    if (meta.num_rows == 0) {
      b.info.all_null = true;
      continue;
    }
    if (b.phys_col == kVirtualIdCol) {
      b.info.all_null = false;
      continue;
    }
    bool all_null = true;
    bool has_stats = false;
    for (const ParquetRgMeta& rg : meta.row_groups) {
      const ParquetChunkMeta& cm = rg.columns[b.phys_col];
      if (!cm.has_null_count || cm.null_count < rg.num_rows) {
        all_null = false;
      }
      if (cm.has_min_max) {
        has_stats = true;
      }
    }
    b.info.all_null = all_null;
    b.has_stats = has_stats;
  }

  return std::unique_ptr<ParquetScannable>(
      new ParquetScannable(reader, base_offset, pool, std::move(meta),
                           std::move(columns), std::move(rg_starts)));
}

std::optional<exec::SearchPlan> ParquetScannable::PlanSearch(
    base::Span<const exec::SearchCondition> conditions) const {
  if (conditions.empty()) {
    return std::nullopt;
  }
  exec::SearchPlan plan;
  plan.preserves_order = true;
  for (uint32_t i = 0; i < conditions.size(); ++i) {
    const ColumnBinding& b = columns_[conditions[i].table_col];
    Op op = conditions[i].op;
    if (b.phys_col == kVirtualIdCol) {
      if (op.Is<Eq>()) {
        plan.steps.push_back(
            exec::SearchPlan::Step{i, exec::SearchStepKind::kDirect, false});
      } else if (op.Is<Lt>() || op.Is<Le>() || op.Is<Gt>() || op.Is<Ge>()) {
        plan.steps.push_back(exec::SearchPlan::Step{
            i, exec::SearchStepKind::kBinarySearch, false});
      } else if (op.Is<In>()) {
        plan.steps.push_back(
            exec::SearchPlan::Step{i, exec::SearchStepKind::kZoneMap, true});
      }
    } else if (b.has_stats &&
               (b.info.type.Is<Int32>() || b.info.type.Is<Uint32>() ||
                b.info.type.Is<Int64>() || b.info.type.Is<Double>()) &&
               (op.Is<Eq>() || op.Is<Lt>() || op.Is<Le>() || op.Is<Gt>() ||
                op.Is<Ge>() || op.Is<In>())) {
      plan.steps.push_back(
          exec::SearchPlan::Step{i, exec::SearchStepKind::kZoneMap, true});
    }
  }
  if (plan.steps.empty()) {
    return std::nullopt;
  }
  return plan;
}

exec::Source* ParquetScannable::MakeSource(ObjectArena* arena,
                                           const exec::ScanSpec& spec) const {
  std::vector<uint32_t> cols(spec.columns.b, spec.columns.e);
  std::vector<uint32_t> phys_cols;
  for (uint32_t c : cols) {
    uint32_t p = columns_[c].phys_col;
    if (p != kVirtualIdCol &&
        std::find(phys_cols.begin(), phys_cols.end(), p) == phys_cols.end()) {
      phys_cols.push_back(p);
    }
  }
  std::vector<exec::BoundSearchCondition> conds(spec.conditions.b,
                                                spec.conditions.e);
  return arena->New<ParquetSource>(this, std::move(cols), std::move(phys_cols),
                                   spec.direction, std::move(conds));
}

const ParquetScannable::DecodedColumn* ParquetScannable::FindCached(
    uint32_t rg,
    uint32_t phys_col) const {
  for (DecodedColumn& slot : cache_) {
    if (slot.rg == rg && slot.phys_col == phys_col) {
      slot.last_used = ++clock_;
      return &slot;
    }
  }
  return nullptr;
}

base::Status ParquetScannable::EnsureLoaded(
    uint32_t rg,
    base::Span<const uint32_t> phys_cols) const {
  struct Missing {
    uint32_t phys_col;
    uint64_t offset;
    uint32_t len;
  };
  std::vector<Missing> missing;
  const ParquetRgMeta& rgm = meta_.row_groups[rg];
  for (uint32_t p : phys_cols) {
    if (FindCached(rg, p)) {
      continue;
    }
    const ParquetChunkMeta& cm = rgm.columns[p];
    missing.push_back({p, cm.file_offset, cm.total_comp});
  }
  if (missing.empty()) {
    return base::OkStatus();
  }

  std::sort(
      missing.begin(), missing.end(),
      [](const Missing& a, const Missing& b) { return a.offset < b.offset; });

  size_t i = 0;
  while (i < missing.size()) {
    uint64_t span_lo = missing[i].offset;
    uint64_t span_hi = span_lo + missing[i].len;
    size_t j = i + 1;
    while (j < missing.size() &&
           missing[j].offset <= span_hi + kCoalesceGapBytes) {
      span_hi = std::max(span_hi, missing[j].offset + missing[j].len);
      ++j;
    }
    size_t span_len = static_cast<size_t>(span_hi - span_lo);
    raw_buf_.resize(span_len);
    if (span_len > 0) {
      RETURN_IF_ERROR(reader_->ReadExact(base_offset_ + span_lo,
                                         raw_buf_.data(), span_len));
    }

    for (size_t k = i; k < j; ++k) {
      // Pick the least-recently-used slot, never evicting a column needed by
      // this exact row group call.
      DecodedColumn* victim = nullptr;
      for (DecodedColumn& slot : cache_) {
        bool pinned = slot.rg == rg && std::find(phys_cols.b, phys_cols.e,
                                                 slot.phys_col) != phys_cols.e;
        if (pinned) {
          continue;
        }
        if (!victim || slot.last_used < victim->last_used) {
          victim = &slot;
        }
      }
      if (!victim) {
        cache_.emplace_back();
        victim = &cache_.back();
      }
      size_t rel = static_cast<size_t>(missing[k].offset - span_lo);
      RETURN_IF_ERROR(DecodeChunk(rg, missing[k].phys_col,
                                  raw_buf_.data() + rel, missing[k].len,
                                  victim));
      victim->rg = rg;
      victim->phys_col = missing[k].phys_col;
      victim->last_used = ++clock_;
    }
    i = j;
  }
  return base::OkStatus();
}

base::Status ParquetScannable::DecodeChunk(uint32_t rg,
                                           uint32_t phys_col,
                                           const uint8_t* raw,
                                           size_t raw_size,
                                           DecodedColumn* out) const {
  const ParquetRgMeta& rgm = meta_.row_groups[rg];
  const ParquetChunkMeta& cm = rgm.columns[phys_col];
  const ColumnBinding& binding = columns_[phys_to_logical_[phys_col]];
  uint32_t rg_rows = rgm.num_rows;
  StorageType type = binding.info.type;
  bool nullable = binding.info.nullability.Is<Nullable>();
  uint32_t width = exec::ValueWidth(type);

  out->data.assign(static_cast<size_t>(rg_rows) * width, 0);
  out->validity.clear();

  size_t pos = 0;
  if (type.Is<String>()) {
    PERFETTO_DCHECK(pool_ != nullptr);
    uint32_t dict_nvals = 0;
    if (!ReadPage(decomp_.get(), cm.codec, raw, raw_size, &pos, &dict_buf_,
                  &dict_nvals)) {
      return base::ErrStatus("parquet: failed to decode dictionary page");
    }
    dict_ids_buf_.resize(dict_nvals);
    size_t dpos = 0;
    for (uint32_t d = 0; d < dict_nvals; ++d) {
      if (4u > dict_buf_.size() - dpos) {
        return base::ErrStatus("parquet: truncated string dictionary");
      }
      uint32_t slen = base::LoadLE<uint32_t>(dict_buf_.data() + dpos);
      dpos += 4u;
      if (slen > dict_buf_.size() - dpos) {
        return base::ErrStatus("parquet: truncated string entry");
      }
      dict_ids_buf_[d] = pool_->InternString(base::StringView(
          reinterpret_cast<const char*>(dict_buf_.data() + dpos), slen));
      dpos += slen;
    }

    uint32_t data_nvals = 0;
    if (!ReadPage(decomp_.get(), cm.codec, raw, raw_size, &pos, &page_buf_,
                  &data_nvals) ||
        data_nvals != rg_rows) {
      return base::ErrStatus("parquet: failed to decode string data page");
    }
    size_t ppos = 0;
    uint32_t non_null = rg_rows;
    if (nullable) {
      if (4u > page_buf_.size()) {
        return base::ErrStatus("parquet: truncated def levels");
      }
      uint32_t def_len = base::LoadLE<uint32_t>(page_buf_.data());
      ppos = 4u;
      if (def_len > page_buf_.size() - ppos ||
          !DecodeDefLevels(page_buf_.data() + ppos, def_len, rg_rows,
                           &out->validity, &non_null)) {
        return base::ErrStatus("parquet: invalid def levels");
      }
      ppos += def_len;
    }
    if (!DecodeDictIndices(page_buf_.data() + ppos, page_buf_.size() - ppos,
                           non_null, &dict_idx_buf_)) {
      return base::ErrStatus("parquet: invalid dictionary indices");
    }
    auto* dst = reinterpret_cast<StringPool::Id*>(out->data.data());
    if (!nullable) {
      for (uint32_t r = 0; r < rg_rows; ++r) {
        uint32_t idx = dict_idx_buf_[r];
        if (idx >= dict_ids_buf_.size()) {
          return base::ErrStatus("parquet: dictionary index out of range");
        }
        dst[r] = dict_ids_buf_[idx];
      }
    } else {
      uint32_t vi = 0;
      for (uint32_t r = 0; r < rg_rows; ++r) {
        if (out->validity[r >> kChunkBits].is_set(r & kChunkMask)) {
          uint32_t idx = dict_idx_buf_[vi++];
          if (idx >= dict_ids_buf_.size()) {
            return base::ErrStatus("parquet: dictionary index out of range");
          }
          dst[r] = dict_ids_buf_[idx];
        }
      }
    }
    return base::OkStatus();
  }

  // Numeric PLAIN data page.
  uint32_t data_nvals = 0;
  if (!ReadPage(decomp_.get(), cm.codec, raw, raw_size, &pos, &page_buf_,
                &data_nvals) ||
      data_nvals != rg_rows) {
    return base::ErrStatus("parquet: failed to decode data page");
  }
  size_t ppos = 0;
  uint32_t non_null = rg_rows;
  if (nullable) {
    if (4u > page_buf_.size()) {
      return base::ErrStatus("parquet: truncated def levels");
    }
    uint32_t def_len = base::LoadLE<uint32_t>(page_buf_.data());
    ppos = 4u;
    if (def_len > page_buf_.size() - ppos ||
        !DecodeDefLevels(page_buf_.data() + ppos, def_len, rg_rows,
                         &out->validity, &non_null)) {
      return base::ErrStatus("parquet: invalid def levels");
    }
    ppos += def_len;
  }
  size_t needed = static_cast<size_t>(non_null) * width;
  if (needed > page_buf_.size() - ppos) {
    return base::ErrStatus("parquet: truncated PLAIN values");
  }
  const uint8_t* src = page_buf_.data() + ppos;
  if (!nullable || non_null == rg_rows) {
    if (needed > 0) {
      memcpy(out->data.data(), src, needed);
    }
    if (nullable) {
      // All rows present; validity bitmap is unnecessary.
      out->validity.clear();
    }
  } else {
    uint8_t* dst = out->data.data();
    size_t vi = 0;
    for (uint32_t r = 0; r < rg_rows; ++r) {
      if (out->validity[r >> kChunkBits].is_set(r & kChunkMask)) {
        memcpy(dst + static_cast<size_t>(r) * width, src + vi * width, width);
        ++vi;
      }
    }
  }
  return base::OkStatus();
}

}  // namespace perfetto::trace_processor::core::parquet
