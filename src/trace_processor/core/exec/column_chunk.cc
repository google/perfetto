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

#include "src/trace_processor/core/exec/column_chunk.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <type_traits>
#include <vector>

#include "perfetto/base/build_config.h"
#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/filter_kernels.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/slab.h"

#if PERFETTO_BUILDFLAG(PERFETTO_X64_CPU_OPT)
#include <immintrin.h>
#endif

namespace perfetto::trace_processor::core::exec {
namespace {

#if PERFETTO_BUILDFLAG(PERFETTO_X64_CPU_OPT)

// Compares eight values to `value` and returns a bitmask with bit i set if
// `values[i] == value`.
PERFETTO_ALWAYS_INLINE uint32_t EqualEight(const uint32_t* values,
                                           uint32_t value) {
  __m256i eight = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(values));
  __m256i equal =
      _mm256_cmpeq_epi32(eight, _mm256_set1_epi32(static_cast<int>(value)));
  return static_cast<uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(equal)));
}

// For each 4-bit mask, the positions of its set bits, lowest first, packed one
// per byte. For example, mask 0b1010 maps to bytes {1, 3}.
constexpr uint32_t kPositions[16] = {
    0x00000000, 0x00000000, 0x00000001, 0x00000100, 0x00000002, 0x00000200,
    0x00000201, 0x00020100, 0x00000003, 0x00000300, 0x00000301, 0x00030100,
    0x00000302, 0x00030200, 0x00030201, 0x03020100};

// Writes `first + i` to `out` for each bit i set in the 8-bit mask `bits`,
// lowest first. This is the left-packing trick from Peter Cordes' answer at
// https://stackoverflow.com/a/36951611, but with a lookup table instead of
// BMI2's pdep/pext, which are slow on older AMD CPUs. Each half of the mask is
// looked up separately, and the high half's positions are shifted to land
// after the low half's.
// Always writes eight entries; only the first popcount(bits) are meaningful.
PERFETTO_ALWAYS_INLINE void WriteEight(uint32_t bits,
                                       uint32_t first,
                                       uint16_t* out) {
  uint32_t low = bits & 0xf;
  uint64_t at = kPositions[low] | uint64_t{kPositions[bits >> 4] + 0x04040404u}
                                      << (8 * PERFETTO_POPCOUNT(low));
  __m128i rows = _mm_cvtepu8_epi16(_mm_cvtsi64_si128(static_cast<int64_t>(at)));
  rows = _mm_add_epi16(rows, _mm_set1_epi16(static_cast<int16_t>(first)));
  _mm_storeu_si128(reinterpret_cast<__m128i*>(out), rows);
}

#endif  // PERFETTO_BUILDFLAG(PERFETTO_X64_CPU_OPT)

}  // namespace

void Selection::Keep(base::Span<const uint32_t> positions) {
  auto count = static_cast<uint32_t>(positions.size());
  PERFETTO_DCHECK(count <= size_);
  if (count == size_) {
    // Increasing, they can only be every position.
    return;
  }
  if (count == 0 || positions.b[count - 1] == count - 1) {
    // Increasing and ending at count - 1, they are the first `count`: the
    // rows kept stay as they are, a prefix if they were one, so readers keep
    // their contiguous paths.
    size_ = count;
    return;
  }
  if (prefix_) {
    for (uint32_t i = 0; i < count; ++i) {
      indices_[i] = static_cast<uint16_t>(positions.b[i]);
    }
  } else {
    // Each index is written at or before where it is read from.
    for (uint32_t i = 0; i < count; ++i) {
      PERFETTO_DCHECK(positions.b[i] < size_ &&
                      (i == 0 || positions.b[i - 1] < positions.b[i]));
      indices_[i] = indices_[positions.b[i]];
    }
  }
  size_ = count;
  prefix_ = false;
}

void Selection::KeepRows(base::Span<const uint32_t> rows) {
  auto count = static_cast<uint32_t>(rows.size());
  PERFETTO_DCHECK(count <= size_);
  if (count == size_) {
    // Kept already, they can only be every row kept.
    return;
  }
  size_ = count;
  if (prefix_ && (count == 0 || rows.b[count - 1] == count - 1)) {
    // Kept in order from a prefix, and ending at count - 1, they are the
    // first `count`.
    return;
  }
  Reorder(rows);
}

