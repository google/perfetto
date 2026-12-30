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

#ifndef SRC_TRACE_PROCESSOR_CORE_UTIL_FLEX_VECTOR_H_
#define SRC_TRACE_PROCESSOR_CORE_UTIL_FLEX_VECTOR_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/utils.h"
#include "perfetto/public/compiler.h"
#include "src/trace_processor/core/util/slab.h"

namespace perfetto::trace_processor::core {
namespace internal {

// Minimum allocation size in bytes when a FlexVector grows from empty.
inline constexpr size_t kFlexVectorMinGrowthBytes = 64;

// The growth factor when a FlexVector runs out of capacity. This is set to
// 1.5x to avoid excessive memory usage while still providing a reasonable
// growth rate.
inline constexpr double kFlexVectorGrowthFactor = 1.5;

// A FlexVector's allocation after it grows.
struct GrownFlexVector {
  void* data;
  uint64_t capacity;
};

// Allocates a new grown buffer for a FlexVector without copying or freeing the
// old allocation (used for non-trivially-copyable element types).
GrownFlexVector AllocFlexVector(uint64_t capacity,
                                uint64_t min_capacity,
                                size_t width,
                                size_t align);

// Grows the FlexVector allocation `data`, which holds `capacity` elements of
// `width` bytes aligned to `align`. The new capacity is at least `min_capacity`
// and at least kFlexVectorGrowthFactor times the old one. Copies the first
// `used_bytes` and frees the old allocation. Not a template, so every
// trivially-copyable FlexVector shares one copy of this code.
GrownFlexVector GrowFlexVector(void* data,
                               uint64_t used_bytes,
                               uint64_t capacity,
                               uint64_t min_capacity,
                               size_t width,
                               size_t align);

// Allocates exact capacity `count` elements of `width` bytes aligned to
// `align`, or returns nullptr if `count == 0`.
void* AllocExactFlexVector(uint64_t count, size_t width, size_t align);

}  // namespace internal

// A dynamically resizable vector with aligned memory allocation.
//
// FlexVector provides a vector-like container optimized for
// performance-critical operations:
// 1. Custom memory alignment guarantees (64-byte SIMD alignment when >= 64B)
// 2. No initialization of trivially-default-constructible elements on resize
// 3. Fast memcpy growth for trivially copyable types, placement-move for others
// 4. Explicit control over memory growth policies (1.5x, zero-alloc when empty)
template <typename T>
class FlexVector {
 public:
  static constexpr double kGrowthFactor = internal::kFlexVectorGrowthFactor;

  using value_type = T;
  using size_type = uint64_t;
  using difference_type = std::ptrdiff_t;
  using reference = T&;
  using const_reference = const T&;
  using pointer = T*;
  using const_pointer = const T*;
  using iterator = T*;
  using const_iterator = const T*;

  // Default constructor creates an empty vector with no allocation.
  FlexVector() = default;
  ~FlexVector() {
    DestroyRange(data_, size_);
    base::AlignedFree(data_);
  }

  FlexVector(const FlexVector&) = delete;
  FlexVector& operator=(const FlexVector&) = delete;

  // Moving leaves `other` empty, as std::vector does.
  FlexVector(FlexVector&& other) noexcept
      : data_(std::exchange(other.data_, nullptr)),
        capacity_(std::exchange(other.capacity_, 0)),
        size_(std::exchange(other.size_, 0)) {}
  FlexVector& operator=(FlexVector&& other) noexcept {
    if (this != &other) {
      DestroyRange(data_, size_);
      base::AlignedFree(data_);
      data_ = std::exchange(other.data_, nullptr);
      capacity_ = std::exchange(other.capacity_, 0);
      size_ = std::exchange(other.size_, 0);
    }
    return *this;
  }

  // A vector holding `values`, for lists written out in full.
  FlexVector(std::initializer_list<T> values) {
    reserve(values.size());
    for (const T& value : values) {
      push_back(value);
    }
  }

  // A vector holding a copy of `values`.
  static FlexVector<T> CopyOf(base::Span<const T> values) {
    FlexVector<T> v = CreateWithSize(values.size());
    if (!values.empty()) {
      if constexpr (std::is_trivially_copyable_v<T>) {
        memcpy(v.data(), values.data(), values.size() * sizeof(T));
      } else {
        for (uint64_t i = 0; i < values.size(); ++i) {
          v.data_[i] = values.b[i];
        }
      }
    }
    return v;
  }

  // Allocates a new FlexVector with the specified initial capacity.
  static FlexVector<T> CreateWithCapacity(uint64_t capacity) {
    return FlexVector(capacity, 0);
  }

