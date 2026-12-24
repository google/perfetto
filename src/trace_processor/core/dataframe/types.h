#ifndef SRC_TRACE_PROCESSOR_CORE_DATAFRAME_TYPES_H_
#define SRC_TRACE_PROCESSOR_CORE_DATAFRAME_TYPES_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/utils.h"
#include "perfetto/ext/base/variant.h"
#include "perfetto/public/compiler.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/duplicate_types.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/sort_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/dataframe/column_store.h"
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
  static_assert(sizeof(base::AlignedUniquePtr<T[]>) == sizeof(T*));

  ChunkedStorage() = default;
  ChunkedStorage(ChunkedStorage&&) noexcept = default;
  ChunkedStorage& operator=(ChunkedStorage&&) noexcept = default;
  ChunkedStorage(const ChunkedStorage&) = delete;
  ChunkedStorage& operator=(const ChunkedStorage&) = delete;

  void StartDenseChunk(uint32_t chunk);

  PERFETTO_ALWAYS_INLINE void PushDenseUnchecked(uint32_t offset, T value) {
    chunks_.back()[offset] = value;
  }

  void Fill(uint32_t start_row, T value, uint32_t count);

  PERFETTO_ALWAYS_INLINE T& operator[](uint32_t i) {
    PERFETTO_DCHECK((i >> kChunkBits) < chunks_.size());
    return chunks_[i >> kChunkBits][i & kChunkMask];
  }
  PERFETTO_ALWAYS_INLINE const T& operator[](uint32_t i) const {
    PERFETTO_DCHECK((i >> kChunkBits) < chunks_.size());
    return chunks_[i >> kChunkBits][i & kChunkMask];
  }
  PERFETTO_ALWAYS_INLINE T& at(uint32_t c, uint32_t off) {
    return chunks_[c][off];
  }
  PERFETTO_ALWAYS_INLINE const T& at(uint32_t c, uint32_t off) const {
    return chunks_[c][off];
  }

  void CompactChunk(uint32_t chunk, const ChunkBits& bv, uint32_t len);

  // Expands a sparse chunk back into a dense chunk in place.
  void ExpandChunk(uint32_t chunk, const ChunkBits& bv, uint32_t len);

  void ResizeChunk(uint32_t chunk, uint32_t len);
  void shrink_to_fit(uint32_t tail_len);
  void clear();

  uint32_t chunk_count() const { return static_cast<uint32_t>(chunks_.size()); }
  T* chunk_data(uint32_t c) { return chunks_[c].get(); }
  const T* chunk_data(uint32_t c) const { return chunks_[c].get(); }
  const void* const* raw_chunks() const {
    return reinterpret_cast<const void* const*>(chunks_.data());
  }

 private:
  void TrimChunk(uint32_t c, uint32_t len);

  FlexVector<base::AlignedUniquePtr<T[]>> chunks_;
};

extern template class ChunkedStorage<uint32_t>;
extern template class ChunkedStorage<int32_t>;
extern template class ChunkedStorage<int64_t>;
extern template class ChunkedStorage<double>;
extern template class ChunkedStorage<StringPool::Id>;

// Internal 2048-bit chunked bitmap for Dataframe null storage.
class ChunkedBits {
 public:
  ChunkedBits() = default;
  ChunkedBits(ChunkedBits&&) noexcept = default;
  ChunkedBits& operator=(ChunkedBits&&) noexcept = default;
  ChunkedBits(const ChunkedBits&) = delete;
  ChunkedBits& operator=(const ChunkedBits&) = delete;

  // A full 2048-row chunk is compacted to sparse storage only when fewer than
  // this many rows are non-null (i.e. >= 50% null).
  static constexpr uint32_t kSparseThreshold = kChunkSize / 2;

  static ChunkedBits CreateWithSize(uint32_t total, bool value = false);
  void AppendChunk(const ChunkBits& bv);
  void StartNewChunk();

  PERFETTO_ALWAYS_INLINE void SetBackUnchecked(uint32_t offset, bool bit) {
    chunks_.back()->set_if(offset, bit);
  }

  void Fill(uint32_t start_row, bool bit, uint32_t count);

