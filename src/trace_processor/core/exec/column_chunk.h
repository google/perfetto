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

#ifndef SRC_TRACE_PROCESSOR_CORE_EXEC_COLUMN_CHUNK_H_
#define SRC_TRACE_PROCESSOR_CORE_EXEC_COLUMN_CHUNK_H_

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/slab.h"

namespace perfetto::trace_processor::core::exec {

// One value of a column whose type is per row rather than per column.
// Trivially copyable, so that chunks of them are allocated as whole arrays
// without being written. A zeroed one is null.
struct alignas(8) Variant {
  static Variant Null() {
    Variant v(core::Null{});
    v.int64_ = 0;
    return v;
  }
  static Variant Int64(int64_t value) {
    Variant v(core::Int64{});
    v.int64_ = value;
    return v;
  }
  static Variant Double(double value) {
    Variant v(core::Double{});
    v.double_ = value;
    return v;
  }
  static Variant String(StringPool::Id value) {
    Variant v(core::String{});
    v.string_ = value;
    return v;
  }

  int64_t AsInt64() const {
    PERFETTO_DCHECK(type.Is<core::Int64>());
    return int64_;
  }
  double AsDouble() const {
    PERFETTO_DCHECK(type.Is<core::Double>());
    return double_;
  }
  StringPool::Id AsString() const {
    PERFETTO_DCHECK(type.Is<core::String>());
    return string_;
  }

  ValueType type;

 private:
  explicit Variant(ValueType t) : type(t) {}

  union {
    int64_t int64_;
    double double_;
    StringPool::Id string_;
  };
};

// One column of a RowBatch: a window onto storage the batch does not own.
// Row `row` of the batch is the value at `start() + row`, and so is its bit
// in the validity: moving the window moves both.
class ColumnView {
 public:
  struct FlatColumn {};
  // No storage: the value is where it would be stored. Always Uint32.
  struct SequenceColumn {};
  // `data()` is a Variant array and `type()` is meaningless.
  struct VariantColumn {};
  // Values only for the rows `validity()` has set, stored in row order: a row's
  // value is at the count of set bits before it (see popcount()). Only Expand
  // reads one.
  struct SparseColumn {};
  using Kind =
      base::TypeSet<FlatColumn, SequenceColumn, VariantColumn, SparseColumn>;

  // How a cell of the view is read, settled when the view is made: a flat
  // column of each type, with or without validity, a sequence with no null
  // rows, and anything else.
  enum class Layout : uint8_t {
    kUint32,
    kInt32,
    kInt64,
    kDouble,
    kString,
    kNullableUint32,
    kNullableInt32,
    kNullableInt64,
    kNullableDouble,
    kNullableString,
    kSequence,
    kOther,
  };

  ColumnView() = default;

  // Id is only a storage type for searching a sorted scan: a column read is
  // Uint32, and one with no storage is a Sequence().
  static ColumnView Reference(StorageType type,
                              const void* data,
                              const BitVector* validity = nullptr,
                              uint32_t start = 0) {
    PERFETTO_DCHECK(!type.Is<Id>());
    ColumnView view;
    view.type_ = type;
    view.kind_ = FlatColumn{};
    view.data_ = data;
    view.validity_ = validity;
    view.start_ = start;
    view.layout_ = FlatLayout(type, /*nullable=*/validity != nullptr);
    return view;
  }

  // A Uint32 column whose value at each row is where it would be stored, as a
  // dataframe's id column is. `validity` is null when no row is null.
  static ColumnView Sequence(const BitVector* validity, uint32_t start) {
    ColumnView view;
    view.type_ = Uint32{};
    view.kind_ = SequenceColumn{};
    view.validity_ = validity;
    view.start_ = start;
    view.layout_ = validity ? Layout::kOther : Layout::kSequence;
    return view;
  }

  // A column carrying a type per row rather than one for the whole column.
  static ColumnView Variants(const Variant* data, uint32_t start = 0) {
    ColumnView view;
    view.kind_ = VariantColumn{};
    view.data_ = data;
    view.start_ = start;
    return view;
  }

  // A sparse column, as a dataframe stores it. `data` is null for an Id
  // column, whose values are their positions in storage. `popcount[w]` is how
  // many bits of `validity` are set before word `w`.
  static ColumnView Sparse(StorageType type,
                           const void* data,
                           const BitVector* validity,
                           const uint32_t* popcount) {
    ColumnView view;
    view.type_ = type;
    view.kind_ = SparseColumn{};
    view.data_ = data;
    view.validity_ = validity;
    view.popcount_ = popcount;
    return view;
  }

