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

#include <cstring>
#include <memory>
#include <string>

#include "perfetto/base/logging.h"
#include "perfetto/protozero/field.h"
#include "perfetto/protozero/proto_decoder.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "src/protovm/vm.h"

// Drives ProtoVM the way traced does. The program and the patches both come
// from the producer, so they're taken straight from the input.
//
// Input layout:
//   u8      memory limit selector (bits 0-2), has initial state (bit 6)
//   u16 LE  program size, then the program
//   u16 LE  initial state size, then the initial state (only if bit 6 is set)
//   then a list of ops:
//     0-4: u16 LE patch size, then the patch, applied with ApplyPatch()
//     5:   serialize the incremental state
//     6:   clone read-only, serialize the clone, check it rejects patches
//     7:   re-create the VM from the same program

namespace perfetto {
namespace protovm {
namespace {

class Input {
 public:
  Input(const uint8_t* data, size_t size) : p_(data), end_(data + size) {}

  bool empty() const { return p_ >= end_; }

  uint8_t U8() { return empty() ? 0 : *p_++; }

  uint16_t U16() {
    uint16_t lo = U8();
    uint16_t hi = U8();
    return static_cast<uint16_t>(lo | (hi << 8));
  }

  // Copies into an exact-size allocation so ASan catches over-reads.
  std::unique_ptr<uint8_t[]> Bytes(size_t n, size_t* out_size) {
    size_t avail = static_cast<size_t>(end_ - p_);
    if (n > avail)
      n = avail;
    std::unique_ptr<uint8_t[]> buf(new uint8_t[n ? n : 1]);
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

size_t MemoryLimit(uint8_t sel) {
  static constexpr size_t kLimitsKb[] = {0, 1, 2, 4, 8, 16, 64, 256};
  return kLimitsKb[sel % 8] * 1024;
}

void CheckProto(const uint8_t* data, size_t size, int depth) {
  protozero::ProtoDecoder dec(data, size);
  for (auto f = dec.ReadField(); f.valid(); f = dec.ReadField()) {
    if (depth < 32 &&
        f.type() == protozero::proto_utils::ProtoWireType::kLengthDelimited) {
      CheckProto(f.data(), f.size(), depth + 1);
    }
  }
}

void SerializeAndCheck(const Vm& vm) {
  protozero::HeapBuffered<protozero::Message> msg;
  vm.SerializeIncrementalState(msg.get());
  std::string s = msg.SerializeAsString();
  CheckProto(reinterpret_cast<const uint8_t*>(s.data()), s.size(), 0);
}

std::unique_ptr<Vm> CreateVm(protozero::ConstBytes program,
                             size_t limit,
                             protozero::ConstBytes initial_state) {
  auto vm = Vm::Create(program, limit, initial_state);
  if (!vm.ok())
    return nullptr;
  return std::move(*vm);
}

int FuzzProtoVm(const uint8_t* data, size_t size) {
  Input in(data, size);
  const uint8_t flags = in.U8();
  const size_t limit = MemoryLimit(flags);

  size_t program_size = 0;
  auto program = in.Bytes(in.U16(), &program_size);
  protozero::ConstBytes program_bytes{program.get(), program_size};

  size_t initial_state_size = 0;
  std::unique_ptr<uint8_t[]> initial_state;
  protozero::ConstBytes initial_state_bytes{nullptr, 0};
  if (flags & 0x40) {
    initial_state = in.Bytes(in.U16(), &initial_state_size);
    initial_state_bytes = {initial_state.get(), initial_state_size};
  }

  auto vm = CreateVm(program_bytes, limit, initial_state_bytes);
  if (!vm)
    return 0;
  // Patches must not push usage past the limit. An unbalanced free in the
  // allocator would also show up here, as a huge value.
  const uint64_t base_usage = vm->GetMemoryUsageBytes();

  for (int ops = 0; ops < 256 && !in.empty(); ops++) {
    uint8_t op = in.U8() % 8;
    if (op <= 4) {
      size_t patch_size = 0;
      auto patch = in.Bytes(in.U16(), &patch_size);
      vm->ApplyPatch(protozero::ConstBytes{patch.get(), patch_size});
      PERFETTO_CHECK(vm->GetMemoryUsageBytes() <= base_usage + limit);
    } else if (op == 5) {
      SerializeAndCheck(*vm);
    } else if (op == 6) {
      auto clone = vm->CloneReadOnly();
      SerializeAndCheck(*clone);
      PERFETTO_CHECK(clone->SerializeProgram() == vm->SerializeProgram());
      PERFETTO_CHECK(!clone->ApplyPatch({nullptr, 0}).IsOk());
    } else {
      vm = CreateVm(program_bytes, limit, initial_state_bytes);
      PERFETTO_CHECK(vm);
    }
  }

  SerializeAndCheck(*vm);
  return 0;
}

}  // namespace
}  // namespace protovm
}  // namespace perfetto

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size);

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  return perfetto::protovm::FuzzProtoVm(data, size);
}
