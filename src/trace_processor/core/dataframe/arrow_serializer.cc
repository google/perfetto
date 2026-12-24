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

#include "src/trace_processor/core/dataframe/arrow_serializer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/arrow_internal.h"
#include "src/trace_processor/core/dataframe/dataframe.h"
#include "src/trace_processor/core/dataframe/types.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/util/decompressor.h"
#include "src/trace_processor/util/flatbuffer_writer.h"
#include "src/trace_processor/util/zstd_compressor.h"

namespace perfetto::trace_processor::core::dataframe {

struct ArrowSerializer::BodyPlan {
  uint32_t rows = 0;
  uint64_t size = 0;
  FlexVector<arrow_internal::FieldNode> nodes;
  FlexVector<arrow_internal::ArrowBuffer> buffers;
  // Where the values of a padded __values buffer end, by buffer index.
  base::FlatHashMapV2<uint32_t, uint64_t> frame_splits;
};

struct ArrowSerializer::DictionaryPlan {
  FlexVector<StringPool::Id> values;
  base::FlatHashMapV2<uint32_t, uint32_t> index_by_id;
  uint32_t data_length = 0;
  uint64_t body_size = 0;
  FlexVector<arrow_internal::ArrowBuffer> buffers;
  FlexVector<uint8_t> message;
  std::vector<uint8_t> compressed_body;
};

namespace {

using W = util::FlatBufferWriter;

using namespace arrow_internal;

base::StatusOr<ArrowBuffer> AddBuffer(uint64_t length, uint64_t* cursor) {
  constexpr uint64_t kMax =
      static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
  if (length > kMax - (kArrowAlignment - 1) ||
      *cursor > kMax - AlignToArrow(length)) {
    return base::ErrStatus("Dataframe is too large for an Arrow file");
  }
  ArrowBuffer result{static_cast<int64_t>(*cursor),
                     static_cast<int64_t>(length)};
  *cursor += AlignToArrow(length);
  return result;
}

uint32_t NumericChunkCount(const Storage& storage) {
  if (storage.type().Is<core::Double>()) {
    return storage.unchecked_get<Double>().chunk_count();
  }
  if (storage.type().Is<core::Int64>()) {
    return storage.unchecked_get<Int64>().chunk_count();
  }
  if (storage.type().Is<core::Int32>()) {
    return storage.unchecked_get<Int32>().chunk_count();
  }
  PERFETTO_CHECK(storage.type().Is<core::Uint32>());
  return storage.unchecked_get<Uint32>().chunk_count();
}

uint32_t NumericChunkSize(const Storage& storage, uint32_t c) {
  if (storage.type().Is<core::Double>()) {
    return storage.unchecked_get<Double>().chunk_size(c);
  }
  if (storage.type().Is<core::Int64>()) {
    return storage.unchecked_get<Int64>().chunk_size(c);
  }
  if (storage.type().Is<core::Int32>()) {
    return storage.unchecked_get<Int32>().chunk_size(c);
  }
  PERFETTO_CHECK(storage.type().Is<core::Uint32>());
  return storage.unchecked_get<Uint32>().chunk_size(c);
}

void Append(FlexVector<uint8_t>* output, const void* data, size_t size) {
  if (size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    output->append({bytes, bytes + size});
  }
}

void Append(std::vector<uint8_t>* output, const void* data, size_t size) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  output->insert(output->end(), bytes, bytes + size);
}

void AppendU32(FlexVector<uint8_t>* output, uint32_t value) {
  value = base::HostToLE(value);
  Append(output, &value, sizeof(value));
}

void AppendMessage(FlexVector<uint8_t>* output,
                   base::Span<const uint8_t> metadata,
                   uint32_t padded_size) {
  MessagePrefix prefix =
      HostToLE(MessagePrefix{kContinuation, static_cast<int32_t>(padded_size)});
  Append(output, &prefix, sizeof(prefix));
  Append(output, metadata.data(), metadata.size());
  output->push_back_multiple(0, padded_size - metadata.size());
}

FlexVector<uint8_t> FinishFlatbuffer(W* writer, W::Offset root) {
  writer->Finish(root);
  return FlexVector<uint8_t>::CopyOf(
      {writer->data(), writer->data() + writer->size()});
}

base::Status Emit(const ArrowSerializer::WriteFn& write,
                  const void* data,
                  size_t size) {
  return size ? write(static_cast<const uint8_t*>(data), size)
              : base::OkStatus();
}

// Bounds temporary memory while still coalescing small writes. Existing dense
// buffers and large strings bypass the scratch buffer and go directly to the
// caller's sink.
class BufferedOutput {
 public:
  static constexpr size_t kChunkSize = 64 * 1024;

  BufferedOutput(FlexVector<uint8_t>* scratch,
                 const ArrowSerializer::WriteFn& write)
      : scratch_(scratch), write_(write) {
    scratch_->resize(kChunkSize);
  }

  base::Status Append(const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    while (size) {
      if (!used_ && size >= kChunkSize) {
        return Emit(write_, bytes, size);
      }
      size_t copied = std::min(size, kChunkSize - used_);
      memcpy(scratch_->data() + used_, bytes, copied);
      used_ += copied;
      bytes += copied;
      size -= copied;
      if (used_ == kChunkSize) {
        RETURN_IF_ERROR(Flush());
      }
    }
    return base::OkStatus();
  }

  template <typename T>
  base::Status AppendLE(T value) {
    value = base::HostToLE(value);
    return Append(&value, sizeof(value));
  }

  base::Status AppendPadding(size_t size) {
    PERFETTO_DCHECK(size < kArrowAlignment);
    const uint8_t zeros[kArrowAlignment] = {};
    return Append(zeros, size);
  }

  base::Status Finish() { return Flush(); }

 private:
  base::Status Flush() {
    RETURN_IF_ERROR(Emit(write_, scratch_->data(), used_));
    used_ = 0;
    return base::OkStatus();
  }

