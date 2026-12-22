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

#include <string>

#include "perfetto/base/logging.h"
#include "perfetto/protozero/field.h"
#include "perfetto/protozero/message.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "src/protovm/test/protovm_fuzzer_common.h"
#include "src/protovm/vm.h"

#include "protos/perfetto/protovm/vm_program.pbzero.h"

// Unlike protovm_fuzzer, which passes raw bytes as the program, this uses the
// input to build a valid VmProgram and valid patches so most inputs get past
// the decoder and into the interpreter. Programs and patches share a small set
// of field ids so that select paths actually match.

namespace perfetto {
namespace protovm {
namespace test {
namespace {

using protos::pbzero::VmCursorEnum;
using protos::pbzero::VmInstruction;
using protos::pbzero::VmOpSelect;
using protos::pbzero::VmProgram;

constexpr uint32_t kMaxFieldId = 5;
constexpr uint32_t kNumRegisters = 32;
constexpr uint32_t kMaxInstructions = 24;
constexpr uint32_t kMaxPathSteps = 4;
constexpr int kMaxInstructionDepth = 5;
constexpr uint32_t kMaxMessageFields = 6;
constexpr int kMaxMessageDepth = 4;

uint32_t GenFieldId(FuzzerInput& in) {
  return 1 + in.Choice(kMaxFieldId);
}

uint32_t GenRegister(FuzzerInput& in) {
  return in.Choice(kNumRegisters);
}

// An array index or map key is only valid right after a field id.
void GenPathStep(FuzzerInput& in, VmOpSelect* select) {
  uint32_t field_id = GenFieldId(in);
  switch (in.Choice(4)) {
    case 0:
      select->add_relative_path()->set_field_id(field_id);
      break;
    case 1: {
      auto* component = select->add_relative_path();
      component->set_field_id(field_id);
      component->set_is_repeated(true);
      break;
    }
    case 2:
      select->add_relative_path()->set_field_id(field_id);
      select->add_relative_path()->set_array_index(in.Choice(6));
      break;
    case 3: {
      select->add_relative_path()->set_field_id(field_id);
      auto* key = select->add_relative_path();
      key->set_map_key_field_id(GenFieldId(in));
      key->set_register_to_match(GenRegister(in));
      break;
    }
  }
}

void GenInstruction(FuzzerInput& in, VmInstruction* instr, int depth);

void GenSelect(FuzzerInput& in, VmInstruction* instr, int depth) {
  auto* select = instr->set_select();
  // TODO(gargarnav): add VM_CURSOR_BOTH once the decoder supports it.
  VmCursorEnum cursor =
      in.Bool() ? VmCursorEnum::VM_CURSOR_DST : VmCursorEnum::VM_CURSOR_SRC;
  select->set_cursor(cursor);
  uint32_t num_steps = 1 + in.Choice(kMaxPathSteps);
  for (uint32_t i = 0; i < num_steps; i++)
    GenPathStep(in, select);
  if (cursor == VmCursorEnum::VM_CURSOR_DST && in.Bool())
    select->set_create_if_not_exist(true);

  if (depth < kMaxInstructionDepth) {
    uint32_t num_nested = in.Choice(3);
    for (uint32_t i = 0; i < num_nested && !in.empty(); i++)
      GenInstruction(in, instr->add_nested_instructions(), depth + 1);
  }
}

void GenInstruction(FuzzerInput& in, VmInstruction* instr, int depth) {
  switch (in.Choice(5)) {
    case 0:
      GenSelect(in, instr, depth);
      break;
    case 1: {
      auto* reg_load = instr->set_reg_load();
      reg_load->set_cursor(static_cast<VmCursorEnum>(1 + in.Choice(2)));
      reg_load->set_dst_register(GenRegister(in));
      break;
    }
    case 2: {
      auto* merge = instr->set_merge();
      if (in.Bool())
        merge->set_skip_submessages(true);
      if (in.Bool())
        merge->set_del_if_src_empty(true);
      break;
    }
    case 3:
      instr->set_set();
      break;
    case 4:
      instr->set_del();
      break;
  }
  if (in.Bool()) {
    instr->set_abort_level(
        static_cast<VmInstruction::AbortLevel>(1 + in.Choice(3)));
  }
}

std::string GenProgram(FuzzerInput& in) {
  protozero::HeapBuffered<VmProgram> program;
  program->set_version(1);
  uint32_t num_instructions = 1 + in.Choice(kMaxInstructions);
  for (uint32_t i = 0; i < num_instructions && !in.empty(); i++)
    GenInstruction(in, program->add_instructions(), 0);
  return program.SerializeAsString();
}

// Generates a patch (or initial state). Nested messages always carry field 1
// as a scalar key so that map_key_field_id lookups can hit.
std::string GenMessage(FuzzerInput& in, int depth) {
  protozero::HeapBuffered<protozero::Message> msg;
  uint32_t num_fields = in.Choice(kMaxMessageFields);
  for (uint32_t i = 0; i < num_fields && !in.empty(); i++) {
    uint32_t field_id = GenFieldId(in);
    switch (in.Choice(8)) {
      case 0:
        msg->AppendVarInt(field_id, in.U8());
        break;
      case 1:
        msg->AppendFixed(field_id, static_cast<uint32_t>(in.U8()));
        break;
      case 2:
        msg->AppendFixed(field_id, static_cast<uint64_t>(in.U8()));
        break;
      case 3: {
        size_t len = in.Choice(5);
        msg->AppendString(field_id,
                          std::string(len, static_cast<char>(in.U8())));
        break;
      }
      default:
        if (depth < kMaxMessageDepth) {
          std::string fields = GenMessage(in, depth + 1);
          protozero::HeapBuffered<protozero::Message> nested;
          nested->AppendVarInt(1, in.Choice(4));
          nested->AppendRawProtoBytes(fields.data(), fields.size());
          std::string bytes = nested.SerializeAsString();
          msg->AppendString(field_id, bytes);
          if (in.Bool())
            msg->AppendString(field_id, bytes);
        } else {
          msg->AppendVarInt(field_id, in.U8());
        }
        break;
    }
  }
  return msg.SerializeAsString();
}

protozero::ConstBytes ToBytes(const std::string& s) {
  return {reinterpret_cast<const uint8_t*>(s.data()), s.size()};
}

int FuzzProtoVm(const uint8_t* data, size_t size) {
  FuzzerInput in(data, size);
  const uint8_t flags = in.U8();
  const size_t limit = MemoryLimitBytes(flags);

  std::string program = GenProgram(in);
  std::string initial_state;
  protozero::ConstBytes initial_state_bytes{nullptr, 0};
  if (flags & kHasInitialStateFlag) {
    initial_state = GenMessage(in, 0);
    initial_state_bytes = ToBytes(initial_state);
  }

  auto vm =
      Vm::Create(ToBytes(program), limit, initial_state_bytes).ValueOrDie();

  const uint64_t base_usage = vm->GetMemoryUsageBytes();
  while (!in.empty()) {
    std::string patch = GenMessage(in, 0);
    vm->ApplyPatch(ToBytes(patch));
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
