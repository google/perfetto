#ifndef SRC_TRACE_PROCESSOR_CORE_DATAFRAME_TYPES_H_
#define SRC_TRACE_PROCESSOR_CORE_DATAFRAME_TYPES_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/bits.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/variant.h"
#include "perfetto/public/compiler.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/duplicate_types.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/sort_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/slab.h"

namespace perfetto::trace_processor::core::dataframe {

namespace internal {

// Internal 2048-row chunked storage for Dataframe columns.
template <typename T>
class ChunkedStorage {
 public:
  using value_type = T;
  ChunkedStorage() = default;
  ChunkedStorage(ChunkedStorage&&) noexcept = default;
  ChunkedStorage& operator=(ChunkedStorage&&) noexcept = default;
  ChunkedStorage(const ChunkedStorage&) = delete;
  ChunkedStorage& operator=(const ChunkedStorage&) = delete;

  void AppendChunk(Slab<T> slab, uint32_t len) {
    PERFETTO_DCHECK(len > 0 && len <= kChunkSize && len <= slab.size());
    PERFETTO_DCHECK((size_ & kChunkMask) == 0);
    if (tail_ != nullptr && !sizes_.empty()) {
      sizes_.back() = static_cast<uint16_t>(kChunkSize);
    }
    tail_ = slab.data();
    tail_cap_ = static_cast<uint32_t>(slab.size());
    ptrs_.push_back(tail_);
    sizes_.push_back(static_cast<uint16_t>(len));
    chunks_.push_back(std::move(slab));
    size_ += len;
  }

  PERFETTO_NO_INLINE void StartDenseChunk() {
    if (size_ == 0 && chunks_.size() == 1 && tail_ != nullptr) {
      return;
    }
    if (tail_ != nullptr && !sizes_.empty()) {
      sizes_.back() = static_cast<uint16_t>(kChunkSize);
    }
    uint32_t cap = chunks_.empty() ? 16u : kChunkSize;
    Slab<T> slab = Slab<T>::Alloc(cap);
    tail_ = slab.data();
    tail_cap_ = cap;
    ptrs_.push_back(tail_);
    sizes_.push_back(0);
    chunks_.push_back(std::move(slab));
  }

  PERFETTO_NO_INLINE void GrowFirstChunkTo(uint32_t offset, uint32_t new_cap) {
    if (new_cap <= tail_cap_) {
      return;
    }
    PERFETTO_DCHECK(chunks_.size() == 1 && new_cap <= kChunkSize);
    Slab<T> next = Slab<T>::Alloc(new_cap);
    if (offset > 0) {
      memcpy(next.data(), tail_, offset * sizeof(T));
    }
    tail_ = next.data();
    tail_cap_ = new_cap;
    ptrs_.back() = tail_;
    chunks_.back() = std::move(next);
  }

  PERFETTO_ALWAYS_INLINE void PushDenseUnchecked(uint32_t offset, T value) {
    PERFETTO_DCHECK(offset < tail_cap_);
    tail_[offset] = value;
    ++size_;
  }

  PERFETTO_ALWAYS_INLINE void push_back(T value) {
    uint32_t offset = size_ & kChunkMask;
    if (PERFETTO_UNLIKELY(offset == 0)) {
      StartDenseChunk();
    } else if (PERFETTO_UNLIKELY(offset >= tail_cap_)) {
      GrowFirstChunkTo(offset, std::min(kChunkSize, tail_cap_ * 2));
    }
    PushDenseUnchecked(offset, value);
  }

  void push_back_multiple(T value, uint32_t count) {
    while (count > 0) {
      uint32_t offset = size_ & kChunkMask;
      if (offset == 0) {
        StartDenseChunk();
      } else if (offset >= tail_cap_) {
        GrowFirstChunkTo(offset, std::min(kChunkSize, tail_cap_ * 2));
      }
      uint32_t n = std::min(count, tail_cap_ - offset);
      std::fill_n(tail_ + offset, n, value);
      size_ += n;
      count -= n;
    }
  }

