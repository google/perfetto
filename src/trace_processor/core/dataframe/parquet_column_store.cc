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

#include "src/trace_processor/core/dataframe/parquet_column_store.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "perfetto/base/endian.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/ext/base/string_view.h"
#include "perfetto/trace_processor/io.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/column_store.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/parquet_codec.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/util/decompressor.h"

namespace perfetto::trace_processor::core::dataframe {
namespace {

namespace pq = parquet_internal;

// Scratch buffers and Zstd decompressor shared across all columns of one
// single-threaded Parquet table, avoiding per-column ZSTD_DCtx overhead.
struct DecoderScratch {
  std::unique_ptr<util::Decompressor> decomp;
  std::vector<uint8_t> raw_buf;
  std::vector<uint8_t> page_buf;
  std::vector<uint32_t> idx_buf;
  std::vector<StringPool::Id> dict_buf;

  util::Decompressor* EnsureDecompressor() {
    if (!decomp) {
      decomp = util::CreateDecompressor(util::CompressionType::kZstd);
    }
    return decomp.get();
  }
};

// Single-threaded lazy ColumnStore backed by Parquet row groups read on demand
// from an io::RandomAccessReader with a bounded in-memory L1 cache.
class ParquetColumnStore final : public ColumnStore {
 public:
  static constexpr uint32_t kL1Slots = 4;

  struct RgChunk {
    uint64_t file_offset = 0;
    uint32_t comp_size = 0;
  };

  ParquetColumnStore(std::shared_ptr<io::RandomAccessReader> reader,
                     std::shared_ptr<DecoderScratch> scratch,
                     uint64_t base_offset,
                     uint32_t total_rows,
                     StringPool* pool,
                     StorageType type,
                     bool nullable,
                     FlexVector<RgChunk> rgs,
                     FlexVector<uint64_t> chunk_firsts,
                     ParquetErrorFn on_read_error)
      : reader_(std::move(reader)),
        scratch_(std::move(scratch)),
        base_offset_(base_offset),
        total_rows_(total_rows),
        pool_(pool),
        type_(type),
        elem_size_(StorageWidth(type)),
        nullable_(nullable),
        rgs_(std::move(rgs)),
        chunk_firsts_(std::move(chunk_firsts)),
        on_read_error_(std::move(on_read_error)) {}

  ColumnChunkRef ReadChunk(uint32_t chunk,
                           uint32_t offset,
                           uint32_t count,
                           void* scratch_values,
                           ChunkBits* scratch_validity) const override {
    uint32_t rg = chunk / pq::kRowGroupChunks;
    uint32_t sub = chunk % pq::kRowGroupChunks;
    const L1Slot& slot = GetOrLoadRowGroup(rg);
    if (nullable_) {
      *scratch_validity = (slot.valid && sub < slot.validity.size())
                              ? slot.validity[sub]
                              : ChunkBits{};
    }
    if (count > 0) {
      size_t dst_off = static_cast<size_t>(offset) * elem_size_;
      size_t bytes = static_cast<size_t>(count) * elem_size_;
      if (slot.valid) {
        size_t src_off =
            static_cast<size_t>((sub << kChunkBits) + offset) * elem_size_;
        memcpy(static_cast<uint8_t*>(scratch_values) + dst_off,
               slot.decoded.data() + src_off, bytes);
      } else {
        memset(static_cast<uint8_t*>(scratch_values) + dst_off, 0, bytes);
      }
    }
    return ColumnChunkRef{
        scratch_values, nullable_ ? scratch_validity : nullptr, offset, false};
  }

  uint32_t ReadNonNull32(uint32_t row) const override {
    return ReadCell<uint32_t>(row).value_or(0);
  }
  uint64_t ReadNonNull64(uint32_t row) const override {
    return ReadCell<uint64_t>(row).value_or(0);
  }
  std::optional<uint32_t> ReadNullable32(uint32_t row) const override {
    return ReadCell<uint32_t>(row);
  }
  std::optional<uint64_t> ReadNullable64(uint32_t row) const override {
    return ReadCell<uint64_t>(row);
  }

