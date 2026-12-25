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

#include "src/trace_processor/core/parquet/parquet_serializer.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string_view>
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
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/exec/scannable.h"
#include "src/trace_processor/core/parquet/parquet_codec.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/object_arena.h"
#include "src/trace_processor/util/decompressor.h"
#include "src/trace_processor/util/zstd_compressor.h"

namespace perfetto::trace_processor::core::parquet {
namespace {

int32_t ParquetType(StorageType t) {
  if (t.Is<Int64>()) {
    return kTypeInt64;
  }
  if (t.Is<Double>()) {
    return kTypeDouble;
  }
  if (t.Is<String>()) {
    return kTypeByteArray;
  }
  return kTypeInt32;
}

uint32_t ElemSize(StorageType t) {
  if (t.Is<Int64>() || t.Is<Double>()) {
    return 8;
  }
  return 4;
}

struct WrittenChunk {
  uint64_t file_offset = 0;
  uint64_t data_page_offset = 0;
  std::optional<uint64_t> dict_page_offset;
  uint32_t total_uncomp = 0;
  uint32_t total_comp = 0;
  uint32_t null_count = 0;
  bool has_min_max = false;
  uint64_t min_bits = 0;
  uint64_t max_bits = 0;
};

struct WrittenRg {
  uint32_t num_rows = 0;
  uint64_t total_uncomp = 0;
  std::vector<WrittenChunk> chunks;
};

struct ColBuffer {
  StorageType type{Uint32{}};
  bool nullable = false;
  uint32_t elem_size = 4;
  std::vector<uint8_t> def_bm;
  std::vector<uint8_t> values;