  PERFETTO_ALWAYS_INLINE T& operator[](uint32_t i) {
    PERFETTO_DCHECK(i < size_);
    return ptrs_[i >> kChunkBits][i & kChunkMask];
  }
  PERFETTO_ALWAYS_INLINE const T& operator[](uint32_t i) const {
    PERFETTO_DCHECK(i < size_);
    return ptrs_[i >> kChunkBits][i & kChunkMask];
  }
  PERFETTO_ALWAYS_INLINE T& at(uint32_t c, uint32_t off) {
    return ptrs_[c][off];
  }
  PERFETTO_ALWAYS_INLINE const T& at(uint32_t c, uint32_t off) const {
    return ptrs_[c][off];
  }

  void CompactChunk(uint32_t chunk, const BitVector& bv) {
    T* data = ptrs_[chunk];
    auto len = static_cast<uint32_t>(bv.size());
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
    sizes_[chunk] = static_cast<uint16_t>(write);
    size_ = size_ - len + write;
    TrimChunk(chunk, write);
    if (chunk + 1 == chunks_.size()) {
      tail_ = nullptr;
      tail_cap_ = 0;
    }
  }

  // Expands a sparse chunk back into a dense kChunkSize-element chunk in place.
  void ExpandChunk(uint32_t chunk, const BitVector& bv) {
    uint32_t len = static_cast<uint32_t>(bv.size());
    Slab<T> dense = Slab<T>::Alloc(len);
    T* dst = dense.data();
    const T* src = ptrs_[chunk];
    uint32_t read = 0;
    for (uint32_t i = 0; i < len; ++i) {
      dst[i] = bv.is_set(i) ? src[read++] : T{};
    }
    PERFETTO_DCHECK(read == sizes_[chunk]);
    size_ += len - sizes_[chunk];
    sizes_[chunk] = static_cast<uint16_t>(len);
    ptrs_[chunk] = dense.data();
    chunks_[chunk] = std::move(dense);
  }

  void ResizeChunk(uint32_t chunk, uint32_t len) {
    while (chunks_.size() <= chunk) {
      chunks_.emplace_back();
      ptrs_.push_back(nullptr);
      sizes_.push_back(0);
    }
    size_ -= sizes_[chunk];
    if (len == 0) {
      chunks_[chunk] = Slab<T>();
      ptrs_[chunk] = nullptr;
    } else {
      Slab<T> slab = Slab<T>::Alloc(len);
      ptrs_[chunk] = slab.data();
      chunks_[chunk] = std::move(slab);
    }
    sizes_[chunk] = static_cast<uint16_t>(len);
    size_ += len;
  }

  void shrink_to_fit(uint32_t tail_len) {
    if (tail_ != nullptr && !sizes_.empty()) {
      sizes_.back() = static_cast<uint16_t>(tail_len);
    }
    for (uint32_t c = 0; c < chunks_.size(); ++c) {
      TrimChunk(c, sizes_[c]);
    }
    tail_ = nullptr;
    tail_cap_ = 0;
    chunks_.shrink_to_fit();
    ptrs_.shrink_to_fit();
    sizes_.shrink_to_fit();
  }

  void clear() {
    if (!chunks_.empty() && chunks_[0].size() >= 16) {
      chunks_.resize(1);
      ptrs_.resize(1);
      sizes_.resize(1);
      sizes_[0] = 0;
      tail_ = ptrs_[0];
      tail_cap_ = static_cast<uint32_t>(chunks_[0].size());
    } else {
      chunks_.clear();
      ptrs_.clear();
      sizes_.clear();
      tail_ = nullptr;
      tail_cap_ = 0;
    }
    size_ = 0;
  }

  uint32_t CountSetBitsBeforeInChunk(uint32_t chunk, uint32_t offset) const {
    return chunks_[chunk].CountSetBitsBefore(offset);
  }

  uint32_t size() const { return size_; }
  bool empty() const { return size_ == 0; }
  uint32_t chunk_count() const { return static_cast<uint32_t>(chunks_.size()); }
  T* chunk_data(uint32_t c) { return ptrs_[c]; }
  const T* chunk_data(uint32_t c) const { return ptrs_[c]; }
  const T* const* typed_chunks() const { return ptrs_.data(); }
  const uint16_t* chunk_sizes() const { return sizes_.data(); }
  uint32_t chunk_size(uint32_t c) const {
    return (tail_ != nullptr && c + 1 == chunks_.size())
               ? ((size_ - 1) & kChunkMask) + 1
               : sizes_[c];
  }
  const void* const* raw_chunks() const {
    return reinterpret_cast<const void* const*>(ptrs_.data());
  }