void Selection::Reorder(base::Span<const uint32_t> rows) {
  auto count = static_cast<uint32_t>(rows.size());
  PERFETTO_DCHECK(count <= size_);
  bool prefix = true;
  for (uint32_t i = 0; i < count; ++i) {
    PERFETTO_DCHECK(rows.b[i] < rows_);
    prefix &= rows.b[i] == i;
    indices_[i] = static_cast<uint16_t>(rows.b[i]);
  }
  size_ = count;
  prefix_ = prefix;
}

void Selection::KeepMatching(const uint32_t* values,
                             uint32_t value,
                             bool equal) {
  uint32_t n = 0;
  if (prefix_) {
    uint32_t i = 0;
#if PERFETTO_BUILDFLAG(PERFETTO_X64_CPU_OPT)
    // Eight rows at a time. Writing never gets
    // ahead of reading, so it can't run past size_.
    uint32_t flip = equal ? 0 : 0xff;
    for (; i + 8 <= size_; i += 8) {
      uint32_t bits = EqualEight(values + i, value) ^ flip;
      WriteEight(bits, i, indices_ + n);
      n += static_cast<uint32_t>(PERFETTO_POPCOUNT(bits));
    }
#endif
    for (; i < size_; ++i) {
      indices_[n] = static_cast<uint16_t>(i);
      n += (values[i] == value) == equal;
    }
    // The kept rows are increasing. If the last is n - 1, they must be exactly
    // rows 0 to n - 1, which is still a prefix.
    prefix_ = n == 0 || indices_[n - 1] == n - 1;
  } else {
    for (uint32_t i = 0; i < size_; ++i) {
      uint16_t row = indices_[i];
      indices_[n] = row;
      n += (values[row] == value) == equal;
    }
  }
  size_ = n;
}

void Selection::Reverse() {
  if (size_ <= 1) {
    return;
  }
  if (prefix_) {
    for (uint32_t i = 0; i < size_; ++i) {
      indices_[i] = static_cast<uint16_t>(size_ - 1 - i);
    }
    prefix_ = false;
  } else {
    std::reverse(indices_, indices_ + size_);
  }
}

void Selection::KeepRange(uint32_t first, uint32_t count) {
  PERFETTO_DCHECK(first + count <= size_);
  if (first != 0) {
    if (prefix_) {
      for (uint32_t i = 0; i < count; ++i) {
        indices_[i] = static_cast<uint16_t>(first + i);
      }
    } else {
      memmove(indices_, indices_ + first, count * sizeof(indices_[0]));
    }
    prefix_ = false;
  }
  size_ = count;
}

void Selection::CopyFrom(const Selection& other) {
  rows_ = other.rows_;
  size_ = other.size_;
  prefix_ = other.prefix_;
  if (!prefix_) {
    memcpy(indices_, other.indices_, size_ * sizeof(indices_[0]));
  }
}

