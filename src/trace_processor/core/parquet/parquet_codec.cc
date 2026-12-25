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

#include "src/trace_processor/core/parquet/parquet_codec.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/endian.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/utils.h"
#include "perfetto/protozero/proto_utils.h"
#include "perfetto/trace_processor/io.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/util/decompressor.h"
#include "src/trace_processor/util/zstd_compressor.h"

namespace perfetto::trace_processor::core::parquet {
namespace {

constexpr uint32_t kMaxPageUncompressedBytes = 64u * 1024u * 1024u;

bool ReadUvarint(const uint8_t* data, size_t size, size_t* pos, uint64_t* out) {
  const uint8_t* start = data + *pos;
  const uint8_t* next =
      protozero::proto_utils::ParseVarInt(start, data + size, out);
  if (next == start) {
    return false;
  }
  *pos = static_cast<size_t>(next - data);
  return true;
}

bool DecodeStatBits(const std::string& bytes, uint64_t* out) {
  if (bytes.size() == 4) {
    *out = base::LoadLE<uint32_t>(bytes.data());
    return true;
  }
  if (bytes.size() == 8) {
    *out = base::LoadLE<uint64_t>(bytes.data());
    return true;
  }
  return false;
}

class ThriftReader {
 public:
  ThriftReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}
  size_t pos() const { return pos_; }
  bool ok() const { return ok_; }

  uint64_t Uvarint() {
    uint64_t u = 0;
    if (!ok_ || !ReadUvarint(data_, size_, &pos_, &u)) {
      ok_ = false;
      return 0;
    }
    return u;
  }

  int64_t I64() { return protozero::proto_utils::ZigZagDecode(Uvarint()); }
  int32_t I32() { return static_cast<int32_t>(I64()); }

  std::string Binary() {
    uint64_t len = Uvarint();
    if (!ok_ || len > size_ - pos_) {
      ok_ = false;
      return {};
    }
    std::string out(reinterpret_cast<const char*>(data_ + pos_),
                    static_cast<size_t>(len));
    pos_ += static_cast<size_t>(len);
    return out;
  }

  uint32_t List(uint8_t* et_out) {
    if (!ok_ || pos_ >= size_) {
      ok_ = false;
      return 0;
    }
    uint8_t b = data_[pos_++];
    if (et_out) {
      *et_out = b & 0x0Fu;
    }
    uint64_t n = (b >> 4) < 15 ? static_cast<uint64_t>(b >> 4) : Uvarint();
    if (!ok_ || n > size_ - pos_) {
      ok_ = false;
      return 0;
    }
    return static_cast<uint32_t>(n);
  }

  void Skip(uint8_t type) {
    if (!ok_) {
      return;
    }
    switch (type) {
      case kCtBoolTrue:
      case kCtBoolFalse:
        return;
      case kCtByte:
        if (pos_ >= size_) {
          ok_ = false;
          return;
        }
        pos_ += 1;
        return;
      case kCtI16:
      case kCtI32:
      case kCtI64:
        Uvarint();
        return;
      case kCtDouble:
        if (8 > size_ - pos_) {
          ok_ = false;
          return;
        }
        pos_ += 8;
        return;
      case kCtBinary: {
        uint64_t len = Uvarint();
        if (!ok_ || len > size_ - pos_) {
          ok_ = false;
          return;
        }
        pos_ += static_cast<size_t>(len);
        return;
      }
      case kCtList:
      case kCtSet: {
        uint8_t et = 0;
        uint32_t n = List(&et);
        for (uint32_t i = 0; i < n && ok_; ++i) {
          Skip(et);
        }
        return;
      }
      case kCtMap: {
        uint64_t n = Uvarint();
        if (!ok_ || n == 0) {
          return;
        }
        if (pos_ >= size_) {
          ok_ = false;
          return;
        }
        uint8_t kv = data_[pos_++];
        uint8_t kt = kv >> 4;
        uint8_t vt = kv & 0x0Fu;
        for (uint64_t i = 0; i < n && ok_; ++i) {
          Skip(kt);
          Skip(vt);
        }
        return;
      }
      case kCtStruct:
        ForEachField([&](int16_t, uint8_t ft) { Skip(ft); });
        return;
      default:
        ok_ = false;
        return;
    }
  }

