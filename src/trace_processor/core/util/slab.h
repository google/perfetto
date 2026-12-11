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

#ifndef SRC_TRACE_PROCESSOR_CORE_UTIL_SLAB_H_
#define SRC_TRACE_PROCESSOR_CORE_UTIL_SLAB_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/utils.h"
#include "perfetto/public/compiler.h"

namespace perfetto::trace_processor::core {

template <typename T>
class FlexVector;

namespace internal {

// Alignment of every slab allocation. 64 bytes is the widest SIMD register
// we target and the alignment Arrow recommends for its buffers, so a slab
// and a buffer mapped out of an Arrow file are interchangeable.
inline constexpr size_t kSlabAlignment = 64;

// Allocations too small to hold a whole vector register cannot benefit from
// the wider alignment, and paying for it on the many tiny slabs the parser
// creates measurably costs memory.
inline constexpr size_t SlabAlignment(uint64_t bytes, size_t align) {
  return bytes >= kSlabAlignment ? kSlabAlignment : align;
}

// Unmaps a slab mapped by GrowFlexVector(). Defined in flex_vector.cc.
void UnmapSlab(void* data, uint64_t mapped_bytes);

// Frees a slab's memory (AlignedFree by default, or UnmapSlab if mapped).
struct SlabDeleter {
  void operator()(void* data) const {
    if (PERFETTO_UNLIKELY(mapped_bytes)) {
      UnmapSlab(data, mapped_bytes);
    } else {
      base::AlignedFree(data);
    }
  }
  uint64_t mapped_bytes = 0;
};

}  // namespace internal

// A memory-aligned contiguous block of trivially constructible and destructible
// elements. Basically just a thin wrapper around a std::unique_ptr and a size
// but with enforced alignment and additional compile-time checks.
//
// This class enforces several important constraints:
// - Elements must be trivially copyable and destructible. Memory is not
//   initialized: every element must be written before it is read
//
// Usage example:
//   auto slab = Slab<float>::Alloc(1024);  // Allocates space for 1024 floats
//   for (size_t i = 0; i < slab.size(); ++i) {
//     slab[i] = static_cast<float>(i);
//   }
template <typename T>
class Slab {
 public:
  static_assert(std::is_trivially_copyable_v<T>,
                "Slab elements must be trivially copyable");
  static_assert(std::is_trivially_destructible_v<T>,
                "Slab elements must be trivially destructible");

  using value_type = T;
  using const_iterator = const T*;

  // Default constructor creates an empty slab.
  Slab() = default;

  // Moving leaves `other` empty.
  Slab(Slab&& other) noexcept
      : data_(std::move(other.data_)), size_(std::exchange(other.size_, 0)) {}
  Slab& operator=(Slab&& other) noexcept {
    data_ = std::move(other.data_);
    size_ = std::exchange(other.size_, 0);
    return *this;
  }

  // Copy operations are deleted to avoid accidental copies.
  Slab(const Slab&) = delete;
  Slab& operator=(const Slab&) = delete;

  static constexpr size_t kAlignment = internal::kSlabAlignment;
  static_assert(alignof(T) <= kAlignment, "T is over-aligned for a Slab");

  // Allocates a new slab with the specified number of elements.
  //
  // size: Number of elements to allocate space for.
  // Returns a new Slab object with the requested capacity.
  static Slab<T> Alloc(uint64_t size) {
    uint64_t bytes = size * sizeof(T);
    size_t alignment = internal::SlabAlignment(bytes, alignof(T));
    return Slab(static_cast<T*>(base::AlignedAlloc(alignment, bytes)), size);
  }

  // Shrinks the logical size without changing the underlying allocation.
  void Truncate(uint64_t size) {
    PERFETTO_CHECK(size <= size_);
    size_ = size;
  }

  // Transfers this allocation into a byte slab without copying.
  Slab<uint8_t> TakeAsBytes() && {
    static_assert(std::is_trivially_copyable_v<T>);
    uint64_t bytes = size_ * sizeof(T);
    size_ = 0;
    uint64_t mapped_bytes = std::exchange(data_.get_deleter().mapped_bytes, 0);
    return Slab<uint8_t>(reinterpret_cast<uint8_t*>(data_.release()), bytes,
                         mapped_bytes);
  }

  // Returns a pointer to the underlying data.
  PERFETTO_ALWAYS_INLINE const T* data() const { return data_.get(); }
  PERFETTO_ALWAYS_INLINE T* data() { return data_.get(); }

  // Returns the number of elements in the slab.
  PERFETTO_ALWAYS_INLINE uint64_t size() const { return size_; }
  PERFETTO_ALWAYS_INLINE base::Span<T> mutable_span() {
    return base::Span<T>(data(), data() + size());
  }
  PERFETTO_ALWAYS_INLINE base::Span<const T> span() const {
    return base::Span<const T>(data(), data() + size());
  }
  PERFETTO_ALWAYS_INLINE operator base::Span<T>() { return mutable_span(); }
  PERFETTO_ALWAYS_INLINE operator base::Span<const T>() const { return span(); }

  // Returns iterators for range-based for loops.
  PERFETTO_ALWAYS_INLINE T* begin() const { return data_.get(); }
  PERFETTO_ALWAYS_INLINE T* end() const { return data_.get() + size_; }

  // Provides indexed access to elements.
  PERFETTO_ALWAYS_INLINE T& operator[](uint64_t i) const {
    return data_.get()[i];
  }

 private:
  template <typename U>
  friend class Slab;
  friend class FlexVector<T>;

  // Constructor used by Alloc.
  Slab(T* data, uint64_t size, uint64_t mapped_bytes = 0)
      : data_(data, internal::SlabDeleter{mapped_bytes}), size_(size) {}

  // Transfers ownership out to FlexVector::GrowTo before reallocation.
  T* Release(uint64_t* mapped_bytes) {
    size_ = 0;
    *mapped_bytes = std::exchange(data_.get_deleter().mapped_bytes, 0);
    return data_.release();
  }

  // Adopts `size` elements allocated by GrowFlexVector().
  void Adopt(T* data, uint64_t size, uint64_t mapped_bytes) {
    data_.reset(data);
    data_.get_deleter().mapped_bytes = mapped_bytes;
    size_ = size;
  }

  std::unique_ptr<T, internal::SlabDeleter> data_;

  // Number of elements in the slab.
  uint64_t size_ = 0;
};

}  // namespace perfetto::trace_processor::core

#endif  // SRC_TRACE_PROCESSOR_CORE_UTIL_SLAB_H_
