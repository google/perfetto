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

#ifndef SRC_TRACE_REDACTION_BUILD_BINDER_TRANSACTIONS_H_
#define SRC_TRACE_REDACTION_BUILD_BINDER_TRANSACTIONS_H_

#include "perfetto/base/status.h"
#include "src/trace_redaction/trace_redaction_framework.h"

namespace perfetto::trace_redaction {

// Builds Context::binder_transactions (target-involved transactions with
// matched replies and server receive windows) from Context::raw_binder_records
// and frees the raw records.
class BuildBinderTransactions : public BuildPrimitive {
 public:
  // TF_ONE_WAY in the kernel binder uapi.
  static constexpr uint32_t kFlagOneway = 0x01;

  // Only in binder mode (see CollectBinderTransactions).
  bool ShouldExecute(const Context& context) const override {
    return context.binder_enabled;
  }

  base::Status Build(Context* context) const override;
};

}  // namespace perfetto::trace_redaction

#endif  // SRC_TRACE_REDACTION_BUILD_BINDER_TRANSACTIONS_H_