  Kind kind() const { return kind_; }
  Layout layout() const { return layout_; }
  StorageType type() const { return type_; }

  // Where the batch's rows start in `data()` and `validity()`.
  uint32_t start() const { return start_; }
  void set_start(uint32_t start) { start_ = start; }

  // Retargets a pre-built flat/sequence view onto another chunk without
  // recomputing its type/kind/layout.
  PERFETTO_ALWAYS_INLINE void set_chunk(const void* data,
                                        const BitVector* validity,
                                        uint32_t start) {
    data_ = data;
    validity_ = validity;
    start_ = start;
  }

  // Retargets a pre-built sparse view onto another chunk.
  PERFETTO_ALWAYS_INLINE void set_sparse_chunk(const void* data,
                                               const BitVector* validity,
                                               const uint32_t* popcount,
                                               uint32_t start) {
    data_ = data;
    validity_ = validity;
    popcount_ = popcount;
    start_ = start;
  }

  // Where batch row `row` is stored.
  PERFETTO_ALWAYS_INLINE uint32_t Index(uint32_t row) const {
    return start_ + row;
  }

  // The value of batch row `row`, which must hold one.
  template <typename T>
  PERFETTO_ALWAYS_INLINE T At(uint32_t row) const {
    uint32_t index = start_ + row;
    // Sequences are Uint32, so are only read as uint32_t.
    if constexpr (std::is_same_v<T, uint32_t>) {
      if (kind_.Is<SequenceColumn>()) {
        return index;
      }
    } else {
      PERFETTO_DCHECK(!kind_.Is<SequenceColumn>());
    }
    PERFETTO_DCHECK(!kind_.Is<SparseColumn>());
    return static_cast<const T*>(data_)[index];
  }

  // Whether batch row `row` holds a value.
  PERFETTO_ALWAYS_INLINE bool IsValid(uint32_t row) const {
    return !validity_ || validity_->is_set(start_ + row);
  }

  // The values the window is onto, one per row. Not for a sparse column.
  const void* data() const {
    PERFETTO_DCHECK(!kind_.Is<SparseColumn>());
    return data_;
  }

  // The values of a flat or variant column, from the batch's first row.
  template <typename T>
  const T* Values() const {
    return static_cast<const T*>(data()) + start_;
  }

  // The values of a sparse column, and its popcount.
  const void* sparse_data() const {
    PERFETTO_DCHECK(kind_.Is<SparseColumn>());
    return data_;
  }
  const uint32_t* popcount() const { return popcount_; }

  // Which stored values are there, or null when they all are.
  const BitVector* validity() const { return validity_; }

 private:
  static Layout FlatLayout(StorageType type, bool nullable) {
    switch (type.index()) {
      case StorageType::GetTypeIndex<Uint32>():
        return nullable ? Layout::kNullableUint32 : Layout::kUint32;
      case StorageType::GetTypeIndex<Int32>():
        return nullable ? Layout::kNullableInt32 : Layout::kInt32;
      case StorageType::GetTypeIndex<Int64>():
        return nullable ? Layout::kNullableInt64 : Layout::kInt64;
      case StorageType::GetTypeIndex<Double>():
        return nullable ? Layout::kNullableDouble : Layout::kDouble;
      case StorageType::GetTypeIndex<String>():
        return nullable ? Layout::kNullableString : Layout::kString;
      default:
        return Layout::kOther;
    }
  }

  Kind kind_{FlatColumn{}};
  Layout layout_ = Layout::kOther;
  StorageType type_{Uint32{}};
  uint32_t start_ = 0;
  const void* data_ = nullptr;
  const BitVector* validity_ = nullptr;
  const uint32_t* popcount_ = nullptr;
};

// Whether `column` is a flat column of type `Tag`, which is what
// FlatColumnReader reads.
template <typename Tag>
bool IsFlat(const ColumnView& column) {
  return column.kind().Is<ColumnView::FlatColumn>() && column.type().Is<Tag>();
}

// The kind and storage type of a column view. These decide whether views from
// different batches can be combined. Kept apart from the view so columns can
// be compared after their batches are gone.
struct ColumnShape {
  static ColumnShape Of(const ColumnView& view) {
    return {view.kind(), view.type()};
  }

