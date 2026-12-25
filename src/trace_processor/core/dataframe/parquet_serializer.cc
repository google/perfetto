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

#include "src/trace_processor/core/dataframe/parquet_serializer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/endian.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_macros.h"
#include "src/trace_processor/containers/null_term_string_view.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/sort_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/column_store.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/parquet_codec.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/util/decompressor.h"
#include "src/trace_processor/util/zstd_compressor.h"

namespace perfetto::trace_processor::core::dataframe {
namespace {

namespace pq = parquet_internal;

int32_t ParquetType(StorageType t) {
  if (t.Is<Int64>()) {
    return pq::kTypeInt64;
  }
  if (t.Is<Double>()) {
    return pq::kTypeDouble;
  }
  if (t.Is<String>()) {
    return pq::kTypeByteArray;
  }
  return pq::kTypeInt32;
}

void CopyValidityBits(const ChunkBits* validity,
                      uint32_t sub,
                      uint32_t ch_len,
                      std::vector<uint8_t>* def_bm) {
  if (!validity) {
    return;
  }
  uint32_t byte_off = sub << (kChunkBits - 3);
  uint32_t num_bytes = (ch_len + 7u) >> 3;
  if constexpr (PERFETTO_IS_LITTLE_ENDIAN()) {
    memcpy(def_bm->data() + byte_off, validity, num_bytes);
  } else {
    for (uint32_t i = 0; i < ch_len; ++i) {
      if (validity->is_set(i)) {
        uint32_t r = (sub << kChunkBits) + i;
        (*def_bm)[r >> 3] |= static_cast<uint8_t>(1u << (r & 7u));
      }
    }
  }
}

struct WrittenChunk {
  uint64_t file_offset = 0;
  uint64_t data_page_offset = 0;
  std::optional<uint64_t> dict_page_offset;
  uint32_t total_uncomp = 0;
  uint32_t total_comp = 0;
};

struct WrittenRg {
  uint32_t num_rows = 0;
  uint64_t total_uncomp = 0;
  std::vector<WrittenChunk> chunks;
};

}  // namespace

base::Status SerializeToParquet(const Dataframe& df,
                                const StringPool& pool,
                                std::vector<uint8_t>* out) {
  PERFETTO_CHECK(df.finalized());
  if (!util::IsZstdSupported()) {
    return base::ErrStatus("parquet: zstd compression is not enabled");
  }
  DataframeSpec spec = df.CreateSpec();
  uint32_t rows = df.row_count();
  uint32_t num_rgs =
      rows == 0 ? 0 : ((rows + pq::kRowGroupRows - 1) / pq::kRowGroupRows);
  uint32_t num_chunks = (rows + kChunkMask) >> kChunkBits;

  std::vector<uint32_t> phys_cols;
  for (uint32_t ci = 0; ci < df.column_count(); ++ci) {
    if (!df.column(ci).type.Is<Id>()) {
      phys_cols.push_back(ci);
    }
  }

  size_t base_size = out->size();
  auto file_offset = [&]() -> uint64_t {
    return static_cast<uint64_t>(out->size() - base_size);
  };
  auto append = [&](const uint8_t* data, size_t n) {
    out->insert(out->end(), data, data + n);
  };
  append(pq::kMagic, sizeof(pq::kMagic));

  util::ZstdStreamCompressor compressor(/*level=*/3);
  std::vector<WrittenRg> rgs(num_rgs);
  std::vector<uint8_t> payload;
  std::vector<uint8_t> comp;
  std::vector<uint8_t> def_bm;
  std::vector<uint8_t> dict_buf;
  base::FlatHashMapV2<uint32_t, uint32_t> lmap;
  std::vector<StringPool::Id> ldict;
  std::vector<uint32_t> lidx;
  std::vector<uint64_t> scratch_vals(kChunkSize);
  ChunkBits scratch_valid;

  for (uint32_t rg = 0; rg < num_rgs; ++rg) {
    uint32_t b = rg * pq::kRowGroupRows;
    uint32_t rg_rows = std::min(pq::kRowGroupRows, rows - b);
    uint32_t base_ch = rg * pq::kRowGroupChunks;
    uint32_t rg_chunks = (rg_rows + kChunkMask) >> kChunkBits;
    WrittenRg& wrg = rgs[rg];
    wrg.num_rows = rg_rows;
    wrg.chunks.reserve(phys_cols.size());

    for (uint32_t ci : phys_cols) {
      const Column& col = df.column(ci);
      const ColumnStore& store = *col.store;
      StorageType type = col.type;
      bool nullable = col.nullability.Is<Nullable>();
      uint32_t elem_size = StorageWidth(type);

      WrittenChunk cc;
      cc.file_offset = file_offset();
      payload.clear();
      if (nullable) {
        def_bm.assign((rg_rows + 7u) / 8u, 0);
      }

      auto emit_page = [&](int32_t ptype, uint32_t nvals, int32_t enc,
                           const std::vector<uint8_t>& raw) -> base::Status {
        if (!pq::CompressZstd(&compressor, raw.data(), raw.size(), &comp)) {
          return base::ErrStatus("parquet: zstd compression failed");
        }
        pq::ThriftWriter ph;
        pq::WritePageHeader(&ph, ptype, static_cast<uint32_t>(raw.size()),
                            static_cast<uint32_t>(comp.size()), nvals, enc);
        if (ptype == pq::kPageDictionary) {
          cc.dict_page_offset = file_offset();
        } else {
          cc.data_page_offset = file_offset();
        }
        append(ph.buf().data(), ph.buf().size());
        append(comp.data(), comp.size());
        cc.total_uncomp += static_cast<uint32_t>(ph.buf().size() + raw.size());
        cc.total_comp += static_cast<uint32_t>(ph.buf().size() + comp.size());
        return base::OkStatus();
      };

      if (type.Is<String>()) {
        lmap.Clear();
        ldict.clear();
        lidx.clear();
        for (uint32_t sub = 0; sub < rg_chunks; ++sub) {
          uint32_t ch_len = std::min(kChunkSize, rg_rows - (sub << kChunkBits));
          ColumnChunkRef ref = store.ReadChunk(
              base_ch + sub, 0, ch_len, scratch_vals.data(), &scratch_valid);
          PERFETTO_DCHECK(ref.start == 0);
          if (nullable) {
            CopyValidityBits(ref.validity, sub, ch_len, &def_bm);
            if (!ref.validity) {
              continue;
            }
          }
          const auto* sdata = static_cast<const StringPool::Id*>(ref.data);
          uint32_t sparse_idx = 0;
          for (uint32_t i = 0; i < ch_len; ++i) {
            if (nullable && !ref.validity->is_set(i)) {
              continue;
            }
            StringPool::Id sid = sdata[ref.sparse ? sparse_idx++ : i];
            auto [it, ins] =
                lmap.Insert(sid.raw_id(), static_cast<uint32_t>(ldict.size()));
            if (ins) {
              ldict.push_back(sid);
            }
            lidx.push_back(*it);
          }
        }
        dict_buf.clear();
        for (StringPool::Id sid : ldict) {
          NullTermStringView sv = pool.Get(sid);
          pq::AppendLE(&dict_buf, static_cast<uint32_t>(sv.size()));
          if (sv.size() > 0) {
            const auto* p = reinterpret_cast<const uint8_t*>(sv.data());
            dict_buf.insert(dict_buf.end(), p, p + sv.size());
          }
        }
        RETURN_IF_ERROR(emit_page(pq::kPageDictionary,
                                  static_cast<uint32_t>(ldict.size()),
                                  pq::kEncPlain, dict_buf));
        if (nullable) {
          pq::EncodeDefLevels(def_bm.data(), rg_rows, &payload);
        }
        pq::EncodeDictIndices(
            base::Span<const uint32_t>(lidx.data(), lidx.data() + lidx.size()),
            static_cast<uint32_t>(ldict.size()), &payload);
        RETURN_IF_ERROR(
            emit_page(pq::kPageData, rg_rows, pq::kEncRleDictionary, payload));
      } else {
        size_t def_prefix = 0;
        if (nullable) {
          pq::EncodeDefLevels(def_bm.data(), rg_rows, &payload);
          def_prefix = payload.size();
        }
        payload.resize(def_prefix + static_cast<size_t>(rg_rows) * elem_size);
        uint8_t* dst = payload.data() + def_prefix;
        for (uint32_t sub = 0; sub < rg_chunks; ++sub) {
          uint32_t ch_len = std::min(kChunkSize, rg_rows - (sub << kChunkBits));
          ColumnChunkRef ref = store.ReadChunk(
              base_ch + sub, 0, ch_len, scratch_vals.data(), &scratch_valid);
          PERFETTO_DCHECK(ref.start == 0);
          const auto* vdata = static_cast<const uint8_t*>(ref.data);
          if (!nullable) {
            size_t bytes = static_cast<size_t>(ch_len) * elem_size;
            memcpy(dst, vdata, bytes);
            dst += bytes;
          } else {
            CopyValidityBits(ref.validity, sub, ch_len, &def_bm);
            if (!ref.validity) {
              continue;
            }
            if (ref.sparse) {
              size_t bytes =
                  static_cast<size_t>(ref.validity->CountSetBits()) * elem_size;
              if (bytes > 0) {
                memcpy(dst, vdata, bytes);
                dst += bytes;
              }
            } else {
              for (uint32_t i = 0; i < ch_len; ++i) {
                if (ref.validity->is_set(i)) {
                  memcpy(dst, vdata + static_cast<size_t>(i) * elem_size,
                         elem_size);
                  dst += elem_size;
                }
              }
            }
          }
        }
        if (nullable) {
          payload.resize(static_cast<size_t>(dst - payload.data()));
          memcpy(payload.data() + (def_prefix - def_bm.size()), def_bm.data(),
                 def_bm.size());
        }
        RETURN_IF_ERROR(
            emit_page(pq::kPageData, rg_rows, pq::kEncPlain, payload));
      }

      wrg.total_uncomp += cc.total_uncomp;
      wrg.chunks.push_back(std::move(cc));
    }
  }

  std::vector<std::pair<std::string, std::string>> kv_list;
  for (uint32_t ci : phys_cols) {
    const Column& col = df.column(ci);
    if ((!col.sort_state.Is<Sorted>() && !col.sort_state.Is<SetIdSorted>()) ||
        col.type.Is<String>() || col.nullability.Is<Nullable>() ||
        num_chunks == 0) {
      continue;
    }
    const ColumnStore& store = *col.store;
    bool is_64 = StorageWidth(col.type) == 8u;
    std::vector<uint8_t> fv_raw;
    fv_raw.reserve(static_cast<size_t>(num_chunks) * 8u);
    for (uint32_t ch = 0; ch < num_chunks; ++ch) {
      uint64_t raw = 0;
      if (is_64) {
        if (!store.ChunkFirstValue(ch, &raw)) {
          raw = store.ReadNonNull64(ch << kChunkBits);
        }
      } else {
        uint32_t raw32 = 0;
        raw = store.ChunkFirstValue(ch, &raw32)
                  ? uint64_t{raw32}
                  : uint64_t{store.ReadNonNull32(ch << kChunkBits)};
      }
      pq::AppendLE(&fv_raw, raw);
    }
    if (!pq::CompressZstd(&compressor, fv_raw.data(), fv_raw.size(), &comp)) {
      return base::ErrStatus("parquet: zstd compression failed");
    }
    uint32_t uncomp_le = base::HostToLE(static_cast<uint32_t>(fv_raw.size()));
    std::string packed(4 + comp.size(), '\0');
    memcpy(packed.data(), &uncomp_le, 4);
    memcpy(packed.data() + 4, comp.data(), comp.size());
    kv_list.emplace_back(
        std::string(pq::kKvChunkFirstPrefix) + spec.column_names[ci],
        std::move(packed));
  }

  // Write Thrift FileMetaData footer.
  pq::ThriftWriter fw;
  int16_t fl = 0;
  fw.I32(1, 1, &fl);
  fw.List(2, pq::kCtStruct, static_cast<uint32_t>(phys_cols.size() + 1), &fl);
  {
    int16_t sl = 0;
    fw.Binary(4, "schema", &sl);
    fw.I32(5, static_cast<int32_t>(phys_cols.size()), &sl);
    fw.Stop();
  }
  for (uint32_t ci : phys_cols) {
    const Column& col = df.column(ci);
    StorageType t = col.type;
    int16_t sl = 0;
    fw.I32(1, ParquetType(t), &sl);
    fw.I32(3,
           col.nullability.Is<Nullable>() ? pq::kRepOptional : pq::kRepRequired,
           &sl);
    fw.Binary(4, spec.column_names[ci], &sl);
    if (t.Is<Uint32>()) {
      fw.I32(6, pq::kConvertedUint32, &sl);
    } else if (t.Is<String>()) {
      fw.I32(6, pq::kConvertedUtf8, &sl);
    }
    fw.Stop();
  }
  fw.I64(3, rows, &fl);
  fw.List(4, pq::kCtStruct, static_cast<uint32_t>(rgs.size()), &fl);
  for (const WrittenRg& wrg : rgs) {
    int16_t rl = 0;
    fw.List(1, pq::kCtStruct, static_cast<uint32_t>(wrg.chunks.size()), &rl);
    for (size_t j = 0; j < wrg.chunks.size(); ++j) {
      const WrittenChunk& cc = wrg.chunks[j];
      uint32_t ci = phys_cols[j];
      int16_t cl = 0;
      fw.I64(2, static_cast<int64_t>(cc.file_offset), &cl);
      fw.Field(3, pq::kCtStruct, &cl);
      int16_t ml = 0;
      fw.I32(1, ParquetType(df.column(ci).type), &ml);
      fw.List(2, pq::kCtI32, 2, &ml);
      fw.ZigZag(cc.dict_page_offset ? pq::kEncRleDictionary : pq::kEncPlain);
      fw.ZigZag(pq::kEncRle);
      fw.List(3, pq::kCtBinary, 1, &ml);
      fw.Bytes(spec.column_names[ci]);
      fw.I32(4, pq::kCodecZstd, &ml);
      fw.I64(5, wrg.num_rows, &ml);
      fw.I64(6, cc.total_uncomp, &ml);
      fw.I64(7, cc.total_comp, &ml);
      fw.I64(9, static_cast<int64_t>(cc.data_page_offset), &ml);
      if (cc.dict_page_offset) {
        fw.I64(11, static_cast<int64_t>(*cc.dict_page_offset), &ml);
      }
      fw.Stop();
      fw.Stop();
    }
    fw.I64(2, static_cast<int64_t>(wrg.total_uncomp), &rl);
    fw.I64(3, wrg.num_rows, &rl);
    fw.Stop();
  }
  if (!kv_list.empty()) {
    fw.List(5, pq::kCtStruct, static_cast<uint32_t>(kv_list.size()), &fl);
    for (const auto& kv : kv_list) {
      int16_t kl = 0;
      fw.Binary(1, kv.first, &kl);
      fw.Binary(2, kv.second, &kl);
      fw.Stop();
    }
  }
  fw.Stop();

  append(fw.buf().data(), fw.buf().size());
  pq::AppendLE(out, static_cast<uint32_t>(fw.buf().size()));
  append(pq::kMagic, sizeof(pq::kMagic));
  return base::OkStatus();
}

}  // namespace perfetto::trace_processor::core::dataframe
