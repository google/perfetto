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

#include "src/trace_processor/shell/merge_align.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/status_macros.h"
#include "perfetto/ext/base/status_or.h"
#include "perfetto/trace_processor/basic_types.h"
#include "perfetto/trace_processor/iterator.h"
#include "perfetto/trace_processor/read_trace.h"
#include "perfetto/trace_processor/trace_processor.h"
#include "src/trace_processor/util/json_value.h"

namespace perfetto::trace_processor::shell {
namespace {

const char* BuiltinClockName(int64_t id) {
  switch (id) {
    case 1:
      return "REALTIME";
    case 2:
      return "REALTIME_COARSE";
    case 3:
      return "MONOTONIC";
    case 4:
      return "MONOTONIC_COARSE";
    case 5:
      return "MONOTONIC_RAW";
    case 6:
      return "BOOTTIME";
    default:
      return nullptr;
  }
}

// e.g. 300000000000 -> "300s", 1500000 -> "1.5ms", 120d -> "120d".
std::string FormatDurationNs(int64_t ns) {
  static constexpr const char* kUnits[] = {"ns", "us", "ms", "s", "d"};
  uint64_t abs_ns =
      ns < 0 ? ~static_cast<uint64_t>(ns) + 1 : static_cast<uint64_t>(ns);
  double v = static_cast<double>(abs_ns);
  size_t unit = 0;
  while (v >= 1000 && unit < 3) {
    v /= 1000;
    ++unit;
  }
  if (unit == 3 && v >= 86400) {
    v /= 86400;
    unit = 4;
  }
  char buf[64];
  if (v >= 10000) {
    snprintf(buf, sizeof(buf), "%.0f%s", v, kUnits[unit]);
  } else {
    snprintf(buf, sizeof(buf), "%.4g%s", v, kUnits[unit]);
  }
  return buf;
}

std::string ManifestMachine(const json::Dom& entry) {
  return entry.HasMember("machine") ? entry["machine"]["name"].AsString() : "";
}

// Computes |a - b|, returning true if it overflows int64_t or equals
// INT64_MIN (which perfetto_manifest rejects for offset_ns).
bool SubOverflowsOrMin(int64_t a, int64_t b, int64_t* out) {
  if ((b < 0 && a > std::numeric_limits<int64_t>::max() + b) ||
      (b > 0 && a < std::numeric_limits<int64_t>::min() + b)) {
    return true;
  }
  int64_t diff = a - b;
  if (diff == std::numeric_limits<int64_t>::min()) {
    return true;
  }
  *out = diff;
  return false;
}

}  // namespace

base::StatusOr<std::string> AlignStartsInManifest(
    const std::string& manifest,
    const std::vector<std::string>& members,
    const std::vector<MergeInputStart>& starts,
    bool overlay,
    std::vector<std::string>* report) {
  json::Dom root;
  if (manifest.empty()) {
    ASSIGN_OR_RETURN(root,
                     json::Parse(R"({"perfetto_manifest":{"version":1}})"));
  } else {
    ASSIGN_OR_RETURN(root, json::Parse(manifest));
  }
  json::Dom& files = root["perfetto_manifest"]["files"];
  if (!files.IsArray()) {
    files = json::Dom(json::Type::kArray);
  }

  std::vector<size_t> entry_idx;
  for (const std::string& member : members) {
    size_t idx = files.size();
    for (size_t i = 0; i < files.size(); ++i) {
      if (files[i]["path"].IsString() &&
          files[i]["path"].AsString() == member) {
        idx = i;
        break;
      }
    }
    if (idx == files.size()) {
      json::Dom entry(json::Type::kObject);
      entry["path"] = json::Dom(member);
      files.Append(std::move(entry));
    }
    entry_idx.push_back(idx);
  }

  if (overlay) {
    for (size_t i = 0; i < members.size(); ++i) {
      json::Dom& entry = files[entry_idx[i]];
      if (!entry.HasMember("machine") && !entry.HasMember("machines")) {
        entry["machine"]["name"] = json::Dom(members[i]);
      }
    }
  }

  const std::string& baseline = members[0];
  const MergeInputStart& base_start = starts[0];
  const std::string baseline_machine = ManifestMachine(files[entry_idx[0]]);
  for (size_t i = 1; i < members.size(); ++i) {
    json::Dom& entry = files[entry_idx[i]];
    if (entry.HasMember("clocks")) {
      report->push_back(members[i] + ": keeping its clocks from the manifest.");
      continue;
    }
    // An offset relates two different clocks, so a file with a real clock
    // cannot share a machine with the baseline.
    if (starts[i].clock && ManifestMachine(entry) == baseline_machine) {
      return base::ErrStatus(
          "merge: '%s' shares a machine with '%s', so an offset cannot place "
          "it. Use --overlay, or give it a machine in --manifest.",
          members[i].c_str(), baseline.c_str());
    }
    int64_t offset = 0;
    if (SubOverflowsOrMin(base_start.start_ts, starts[i].start_ts, &offset)) {
      return base::ErrStatus(
          "merge: '%s' and '%s' start too far apart to align in nanoseconds.",
          members[i].c_str(), baseline.c_str());
    }
    json::Dom& clocks = entry["clocks"];
    if (starts[i].clock) {
      clocks["clock"] = json::Dom(*starts[i].clock);
    }
    clocks["sync_to"]["file"] = json::Dom(baseline);
    if (base_start.clock) {
      clocks["sync_to"]["clock"] = json::Dom(*base_start.clock);
    }
    clocks["offset_ns"] = json::Dom(offset);
    if (offset == 0) {
      report->push_back(members[i] + ": starts together with " + baseline +
                        ".");
    } else {
      report->push_back(members[i] + ": shifted " +
                        (offset < 0 ? "earlier" : "later") + " by " +
                        FormatDurationNs(offset) + " to start with " +
                        baseline + ".");
    }
  }
  return json::Serialize(root);
}

base::StatusOr<MergeInputStart> ScanMergeInput(const std::string& path,
                                               const std::string& name) {
  Config config;
  config.parsing_mode = ParsingMode::kTokenizeOnly;
  std::unique_ptr<TraceProcessor> tp = TraceProcessor::CreateInstance(config);
  RETURN_IF_ERROR(ReadTrace(tp.get(), path.c_str()));
  Iterator it = tp->ExecuteQuery(R"(
    SELECT
      (SELECT start_ts FROM trace_bounds),
      (SELECT end_ts FROM trace_bounds),
      (SELECT int_value FROM metadata WHERE name = 'trace_time_clock_id'),
      (SELECT COUNT(*) FROM machine WHERE raw_id != 0),
      (SELECT COUNT(DISTINCT clock_id) FROM clock_snapshot
        WHERE clock_id BETWEEN 1 AND 6),
      (SELECT MIN(clock_id) FROM clock_snapshot
        WHERE clock_id BETWEEN 1 AND 6),
      (SELECT COUNT(DISTINCT clock_id) FROM clock_snapshot)
  )");
  if (!it.Next()) {
    RETURN_IF_ERROR(it.Status());
    return base::ErrStatus("merge: scanning '%s' returned no rows.",
                           name.c_str());
  }
  if (it.Get(1).long_value == 0) {
    return base::ErrStatus(
        "merge: cannot find when '%s' starts: it has no timestamped events.",
        name.c_str());
  }
  if (it.Get(3).long_value > 0) {
    return base::ErrStatus(
        "merge: '%s' was recorded across several machines, which "
        "--align-starts and --overlay do not support.",
        name.c_str());
  }
  MergeInputStart out;
  out.start_ts = it.Get(0).long_value;
  const char* clock =
      it.Get(2).is_null() ? nullptr : BuiltinClockName(it.Get(2).long_value);
  int64_t real_clocks = it.Get(4).long_value;
  int64_t distinct_clocks = it.Get(6).long_value;
  if (!clock && real_clocks == 1) {
    clock = BuiltinClockName(it.Get(5).long_value);
  } else if (!clock && real_clocks > 1) {
    return base::ErrStatus(
        "merge: cannot tell which of its clocks '%s' is timed in.",
        name.c_str());
  } else if (!clock && distinct_clocks > 0) {
    return base::ErrStatus(
        "merge: '%s' uses a clock that cannot be lined up by start.",
        name.c_str());
  }
  if (clock) {
    out.clock = clock;
  }
  return out;
}

}  // namespace perfetto::trace_processor::shell
