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
#include "src/bigtrace/worker/repository_policies/trace_processor_loader.h"

#include "perfetto/trace_processor/basic_types.h"

namespace perfetto::bigtrace {

TraceProcessorLoader::~TraceProcessorLoader() = default;

trace_processor::Config TraceProcessorLoader::CreateTraceProcessorConfig() {
  trace_processor::Config config;
  // Keeps a running INCLUDE interruptible: a cancelled query must stop at
  // once, and since each query gets a fresh TraceProcessor, a module left
  // poisoned by the interrupt doesn't matter. Dev flags only take effect with
  // dev features enabled.
  config.enable_dev_features = true;
  config.dev_flags["interrupt-includes"] = "true";
  return config;
}

}  // namespace perfetto::bigtrace
