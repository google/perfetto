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
#include <string>

#include "perfetto/base/logging.h"
#include "perfetto/protozero/message.h"
#include "perfetto/protozero/proto_decoder.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "src/protovm/vm.h"

#include "protos/perfetto/protovm/vm_program.pbzero.h"

// Unlike protovm_fuzzer, which passes raw bytes as the program, this uses the
// input to build a valid VmProgram and valid patches so most inputs get past
// the decoder and into the interpreter. Programs and patches share a small set
// of field ids so that select paths actually match.

namespace perfetto {
namespace protovm {
namespace {

using protos::pbzero::VmCursorEnum;
using protos::pbzero::VmInstruction;
using protos::pbzero::VmOpSelect;
using protos::pbzero::VmProgram;

constexpr uint32_t kMaxFieldId = 5;
constexpr uint32_t kNumRegisters = 32;
constexpr uint32_t kMaxInstructions = 24;
constexpr uint32_t kMaxPathComponents = 4;
constexpr int kMaxInstructionDepth = 5;
constexpr uint32_t kMaxMessageFields = 6;
constexpr int kMaxMessageDepth = 4;

class Input {
 public:
  Input(const uint8_t* data, size_t size) : p_(data), end_(data + size) {}

  bool empty() const { return p_ >= end_; }
  uint8_t U8() { return empty() ? 0 : *p_++; }
  bool Bool() { return U8() & 1; }
  uint32_t Choice(uint32_t n) { return U8() % n; }
  uint32_t FieldId() { return 1 + Choice(kMaxFieldId); }
  uint32_t Register() { return Choice(kNumRegisters); }

 private:
  const uint8_t* p_;
  const uint8_t* end_;
};

void GenPathComponent(Input& in, VmOpSelect::PathComponent* pc) {
  switch (in.Choice(3)) {
    case 0:
      pc->set_field_id(in.FieldId());
      if (in.Bool())
        pc->set_is_repeated(true);
      if (in.Bool())
        pc->set_store_foreach_index_into_register(in.Register());
      break;
    case 1:
      pc->set_array_index(in.Choice(6));
      break;
    case 2:
      pc->set_map_key_field_id(in.FieldId());
      pc->set_register_to_match(in.Register());
      break;
  }
}

void GenInstruction(Input& in, VmInstruction* instr, int depth);

void GenSelect(Input& in, VmInstruction* instr, int depth) {
  auto* select = instr->set_select();
  select->set_cursor(static_cast<VmCursorEnum>(1 + in.Choice(3)));
  uint32_t num_components = 1 + in.Choice(kMaxPathComponents);
  for (uint32_t i = 0; i < num_components; i++)
    GenPathComponent(in, select->add_relative_path());
  // This also ends up set on SRC selects, which the decoder should reject.
  if (in.Bool())
    select->set_create_if_not_exist(true);

  if (depth < kMaxInstructionDepth) {
    uint32_t num_nested = in.Choice(3);
    for (uint32_t i = 0; i < num_nested && !in.empty(); i++)
      GenInstruction(in, instr->add_nested_instructions(), depth + 1);
  }
}

void GenInstruction(Input& in, VmInstruction* instr, int depth) {
  switch (in.Choice(5)) {
    case 0:
      GenSelect(in, instr, depth);
      return;
    case 1: {
      auto* reg_load = instr->set_reg_load();
      reg_load->set_cursor(static_cast<VmCursorEnum>(1 + in.Choice(2)));
      reg_load->set_dst_register(in.Register());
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

std::string GenProgram(Input& in) {
  protozero::HeapBuffered<VmProgram> program;
  program->set_version(1);
  uint32_t num_instructions = 1 + in.Choice(kMaxInstructions);
  for (uint32_t i = 0; i < num_instructions && !in.empty(); i++)
    GenInstruction(in, program->add_instructions(), 0);
  return program.SerializeAsString();
}

// Generates a patch (or initial state). Nested messages always carry field 1
// as a scalar key so that map_key_field_id lookups can hit.
std::string GenMessage(Input& in, int depth) {
  protozero::HeapBuffered<protozero::Message> msg;
  uint32_t num_fields = in.Choice(kMaxMessageFields);
  for (uint32_t i = 0; i < num_fields && !in.empty(); i++) {
    uint32_t field_id = in.FieldId();
    switch (in.Choice(4)) {
      case 0:
        msg->AppendVarInt(field_id, in.U8());
        break;
      case 1: {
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

std::unique_ptr<Vm> CreateVm(const std::string& program,
                             size_t limit,
                             protozero::ConstBytes initial_state) {
  auto vm = Vm::Create(ToBytes(program), limit, initial_state);
  if (!vm.ok())
    return nullptr;
  return std::move(*vm);
}

int FuzzProtoVm(const uint8_t* data, size_t size) {
  static constexpr size_t kLimitsKb[] = {0, 1, 2, 4, 8, 16, 64, 256};
  Input in(data, size);
  uint8_t flags = in.U8();
  size_t limit = kLimitsKb[flags % 8] * 1024;

  std::string program = GenProgram(in);
  std::string initial_state;
  protozero::ConstBytes initial_state_bytes{nullptr, 0};
  if (flags & 0x40) {
    initial_state = GenMessage(in, 0);
    initial_state_bytes = ToBytes(initial_state);
  }

  auto vm = CreateVm(program, limit, initial_state_bytes);
  if (!vm)
    return 0;
  uint64_t base_usage = vm->GetMemoryUsageBytes();

  for (int i = 0; i < 64 && !in.empty(); i++) {
    switch (in.Choice(8)) {
      case 0:
      case 1:
      case 2:
      case 3:
      case 4: {
        std::string patch = GenMessage(in, 0);
        vm->ApplyPatch(ToBytes(patch));
        PERFETTO_CHECK(vm->GetMemoryUsageBytes() <= base_usage + limit);
        break;
      }
      case 5:
        SerializeAndCheck(*vm);
        break;
      case 6: {
        auto clone = vm->CloneReadOnly();
        SerializeAndCheck(*clone);
        PERFETTO_CHECK(clone->SerializeProgram() == vm->SerializeProgram());
        PERFETTO_CHECK(!clone->ApplyPatch({nullptr, 0}).IsOk());
        break;
      }
      case 7:
        vm = CreateVm(program, limit, initial_state_bytes);
        PERFETTO_CHECK(vm);
        break;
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