  PERFETTO_ALWAYS_INLINE bool is_set(uint32_t row) const {
    return chunks_[row >> kChunkBits]->is_set(row & kChunkMask);
  }
  PERFETTO_ALWAYS_INLINE void set(uint32_t row) {
    chunks_[row >> kChunkBits]->set(row & kChunkMask);
  }
  PERFETTO_ALWAYS_INLINE void clear(uint32_t row) {
    chunks_[row >> kChunkBits]->clear(row & kChunkMask);
  }

  bool AnyBitSet() const;
  uint64_t CountSetBits() const;
  void shrink_to_fit();
  void clear();

  uint32_t CountSetBitsBeforeInChunk(uint32_t chunk, uint32_t offset) const {
    return chunks_[chunk]->CountSetBitsBefore(offset);
  }

  uint32_t chunk_count() const { return static_cast<uint32_t>(chunks_.size()); }
  ChunkBits& chunk(uint32_t c) { return *chunks_[c]; }
  const ChunkBits& chunk(uint32_t c) const { return *chunks_[c]; }
  void ReleaseChunk(uint32_t c) { chunks_[c].reset(); }
  ChunkBits* RestoreChunk(uint32_t c) {
    if (!chunks_[c]) {
      chunks_[c] = std::make_unique<ChunkBits>();
    }
    return chunks_[c].get();
  }

 private:
  FlexVector<std::unique_ptr<ChunkBits>> chunks_;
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

// Storage implementation for column data. Provides physical storage
// for different types of column content.
class Storage {
 public:
  // Storage representation for Id columns.
  struct Id {
    uint32_t size;  // Number of rows in the column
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

  // Invokes `fn` on the underlying `ChunkedStorage<T>` (no-op for `Id`).
  template <typename Fn>
  void VisitChunked(Fn&& fn) {
    switch (type_.index()) {
      case StorageType::GetTypeIndex<core::Uint32>():
        fn(base::unchecked_get<Uint32>(data_));
        break;
      case StorageType::GetTypeIndex<core::Int32>():
        fn(base::unchecked_get<Int32>(data_));
        break;
      case StorageType::GetTypeIndex<core::Int64>():
        fn(base::unchecked_get<Int64>(data_));
        break;
      case StorageType::GetTypeIndex<core::Double>():
        fn(base::unchecked_get<Double>(data_));
        break;
      case StorageType::GetTypeIndex<core::String>():
        fn(base::unchecked_get<String>(data_));
        break;
      case StorageType::GetTypeIndex<core::Id>():
        break;
      default:
        PERFETTO_FATAL("Invalid storage type");
    }
  }

  // Array of chunk data pointers (one per 2048-row chunk), or nullptr for Id.
  const void* const* raw_chunks() const;
  uint32_t chunk_count() const;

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
//
// Owns column metadata and delegates all chunk storage to `store`.
struct Column {
  StorageType type;
  Nullability nullability;
  SortState sort_state;
  DuplicateState duplicate_state;
  SpecializedStorage specialized_storage = SpecializedStorage{};
  uint32_t mutations = 0;

  // Estimated number of distinct values in the column, computed at
  // finalization. Drives equality-filter selectivity in the cost model
  // (result rows ~= row_count / estimated_distinct). 0 means unknown, in
  // which case the planner falls back to a data-blind heuristic.
  uint32_t estimated_distinct = 0;

  // Sole owner of all chunks for this column. Always non-null once owned by a
  // Dataframe.
  std::unique_ptr<ColumnStore> store = {};
};

// Creates a chunked ColumnStore from pre-populated Storage and NullStorage
// (used by AdhocDataframeBuilder).
std::unique_ptr<ColumnStore> MakeChunkedColumnStore(Storage storage,
                                                    NullStorage null_storage,
                                                    uint32_t row_count,
                                                    bool compact_sparse,
                                                    bool all_null_sparse);

}  // namespace perfetto::trace_processor::core::dataframe

namespace perfetto::trace_processor {

// Namespace alias for ergonomics.
namespace dataframe = core::dataframe;

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_CORE_DATAFRAME_TYPES_H_
