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
#include <new>
#include <type_traits>
#include <utility>

#include "perfetto/ext/base/utils.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core {

// Owns objects which are freed together, such as what a plan or an execution
// is made of. Whoever uses an object holds a plain pointer to it, so needs no
// destructor of its own.
//
// Each object is allocated on its own: these are made once per plan or
// execution, so allocation speed does not matter. They are destroyed newest
// first when the arena is. A trivially destructible type costs nothing beyond
// its memory; any other type adds one destroy function to the binary, however
// many of it are made.
//
// What happens to an object when a run ends is decided by the arena it is made
// in: an ObjectArena leaves it alone. See run_arenas.h for the others.
class ObjectArena {
 public:
  ObjectArena() = default;
  ~ObjectArena();
  ObjectArena(const ObjectArena&) = delete;
  ObjectArena& operator=(const ObjectArena&) = delete;
  // Moving keeps every object where it is; only who owns them changes.
  ObjectArena(ObjectArena&& other) noexcept
      : objects_(std::move(other.objects_)) {}
  ObjectArena& operator=(ObjectArena&& other) noexcept {
    if (this != &other) {
      this->~ObjectArena();
      new (this) ObjectArena(std::move(other));
    }
    return *this;
  }

  template <typename T, typename... Args>
  T* New(Args&&... args) {
    void* memory = base::AlignedAlloc(Align<T>(), sizeof(T));
    T* object = new (memory) T(std::forward<Args>(args)...);
    if constexpr (std::is_trivially_destructible_v<T>) {
      objects_.push_back({object, nullptr});
    } else {
      objects_.push_back({object, &Destroy<T>});
    }
    return object;
  }

 private:
  struct Entry {
    void* object;
    // Null for a trivially destructible type.
    void (*destroy)(void*);
  };

  template <typename T>
  static constexpr size_t Align() {
    return alignof(T) < sizeof(void*) ? sizeof(void*) : alignof(T);
  }
  template <typename T>
  static void Destroy(void* object) {
    static_cast<T*>(object)->~T();
  }

  FlexVector<Entry> objects_;
};

}  // namespace perfetto::trace_processor::core

#endif  // SRC_TRACE_PROCESSOR_CORE_UTIL_OBJECT_ARENA_H_
