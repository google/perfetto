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

#include "src/trace_processor/core/util/run_arenas.h"

#include <cstddef>
#include <cstring>
#include <utility>

#include "perfetto/ext/base/utils.h"

namespace perfetto::trace_processor::core {

ValueArena::~ValueArena() {
  while (head_) {
    delete std::exchange(head_, head_->next);
  }
}

void ValueArena::Clear() {
  for (Chunk* chunk = head_; chunk; chunk = chunk->next) {
    memcpy(chunk->values, chunk->initial, chunk->used);
  }
}

ValueArena::Slot ValueArena::Allocate(size_t size, size_t align) {
  Chunk* chunk = head_;
  size_t at = chunk ? base::AlignUp(chunk->used, align) : 0;
  if (!chunk || at + size > kChunkBytes) {
    chunk = new Chunk();
    chunk->next = head_;
    head_ = chunk;
    at = 0;
  }
  chunk->used = at + size;
  return {chunk->values + at, chunk->initial + at};
}

}  // namespace perfetto::trace_processor::core
