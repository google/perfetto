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

#include "src/trace_processor/core/dataframe/types.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <utility>

#include "perfetto/base/bits.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/variant.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/slab.h"

namespace perfetto::trace_processor::core::dataframe {

namespace internal {

template <typename T>
base::AlignedUniquePtr<T[]> AllocChunk(uint32_t len) {
  size_t bytes = static_cast<size_t>(len) * sizeof(T);
  size_t align = core::internal::SlabAlignment(bytes, alignof(T));
  return base::AlignedUniquePtr<T[]>(
      static_cast<T*>(base::AlignedAlloc(align, bytes)));
}

template <typename T>
void ChunkedStorage<T>::StartDenseChunk(uint32_t chunk) {
  if (chunk < chunks_.size() && chunks_[chunk]) {
    return;
  }
  if (chunk >= chunks_.size()) {
    chunks_.resize(chunk + 1);
  }
  chunks_[chunk] = AllocChunk<T>(kChunkSize);
}

template <typename T>
void ChunkedStorage<T>::Fill(uint32_t start_row, T value, uint32_t count) {
  uint32_t row = start_row;
  while (count > 0) {
    uint32_t offset = row & kChunkMask;
    if (offset == 0) {
      StartDenseChunk(row >> kChunkBits);
    }
    uint32_t n = std::min(count, kChunkSize - offset);
    std::fill_n(chunks_[row >> kChunkBits].get() + offset, n, value);
    row += n;
    count -= n;
  }
}

template <typename T>
void ChunkedStorage<T>::CompactChunk(uint32_t chunk,
                                     const ChunkBits& bv,
                                     uint32_t len) {
  T* data = chunks_[chunk].get();
  uint32_t write = 0;
  const uint64_t* words = bv.data();
  uint32_t num_words = (len + 63) >> 6;
  for (uint32_t w = 0; w < num_words; ++w) {
    uint64_t word = words[w];
    uint32_t base = w << 6;
    while (word != 0) {
      data[write++] = data[base + base::CountTrailZeros64(word)];
      word &= word - 1;
    }
  }
  TrimChunk(chunk, write);
}

template <typename T>
void ChunkedStorage<T>::ExpandChunk(uint32_t chunk,
                                    const ChunkBits& bv,
                                    uint32_t len) {
  auto dense = AllocChunk<T>(len);
  T* dst = dense.get();
  const T* src = chunks_[chunk].get();
  uint32_t read = 0;
  for (uint32_t i = 0; i < len; ++i) {
    dst[i] = bv.is_set(i) ? src[read++] : T{};
  }
  chunks_[chunk] = std::move(dense);
}

template <typename T>
void ChunkedStorage<T>::ResizeChunk(uint32_t chunk, uint32_t len) {
  while (chunks_.size() <= chunk) {
    chunks_.emplace_back();
  }
  if (len == 0) {
    chunks_[chunk].reset();
  } else {
    chunks_[chunk] = AllocChunk<T>(len);
  }
}

template <typename T>
void ChunkedStorage<T>::shrink_to_fit(uint32_t tail_len) {
  if (!chunks_.empty() && tail_len < kChunkSize && chunks_.back()) {
    TrimChunk(static_cast<uint32_t>(chunks_.size()) - 1, tail_len);
  }
  chunks_.shrink_to_fit();
}

template <typename T>
void ChunkedStorage<T>::clear() {
  if (!chunks_.empty() && chunks_[0]) {
    chunks_.resize(1);
  } else {
    chunks_.clear();
  }
}

template <typename T>
void ChunkedStorage<T>::TrimChunk(uint32_t c, uint32_t len) {
  if (len == 0) {
    chunks_[c].reset();
  } else {
    auto trimmed = AllocChunk<T>(len);
    memcpy(trimmed.get(), chunks_[c].get(), len * sizeof(T));
    chunks_[c] = std::move(trimmed);
  }
}

template class ChunkedStorage<uint32_t>;
template class ChunkedStorage<int32_t>;
template class ChunkedStorage<int64_t>;
template class ChunkedStorage<double>;
template class ChunkedStorage<StringPool::Id>;

ChunkedBits ChunkedBits::CreateWithSize(uint32_t total, bool value) {
  ChunkedBits out;
  for (uint32_t off = 0; off < total; off += kChunkSize) {
    uint32_t len = std::min(kChunkSize, total - off);
    out.AppendChunk(ChunkBits::CreateWithSize(len, value));
  }
  return out;
}

void ChunkedBits::AppendChunk(const ChunkBits& bv) {
  chunks_.push_back(std::make_unique<ChunkBits>(bv));
}

void ChunkedBits::StartNewChunk() {
  chunks_.push_back(std::make_unique<ChunkBits>());
}

void ChunkedBits::Fill(uint32_t start_row, bool bit, uint32_t count) {
  uint32_t row = start_row;
  while (count > 0) {
    uint32_t offset = row & kChunkMask;
    if (offset == 0) {
      StartNewChunk();
    }
    uint32_t n = std::min(count, kChunkSize - offset);
    if (bit) {
      chunks_[row >> kChunkBits]->FillBits(offset, n, true);
    }
    row += n;
    count -= n;
  }
}

bool ChunkedBits::AnyBitSet() const {
  for (const auto& c : chunks_) {
    if (c->AnyBitSet()) {
      return true;
    }
  }
  return false;
}

uint64_t ChunkedBits::CountSetBits() const {
  uint64_t total = 0;
  for (const auto& c : chunks_) {
    total += c->CountSetBits();
  }
  return total;
}

void ChunkedBits::shrink_to_fit() {
  chunks_.shrink_to_fit();
}

void ChunkedBits::clear() {
  chunks_.clear();
}

}  // namespace internal

void Column::InitSources(uint32_t row_count) {
  uint32_t chunk_count = (row_count + kChunkMask) >> kChunkBits;
  const auto* null_bv = null_storage.MaybeGetNullBitVector();
  const void* const* chunks = storage.raw_chunks();
  sources.resize(chunk_count);
  for (uint32_t ch = 0; ch < chunk_count; ++ch) {
    sources[ch] = {chunks ? chunks[ch] : nullptr,
                   null_bv ? &null_bv->chunk(ch) : nullptr,
                   chunks ? 0u : (ch << kChunkBits), false};
  }
}

void Column::CompactChunkIfSparse(uint32_t chunk, uint32_t len) {
  if (!null_storage.nullability().Is<Nullable>() || len != kChunkSize) {
    return;
  }
  const ChunkBits& bv = null_storage.GetNullBitVector().chunk(chunk);
  if (bv.CountSetBits() < internal::ChunkedBits::kSparseThreshold) {
    storage.VisitChunked([&](auto& s) { s.CompactChunk(chunk, bv, len); });
    sources[chunk].data = storage.chunk_data(chunk);
    sources[chunk].sparse = true;
  }
}

void Column::CompactSparseChunks(uint32_t row_count) {
  uint32_t full_chunks = row_count >> kChunkBits;
  for (uint32_t c = 0; c < full_chunks; ++c) {
    CompactChunkIfSparse(c, kChunkSize);
  }
}

bool Column::HasSparseChunks() const {
  for (const GatherSource& s : sources) {
    if (s.sparse) {
      return true;
    }
  }
  return false;
}

const void* const* Storage::raw_chunks() const {
  switch (type_.index()) {
    case StorageType::GetTypeIndex<core::Id>():
      return nullptr;
    case StorageType::GetTypeIndex<core::Uint32>():
      return base::unchecked_get<Storage::Uint32>(data_).raw_chunks();
    case StorageType::GetTypeIndex<core::Int32>():
      return base::unchecked_get<Storage::Int32>(data_).raw_chunks();
    case StorageType::GetTypeIndex<core::Int64>():
      return base::unchecked_get<Storage::Int64>(data_).raw_chunks();
    case StorageType::GetTypeIndex<core::Double>():
      return base::unchecked_get<Storage::Double>(data_).raw_chunks();
    case StorageType::GetTypeIndex<core::String>():
      return base::unchecked_get<Storage::String>(data_).raw_chunks();
    default:
      PERFETTO_FATAL("Should not reach here");
  }
}

uint32_t Storage::chunk_count() const {
  switch (type_.index()) {
    case StorageType::GetTypeIndex<core::Id>():
      return (base::unchecked_get<Storage::Id>(data_).size + kChunkSize - 1) >>
             kChunkBits;
    case StorageType::GetTypeIndex<core::Uint32>():
      return base::unchecked_get<Storage::Uint32>(data_).chunk_count();
    case StorageType::GetTypeIndex<core::Int32>():
      return base::unchecked_get<Storage::Int32>(data_).chunk_count();
    case StorageType::GetTypeIndex<core::Int64>():
      return base::unchecked_get<Storage::Int64>(data_).chunk_count();
    case StorageType::GetTypeIndex<core::Double>():
      return base::unchecked_get<Storage::Double>(data_).chunk_count();
    case StorageType::GetTypeIndex<core::String>():
      return base::unchecked_get<Storage::String>(data_).chunk_count();
    default:
      PERFETTO_FATAL("Should not reach here");
  }
}

}  // namespace perfetto::trace_processor::core::dataframe
