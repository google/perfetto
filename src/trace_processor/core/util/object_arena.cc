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
  for (const internal::ArenaEntry& entry : entries_) {
    entry.fn(entry.object);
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
