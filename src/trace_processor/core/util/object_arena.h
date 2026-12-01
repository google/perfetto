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

#ifndef SRC_TRACE_PROCESSOR_CORE_UTIL_OBJECT_ARENA_H_
#define SRC_TRACE_PROCESSOR_CORE_UTIL_OBJECT_ARENA_H_

#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>

#include "perfetto/base/compiler.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core {

// Storage of up to this many bytes is kept across runs, so work run over and
// over on small inputs allocates nothing after its first run. Anything larger
// is given back as soon as the run ends.
inline constexpr uint64_t kRunKeptBytes = 64 * 1024;

template <typename T>
void EndRunOf(FlexVector<T>* v) {
  if (v->capacity() * sizeof(T) > kRunKeptBytes) {
    *v = FlexVector<T>();
  } else {
    v->clear();
  }
}

inline void EndRunOf(BitVector* v) {
  if (v->size() / 8 > kRunKeptBytes) {
    *v = BitVector();
  } else {
    v->clear();
  }
}

namespace internal {
struct ArenaEntry {
  void* object;
  void (*fn)(void*);
};
}  // namespace internal

// Objects which are emptied together when a run ends, such as those a step
// fills during one run of it. Made with ObjectArena::NewForRun().
class RunScope {
 public:
  // Empties each object, oldest first: a container as EndRunOf() says, any
  // other type by its own EndRun().
  void EndRun();

 private:
  friend class ObjectArena;
  FlexVector<internal::ArenaEntry> entries_;
};

// Owns data structures which are freed together: the objects a plan or an
// execution is made of, and the containers they fill. Whoever uses an object
// holds a plain pointer to it, so needs no destructor of its own.
//
// Objects are destroyed newest first when the arena is. A type which is
// trivially destructible costs nothing beyond its memory; any other type adds
// one destroy function to the binary, however many of it are made.
//
// An object made with NewForRun() is also emptied each time its RunScope's run
// ends.
class ObjectArena {
 public:
  ObjectArena() = default;
  ~ObjectArena();
  ObjectArena(const ObjectArena&) = delete;
  ObjectArena& operator=(const ObjectArena&) = delete;
  ObjectArena(ObjectArena&&) = delete;
  ObjectArena& operator=(ObjectArena&&) = delete;

  // Makes a T which lives as long as the arena.
  template <typename T, typename... Args>
  T* New(Args&&... args) {
    T* object = Construct<T>(std::forward<Args>(args)...);
    if constexpr (!std::is_trivially_destructible_v<T>) {
      AddDestroy(object, &Destroy<T>);
    }
    return object;
  }

  // Like New(), but the T is also emptied each time `scope`'s run ends.
  template <typename T, typename... Args>
  T* NewForRun(RunScope& scope, Args&&... args) {
    T* object = New<T>(std::forward<Args>(args)...);
    scope.entries_.push_back({object, &EndRunThunk<T>});
    return object;
  }

  // Makes `count` value-initialized Ts which live as long as the arena.
  template <typename T>
  base::Span<T> NewArray(size_t count) {
    static_assert(std::is_trivially_destructible_v<T>,
                  "an array's elements are never destroyed");
    T* begin = static_cast<T*>(Allocate(sizeof(T) * count, alignof(T)));
    for (size_t i = 0; i < count; ++i) {
      new (begin + i) T();
    }
    return {begin, begin + count};
  }

 private:
  struct Block;

  template <typename T, typename... Args>
  T* Construct(Args&&... args) {
    return new (Allocate(sizeof(T), alignof(T))) T(std::forward<Args>(args)...);
  }
  template <typename T>
  static void Destroy(void* object) {
    static_cast<T*>(object)->~T();
  }
  template <typename T>
  static void EndRunThunk(void* object) {
    if constexpr (HasEndRun<T>(0)) {
      static_cast<T*>(object)->EndRun();
    } else {
      EndRunOf(static_cast<T*>(object));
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

  void* Allocate(size_t size, size_t align);
  void* AllocateInNewBlock(size_t size, size_t align);
  void AddDestroy(void* object, void (*destroy)(void*));

  uintptr_t next_ = 0;
  uintptr_t end_ = 0;
  Block* blocks_ = nullptr;
  FlexVector<internal::ArenaEntry> destroys_;
};

inline void* ObjectArena::Allocate(size_t size, size_t align) {
  uintptr_t at = (next_ + align - 1) & ~uintptr_t{align - 1};
  if (PERFETTO_UNLIKELY(at + size > end_ || next_ == 0)) {
    return AllocateInNewBlock(size, align);
  }
  next_ = at + size;
  return reinterpret_cast<void*>(at);
}

}  // namespace perfetto::trace_processor::core

#endif  // SRC_TRACE_PROCESSOR_CORE_UTIL_OBJECT_ARENA_H_
