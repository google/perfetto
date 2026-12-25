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

#ifndef SRC_TRACED_PROBES_CGROUP_MEMCG_READER_H_
#define SRC_TRACED_PROBES_CGROUP_MEMCG_READER_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "perfetto/ext/base/murmur_hash.h"
#include "perfetto/protozero/field.h"
#include "src/traced/probes/cgroup/android_cgroups.h"
#include "src/traced/probes/cgroup/cgroup_watcher.h"
#include "src/traced/probes/cgroup/memcg_fields.h"

namespace perfetto {

namespace protos::pbzero {
class MemcgStats;
}  // namespace protos::pbzero

// Reads and serialises cgroup memory controller (memcg) accounting.
class MemcgReader {
 public:
  // A validated MemcgConfig.
  struct Config {
    // |config_pb| is a serialized MemcgConfig. If it has package_name filters,
    // they are resolved here, by reading |packages_list_path| once.
    static std::optional<Config> Create(
        protozero::ConstBytes config_pb,
        const std::string& packages_list_path = "/data/system/packages.list");

    // Fields to record, spanning both single-valued and keyed files.
    MemcgFieldSet fields;
    // Files that need reading for |fields|.
    MemcgFileSet files;
    // Which cgroups should be recorded.
    std::vector<AndroidCgroupScope> scopes;
    // If zero: read once at the start.
    uint32_t poll_period_ms = 0;
    // If caching to avoid emitting unchanged values, emit absolute snapshots
    // after this many read calls. Zero if not caching.
    uint32_t cache_ttl_polls = 0;
    // If set, a cgroup is also recorded when this file of it changes: either
    // memory.events or memory.events.local.
    std::optional<MemcgFile> event_file;
  };

  // Returns the message to serialise into. It's called at most once per read,
  // and only if there are values to record, so it can create the message.
  using LazyOut = std::function<protos::pbzero::MemcgStats*()>;

  explicit MemcgReader(Config config,
                       std::string cgroup_root = "/sys/fs/cgroup");

  // Finds the cgroups in scope, reads the values, and serialises
  // MemcgStats.Cgroup messages into the message returned by |lazy_out|.
  void Read(const LazyOut& lazy_out);

  // Event-driven recording, if the config has an |event_file|: Read() and
  // ReadNewCgroups() watch the event file of each cgroup that they find, and
  // the directories in which a new cgroup would be in scope. They stop
  // watching what they no longer find.
  //
  // There are two fds to poll, both -1 if not recording on events. Each can
  // also become readable without anything to read, when a watch is removed.

  // Becomes readable when a watched cgroup has an event. See ReadEvents().
  int events_fd() const { return event_watcher_ ? event_watcher_->fd() : -1; }

  // Becomes readable when a cgroup is created or removed in a watched
  // directory. See ReadNewCgroups().
  int hierarchy_fd() const { return dir_watcher_ ? dir_watcher_->fd() : -1; }

  // Records the watched cgroups whose event file changed since the last call,
  // in the same way as Read(). Returns whether there were any such cgroups.
  bool ReadEvents(const LazyOut& lazy_out);

  // If cgroups were created or removed since the last call: looks at those
  // parts of the hierarchy like Read() would, but only records the cgroups
  // that weren't watched yet. Returns whether there was anything to look at.
  bool ReadNewCgroups(const LazyOut& lazy_out);

  const Config& config() const { return config_; }

 private:
  // The last recorded values of a cgroup for caching: one per field in
  // |config_.fields|, in field order, or nullopt if not recorded yet.
  using CachedValues = std::vector<std::optional<uint64_t>>;

  // Finds the cgroups in scope, and records either all of them or only the
  // ones that weren't watched yet. If |uid_cgroup| is set, only looks at the
  // part of the hierarchy that depends on that per-uid cgroup, at |uid_path|.
  void Walk(const LazyOut& lazy_out,
            bool only_new,
            protos::pbzero::MemcgStats** out,
            const AndroidCgroup* uid_cgroup = nullptr,
            const std::string* uid_path = nullptr);

  // Reads the files of the cgroup at |path|.
  MemcgValues ReadCgroup(const std::string& path);

  // Reads the cgroup at |path|, and serialises the values to record into
  // |*out|, which is set from |lazy_out| when first needed.
  void RecordCgroup(const AndroidCgroup& cgroup,
                    const std::string& path,
                    const LazyOut& lazy_out,
                    protos::pbzero::MemcgStats** out);

  // Records |values| as the last values of |cgroup|, and returns the ones that
  // changed.
  MemcgValues CacheAndDropUnchanged(const AndroidCgroup& cgroup,
                                    const MemcgValues& values);

  const Config config_;
  const std::string cgroup_root_;
  // The cgroups recorded since the cache was last emptied, if caching.
  // Note: unordered_map over base::FlatHashMap because we want to only allocate
  // as much as needed, and lookup speed doesn't matter.
  std::unordered_map<AndroidCgroup,
                     CachedValues,
                     base::MurmurHash<AndroidCgroup>>
      cache_;
  // Number of times Read() was called.
  uint64_t read_count_ = 0;
  // Watches the event files. Unset if not recording on events.
  std::optional<CgroupWatcher> event_watcher_;
  // Watches the directories in which a new cgroup would be in scope. Separate,
  // so that the two kinds of events can be handled independently.
  std::optional<CgroupWatcher> dir_watcher_;
  // Scratch space for reading files, to avoid allocations.
  std::string path_buf_;
  std::string file_buf_;
};

}  // namespace perfetto

#endif  // SRC_TRACED_PROBES_CGROUP_MEMCG_READER_H_