  template <typename Fn>
  void ForEachField(Fn&& fn) {
    int16_t last = 0;
    while (ok_) {
      if (pos_ >= size_) {
        ok_ = false;
        return;
      }
      uint8_t b = data_[pos_++];
      if (b == kCtStop) {
        return;
      }
      uint8_t delta = b >> 4;
      int16_t fid = delta != 0 ? static_cast<int16_t>(last + delta)
                               : static_cast<int16_t>(I32());
      last = fid;
      fn(fid, static_cast<uint8_t>(b & 0x0Fu));
    }
  }

 private:
  const uint8_t* data_;
  size_t size_;
  size_t pos_ = 0;
  bool ok_ = true;
};

void ParseStatistics(ThriftReader* r, ParquetChunkMeta* cc) {
  std::string min_v;
  std::string max_v;
  std::string legacy_min;
  std::string legacy_max;
  r->ForEachField([&](int16_t sf, uint8_t sft) {
    switch (sf) {
      case 1:
        legacy_max = r->Binary();
        break;
      case 2:
        legacy_min = r->Binary();
        break;
      case 3:
        cc->null_count = static_cast<uint32_t>(r->I64());
        cc->has_null_count = true;
        break;
      case 5:
        max_v = r->Binary();
        break;
      case 6:
        min_v = r->Binary();
        break;
      default:
        r->Skip(sft);
        break;
    }
  });
  const std::string& min_bytes = !min_v.empty() ? min_v : legacy_min;
  const std::string& max_bytes = !max_v.empty() ? max_v : legacy_max;
  uint64_t lo = 0;
  uint64_t hi = 0;
  if (DecodeStatBits(min_bytes, &lo) && DecodeStatBits(max_bytes, &hi)) {
    cc->has_min_max = true;
    cc->min_bits = lo;
    cc->max_bits = hi;
  }
}

}  // namespace

bool CompressZstd(util::ZstdStreamCompressor* comp,
                  const uint8_t* src,
                  size_t len,
                  std::vector<uint8_t>* out) {
  out->clear();
  if (len == 0) {
    return true;
  }
  return comp && comp->BeginFrame(len) && comp->Append(src, len, out) &&
         comp->EndFrame(out);
}

bool DecompressZstd(util::Decompressor* decomp,
                    const uint8_t* src,
                    size_t src_len,
                    size_t expected_len,
                    uint8_t* dst) {
  if (expected_len == 0) {
    return true;
  }
  if (!decomp) {
    return false;
  }
  decomp->Reset();
  decomp->Feed(src, src_len);
  size_t written = 0;
  util::Decompressor::ResultCode ret = util::Decompressor::ResultCode::kOk;
  while (ret == util::Decompressor::ResultCode::kOk) {
    auto res = decomp->ExtractOutput(dst + written, expected_len - written);
    if (res.ret == util::Decompressor::ResultCode::kError) {
      return false;
    }
    written += res.bytes_written;
    ret = res.ret;
  }
  return ret == util::Decompressor::ResultCode::kEof && written == expected_len;
}

void EncodeDefLevels(const uint8_t* bm,
                     uint32_t count,
                     std::vector<uint8_t>* out) {
  uint32_t groups = (count + 7u) / 8u;
  uint8_t hdr[10];
  uint8_t* hdr_end =
      protozero::proto_utils::WriteVarInt((uint64_t{groups} << 1) | 1u, hdr);
  auto hdr_len = static_cast<size_t>(hdr_end - hdr);
  AppendLE(out, static_cast<uint32_t>(hdr_len + groups));
  out->insert(out->end(), hdr, hdr_end);
  out->insert(out->end(), bm, bm + groups);
}

