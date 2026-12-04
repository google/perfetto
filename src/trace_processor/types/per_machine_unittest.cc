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

#include "src/trace_processor/types/per_machine.h"

#include <cstdint>
#include <vector>

#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor {
namespace {

struct Values {
  std::vector<int64_t> values;
};

template <int N>
struct Filler {
  int64_t value = N;
};

TEST(PerMachineTest, AddressesAreStableAfterMoreTypesAreAdded) {
  MachineStateStore store;
  Values* b = store.GetOrCreate<Values>();
  b->values.push_back(7);

  // Enough distinct types to force the store's map to grow several times.
  store.GetOrCreate<Filler<0>>();
  store.GetOrCreate<Filler<1>>();
  store.GetOrCreate<Filler<2>>();
  store.GetOrCreate<Filler<3>>();
  store.GetOrCreate<Filler<4>>();
  store.GetOrCreate<Filler<5>>();
  store.GetOrCreate<Filler<6>>();
  store.GetOrCreate<Filler<7>>();
  store.GetOrCreate<Filler<8>>();
  store.GetOrCreate<Filler<9>>();
  store.GetOrCreate<Filler<10>>();
  store.GetOrCreate<Filler<11>>();
  store.GetOrCreate<Filler<12>>();
  store.GetOrCreate<Filler<13>>();
  store.GetOrCreate<Filler<14>>();
  store.GetOrCreate<Filler<15>>();
  store.GetOrCreate<Filler<16>>();
  store.GetOrCreate<Filler<17>>();
  store.GetOrCreate<Filler<18>>();
  store.GetOrCreate<Filler<19>>();

  EXPECT_EQ(store.GetOrCreate<Values>(), b);
  ASSERT_EQ(b->values.size(), 1u);
  EXPECT_EQ(b->values[0], 7);
  EXPECT_EQ(store.GetOrCreate<Filler<5>>()->value, 5);
}

}  // namespace
}  // namespace perfetto::trace_processor
