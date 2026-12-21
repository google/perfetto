/*
 * Copyright (C) 2023 The Android Open Source Project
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

#ifndef SRC_SHARED_LIB_TRACK_EVENT_INTERN_MAP_H_
#define SRC_SHARED_LIB_TRACK_EVENT_INTERN_MAP_H_

#include <cstddef>
#include <cstdint>
#include <cstring>
#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/public/fnv1a.h"

namespace perfetto {

// Assigns and maintains the mapping between "interned" data and iids (small
// integers that can be used to refer to the same data without repeating it)
// for different types.
class InternMap {
 public:
  // Zero will never be assigned as a valid iid: it is used as the return value
  // of Find() to signal failure.
  using Iid = uint64_t;

  InternMap();
  ~InternMap();

  // Clears all interned data, resetting the map to its initial state.
  // This allows reusing allocated memory instead of destroying and recreating.
  void Clear() {
    map_.Clear();
    last_iid_by_type_.Clear();
  }

  // Given a value (identified by the memory buffer starting at `value`,
  // `value_size` bytes long) of a specific `type`, finds if there was an
  // existing iid associated with it, or assigns a new iid to it. Assigned iids
  // are unique for a specific type, but are reused across different types.
  struct FindOrAssignRes {
    // Iid associated with the passed value.
    Iid iid;
    // Whether the iid was newly assigned in this call (i.e. true if the value
    // was not seen before).
    bool newly_assigned;
  };
  PERFETTO_ALWAYS_INLINE FindOrAssignRes FindOrAssign(int32_t type,
                                                      const void* value,
                                                      size_t value_size) {
    if (auto* iid = map_.Find(KeyView{type, value, value_size});
        PERFETTO_LIKELY(iid != nullptr)) {
      return {*iid, false};
    }
    return InsertInternal(type, value, value_size);
  }

 private:
  FindOrAssignRes InsertInternal(int32_t type,
                                 const void* value,
                                 size_t value_size);

  struct KeyView {
    int32_t type;
    const void* value;
    size_t value_size;
  };

  // Owned 24-byte key. Values up to 16 bytes live inline to avoid per-string
  // heap allocations for typical event and arg names.
  class Key {
   public:
    static constexpr size_t kInlineBufSize = 16;

    explicit Key(const KeyView& view)
        : type_(view.type),
          value_size_(static_cast<uint32_t>(view.value_size)) {
      PERFETTO_CHECK(view.value_size <= UINT32_MAX);
      if (value_size_ <= kInlineBufSize) {
        if (value_size_ > 0) {
          memcpy(value_buf_, view.value, value_size_);
        }
      } else {
        char* new_value = new char[value_size_];
        memcpy(new_value, view.value, value_size_);
        owned_ptr_ = new_value;
      }
    }
    ~Key() {
      if (value_size_ > kInlineBufSize) {
        delete[] owned_ptr_;
      }
    }
    Key(const Key&) = delete;
    Key& operator=(const Key&) = delete;
    Key(Key&& other) noexcept
        : type_(other.type_), value_size_(other.value_size_) {
      if (value_size_ <= kInlineBufSize) {
        if (value_size_ > 0) {
          memcpy(value_buf_, other.value_buf_, value_size_);
        }
      } else {
        owned_ptr_ = other.owned_ptr_;
        other.value_size_ = 0;
      }
    }

    int32_t type() const { return type_; }
    size_t value_size() const { return value_size_; }
    const void* value() const {
      return value_size_ <= kInlineBufSize
                 ? static_cast<const void*>(value_buf_)
                 : static_cast<const void*>(owned_ptr_);
    }

   private:
    int32_t type_;
    uint32_t value_size_;
    union {
      char value_buf_[kInlineBufSize];
      char* owned_ptr_;
    };
  };
  static_assert(sizeof(Key) == 24, "Keep InternMap::Key compact");

  struct KeyHash {
    using is_transparent = void;
    size_t operator()(const Key& obj) const {
      return HashParts(obj.type(), obj.value(), obj.value_size());
    }
    size_t operator()(const KeyView& obj) const {
      return HashParts(obj.type, obj.value, obj.value_size);
    }
    static PERFETTO_ALWAYS_INLINE size_t HashParts(int32_t type,
                                                   const void* value,
                                                   size_t size) {
      // FNV-1a over these short names measured faster than MurmurHashCombine
      // in BM_Shlib_TeDebugAnnotations and BM_Shlib_MultiSession/ManyDebugArgs.
      return (static_cast<size_t>(static_cast<uint32_t>(type)) *
              0x9e3779b97f4a7c15ULL) ^
             static_cast<size_t>(PerfettoFnv1a(value, size));
    }
  };

  struct KeyEq {
    using is_transparent = void;
    bool operator()(const Key& a, const Key& b) const {
      return a.type() == b.type() && a.value_size() == b.value_size() &&
             (a.value_size() == 0 ||
              memcmp(a.value(), b.value(), a.value_size()) == 0);
    }
    PERFETTO_ALWAYS_INLINE bool operator()(const Key& a,
                                           const KeyView& b) const {
      return a.type() == b.type && a.value_size() == b.value_size &&
             (a.value_size() == 0 ||
              memcmp(a.value(), b.value, a.value_size()) == 0);
    }
  };

  base::FlatHashMapV2<Key, uint64_t, KeyHash, KeyEq> map_;
  base::FlatHashMap<int32_t, uint64_t> last_iid_by_type_;
};

}  // namespace perfetto

#endif  // SRC_SHARED_LIB_TRACK_EVENT_INTERN_MAP_H_
