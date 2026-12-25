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

#include "src/traced/probes/cgroup/memcg_reader.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/string_splitter.h"
#include "protos/perfetto/config/linux/cgroup_config.pbzero.h"
#include "protos/perfetto/trace/linux/memcg_stats.pbzero.h"
#include "src/profiling/common/proc_cmdline.h"
#include "src/traced/probes/packages_list/packages_list_parser.h"

namespace perfetto {
namespace {

using MemcgField = protos::pbzero::MemcgConfig::MemcgField;

constexpr uint32_t kMinPollPeriodMs = 100;

// Recorded if a MemcgConfig doesn't list any fields.
constexpr MemcgField kDefaultFields[] = {
    protos::pbzero::MemcgConfig::MEMCG_CURRENT,
    protos::pbzero::MemcgConfig::MEMCG_STAT_ANON,
    protos::pbzero::MemcgConfig::MEMCG_STAT_FILE,
};

protos::pbzero::MemcgStats::Group ToProtoGroup(AndroidCgroup::Group group) {
  using ProtoGroup = protos::pbzero::MemcgStats::Group;
  switch (group) {
    case AndroidCgroup::Group::GROUP_APPS:
      return ProtoGroup::GROUP_APPS;
    case AndroidCgroup::Group::GROUP_SYSTEM:
      return ProtoGroup::GROUP_SYSTEM;
    case AndroidCgroup::Group::GROUP_UNSPECIFIED:
      break;
  }
  return ProtoGroup::GROUP_UNSPECIFIED;
}

// Reads packages.list into a package name -> app id map.
base::FlatHashMap<std::string, uint32_t> ReadPackageAppIds(
    const std::string& path) {
  base::FlatHashMap<std::string, uint32_t> app_ids;
  std::string contents;
  if (!base::ReadFile(path, &contents)) {
    PERFETTO_PLOG("linux.cgroup: failed to read %s", path.c_str());
    return app_ids;
  }
  for (base::StringSplitter ss(std::move(contents), '\n'); ss.Next();) {
    Package package;
    if (!ReadPackagesListLine(ss.cur_token(), &package))
      continue;
    app_ids.Insert(std::move(package.name), static_cast<uint32_t>(package.uid));
  }
  return app_ids;
}

}  // namespace

// static
std::optional<MemcgReader::Config> MemcgReader::Config::Create(
    protozero::ConstBytes config_bytes,
    const std::string& packages_list_path) {
  protos::pbzero::MemcgConfig::Decoder config_pb(config_bytes);
  Config config;

  // Flattened enum -> sets of files and fields.
  std::vector<MemcgField> field_enums;
  for (auto it = config_pb.field(); it; ++it)
    field_enums.push_back(static_cast<MemcgField>(*it));
  // If no fields specified, use a default list.
  if (field_enums.empty())
    field_enums.assign(std::begin(kDefaultFields), std::end(kDefaultFields));
  config.fields = ToMemcgFieldSet(field_enums);
  if (config.fields.none()) {
    PERFETTO_ELOG("linux.cgroup: memcg_config has no known fields");
    return std::nullopt;
  }
  config.files = MemcgFilesForFields(config.fields);

  // Read packages.list only if a scope has a package_name filter.
  bool has_package_filter = false;
  for (auto it = config_pb.android_scope(); it && !has_package_filter; ++it) {
    protos::pbzero::MemcgConfig::AndroidScope::Decoder scope_pb(*it);
    has_package_filter = scope_pb.has_package_name();
  }
  base::FlatHashMap<std::string, uint32_t> package_app_ids;
  if (has_package_filter)
    package_app_ids = ReadPackageAppIds(packages_list_path);

  // Scopes.
  for (auto it = config_pb.android_scope(); it; ++it) {
    std::optional<AndroidCgroupScope> scope =
        AndroidCgroupScope::Create(*it, package_app_ids);
    if (!scope.has_value())
      return std::nullopt;
    config.scopes.push_back(std::move(*scope));
  }
  if (config.scopes.empty())
    config.scopes.push_back(AndroidCgroupScope::Default());

  // Poll period of zero means one-shot.
  if (config_pb.poll_period_ms() > 0) {
    config.poll_period_ms =
        std::max(config_pb.poll_period_ms(), kMinPollPeriodMs);
    if (config.poll_period_ms != config_pb.poll_period_ms()) {
      PERFETTO_ILOG("linux.cgroup: clamped poll_period_ms from %u to %u",
                    config_pb.poll_period_ms(), config.poll_period_ms);
    }
    // Rounded down to a multiple of the poll period. Not caching if shorter
    // than two polls, since every read would record all values anyway.
    uint32_t ttl_polls = config_pb.cache_ttl_ms() / config.poll_period_ms;
    config.cache_ttl_polls = ttl_polls > 1 ? ttl_polls : 0;
  }

  // Event-driven recording.
  using MemcgConfig = protos::pbzero::MemcgConfig;
  int32_t event_file_pb = config_pb.record_on_events();
  if (event_file_pb == MemcgConfig::EVENT_FILE_MEMORY_EVENTS_LOCAL) {
    config.event_file = MemcgFile::kEventsLocal;
  } else if (event_file_pb == MemcgConfig::EVENT_FILE_MEMORY_EVENTS) {
    config.event_file = MemcgFile::kEvents;
  } else if (event_file_pb != MemcgConfig::EVENT_FILE_UNSPECIFIED) {
    PERFETTO_ELOG("linux.cgroup: ignoring unknown record_on_events %d",
                  event_file_pb);
  }
  return config;
}

MemcgReader::MemcgReader(Config config, std::string cgroup_root)
    : config_(std::move(config)), cgroup_root_(std::move(cgroup_root)) {
  if (config_.event_file.has_value()) {
    event_watcher_.emplace(CgroupWatcher::Mode::kFileModified);
    dir_watcher_.emplace(CgroupWatcher::Mode::kSubdirsChanged);
  }
}

void MemcgReader::Read(const LazyOut& lazy_out) {
  // Every |cache_ttl_polls| reads, start without recorded values, so that
  // all values get recorded.
  if (config_.cache_ttl_polls > 0 &&
      read_count_ % config_.cache_ttl_polls == 0) {
    cache_.clear();
  }
  read_count_++;
  protos::pbzero::MemcgStats* out = nullptr;
  Walk(lazy_out, /*only_new=*/false, &out);
}

void MemcgReader::Walk(const LazyOut& lazy_out,
                       bool only_new,
                       protos::pbzero::MemcgStats** out,
                       const AndroidCgroup* uid_cgroup,
                       const std::string* uid_path) {
  auto read_cmdline = [](uint32_t pid, std::string* cmdline) {
    return profiling::glob_aware::ReadProcCmdlineForPID(static_cast<pid_t>(pid),
                                                        cmdline);
  };
  auto visit = [&](const AndroidCgroup& cgroup, const std::string& path) {
    // Watch before reading, to not miss an event in between.
    bool is_new = false;
    if (event_watcher_) {
      path_buf_.assign(path).append("/").append(
          MemcgFileName(*config_.event_file));
      is_new = event_watcher_->Watch(cgroup, path, path_buf_);
    }
    // A cgroup that was removed and created again (e.g. a reused pid) is a
    // different one: its values aren't unchanged, even if they're equal.
    if (is_new)
      cache_.erase(cgroup);
    if (is_new || !only_new)
      RecordCgroup(cgroup, path, lazy_out, out);
  };
  // Called before the directory is listed, to not miss a cgroup that's created
  // in between.
  auto visit_dir = [&](const AndroidCgroup& cgroup, const std::string& path) {
    if (dir_watcher_)
      dir_watcher_->Watch(cgroup, path, path);
  };
  VisitSelectedCgroups(cgroup_root_, config_.scopes, read_cmdline, visit,
                       visit_dir, uid_cgroup);
  // A walk of a part of the hierarchy says nothing about the rest.
  const std::string& walked_path = uid_path ? *uid_path : cgroup_root_;
  if (event_watcher_)
    event_watcher_->Prune(walked_path);
  if (dir_watcher_)
    dir_watcher_->Prune(walked_path);
}

void MemcgReader::RecordCgroup(const AndroidCgroup& cgroup,
                               const std::string& path,
                               const LazyOut& lazy_out,
                               protos::pbzero::MemcgStats** out) {
  MemcgValues values = ReadCgroup(path);
  if (config_.cache_ttl_polls > 0)
    values = CacheAndDropUnchanged(cgroup, values);
  if (values.present().none())
    return;
  if (!*out)
    *out = lazy_out();
  auto* cgroup_pb = (*out)->add_cgroup();
  cgroup_pb->set_android_group(ToProtoGroup(cgroup.group));
  if (cgroup.level != AndroidCgroup::Level::LEVEL_TOP)
    cgroup_pb->set_uid(cgroup.uid);
  if (cgroup.level == AndroidCgroup::Level::LEVEL_PID)
    cgroup_pb->set_pid(cgroup.pid);
  SerializeMemcgValues(values, cgroup_pb);
}

MemcgValues MemcgReader::ReadCgroup(const std::string& path) {
  MemcgValues values;
  for (size_t i = 0; i < kMemcgFileCount; i++) {
    if (!config_.files.test(i))
      continue;
    auto file = static_cast<MemcgFile>(i);
    path_buf_.assign(path).append("/").append(MemcgFileName(file));
    file_buf_.clear();
    if (!base::ReadFile(path_buf_, &file_buf_))
      continue;
    ParseMemcgFile(file, file_buf_, config_.fields, &values);
  }
  return values;
}

MemcgValues MemcgReader::CacheAndDropUnchanged(const AndroidCgroup& cgroup,
                                               const MemcgValues& values) {
  MemcgValues changed;
  if (values.present().none())
    return changed;

  // Create the initial cache for this cgroup (sized according to number of
  // fields being recorded), or find the existing entry.
  size_t field_count = config_.fields.count();
  auto it = cache_.try_emplace(cgroup, field_count).first;
  CachedValues& cached = it->second;

  // Update the vector and return the fields that have changed.
  size_t vec_slot = 0;
  for (size_t i = 0; i < kMemcgFieldCount; i++) {
    if (!config_.fields.test(i))
      continue;
    MemcgField field = static_cast<MemcgField>(i);
    std::optional<uint64_t>& last = cached[vec_slot++];
    std::optional<uint64_t> value = values.Get(field);
    if (!value.has_value() || value == last)
      continue;
    changed.Set(field, *value);
    last = value;
  }
  return changed;
}

bool MemcgReader::ReadEvents(const LazyOut& lazy_out) {
  if (!event_watcher_)
    return false;
  protos::pbzero::MemcgStats* out = nullptr;
  auto result = event_watcher_->ReadEvents(
      [&](const AndroidCgroup& cgroup, const std::string& path,
          const std::string&) { RecordCgroup(cgroup, path, lazy_out, &out); });
  return result != CgroupWatcher::Result::kNoEvents;
}

bool MemcgReader::ReadNewCgroups(const LazyOut& lazy_out) {
  if (!dir_watcher_)
    return false;

  // A cgroup that's created or removed can only change what's in scope for
  // the per-uid cgroup that it is, or is in. Note those: path -> cgroup.
  std::map<std::string, AndroidCgroup> uids;
  auto result = dir_watcher_->ReadEvents([&](const AndroidCgroup& dir,
                                             const std::string& path,
                                             const std::string& subdir) {
    if (dir.level == AndroidCgroup::Level::LEVEL_UID) {
      // A per-process cgroup of this uid.
      uids.emplace(path, dir);
    } else if (auto uid = ParseUidCgroupDirName(subdir); uid) {
      // A per-uid cgroup of this group.
      uids.emplace(
          path + "/" + subdir,
          AndroidCgroup{AndroidCgroup::Level::LEVEL_UID, dir.group, *uid});
    }
  });

  protos::pbzero::MemcgStats* out = nullptr;
  // After an overflow, we don't know what was created or removed.
  if (result == CgroupWatcher::Result::kOverflow) {
    Walk(lazy_out, /*only_new=*/true, &out);
    return true;
  }
  for (const auto& [path, cgroup] : uids)
    Walk(lazy_out, /*only_new=*/true, &out, &cgroup, &path);
  return !uids.empty();
}

}  // namespace perfetto
