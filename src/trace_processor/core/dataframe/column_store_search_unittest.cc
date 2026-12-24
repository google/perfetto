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

#include "src/trace_processor/core/dataframe/column_store.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/string_utils.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/duplicate_types.h"
#include "src/trace_processor/core/common/filter_value_cast.h"
#include "src/trace_processor/core/common/null_types.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/range.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::core::dataframe {
namespace {

const RangeOp kOps[] = {Eq{}, Lt{}, Le{}, Gt{}, Ge{}};

template <typename T>
std::unique_ptr<ColumnStore> BuildNonNullStore(StorageType type,
                                               const std::vector<T>& values) {
  auto store = MakeChunkedColumnStore(type, NonNull{});
  auto n = static_cast<uint32_t>(values.size());
  for (uint32_t c = 0; (c << kChunkBits) < n; ++c) {
    TailChunk tail = store->BeginTailChunk(c);
    uint32_t base = c << kChunkBits;
    uint32_t len = std::min(kChunkSize, n - base);
    auto* dst = static_cast<T*>(tail.data);
    for (uint32_t i = 0; i < len; ++i) {
      dst[i] = values[base + i];
    }
    store->CommitTailChunk(c, len);
  }
  store->Finalize(n, false, HasDuplicates{});
  return store;
}

template <typename T>
std::unique_ptr<ColumnStore> BuildOptionalStore(
    StorageType type,
    Nullability nullability,
    const std::vector<std::optional<T>>& values) {
  auto store = MakeChunkedColumnStore(type, nullability);
  bool nullable = !nullability.Is<NonNull>();
  auto n = static_cast<uint32_t>(values.size());
  for (uint32_t c = 0; (c << kChunkBits) < n; ++c) {
    TailChunk tail = store->BeginTailChunk(c);
    uint32_t base = c << kChunkBits;
    uint32_t len = std::min(kChunkSize, n - base);
    auto* dst = static_cast<T*>(tail.data);
    for (uint32_t i = 0; i < len; ++i) {
      if (values[base + i].has_value()) {
        dst[i] = *values[base + i];
        if (nullable) {
          tail.validity->set(i);
        }
      } else {
        dst[i] = T{};
      }
    }
    store->CommitTailChunk(c, len);
  }
  store->Finalize(n, false, HasDuplicates{});
  return store;
}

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
    auto store = BuildNonNullStore(Int64{}, values);
    for (uint32_t i = 0; i < 40; ++i) {
      Range range = RandomRange(rng, size);
      int64_t value = (size ? values[rng() % size] : 0) +
                      static_cast<int64_t>(rng() % 5) - 2;
      for (RangeOp op : kOps) {
        Range actual = store->SearchSorted(
            Int64{}, op, filter::CastFilterValueResult::Value(value), range,
            nullptr);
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
    auto store = BuildNonNullStore(String{}, ids);
    for (uint32_t i = 0; i < 20; ++i) {
      Range range = RandomRange(rng, size);
      uint32_t n =
          size ? *base::StringToUInt32(text[rng() % size].substr(1)) : 0;
      n += static_cast<uint32_t>(rng() % 3) - 1;
      std::string value = base::StackString<16>("s%06u", n).ToStdString();
      for (RangeOp op : kOps) {
        Range actual = store->SearchSorted(
            String{}, op, filter::CastFilterValueResult::Value(value.c_str()),
            range, &pool);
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
  const Nullability kModes[] = {NonNull{}, Nullable{}};
  for (uint32_t size : Sizes()) {
    for (Nullability nullability : kModes) {
      bool nullable = !nullability.Is<NonNull>();
      std::vector<std::optional<uint32_t>> rows(size);
      for (uint32_t i = 0; i < size; ++i) {
        if (!nullable || rng() % 4 != 0) {
          rows[i] = static_cast<uint32_t>(rng() % 20);
        }
      }
      auto store = BuildOptionalStore(Uint32{}, nullability, rows);
      std::vector<uint32_t> index = BuildIndex(rows);
      base::Span<const uint32_t> entries(index.data(),
                                         index.data() + index.size());
      for (uint32_t i = 0; i < 20; ++i) {
        auto value = static_cast<uint32_t>(static_cast<int>(rng() % 24) - 2);
        base::Span<const uint32_t> actual = store->SearchIndexEqual(
            Uint32{}, filter::CastFilterValueResult::Value(value), entries,
            nullptr);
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
    auto store = BuildNonNullStore(String{}, ids);
    std::vector<uint32_t> index = BuildIndex(text);
    base::Span<const uint32_t> entries(index.data(),
                                       index.data() + index.size());
    for (uint32_t i = 0; i < 20; ++i) {
      std::string value =
          base::StackString<16>("s%02u", static_cast<uint32_t>(rng() % 22))
              .ToStdString();
      base::Span<const uint32_t> actual = store->SearchIndexEqual(
          String{}, filter::CastFilterValueResult::Value(value.c_str()),
          entries, &pool);
      auto [exp_b, exp_e] = ExpectedIndexRange(text, index, value);
      ASSERT_EQ(static_cast<uint32_t>(actual.b - index.data()), exp_b);
      ASSERT_EQ(static_cast<uint32_t>(actual.e - index.data()), exp_e);
    }
  }
}

}  // namespace
}  // namespace perfetto::trace_processor::core::dataframe
