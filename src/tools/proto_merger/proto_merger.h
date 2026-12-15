/*
 * Copyright (C) 2021 The Android Open Source Project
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

#ifndef SRC_TOOLS_PROTO_MERGER_PROTO_MERGER_H_
#define SRC_TOOLS_PROTO_MERGER_PROTO_MERGER_H_

#include <unordered_set>

#include "perfetto/base/status.h"
#include "src/tools/proto_merger/allowlist.h"
#include "src/tools/proto_merger/proto_file.h"

namespace perfetto {
namespace proto_merger {

// Which type and label changes of existing fields MergeProtoFiles applies.
enum class TypeChanges {
  // All wire-compatible type changes and all label changes.
  kAll,
  // Only lossless type changes (e.g. int32 -> int64); labels (optional/
  // repeated) are kept from the input. Other type changes (e.g.
  // int64 -> int32, bytes -> message) keep the input type.
  kLosslessOnly,
};

// Merges any updates in the proto |upstream| into the proto |input|
// optionally adding any messages/fields/enums/values specified in the
// the |allowlist|.
//
// Some notes about the merging algorithm:
// * Comments for all values are taken from |upstream|, except comment lines
//   from `[GOOGLE_COMMENT]` onward in |input|, which are appended to leading
//   comments.
// * If an enum is allowed, then so are all it's values.
// * Non-allowlisted options for fields and enums are taken from |input|, while
//   options in |allowlisted_options| are synced from |upstream| (including
//   additions, updates, and removals).
// * Type and label changes of existing fields are applied according to
//   |type_changes|; wire-incompatible type changes fail the merge.
base::Status MergeProtoFiles(
    const ProtoFile& input,
    const ProtoFile& upstream,
    const Allowlist& allowlist,
    ProtoFile& out,
    TypeChanges type_changes,
    const std::unordered_set<std::string>& allowlisted_options = {});

}  // namespace proto_merger
}  // namespace perfetto

#endif  // SRC_TOOLS_PROTO_MERGER_PROTO_MERGER_H_
