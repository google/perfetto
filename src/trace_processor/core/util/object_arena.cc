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

#include "src/trace_processor/core/util/object_arena.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/utils.h"

namespace perfetto::trace_processor::core {
namespace {

constexpr size_t kBlockBytes = 4096;

}  // namespace

struct ObjectArena::Block {
  Block* next;
};

ObjectArena::~ObjectArena() {
  for (uint64_t i = destroys_.size(); i > 0; --i) {
    const internal::ArenaEntry& entry = destroys_[i - 1];
    entry.fn(entry.object);
  }
  while (blocks_) {
    Block* next = blocks_->next;
    free(blocks_);
    blocks_ = next;
  }
}

void RunScope::EndRun() {
  for (const Value& value : values_) {
    switch (value.size) {
      case 1:
        memcpy(value.where, &value.initial, 1);
        break;
      case 4:
        memcpy(value.where, &value.initial, 4);
        break;
      case 8:
        memcpy(value.where, &value.initial, 8);
        break;
      default:
        memcpy(value.where, &value.initial, value.size);
        break;
    }
  }
  for (const internal::ArenaEntry& entry : entries_) {
    entry.fn(entry.object);
  }
}

void RunScope::AddValue(void* where, uint32_t size) {
  PERFETTO_CHECK(size <= sizeof(uint64_t));
  Value value{where, 0, size};
  memcpy(&value.initial, where, size);
  values_.push_back(value);
}

void RunScope::Append(const RunScope& other) {
  for (const Value& value : other.values_) {
    values_.push_back(value);
  }
  for (const internal::ArenaEntry& entry : other.entries_) {
    entries_.push_back(entry);
  }
}

void* ObjectArena::AllocateInNewBlock(size_t size, size_t align) {
  PERFETTO_DCHECK(base::IsPowerOfTwo(align));
  size_t bytes = std::max(kBlockBytes, sizeof(Block) + size + align);
  auto* block = static_cast<Block*>(malloc(bytes));
  PERFETTO_CHECK(block);
  block->next = blocks_;
  blocks_ = block;
  next_ = reinterpret_cast<uintptr_t>(block + 1);
  end_ = reinterpret_cast<uintptr_t>(block) + bytes;
  return Allocate(size, align);
}

void ObjectArena::AddDestroy(void* object, void (*destroy)(void*)) {
  destroys_.push_back({object, destroy});
}

}  // namespace perfetto::trace_processor::core