  FlexVector<uint8_t>* scratch_;
  const ArrowSerializer::WriteFn& write_;
  size_t used_ = 0;
};

int64_t CountNulls(uint32_t rows, const internal::ChunkedBits& validity) {
  PERFETTO_DCHECK(validity.size() == rows);
  return rows - static_cast<int64_t>(validity.CountSetBits());
}

// Maps Arrow's logical row index to dataframe's physical storage index. Dense
// columns use the logical row directly; sparse columns advance only for valid
// rows because null values have no storage slot.
class StorageIndexMapper {
 public:
  StorageIndexMapper(const BitVector* validity, bool sparse)
      : validity_(validity), sparse_(sparse) {}

  bool HasValue(uint32_t logical_row) const {
    return !validity_ || validity_->is_set(logical_row);
  }

  uint32_t Take(uint32_t logical_row) {
    PERFETTO_DCHECK(HasValue(logical_row));
    return sparse_ ? sparse_row_++ : logical_row;
  }

 private:
  const BitVector* validity_;
  bool sparse_;
  uint32_t sparse_row_ = 0;
};

// Small subset of the Arrow flatbuffer schema used by this file.
W::Offset BuildInt(W& w, int32_t width, bool is_signed) {
  w.StartTable();
  w.FieldI32(int_field::kBitWidth, width);
  w.FieldBool(int_field::kIsSigned, is_signed);
  return w.EndTable();
}

W::Offset BuildFloatingPoint(W& w) {
  w.StartTable();
  w.FieldI16(floating_point_field::kPrecision, kPrecisionDouble);
  return w.EndTable();
}

W::Offset BuildUtf8(W& w) {
  w.StartTable();
  return w.EndTable();
}

W::Offset BuildBool(W& w) {
  w.StartTable();
  return w.EndTable();
}

W::Offset BuildNull(W& w) {
  w.StartTable();
  return w.EndTable();
}

W::Offset BuildDictionaryEncoding(W& w, int64_t id) {
  auto index_type = BuildInt(w, kDictionaryIndexBits, true);
  w.StartTable();
  w.FieldI64(dictionary_encoding_field::kId, id);
  w.FieldOffset(dictionary_encoding_field::kIndexType, index_type);
  return w.EndTable();
}

W::Offset BuildField(W& w,
                     const std::string& name,
                     StorageType type,
                     bool nullable,
                     bool all_null,
                     bool presence,
                     int64_t dictionary_id) {
  uint8_t arrow_type;
  W::Offset type_table;
  W::Offset dictionary;
  bool has_dictionary = !all_null && !presence && type.Is<core::String>();
  if (all_null) {
    arrow_type = kTypeNull;
    type_table = BuildNull(w);
  } else if (presence) {
    arrow_type = kTypeBool;
    type_table = BuildBool(w);
  } else if (type.Is<core::String>()) {
    arrow_type = kTypeUtf8;
    type_table = BuildUtf8(w);
    dictionary = BuildDictionaryEncoding(w, dictionary_id);
  } else if (type.Is<core::Double>()) {
    arrow_type = kTypeFloatingPoint;
    type_table = BuildFloatingPoint(w);
  } else {
    arrow_type = kTypeInt;
    type_table =
        BuildInt(w, static_cast<int32_t>(NumericSize(type) * kBitsPerByte),
                 !type.Is<core::Id>() && !type.Is<core::Uint32>());
  }
  auto name_offset = w.WriteString(name);
  w.StartTable();
  w.FieldOffset(field_field::kName, name_offset);
  w.FieldBool(field_field::kNullable, nullable);
  w.FieldU8(field_field::kTypeType, arrow_type);
  w.FieldOffset(field_field::kType, type_table);
  if (has_dictionary) {
    w.FieldOffset(field_field::kDictionary, dictionary);
  }
  return w.EndTable();
}

W::Offset BuildMessage(W& w,
                       uint8_t header_type,
                       W::Offset header,
                       int64_t body_length) {
  w.StartTable();
  w.FieldI16(message_field::kVersion, kMetadataV5);
  w.FieldU8(message_field::kHeaderType, header_type);
  w.FieldOffset(message_field::kHeader, header);
  w.FieldI64(message_field::kBodyLength, body_length);
  return w.EndTable();
}

W::Offset BuildBodyCompression(W& w) {
  w.StartTable();
  w.FieldU8(body_compression_field::kCodec, kCompressionZstd);
  w.FieldU8(body_compression_field::kMethod, kCompressionMethodBuffer);
  return w.EndTable();
}

W::Offset BuildRecordBatch(W& w,
                           uint32_t rows,
                           base::Span<const FieldNode> nodes,
                           base::Span<const ArrowBuffer> buffers,
                           bool compressed) {
  W::Offset compression{};
  if (compressed) {
    compression = BuildBodyCompression(w);
  }
  auto buffer_vector = w.WriteVecStruct(
      buffers.data(), static_cast<uint32_t>(buffers.size()), alignof(int64_t));
  auto node_vector = w.WriteVecStruct(
      nodes.data(), static_cast<uint32_t>(nodes.size()), alignof(int64_t));
  w.StartTable();
  w.FieldI64(record_batch_field::kLength, rows);
  w.FieldOffset(record_batch_field::kNodes, node_vector);
  w.FieldOffset(record_batch_field::kBuffers, buffer_vector);
  if (compressed) {
    w.FieldOffset(record_batch_field::kCompression, compression);
  }
  return w.EndTable();
}

W::Offset BuildDictionaryBatch(W& w,
                               int64_t id,
                               uint32_t length,
                               base::Span<const ArrowBuffer> buffers,
                               bool compressed) {
  FieldNode node{length, 0};
  auto data =
      BuildRecordBatch(w, length, {&node, &node + 1}, buffers, compressed);
  w.StartTable();
  w.FieldI64(dictionary_batch_field::kId, id);
  w.FieldOffset(dictionary_batch_field::kData, data);
  return w.EndTable();
}

W::Offset BuildFooter(W& w,
                      W::Offset schema,
                      base::Span<const Block> dictionary_blocks,
                      const Block& block) {
  auto blocks = w.WriteVecStruct(&block, kRecordBatchCount, alignof(int64_t));
  auto dictionaries = w.WriteVecStruct(
      dictionary_blocks.data(), static_cast<uint32_t>(dictionary_blocks.size()),
      alignof(int64_t));
  w.StartTable();
  w.FieldI16(footer_field::kVersion, kMetadataV5);
  w.FieldOffset(footer_field::kSchema, schema);
  w.FieldOffset(footer_field::kDictionaries, dictionaries);
  w.FieldOffset(footer_field::kRecordBatches, blocks);
  return w.EndTable();
}

// On little-endian hosts BitVector's words are laid out as an Arrow bitmap.
// Since every non-last chunk has kChunkSize (2048) bits = 256 bytes (a whole
// multiple of 64-bit words), chunk bitmaps concatenate directly with no
// bit-shifting.
base::Status WriteValidityBuffer(uint32_t rows,
                                 const internal::ChunkedBits& validity,
                                 FlexVector<uint8_t>* scratch,
                                 const ArrowSerializer::WriteFn& write) {
  PERFETTO_DCHECK(validity.size() == rows);
  size_t bytes = static_cast<size_t>(ValidityBufferSize(rows));
  size_t padding = static_cast<size_t>(AlignToArrow(bytes)) - bytes;
  if constexpr (PERFETTO_IS_LITTLE_ENDIAN()) {
    for (uint32_t c = 0; c < validity.chunk_count(); ++c) {
      const BitVector& chunk = validity.chunk(c);
      size_t chunk_bytes =
          static_cast<size_t>(ValidityBufferSize(validity.chunk_size(c)));
      RETURN_IF_ERROR(Emit(write, chunk.data(), chunk_bytes));
    }
    const uint8_t zeros[kArrowAlignment] = {};
    return Emit(write, zeros, padding);
  }
  BufferedOutput output(scratch, write);
  using Word = BitVector::Word;
  for (uint32_t c = 0; c < validity.chunk_count(); ++c) {
    const BitVector& chunk = validity.chunk(c);
    size_t chunk_bytes =
        static_cast<size_t>(ValidityBufferSize(validity.chunk_size(c)));
    for (size_t i = 0; i < chunk_bytes; i += sizeof(Word)) {
      Word word = chunk.GetLEWord(i / sizeof(Word));
      RETURN_IF_ERROR(
          output.Append(&word, std::min(sizeof(word), chunk_bytes - i)));
    }
  }
  RETURN_IF_ERROR(output.AppendPadding(padding));
  return output.Finish();
}

base::Status WriteUtf8OffsetBuffer(base::Span<const StringPool::Id> values,
                                   const StringPool& pool,
                                   uint32_t data_length,
                                   BufferedOutput* output) {
  int32_t offset = 0;
  for (StringPool::Id id : values) {
    RETURN_IF_ERROR(output->AppendLE(offset));
    offset += static_cast<int32_t>(pool.Get(id).size());
  }
  RETURN_IF_ERROR(output->AppendLE(offset));
  PERFETTO_CHECK(static_cast<uint32_t>(offset) == data_length);
  size_t bytes = static_cast<size_t>(
      Utf8OffsetBufferSize(static_cast<uint32_t>(values.size())));
  return output->AppendPadding(static_cast<size_t>(AlignToArrow(bytes)) -
                               bytes);
}

base::Status WriteIdBuffer(uint32_t rows,
                           FlexVector<uint8_t>* scratch,
                           const ArrowSerializer::WriteFn& write) {
  BufferedOutput output(scratch, write);
  for (uint32_t row = 0; row < rows; ++row) {
    RETURN_IF_ERROR(output.AppendLE(row));
  }
  size_t bytes = static_cast<size_t>(rows) * sizeof(uint32_t);
  RETURN_IF_ERROR(
      output.AppendPadding(static_cast<size_t>(AlignToArrow(bytes)) - bytes));
  return output.Finish();
}

// Writes host-endian |T| storage values as LE logical rows, zeroing nulls.
template <typename T>
base::Status ScatterNumeric(uint32_t rows,
                            const uint8_t* source,
                            StorageIndexMapper* mapper,
                            BufferedOutput* output) {
  for (uint32_t row = 0; row < rows; ++row) {
    T value{};
    if (mapper->HasValue(row)) {
      memcpy(&value,
             source + static_cast<size_t>(mapper->Take(row)) * sizeof(T),
             sizeof(T));
    }
    RETURN_IF_ERROR(output->AppendLE(value));
  }
  return base::OkStatus();
}

base::Status WriteNumericBuffer(uint32_t rows,
                                const Column& column,
                                const internal::ChunkedBits* validity,
                                FlexVector<uint8_t>* scratch,
                                const ArrowSerializer::WriteFn& write) {
  size_t element_size = NumericSize(column.storage.type());
  size_t bytes = static_cast<size_t>(rows) * element_size;
  size_t padded = static_cast<size_t>(AlignToArrow(bytes));
  uint32_t num_chunks = NumericChunkCount(column.storage);
  bool has_sparse = validity && validity->has_sparse();
  if constexpr (PERFETTO_IS_LITTLE_ENDIAN()) {
    if (!has_sparse) {
      for (uint32_t c = 0; c < num_chunks; ++c) {
        size_t chunk_bytes =
            static_cast<size_t>(NumericChunkSize(column.storage, c)) *
            element_size;
        RETURN_IF_ERROR(Emit(write, column.storage.chunk_data(c), chunk_bytes));
      }
      const uint8_t zeros[kArrowAlignment] = {};
      return Emit(write, zeros, padded - bytes);
    }
  }

  // Sparse chunks omit null rows. Arrow numeric arrays do not, so scatter
  // values while streaming logical rows through bounded scratch space.
  // Big-endian hosts also take this path for dense chunks to byte-swap.
  BufferedOutput output(scratch, write);
  uint32_t logical_chunks = (rows + kChunkMask) >> kChunkBits;
  for (uint32_t c = 0; c < logical_chunks; ++c) {
    uint32_t c_rows = std::min(kChunkSize, rows - (c << kChunkBits));
    const auto* c_src =
        static_cast<const uint8_t*>(column.storage.chunk_data(c));
    bool c_sparse = validity && validity->is_chunk_sparse(c);
    StorageIndexMapper mapper(c_sparse ? &validity->chunk(c) : nullptr,
                              c_sparse);
    if (element_size == sizeof(uint64_t)) {
      RETURN_IF_ERROR(
          ScatterNumeric<uint64_t>(c_rows, c_src, &mapper, &output));
    } else {
      PERFETTO_DCHECK(element_size == sizeof(uint32_t));
      RETURN_IF_ERROR(
          ScatterNumeric<uint32_t>(c_rows, c_src, &mapper, &output));
    }
  }
  RETURN_IF_ERROR(output.AppendPadding(padded - bytes));
  return output.Finish();
}

base::Status AppendZeros(uint64_t size, BufferedOutput* output) {
  const uint8_t zeros[kArrowAlignment] = {};
  while (size) {
    auto chunk = static_cast<size_t>(
        std::min<uint64_t>(size, static_cast<uint64_t>(sizeof(zeros))));
    RETURN_IF_ERROR(output->Append(zeros, chunk));
    size -= chunk;
  }
  return base::OkStatus();
}

constexpr int kZstdLevel = 3;

// Buffers up to this size are kept, to be stored raw if compressing them does
// not make them smaller.
constexpr size_t kMaxRawBufferSize = 4096;

// Streams each buffer of the body PlanBody() laid out into its own zstd frame
// as it is written, dropping the padding between buffers. A padded __values
// buffer gets a second frame for its padding, which readers can then skip.
class BufferCompressor {
 public:
  BufferCompressor(base::Span<const ArrowBuffer> buffers,
                   const base::FlatHashMapV2<uint32_t, uint64_t>* splits,
                   util::ZstdStreamCompressor* zstd,
                   std::vector<uint8_t>* body)
      : buffers_(buffers), splits_(splits), zstd_(zstd), body_(body) {}