 private:
  void TrimChunk(uint32_t c, uint32_t len) {
    if (chunks_[c].size() == len) {
      return;
    }
    if (len == 0) {
      chunks_[c] = Slab<T>();
      ptrs_[c] = nullptr;
    } else {
      Slab<T> trimmed = Slab<T>::Alloc(len);
      memcpy(trimmed.data(), ptrs_[c], len * sizeof(T));
      ptrs_[c] = trimmed.data();
      chunks_[c] = std::move(trimmed);
    }
  }

  std::vector<Slab<T>> chunks_;
  FlexVector<T*> ptrs_;
  FlexVector<uint16_t> sizes_;
  T* tail_ = nullptr;
  uint32_t tail_cap_ = 0;
  uint32_t size_ = 0;
};

// Internal 2048-bit chunked bitmap for Dataframe null storage.
class ChunkedBits {
 public:
  ChunkedBits() = default;
  ChunkedBits(ChunkedBits&&) noexcept = default;
  ChunkedBits& operator=(ChunkedBits&&) noexcept = default;
  ChunkedBits(const ChunkedBits&) = delete;
  ChunkedBits& operator=(const ChunkedBits&) = delete;

  static ChunkedBits FromBitVector(const BitVector& src) {
    ChunkedBits out;
    auto total = static_cast<uint32_t>(src.size());
    for (uint32_t off = 0; off < total; off += kChunkSize) {
      uint32_t len = std::min(kChunkSize, total - off);
      BitVector bv = BitVector::CreateWithSize(len, false);
      bv.OrBitsFrom(0, src, off, len);
      out.AppendChunk(std::move(bv));
    }
    return out;
  }

  static ChunkedBits CreateWithSize(uint32_t total, bool value = false) {
    ChunkedBits out;
    for (uint32_t off = 0; off < total; off += kChunkSize) {
      out.AppendChunk(
          BitVector::CreateWithSize(std::min(kChunkSize, total - off), value));
    }
    return out;
  }

  // A full 2048-row chunk is compacted to sparse storage only when fewer than
  // this many rows are non-null (i.e. >= 50% null).
  static constexpr uint32_t kSparseThreshold = kChunkSize / 2;

  void AppendChunk(BitVector bv, bool sparse = false) {
    auto len = static_cast<uint32_t>(bv.size());
    PERFETTO_DCHECK(len > 0 && len <= kChunkSize && (size_ & kChunkMask) == 0);
    if (!chunks_.empty()) {
      chunks_.back().set_size_unchecked(kChunkSize);
    }
    chunks_.push_back(std::move(bv));
    chunk_sparse_.push_back(sparse ? 1u : 0u);
    if (sparse) {
      has_sparse_ = true;
    }
    tail_words_ = chunks_.back().data();
    tail_cap_bits_ = len;
    size_ += len;
  }

  PERFETTO_NO_INLINE void StartNewChunk() {
    if (size_ == 0 && chunks_.size() == 1 && tail_words_ != nullptr) {
      return;
    }
    if (!chunks_.empty()) {
      chunks_.back().set_size_unchecked(kChunkSize);
    }
    uint32_t cap = chunks_.empty() ? 64u : kChunkSize;
    chunks_.push_back(BitVector::CreateWithSize(cap, false));
    chunk_sparse_.push_back(0u);
    tail_words_ = chunks_.back().data();
    tail_cap_bits_ = cap;
  }

  PERFETTO_NO_INLINE void GrowFirstChunkTo(uint32_t offset, uint32_t new_cap) {
    if (new_cap <= tail_cap_bits_) {
      return;
    }
    BitVector& back = chunks_.back();
    back.set_size_unchecked(offset);
    back.resize(new_cap, false);
    tail_words_ = back.data();
    tail_cap_bits_ = new_cap;
  }

  PERFETTO_ALWAYS_INLINE void PushBitUnchecked(uint32_t offset, bool bit) {
    tail_words_[offset >> 6] |= uint64_t{bit} << (offset & 63);
    ++size_;
  }

