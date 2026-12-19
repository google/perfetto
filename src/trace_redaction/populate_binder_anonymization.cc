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

#include "src/trace_redaction/populate_binder_anonymization.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <tuple>
#include <vector>

#include "perfetto/ext/base/status_macros.h"
#include "src/trace_redaction/binder_transaction_index.h"

namespace perfetto::trace_redaction {
namespace {

// Validates required Context preconditions for PopulateBinderAnonymization.
// Kept in Build() rather than ShouldExecute() so missing upstream primitives
// fail loudly instead of silently skipping anonymization.
base::Status Validate(const Context& context) {
  if (!context.binder_transactions.has_value()) {
    return base::ErrStatus(
        "PopulateBinderAnonymization: missing binder transactions.");
  }
  if (!context.timeline) {
    return base::ErrStatus("PopulateBinderAnonymization: missing timeline.");
  }
  if (!context.package_uid.has_value()) {
    return base::ErrStatus("PopulateBinderAnonymization: missing package uid.");
  }
  if (!context.synthetic_process && context.binder_transactions->size() > 0) {
    return base::ErrStatus(
        "PopulateBinderAnonymization: missing synthetic process.");
  }
  return base::OkStatus();
}

// Returns indices into `txns` ordered by (sent_ts, index) so dense debug_ids
// are assigned in deterministic send-time order.
std::vector<uint32_t> SortTransactionIndicesBySendTime(
    const std::vector<BinderTransaction>& txns) {
  std::vector<uint32_t> indices(txns.size());
  for (uint32_t i = 0; i < txns.size(); ++i) {
    indices[i] = i;
  }
  std::sort(indices.begin(), indices.end(), [&txns](uint32_t l, uint32_t r) {
    return std::tie(txns[l].sent_ts, l) < std::tie(txns[r].sent_ts, r);
  });
  return indices;
}

}  // namespace

base::Status PopulateBinderAnonymization::Build(Context* context) const {
  if (!context->binder_enabled) {
    return base::OkStatus();
  }
  RETURN_IF_ERROR(Validate(*context));
  if (!context->synthetic_process) {
    // BuildSyntheticThreads only runs when ftrace events were seen; without
    // them there are no kernel binder events and nothing to anonymize.
    return base::OkStatus();
  }

  auto& index = *context->binder_transactions;
  auto& txns = index.GetAllBinderTransactions();
  auto& stats = index.GetStats();

  std::vector<uint32_t> txns_by_send_ts =
      SortTransactionIndicesBySendTime(txns);

  int32_t next_debug_id = BinderTransactionIndex::kDebugIdBase;
  for (uint32_t i : txns_by_send_ts) {
    BinderTransaction& txn = txns[i];
    // Each transaction needs up to two new debug ids (request and reply).
    if (next_debug_id > std::numeric_limits<int32_t>::max() - 2) {
      stats.debug_id_exhausted++;
      // Transaction was dropped; detach any attached foreign AIDL slice so its
      // stats and print rewrite state stay consistent.
      if (txn.server_aidl_slice.has_value()) {
        txn.server_aidl_slice.reset();
        stats.kept_aidl_slices--;
        stats.dropped_aidl_slices++;
      }
      continue;
    }
    txn.PopulateAnonymization(*context->timeline, *context->package_uid,
                              context->synthetic_process.get(), &next_debug_id);
    stats.kept_transactions++;
    stats.kept_kernel_events += txn.anonymized->kernel_events;
  }

  return base::OkStatus();
}

}  // namespace perfetto::trace_redaction