  base::Status Write(const uint8_t* data, size_t size) {
    while (size) {
      SkipEmptyBuffers();
      if (next_ == buffers_.size()) {
        return base::OkStatus();
      }
      auto start = static_cast<uint64_t>(buffers_[next_].offset);
      if (position_ < start) {
        auto count =
            static_cast<size_t>(std::min<uint64_t>(size, start - position_));
        data += count;
        size -= count;
        position_ += count;
        continue;
      }
      if (!in_buffer_) {
        RETURN_IF_ERROR(BeginBuffer());
      }
      auto count =
          static_cast<size_t>(std::min<uint64_t>(size, frame_end_ - position_));
      if (!zstd_->Append(data, count, body_)) {
        return CompressionFailed();
      }
      if (keep_raw_) {
        raw_.insert(raw_.end(), data, data + count);
      }
      data += count;
      size -= count;
      position_ += count;
      if (position_ == frame_end_) {
        RETURN_IF_ERROR(EndFrame());
      }
    }
    return base::OkStatus();
  }

  base::StatusOr<FlexVector<ArrowBuffer>> Finish() {
    SkipEmptyBuffers();
    PERFETTO_CHECK(next_ == buffers_.size() && !in_buffer_);
    return std::move(compressed_);
  }

 private:
  static base::Status CompressionFailed() {
    return base::ErrStatus("Failed to compress Arrow buffer");
  }