namespace {

static_assert(std::is_trivially_copyable_v<Variant>);
static_assert(sizeof(StringPool::Id) == sizeof(uint32_t));

// Calls `copy` with the width of `view`'s values, as a constant. Values are
// copied as bytes, so types of the same width share one copy loop.
template <typename Copy>
void DispatchOnWidth(const ColumnView& view, Copy copy) {
  switch (ValueWidth(view)) {
    case sizeof(uint32_t):
      copy(std::integral_constant<uint32_t, sizeof(uint32_t)>{});
      break;
    case sizeof(int64_t):
      copy(std::integral_constant<uint32_t, sizeof(int64_t)>{});
      break;
    default:
      copy(std::integral_constant<uint32_t, sizeof(Variant)>{});
      break;
  }
}

// Copies the values of `view` stored at `index(i)`, for each i below `count`,
// into `chunk` from `offset`. Each value is `kWidth` bytes.
template <uint32_t kWidth, typename Index>
void CopyIndexed(const ColumnView& view,
                 Index index,
                 uint32_t count,
                 uint32_t offset,
                 ColumnChunk& chunk) {
  uint8_t* dest = chunk.Values<uint8_t>() + uint64_t{offset} * kWidth;
  if constexpr (kWidth == sizeof(uint32_t)) {
    // A sequence column has no storage: each value is where it is stored.
    if (view.kind().Is<ColumnView::SequenceColumn>()) {
      for (uint32_t i = 0; i < count; ++i) {
        uint32_t value = index(i);
        memcpy(dest + i * kWidth, &value, kWidth);
      }
      return;
    }
  }
  const auto* data = static_cast<const uint8_t*>(view.data());
  for (uint32_t i = 0; i < count; ++i) {
    memcpy(dest + i * kWidth, data + uint64_t{index(i)} * kWidth, kWidth);
  }
}

// Writes whether each of `count` rows holds a value into `validity` from
// `offset`, a word of bits at a time: row i's is `valid(i)`.
template <typename Valid>
void WriteValidity(Valid valid,
                   uint32_t count,
                   uint32_t offset,
                   BitVector& validity) {
  validity.FillBits(offset, count, false);
  for (uint32_t begin = 0; begin < count; begin += 64) {
    uint32_t n = std::min(64u, count - begin);
    uint64_t word = 0;
    for (uint32_t i = 0; i < n; ++i) {
      word |= uint64_t{valid(begin + i)} << i;
    }
    validity.OrBits(offset + begin, word, n);
  }
}

// For each row r in `kept`, copies the value stored at `places[r]` in
// `sources` to row r of `dest`. Each value is `kWidth` bytes. This is a
// function rather than a lambda: through a closure, the compiler would assume
// the bytes written could alias the arguments and reload them every row.
// Sequences are only checked for when `kSequence` is set, so gathering any
// other column has no per-row branch for them.
// Gathers values from `sources` at `places[kept[i]]` into `dest`. Prefetches
// kPrefetch rows ahead to hide DRAM latency on random-access gathers (joins,
// sorted outputs). Sequences are checked only when `kSequence` is set.
template <uint32_t kWidth, bool kSequence>
void GatherValues(const GatherSource* sources,
                  const uint32_t* places,
                  const uint16_t* kept,
                  uint32_t kept_count,
                  uint8_t* dest) {
  constexpr uint32_t kPrefetch = 16;
  for (uint32_t i = 0; i < kept_count; ++i) {
#if defined(__GNUC__) || defined(__clang__)
    if (i + kPrefetch < kept_count) {
      uint32_t p_place = places[kept[i + kPrefetch]];
      const GatherSource& p_src = sources[p_place >> kPlaceRowBits];
      if (!kSequence || p_src.data) {
        uint32_t p_idx = p_src.start + (p_place & kPlaceRowMask);
        __builtin_prefetch(
            static_cast<const uint8_t*>(p_src.data) + uint64_t{p_idx} * kWidth,
            0, 1);
      }
    }
#endif
    uint32_t r = kept[i];
    uint32_t place = places[r];
    const GatherSource& source = sources[place >> kPlaceRowBits];
    uint32_t index = source.start + (place & kPlaceRowMask);
    if constexpr (kSequence) {
      // A sequence stores no values: a row's value is its index.
      if (!source.data) {
        memcpy(dest + r * kWidth, &index, kWidth);
        continue;
      }
    }
    memcpy(dest + r * kWidth,
           static_cast<const uint8_t*>(source.data) + uint64_t{index} * kWidth,
           kWidth);
  }
}

// Gathers a sparse-null column on demand, translating each valid logical row
// through popcount into its compact storage slot instead of expanding the
// entire build-side column upfront.
template <uint32_t kWidth>
void GatherSparseValues(const GatherSource* sources,
                        const uint32_t* places,
                        const uint16_t* kept,
                        uint32_t kept_count,
                        uint8_t* dest,
                        BitVector* validity) {
  validity->ClearAllBits();
  for (uint32_t i = 0; i < kept_count; ++i) {
    uint32_t r = kept[i];
    uint32_t place = places[r];
    const GatherSource& source = sources[place >> kPlaceRowBits];
    uint32_t index = source.start + (place & kPlaceRowMask);
    uint8_t* out = dest + uint64_t{r} * kWidth;
    if (source.validity && !source.validity->is_set(index)) {
      memset(out, 0, kWidth);
      continue;
    }
    validity->set(r);
    uint32_t at = source.popcount ? filter::IndexToStorageIndex<SparseNull>(
                                        index, source.validity, source.popcount)
                                  : index;
    if (source.data) {
      memcpy(out,
             static_cast<const uint8_t*>(source.data) + uint64_t{at} * kWidth,
             kWidth);
    } else {
      memcpy(out, &at, sizeof(at));
    }
  }
}

}  // namespace

