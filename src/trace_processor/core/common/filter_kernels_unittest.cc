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

#include "src/trace_processor/core/common/filter_kernels.h"

#include <algorithm>
#include <cstdint>
#include <numeric>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/string_utils.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/filter_value_cast.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/range.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::filter {
namespace {

const RangeOp kOps[] = {Eq{}, Lt{}, Le{}, Gt{}, Ge{}};

// Owns chunked data and optional null metadata for building SortedColumn and
// IndexColumn views in tests.
template <typename T>
class TestColumn {
 public:
  static TestColumn FromValues(const std::vector<T>& values) {
    TestColumn col;
    uint32_t num_chunks =
        static_cast<uint32_t>((values.size() + kChunkMask) >> kChunkBits);
    col.data_.resize(num_chunks);
    col.chunks_.resize(num_chunks);
    col.sources_.resize(num_chunks);
    for (uint32_t c = 0; c < num_chunks; ++c) {
      size_t b = static_cast<size_t>(c) << kChunkBits;
      size_t e = std::min(b + kChunkSize, values.size());
      col.data_[c].assign(values.begin() + static_cast<ptrdiff_t>(b),
                          values.begin() + static_cast<ptrdiff_t>(e));
      col.chunks_[c] = col.data_[c].data();
      col.sources_[c] = {col.data_[c].data(), nullptr, 0, false};
    }
    return col;
  }

  static TestColumn FromOptional(const std::vector<std::optional<T>>& values,
                                 bool nullable,
                                 bool sparse) {
    TestColumn col;
    uint32_t size = static_cast<uint32_t>(values.size());
    uint32_t num_chunks = (size + kChunkMask) >> kChunkBits;
    col.data_.resize(num_chunks);
    col.sources_.resize(num_chunks);
    if (nullable) {
      col.nulls_.resize(num_chunks);
    }
    for (uint32_t i = 0; i < size; ++i) {
      uint32_t c = i >> kChunkBits;
      if (values[i].has_value()) {
        col.data_[c].push_back(*values[i]);
        if (nullable) {
          col.nulls_[c].set(i & kChunkMask);
        }
      } else if (!sparse) {
        col.data_[c].push_back(T{});
      }
    }
    for (uint32_t c = 0; c < num_chunks; ++c) {
      col.sources_[c] = {col.data_[c].data(),
                         nullable ? &col.nulls_[c] : nullptr, 0,
                         nullable && sparse};
    }
    return col;
  }

  SortedColumn AsSorted(StorageType type,
                        const StringPool* pool = nullptr) const {
    return {type, chunks_.data(), pool};
  }

  IndexColumn AsIndex(StorageType type,
                      Nullability nullability,
                      const StringPool* pool = nullptr) const {
    return {type, nullability, sources_.data(), pool};
  }

