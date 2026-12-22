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

#ifndef SRC_PROTOVM_TEST_PROTOVM_FUZZER_COMMON_H_
#define SRC_PROTOVM_TEST_PROTOVM_FUZZER_COMMON_H_

#include <stddef.h>
#include <stdint.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/utils.h"
#include "perfetto/protozero/field.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "src/protovm/vm.h"

namespace perfetto {
namespace protovm {
namespace test {

constexpr uint8_t kHasInitialStateFlag = 0x40;

class FuzzerInput {
 public:
  FuzzerInput(const uint8_t* data, size_t size) : p_(data), end_(data + size) {}

  bool empty() const { return p_ >= end_; }

  uint8_t U8() { return empty() ? 0 : *p_++; }

  uint16_t U16() {
    uint16_t lo = U8();
    uint16_t hi = U8();
    return static_cast<uint16_t>(lo | (hi << 8));
  }

  bool Bool() { return U8() & 1; }

  uint32_t Choice(uint32_t n) { return U8() % n; }

  // Copies into an exact-size allocation so ASan catches over-reads.
  std::unique_ptr<uint8_t[]> Bytes(size_t n, size_t* out_size) {
    n = std::min(n, static_cast<size_t>(end_ - p_));
    std::unique_ptr<uint8_t[]> buf(new uint8_t[n]);
    if (n)
      memcpy(buf.get(), p_, n);
    p_ += n;
    *out_size = n;
    return buf;
  }

 private:
  const uint8_t* p_;
  const uint8_t* end_;
};

inline size_t MemoryLimitBytes(uint8_t flags) {
  constexpr size_t kLimitsKb[] = {0, 1, 2, 4, 8, 16, 64, 256};
  return kLimitsKb[flags % base::ArraySize(kLimitsKb)] * 1024;
}

inline std::unique_ptr<Vm> CreateVm(protozero::ConstBytes program,
                                    size_t memory_limit_bytes,
                                    protozero::ConstBytes initial_state) {
  auto vm = Vm::Create(program, memory_limit_bytes, initial_state);
  if (!vm.ok())
    return nullptr;
  return std::move(*vm);
}

inline std::string SerializeState(const Vm& vm) {
  protozero::HeapBuffered<protozero::Message> msg;
  vm.SerializeIncrementalState(msg.get());
  return msg.SerializeAsString();
}

inline void SerializeAndCheckClone(const Vm& vm) {
  auto clone = vm.CloneReadOnly();
  PERFETTO_CHECK(SerializeState(*clone) == SerializeState(vm));
  PERFETTO_CHECK(clone->SerializeProgram() == vm.SerializeProgram());
  PERFETTO_CHECK(!clone->ApplyPatch({nullptr, 0}).IsOk());
}

}  // namespace test
}  // namespace protovm
}  // namespace perfetto

#endif  // SRC_PROTOVM_TEST_PROTOVM_FUZZER_COMMON_H_