  bool ChunkFirstValue(uint32_t chunk, void* dst) const override {
    if (chunk >= chunk_firsts_.size()) {
      return false;
    }
    uint64_t v = chunk_firsts_[chunk];
    if (elem_size_ == 4u) {
      auto v32 = static_cast<uint32_t>(v);
      memcpy(dst, &v32, 4u);
    } else {
      memcpy(dst, &v, 8u);
    }
    return true;
  }

 private:
  struct L1Slot {
    uint32_t rg = 0;
    bool valid = false;
    std::vector<uint8_t> decoded;
    std::vector<ChunkBits> validity;
  };

  template <typename T>
  std::optional<T> ReadCell(uint32_t row) const {
    const L1Slot& slot = GetOrLoadRowGroup(row / pq::kRowGroupRows);
    if (!slot.valid) {
      return std::nullopt;
    }
    uint32_t off = row % pq::kRowGroupRows;
    if (nullable_ &&
        !slot.validity[off >> kChunkBits].is_set(off & kChunkMask)) {
      return std::nullopt;
    }
    T out = 0;
    memcpy(&out, slot.decoded.data() + static_cast<size_t>(off) * sizeof(T),
           sizeof(T));
    return out;
  }

  base::Status LoadRowGroup(uint32_t rg, L1Slot* slot) const {
    const RgChunk& desc = rgs_[rg];
    uint32_t rg_rows =
        std::min(pq::kRowGroupRows, total_rows_ - rg * pq::kRowGroupRows);
    DecoderScratch& s = *scratch_;
    s.raw_buf.resize(desc.comp_size);
    RETURN_IF_ERROR(reader_->ReadExact(base_offset_ + desc.file_offset,
                                       s.raw_buf.data(), desc.comp_size));
    util::Decompressor* decomp = s.EnsureDecompressor();
    if (!decomp) {
      return base::ErrStatus("parquet: zstd decompression is not enabled");
    }

    size_t pos = 0;
    s.dict_buf.clear();
    if (type_.Is<String>()) {
      uint32_t n = 0;
      if (!pq::ReadPage(decomp, s.raw_buf.data(), s.raw_buf.size(), &pos,
                        &s.page_buf, &n)) {
        return base::ErrStatus("parquet: malformed dictionary page");
      }
      s.dict_buf.reserve(
          std::min<uint32_t>(n, static_cast<uint32_t>(s.page_buf.size() / 4)));
      size_t dp = 0;
      for (uint32_t i = 0; i < n; ++i) {
        if (dp + 4 > s.page_buf.size()) {
          return base::ErrStatus("parquet: truncated dictionary string");
        }
        uint32_t slen = base::LoadLE<uint32_t>(s.page_buf.data() + dp);
        dp += 4;
        if (slen > s.page_buf.size() - dp) {
          return base::ErrStatus("parquet: truncated dictionary bytes");
        }
        s.dict_buf.push_back(pool_->InternString(base::StringView(
            reinterpret_cast<const char*>(s.page_buf.data() + dp), slen)));
        dp += slen;
      }
    }
    if (!pq::ReadPage(decomp, s.raw_buf.data(), s.raw_buf.size(), &pos,
                      &s.page_buf, nullptr)) {
      return base::ErrStatus("parquet: malformed data page");
    }

    size_t pp = 0;
    uint32_t non_null = rg_rows;
    if (nullable_) {
      if (s.page_buf.size() < 4) {
        return base::ErrStatus("parquet: truncated def levels length");
      }
      uint32_t def_len = base::LoadLE<uint32_t>(s.page_buf.data());
      pp = 4;
      if (def_len > s.page_buf.size() - pp ||
          !pq::DecodeDefLevels(s.page_buf.data() + pp, def_len, rg_rows,
                               &slot->validity, &non_null)) {
        return base::ErrStatus("parquet: malformed def levels");
      }
      pp += def_len;
    } else {
      slot->validity.clear();
    }

    slot->decoded.resize(static_cast<size_t>(rg_rows) * elem_size_);
    const uint8_t* vals = s.page_buf.data() + pp;
    size_t vals_len = s.page_buf.size() - pp;
    if (type_.Is<String>()) {
      auto* sdst = reinterpret_cast<StringPool::Id*>(slot->decoded.data());
      if (nullable_) {
        std::fill(sdst, sdst + rg_rows, StringPool::Id::Null());
      }
      if (!pq::DecodeDictIndices(vals, vals_len, non_null, &s.idx_buf)) {
        return base::ErrStatus("parquet: malformed dictionary indices");
      }
      uint32_t vi = 0;
      for (uint32_t i = 0; i < rg_rows; ++i) {
        if (!nullable_ ||
            slot->validity[i >> kChunkBits].is_set(i & kChunkMask)) {
          uint32_t idx = s.idx_buf[vi++];
          if (idx >= s.dict_buf.size()) {
            return base::ErrStatus("parquet: dictionary index out of range");
          }
          sdst[i] = s.dict_buf[idx];
        }
      }
    } else {
      size_t needed = static_cast<size_t>(non_null) * elem_size_;
      if (needed > vals_len) {
        return base::ErrStatus("parquet: truncated values page");
      }
      if (!nullable_) {
        memcpy(slot->decoded.data(), vals, needed);
      } else {
        uint8_t* ddst = slot->decoded.data();
        memset(ddst, 0, slot->decoded.size());
        uint32_t vi = 0;
        for (uint32_t i = 0; i < rg_rows; ++i) {
          if (slot->validity[i >> kChunkBits].is_set(i & kChunkMask)) {
            memcpy(ddst + static_cast<size_t>(i) * elem_size_,
                   vals + static_cast<size_t>(vi++) * elem_size_, elem_size_);
          }
        }
      }
    }
    slot->valid = true;
    return base::OkStatus();
  }

