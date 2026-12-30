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

#include "src/traced/probes/cgroup/cgroup_watcher.h"

#include "perfetto/base/build_config.h"

#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX_BUT_NOT_QNX) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)

#include <sys/inotify.h>

#include <cerrno>
#include <set>
#include <utility>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/string_utils.h"

namespace perfetto {

CgroupWatcher::CgroupWatcher(Mode mode)
    : mode_(mode), inotify_fd_(inotify_init1(IN_CLOEXEC | IN_NONBLOCK)) {
  if (!inotify_fd_)
    PERFETTO_PLOG("linux.cgroup: inotify init failed");
}

bool CgroupWatcher::Watch(const AndroidCgroup& cgroup,
                          const std::string& cgroup_path,
                          const std::string& watched_path) {
  if (!inotify_fd_)
    return false;
  uint32_t mask = mode_ == Mode::kFileModified
                      ? IN_MODIFY
                      : IN_CREATE | IN_DELETE | IN_ONLYDIR;
  // Returns the existing watch descriptor if the path is watched already.
  int wd = inotify_add_watch(*inotify_fd_, watched_path.c_str(), mask);
  if (wd < 0) {
    // ENOENT: the cgroup is already gone. Other errors aren't expected, e.g.
    // ENOSPC if out of watches (fs.inotify.max_user_watches). Either way, the
    // cgroup isn't watched until a later call succeeds.
    if (errno != ENOENT && !error_logged_) {
      PERFETTO_PLOG("linux.cgroup: failed to watch %s", watched_path.c_str());
      error_logged_ = true;
    }
    return false;
  }
  auto [it, inserted] = entries_.try_emplace(wd);
  if (inserted) {
    it->second.cgroup = cgroup;
    it->second.cgroup_path = cgroup_path;
  }
  it->second.generation = generation_;
  return inserted;
}

void CgroupWatcher::Prune(const std::string& under) {
  // The cgroups are either no longer selected, or removed. The latter matters
  // as only recent kernels remove the watches of a removed cgroup by
  // themselves. If they did, inotify_rm_watch fails harmlessly.
  const std::string under_prefix = under + "/";
  for (auto it = entries_.begin(); it != entries_.end();) {
    const Entry& entry = it->second;
    if (entry.generation == generation_ ||
        (entry.cgroup_path != under &&
         !base::StartsWith(entry.cgroup_path, under_prefix))) {
      ++it;
      continue;
    }
    inotify_rm_watch(*inotify_fd_, it->first);
    it = entries_.erase(it);
  }
  generation_++;
}

CgroupWatcher::Result CgroupWatcher::ReadEvents(const EventFn& fn) {
  // Pairs of watch descriptor and subdirectory. This skips the IN_IGNORED
  // events, which are queued when a watch is removed.
  std::set<std::pair<int, std::string>> events;
  bool overflow = false;
  alignas(struct inotify_event) char buf[4096];
  for (;;) {
    ssize_t rsize = base::Read(*inotify_fd_, buf, sizeof(buf));
    if (rsize <= 0)
      break;
    for (ssize_t i = 0; i < rsize;) {
      auto* evt = reinterpret_cast<struct inotify_event*>(&buf[i]);
      i += static_cast<ssize_t>(sizeof(inotify_event) + evt->len);
      if (evt->mask & IN_Q_OVERFLOW)
        overflow = true;
      bool relevant =
          mode_ == Mode::kFileModified
              ? (evt->mask & IN_MODIFY)
              : (evt->mask & (IN_CREATE | IN_DELETE)) && (evt->mask & IN_ISDIR);
      if (relevant)
        events.emplace(evt->wd, evt->len > 0 ? evt->name : "");
    }
  }
  if (overflow) {
    for (const auto& [wd, entry] : entries_)
      fn(entry.cgroup, entry.cgroup_path, /*subdir=*/"");
    return Result::kOverflow;
  }
  Result result = Result::kNoEvents;
  for (const auto& [wd, subdir] : events) {
    auto it = entries_.find(wd);
    if (it == entries_.end())
      continue;
    fn(it->second.cgroup, it->second.cgroup_path, subdir);
    result = Result::kEvents;
  }
  return result;
}

}  // namespace perfetto

#else  // No inotify.

#include "perfetto/base/compiler.h"

namespace perfetto {

CgroupWatcher::CgroupWatcher(Mode mode) : mode_(mode) {
  base::ignore_result(mode_, generation_, error_logged_);
}

bool CgroupWatcher::Watch(const AndroidCgroup&,
                          const std::string&,
                          const std::string&) {
  return false;
}

void CgroupWatcher::Prune(const std::string&) {}

CgroupWatcher::Result CgroupWatcher::ReadEvents(const EventFn&) {
  return Result::kNoEvents;
}

}  // namespace perfetto

#endif