  void SkipEmptyBuffers() {
    while (!in_buffer_ && next_ < buffers_.size() && !buffers_[next_].length &&
           position_ >= static_cast<uint64_t>(buffers_[next_].offset)) {
      compressed_.push_back({static_cast<int64_t>(body_->size()), 0});
      ++next_;
    }
  }

  base::Status BeginBuffer() {
    const ArrowBuffer& buffer = buffers_[next_];
    auto length = static_cast<uint64_t>(buffer.length);
    buffer_end_ = static_cast<uint64_t>(buffer.offset) + length;
    const uint64_t* split =
        splits_ ? splits_->Find(static_cast<uint32_t>(next_)) : nullptr;
    uint64_t first = split && *split && *split < length ? *split : length;
    frame_end_ = static_cast<uint64_t>(buffer.offset) + first;
    buffer_start_ = body_->size();
    auto prefix = base::HostToLE(static_cast<int64_t>(length));
    Append(body_, &prefix, sizeof(prefix));
    keep_raw_ = length <= kMaxRawBufferSize;
    raw_.clear();
    in_buffer_ = true;
    return zstd_->BeginFrame(first) ? base::OkStatus() : CompressionFailed();
  }

  base::Status EndFrame() {
    if (!zstd_->EndFrame(body_)) {
      return CompressionFailed();
    }
    if (frame_end_ < buffer_end_) {
      uint64_t padding = buffer_end_ - frame_end_;
      frame_end_ = buffer_end_;
      return zstd_->BeginFrame(padding) ? base::OkStatus()
                                        : CompressionFailed();
    }
    if (keep_raw_ &&
        body_->size() - buffer_start_ - sizeof(int64_t) >= raw_.size()) {
      body_->resize(buffer_start_);
      int64_t prefix = base::HostToLE(kUncompressedBuffer);
      Append(body_, &prefix, sizeof(prefix));
      Append(body_, raw_.data(), raw_.size());
    }
    compressed_.push_back(
        {static_cast<int64_t>(buffer_start_),
         static_cast<int64_t>(body_->size() - buffer_start_)});
    body_->resize(static_cast<size_t>(AlignToArrow(body_->size())), 0);
    in_buffer_ = false;
    ++next_;
    return base::OkStatus();
  }

  base::Span<const ArrowBuffer> buffers_;
  const base::FlatHashMapV2<uint32_t, uint64_t>* splits_;
  util::ZstdStreamCompressor* zstd_;
  std::vector<uint8_t>* body_;
  FlexVector<ArrowBuffer> compressed_;
  std::vector<uint8_t> raw_;
  size_t next_ = 0;
  uint64_t position_ = 0;
  uint64_t frame_end_ = 0;
  uint64_t buffer_end_ = 0;
  size_t buffer_start_ = 0;
  bool in_buffer_ = false;
  bool keep_raw_ = false;
};

}  // namespace

