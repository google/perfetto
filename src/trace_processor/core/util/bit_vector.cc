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

#include "src/trace_processor/core/util/bit_vector.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"

namespace perfetto::trace_processor::core {
namespace {

constexpr uint64_t LowBits(uint32_t n) {
  return n == 64 ? std::numeric_limits<uint64_t>::max() : (1ull << n) - 1;
}

}  // namespace

ChunkBits ChunkBits::CreateFromBitmap(const uint8_t* bitmap, uint32_t count) {
  PERFETTO_DCHECK(count <= kBits);
  ChunkBits out;
  if (count == 0) {
    return out;
  }
  uint32_t num_bytes = (count + 7) >> 3;
  uint32_t num_words = (count + 63) >> 6;
  if constexpr (PERFETTO_IS_LITTLE_ENDIAN()) {
    memcpy(out.words_, bitmap, num_bytes);
  } else {
    for (uint32_t w = 0; w < num_words; ++w) {
      uint64_t word = 0;
      uint32_t byte_off = w * 8;
      uint32_t take = std::min(8u, num_bytes - byte_off);
      for (uint32_t b = 0; b < take; ++b) {
        word |= static_cast<uint64_t>(bitmap[byte_off + b]) << (b * 8);
      }
      out.words_[w] = word;
    }
  }
  if ((count & 63) != 0) {
    out.words_[num_words - 1] &= (1ull << (count & 63)) - 1;
  }
  return out;
}

uint32_t ChunkBits::CountSetBits() const {
  uint32_t total = 0;
  for (uint32_t w = 0; w < kWords; ++w) {
    total += static_cast<uint32_t>(PERFETTO_POPCOUNT(words_[w]));
  }
  return total;
}

uint32_t ChunkBits::CountSetBitsBefore(uint32_t bit) const {
  PERFETTO_DCHECK(bit < kBits);
  uint32_t word_idx = bit >> 6;
  uint32_t sum = 0;
  for (uint32_t w = 0; w < word_idx; ++w) {
    sum += static_cast<uint32_t>(PERFETTO_POPCOUNT(words_[w]));
  }
  return sum + count_set_bits_until_in_word(bit);
}

bool ChunkBits::AnyBitSet() const {
  uint64_t any = 0;
  for (uint32_t w = 0; w < kWords; ++w) {
    any |= words_[w];
  }
  return any != 0;
}

void ChunkBits::PrefixPopcountInto(uint32_t* out) const {
  uint32_t accum = 0;
  for (uint32_t w = 0; w < kWords; ++w) {
    out[w] = accum;
    accum += static_cast<uint32_t>(PERFETTO_POPCOUNT(words_[w]));
  }
}

void ChunkBits::FillBits(uint32_t at, uint32_t count, bool value) {
  PERFETTO_DCHECK(at + count <= kBits);
  if (count == 0) {
    return;
  }
  constexpr uint64_t kAll = std::numeric_limits<uint64_t>::max();
  uint32_t end = at + count;
  uint32_t first = at >> 6;
  uint32_t last = (end - 1) >> 6;
  uint64_t head = kAll << (at & 63);
  uint64_t tail = kAll >> (63 - ((end - 1) & 63));
  if (first == last) {
    head &= tail;
    tail = 0;
  }
  size_t whole = (last > first) ? ((last - first - 1) * sizeof(uint64_t)) : 0;
  if (value) {
    words_[first] |= head;
    memset(&words_[first + 1], 0xFF, whole);
    words_[last] |= tail;
  } else {
    words_[first] &= ~head;
    memset(&words_[first + 1], 0, whole);
    words_[last] &= ~tail;
  }
}

uint64_t ChunkBits::ReadBits(uint32_t bit, uint32_t n) const {
  PERFETTO_DCHECK(n > 0 && n <= 64 && bit + n <= kBits);
  uint32_t w = bit >> 6;
  uint32_t shift = bit & 63;
  uint64_t word = words_[w] >> shift;
  if (shift && shift + n > 64) {
    word |= words_[w + 1] << (64 - shift);
  }
  return word & LowBits(n);
}

bool ChunkBits::AllSet(uint32_t bit, uint32_t count) const {
  PERFETTO_DCHECK(bit + count <= kBits);
  for (uint32_t done = 0; done < count;) {
    uint32_t n = std::min(64u, count - done);
    if (ReadBits(bit + done, n) != LowBits(n)) {
      return false;
    }
    done += n;
  }
  return true;
}

void ChunkBits::OrBitsFrom(uint32_t at,
                           const ChunkBits& src,
                           uint32_t from,
                           uint32_t count) {
  PERFETTO_DCHECK(at + count <= kBits && from + count <= kBits);
  for (uint32_t done = 0; done < count;) {
    uint32_t n = std::min(64u, count - done);
    OrBits(at + done, src.ReadBits(from + done, n), n);
    done += n;
  }
}

void ChunkBits::AndBitsFrom(uint32_t at,
                            const ChunkBits& src,
                            uint32_t from,
                            uint32_t count) {
  PERFETTO_DCHECK(at + count <= kBits && from + count <= kBits);
  for (uint32_t done = 0; done < count;) {
    uint32_t n = std::min(64u, count - done);
    AndBits(at + done, src.ReadBits(from + done, n), n);
    done += n;
  }
}

void ChunkBits::CopyWordsFrom(const ChunkBits& src,
                              uint32_t from,
                              uint32_t count) {
  PERFETTO_DCHECK((from & 63) == 0 && count <= kBits && from + count <= kBits);
  memcpy(words_, src.words_ + (from >> 6),
         ((count + 63) >> 6) * sizeof(uint64_t));
}

void ChunkBits::AndWordsFrom(const ChunkBits& src,
                             uint32_t from,
                             uint32_t count) {
  PERFETTO_DCHECK((from & 63) == 0 && count <= kBits && from + count <= kBits);
  uint32_t n = (count + 63) >> 6;
  const uint64_t* src_words = src.words_ + (from >> 6);
  for (uint32_t i = 0; i < n; ++i) {
    words_[i] &= src_words[i];
  }
}

}  // namespace perfetto::trace_processor::core
