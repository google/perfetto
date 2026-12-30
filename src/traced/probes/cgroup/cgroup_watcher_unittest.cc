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

// The class does nothing on platforms without inotify.
#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX_BUT_NOT_QNX) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)

#include <fcntl.h>

#include <string>
#include <vector>

#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/scoped_file.h"
#include "src/base/test/tmp_dir_tree.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace {

using ::testing::ElementsAre;
using ::testing::IsEmpty;
using ::testing::UnorderedElementsAre;
using Mode = CgroupWatcher::Mode;
using Result = CgroupWatcher::Result;

constexpr AndroidCgroup kUid1{AndroidCgroup::Level::LEVEL_UID,
                              AndroidCgroup::Group::GROUP_APPS, 1};
constexpr AndroidCgroup kUid2{AndroidCgroup::Level::LEVEL_UID,
                              AndroidCgroup::Group::GROUP_APPS, 2};

class CgroupWatcherTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tree_.AddDir("uid_1");
    tree_.AddFile("uid_1/events", "");
    tree_.AddDir("uid_2");
    tree_.AddFile("uid_2/events", "");
  }

  void Modify(const std::string& relative_path) {
    base::ScopedFile fd =
        base::OpenFile(tree_.AbsolutePath(relative_path), O_WRONLY);
    ASSERT_EQ(base::WriteAll(*fd, "1", 1), 1);
  }

  bool Watch(CgroupWatcher* watcher,
             const AndroidCgroup& cgroup,
             const std::string& relative_path) {
    return watcher->Watch(
        cgroup, tree_.AbsolutePath("uid_") + std::to_string(cgroup.uid),
        tree_.AbsolutePath(relative_path));
  }

  // Returns "<uid>" or "<uid>/<subdir>" per call of the callback.
  std::vector<std::string> ReadEvents(CgroupWatcher* watcher) {
    std::vector<std::string> ret;
    Result result = watcher->ReadEvents([&](const AndroidCgroup& cgroup,
                                            const std::string& cgroup_path,
                                            const std::string& subdir) {
      std::string uid = std::to_string(cgroup.uid);
      EXPECT_EQ(cgroup_path, tree_.AbsolutePath("uid_") + uid);
      ret.push_back(subdir.empty() ? uid : uid + "/" + subdir);
    });
    EXPECT_EQ(result, ret.empty() ? Result::kNoEvents : Result::kEvents);
    return ret;
  }

  base::TmpDirTree tree_;
};

TEST_F(CgroupWatcherTest, Files) {
  CgroupWatcher watcher(Mode::kFileModified);
  EXPECT_TRUE(Watch(&watcher, kUid1, "uid_1/events"));
  EXPECT_FALSE(Watch(&watcher, kUid1, "uid_1/events"));
  EXPECT_TRUE(Watch(&watcher, kUid2, "uid_2/events"));
  EXPECT_FALSE(Watch(&watcher, kUid2, "uid_2/nonexistent"));
  EXPECT_THAT(ReadEvents(&watcher), IsEmpty());

  Modify("uid_1/events");
  Modify("uid_2/events");
  Modify("uid_1/events");
  EXPECT_THAT(ReadEvents(&watcher), UnorderedElementsAre("1", "2"));
  EXPECT_THAT(ReadEvents(&watcher), IsEmpty());
}

TEST_F(CgroupWatcherTest, Subdirs) {
  CgroupWatcher watcher(Mode::kSubdirsChanged);
  EXPECT_TRUE(Watch(&watcher, kUid1, "uid_1"));

  tree_.AddDir("uid_1/pid_10");
  tree_.AddDir("uid_1/pid_11");
  EXPECT_THAT(ReadEvents(&watcher),
              UnorderedElementsAre("1/pid_10", "1/pid_11"));

  // Only the subdirectories matter, not the files.
  tree_.AddFile("uid_1/file", "");
  EXPECT_THAT(ReadEvents(&watcher), IsEmpty());
}

TEST_F(CgroupWatcherTest, Prune) {
  CgroupWatcher watcher(Mode::kFileModified);
  Watch(&watcher, kUid1, "uid_1/events");
  Watch(&watcher, kUid2, "uid_2/events");
  watcher.Prune(tree_.path());

  // Neither is watched again, but only uid_1 is pruned.
  watcher.Prune(tree_.AbsolutePath("uid_1"));
  Modify("uid_1/events");
  Modify("uid_2/events");
  EXPECT_THAT(ReadEvents(&watcher), ElementsAre("2"));

  // Pruning everything keeps what's watched again.
  EXPECT_TRUE(Watch(&watcher, kUid1, "uid_1/events"));
  watcher.Prune(tree_.path());
  Modify("uid_1/events");
  Modify("uid_2/events");
  EXPECT_THAT(ReadEvents(&watcher), ElementsAre("1"));
}

}  // namespace
}  // namespace perfetto

#endif