ArrowSerializer::ArrowSerializer(IdColumnMode id_column_mode,
                                 ArrowSparseColumns sparse_columns,
                                 ArrowCompression compression)
    : id_column_mode_(id_column_mode),
      sparse_columns_(sparse_columns),
      compress_(compression == ArrowCompression::kZstd) {
  PERFETTO_CHECK(!compress_ || util::IsZstdSupported());
}

ArrowSerializer::~ArrowSerializer() = default;

void ArrowSerializer::Reset() {
  prepared_dataframe_ = nullptr;
  prepared_string_pool_ = nullptr;
  prepared_columns_.clear();
  dictionaries_.clear();
  header_.clear();
  batch_header_.clear();
  trailer_.clear();
  compressed_body_.clear();
}

// Collects the distinct StringPool ids of a column in first-appearance order
// and lays out the dictionary batch which will carry their bytes.
base::Status ArrowSerializer::PlanDictionary(
    uint32_t rows,
    const Column& column,
    const StringPool& pool,
    const internal::ChunkedBits* validity) {
  constexpr uint32_t kMaxData =
      static_cast<uint32_t>(std::numeric_limits<int32_t>::max());
  constexpr size_t kMaxValues =
      static_cast<size_t>(std::numeric_limits<DictionaryIndex>::max());

  DictionaryPlan dictionary;
  const auto& storage = column.storage.unchecked_get<String>();
  uint32_t logical_chunks = (rows + kChunkMask) >> kChunkBits;
  for (uint32_t c = 0; c < logical_chunks; ++c) {
    uint32_t c_rows = std::min(kChunkSize, rows - (c << kChunkBits));
    const StringPool::Id* ids = storage.chunk_data(c);
    bool c_sparse = validity && validity->is_chunk_sparse(c);
    StorageIndexMapper mapper(validity ? &validity->chunk(c) : nullptr,
                              c_sparse);
    for (uint32_t row = 0; row < c_rows; ++row) {
      if (!mapper.HasValue(row)) {
        continue;
      }
      StringPool::Id id = ids[mapper.Take(row)];
      auto [index, inserted] = dictionary.index_by_id.Insert(
          id.raw_id(), static_cast<uint32_t>(dictionary.values.size()));
      if (!inserted) {
        continue;
      }
      if (dictionary.values.size() == kMaxValues) {
        return base::ErrStatus("String column has too many distinct values");
      }
      size_t size = pool.Get(id).size();
      if (size > kMaxData - dictionary.data_length) {
        return base::ErrStatus("String column is too large for Arrow Utf8");
      }
      dictionary.data_length += static_cast<uint32_t>(size);
      dictionary.values.push_back(id);
    }
  }

  auto values = static_cast<uint32_t>(dictionary.values.size());
  uint64_t cursor = 0;
  dictionary.buffers.push_back({0, 0});
  ASSIGN_OR_RETURN(auto offsets_buffer,
                   AddBuffer(Utf8OffsetBufferSize(values), &cursor));
  dictionary.buffers.push_back(offsets_buffer);
  ASSIGN_OR_RETURN(auto data_buffer,
                   AddBuffer(dictionary.data_length, &cursor));
  dictionary.buffers.push_back(data_buffer);
  dictionary.body_size = cursor;
  dictionaries_.push_back(std::move(dictionary));
  return base::OkStatus();
}

// Phase 1: derive the exact record-batch body layout from the dataframe. Arrow
// metadata stores every buffer offset before the body, so this pass also
// measures variable-width strings.
base::Status ArrowSerializer::PlanBody(const Dataframe& dataframe,
                                       const StringPool& pool,
                                       BodyPlan* plan) {
  plan->rows = dataframe.row_count();
  uint64_t body_cursor = 0;
  for (uint32_t i = 0; i < dataframe.column_count(); ++i) {
    const auto& column = dataframe.column(i);
    StorageType type = column.storage.type();
    if (type.Is<core::Id>() && id_column_mode_ == IdColumnMode::kOmit) {
      continue;
    }
    PERFETTO_CHECK(type.Is<core::Id>() || type.Is<core::String>() ||
                   type.Is<core::Uint32>() || type.Is<core::Int32>() ||
                   type.Is<core::Int64>() || type.Is<core::Double>());

    Nullability nullability = column.null_storage.nullability();
    bool nullable = IsNullable(nullability);
    PreparedColumn prepared{i, dataframe.column_names()[i], nullable, type, 0};
    int64_t null_count = 0;
    if (nullable) {
      null_count =
          CountNulls(plan->rows, column.null_storage.GetNullBitVector());
    }
    if (plan->rows && null_count == plan->rows) {
      prepared.layout = Layout::kAllNull;
      plan->nodes.push_back({plan->rows, null_count});
      prepared_columns_.push_back(std::move(prepared));
      continue;
    }
    if (nullable && sparse_columns_ == ArrowSparseColumns::kSplit) {
      PreparedColumn validity_column = prepared;
      validity_column.name += ".__validity";
      validity_column.nullable = false;
      validity_column.layout = Layout::kSparseValidity;
      plan->buffers.push_back({static_cast<int64_t>(body_cursor), 0});
      ASSIGN_OR_RETURN(auto bitmap_buffer,
                       AddBuffer(ValidityBufferSize(plan->rows), &body_cursor));
      plan->buffers.push_back(bitmap_buffer);
      plan->nodes.push_back({plan->rows, 0});
      prepared_columns_.push_back(std::move(validity_column));

      prepared.name += ".__values";
      prepared.layout = Layout::kSparseValues;
    }
    if (nullable) {
      ASSIGN_OR_RETURN(auto validity_buffer,
                       AddBuffer(ValidityBufferSize(plan->rows), &body_cursor));
      plan->buffers.push_back(validity_buffer);
    } else {
      plan->buffers.push_back({static_cast<int64_t>(body_cursor), 0});
    }

    if (type.Is<core::String>()) {
      const internal::ChunkedBits* validity =
          nullable ? &column.null_storage.GetNullBitVector() : nullptr;
      prepared.dictionary = static_cast<uint32_t>(dictionaries_.size());
      RETURN_IF_ERROR(PlanDictionary(plan->rows, column, pool, validity));
      ASSIGN_OR_RETURN(
          auto index_buffer,
          AddBuffer(static_cast<uint64_t>(plan->rows) * sizeof(DictionaryIndex),
                    &body_cursor));
      plan->buffers.push_back(index_buffer);
    } else {
      ASSIGN_OR_RETURN(
          auto data_buffer,
          AddBuffer(static_cast<uint64_t>(plan->rows) * NumericSize(type),
                    &body_cursor));
      plan->buffers.push_back(data_buffer);
    }
    if (prepared.layout == Layout::kSparseValues) {
      uint64_t width =
          type.Is<core::String>() ? sizeof(DictionaryIndex) : NumericSize(type);
      plan->frame_splits.Insert(
          static_cast<uint32_t>(plan->buffers.size() - 1),
          static_cast<uint64_t>(plan->rows - null_count) * width);
    }
    plan->nodes.push_back({plan->rows, null_count});
    prepared_columns_.push_back(std::move(prepared));
  }
  plan->size = body_cursor;
  return base::OkStatus();
}