void ColumnChunk::CopyFrom(const RowBatch& batch,
                           uint32_t column,
                           uint32_t offset) {
  const ColumnView& view = batch.column(column);
  PERFETTO_DCHECK(uint64_t{ValueWidth(view)} * kMaxBatchRows <= storage.size());
  const Selection& selection = batch.selection();
  uint32_t start = view.start();
  uint32_t count = batch.size();
  SizeValidity();
  const BitVector* source = view.validity();
  if (!selection.prefix()) {
    const uint16_t* kept = selection.indices();
    auto index = [start, kept](uint32_t i) { return start + kept[i]; };
    DispatchOnWidth(view, [&](auto width) {
      CopyIndexed<decltype(width)::value>(view, index, count, offset, *this);
    });
    if (source) {
      WriteValidity([&](uint32_t i) { return source->is_set(index(i)); }, count,
                    offset, validity);
    } else {
      validity.FillBits(offset, count, true);
    }
    return;
  }
  // The rows kept are the window's first: one run of values.
  if (view.kind().Is<ColumnView::SequenceColumn>()) {
    uint32_t* dest = Values<uint32_t>() + offset;
    for (uint32_t i = 0; i < count; ++i) {
      dest[i] = start + i;
    }
  } else {
    uint32_t width = ValueWidth(view);
    memcpy(Values<uint8_t>() + uint64_t{offset} * width,
           static_cast<const uint8_t*>(view.data()) + uint64_t{start} * width,
           uint64_t{count} * width);
  }
  if (source) {
    validity.FillBits(offset, count, false);
    validity.OrBitsFrom(offset, *source, start, count);
  } else {
    validity.FillBits(offset, count, true);
  }
}

void ColumnChunk::Gather(const ColumnView& like,
                         const GatherSource* sources,
                         const uint32_t* places,
                         const uint16_t* kept,
                         uint32_t kept_count,
                         uint32_t count,
                         bool nullable,
                         bool sequence,
                         bool sparse) {
  PERFETTO_DCHECK(uint64_t{ValueWidth(like)} * kMaxBatchRows <= storage.size());
  if (sparse) {
    SizeValidity();
    validity.FillBits(0, count, false);
    if (ValueWidth(like) == sizeof(uint32_t)) {
      GatherSparseValues<sizeof(uint32_t)>(sources, places, kept, kept_count,
                                           Values<uint8_t>(), &validity);
    } else {
      PERFETTO_DCHECK(ValueWidth(like) == sizeof(int64_t));
      GatherSparseValues<sizeof(int64_t)>(sources, places, kept, kept_count,
                                          Values<uint8_t>(), &validity);
    }
    return;
  }
  if (sequence) {
    // Only Id columns are sequences, and they're 32-bit.
    PERFETTO_DCHECK(ValueWidth(like) == sizeof(uint32_t));
    GatherValues<sizeof(uint32_t), true>(sources, places, kept, kept_count,
                                         Values<uint8_t>());
  } else {
    DispatchOnWidth(like, [&](auto width) {
      GatherValues<decltype(width)::value, false>(
          sources, places, kept, kept_count, Values<uint8_t>());
    });
  }

  SizeValidity();
  if (!nullable) {
    validity.FillBits(0, count, true);
    return;
  }
  validity.FillBits(0, count, false);
  for (uint32_t i = 0; i < kept_count; ++i) {
    uint32_t place = places[kept[i]];
    const GatherSource& source = sources[place >> kPlaceRowBits];
    if (!source.validity ||
        source.validity->is_set(source.start + (place & kPlaceRowMask))) {
      validity.set(kept[i]);
    }
  }
}

void ColumnChunk::GrowValidity() {
  validity.resize(kMaxBatchRows);
}

ColumnView ColumnChunk::View(const ColumnView& source, bool nullable) const {
  if (source.kind().Is<ColumnView::VariantColumn>()) {
    return ColumnView::Variants(Values<Variant>());
  }
  return ColumnView::Reference(source.type(), storage.data(),
                               nullable ? &validity : nullptr);
}

BufferPool::BufferPool() = default;

BufferPool::~BufferPool() {
#if PERFETTO_DCHECK_IS_ON()
  for (const auto& block : blocks_) {
    PERFETTO_DCHECK(block->references == 0);
  }
#endif
}

ColumnBuffer::Block* BufferPool::NewBlock(uint32_t width_class) {
  blocks_.push_back(std::make_unique<ColumnBuffer::Block>());
  ColumnBuffer::Block* block = blocks_.back().get();
  block->pool = this;
  block->width_class = width_class;
  uint64_t bytes = uint64_t{kMaxBatchRows} * (4u << width_class);
  block->chunk.storage = Slab<uint8_t>::Alloc(bytes);
  // A null's slot is compared before it is dropped, so it must hold a value.
  memset(block->chunk.storage.data(), 0, bytes);
  allocated_bytes_ += bytes;
  return block;
}

}  // namespace perfetto::trace_processor::core::exec