  ColumnView::Kind kind;
  StorageType type;
};

// Whether two batches' views of a column can be combined. A sequence and a
// stored Uint32 hold the same values: gathering turns one into the other. A
// sparse chunk and a flat chunk of the same type also represent the same
// logical column.
inline bool SameLogicalType(const ColumnShape& a, const ColumnShape& b) {
  auto is_uint32 = [](const ColumnShape& shape) {
    return (shape.kind.Is<ColumnView::FlatColumn>() ||
            shape.kind.Is<ColumnView::SequenceColumn>() ||
            shape.kind.Is<ColumnView::SparseColumn>()) &&
           shape.type.Is<Uint32>();
  };
  if (is_uint32(a) && is_uint32(b)) {
    return true;
  }
  auto is_typed = [](const ColumnShape& shape) {
    return shape.kind.Is<ColumnView::FlatColumn>() ||
           shape.kind.Is<ColumnView::SparseColumn>();
  };
  if (is_typed(a) && is_typed(b)) {
    return a.type == b.type;
  }
  return a.kind == b.kind &&
         (a.kind.Is<ColumnView::VariantColumn>() || a.type == b.type);
}

inline constexpr uint32_t kMaxBatchRows = 2048;
static_assert(kMaxBatchRows == kChunkSize,
              "Executor batch size must match storage chunk size");

// Which rows of a batch are kept, in the order they are read: the first of
// them, or some by index, none twice. Every column of a batch has the same
// rows, so one selection serves them all, and dropping or reordering rows
// changes it in place without touching a column.
class Selection {
 public:
  Selection() = default;
  Selection(const Selection&) = delete;
  Selection& operator=(const Selection&) = delete;

  // How many rows the batch has: every row kept is below it.
  uint32_t rows() const { return rows_; }

  // How many rows are kept.
  uint32_t size() const { return size_; }

  // Whether the rows kept are the first size() of them, so need no indices.
  bool prefix() const { return prefix_; }

  // The batch row the `i`th row kept is.
  PERFETTO_ALWAYS_INLINE uint32_t operator[](uint32_t i) const {
    PERFETTO_DCHECK(i < size_);
    return prefix_ ? i : indices_[i];
  }

  // The batch rows kept, unless prefix(): the first size() are in use. For
  // loops which would otherwise read prefix() again for every row.
  const uint16_t* indices() const {
    PERFETTO_DCHECK(!prefix_);
    return indices_;
  }

  // As operator[], but a copy. For loops which write: what they write could
  // alias the selection, which would then be read again for every row.
  struct Local {
    PERFETTO_ALWAYS_INLINE uint32_t operator[](uint32_t i) const {
      return indices ? indices[i] : i;
    }
    const uint16_t* indices;
  };
  Local local() const { return {prefix_ ? nullptr : indices_}; }

  // Keeps all of `rows` rows.
  void Reset(uint32_t rows) {
    PERFETTO_DCHECK(rows <= kMaxBatchRows);
    rows_ = rows;
    size_ = rows;
    prefix_ = true;
  }

  // Keeps the rows kept at `positions`, which are increasing.
  void Keep(base::Span<const uint32_t> positions);

  // Keeps the batch rows `rows`, which are kept already, in the order they are
  // kept.
  void KeepRows(base::Span<const uint32_t> rows);

  // Keeps the batch rows `rows`, which are kept already, in the order given.
  void Reorder(base::Span<const uint32_t> rows);

  // Narrows the selection to rows where `values[row] == value` (if `equal`)
  // or `values[row] != value` (if not). `values` has one entry per batch
  // row.
  void KeepMatching(const uint32_t* values, uint32_t value, bool equal);

  // Reverses the order of the rows kept.
  void Reverse();

  // Keeps `count` of the rows kept, from the `first`.
  void KeepRange(uint32_t first, uint32_t count);

  // Keeps the rows `other` does, copying only the indices in use.
  void CopyFrom(const Selection& other);

 private:
  uint32_t rows_ = 0;
  uint32_t size_ = 0;
  bool prefix_ = true;
  // Unless `prefix_`, the first `size_` are the rows kept; only those are
  // written.
  uint16_t indices_[kMaxBatchRows];
};

class RowBatch;

// The bytes one value of a column of `type` takes in a chunk: what a buffer
// for the column is taken for (see Context::TakeBuffer).
constexpr uint32_t ValueWidth(StorageType type) {
  // Id, Uint32, Int32 and String, stored as its interned id, are 4 bytes.
  return type.Is<Int64>() || type.Is<Double>() ? sizeof(int64_t)
                                               : sizeof(uint32_t);
}

// The bytes one of `view`'s values takes in a chunk.
inline uint32_t ValueWidth(const ColumnView& view) {
  return view.kind().Is<ColumnView::VariantColumn>() ? sizeof(Variant)
                                                     : ValueWidth(view.type());
}

// Where a row lives in a store of batches, packed into one uint32: the batch
// index in the high bits and the row within the batch in the low
// kPlaceRowBits.
inline constexpr uint32_t kPlaceRowBits = 11;
inline constexpr uint32_t kPlaceRowMask = (1u << kPlaceRowBits) - 1;
static_assert(kMaxBatchRows == (1u << kPlaceRowBits));

// Where one batch's values of a column are, as a ColumnView has them, flat
// enough to be copied into an array: row `row` of the batch is the value and
// the bit at `start + row`.
struct GatherSource {
  static GatherSource Of(const ColumnView& view) {
    return {view.data(), view.validity(), view.start(), false};
  }

