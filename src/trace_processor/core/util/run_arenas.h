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

#ifndef SRC_TRACE_PROCESSOR_CORE_UTIL_RUN_ARENAS_H_
#define SRC_TRACE_PROCESSOR_CORE_UTIL_RUN_ARENAS_H_

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>

#include "perfetto/ext/base/flat_hash_map.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"
#include "src/trace_processor/core/util/object_arena.h"

// Arenas for what a run uses, one for each thing that should happen to it when
// the run ends. Each is cleared at the end of every run and destroyed with its
// owner:
//
//   RunArena:     containers a run fills. Emptied, and memory over
//                 kRunKeptBytes freed.
//   ScratchArena: containers used within a call. Emptied, memory kept.
//   ValueArena:   plain values. Put back to the value they were made with.
//
// Anything which should outlive a run untouched goes in an ObjectArena.

namespace perfetto::trace_processor::core {

// Memory of up to this many bytes is kept across runs, so work run over and
// over on small inputs allocates nothing after its first run. Anything larger
// is given back as soon as the run ends.
inline constexpr uint64_t kRunKeptBytes = 64 * 1024;

// Empties a container, keeping its memory only if that is at most `kept`
// bytes. Each container type a RunArena or ScratchArena holds has one, unless
// it empties itself with an EndRun() of its own.
template <typename T>
void Empty(FlexVector<T>* v, uint64_t kept) {
  if (v->capacity() * sizeof(T) > kept) {
    *v = FlexVector<T>();
  } else {
    v->clear();
  }
}

inline void Empty(BitVector* v, uint64_t kept) {
  if (v->capacity() / 8 > kept) {
    *v = BitVector();
  } else {
    v->clear();
  }
}

template <typename K, typename V, typename H, typename E>
void Empty(base::FlatHashMapV2<K, V, H, E>* map, uint64_t kept) {
  if (map->capacity() * (sizeof(K) + sizeof(V)) > kept) {
    *map = base::FlatHashMapV2<K, V, H, E>();
  } else {
    map->Clear();
  }
}

namespace internal {

// Containers emptied together, keeping at most `kKept` bytes of each.
template <uint64_t kKept>
class EmptiedArena {
 public:
  template <typename T, typename... Args>
  T* New(Args&&... args) {
    T* object = objects_.New<T>(std::forward<Args>(args)...);
    entries_.push_back({object, &EmptyOne<T>});
    return object;
  }

  // Whether nothing was made in the arena.
  bool empty() const { return entries_.empty(); }

  // Empties every container, oldest first.
  void Clear() {
    for (const Entry& entry : entries_) {
      entry.empty(entry.object);
    }
  }

 private:
  struct Entry {
    void* object;
    void (*empty)(void*);
  };

  template <typename T>
  static void EmptyOne(void* object) {
    if constexpr (HasEndRun<T>(0)) {
      static_cast<T*>(object)->EndRun();
    } else {
      Empty(static_cast<T*>(object), kKept);
    }
  }
  template <typename T>
  static constexpr auto HasEndRun(int)
      -> decltype(std::declval<T&>().EndRun(), bool()) {
    return true;
  }
  template <typename T>
  static constexpr bool HasEndRun(...) {
    return false;
  }

  ObjectArena objects_;
  FlexVector<Entry> entries_;
};

}  // namespace internal

// Containers a run fills: emptied when it ends, keeping only small memory.
using RunArena = internal::EmptiedArena<kRunKeptBytes>;

// Containers used within a call and refilled by the next: emptied when a run
// ends, so nothing a run left is seen by the next, but their memory is kept.
using ScratchArena =
    internal::EmptiedArena<std::numeric_limits<uint64_t>::max()>;

// Plain values a run changes, each put back to the value it was made with when
// the run ends. Values are packed into chunks alongside a copy of how they
// started, so putting them back is a copy per chunk.
class ValueArena {
 public:
  ValueArena() = default;
  ~ValueArena();
  ValueArena(const ValueArena&) = delete;
  ValueArena& operator=(const ValueArena&) = delete;
  ValueArena(ValueArena&&) = delete;
  ValueArena& operator=(ValueArena&&) = delete;

  template <typename T>
  T* New(T initial) {
    static_assert(
        std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T>,
        "only plain values are put back by a copy");
    static_assert(sizeof(T) <= kChunkBytes && alignof(T) <= kChunkAlign);
    Slot slot = Allocate(sizeof(T), alignof(T));
    memcpy(slot.value, &initial, sizeof(T));
    memcpy(slot.initial, &initial, sizeof(T));
    return static_cast<T*>(slot.value);
  }

  // Whether no value was made in the arena.
  bool empty() const { return chunks_.empty(); }

  // Puts every value back to the value it was made with.
  void Clear();

 private:
  static constexpr size_t kChunkBytes = 256;
  static constexpr size_t kChunkAlign = 16;

  struct Chunk {
    alignas(kChunkAlign) uint8_t values[kChunkBytes];
    uint8_t initial[kChunkBytes];
    size_t used;
    Chunk* next;
  };

  struct Slot {
    void* value;
    void* initial;
  };
  Slot Allocate(size_t size, size_t align);

  // The newest chunk, which values are added to.
  Chunk* head_ = nullptr;
};

}  // namespace perfetto::trace_processor::core

#endif  // SRC_TRACE_PROCESSOR_CORE_UTIL_RUN_ARENAS_H_