// Phase 2: encode the schema, record-batch metadata, and footer around the body
// layout computed by PlanBody(). Arrow repeats the schema in the first message
// and in the footer.
base::Status ArrowSerializer::BuildFileFraming(const BodyPlan& plan) {
  auto build_schema = [this](W& w) {
    FlexVector<W::Offset> fields;
    fields.reserve(prepared_columns_.size());
    for (const auto& column : prepared_columns_) {
      fields.push_back(BuildField(w, column.name, column.storage_type,
                                  column.nullable,
                                  column.layout == Layout::kAllNull,
                                  column.layout == Layout::kSparseValidity,
                                  static_cast<int64_t>(column.dictionary)));
    }
    auto field_vector =
        w.WriteVecOffsets(fields.data(), static_cast<uint32_t>(fields.size()));
    w.StartTable();
    w.FieldI16(schema_field::kEndianness, kEndiannessLittle);
    w.FieldOffset(schema_field::kFields, field_vector);
    return w.EndTable();
  };
  W schema_writer;
  FlexVector<uint8_t> schema = FinishFlatbuffer(
      &schema_writer, BuildMessage(schema_writer, kHeaderSchema,
                                   build_schema(schema_writer), int64_t{}));
  W batch_writer;
  auto batch = BuildRecordBatch(batch_writer, plan.rows, plan.nodes,
                                plan.buffers, compress_);
  FlexVector<uint8_t> batch_metadata = FinishFlatbuffer(
      &batch_writer, BuildMessage(batch_writer, kHeaderRecordBatch, batch,
                                  static_cast<int64_t>(plan.size)));
  auto schema_size =
      static_cast<uint32_t>(PaddedSchemaMetadataSize(schema.size()));
  auto metadata_size =
      static_cast<uint32_t>(PaddedMetadataSize(batch_metadata.size()));
  uint32_t maximum_metadata_size = static_cast<uint32_t>(
      std::numeric_limits<int32_t>::max() - kMessagePrefixSize);
  if (schema_size > maximum_metadata_size ||
      metadata_size > maximum_metadata_size) {
    return base::ErrStatus("Arrow metadata is too large");
  }

  Append(&header_, kPaddedMagic, sizeof(kPaddedMagic));
  AppendMessage(&header_, schema, schema_size);

  uint64_t cursor = header_.size();
  FlexVector<Block> dictionary_blocks;
  dictionary_blocks.reserve(dictionaries_.size());
  for (uint32_t i = 0; i < dictionaries_.size(); ++i) {
    DictionaryPlan& dictionary = dictionaries_[i];
    W writer;
    auto values = static_cast<uint32_t>(dictionary.values.size());
    FlexVector<uint8_t> dictionary_metadata = FinishFlatbuffer(
        &writer,
        BuildMessage(writer, kHeaderDictionaryBatch,
                     BuildDictionaryBatch(writer, i, values, dictionary.buffers,
                                          compress_),
                     static_cast<int64_t>(dictionary.body_size)));
    auto size =
        static_cast<uint32_t>(PaddedMetadataSize(dictionary_metadata.size()));
    if (size > maximum_metadata_size) {
      return base::ErrStatus("Arrow metadata is too large");
    }
    AppendMessage(&dictionary.message, dictionary_metadata, size);
    dictionary_blocks.push_back(
        Block{static_cast<int64_t>(cursor),
              static_cast<int32_t>(kMessagePrefixSize + size),
              {},
              static_cast<int64_t>(dictionary.body_size)});
    cursor += dictionary.message.size() + dictionary.body_size;
  }

  W footer_writer;
  Block block{static_cast<int64_t>(cursor),
              static_cast<int32_t>(kMessagePrefixSize + metadata_size),
              {},
              static_cast<int64_t>(plan.size)};
  FlexVector<uint8_t> footer = FinishFlatbuffer(
      &footer_writer, BuildFooter(footer_writer, build_schema(footer_writer),
                                  dictionary_blocks, block));

  AppendMessage(&batch_header_, batch_metadata, metadata_size);
  // Readers which walk the message stream instead of the footer rely on the
  // end-of-stream marker to stop before the footer.
  AppendU32(&trailer_, kContinuation);
  AppendU32(&trailer_, 0);
  Append(&trailer_, footer.data(), footer.size());
  AppendU32(&trailer_, static_cast<uint32_t>(footer.size()));
  Append(&trailer_, kMagic, sizeof(kMagic));

  return base::OkStatus();
}