  // Null for a sequence, whose value is where it would be stored.
  const void* data;
  // Null when every value is there.
  const BitVector* validity;
  uint32_t start;
  // Whether `data` stores only non-null rows (indexed by CountSetBitsBefore).
  bool sparse = false;
};

// kMaxBatchRows rows of one column: the buffer matching the column's type,
// plus which of its rows hold a value.
struct ColumnChunk {
  // kMaxBatchRows values of the width the chunk's buffer was taken for (see
  // BufferPool): allocated with the buffer, and reused, never reallocated, by
  // every column of that width which takes it after.
  Slab<uint8_t> storage;
  BitVector validity;

  // Copies the rows `batch` keeps of its `column` into this chunk from
  // `offset`, preserving value bits and nulls.
  void CopyFrom(const RowBatch& batch, uint32_t column, uint32_t offset);

  // For each row r in `kept` (or 0..`kept_count`-1 when `kept` is null),
  // copies the value stored at `places[r]` in `sources` into row r of this
  // chunk. Rows below `count` that aren't in `kept` are left unspecified. All
  // sources have the type of `like`, so the value width is dispatched on once.
  // `nullable` says whether any source has nulls, `sequence` whether any is a
  // sequence, and `sparse` whether sources store values only for non-null rows.
  void Gather(const ColumnView& like,
              const GatherSource* sources,
              const uint32_t* places,
              const uint16_t* kept,
              uint32_t kept_count,
              uint32_t count,
              bool nullable,
              bool sequence,
              bool sparse = false);

  // Copies the first `count` of `data`, present where `present` says if not
  // null, into this chunk, and views them.
  template <typename T>
  ColumnView Fill(const T* data, const BitVector* present, uint32_t count) {
    T* copy = Values<T>();
    memcpy(copy, data, count * sizeof(T));
    const BitVector* kept = nullptr;
    if (present) {
      SizeValidity();
      validity.FillBits(0, count, false);
      validity.OrBitsFrom(0, *present, 0, count);
      kept = &validity;
    }
    using Type = typename TypeTagFor<T>::type;
    return ColumnView::Reference(StorageType{Type{}}, copy, kept);
  }

  // Views the populated chunk with the source's representation. A sequence
  // becomes stored Uint32 values. The chunk must outlive the view.
  ColumnView View(const ColumnView& source, bool nullable) const;

  // Gives the validity kMaxBatchRows bits, which it then keeps.
  void SizeValidity() {
    if (PERFETTO_UNLIKELY(validity.size() != kMaxBatchRows)) {
      GrowValidity();
    }
  }

  // The chunk's kMaxBatchRows values of T. The chunk's buffer must have been
  // taken for values at least as wide as T.
  template <typename T>
  T* Values() {
    static_assert(sizeof(T) <= kMaxValueSize && alignof(T) <= kMaxValueSize);
    PERFETTO_DCHECK(uint64_t{kMaxBatchRows} * sizeof(T) <= storage.size());
    return reinterpret_cast<T*>(storage.data());
  }
  template <typename T>
  const T* Values() const {
    PERFETTO_DCHECK(uint64_t{kMaxBatchRows} * sizeof(T) <= storage.size());
    return reinterpret_cast<const T*>(storage.data());
  }

  // The size of the largest type a chunk holds.
  static constexpr size_t kMaxValueSize = sizeof(Variant);

 private:
  PERFETTO_NO_INLINE void GrowValidity();
};

class BufferPool;

// The storage one column of a batch is in, if the batch owns it rather than
// borrowing storage which outlives the run: up to kMaxBatchRows values and
// which of them are there.
//
// A handle: copies share the storage, and the last to go gives it back to the
// BufferPool it came from. It is only ever used from one thread, so counting
// copies costs no atomics. Whoever takes it from the pool fills it before
// sharing it; nothing writes to it after.
class ColumnBuffer {
 public:
  ColumnBuffer() = default;
  // Lets go of a buffer a run took (see RunArena).
  void EndRun(uint64_t) { *this = ColumnBuffer(); }
  ColumnBuffer(const ColumnBuffer& other) : block_(other.block_) {
    if (block_) {
      ++block_->references;
    }
  }
  ColumnBuffer& operator=(const ColumnBuffer& other) {
    ColumnBuffer copy(other);
    std::swap(block_, copy.block_);
    return *this;
  }
  ColumnBuffer(ColumnBuffer&& other) noexcept
      : block_(std::exchange(other.block_, nullptr)) {}
  ColumnBuffer& operator=(ColumnBuffer&& other) noexcept {
    if (this != &other) {
      Release();
      block_ = std::exchange(other.block_, nullptr);
    }
    return *this;
  }
  ~ColumnBuffer() { Release(); }

