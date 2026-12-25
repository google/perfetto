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

#ifndef SRC_TRACE_PROCESSOR_CORE_PARQUET_PARQUET_CODEC_H_
#define SRC_TRACE_PROCESSOR_CORE_PARQUET_PARQUET_CODEC_H_

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "perfetto/base/endian.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/protozero/proto_utils.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/util/bit_vector.h"

namespace perfetto::trace_processor {
namespace io {
class RandomAccessReader;
}  // namespace io
namespace util {
class Decompressor;
class ZstdStreamCompressor;
}  // namespace util

namespace core::parquet {

inline constexpr uint8_t kMagic[4] = {'P', 'A', 'R', '1'};
inline constexpr uint32_t kRowGroupChunks = 32;
inline constexpr uint32_t kRowGroupRows = kRowGroupChunks * kChunkSize;

// Parquet Thrift enum values.
inline constexpr int32_t kTypeInt32 = 1;
inline constexpr int32_t kTypeInt64 = 2;
inline constexpr int32_t kTypeDouble = 5;
inline constexpr int32_t kTypeByteArray = 6;
inline constexpr int32_t kConvertedUtf8 = 0;
inline constexpr int32_t kConvertedUint32 = 13;
inline constexpr int32_t kRepRequired = 0;
inline constexpr int32_t kRepOptional = 1;
inline constexpr int32_t kEncPlain = 0;
inline constexpr int32_t kEncRle = 3;
inline constexpr int32_t kEncRleDictionary = 8;
inline constexpr int32_t kCodecUncompressed = 0;
inline constexpr int32_t kCodecZstd = 6;
inline constexpr int32_t kPageData = 0;
inline constexpr int32_t kPageDictionary = 2;

// Thrift Compact Protocol type ids.
inline constexpr uint8_t kCtStop = 0;
inline constexpr uint8_t kCtBoolTrue = 1;
inline constexpr uint8_t kCtBoolFalse = 2;
inline constexpr uint8_t kCtByte = 3;
inline constexpr uint8_t kCtI16 = 4;
inline constexpr uint8_t kCtI32 = 5;
inline constexpr uint8_t kCtI64 = 6;
inline constexpr uint8_t kCtDouble = 7;
inline constexpr uint8_t kCtBinary = 8;
inline constexpr uint8_t kCtList = 9;
inline constexpr uint8_t kCtSet = 10;
inline constexpr uint8_t kCtMap = 11;
inline constexpr uint8_t kCtStruct = 12;

template <typename T>
void AppendLE(std::vector<uint8_t>* out, T v) {
  T le = base::HostToLE(v);
  uint8_t tmp[sizeof(T)];
  memcpy(tmp, &le, sizeof(T));
  out->insert(out->end(), tmp, tmp + sizeof(T));
}

inline void AppendUvarint(std::vector<uint8_t>* out, uint64_t v) {
  uint8_t tmp[10];
  uint8_t* end = protozero::proto_utils::WriteVarInt(v, tmp);
  out->insert(out->end(), tmp, end);
}

class ThriftWriter {
 public:
  void Field(int16_t fid, uint8_t type, int16_t* last) {
    int16_t d = static_cast<int16_t>(fid - *last);
    if (d > 0 && d < 16) {
      buf_.push_back(static_cast<uint8_t>((d << 4) | type));
    } else {
      buf_.push_back(type);
      ZigZag(fid);
    }
    *last = fid;
  }
  void ZigZag(int64_t v) {
    AppendUvarint(&buf_, protozero::proto_utils::ZigZagEncode(v));
  }
  void I32(int16_t fid, int32_t v, int16_t* last) {
    Field(fid, kCtI32, last);
    AppendUvarint(&buf_, protozero::proto_utils::ZigZagEncode(v));
  }
  void I64(int16_t fid, int64_t v, int16_t* last) {
    Field(fid, kCtI64, last);
    ZigZag(v);
  }
  void Bytes(std::string_view sv) {
    AppendUvarint(&buf_, sv.size());
    const auto* p = reinterpret_cast<const uint8_t*>(sv.data());
    buf_.insert(buf_.end(), p, p + sv.size());
  }
  void Binary(int16_t fid, std::string_view sv, int16_t* last) {
    Field(fid, kCtBinary, last);
    Bytes(sv);
  }
  void List(int16_t fid, uint8_t et, uint32_t n, int16_t* last) {
    Field(fid, kCtList, last);
    if (n < 15) {
      buf_.push_back(static_cast<uint8_t>((n << 4) | et));
    } else {
      buf_.push_back(static_cast<uint8_t>(0xF0u | et));
      AppendUvarint(&buf_, n);
    }
  }
  void Stop() { buf_.push_back(kCtStop); }
  const std::vector<uint8_t>& buf() const { return buf_; }

