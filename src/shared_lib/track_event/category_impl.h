/*
 * Copyright (C) 2025 The Android Open Source Project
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

#ifndef SRC_SHARED_LIB_TRACK_EVENT_CATEGORY_IMPL_H_
#define SRC_SHARED_LIB_TRACK_EVENT_CATEGORY_IMPL_H_

#include <atomic>
#include <cstddef>

#include "perfetto/public/abi/track_event_abi.h"

struct PerfettoTeCategoryImpl {
  std::atomic<bool> flag{false};
  std::atomic<uint8_t> instances{0};
  // Precomputed bitmask of active PERFETTO_TE_EVENT_FORMAT_* bits for this
  // category, updated under GlobalState::mu_ whenever instances change.
  std::atomic<uint8_t> active_formats{0};
  PerfettoTeCategoryDescriptor* desc = nullptr;
  // Byte length of `desc->name` without NUL (0 if null), cached at creation.
  size_t name_size = 0;
  uint64_t cat_iid = 0;
  PerfettoTeCategoryImplCallback cb = nullptr;
  void* cb_user_arg = nullptr;

  void EnableInstance(uint32_t instance_index);
  void DisableInstance(uint32_t instance_index);

  void UpdateActiveFormats(uint8_t raw_proto_instances) {
    const uint8_t enabled = instances.load(std::memory_order_relaxed);
    uint8_t formats = 0;
    if (enabled & raw_proto_instances) {
      formats |= PERFETTO_TE_EVENT_FORMAT_RAW_PROTO;
    }
    if (enabled & static_cast<uint8_t>(~raw_proto_instances)) {
      formats |= PERFETTO_TE_EVENT_FORMAT_EXTRAS;
    }
    active_formats.store(formats, std::memory_order_relaxed);
  }
};

#endif  // SRC_SHARED_LIB_TRACK_EVENT_CATEGORY_IMPL_H_
