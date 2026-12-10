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

#ifndef SRC_TRACE_PROCESSOR_SHELL_MERGE_ALIGN_H_
#define SRC_TRACE_PROCESSOR_SHELL_MERGE_ALIGN_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "perfetto/ext/base/status_or.h"

namespace perfetto::trace_processor::shell {

// What `util merge --align-starts` needs to know about one input.
struct MergeInputStart {
  int64_t start_ts = 0;
  // The clock start_ts is on; nullopt for a clockless file (e.g. JSON).
  std::optional<std::string> clock;
};

// Finds when the trace at |path| starts with a tokenize-only pass, the same
// scan the UI's merge dialog runs on each file. |name| is used in errors.
base::StatusOr<MergeInputStart> ScanMergeInput(const std::string& path,
                                               const std::string& name);

// Adds to |manifest| (which may be empty) what --align-starts and --compare
// imply: each non-baseline file is offset so its first event lines up with
// the baseline's, and with |compare| each file gets a machine named after
// it. Entries the manifest already configures are left alone. |members| is
// in archive order, baseline first. One line per file is appended to
// |report| describing what was done.
base::StatusOr<std::string> AlignStartsInManifest(
    const std::string& manifest,
    const std::vector<std::string>& members,
    const std::vector<MergeInputStart>& starts,
    bool compare,
    std::vector<std::string>* report);

}  // namespace perfetto::trace_processor::shell

#endif  // SRC_TRACE_PROCESSOR_SHELL_MERGE_ALIGN_H_