base::StatusOr<size_t> ArrowSerializer::Prepare(const Dataframe& dataframe,
                                                const StringPool& pool) {
  Reset();
  if (!dataframe.finalized()) {
    return base::ErrStatus(
        "Arrow serialization requires a finalized dataframe");
  }
  if (dataframe.string_pool() != &pool) {
    return base::ErrStatus("String pool does not belong to dataframe");
  }

  BodyPlan plan;
  RETURN_IF_ERROR(PlanBody(dataframe, pool, &plan));
  if (compress_) {
    RETURN_IF_ERROR(CompressBodies(dataframe, pool, &plan));
  }
  RETURN_IF_ERROR(BuildFileFraming(plan));

  // Phase 3: validate the final platform-sized result and record the objects
  // whose identity and mutation count Write() must verify.
  constexpr uint64_t kMaxOutputSize = std::numeric_limits<size_t>::max();
  uint64_t total = header_.size() + batch_header_.size() + trailer_.size();
  for (const DictionaryPlan& dictionary : dictionaries_) {
    uint64_t dictionary_size = dictionary.message.size() + dictionary.body_size;
    if (dictionary_size > kMaxOutputSize - total) {
      return base::ErrStatus("Dataframe is too large for an Arrow file");
    }
    total += dictionary_size;
  }
  if (plan.size > kMaxOutputSize - total) {
    return base::ErrStatus("Dataframe is too large for an Arrow file");
  }
  total += plan.size;
  prepared_dataframe_ = &dataframe;
  prepared_string_pool_ = &pool;
  prepared_mutations_ = dataframe.mutations();
  return static_cast<size_t>(total);
}

base::Status ArrowSerializer::WriteDictionary(const DictionaryPlan& dictionary,
                                              const StringPool& pool,
                                              const WriteFn& write) {
  BufferedOutput output(&scratch_, write);
  RETURN_IF_ERROR(WriteUtf8OffsetBuffer(dictionary.values, pool,
                                        dictionary.data_length, &output));
  for (StringPool::Id id : dictionary.values) {
    NullTermStringView value = pool.Get(id);
    RETURN_IF_ERROR(output.Append(value.data(), value.size()));
  }
  RETURN_IF_ERROR(output.AppendPadding(static_cast<size_t>(
      AlignToArrow(dictionary.data_length) - dictionary.data_length)));
  return output.Finish();
}

base::Status ArrowSerializer::WriteDictionaryIndices(
    uint32_t rows,
    const Column& column,
    const internal::ChunkedBits* validity,
    const DictionaryPlan& dictionary,
    const WriteFn& write) {
  const auto& storage = column.storage.unchecked_get<String>();
  BufferedOutput output(&scratch_, write);
  uint32_t logical_chunks = (rows + kChunkMask) >> kChunkBits;
  for (uint32_t c = 0; c < logical_chunks; ++c) {
    uint32_t c_rows = std::min(kChunkSize, rows - (c << kChunkBits));
    const StringPool::Id* ids = storage.chunk_data(c);
    bool c_sparse = validity && validity->is_chunk_sparse(c);
    StorageIndexMapper mapper(validity ? &validity->chunk(c) : nullptr,
                              c_sparse);
    for (uint32_t row = 0; row < c_rows; ++row) {
      DictionaryIndex index = 0;
      if (mapper.HasValue(row)) {
        const uint32_t* found =
            dictionary.index_by_id.Find(ids[mapper.Take(row)].raw_id());
        PERFETTO_CHECK(found);
        index = static_cast<DictionaryIndex>(*found);
      }
      RETURN_IF_ERROR(output.AppendLE(index));
    }
  }
  size_t bytes = static_cast<size_t>(rows) * sizeof(DictionaryIndex);
  RETURN_IF_ERROR(
      output.AppendPadding(static_cast<size_t>(AlignToArrow(bytes)) - bytes));
  return output.Finish();
}

base::Status ArrowSerializer::WritePackedValues(uint32_t rows,
                                                const Column& column,
                                                const PreparedColumn& prepared,
                                                const WriteFn& write) {
  uint32_t valid = static_cast<uint32_t>(
      column.null_storage.GetNullBitVector().CountSetBits());
  BufferedOutput output(&scratch_, write);
  uint8_t ones[kArrowAlignment];
  memset(ones, 0xFF, sizeof(ones));
  for (uint32_t left = valid / kBitsPerByte; left;) {
    uint32_t count = std::min<uint32_t>(left, sizeof(ones));
    RETURN_IF_ERROR(output.Append(ones, count));
    left -= count;
  }
  if (valid % kBitsPerByte) {
    auto partial = static_cast<uint8_t>((1u << (valid % kBitsPerByte)) - 1);
    RETURN_IF_ERROR(output.Append(&partial, sizeof(partial)));
  }
  uint64_t validity_bytes = ValidityBufferSize(rows);
  RETURN_IF_ERROR(AppendZeros(
      AlignToArrow(validity_bytes) - ValidityBufferSize(valid), &output));
  const internal::ChunkedBits& validity =
      column.null_storage.GetNullBitVector();
  uint64_t width;
  if (prepared.storage_type.Is<core::String>()) {
    const DictionaryPlan& dictionary = dictionaries_[prepared.dictionary];
    const auto& storage = column.storage.unchecked_get<String>();
    for (uint32_t c = 0; c < validity.chunk_count(); ++c) {
      const StringPool::Id* ids = storage.chunk_data(c);
      bool c_sparse = validity.is_chunk_sparse(c);
      const BitVector& bv = validity.chunk(c);
      uint32_t c_size =
          c_sparse ? storage.chunk_size(c) : validity.chunk_size(c);
      for (uint32_t i = 0; i < c_size; ++i) {
        if (!c_sparse && !bv.is_set(i)) {
          continue;
        }
        const uint32_t* found = dictionary.index_by_id.Find(ids[i].raw_id());
        PERFETTO_CHECK(found);
        auto index = static_cast<DictionaryIndex>(*found);
        RETURN_IF_ERROR(output.AppendLE(index));
      }
    }
    width = sizeof(DictionaryIndex);
  } else {
    width = NumericSize(prepared.storage_type);
    for (uint32_t c = 0; c < validity.chunk_count(); ++c) {
      bool c_sparse = validity.is_chunk_sparse(c);
      uint32_t c_size = c_sparse ? NumericChunkSize(column.storage, c)
                                 : validity.chunk_size(c);
      if (c_size == 0) {
        continue;
      }
      const auto* source =
          static_cast<const uint8_t*>(column.storage.chunk_data(c));
      if (c_sparse) {
        if constexpr (PERFETTO_IS_LITTLE_ENDIAN()) {
          RETURN_IF_ERROR(
              output.Append(source, static_cast<size_t>(c_size * width)));
        } else {
          StorageIndexMapper mapper(nullptr, false);
          if (width == sizeof(uint64_t)) {
            RETURN_IF_ERROR(
                ScatterNumeric<uint64_t>(c_size, source, &mapper, &output));
          } else {
            PERFETTO_DCHECK(width == sizeof(uint32_t));
            RETURN_IF_ERROR(
                ScatterNumeric<uint32_t>(c_size, source, &mapper, &output));
          }
        }
      } else {
        const BitVector& bv = validity.chunk(c);
        for (uint32_t i = 0; i < c_size; ++i) {
          if (!bv.is_set(i)) {
            continue;
          }
          if constexpr (PERFETTO_IS_LITTLE_ENDIAN()) {
            RETURN_IF_ERROR(output.Append(source + i * width, width));
          } else if (width == sizeof(uint64_t)) {
            uint64_t v;
            memcpy(&v, source + i * width, sizeof(v));
            RETURN_IF_ERROR(output.AppendLE(v));
          } else {
            uint32_t v;
            memcpy(&v, source + i * width, sizeof(v));
            RETURN_IF_ERROR(output.AppendLE(v));
          }
        }
      }
    }
  }
  uint64_t bytes = rows * width;
  RETURN_IF_ERROR(AppendZeros(AlignToArrow(bytes) - valid * width, &output));
  return output.Finish();
}