  // Allocates a new FlexVector with the specified initial size. Trivially
  // default-constructible values are *not* initialized; this is the main
  // reason why this class exists vs std::vector.
  static FlexVector<T> CreateWithSize(uint64_t size) {
    return FlexVector(size, size);
  }

  // Allocates a new FlexVector with `size` elements, all set to `value`.
  static FlexVector<T> CreateFilled(uint64_t size, const T& value) {
    FlexVector<T> v = CreateWithCapacity(size);
    v.push_back_multiple(value, size);
    return v;
  }

  // Constructs an element in-place at the end of the vector.
  template <typename... Args>
  PERFETTO_ALWAYS_INLINE T& emplace_back(Args&&... args) {
    PERFETTO_DCHECK(size_ <= capacity_);
    if (PERFETTO_UNLIKELY(size_ == capacity_)) {
      GrowTo(size_ + 1);
    }
    T* slot = new (data_ + size_) T(std::forward<Args>(args)...);
    ++size_;
    return *slot;
  }

  // Adds `value` to the end of the vector.
  PERFETTO_ALWAYS_INLINE void push_back(const T& value) { emplace_back(value); }
  PERFETTO_ALWAYS_INLINE void push_back(T&& value) {
    emplace_back(std::move(value));
  }

  // Adds `count` elements of `value` to the end of the vector.
  PERFETTO_ALWAYS_INLINE void push_back_multiple(const T& value,
                                                 uint64_t count) {
    PERFETTO_DCHECK(size_ <= capacity_);
    if (PERFETTO_UNLIKELY(size_ + count > capacity_)) {
      GrowTo(size_ + count);
    }
    // Filled through a local pointer and size: a store through `data_` could
    // alias `size_`, which would otherwise be written back every element.
    T* begin = data_ + size_;
    if constexpr (std::is_trivially_copyable_v<T>) {
      std::fill(begin, begin + count, value);
    } else {
      std::uninitialized_fill_n(begin, count, value);
    }
    size_ += count;
  }

  // Adds `values` to the end of the vector.
  void append(base::Span<const T> values) {
    reserve(size_ + values.size());
    if (!values.empty()) {
      if constexpr (std::is_trivially_copyable_v<T>) {
        memcpy(data_ + size_, values.data(), values.size() * sizeof(T));
      } else {
        std::uninitialized_copy_n(values.data(), values.size(), data_ + size_);
      }
    }
    size_ += values.size();
  }

  // Replaces the contents with `count` copies of `value`.
  void assign(uint64_t count, const T& value) {
    clear();
    push_back_multiple(value, count);
  }

  // Removes the last element from the vector. Should not be called on an
  // empty vector.
  PERFETTO_ALWAYS_INLINE void pop_back() {
    PERFETTO_DCHECK(size_ > 0);
    --size_;
    if constexpr (!std::is_trivially_destructible_v<T>) {
      data_[size_].~T();
    }
  }

  // Provides indexed access to elements with bounds checking in debug mode.
  PERFETTO_ALWAYS_INLINE T& operator[](uint64_t i) {
    PERFETTO_DCHECK(i < size_);
    return data_[i];
  }

  PERFETTO_ALWAYS_INLINE const T& operator[](uint64_t i) const {
    PERFETTO_DCHECK(i < size_);
    return data_[i];
  }

  // Clears the vector, resetting its size to zero.
  void clear() {
    DestroyRange(data_, size_);
    size_ = 0;
  }

  // Ensures capacity for at least `new_capacity` elements. Growth stays
  // amortized: when reallocating, the capacity at least multiplies by
  // `kGrowthFactor`, so interleaving reserve calls with push_backs cannot
  // degrade to quadratic copying.
  void reserve(uint64_t new_capacity) {
    if (new_capacity > capacity_) {
      GrowTo(new_capacity);
    }
  }

  // Resizes the vector to the specified size. If growing, trivially
  // default-constructible elements are uninitialized; non-trivial elements
  // are value-initialized.
  void resize(uint64_t new_size) {
    if (new_size < size_) {
      DestroyRange(data_ + new_size, size_ - new_size);
    } else if (new_size > size_) {
      reserve(new_size);
      if constexpr (!std::is_trivially_copyable_v<T> ||
                    !std::is_trivially_destructible_v<T>) {
        std::uninitialized_value_construct_n(data_ + size_, new_size - size_);
      }
    }
    size_ = new_size;
  }