bool DecodeDefLevels(const uint8_t* data,
                     size_t len,
                     uint32_t count,
                     std::vector<ChunkBits>* validity_out,
                     uint32_t* non_null_out) {
  uint32_t sub_chunks = (count + kChunkMask) >> kChunkBits;
  validity_out->assign(sub_chunks, ChunkBits{});
  if (count == 0) {
    *non_null_out = 0;
    return true;
  }

  size_t pos = 0;
  uint64_t first_hdr = 0;
  if (!ReadUvarint(data, len, &pos, &first_hdr)) {
    return false;
  }
  // Fast path: single bit-packed run covering all rows (what SerializeToParquet
  // emits).
  uint32_t bytes = (count + 7u) / 8u;
  if ((first_hdr & 1u) == 1u && (first_hdr >> 1) >= bytes &&
      bytes <= len - pos) {
    const uint8_t* bm = data + pos;
    uint32_t non_null = 0;
    for (uint32_t sub = 0; sub < sub_chunks; ++sub) {
      uint32_t off = sub << kChunkBits;
      (*validity_out)[sub] = ChunkBits::CreateFromBitmap(
          bm + (off >> 3), std::min(kChunkSize, count - off));
      non_null += (*validity_out)[sub].CountSetBits();
    }
    *non_null_out = non_null;
    return true;
  }

  // General RLE/bit-packed hybrid path (bit_width = 1).
  pos = 0;
  uint32_t written = 0;
  uint32_t non_null = 0;
  while (written < count) {
    uint64_t hdr = 0;
    if (!ReadUvarint(data, len, &pos, &hdr)) {
      return false;
    }
    if ((hdr & 1u) == 0) {
      uint64_t run = hdr >> 1;
      if (pos >= len) {
        return false;
      }
      bool val = (data[pos++] & 1u) != 0;
      uint32_t n =
          static_cast<uint32_t>(std::min<uint64_t>(run, count - written));
      if (val) {
        for (uint32_t i = 0; i < n; ++i) {
          uint32_t idx = written + i;
          (*validity_out)[idx >> kChunkBits].set(idx & kChunkMask);
        }
        non_null += n;
      }
      written += n;
    } else {
      uint64_t groups = hdr >> 1;
      if (groups > len - pos) {
        return false;
      }
      uint32_t n = static_cast<uint32_t>(
          std::min<uint64_t>(groups * 8u, count - written));
      for (uint32_t i = 0; i < n; ++i) {
        if ((data[pos + (i >> 3)] >> (i & 7u)) & 1u) {
          uint32_t idx = written + i;
          (*validity_out)[idx >> kChunkBits].set(idx & kChunkMask);
          ++non_null;
        }
      }
      pos += static_cast<size_t>(groups);
      written += n;
    }
  }
  *non_null_out = non_null;
  return true;
}

void EncodeDictIndices(base::Span<const uint32_t> indices,
                       uint32_t dict_count,
                       std::vector<uint8_t>* out) {
  uint32_t bw =
      dict_count <= 1 ? 0u : (32u - base::CountLeadZeros(dict_count - 1));
  out->push_back(static_cast<uint8_t>(bw));
  if (indices.empty()) {
    return;
  }
  auto n = static_cast<uint32_t>(indices.size());
  if (bw == 0) {
    AppendUvarint(out, uint64_t{n} << 1);
    return;
  }
  uint32_t groups = (n + 7u) / 8u;
  AppendUvarint(out, (uint64_t{groups} << 1) | 1u);
  size_t old_size = out->size();
  out->resize(old_size + static_cast<size_t>(groups) * bw);
  uint8_t* dst = out->data() + old_size;
  for (uint32_t g = 0; g < groups; ++g) {
    uint64_t acc = 0;
    uint32_t bits = 0;
    for (uint32_t j = 0; j < 8u; ++j) {
      uint32_t idx = g * 8u + j;
      acc |= uint64_t{idx < n ? indices[idx] : 0u} << bits;
      bits += bw;
      while (bits >= 8u) {
        *dst++ = static_cast<uint8_t>(acc & 0xFFu);
        acc >>= 8;
        bits -= 8u;
      }
    }
  }
}

