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

#include "src/shared_lib/track_event/global_state.h"

#include "perfetto/protozero/scattered_heap_buffer.h"
#include "perfetto/tracing/internal/basic_types.h"
#include "protos/perfetto/common/data_source_descriptor.gen.h"
#include "protos/perfetto/common/track_event_descriptor.pbzero.h"
#include "src/shared_lib/track_event/category_utils.h"

namespace perfetto::shlib {

namespace {

bool IsRegisteredCategoryEnabled(
    const PerfettoTeCategoryImpl& cat,
    const perfetto::protos::gen::TrackEventConfig& config) {
  if (!cat.desc) {
    return false;
  }
  return IsSingleCategoryEnabled(*cat.desc, config);
}

}  // namespace

std::atomic<uint8_t> GlobalState::raw_proto_instances_{0};

GlobalState::GlobalState() : interned_categories_(0) {
  perfetto_te_any_categories = new PerfettoTeCategoryImpl;
  perfetto_te_any_categories_enabled = &perfetto_te_any_categories->flag;
}

void GlobalState::OnStart(const perfetto::protos::gen::TrackEventConfig& config,
                          uint32_t instance_id) PERFETTO_LOCKS_EXCLUDED(mu_) {
  std::lock_guard<std::mutex> lock(mu_);
  // Update before EnableInstance() so GetEventFormats() sees the new bit.
  const auto bit = static_cast<uint8_t>(1u << instance_id);
  if (config.experimental_raw_proto_events()) {
    raw_proto_instances_.fetch_or(bit, std::memory_order_relaxed);
  } else {
    // Clear any stale bit from an earlier session with the same instance id.
    raw_proto_instances_.fetch_and(static_cast<uint8_t>(~bit),
                                   std::memory_order_relaxed);
  }

  const uint8_t raw_proto_mask =
      raw_proto_instances_.load(std::memory_order_relaxed);

  perfetto_te_any_categories->EnableInstance(instance_id);
  perfetto_te_any_categories->UpdateActiveFormats(raw_proto_mask);
  for (PerfettoTeCategoryImpl* cat : categories_) {
    if (IsRegisteredCategoryEnabled(*cat, config)) {
      cat->EnableInstance(instance_id);
      cat->UpdateActiveFormats(raw_proto_mask);
    }
  }
  active_configs_[instance_id] = config;
}

void GlobalState::OnStop(uint32_t instance_id) PERFETTO_LOCKS_EXCLUDED(mu_) {
  std::lock_guard<std::mutex> lock(mu_);
  const uint8_t raw_proto_mask =
      raw_proto_instances_.load(std::memory_order_relaxed);
  for (PerfettoTeCategoryImpl* cat : categories_) {
    cat->DisableInstance(instance_id);
    cat->UpdateActiveFormats(raw_proto_mask);
  }
  perfetto_te_any_categories->DisableInstance(instance_id);
  perfetto_te_any_categories->UpdateActiveFormats(raw_proto_mask);
  // Clear after DisableInstance(). A racing GetEventFormats() can still
  // briefly report EXTRAS for a stopping RAW_PROTO session, which is harmless
  // because emit re-checks each session's TLS format.
  raw_proto_instances_.fetch_and(static_cast<uint8_t>(~(1u << instance_id)),
                                 std::memory_order_relaxed);
  active_configs_.erase(instance_id);
}

void GlobalState::RegisterCategory(PerfettoTeCategoryImpl* cat)
    PERFETTO_LOCKS_EXCLUDED(mu_) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& [instance_id, config] : active_configs_) {
      if (IsRegisteredCategoryEnabled(*cat, config)) {
        cat->EnableInstance(instance_id);
      }
    }
    cat->UpdateActiveFormats(
        raw_proto_instances_.load(std::memory_order_relaxed));
    categories_.push_back(cat);
    cat->cat_iid = ++interned_categories_;
  }
}

void GlobalState::UnregisterCategory(PerfettoTeCategoryImpl* cat)
    PERFETTO_LOCKS_EXCLUDED(mu_) {
  std::lock_guard<std::mutex> lock(mu_);
  categories_.erase(std::remove(categories_.begin(), categories_.end(), cat),
                    categories_.end());
}

void GlobalState::CategorySetCallback(struct PerfettoTeCategoryImpl* cat,
                                      PerfettoTeCategoryImplCallback cb,
                                      void* user_arg)
    PERFETTO_LOCKS_EXCLUDED(mu_) {
  std::lock_guard<std::mutex> lock(mu_);
  cat->cb = cb;
  cat->cb_user_arg = user_arg;
  if (!cat->cb) {
    return;
  }

  bool first = true;
  uint8_t active_instances = cat->instances.load(std::memory_order_relaxed);
  for (PerfettoDsInstanceIndex i = 0; i < internal::kMaxDataSourceInstances;
       i++) {
    if ((active_instances & (1 << i)) == 0) {
      continue;
    }
    cb(cat, i, true, first, user_arg);
    first = false;
  }
}

DataSourceDescriptor GlobalState::GenerateDescriptorFromCategories() const {
  DataSourceDescriptor dsd;

  protozero::HeapBuffered<perfetto::protos::pbzero::TrackEventDescriptor> ted;
  {
    std::lock_guard<std::mutex> lock(mu_);
    for (PerfettoTeCategoryImpl* cat : categories_) {
      SerializeCategory(*cat->desc, ted.get());
    }
  }
  dsd.set_track_event_descriptor_raw(ted.SerializeAsString());
  return dsd;
}

}  // namespace perfetto::shlib
