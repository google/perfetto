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

  // Allocates a new BitVector of `size` bits from a packed bitmap of
  // ceil(size / 8) bytes holding bit i at byte i / 8, bit i % 8. This is the
  // layout of the words below, so the bitmap is taken verbatim.
  static BitVector CreateFromBitmap(const uint8_t* bitmap, uint64_t size) {
    if (size == 0) {
      return {};
    }
    auto words =
        FlexVector<Word>::CreateWithSize((size + kWordBits - 1) / kWordBits);
    size_t bitmap_bytes = static_cast<size_t>((size + 7u) / 8u);
    size_t word_bytes = words.size() * sizeof(Word);
#if PERFETTO_IS_LITTLE_ENDIAN()
    memcpy(words.data(), bitmap, bitmap_bytes);
    memset(reinterpret_cast<uint8_t*>(words.data()) + bitmap_bytes, 0,
           word_bytes - bitmap_bytes);
#else
    memset(words.data(), 0, word_bytes);
    for (size_t i = 0; i < bitmap_bytes; ++i) {
      words[i / 8u] |= static_cast<uint64_t>(bitmap[i]) << (8u * (i % 8u));
    }
#endif
    // Bits past `size` are unspecified in the source bitmap.
    if (size % kWordBits != 0u) {
      words.back() &= (Word{1} << (size % kWordBits)) - 1;
    }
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

  // Filters a sequence by keeping only elements whose bit is set (or not set).
  //
  // This function takes a source array and copies elements to a target array
  // only if the corresponding bit in the BitVector matches the desired state.
  //
  // invert: If true, copies elements where the bit is NOT set.
  // source_begin: Pointer to the start of the source array.
  // source_end: Pointer to the end of the source array.
  // target: Pointer to the target array where filtered items will be stored.
  // Returns a pointer to the end of the written data in the target array.
  template <bool invert = false>
  [[nodiscard]] PERFETTO_ALWAYS_INLINE uint32_t* PackLeft(
      const uint32_t* source_begin,
      const uint32_t* source_end,
      uint32_t* target) const {
    uint32_t* out = target;
    for (const uint32_t* s = source_begin; s != source_end; ++s) {
      bool res = (words_[*s / 64ull] >> (*s % 64ull)) & 1ull;
      if constexpr (invert) {
        res = !res;
      }
      *out = *s;
      out += res;
    }
    return out;
  }

  // Computes the prefix sum of set bits for each 64-bit word.
  //
  // This creates an array where each element contains the count of set bits
  // in all preceding 64-bit words, useful for various bit-manipulation
  // algorithms.
  //
  // Returns a Slab containing the prefix sum counts.
  PERFETTO_ALWAYS_INLINE Slab<uint32_t> PrefixPopcount() const {
    Slab<uint32_t> res = Slab<uint32_t>::Alloc((size_ + 63ull) / 64ull);
    ComputePrefixPopcount(res.data());
    return res;
  }

  // Same as PrefixPopcount but returns a FlexVector instead of a Slab.
  PERFETTO_ALWAYS_INLINE FlexVector<uint32_t> PrefixPopcountFlexVector() const {
    auto res = FlexVector<uint32_t>::CreateWithSize((size_ + 63ull) / 64ull);
    ComputePrefixPopcount(res.data());
    return res;
  }

  // Writes prefix popcount into caller-provided buffer (must hold at least
  // (size() + 63) / 64 uint32_t entries).
  PERFETTO_ALWAYS_INLINE void PrefixPopcountInto(uint32_t* out) const {
    ComputePrefixPopcount(out);
  }

  // Counts set bits strictly before `bit` (for small per-chunk bitvectors).
  PERFETTO_NO_INLINE uint32_t CountSetBitsBefore(uint32_t bit) const {
    uint32_t word_idx = bit >> 6;
    const uint64_t* words = words_.data();
    uint32_t sum = 0;
    for (uint32_t w = 0; w < word_idx; ++w) {
      sum += static_cast<uint32_t>(PERFETTO_POPCOUNT(words[w]));
    }
    return sum + static_cast<uint32_t>(count_set_bits_until_in_word(bit));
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

  // Gathers only the bits at positions where |keep| is set into a dense
  // result of size popcount(keep). Equivalent to:
  //   result[j] = this[i]  for each i where keep[i] is set (j = 0,1,2,...)
  //
  // Both vectors must have the same size. Uses PEXT per word with bit
  // packing across word boundaries.
  //
  // The && qualifier allows reusing the existing words_ buffer in-place.
  BitVector Compact(const BitVector& keep) && { return CompactInPlace(keep); }

  // Sets bits [at, at + count) to `value`.
  void FillBits(uint64_t at, uint64_t count, bool value) {
    PERFETTO_DCHECK(at + count <= size_);
    if (count == 0) {
      return;
    }
    constexpr uint64_t kAll = std::numeric_limits<uint64_t>::max();
    uint64_t end = at + count;
    uint64_t first = at / 64;
    uint64_t last = (end - 1) / 64;
    uint64_t head = kAll << (at % 64);
    uint64_t tail = kAll >> (63 - ((end - 1) % 64));
    if (first == last) {
      head &= tail;
      tail = 0;
    }
    uint64_t* words = words_.data();
    size_t whole = (last > first) ? ((last - first - 1) * sizeof(uint64_t)) : 0;
    if (value) {
      words[first] |= head;
      memset(&words[first + 1], 0xFF, whole);
      words[last] |= tail;
    } else {
      words[first] &= ~head;
      memset(&words[first + 1], 0, whole);
      words[last] &= ~tail;
    }
  }

  // ORs `src` bits [from, from + count) into bits [at, at + count), so the
  // range has to start clear to be a copy rather than a merge.
  void OrBitsFrom(uint64_t at,
                  const BitVector& src,
                  uint64_t from,
                  uint64_t count) {
    ForEachSourceChunk(
        at, src, from, count,
        [this](uint64_t a, uint64_t word, uint64_t n) { OrBits(a, word, n); });
  }

  // Set bits [0, count) to, or AND them with, `src` bits from `from`, which
  // must start a word. Faster than AndBitsFrom as whole words are read, but the
  // bits of the last word from `count` on may change too.
  void CopyWordsFrom(const BitVector& src, uint64_t from, uint64_t count) {
    PERFETTO_DCHECK(from % 64 == 0 && count <= size_ &&
                    from + count <= src.size_);
    memcpy(words_.data(), src.words_.data() + from / 64,
           ((count + 63) / 64) * sizeof(uint64_t));
  }
  void AndWordsFrom(const BitVector& src, uint64_t from, uint64_t count) {
    PERFETTO_DCHECK(from % 64 == 0 && count <= size_ &&
                    from + count <= src.size_);
    uint64_t* words = words_.data();
    const uint64_t* src_words = src.words_.data() + from / 64;
    uint64_t n = (count + 63) / 64;
    for (uint64_t i = 0; i < n; ++i) {
      words[i] &= src_words[i];
    }
  }

  // ANDs `src` bits [from, from + count) into bits [at, at + count).
  void AndBitsFrom(uint64_t at,
                   const BitVector& src,
                   uint64_t from,
                   uint64_t count) {
    ForEachSourceChunk(
        at, src, from, count,
        [this](uint64_t a, uint64_t word, uint64_t n) { AndBits(a, word, n); });
  }

  // ORs the low `n` bits of `word`, whose other bits are clear, into bits
  // [at, at + n).
  PERFETTO_ALWAYS_INLINE void OrBits(uint64_t at, uint64_t word, uint64_t n) {
    PERFETTO_DCHECK(n <= 64 && at + n <= size_);
    PERFETTO_DCHECK(n == 64 || (word >> n) == 0);
    uint64_t shift = at % 64;
    words_[at / 64] |= word << shift;
    if (shift && shift + n > 64) {
      words_[at / 64 + 1] |= word >> (64 - shift);
    }
  }

  // ANDs the low `n` bits of `word`, whose other bits are clear, into bits
  // [at, at + n).
  PERFETTO_ALWAYS_INLINE void AndBits(uint64_t at, uint64_t word, uint64_t n) {
    PERFETTO_DCHECK(n <= 64 && at + n <= size_);
    PERFETTO_DCHECK(n == 64 || (word >> n) == 0);
    uint64_t cleared = LowBits(n) & ~word;
    uint64_t shift = at % 64;
    words_[at / 64] &= ~(cleared << shift);
    if (shift && shift + n > 64) {
      words_[at / 64 + 1] &= ~(cleared >> (64 - shift));
    }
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

  // Updates the logical bit count without modifying backing words. Caller must
  // ensure `size <= words_.size() * 64`.
  PERFETTO_ALWAYS_INLINE void set_size_unchecked(uint64_t size) {
    PERFETTO_DCHECK(size <= words_.size() * kWordBits);
    size_ = size;
  }

  // Returns the number of bits the vector can hold without allocating.
  uint64_t capacity() const { return words_.capacity() * kWordBits; }

  // Reads `n` (1..=64) bits starting at `bit`, packed at the bottom of the
  // returned word.
  uint64_t ReadBits(uint64_t bit, uint64_t n) const {
    uint64_t shift = bit % 64;
    uint64_t value = words_[bit / 64] >> shift;
    if (shift != 0 && shift + n > 64) {
      value |= words_[bit / 64 + 1] << (64 - shift);
    }
    return value & LowBits(n);
  }

  // Whether the `count` bits starting at `bit` are all set.
  bool AllSet(uint64_t bit, uint64_t count) const {
    for (uint64_t done = 0; done < count; done += 64) {
      uint64_t n = std::min<uint64_t>(count - done, 64);
      uint64_t all_set = std::numeric_limits<uint64_t>::max() >> (64 - n);
      if (ReadBits(bit + done, n) != all_set) {
        return false;
      }
    }
    return true;
  }

 private:
  // Calls `fn(at, word, n)` for `src` bits [from, from + count) in chunks which
  // each fall in one destination word, so each word is written once.
  template <typename Fn>
  void ForEachSourceChunk(uint64_t at,
                          const BitVector& src,
                          uint64_t from,
                          uint64_t count,
                          Fn fn) {
    PERFETTO_DCHECK(at + count <= size_);
    PERFETTO_DCHECK(from + count <= src.size_);
    for (uint64_t done = 0; done < count;) {
      uint64_t n = std::min(count - done, 64 - (at + done) % 64);
      fn(at + done, src.ReadBits(from + done, n), n);
      done += n;
    }
  }

  // Packs bits in-place using PEXT, reusing the existing words_ buffer.
  BitVector CompactInPlace(const BitVector& keep) {
    PERFETTO_DCHECK(size_ == keep.size_);

    const uint64_t* cur_word = words_.data();
    const uint64_t* end_word = words_.data() + words_.size();
    const uint64_t* cur_mask = keep.words_.data();

    uint32_t out_word_bits = 0;
    uint64_t* out_word = words_.data();
    uint32_t total_kept = 0;
    for (; cur_word != end_word; ++cur_word, ++cur_mask) {
      uint64_t ext = base::Pext64(*cur_word, *cur_mask);

      *out_word = out_word_bits == 0 ? ext : *out_word | (ext << out_word_bits);

      auto popcount = static_cast<uint32_t>(PERFETTO_POPCOUNT(*cur_mask));
      out_word_bits += popcount;
      total_kept += popcount;

      bool spillover = out_word_bits > 64;
      out_word += out_word_bits >= 64;
      out_word_bits %= 64;

      if (spillover) {
        *out_word = ext >> (popcount - out_word_bits);
      }
    }
    resize(total_kept);
    return std::move(*this);
  }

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

}  // namespace perfetto::trace_processor::core

#endif  // SRC_TRACE_PROCESSOR_CORE_UTIL_BIT_VECTOR_H_