bool DecodeDictIndices(const uint8_t* data,
                       size_t len,
                       uint32_t count,
                       std::vector<uint32_t>* out) {
  out->assign(count, 0);
  if (count == 0) {
    return true;
  }
  if (len < 1 || data[0] > 32) {
    return false;
  }
  uint32_t bw = data[0];
  size_t pos = 1;
  uint32_t byte_width = (bw + 7u) / 8u;
  uint64_t mask = (bw == 32) ? 0xFFFFFFFFull : ((uint64_t{1} << bw) - 1u);
  uint32_t written = 0;
  uint32_t* dst = out->data();
  while (written < count) {
    uint64_t header = 0;
    if (!ReadUvarint(data, len, &pos, &header)) {
      return false;
    }
    if ((header & 1u) == 0) {
      uint64_t run = header >> 1;
      if (byte_width > len - pos) {
        return false;
      }
      uint32_t val = 0;
      for (uint32_t b = 0; b < byte_width; ++b) {
        val |= uint32_t{data[pos++]} << (b * 8u);
      }
      uint32_t n =
          static_cast<uint32_t>(std::min<uint64_t>(run, count - written));
      std::fill(dst + written, dst + written + n, val);
      written += n;
    } else {
      uint64_t groups = header >> 1;
      if (groups > (len - pos) / std::max(bw, 1u)) {
        return false;
      }
      size_t run_bytes = static_cast<size_t>(groups) * bw;
      if (run_bytes > len - pos) {
        return false;
      }
      uint32_t n = static_cast<uint32_t>(
          std::min<uint64_t>(groups * 8u, count - written));
      uint64_t acc = 0;
      uint32_t bits = 0;
      size_t p = pos;
      for (uint32_t i = 0; i < n; ++i) {
        while (bits < bw) {
          acc |= uint64_t{data[p++]} << bits;
          bits += 8u;
        }
        dst[written + i] = static_cast<uint32_t>(acc & mask);
        acc >>= bw;
        bits -= bw;
      }
      pos += run_bytes;
      written += n;
    }
  }
  return true;
}

void WritePageHeader(ThriftWriter* w,
                     int32_t ptype,
                     uint32_t uncomp,
                     uint32_t comp,
                     uint32_t nvals,
                     int32_t enc) {
  int16_t last = 0;
  w->I32(1, ptype, &last);
  w->I32(2, static_cast<int32_t>(uncomp), &last);
  w->I32(3, static_cast<int32_t>(comp), &last);
  w->Field(ptype == kPageDictionary ? 7 : 5, kCtStruct, &last);
  int16_t dl = 0;
  w->I32(1, static_cast<int32_t>(nvals), &dl);
  w->I32(2, enc, &dl);
  if (ptype == kPageData) {
    w->I32(3, kEncRle, &dl);
    w->I32(4, kEncRle, &dl);
  }
  w->Stop();
  w->Stop();
}

bool ReadPage(util::Decompressor* decomp,
              int32_t codec,
              const uint8_t* raw,
              size_t raw_size,
              size_t* pos,
              std::vector<uint8_t>* payload_out,
              uint32_t* nvals_out) {
  if (*pos > raw_size) {
    return false;
  }
  ThriftReader r(raw + *pos, raw_size - *pos);
  uint32_t uncomp = 0;
  uint32_t comp = 0;
  uint32_t nvals = 0;
  r.ForEachField([&](int16_t fid, uint8_t ft) {
    if (fid == 2) {
      uncomp = static_cast<uint32_t>(r.I32());
    } else if (fid == 3) {
      comp = static_cast<uint32_t>(r.I32());
    } else if (fid == 5 || fid == 7) {
      r.ForEachField([&](int16_t sf, uint8_t sft) {
        if (sf == 1) {
          nvals = static_cast<uint32_t>(r.I32());
        } else {
          r.Skip(sft);
        }
      });
    } else {
      r.Skip(ft);
    }
  });
  if (!r.ok() || uncomp > kMaxPageUncompressedBytes) {
    return false;
  }
  *pos += r.pos();
  if (comp > raw_size - *pos) {
    return false;
  }
  payload_out->resize(uncomp);
  if (codec == kCodecUncompressed) {
    if (comp != uncomp) {
      return false;
    }
    if (uncomp > 0) {
      memcpy(payload_out->data(), raw + *pos, uncomp);
    }
  } else if (codec == kCodecZstd) {
    if (!DecompressZstd(decomp, raw + *pos, comp, uncomp,
                        payload_out->data())) {
      return false;
    }
  } else {
    return false;
  }
  *pos += comp;
  if (nvals_out) {
    *nvals_out = nvals;
  }
  return true;
}