  PERFETTO_ALWAYS_INLINE void push_back(bool bit) {
    uint32_t offset = size_ & kChunkMask;
    if (PERFETTO_UNLIKELY(offset == 0)) {
      StartNewChunk();
    } else if (PERFETTO_UNLIKELY(offset >= tail_cap_bits_)) {
      GrowFirstChunkTo(offset, std::min(kChunkSize, tail_cap_bits_ * 2));
    }
    PushBitUnchecked(offset, bit);
  }

  PERFETTO_ALWAYS_INLINE bool is_set(uint32_t row) const {
    uint32_t off = row & kChunkMask;
    return (chunks_[row >> kChunkBits].data()[off >> 6] >> (off & 63)) & 1u;
  }
  PERFETTO_ALWAYS_INLINE void set(uint32_t row) {
    uint32_t off = row & kChunkMask;
    chunks_[row >> kChunkBits].data()[off >> 6] |= 1ull << (off & 63);
  }
  PERFETTO_ALWAYS_INLINE void clear(uint32_t row) {
    uint32_t off = row & kChunkMask;
    chunks_[row >> kChunkBits].data()[off >> 6] &= ~(1ull << (off & 63));
  }

  bool AnyBitSet() const {
    for (const BitVector& c : chunks_) {
      if (c.AnyBitSet()) {
        return true;
      }
    }
    return false;
  }

  uint64_t CountSetBits() const {
    uint64_t total = 0;
    for (const BitVector& c : chunks_) {
      total += c.CountSetBits();
    }
    return total;
  }

  void shrink_to_fit() {
    if (size_ > 0) {
      SyncTailSize();
      chunks_.back().resize(((size_ - 1) & kChunkMask) + 1, false);
    }
    for (BitVector& c : chunks_) {
      c.shrink_to_fit();
    }
    chunks_.shrink_to_fit();
    chunk_sparse_.shrink_to_fit();
    tail_words_ = chunks_.empty() ? nullptr : chunks_.back().data();
    tail_cap_bits_ =
        chunks_.empty() ? 0u : static_cast<uint32_t>(chunks_.back().size());
  }

  void clear() {
    if (!chunks_.empty() && chunks_[0].size() >= 64) {
      chunks_.resize(1);
      chunks_[0].ClearAllBits();
      chunk_sparse_.resize(1);
      chunk_sparse_[0] = 0u;
      tail_words_ = chunks_[0].data();
      tail_cap_bits_ = static_cast<uint32_t>(chunks_[0].size());
    } else {
      chunks_.clear();
      chunk_sparse_.clear();
      tail_words_ = nullptr;
      tail_cap_bits_ = 0;
    }
    has_sparse_ = false;
    size_ = 0;
  }

  uint32_t CountSetBitsBeforeInChunk(uint32_t chunk, uint32_t offset) const {
    return chunks_[chunk].CountSetBitsBefore(offset);
  }

  uint32_t size() const { return size_; }
  uint32_t chunk_count() const { return static_cast<uint32_t>(chunks_.size()); }
  uint32_t chunk_size(uint32_t c) const {
    return c + 1 < chunks_.size() ? kChunkSize
                                  : (((size_ - 1) & kChunkMask) + 1);
  }
  const BitVector* raw_chunks() const { return chunks_.data(); }
  BitVector& chunk(uint32_t c) { return chunks_[c]; }
  const BitVector& chunk(uint32_t c) const { return chunks_[c]; }

  bool is_chunk_sparse(uint32_t c) const { return chunk_sparse_[c] != 0; }
  const uint8_t* raw_chunk_sparse() const { return chunk_sparse_.data(); }
  bool has_sparse() const { return has_sparse_; }
  void set_chunk_sparse(uint32_t c, bool sparse) {
    chunk_sparse_[c] = sparse ? 1u : 0u;
    if (sparse) {
      has_sparse_ = true;
    }
  }

  void SyncTailSize() {
    if (size_ > 0) {
      chunks_.back().set_size_unchecked(((size_ - 1) & kChunkMask) + 1);
    }
  }