  void Reset() {
    def_bm.clear();
    values.clear();
  }
};

void AppendColSlice(ColBuffer* buf,
                    const exec::ColumnView& view,
                    uint32_t rg_offset,
                    uint32_t batch_offset,
                    uint32_t count) {
  const ChunkBits* validity = view.validity();
  uint32_t vstart = view.start() + batch_offset;

  if (buf->nullable) {
    uint32_t needed_bytes = (rg_offset + count + 7u) / 8u;
    if (buf->def_bm.size() < needed_bytes) {
      buf->def_bm.resize(needed_bytes, 0);
    }
    if (!validity) {
      for (uint32_t i = 0; i < count; ++i) {
        uint32_t r = rg_offset + i;
        buf->def_bm[r >> 3] |= static_cast<uint8_t>(1u << (r & 7u));
      }
    } else if (PERFETTO_IS_LITTLE_ENDIAN() && (vstart & 7u) == 0 &&
               (rg_offset & 7u) == 0 && (count & 7u) == 0) {
      const auto* src_bytes =
          reinterpret_cast<const uint8_t*>(validity->data());
      memcpy(buf->def_bm.data() + (rg_offset >> 3), src_bytes + (vstart >> 3),
             count >> 3);
    } else {
      for (uint32_t i = 0; i < count; ++i) {
        if (validity->is_set(vstart + i)) {
          uint32_t r = rg_offset + i;
          buf->def_bm[r >> 3] |= static_cast<uint8_t>(1u << (r & 7u));
        }
      }
    }
  }

  if (view.kind().Is<exec::ColumnView::SequenceColumn>()) {
    size_t old_size = buf->values.size();
    buf->values.resize(old_size + static_cast<size_t>(count) * 4u);
    uint8_t* dst = buf->values.data() + old_size;
    for (uint32_t i = 0; i < count; ++i) {
      if (buf->nullable && validity && !validity->is_set(vstart + i)) {
        continue;
      }
      uint32_t v = base::HostToLE(vstart + i);
      memcpy(dst, &v, 4);
      dst += 4;
    }
    buf->values.resize(static_cast<size_t>(dst - buf->values.data()));
    return;
  }

  PERFETTO_DCHECK(view.kind().Is<exec::ColumnView::FlatColumn>());
  const auto* src = static_cast<const uint8_t*>(view.data()) +
                    static_cast<size_t>(vstart) * buf->elem_size;
  if (!buf->nullable || !validity) {
    buf->values.insert(buf->values.end(), src,
                       src + static_cast<size_t>(count) * buf->elem_size);
    return;
  }
  size_t old_size = buf->values.size();
  buf->values.resize(old_size + static_cast<size_t>(count) * buf->elem_size);
  uint8_t* dst = buf->values.data() + old_size;
  for (uint32_t i = 0; i < count; ++i) {
    if (validity->is_set(vstart + i)) {
      memcpy(dst, src + static_cast<size_t>(i) * buf->elem_size,
             buf->elem_size);
      dst += buf->elem_size;
    }
  }
  buf->values.resize(static_cast<size_t>(dst - buf->values.data()));
}

void ComputeNumericStats(StorageType type,
                         const std::vector<uint8_t>& values,
                         WrittenChunk* cc) {
  if (values.empty() || type.Is<String>()) {
    return;
  }
  if (type.Is<Int32>()) {
    const auto* p = reinterpret_cast<const int32_t*>(values.data());
    size_t n = values.size() / 4;
    int32_t lo = p[0];
    int32_t hi = p[0];
    for (size_t i = 1; i < n; ++i) {
      lo = std::min(lo, p[i]);
      hi = std::max(hi, p[i]);
    }
    cc->has_min_max = true;
    cc->min_bits = static_cast<uint32_t>(lo);
    cc->max_bits = static_cast<uint32_t>(hi);
  } else if (type.Is<Uint32>()) {
    const auto* p = reinterpret_cast<const uint32_t*>(values.data());
    size_t n = values.size() / 4;
    uint32_t lo = p[0];
    uint32_t hi = p[0];
    for (size_t i = 1; i < n; ++i) {
      lo = std::min(lo, p[i]);
      hi = std::max(hi, p[i]);
    }
    cc->has_min_max = true;
    cc->min_bits = lo;
    cc->max_bits = hi;
  } else if (type.Is<Int64>()) {
    const auto* p = reinterpret_cast<const int64_t*>(values.data());
    size_t n = values.size() / 8;
    int64_t lo = p[0];
    int64_t hi = p[0];
    for (size_t i = 1; i < n; ++i) {
      lo = std::min(lo, p[i]);
      hi = std::max(hi, p[i]);
    }
    cc->has_min_max = true;
    cc->min_bits = static_cast<uint64_t>(lo);
    cc->max_bits = static_cast<uint64_t>(hi);
  } else if (type.Is<Double>()) {
    const auto* p = reinterpret_cast<const double*>(values.data());
    size_t n = values.size() / 8;
    bool found = false;
    double lo = 0;
    double hi = 0;
    for (size_t i = 0; i < n; ++i) {
      if (std::isnan(p[i])) {
        continue;
      }
      if (!found) {
        lo = p[i];
        hi = p[i];
        found = true;
      } else {
        lo = std::min(lo, p[i]);
        hi = std::max(hi, p[i]);
      }
    }
    if (found) {
      cc->has_min_max = true;
      memcpy(&cc->min_bits, &lo, 8);
      memcpy(&cc->max_bits, &hi, 8);
    }
  }
}

void WriteStatValue(ThriftWriter* w,
                    int16_t fid,
                    uint64_t bits,
                    uint32_t width,
                    int16_t* last) {
  uint8_t buf[8];
  if (width == 4) {
    uint32_t le = base::HostToLE(static_cast<uint32_t>(bits));
    memcpy(buf, &le, 4);
  } else {
    uint64_t le = base::HostToLE(bits);
    memcpy(buf, &le, 8);
  }
  w->Binary(fid, std::string_view(reinterpret_cast<const char*>(buf), width),
            last);
}

}  // namespace

base::Status SerializeToParquet(const exec::Scannable& scannable,
                                std::vector<uint8_t>* out) {
  if (!util::IsZstdSupported()) {
    return base::ErrStatus("parquet: zstd compression is not enabled");
  }
  StringPool* pool = scannable.string_pool();
  uint32_t total_rows = scannable.row_count();

  std::vector<uint32_t> phys_cols;
  std::vector<ColBuffer> col_bufs;
  for (uint32_t ci = 0; ci < scannable.column_count(); ++ci) {
    exec::ScannableColumn info = scannable.column_info(ci);
    if (info.type.Is<Id>()) {
      continue;
    }
    phys_cols.push_back(ci);
    ColBuffer cb;
    cb.type = info.type;
    cb.nullable = info.nullability.Is<Nullable>();
    cb.elem_size = ElemSize(info.type);
    col_bufs.push_back(std::move(cb));
  }

  size_t base_size = out->size();
  auto file_offset = [&]() -> uint64_t {
    return static_cast<uint64_t>(out->size() - base_size);
  };
  auto append = [&](const uint8_t* data, size_t n) {
    out->insert(out->end(), data, data + n);
  };
  append(kMagic, sizeof(kMagic));

  util::ZstdStreamCompressor compressor(/*level=*/3);
  std::vector<WrittenRg> rgs;
  std::vector<uint8_t> payload;
  std::vector<uint8_t> comp;
  std::vector<uint8_t> dict_buf;
  base::FlatHashMapV2<uint32_t, uint32_t> lmap;
  std::vector<StringPool::Id> ldict;
  std::vector<uint32_t> lidx;

  auto flush_rg = [&](uint32_t rg_rows) -> base::Status {
    if (rg_rows == 0) {
      return base::OkStatus();
    }
    WrittenRg wrg;
    wrg.num_rows = rg_rows;
    wrg.chunks.reserve(col_bufs.size());

    for (ColBuffer& cb : col_bufs) {
      WrittenChunk cc;
      cc.file_offset = file_offset();
      uint32_t non_null =
          static_cast<uint32_t>(cb.values.size() / cb.elem_size);
      cc.null_count = rg_rows - non_null;
      payload.clear();

      auto emit_page = [&](int32_t ptype, uint32_t nvals, int32_t enc,
                           const std::vector<uint8_t>& raw) -> base::Status {
        if (!CompressZstd(&compressor, raw.data(), raw.size(), &comp)) {
          return base::ErrStatus("parquet: zstd compression failed");
        }
        ThriftWriter ph;
        WritePageHeader(&ph, ptype, static_cast<uint32_t>(raw.size()),
                        static_cast<uint32_t>(comp.size()), nvals, enc);
        if (ptype == kPageDictionary) {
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

      if (cb.type.Is<String>()) {
        PERFETTO_DCHECK(pool != nullptr);
        lmap.Clear();
        ldict.clear();
        lidx.clear();
        size_t n_str = cb.values.size() / sizeof(StringPool::Id);
        const auto* sids =
            reinterpret_cast<const StringPool::Id*>(cb.values.data());
        lidx.reserve(n_str);
        for (size_t i = 0; i < n_str; ++i) {
          auto [it, ins] = lmap.Insert(sids[i].raw_id(),
                                       static_cast<uint32_t>(ldict.size()));
          if (ins) {
            ldict.push_back(sids[i]);
          }
          lidx.push_back(*it);
        }
        dict_buf.clear();
        for (StringPool::Id sid : ldict) {
          NullTermStringView sv = pool->Get(sid);
          AppendLE(&dict_buf, static_cast<uint32_t>(sv.size()));
          if (!sv.empty()) {
            const auto* p = reinterpret_cast<const uint8_t*>(sv.data());
            dict_buf.insert(dict_buf.end(), p, p + sv.size());
          }
        }
        RETURN_IF_ERROR(emit_page(kPageDictionary,
                                  static_cast<uint32_t>(ldict.size()),
                                  kEncPlain, dict_buf));
        if (cb.nullable) {
          EncodeDefLevels(cb.def_bm.data(), rg_rows, &payload);
        }
        EncodeDictIndices(
            base::Span<const uint32_t>(lidx.data(), lidx.data() + lidx.size()),
            static_cast<uint32_t>(ldict.size()), &payload);
        RETURN_IF_ERROR(
            emit_page(kPageData, rg_rows, kEncRleDictionary, payload));
      } else {
        ComputeNumericStats(cb.type, cb.values, &cc);
        if (cb.nullable) {
          EncodeDefLevels(cb.def_bm.data(), rg_rows, &payload);
        }
        payload.insert(payload.end(), cb.values.begin(), cb.values.end());
        RETURN_IF_ERROR(emit_page(kPageData, rg_rows, kEncPlain, payload));
      }

      wrg.total_uncomp += cc.total_uncomp;
      wrg.chunks.push_back(std::move(cc));
      cb.Reset();
    }
    rgs.push_back(std::move(wrg));
    return base::OkStatus();
  };

  if (total_rows > 0 && !phys_cols.empty()) {
    ObjectArena arena;
    exec::ScanSpec spec{
        base::Span<const uint32_t>(phys_cols.data(),
                                   phys_cols.data() + phys_cols.size()),
        exec::Forwards{},
        base::Span<const exec::BoundSearchCondition>(),
    };
    exec::Source* source = scannable.MakeSource(&arena, spec);
    exec::Context ctx;
    exec::OperatorState* state = source->MakeState(ctx);
    exec::RowBatch batch;
    uint32_t rg_rows = 0;

    while (source->GetData(batch, *state)) {
      uint32_t b_off = 0;
      uint32_t b_rem = batch.row_count();
      while (b_rem > 0) {
        uint32_t take = std::min(b_rem, kRowGroupRows - rg_rows);
        for (size_t j = 0; j < col_bufs.size(); ++j) {
          AppendColSlice(&col_bufs[j], batch.column(static_cast<uint32_t>(j)),
                         rg_rows, b_off, take);
        }
        rg_rows += take;
        b_off += take;
        b_rem -= take;
        if (rg_rows == kRowGroupRows) {
          RETURN_IF_ERROR(flush_rg(rg_rows));
          rg_rows = 0;
        }
      }
    }
    RETURN_IF_ERROR(flush_rg(rg_rows));
  }

  // Write Thrift FileMetaData footer.
  ThriftWriter fw;
  int16_t fl = 0;
  fw.I32(1, 1, &fl);
  fw.List(2, kCtStruct, static_cast<uint32_t>(phys_cols.size() + 1), &fl);
  {
    int16_t sl = 0;
    fw.Binary(4, "schema", &sl);
    fw.I32(5, static_cast<int32_t>(phys_cols.size()), &sl);
    fw.Stop();
  }
  for (size_t j = 0; j < phys_cols.size(); ++j) {
    uint32_t ci = phys_cols[j];
    const ColBuffer& cb = col_bufs[j];
    int16_t sl = 0;
    fw.I32(1, ParquetType(cb.type), &sl);
    fw.I32(3, cb.nullable ? kRepOptional : kRepRequired, &sl);
    fw.Binary(4, scannable.column_name(ci), &sl);
    if (cb.type.Is<Uint32>()) {
      fw.I32(6, kConvertedUint32, &sl);
    } else if (cb.type.Is<String>()) {
      fw.I32(6, kConvertedUtf8, &sl);
    }
    fw.Stop();
  }
  fw.I64(3, total_rows, &fl);
  fw.List(4, kCtStruct, static_cast<uint32_t>(rgs.size()), &fl);
  for (const WrittenRg& wrg : rgs) {
    int16_t rl = 0;
    fw.List(1, kCtStruct, static_cast<uint32_t>(wrg.chunks.size()), &rl);
    for (size_t j = 0; j < wrg.chunks.size(); ++j) {
      const WrittenChunk& cc = wrg.chunks[j];
      const ColBuffer& cb = col_bufs[j];
      uint32_t ci = phys_cols[j];
      int16_t cl = 0;
      fw.I64(2, static_cast<int64_t>(cc.file_offset), &cl);
      fw.Field(3, kCtStruct, &cl);
      int16_t ml = 0;
      fw.I32(1, ParquetType(cb.type), &ml);
      fw.List(2, kCtI32, 2, &ml);
      fw.ZigZag(cc.dict_page_offset ? kEncRleDictionary : kEncPlain);
      fw.ZigZag(kEncRle);
      fw.List(3, kCtBinary, 1, &ml);
      fw.Bytes(scannable.column_name(ci));
      fw.I32(4, kCodecZstd, &ml);
      fw.I64(5, wrg.num_rows, &ml);
      fw.I64(6, cc.total_uncomp, &ml);
      fw.I64(7, cc.total_comp, &ml);
      fw.I64(9, static_cast<int64_t>(cc.data_page_offset), &ml);
      if (cc.dict_page_offset) {
        fw.I64(11, static_cast<int64_t>(*cc.dict_page_offset), &ml);
      }
      fw.Field(12, kCtStruct, &ml);
      {
        int16_t stl = 0;
        fw.I64(3, cc.null_count, &stl);
        if (cc.has_min_max) {
          WriteStatValue(&fw, 5, cc.max_bits, cb.elem_size, &stl);
          WriteStatValue(&fw, 6, cc.min_bits, cb.elem_size, &stl);
        }
        fw.Stop();
      }
      fw.Stop();
      fw.Stop();
    }
    fw.I64(2, static_cast<int64_t>(wrg.total_uncomp), &rl);
    fw.I64(3, wrg.num_rows, &rl);
    fw.Stop();
  }
  fw.Stop();

  append(fw.buf().data(), fw.buf().size());
  AppendLE(out, static_cast<uint32_t>(fw.buf().size()));
  append(kMagic, sizeof(kMagic));
  return base::OkStatus();
}

}  // namespace perfetto::trace_processor::core::parquet
