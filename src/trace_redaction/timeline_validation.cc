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

#include "src/trace_redaction/timeline_validation.h"

namespace perfetto::trace_redaction {

base::Status TimelineValidation::Validate(const Context& context) const {
  if (!context.timeline ||
      (context.timeline->empty() && context.heap_dump_sequences.size() == 0)) {
    return base::ErrStatus(
        "TraceRedactor: No process timeline found. Are sched_free or process "
        "stats data sources missing");
  }

  return base::OkStatus();
}

}  // namespace perfetto::trace_redaction