 private:
  std::vector<BitVector> chunks_;
  FlexVector<uint8_t> chunk_sparse_;
  uint64_t* tail_words_ = nullptr;
  uint32_t tail_cap_bits_ = 0;
  uint32_t size_ = 0;
  bool has_sparse_ = false;
};

}  // namespace internal

// Represents an index to speed up operations on the dataframe.
struct Index {
 public:
  Index(std::vector<uint32_t> _columns,
        std::shared_ptr<std::vector<uint32_t>> _permutation_vector)
      : columns_(std::move(_columns)),
        permutation_vector_(std::move(_permutation_vector)) {}

  // Returns a copy of this index.
  Index Copy() const { return *this; }

  // Returns the columns which this index was created on.
  const std::vector<uint32_t>& columns() const { return columns_; }

  // Returns the permutation vector which would to order the `columns` in the
  // dataframe.
  const std::shared_ptr<std::vector<uint32_t>>& permutation_vector() const {
    return permutation_vector_;
  }

 private:
  std::vector<uint32_t> columns_;
  std::shared_ptr<std::vector<uint32_t>> permutation_vector_;
};

// Tag type for Id column data pointers. Id columns don't have backing storage
// (the value is the row index), so we use a distinct pointer type that is
// always null to allow proper type deduction in generic code.
struct IdDataTag {};

// Storage implementation for column data. Provides physical storage
// for different types of column content.
class Storage {
 public:
  // Storage representation for Id columns.
  struct Id {
    uint32_t size;  // Number of rows in the column

    static const IdDataTag* data() { return nullptr; }
  };
  using Uint32 = internal::ChunkedStorage<uint32_t>;
  using Int32 = internal::ChunkedStorage<int32_t>;
  using Int64 = internal::ChunkedStorage<int64_t>;
  using Double = internal::ChunkedStorage<double>;
  using String = internal::ChunkedStorage<StringPool::Id>;

  Storage(Storage::Id data) : type_(core::Id{}), data_(data) {}
  Storage(Storage::Uint32 data)
      : type_(core::Uint32{}), data_(std::move(data)) {}
  Storage(Storage::Int32 data) : type_(core::Int32{}), data_(std::move(data)) {}
  Storage(Storage::Int64 data) : type_(core::Int64{}), data_(std::move(data)) {}
  Storage(Storage::Double data)
      : type_(core::Double{}), data_(std::move(data)) {}
  Storage(Storage::String data)
      : type_(core::String{}), data_(std::move(data)) {}

  // Type-safe access to storage with unchecked variant access.
  template <typename T>
  auto& unchecked_get() {
    using U = StorageType::VariantTypeAtIndex<T, Variant>;
    PERFETTO_DCHECK(std::holds_alternative<U>(data_));
    return base::unchecked_get<U>(data_);
  }

  template <typename T>
  const auto& unchecked_get() const {
    using U = StorageType::VariantTypeAtIndex<T, Variant>;
    PERFETTO_DCHECK(std::holds_alternative<U>(data_));
    return base::unchecked_get<U>(data_);
  }