 private:
  std::vector<uint8_t> buf_;
};

struct ParquetSchemaColumn {
  std::string name;
  int32_t physical_type = kTypeInt32;
  int32_t repetition_type = kRepRequired;
  int32_t converted_type = -1;
};

struct ParquetChunkMeta {
  uint64_t file_offset = 0;
  uint32_t total_comp = 0;
  int32_t codec = kCodecZstd;
  uint32_t null_count = 0;
  bool has_null_count = false;
  bool has_min_max = false;
  // Little-endian raw value bytes for Int32/Uint32 (low 32 bits) or
  // Int64/Double (all 64 bits).
  uint64_t min_bits = 0;
  uint64_t max_bits = 0;
};

struct ParquetRgMeta {
  uint32_t num_rows = 0;
  std::vector<ParquetChunkMeta> columns;
};

struct ParquetFileMeta {
  uint32_t num_rows = 0;
  std::vector<ParquetSchemaColumn> schema;
  std::vector<ParquetRgMeta> row_groups;
  base::FlatHashMapV2<std::string, std::string> kv;
};

bool CompressZstd(util::ZstdStreamCompressor* comp,
                  const uint8_t* src,
                  size_t len,
                  std::vector<uint8_t>* out);

bool DecompressZstd(util::Decompressor* decomp,
                    const uint8_t* src,
                    size_t src_len,
                    size_t expected_len,
                    uint8_t* dst);

// Parquet V1 bit-packed definition levels (bit_width=1, 4-byte LE prefix).
void EncodeDefLevels(const uint8_t* bm,
                     uint32_t count,
                     std::vector<uint8_t>* out);

// Decodes Parquet V1 RLE/bit-packed hybrid definition levels (bit_width=1)
// into per-chunk ChunkBits and computes total non-null count.
bool DecodeDefLevels(const uint8_t* data,
                     size_t len,
                     uint32_t count,
                     std::vector<ChunkBits>* validity_out,
                     uint32_t* non_null_out);

// Parquet RLE_DICTIONARY indices (1-byte bit_width + RLE/bit-packed run).
void EncodeDictIndices(base::Span<const uint32_t> indices,
                       uint32_t dict_count,
                       std::vector<uint8_t>* out);

bool DecodeDictIndices(const uint8_t* data,
                       size_t len,
                       uint32_t count,
                       std::vector<uint32_t>* out);

void WritePageHeader(ThriftWriter* w,
                     int32_t ptype,
                     uint32_t uncomp,
                     uint32_t comp,
                     uint32_t nvals,
                     int32_t enc);

bool ReadPage(util::Decompressor* decomp,
              int32_t codec,
              const uint8_t* raw,
              size_t raw_size,
              size_t* pos,
              std::vector<uint8_t>* payload_out,
              uint32_t* nvals_out);

base::Status ReadParquetFooter(io::RandomAccessReader* reader,
                               uint64_t base_offset,
                               uint64_t file_size,
                               ParquetFileMeta* meta);

}  // namespace core::parquet
}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_CORE_PARQUET_PARQUET_CODEC_H_