base::Status ReadParquetFooter(io::RandomAccessReader* reader,
                               uint64_t base_offset,
                               uint64_t file_size,
                               ParquetFileMeta* meta) {
  if (file_size < 12) {
    return base::ErrStatus("parquet: file too small");
  }
  uint64_t tail_len = std::min<uint64_t>(
      file_size, file_size >= 16u * 1024u * 1024u ? 512u * 1024u : 8u * 1024u);
  std::vector<uint8_t> tail(static_cast<size_t>(tail_len));
  RETURN_IF_ERROR(reader->ReadExact(base_offset + (file_size - tail_len),
                                    tail.data(),
                                    static_cast<size_t>(tail_len)));
  if (memcmp(tail.data() + tail_len - 4, kMagic, 4) != 0) {
    return base::ErrStatus("parquet: missing PAR1 magic");
  }
  uint32_t flen = base::LoadLE<uint32_t>(tail.data() + tail_len - 8);
  if (flen > file_size - 12) {
    return base::ErrStatus("parquet: footer length %u exceeds file size", flen);
  }
  uint64_t needed = uint64_t{flen} + 8u;
  std::vector<uint8_t> extra;
  const uint8_t* fptr = tail.data() + (tail_len - needed);
  if (needed > tail_len) {
    extra.resize(flen);
    RETURN_IF_ERROR(reader->ReadExact(base_offset + (file_size - needed),
                                      extra.data(), flen));
    fptr = extra.data();
  }

  ThriftReader r(fptr, flen);
  r.ForEachField([&](int16_t fid, uint8_t ft) {
    switch (fid) {
      case 2: {
        uint32_t n = r.List(nullptr);
        for (uint32_t i = 0; i < n && r.ok(); ++i) {
          ParquetSchemaColumn col;
          bool is_leaf = false;
          r.ForEachField([&](int16_t sf, uint8_t sft) {
            if (sf == 1) {
              col.physical_type = r.I32();
              is_leaf = true;
            } else if (sf == 3) {
              col.repetition_type = r.I32();
            } else if (sf == 4) {
              col.name = r.Binary();
            } else if (sf == 6) {
              col.converted_type = r.I32();
            } else {
              r.Skip(sft);
            }
          });
          if (is_leaf) {
            meta->schema.push_back(std::move(col));
          }
        }
        break;
      }
      case 3:
        meta->num_rows = static_cast<uint32_t>(r.I64());
        break;
      case 4: {
        uint32_t n = r.List(nullptr);
        meta->row_groups.resize(n);
        for (uint32_t rg = 0; rg < n && r.ok(); ++rg) {
          r.ForEachField([&](int16_t rf, uint8_t rft) {
            if (rf == 1) {
              uint32_t cn = r.List(nullptr);
              meta->row_groups[rg].columns.resize(cn);
              for (uint32_t c = 0; c < cn && r.ok(); ++c) {
                ParquetChunkMeta& cc = meta->row_groups[rg].columns[c];
                r.ForEachField([&](int16_t cf, uint8_t cft) {
                  if (cf == 2) {
                    cc.file_offset = static_cast<uint64_t>(r.I64());
                  } else if (cf == 3) {
                    r.ForEachField([&](int16_t mf, uint8_t mft) {
                      if (mf == 4) {
                        cc.codec = r.I32();
                      } else if (mf == 7) {
                        cc.total_comp = static_cast<uint32_t>(r.I64());
                      } else if (mf == 12) {
                        ParseStatistics(&r, &cc);
                      } else {
                        r.Skip(mft);
                      }
                    });
                  } else {
                    r.Skip(cft);
                  }
                });
              }
            } else if (rf == 3) {
              meta->row_groups[rg].num_rows = static_cast<uint32_t>(r.I64());
            } else {
              r.Skip(rft);
            }
          });
        }
        break;
      }
      case 5: {
        uint32_t n = r.List(nullptr);
        for (uint32_t i = 0; i < n && r.ok(); ++i) {
          std::string k;
          std::string v;
          r.ForEachField([&](int16_t kf, uint8_t kft) {
            if (kf == 1) {
              k = r.Binary();
            } else if (kf == 2) {
              v = r.Binary();
            } else {
              r.Skip(kft);
            }
          });
          meta->kv.Insert(std::move(k), std::move(v));
        }
        break;
      }
      default:
        r.Skip(ft);
        break;
    }
  });
  return r.ok() ? base::OkStatus()
                : base::ErrStatus("parquet: malformed Thrift footer");
}

}  // namespace perfetto::trace_processor::core::parquet