  // Array of chunk data pointers (one per 2048-row chunk), or nullptr for Id.
  const void* const* raw_chunks() const {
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

  uint32_t chunk_count() const {
    switch (type_.index()) {
      case StorageType::GetTypeIndex<core::Id>():
        return (base::unchecked_get<Storage::Id>(data_).size + kChunkSize -
                1) >>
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

  // Raw pointer to chunk `c`'s elements, or nullptr for Id / empty sparse
  // chunk.
  const void* chunk_data(uint32_t c) const {
    const void* const* chunks = raw_chunks();
    return chunks ? chunks[c] : nullptr;
  }

  StorageType type() const { return type_; }

 private:
  // Variant containing all possible storage representations.
  using Variant = std::variant<Id, Uint32, Int32, Int64, Double, String>;
  StorageType type_;
  Variant data_;
};

// Stores any information about nulls in the column.
class NullStorage {
 public:
  // Used for non-null columns which don't need any storage for nulls.
  struct NonNull {};

  // Used for nullable columns. Individual 2048-row chunks may be stored dense
  // or sparse depending on their local null density.
  struct Nullable {
    internal::ChunkedBits bit_vector;
  };

  NullStorage(NonNull n) : nullability_(core::NonNull{}), data_(n) {}
  NullStorage(Nullable n)
      : nullability_(core::Nullable{}), data_(std::move(n)) {}

  // Type-safe unchecked access to variant data.
  template <typename T>
  auto& unchecked_get() {
    if constexpr (std::is_same_v<T, core::NonNull>) {
      return base::unchecked_get<NonNull>(data_);
    } else if constexpr (std::is_same_v<T, core::Nullable>) {
      return base::unchecked_get<Nullable>(data_);
    } else {
      static_assert(!std::is_same_v<T, T>, "Invalid type");
    }
  }

  template <typename T>
  const auto& unchecked_get() const {
    if constexpr (std::is_same_v<T, core::NonNull>) {
      return base::unchecked_get<NonNull>(data_);
    } else if constexpr (std::is_same_v<T, core::Nullable>) {
      return base::unchecked_get<Nullable>(data_);
    } else {
      static_assert(!std::is_same_v<T, T>, "Invalid type");
    }
  }

  internal::ChunkedBits& GetNullBitVector() {
    PERFETTO_DCHECK(nullability_.Is<core::Nullable>());
    return unchecked_get<core::Nullable>().bit_vector;
  }
  const internal::ChunkedBits& GetNullBitVector() const {
    PERFETTO_DCHECK(nullability_.Is<core::Nullable>());
    return unchecked_get<core::Nullable>().bit_vector;
  }

  const internal::ChunkedBits* MaybeGetNullBitVector() const {
    return nullability_.Is<core::Nullable>()
               ? &unchecked_get<core::Nullable>().bit_vector
               : nullptr;
  }

  bool HasSparseChunks() const {
    const auto* bv = MaybeGetNullBitVector();
    return bv && bv->has_sparse();
  }

  Nullability nullability() const { return nullability_; }

 private:
  using Variant = std::variant<NonNull, Nullable>;
  Nullability nullability_;
  Variant data_;
};

// Holds a specialized alternative representation of the storage of a column.
//
// Should be used to speed up very common operations on columns that have
// specific properties.
struct SpecializedStorage {
 public:
  // Special data structure capable of giving very fast results for equality
  // constraints on sorted, non-duplicate columns with not-too large values.
  // This is very common when joining two tables together by id.
  //
  // Usable in situations where the column has all the following properties:
  //  1) It's non-null.
  //  2) It's sorted.
  //  3) It has no duplicate values.
  //  4) The max(value) is "reasonably small".
  //     - as the the memory used will be O(max(value)) *not* O(size(column)).
  struct SmallValueEq {
    // BitVector with 1s representing the presence of a value in the
    // column. The value is the index of the value in the column.
    //
    // For example, if the column has values [1, 2, 3], then the bit vector
    // will have 1s at indices 1, 2, and 3.
    BitVector bit_vector;

    // Cumulative count of set bits in the bit vector. Key to allowing O(1)
    // equality queries.
    //
    // See BitVector::PrefixPopcount() for details.
    Slab<uint32_t> prefix_popcount;
  };

  SpecializedStorage() = default;
  SpecializedStorage(SmallValueEq data) : data_(std::move(data)) {}

  template <typename T>
  bool Is() const {
    return std::holds_alternative<T>(data_);
  }

  template <typename T>
  const T& unchecked_get() const {
    PERFETTO_DCHECK(Is<T>());
    return base::unchecked_get<T>(data_);
  }

 private:
  using Variant = std::variant<std::monostate, SmallValueEq>;
  Variant data_;
};

// Represents a complete column in the dataframe.
struct Column {
  Storage storage;
  NullStorage null_storage;
  SortState sort_state;
  DuplicateState duplicate_state;
  SpecializedStorage specialized_storage = SpecializedStorage{};
  uint32_t mutations = 0;

  // Estimated number of distinct values in the column, computed at
  // finalization. Drives equality-filter selectivity in the cost model
  // (result rows ~= row_count / estimated_distinct). 0 means unknown, in
  // which case the planner falls back to a data-blind heuristic.
  uint32_t estimated_distinct = 0;
};

}  // namespace perfetto::trace_processor::core::dataframe

namespace perfetto::trace_processor {

// Namespace alias for ergonomics.
namespace dataframe = core::dataframe;

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_CORE_DATAFRAME_TYPES_H_
