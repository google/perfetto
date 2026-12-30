/*
 * Copyright (C) 2025 The Android Open Source Project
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

#ifndef SRC_TRACE_PROCESSOR_CORE_UTIL_BIT_VECTOR_H_
#define SRC_TRACE_PROCESSOR_CORE_UTIL_BIT_VECTOR_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

#include "perfetto/base/bits.h"
#include "perfetto/base/build_config.h"
#include "perfetto/base/compiler.h"
#include "perfetto/base/endian.h"
#include "perfetto/base/logging.h"
#include "perfetto/public/compiler.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/slab.h"

namespace perfetto::trace_processor::core {

// A word with its low `n` (0..=64) bits set.
PERFETTO_ALWAYS_INLINE constexpr uint64_t LowBits(uint64_t n) {
  return n == 64 ? ~uint64_t{0} : (uint64_t{1} << n) - 1;
}

// A space-efficient vector for storing and manipulating bit values.
//
// BitVector provides a memory-efficient alternative to vectors of boolean
// values, packing 64 boolean values into a single 64-bit word. This class
// offers efficient operations for common bit manipulation tasks including:
//
// - Setting, clearing, and testing individual bits
// - Efficient iteration over set/unset bits
// - Population counting within bit ranges
// - Filtering operations based on bit patterns
//
// Performance advantages over std::vector<bool> or other alternatives:
// - No branching in the hot path for most operations
// - Uses bitwise operations for maximum efficiency
// - Aligned storage for better memory access patterns
// - Specialized bit manipulation algorithms optimized for performance
struct BitVector {
 public:
  // The integer type holding the bits.
  using Word = uint64_t;

  static constexpr uint64_t kWordBits = sizeof(Word) * 8;

  // Default constructor creates an empty bit vector.
  BitVector() = default;

  // Movable but not copyable.
  BitVector(BitVector&&) = default;
  BitVector& operator=(BitVector&&) = default;
  BitVector(const BitVector&) = delete;
  BitVector& operator=(const BitVector&) = delete;

  // Allocates a new BitVector with `size` unset bits.
  //
  // size: Size for how many bits to add to the BitVector.
  // Returns a BitVector with the given size and with all bits set to `value`.
  static BitVector CreateWithSize(uint64_t size, bool value = false) {
    if (size == 0) {
      return {};
    }
    auto words =
        FlexVector<Word>::CreateWithSize((size + kWordBits - 1) / kWordBits);
    memset(words.data(), value ? 0xFF : 0, words.size() * sizeof(Word));
    // Clear any bits past `size`.
    if (size % kWordBits != 0u) {
      words.back() &= (Word{1} << (size % kWordBits)) - 1;
    }
    PERFETTO_DCHECK(size <= words.size() * kWordBits);
    return BitVector(std::move(words), size);
  }

  // Takes |words|, holding bit i at bit i % 64 of word i / 64, as a BitVector
  // of |size| bits.
  static BitVector CreateFromWords(FlexVector<uint64_t> words, uint64_t size) {
    PERFETTO_DCHECK(words.size() == (size + 63u) / 64u);
    if (size % 64u != 0u) {
      words.back() &= (1ull << (size % 64u)) - 1ull;
    }
    return BitVector(std::move(words), size);
  }

  // The words holding the bits, bit i at bit i % 64 of word i / 64.
  Word* data() { return words_.data(); }
  const Word* data() const { return words_.data(); }

  // Returns word |i| in little-endian byte order.
  Word GetLEWord(uint64_t i) const {
    PERFETTO_DCHECK(i < words_.size());
    return base::HostToLE(words_[i]);
  }

  // Returns the number of set bits in the vector.
  PERFETTO_ALWAYS_INLINE uint64_t CountSetBits() const {
    uint64_t count = 0;
    for (uint64_t i = 0; i < (size_ + 63ull) / 64ull; ++i) {
      count += static_cast<uint64_t>(PERFETTO_POPCOUNT(words_[i]));
    }
    return count;
  }

  // Returns whether any bit in the vector is set.
  PERFETTO_ALWAYS_INLINE bool AnyBitSet() const {
    for (uint64_t i = 0; i < (size_ + 63ull) / 64ull; ++i) {
      if (words_[i]) {
        return true;
      }
    }
    return false;
  }

  // Adds a bit to the end of the vector.
  //
  // bit: The boolean value to add to the end of the BitVector.
  PERFETTO_ALWAYS_INLINE void push_back(bool bit) {
    if (PERFETTO_UNLIKELY(size_ % 64ull == 0ull)) {
      words_.push_back(0ull);
    }
    words_[size_ / 64ull] |= static_cast<uint64_t>(bit) << (size_ % 64ull);
    ++size_;
  }

  // Appends 64 bits to a word-aligned vector, least significant bit first.
  // Callers building a bitmap in words can resize the last partial word away.
  PERFETTO_ALWAYS_INLINE void AppendWord(uint64_t word) {
    PERFETTO_DCHECK(size_ % 64 == 0);
    words_.push_back(word);
    size_ += 64;
  }

  // Adds n bits with the given value to the end of the vector.
  PERFETTO_ALWAYS_INLINE void push_back_multiple(bool bit, uint64_t count) {
    // TODO(lalitm): This is not the most efficient way to do this, but
    // it is simple and works for now. Consider optimizing this later.
    for (uint64_t i = 0; i < count; ++i) {
      push_back(bit);
    }
  }

  // Changes the value of a bit at the specified index.
  //
  // i: The index of the bit to change.
  // bit: The new boolean value.
  PERFETTO_ALWAYS_INLINE void change(uint64_t i, bool bit) {
    PERFETTO_DCHECK(i < size_);
    uint64_t n = i % 64ull;
    words_[i / 64ull] =
        (words_[i / 64ull] & ~(1ull << n)) | (static_cast<uint64_t>(bit) << n);
  }

  // Changes the value of a bit that is known to be currently unset.
  // This is more efficient than change() when the current bit value is known to
  // be 0.
  //
  // i: The index of the bit to change.
  // bit: The new boolean value.
  PERFETTO_ALWAYS_INLINE void change_assume_unset(size_t i, bool bit) {
    PERFETTO_DCHECK(i < size_);
    uint64_t n = i % 64ull;
    words_[i / 64ull] |= static_cast<uint64_t>(bit) << n;
  }

  // Sets the bit at the specified position to true.
  //
  // i: The index of the bit to set.
  PERFETTO_ALWAYS_INLINE void set(uint64_t i) {
    PERFETTO_DCHECK(i < size_);
    words_[i / 64ull] |= 1ull << (i % 64ull);
  }

  // Sets the bit at the specified position to false.
  //
  // i: The index of the bit to clear.
  PERFETTO_ALWAYS_INLINE void clear(uint64_t i) {
    PERFETTO_DCHECK(i < size_);
    words_[i / 64ull] &= ~(1ull << (i % 64ull));
  }

  // Checks if the bit at the specified position is set.
  //
  // i: The index of the bit to check.
  // Returns true if the bit is set, false otherwise.
  PERFETTO_ALWAYS_INLINE bool is_set(uint64_t i) const {
    PERFETTO_DCHECK(i < size_);
    return (words_[i / 64ull] >> (i % 64ull)) & 1ull;
  }

  // Counts how many bits are set in the same word up to a given position.
  //
  // i: The index position to check up to.
  // Returns the number of set bits in the same 64-bit word as the bit at
  // position i up to position in word (i % 64).
  PERFETTO_ALWAYS_INLINE uint64_t
  count_set_bits_until_in_word(uint64_t i) const {
    PERFETTO_DCHECK(i < size_);
    return static_cast<uint64_t>(
        PERFETTO_POPCOUNT(words_[i / 64ull] & ((1ull << (i % 64ull)) - 1ull)));
  }

  // Counts how many bits are set in the same word as the bit position `i`.
  //
  // i: The index position of the word of interest.
  // Returns the number of set bits in the same 64-bit word as the bit at
  // position i.
  PERFETTO_ALWAYS_INLINE uint64_t count_set_bits_in_word(uint64_t i) const {
    return static_cast<uint64_t>(PERFETTO_POPCOUNT(words_[i / 64ull]));
  }

  // Computes the prefix sum of set bits for each 64-bit word.
  //
  // Returns a Slab containing the prefix sum counts.
  PERFETTO_ALWAYS_INLINE Slab<uint32_t> PrefixPopcount() const {
    Slab<uint32_t> res = Slab<uint32_t>::Alloc((size_ + 63ull) / 64ull);
    ComputePrefixPopcount(res.data());
    return res;
  }

  PERFETTO_ALWAYS_INLINE FlexVector<uint32_t> PrefixPopcountFlexVector() const {
    auto res = FlexVector<uint32_t>::CreateWithSize((size_ + 63ull) / 64ull);
    ComputePrefixPopcount(res.data());
    return res;
  }

  // Creates a deep copy of this BitVector using word-level memcpy.
  BitVector Clone() const {
    if (size_ == 0) {
      return {};
    }
    auto words =
        FlexVector<Word>::CreateWithSize((size_ + kWordBits - 1) / kWordBits);
    memcpy(words.data(), words_.data(), words.size() * sizeof(Word));
    return BitVector(std::move(words), size_);
  }

  // Clears all bits in the vector, resetting it to an empty state.
  void clear() {
    words_.clear();
    size_ = 0;
  }

  // Sets all bits to zero without changing the size.
  void ClearAllBits() {
    memset(words_.data(), 0, words_.size() * sizeof(uint64_t));
  }

  // Resizes the vector to the specified size. If shrinking, bits past the new
  // size are cleared. If growing, new bits are set to the given value.
  void resize(uint64_t new_size, bool value = false) {
    uint64_t new_words = (new_size + 63) / 64;
    words_.resize(new_words);
    if (new_size > size_) {
      // Set new bits to value.
      uint64_t fill = value ? ~0ull : 0ull;
      for (uint64_t i = (size_ + 63) / 64; i < new_words; ++i) {
        words_[i] = fill;
      }
      // Handle partial word at old size boundary.
      if (size_ % 64 != 0) {
        uint64_t mask = ~((1ull << (size_ % 64)) - 1);
        if (value) {
          words_[size_ / 64] |= mask;
        } else {
          words_[size_ / 64] &= ~mask;
        }
      }
    }
    // Clear bits past new_size in the last word.
    if (new_size % 64 != 0 && new_words > 0) {
      words_[new_words - 1] &= (1ull << (new_size % 64)) - 1;
    }
    size_ = new_size;
  }

  // Shrinks the memory allocated by the vector to be as small as possible while
  // still maintaining the invariants of the class.
  void shrink_to_fit() { words_.shrink_to_fit(); }

  // Returns the number of bits in the vector.
  PERFETTO_ALWAYS_INLINE uint64_t size() const { return size_; }

  // Returns the number of bits the vector can hold without allocating.
  uint64_t capacity() const { return words_.capacity() * kWordBits; }

 private:
  // Constructor used by Alloc.
  explicit BitVector(FlexVector<Word> data, uint64_t size)
      : words_(std::move(data)), size_(size) {}

  // Helper to compute prefix popcount into an output buffer.
  PERFETTO_ALWAYS_INLINE void ComputePrefixPopcount(uint32_t* out) const {
    uint32_t accum = 0;
    for (uint32_t i = 0; i < (size_ + 63ull) / 64ull; ++i) {
      out[i] = accum;
      accum += static_cast<uint32_t>(PERFETTO_POPCOUNT(words_[i]));
    }
  }

  // The underlying storage as 64-bit words.
  FlexVector<Word> words_;

  // Number of bits in the vector.
  uint64_t size_ = 0;
};

// Fixed 2048-bit (32-word) bitmap for one columnar chunk.
// Invariant: bits at indices >= the chunk's logical length are always 0.
struct ChunkBits {
  static constexpr uint32_t kBits = 2048;
  static constexpr uint32_t kWords = kBits / 64;

  static ChunkBits CreateWithSize(uint32_t count, bool value = false) {
    ChunkBits out;
    if (value && count > 0) {
      out.FillBits(0, count, true);
    }
    return out;
  }

  static ChunkBits CreateFromBitmap(const uint8_t* bitmap, uint32_t count);

  PERFETTO_ALWAYS_INLINE bool is_set(uint64_t i) const {
    PERFETTO_DCHECK(i < kBits);
    return (words_[i >> 6] >> (i & 63)) & 1ull;
  }
  PERFETTO_ALWAYS_INLINE void set(uint64_t i) {
    PERFETTO_DCHECK(i < kBits);
    words_[i >> 6] |= 1ull << (i & 63);
  }
  PERFETTO_ALWAYS_INLINE void clear(uint64_t i) {
    PERFETTO_DCHECK(i < kBits);
    words_[i >> 6] &= ~(1ull << (i & 63));
  }
  PERFETTO_ALWAYS_INLINE void set_if(uint64_t i, bool v) {
    PERFETTO_DCHECK(i < kBits);
    words_[i >> 6] |= uint64_t{v} << (i & 63);
  }
  PERFETTO_ALWAYS_INLINE void change(uint64_t i, bool v) {
    PERFETTO_DCHECK(i < kBits);
    uint64_t bit = 1ull << (i & 63);
    words_[i >> 6] = (words_[i >> 6] & ~bit) | (v ? bit : 0ull);
  }
  PERFETTO_ALWAYS_INLINE void ClearAllBits() {
    memset(words_, 0, sizeof(words_));
  }
  void EndRun(uint64_t) { ClearAllBits(); }

  PERFETTO_ALWAYS_INLINE uint32_t
  count_set_bits_until_in_word(uint32_t i) const {
    uint64_t mask = (1ull << (i & 63)) - 1;
    return static_cast<uint32_t>(PERFETTO_POPCOUNT(words_[i >> 6] & mask));
  }

  uint32_t CountSetBits() const;
  uint32_t CountSetBitsBefore(uint32_t bit) const;
  bool AnyBitSet() const;
  void PrefixPopcountInto(uint32_t* out) const;

  void FillBits(uint32_t at, uint32_t count, bool value);

  PERFETTO_ALWAYS_INLINE void OrBits(uint32_t at, uint64_t word, uint32_t n) {
    PERFETTO_DCHECK(n <= 64 && at + n <= kBits);
    PERFETTO_DCHECK(n == 64 || (word >> n) == 0);
    uint32_t shift = at & 63;
    words_[at >> 6] |= word << shift;
    if (shift && shift + n > 64) {
      words_[(at >> 6) + 1] |= word >> (64 - shift);
    }
  }

  PERFETTO_ALWAYS_INLINE void AndBits(uint32_t at, uint64_t word, uint32_t n) {
    PERFETTO_DCHECK(n <= 64 && at + n <= kBits);
    PERFETTO_DCHECK(n == 64 || (word >> n) == 0);
    uint64_t cleared = (n == 64 ? ~0ull : ((1ull << n) - 1)) & ~word;
    uint32_t shift = at & 63;
    words_[at >> 6] &= ~(cleared << shift);
    if (shift && shift + n > 64) {
      words_[(at >> 6) + 1] &= ~(cleared >> (64 - shift));
    }
  }

  void OrBitsFrom(uint32_t at,
                  const ChunkBits& src,
                  uint32_t from,
                  uint32_t count);
  void AndBitsFrom(uint32_t at,
                   const ChunkBits& src,
                   uint32_t from,
                   uint32_t count);
  void CopyWordsFrom(const ChunkBits& src, uint32_t from, uint32_t count);
  void AndWordsFrom(const ChunkBits& src, uint32_t from, uint32_t count);
  uint64_t ReadBits(uint32_t bit, uint32_t n) const;
  bool AllSet(uint32_t bit, uint32_t count) const;

  const uint64_t* data() const { return words_; }
  uint64_t* data() { return words_; }
  uint64_t GetLEWord(size_t w) const { return base::HostToLE(words_[w]); }

 private:
  uint64_t words_[kWords] = {};
};

// Where one 2048-row chunk's values of a column live: row `row` of the chunk
// is the value and validity bit at `start + row`. Shared by Dataframe columns
// (start = 0, or chunk << kChunkBits for Id) and RowStore batches.
struct GatherSource {
  // Null for a sequence/Id chunk, whose value is where it would be stored.
  const void* data = nullptr;
  // Null when every value is present.
  const ChunkBits* validity = nullptr;
  uint32_t start = 0;
  // Whether `data` stores only non-null rows (indexed by CountSetBitsBefore).
  bool sparse = false;
};

}  // namespace perfetto::trace_processor::core

#endif  // SRC_TRACE_PROCESSOR_CORE_UTIL_BIT_VECTOR_H_
