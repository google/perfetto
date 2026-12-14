/*
 * Copyright (C) 2019 The Android Open Source Project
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

#include "perfetto/ext/base/uuid.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#include "perfetto/base/build_config.h"
#include "perfetto/base/proc_utils.h"
#include "perfetto/base/time.h"
#include "perfetto/ext/base/murmur_hash.h"

namespace perfetto {
namespace base {
namespace {

constexpr char kHexmap[] = {'0', '1', '2', '3', '4', '5', '6', '7',
                            '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};

std::atomic<uint64_t> g_uuid_counter{0};

}  // namespace

// A globally unique 128-bit number.
// In the early days of perfetto we were (sorta) respecting rfc4122. Later we
// started replacing the LSB of the UUID with the statsd subscription ID in
// other parts of the codebase (see perfetto_cmd.cc) for the convenience of
// trace lookups, so rfc4122 made no sense as it just reduced entropy.
//
// We deliberately don't use /dev/urandom or getrandom(): opening files or
// issuing extra syscalls can fail (or crash, with seccomp) in sandboxed
// processes that host the tracing service.
Uuid Uuidv4() {
  struct Inputs {
    uint64_t tag;
    uint64_t counter;
    uint64_t boot_ns;
    uint64_t wall_ns;
    uint64_t cycles;
    uint64_t pid;
  };
  // All fields are uint64_t: no padding bytes can end up in the hash.
  static_assert(sizeof(Inputs) == 6 * sizeof(uint64_t), "Inputs has padding");

  Inputs in{};
  in.tag = 0;
  in.counter = g_uuid_counter.fetch_add(1, std::memory_order_relaxed);
  in.boot_ns = static_cast<uint64_t>(GetBootTimeNs().count());
  in.wall_ns = static_cast<uint64_t>(GetWallTimeNs().count());
#if PERFETTO_HAS_CPU_CYCLE_COUNTER()
  in.cycles = GetCpuCycleCounter();
#else
  in.cycles = 0;
#endif
  in.pid = static_cast<uint64_t>(GetProcessId());

  // Hash the same inputs twice, with a different tag, to get 128 bits.
  // The second tag is a large 64-bit prime (xxHash's PRIME64_1), so that the
  // two hashed buffers differ in many bits rather than one.
  std::string_view bytes(reinterpret_cast<const char*>(&in), sizeof(in));
  uint64_t msb = MurmurHashValue(bytes);
  in.tag = 0x9E3779B185EBCA87ull;
  uint64_t lsb = MurmurHashValue(bytes);
  return Uuid(static_cast<int64_t>(lsb), static_cast<int64_t>(msb));
}

Uuid::Uuid() {}

Uuid::Uuid(const std::string& s) {
  PERFETTO_CHECK(s.size() == data_.size());
  memcpy(data_.data(), s.data(), s.size());
}

Uuid::Uuid(int64_t lsb, int64_t msb) {
  set_lsb_msb(lsb, msb);
}

std::string Uuid::ToString() const {
  return std::string(reinterpret_cast<const char*>(data_.data()), data_.size());
}

std::string Uuid::ToPrettyString() const {
  std::string s(data_.size() * 2 + 4, '-');
  // Format is 123e4567-e89b-12d3-a456-426655443322.
  size_t j = 0;
  for (size_t i = 0; i < data_.size(); ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10)
      j++;
    s[2 * i + j] = kHexmap[(data_[data_.size() - i - 1] & 0xf0) >> 4];
    s[2 * i + 1 + j] = kHexmap[(data_[data_.size() - i - 1] & 0x0f)];
  }
  return s;
}

}  // namespace base
}  // namespace perfetto