  const L1Slot& GetOrLoadRowGroup(uint32_t rg) const {
    L1Slot& slot = l1_[rg & (kL1Slots - 1)];
    if (slot.valid && slot.rg == rg) {
      return slot;
    }
    slot.valid = false;
    slot.rg = rg;
    if (base::Status st = LoadRowGroup(rg, &slot); !st.ok() && on_read_error_) {
      on_read_error_(std::move(st));
    }
    return slot;
  }

  std::shared_ptr<io::RandomAccessReader> reader_;
  std::shared_ptr<DecoderScratch> scratch_;
  uint64_t base_offset_;
  uint32_t total_rows_;
  StringPool* pool_;
  StorageType type_;
  uint32_t elem_size_;
  bool nullable_;
  FlexVector<RgChunk> rgs_;
  FlexVector<uint64_t> chunk_firsts_;
  ParquetErrorFn on_read_error_;
  mutable L1Slot l1_[kL1Slots];
};

}  // namespace

base::StatusOr<Dataframe> OpenParquetDataframe(
    std::shared_ptr<io::RandomAccessReader> reader,
    uint64_t base_offset,
    uint64_t file_size,
    StringPool* pool,
    const DataframeSpec& spec,
    ParquetErrorFn on_read_error) {
  if (!reader) {
    return base::ErrStatus("parquet: reader is null");
  }
  if (!util::IsZstdSupported()) {
    return base::ErrStatus("parquet: zstd decompression is not enabled");
  }
  pq::ParquetFileMeta meta;
  RETURN_IF_ERROR(
      pq::ReadParquetFooter(reader.get(), base_offset, file_size, &meta));

  uint32_t rows = meta.num_rows;
  auto num_rgs = static_cast<uint32_t>(meta.row_groups.size());
  uint32_t expected_rgs =
      rows == 0 ? 0 : ((rows + pq::kRowGroupRows - 1) / pq::kRowGroupRows);
  if (num_rgs != expected_rgs) {
    return base::ErrStatus("parquet: unexpected row group count %u (want %u)",
                           num_rgs, expected_rgs);
  }
  for (uint32_t rg = 0; rg < num_rgs; ++rg) {
    uint32_t expected_rows =
        std::min(pq::kRowGroupRows, rows - rg * pq::kRowGroupRows);
    if (meta.row_groups[rg].num_rows != expected_rows) {
      return base::ErrStatus("parquet: unexpected row group %u size %u", rg,
                             meta.row_groups[rg].num_rows);
    }
  }
  uint32_t num_chunks = (rows + kChunkMask) >> kChunkBits;

  base::FlatHashMapV2<std::string_view, uint32_t> name_to_pcol;
  for (uint32_t i = 0; i < meta.col_names.size(); ++i) {
    name_to_pcol.Insert(meta.col_names[i], i);
  }

  auto scratch = std::make_shared<DecoderScratch>();
  std::vector<std::unique_ptr<ColumnStore>> stores;
  stores.reserve(spec.column_specs.size());
  for (uint32_t ci = 0; ci < spec.column_specs.size(); ++ci) {
    const ColumnSpec& cspec = spec.column_specs[ci];
    if (cspec.type.Is<Id>()) {
      stores.push_back(MakeChunkedColumnStore(Id{}, NonNull{}));
      continue;
    }
    const uint32_t* pcol_ptr = name_to_pcol.Find(spec.column_names[ci]);
    if (!pcol_ptr) {
      return base::ErrStatus("parquet: column '%s' not found in schema",
                             spec.column_names[ci].c_str());
    }
    uint32_t pcol = *pcol_ptr;

    FlexVector<ParquetColumnStore::RgChunk> rgs;
    rgs.resize(num_rgs);
    for (uint32_t rg = 0; rg < num_rgs; ++rg) {
      if (pcol >= meta.row_groups[rg].columns.size()) {
        return base::ErrStatus("parquet: row group %u missing column %u", rg,
                               pcol);
      }
      const pq::ParquetChunkMeta& cc = meta.row_groups[rg].columns[pcol];
      if (cc.file_offset > file_size ||
          cc.total_comp > file_size - cc.file_offset) {
        return base::ErrStatus("parquet: column chunk out of file bounds");
      }
      rgs[rg] = {cc.file_offset, cc.total_comp};
    }

    FlexVector<uint64_t> chunk_firsts;
    if (const std::string* fv = meta.kv.Find(
            std::string(pq::kKvChunkFirstPrefix) + spec.column_names[ci]);
        fv && fv->size() >= 4) {
      const auto* p = reinterpret_cast<const uint8_t*>(fv->data());
      size_t expected_bytes = static_cast<size_t>(num_chunks) * 8u;
      if (base::LoadLE<uint32_t>(p) == expected_bytes) {
        chunk_firsts.resize(num_chunks);
        if (pq::DecompressZstd(
                scratch->EnsureDecompressor(), p + 4, fv->size() - 4,
                expected_bytes,
                reinterpret_cast<uint8_t*>(chunk_firsts.data()))) {
          if constexpr (!PERFETTO_IS_LITTLE_ENDIAN()) {
            for (uint32_t ch = 0; ch < num_chunks; ++ch) {
              chunk_firsts[ch] = base::LEToHost(chunk_firsts[ch]);
            }
          }
        } else {
          chunk_firsts.clear();
        }
      }
    }

    stores.push_back(std::make_unique<ParquetColumnStore>(
        reader, scratch, base_offset, rows, pool, cspec.type,
        cspec.nullability.Is<Nullable>(), std::move(rgs),
        std::move(chunk_firsts), on_read_error));
  }

  return Dataframe::FromColumnStores(spec, std::move(stores), rows, pool);
}

}  // namespace perfetto::trace_processor::core::dataframe