// Phase 4: materialize the buffers planned by PlanBody(). Each logical column
// is encoded as validity followed by one fixed-width buffer holding either the
// numeric values or the dictionary indices.
base::Status ArrowSerializer::WriteBody(const Dataframe& dataframe,
                                        const WriteFn& write) {
  uint32_t rows = dataframe.row_count();
  for (const auto& prepared : prepared_columns_) {
    const auto& column = dataframe.column(prepared.dataframe_column);
    if (prepared.layout == Layout::kAllNull) {
      continue;
    }
    if (prepared.layout == Layout::kSparseValidity) {
      RETURN_IF_ERROR(WriteValidityBuffer(
          rows, column.null_storage.GetNullBitVector(), &scratch_, write));
      continue;
    }
    if (prepared.layout == Layout::kSparseValues) {
      RETURN_IF_ERROR(WritePackedValues(rows, column, prepared, write));
      continue;
    }
    const internal::ChunkedBits* validity = nullptr;
    if (prepared.nullable) {
      validity = &column.null_storage.GetNullBitVector();
      RETURN_IF_ERROR(WriteValidityBuffer(rows, *validity, &scratch_, write));
    }
    if (prepared.storage_type.Is<core::Id>()) {
      RETURN_IF_ERROR(WriteIdBuffer(rows, &scratch_, write));
    } else if (prepared.storage_type.Is<core::String>()) {
      RETURN_IF_ERROR(WriteDictionaryIndices(
          rows, column, validity, dictionaries_[prepared.dictionary], write));
    } else {
      RETURN_IF_ERROR(
          WriteNumericBuffer(rows, column, validity, &scratch_, write));
    }
  }
  return base::OkStatus();
}

base::Status ArrowSerializer::Write(const Dataframe& dataframe,
                                    const StringPool& pool,
                                    const WriteFn& write) {
  if (!prepared_dataframe_ || prepared_dataframe_ != &dataframe ||
      !dataframe.finalized() || prepared_string_pool_ != &pool ||
      dataframe.string_pool() != &pool ||
      prepared_mutations_ != dataframe.mutations()) {
    return base::ErrStatus("Dataframe changed after Arrow Prepare");
  }
  RETURN_IF_ERROR(Emit(write, header_.data(), header_.size()));
  for (const DictionaryPlan& dictionary : dictionaries_) {
    RETURN_IF_ERROR(
        Emit(write, dictionary.message.data(), dictionary.message.size()));
    if (compress_) {
      RETURN_IF_ERROR(Emit(write, dictionary.compressed_body.data(),
                           dictionary.compressed_body.size()));
    } else {
      RETURN_IF_ERROR(WriteDictionary(dictionary, pool, write));
    }
  }
  RETURN_IF_ERROR(Emit(write, batch_header_.data(), batch_header_.size()));
  if (compress_) {
    RETURN_IF_ERROR(
        Emit(write, compressed_body_.data(), compressed_body_.size()));
  } else {
    RETURN_IF_ERROR(WriteBody(dataframe, write));
  }
  return Emit(write, trailer_.data(), trailer_.size());
}

base::Status ArrowSerializer::CompressBodies(const Dataframe& dataframe,
                                             const StringPool& pool,
                                             BodyPlan* plan) {
  if (!zstd_) {
    zstd_ = std::make_unique<util::ZstdStreamCompressor>(kZstdLevel);
  }
  for (DictionaryPlan& dictionary : dictionaries_) {
    BufferCompressor compressor(dictionary.buffers, nullptr, zstd_.get(),
                                &dictionary.compressed_body);
    RETURN_IF_ERROR(WriteDictionary(dictionary, pool,
                                    [&](const uint8_t* data, size_t size) {
                                      return compressor.Write(data, size);
                                    }));
    ASSIGN_OR_RETURN(dictionary.buffers, compressor.Finish());
    dictionary.body_size = dictionary.compressed_body.size();
  }
  BufferCompressor compressor(plan->buffers, &plan->frame_splits, zstd_.get(),
                              &compressed_body_);
  RETURN_IF_ERROR(WriteBody(dataframe, [&](const uint8_t* data, size_t size) {
    return compressor.Write(data, size);
  }));
  ASSIGN_OR_RETURN(plan->buffers, compressor.Finish());
  plan->size = compressed_body_.size();
  return base::OkStatus();
}

}  // namespace perfetto::trace_processor::core::dataframe
