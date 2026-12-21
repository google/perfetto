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

#ifndef SRC_TRACED_PROBES_CGROUP_CGROUP_WATCHER_H_
#define SRC_TRACED_PROBES_CGROUP_CGROUP_WATCHER_H_

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>

#include "perfetto/ext/base/scoped_file.h"
#include "src/traced/probes/cgroup/android_cgroups.h"

namespace perfetto {

// Watches the files or directories of a set of cgroups with inotify.
//
// Cgroups are Linux-specific, but traced_probes is also built on platforms
// without inotify (e.g. on macOS, to run the unittests). There, fd() is -1 and
// nothing is watched.
class CgroupWatcher {
 public:
  enum class Mode {
    // Watches files for being modified.
    kFileModified,
    // Watches directories for subdirectories being created or removed.
    kSubdirsChanged,
  };

  enum class Result {
    kNoEvents,
    kEvents,
    // The queue was full, so some events were lost.
    kOverflow,
  };

  // Called with the cgroup that has an event, and its path. With
  // Mode::kSubdirsChanged, |subdir| is the name of the created or removed
  // subdirectory, empty if unknown (see ReadEvents()).
  using EventFn = std::function<void(const AndroidCgroup& cgroup,
                                     const std::string& cgroup_path,
                                     const std::string& subdir)>;

  explicit CgroupWatcher(Mode mode);

  // An fd to poll for ReadEvents(), or -1 if inotify isn't available. Also
  // becomes readable when a watch is removed, which isn't an event.
  int fd() const { return inotify_fd_.get(); }

  // Watches |watched_path|, a file or directory of the cgroup at |cgroup_path|.
  // Returns true if it wasn't watched yet.
  bool Watch(const AndroidCgroup& cgroup,
             const std::string& cgroup_path,
             const std::string& watched_path);

  // Stops watching the cgroups at or below the path |under| that weren't passed
  // to Watch() since the last call to Prune().
  void Prune(const std::string& under);

  // Empties the queue, calling |fn| once for each cgroup (and subdirectory)
  // with events. After an overflow, calls it for all watched cgroups instead.
  // |fn| must not call back into this class.
  Result ReadEvents(const EventFn& fn);

 private:
  struct Entry {
    AndroidCgroup cgroup;
    std::string cgroup_path;
    // The |generation_| of the last Watch().
    uint64_t generation = 0;
  };

  const Mode mode_;
  base::ScopedFile inotify_fd_;
  // By inotify watch descriptor.
  std::unordered_map<int, Entry> entries_;
  // Number of calls to Prune().
  uint64_t generation_ = 0;
  // Whether a failure to watch was logged, to only log the first.
  bool error_logged_ = false;
};

}  // namespace perfetto

#endif  // SRC_TRACED_PROBES_CGROUP_CGROUP_WATCHER_H_