  explicit operator bool() const { return block_ != nullptr; }

  // Whether this is the only handle on the buffer, so no batch is onto it.
  bool unshared() const { return block_ && block_->references == 1; }

  ColumnChunk& chunk() const { return block_->chunk; }

  // Moves the chunk out of an unshared buffer, leaving this handle empty. The
  // drained block is not returned to the pool's free list.
  inline ColumnChunk TakeChunk();

 private:
  friend class BufferPool;

  struct Block {
    ColumnChunk chunk;
    BufferPool* pool = nullptr;
    uint32_t references = 0;
    // Which of the pool's widths the chunk's storage is sized for.
    uint32_t width_class = 0;
    // While no handle holds it, the next block of its width the pool can give
    // out.
    Block* next_free = nullptr;
  };

  explicit ColumnBuffer(Block* block) : block_(block) { ++block_->references; }
  inline void Release();

  Block* block_ = nullptr;
};

// The buffers the batches of one execution own their columns in, kept by the
// width of the values they hold: 4, 8 or 16 bytes (see ValueWidth). Each
// buffer's storage is sized for its width, so a column takes no more memory
// than its values need.
//
// Once no batch holds a buffer, it comes back to the free list of its width
// and is the next of that width given out, while it is likely still in cache.
// Buffers are kept until the pool goes, so a run which has reached its working
// set allocates nothing more.
class BufferPool {
 public:
  BufferPool();
  ~BufferPool();
  BufferPool(const BufferPool&) = delete;
  BufferPool& operator=(const BufferPool&) = delete;

  // A buffer no batch holds, for values `width` bytes wide, holding whatever
  // it last held.
  PERFETTO_ALWAYS_INLINE ColumnBuffer Take(uint32_t width) {
    uint32_t width_class = ClassOf(width);
    ColumnBuffer::Block* block = free_[width_class];
    if (PERFETTO_UNLIKELY(!block)) {
      return ColumnBuffer(NewBlock(width_class));
    }
    free_[width_class] = block->next_free;
    return ColumnBuffer(block);
  }

  // The bytes of value storage the pool has allocated, held or free.
  uint64_t allocated_bytes() const { return allocated_bytes_; }

 private:
  friend class ColumnBuffer;

  // One free list per width: 4, 8 and 16 bytes.
  static constexpr uint32_t kWidthClasses = 3;
  static_assert(ColumnChunk::kMaxValueSize == 4u << (kWidthClasses - 1));

  static PERFETTO_ALWAYS_INLINE uint32_t ClassOf(uint32_t width) {
    PERFETTO_DCHECK(width == 4 || width == 8 || width == 16);
    return width == 4 ? 0 : (width == 8 ? 1 : 2);
  }

  ColumnBuffer::Block* NewBlock(uint32_t width_class);
  void OnChunkTaken(uint64_t bytes) { allocated_bytes_ -= bytes; }
  void GiveBack(ColumnBuffer::Block* block) {
    block->next_free = free_[block->width_class];
    free_[block->width_class] = block;
  }

  std::vector<std::unique_ptr<ColumnBuffer::Block>> blocks_;
  std::array<ColumnBuffer::Block*, kWidthClasses> free_{};
  uint64_t allocated_bytes_ = 0;
};

inline void ColumnBuffer::Release() {
  if (block_ && --block_->references == 0) {
    block_->pool->GiveBack(block_);
  }
  block_ = nullptr;
}

inline ColumnChunk ColumnBuffer::TakeChunk() {
  PERFETTO_DCHECK(unshared());
  ColumnChunk out = std::move(block_->chunk);
  block_->chunk = ColumnChunk();
  block_->pool->OnChunkTaken(out.storage.size());
  block_->references = 0;
  block_ = nullptr;
  return out;
}

}  // namespace perfetto::trace_processor::core::exec

#endif  // SRC_TRACE_PROCESSOR_CORE_EXEC_COLUMN_CHUNK_H_