 private:
  std::vector<std::vector<T>> data_;
  std::vector<const void*> chunks_;
  std::vector<ChunkBits> nulls_;
  std::vector<GatherSource> sources_;
};

// Returns row indices sorted stably by `rows[i]`.
template <typename V>
std::vector<uint32_t> BuildIndex(const std::vector<V>& rows) {
  std::vector<uint32_t> index(rows.size());
  std::iota(index.begin(), index.end(), 0u);
  std::stable_sort(index.begin(), index.end(),
                   [&](uint32_t a, uint32_t b) { return rows[a] < rows[b]; });
  return index;
}

// Returns the expected [begin, end) offsets into `index` matching `value`.
template <typename V>
std::pair<uint32_t, uint32_t> ExpectedIndexRange(
    const std::vector<V>& rows,
    const std::vector<uint32_t>& index,
    const V& value) {
  auto size = static_cast<uint32_t>(index.size());
  uint32_t b = 0;
  while (b < size && rows[index[b]] < value) {
    ++b;
  }
  uint32_t e = b;
  while (e < size && rows[index[e]] == value) {
    ++e;
  }
  return {b, e};
}

// What SearchSorted should keep of `range`, by std::lower_bound and
// std::upper_bound over `values`.
template <typename T>
Range ExpectedRange(const std::vector<T>& values,
                    RangeOp op,
                    const T& value,
                    Range range) {
  auto b = values.begin() + range.b;
  auto e = values.begin() + range.e;
  auto lower =
      static_cast<uint32_t>(std::lower_bound(b, e, value) - values.begin());
  auto upper =
      static_cast<uint32_t>(std::upper_bound(b, e, value) - values.begin());
  switch (op.index()) {
    case RangeOp::GetTypeIndex<Eq>():
      return {lower, upper};
    case RangeOp::GetTypeIndex<Lt>():
      return {range.b, lower};
    case RangeOp::GetTypeIndex<Le>():
      return {range.b, upper};
    case RangeOp::GetTypeIndex<Gt>():
      return {upper, range.e};
    default:
      return {lower, range.e};
  }
}

void ExpectSameRange(Range actual, Range expected) {
  if (expected.empty()) {
    ASSERT_TRUE(actual.empty()) << actual.b << " " << actual.e;
  } else {
    ASSERT_EQ(actual.b, expected.b);
    ASSERT_EQ(actual.e, expected.e);
  }
}

Range RandomRange(std::minstd_rand& rng, uint32_t size) {
  uint32_t b = size ? static_cast<uint32_t>(rng() % (size + 1)) : 0;
  uint32_t e =
      b + (size - b ? static_cast<uint32_t>(rng() % (size - b + 1)) : 0);
  return {b, e};
}

template <typename T>
std::vector<T> SortedValues(std::minstd_rand& rng, uint32_t size) {
  std::vector<T> values;
  T v = static_cast<T>(rng() % 10);
  for (uint32_t i = 0; i < size; ++i) {
    // Runs of equal values, so searches meet duplicates.
    v += static_cast<T>(rng() % 3 == 0);
    values.push_back(v);
  }
  return values;
}

std::vector<uint32_t> Sizes() {
  std::vector<uint32_t> sizes;
  for (uint32_t i = 0; i <= 70; ++i) {
    sizes.push_back(i);
  }
  for (uint32_t s : {127u, 128u, 129u, 1000u, 4096u, 100000u}) {
    sizes.push_back(s);
  }
  return sizes;
}

// -----------------------------------------------------------------------------
// SearchSorted
// -----------------------------------------------------------------------------

TEST(SearchSortedTest, Int64) {
  std::minstd_rand rng(1);
  for (uint32_t size : Sizes()) {
    std::vector<int64_t> values = SortedValues<int64_t>(rng, size);
    auto col = TestColumn<int64_t>::FromValues(values);
    SortedColumn sorted = col.AsSorted(Int64{});
    for (uint32_t i = 0; i < 40; ++i) {
      Range range = RandomRange(rng, size);
      int64_t value = (size ? values[rng() % size] : 0) +
                      static_cast<int64_t>(rng() % 5) - 2;
      for (RangeOp op : kOps) {
        Range actual = SearchSorted(sorted, op,
                                    CastFilterValueResult::Value(value), range);
        ExpectSameRange(actual, ExpectedRange(values, op, value, range));
      }
    }
  }
}

TEST(SearchSortedTest, String) {
  std::minstd_rand rng(2);
  StringPool pool;
  for (uint32_t size : Sizes()) {
    if (size > 4096) {
      continue;
    }
    std::vector<std::string> text;
    std::vector<StringPool::Id> ids;
    for (uint32_t v : SortedValues<uint32_t>(rng, size)) {
      // Zero-padded, so the strings sort as their numbers do.
      text.push_back(base::StackString<16>("s%06u", 2 * v).ToStdString());
      ids.push_back(pool.InternString(base::StringView(text.back())));
    }
    auto col = TestColumn<StringPool::Id>::FromValues(ids);
    SortedColumn sorted = col.AsSorted(String{}, &pool);
    for (uint32_t i = 0; i < 20; ++i) {
      Range range = RandomRange(rng, size);
      uint32_t n =
          size ? *base::StringToUInt32(text[rng() % size].substr(1)) : 0;
      n += static_cast<uint32_t>(rng() % 3) - 1;
      std::string value = base::StackString<16>("s%06u", n).ToStdString();
      for (RangeOp op : kOps) {
        Range actual = SearchSorted(
            sorted, op, CastFilterValueResult::Value(value.c_str()), range);
        ExpectSameRange(actual, ExpectedRange(text, op, value, range));
      }
    }
  }
}

// -----------------------------------------------------------------------------
// SearchIndexEqual
// -----------------------------------------------------------------------------

TEST(SearchIndexEqualTest, Uint32) {
  std::minstd_rand rng(3);
  struct Mode {
    Nullability nullability;
    bool sparse;
  };
  const Mode kModes[] = {
      {NonNull{}, false}, {Nullable{}, false}, {Nullable{}, true}};
  for (uint32_t size : Sizes()) {
    for (Mode m : kModes) {
      bool nullable = !m.nullability.Is<NonNull>();
      std::vector<std::optional<uint32_t>> rows(size);
      for (uint32_t i = 0; i < size; ++i) {
        if (!nullable || rng() % 4 != 0) {
          rows[i] = static_cast<uint32_t>(rng() % 20);
        }
      }
      auto col = TestColumn<uint32_t>::FromOptional(rows, nullable, m.sparse);
      IndexColumn indexed = col.AsIndex(Uint32{}, m.nullability);
      std::vector<uint32_t> index = BuildIndex(rows);
      base::Span<const uint32_t> entries(index.data(),
                                         index.data() + index.size());
      for (uint32_t i = 0; i < 20; ++i) {
        auto value = static_cast<uint32_t>(static_cast<int>(rng() % 24) - 2);
        base::Span<const uint32_t> actual = SearchIndexEqual(
            indexed, CastFilterValueResult::Value(value), entries);
        auto [exp_b, exp_e] =
            ExpectedIndexRange(rows, index, std::optional<uint32_t>(value));
        ASSERT_EQ(static_cast<uint32_t>(actual.b - index.data()), exp_b);
        ASSERT_EQ(static_cast<uint32_t>(actual.e - index.data()), exp_e);
      }
    }
  }
}

TEST(SearchIndexEqualTest, String) {
  std::minstd_rand rng(4);
  StringPool pool;
  for (uint32_t size : Sizes()) {
    std::vector<std::string> text;
    std::vector<StringPool::Id> ids;
    for (uint32_t i = 0; i < size; ++i) {
      text.push_back(
          base::StackString<16>("s%02u", static_cast<uint32_t>(rng() % 20))
              .ToStdString());
      ids.push_back(pool.InternString(base::StringView(text.back())));
    }
    auto col = TestColumn<StringPool::Id>::FromValues(ids);
    IndexColumn indexed = col.AsIndex(String{}, NonNull{}, &pool);
    std::vector<uint32_t> index = BuildIndex(text);
    base::Span<const uint32_t> entries(index.data(),
                                       index.data() + index.size());
    for (uint32_t i = 0; i < 20; ++i) {
      std::string value =
          base::StackString<16>("s%02u", static_cast<uint32_t>(rng() % 22))
              .ToStdString();
      base::Span<const uint32_t> actual = SearchIndexEqual(
          indexed, CastFilterValueResult::Value(value.c_str()), entries);
      auto [exp_b, exp_e] = ExpectedIndexRange(text, index, value);
      ASSERT_EQ(static_cast<uint32_t>(actual.b - index.data()), exp_b);
      ASSERT_EQ(static_cast<uint32_t>(actual.e - index.data()), exp_e);
    }
  }
}

}  // namespace
}  // namespace perfetto::trace_processor::core::filter
