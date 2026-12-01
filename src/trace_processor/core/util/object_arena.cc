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

#include <cstdint>

#include "perfetto/ext/base/utils.h"

namespace perfetto::trace_processor::core {

ObjectArena::~ObjectArena() {
  for (uint64_t i = objects_.size(); i > 0; --i) {
    const Entry& entry = objects_[i - 1];
    if (entry.destroy) {
      entry.destroy(entry.object);
    }
    base::AlignedFree(entry.object);
  }
}

}  // namespace perfetto::trace_processor::core
