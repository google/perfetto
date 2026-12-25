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

#include <stddef.h>
#include <stdint.h>

#include <memory>

#include "perfetto/base/logging.h"
#include "perfetto/protozero/field.h"
#include "src/protovm/test/protovm_fuzzer_common.h"
#include "src/protovm/vm.h"

// Drives ProtoVM the way traced does. The program and the patches both come
// from the producer, so they're taken straight from the input.
//
// Input layout:
//   u8      memory limit selector (bits 0-2), has initial state (bit 6)
//   u16 LE  program size, then the program
//   u16 LE  initial state size, then the initial state (only if bit 6 is set)
//   then a list of patches, each with a u16 LE size

namespace perfetto {
namespace protovm {
namespace test {
namespace {

int FuzzProtoVm(const uint8_t* data, size_t size) {
  FuzzerInput in(data, size);
  const uint8_t flags = in.U8();
  const size_t limit = MemoryLimitBytes(flags);

  size_t program_size = 0;
  auto program = in.Bytes(in.U16(), &program_size);

  size_t initial_state_size = 0;
  std::unique_ptr<uint8_t[]> initial_state;
  if (flags & kHasInitialStateFlag)
    initial_state = in.Bytes(in.U16(), &initial_state_size);

  auto vm = CreateVm({program.get(), program_size}, limit,
                     {initial_state.get(), initial_state_size});
  if (!vm)
    return 0;

  // Patches must not push usage past the limit.
  const uint64_t base_usage = vm->GetMemoryUsageBytes();
  while (!in.empty()) {
    size_t patch_size = 0;
    auto patch = in.Bytes(in.U16(), &patch_size);
    vm->ApplyPatch({patch.get(), patch_size});
    PERFETTO_CHECK(vm->GetMemoryUsageBytes() <= base_usage + limit);
  }

  SerializeAndCheckClone(*vm);
  return 0;
}

}  // namespace
}  // namespace test
}  // namespace protovm
}  // namespace perfetto

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size);

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  return perfetto::protovm::test::FuzzProtoVm(data, size);
}
