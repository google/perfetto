/*
 * Copyright (C) 2024 The Android Open Source Project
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

#include "src/trace_redaction/trace_redaction_framework.h"

#include <algorithm>

namespace perfetto::trace_redaction {

std::string SyntheticProcess::ComputeThreadName(
    const ProcessThreadTimeline::TaskLifecycle* process) {
  if (process) {
    std::string_view name = process->Name();
    if (!name.empty()) {
      return std::string(name);
    }
  }
  // Fallback name when the thread's owning process cannot be resolved or has
  // no recorded cmdline (e.g., missing ProcessTree record or UID conflict).
  return "Unknown";
}

std::optional<int32_t> SyntheticProcess::ResolveOrCreateThread(int32_t tid,
                                                               uint64_t ts) {
  PERFETTO_DCHECK(context_ && context_->timeline &&
                  context_->package_uid.has_value());
  const ProcessThreadTimeline::TaskLifecycle* process =
      context_->timeline->ProcessOf(tid, ts);
  if (process && process->Uid() == *context_->package_uid) {
    return tid;
  }

  ProcessThreadKey key{process, tid};
  if (auto it = process_synth_tids_.find(key);
      it != process_synth_tids_.end()) {
    return it->second.tid;
  }

  if (!CanAllocateSynthThread()) {
    return std::nullopt;
  }
  int32_t synth_tid = AllocateSynthThread();
  process_synth_tids_.emplace(
      key, SyntheticThread{synth_tid, ComputeThreadName(process)});
  return synth_tid;
}

int32_t SyntheticProcess::ResolveProcess(int32_t pid, uint64_t ts) const {
  PERFETTO_DCHECK(context_);
  if (pid != 0 && PidConnectsToTargetUid(*context_, pid, ts)) {
    return pid;
  }
  return tgid_;
}

std::vector<const SyntheticProcess::SyntheticThread*>
SyntheticProcess::ProcessThreadsSortedByTid() const {
  std::vector<const SyntheticThread*> result;
  result.reserve(process_synth_tids_.size());
  for (const auto& [key, thread] : process_synth_tids_) {
    result.push_back(&thread);
  }
  std::sort(result.begin(), result.end(),
            [](const SyntheticThread* lhs, const SyntheticThread* rhs) {
              return lhs->tid < rhs->tid;
            });
  return result;
}

RedactionPrimitive::~RedactionPrimitive() = default;

bool RedactionPrimitive::ShouldExecute(const Context&) const {
  return true;
}

CollectPrimitive::~CollectPrimitive() = default;

base::Status CollectPrimitive::Begin(Context*) const {
  return base::OkStatus();
}

base::Status CollectPrimitive::End(Context*) const {
  return base::OkStatus();
}

BuildPrimitive::~BuildPrimitive() = default;

TransformPrimitive::~TransformPrimitive() = default;

AugmentPrimitive::~AugmentPrimitive() = default;

ValidatorPrimitive::~ValidatorPrimitive() = default;

}  // namespace perfetto::trace_redaction
