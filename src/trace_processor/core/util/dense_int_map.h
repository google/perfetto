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

#ifndef SRC_TRACE_PROCESSOR_CORE_UTIL_DENSE_INT_MAP_H_
#define SRC_TRACE_PROCESSOR_CORE_UTIL_DENSE_INT_MAP_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core {

// Maps int64_t keys to dense uint32_t ids [0, size()) in order of first
// sighting across three automatic tiers:
//   Contiguous (id - min < count) -> DenseArray (slots[id - min]) -> HashMap.
class DenseIntMap {
 public:
  static constexpr uint32_t kNotFound = std::numeric_limits<uint32_t>::max();
  static constexpr uint32_t kMaxStreamingSlots = 4u * 1024u * 1024u;

  DenseIntMap() = default;
  DenseIntMap(const DenseIntMap&) = delete;
  DenseIntMap& operator=(const DenseIntMap&) = delete;

  // Builds from `ids`, numbering each by position. Returns a duplicate id if
  // any. Inspects [min, max] upfront to pick the tightest tier with no copies.
  std::optional<int64_t> Build(base::Span<const int64_t> ids) {
    Clear();
    if (ids.empty()) {
      return std::nullopt;
    }
    const int64_t* data = ids.data();
    auto n = static_cast<uint32_t>(ids.size());
    int64_t min_id = data[0];
    int64_t max_id = data[0];
    bool contiguous = true;
    for (uint32_t i = 1; i < n; ++i) {
      min_id = std::min(min_id, data[i]);
      max_id = std::max(max_id, data[i]);
      contiguous &= (static_cast<uint64_t>(data[i]) -
                     static_cast<uint64_t>(data[0])) == i;
    }
    min_ = min_id;
    count_ = n;
    if (contiguous) {
      return std::nullopt;
    }
    uint64_t span = static_cast<uint64_t>(max_id) - static_cast<uint64_t>(min_);
    if (span < 2 * uint64_t{n} + 1024) {
      mode_ = Mode::kDenseArray;
      slots_.assign(static_cast<size_t>(span + 1), kNotFound);
      for (uint32_t i = 0; i < n; ++i) {
        uint32_t& slot = slots_[Offset(data[i])];
        if (slot != kNotFound) {
          return data[i];
        }
        slot = i;
      }
      return std::nullopt;
    }
    mode_ = Mode::kHashMap;
    for (uint32_t i = 0; i < n; ++i) {
      if (!map_.Insert(data[i], i).second) {
        return data[i];
      }
    }
    return std::nullopt;
  }

  PERFETTO_ALWAYS_INLINE uint32_t Find(int64_t id) const {
    if (mode_ == Mode::kContiguous) {
      uint64_t off = Offset(id);
      return off < count_ ? static_cast<uint32_t>(off) : kNotFound;
    }
    if (mode_ == Mode::kDenseArray) {
      uint64_t off = Offset(id);
      return off < slots_.size() ? slots_[off] : kNotFound;
    }
    const uint32_t* found = map_.Find(id);
    return found ? *found : kNotFound;
  }

  PERFETTO_ALWAYS_INLINE uint32_t FindOrInsert(int64_t id) {
    if (mode_ == Mode::kContiguous) {
      uint64_t off = Offset(id);
      if (off < count_) {
        return static_cast<uint32_t>(off);
      }
      if (off == count_) {
        return count_ == kNotFound ? kNotFound : count_++;
      }
    } else if (mode_ == Mode::kDenseArray) {
      uint64_t off = Offset(id);
      if (PERFETTO_LIKELY(off < slots_.size())) {
        uint32_t& slot = slots_[off];
        if (slot == kNotFound) {
          if (PERFETTO_UNLIKELY(count_ == kNotFound)) {
            return kNotFound;
          }
          slot = count_++;
        }
        return slot;
      }
    }
    return InsertSlow(id);
  }

  void AdvanceContiguous(uint32_t n) {
    PERFETTO_DCHECK(mode_ == Mode::kContiguous && n <= kNotFound - count_);
    count_ += n;
  }

  template <typename Fn>
  void ForEach(Fn&& fn) const {
    if (mode_ == Mode::kContiguous) {
      for (uint32_t i = 0; i < count_; ++i) {
        fn(min_ + static_cast<int64_t>(i), i);
      }
    } else if (mode_ == Mode::kDenseArray) {
      for (size_t off = 0; off < slots_.size(); ++off) {
        if (slots_[off] != kNotFound) {
          fn(min_ + static_cast<int64_t>(off), slots_[off]);
        }
      }
    } else {
      for (auto it = map_.GetIterator(); it; ++it) {
        fn(it.key(), it.value());
      }
    }
  }

  uint32_t size() const { return count_; }
  bool contiguous() const { return mode_ == Mode::kContiguous; }
  int64_t min_id() const { return min_; }

  void Clear() { EndRun(std::numeric_limits<uint64_t>::max()); }
  void EndRun(uint64_t kept) {
    mode_ = Mode::kContiguous;
    min_ = 0;
    count_ = 0;
    if (slots_.capacity() * sizeof(uint32_t) > kept) {
      slots_ = FlexVector<uint32_t>();
    } else {
      slots_.clear();
    }
    map_.Clear();
  }

 private:
  enum class Mode : uint8_t { kContiguous, kDenseArray, kHashMap };

  PERFETTO_ALWAYS_INLINE uint64_t Offset(int64_t id) const {
    return static_cast<uint64_t>(id) - static_cast<uint64_t>(min_);
  }

  PERFETTO_NO_INLINE uint32_t InsertSlow(int64_t id) {
    if (mode_ != Mode::kHashMap && id >= min_ &&
        Offset(id) < kMaxStreamingSlots) {
      auto off = static_cast<size_t>(Offset(id));
      size_t old_size = slots_.size();
      size_t new_size = std::min<size_t>(
          kMaxStreamingSlots,
          std::max<size_t>({off + 1, count_, old_size * 3 / 2 + 1024}));
      slots_.resize(new_size);
      std::fill(slots_.data() + old_size, slots_.data() + new_size, kNotFound);
      if (mode_ == Mode::kContiguous) {
        for (uint32_t i = 0; i < count_; ++i) {
          slots_[i] = i;
        }
        mode_ = Mode::kDenseArray;
      }
      return count_ == kNotFound ? kNotFound : (slots_[off] = count_++);
    }
    if (mode_ != Mode::kHashMap) {
      ForEach([&](int64_t k, uint32_t v) { map_.Insert(k, v); });
      slots_.clear();
      mode_ = Mode::kHashMap;
    }
    if (uint32_t* existing = map_.Find(id); existing) {
      return *existing;
    }
    if (count_ == kNotFound) {
      return kNotFound;
    }
    uint32_t assigned = count_++;
    map_.Insert(id, assigned);
    return assigned;
  }

  Mode mode_ = Mode::kContiguous;
  int64_t min_ = 0;
  uint32_t count_ = 0;
  FlexVector<uint32_t> slots_;
  base::FlatHashMapV2<int64_t, uint32_t> map_;
};

}  // namespace perfetto::trace_processor::core

#endif  // SRC_TRACE_PROCESSOR_CORE_UTIL_DENSE_INT_MAP_H_