  // Shrinks the memory allocated by the vector to match its size.
  void shrink_to_fit() {
    if (size_ == capacity_) {
      return;
    }
    if (size_ == 0) {
      base::AlignedFree(data_);
      data_ = nullptr;
      capacity_ = 0;
      return;
    }
    T* new_data = static_cast<T*>(
        internal::AllocExactFlexVector(size_, sizeof(T), alignof(T)));
    MoveOrCopyAndDestroy(data_, new_data, size_);
    base::AlignedFree(data_);
    data_ = new_data;
    capacity_ = size_;
  }

  // Access to the underlying data and size.
  PERFETTO_ALWAYS_INLINE T* data() { return data_; }
  PERFETTO_ALWAYS_INLINE const T* data() const { return data_; }
  PERFETTO_ALWAYS_INLINE uint64_t size() const { return size_; }
  PERFETTO_ALWAYS_INLINE bool empty() const { return size_ == 0; }
  PERFETTO_ALWAYS_INLINE base::Span<T> mutable_span() {
    return base::Span<T>(data_, data_ + size_);
  }
  PERFETTO_ALWAYS_INLINE base::Span<const T> span() const {
    return base::Span<const T>(data_, data_ + size_);
  }
  operator base::Span<const T>() const { return span(); }

  // Iterators for range-based for loops.
  PERFETTO_ALWAYS_INLINE const T* begin() const { return data_; }
  PERFETTO_ALWAYS_INLINE const T* end() const { return data_ + size_; }
  PERFETTO_ALWAYS_INLINE T* begin() { return data_; }
  PERFETTO_ALWAYS_INLINE T* end() { return data_ + size_; }

  PERFETTO_ALWAYS_INLINE const T& back() const {
    PERFETTO_DCHECK(!empty());
    return data_[size_ - 1];
  }
  PERFETTO_ALWAYS_INLINE T& back() {
    PERFETTO_DCHECK(!empty());
    return data_[size_ - 1];
  }

  // Returns the current capacity (maximum size without reallocation).
  PERFETTO_ALWAYS_INLINE uint64_t capacity() const { return capacity_; }

  // Transfers the backing allocation with its logical size. Any spare capacity
  // remains allocated but is no longer part of the returned slab's size.
  Slab<T> TakeSlab() && {
    static_assert(std::is_trivially_copyable_v<T> &&
                  std::is_trivially_destructible_v<T>);
    capacity_ = 0;
    return Slab<T>(std::exchange(data_, nullptr), std::exchange(size_, 0));
  }

 private:
  explicit FlexVector(uint64_t capacity, uint64_t size)
      : data_(static_cast<T*>(
            internal::AllocExactFlexVector(capacity, sizeof(T), alignof(T)))),
        capacity_(capacity),
        size_(size) {
    if constexpr (!std::is_trivially_copyable_v<T> ||
                  !std::is_trivially_destructible_v<T>) {
      std::uninitialized_value_construct_n(data_, size_);
    }
  }

  static void DestroyRange(T* ptr, uint64_t count) {
    if constexpr (!std::is_trivially_destructible_v<T>) {
      std::destroy_n(ptr, count);
    } else {
      base::ignore_result(ptr, count);
    }
  }

  static void MoveOrCopyAndDestroy(T* src, T* dst, uint64_t count) {
    if (count == 0) {
      return;
    }
    if constexpr (std::is_trivially_copyable_v<T>) {
      memcpy(dst, src, count * sizeof(T));
    } else {
      for (uint64_t i = 0; i < count; ++i) {
        new (dst + i) T(std::move(src[i]));
        src[i].~T();
      }
    }
  }

  // Grows the capacity to at least `min_capacity`, and by at least
  // kGrowthFactor.
  PERFETTO_NO_INLINE void GrowTo(uint64_t min_capacity) {
    if constexpr (std::is_trivially_copyable_v<T>) {
      internal::GrownFlexVector grown =
          internal::GrowFlexVector(data_, size_ * sizeof(T), capacity_,
                                   min_capacity, sizeof(T), alignof(T));
      data_ = static_cast<T*>(grown.data);
      capacity_ = grown.capacity;
    } else {
      internal::GrownFlexVector grown = internal::AllocFlexVector(
          capacity_, min_capacity, sizeof(T), alignof(T));
      T* new_data = static_cast<T*>(grown.data);
      MoveOrCopyAndDestroy(data_, new_data, size_);
      base::AlignedFree(data_);
      data_ = new_data;
      capacity_ = grown.capacity;
    }
  }

  T* data_ = nullptr;
  uint64_t capacity_ = 0;
  uint64_t size_ = 0;
};

}  // namespace perfetto::trace_processor::core

#endif  // SRC_TRACE_PROCESSOR_CORE_UTIL_FLEX_VECTOR_H_
