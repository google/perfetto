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

#include <fcntl.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/build_config.h"
#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/scoped_file.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "protos/perfetto/config/linux/cgroup_config.gen.h"
#include "protos/perfetto/trace/linux/memcg_stats.gen.h"
#include "protos/perfetto/trace/linux/memcg_stats.pbzero.h"
#include "src/base/test/tmp_dir_tree.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace {

using ::testing::Pair;
using ::testing::UnorderedElementsAre;
using MC = protos::gen::MemcgConfig;
using MemcgStats = protos::gen::MemcgStats;

// |packages_list_path| is only read if the config has package filters.
std::optional<MemcgReader::Config> CreateConfig(
    const MC& config_pb,
    const std::string& packages_list_path = "") {
  std::string bytes = config_pb.SerializeAsString();
  return MemcgReader::Config::Create(
      protozero::ConstBytes{reinterpret_cast<const uint8_t*>(bytes.data()),
                            bytes.size()},
      packages_list_path);
}

// Creates or replaces a file, without tracking it in a TmpDirTree.
void WriteFile(const std::string& path, const std::string& contents) {
  base::ScopedFile fd =
      base::OpenFile(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  ASSERT_TRUE(fd);
  ASSERT_EQ(base::WriteAll(*fd, contents.data(), contents.size()),
            static_cast<ssize_t>(contents.size()));
}

class MemcgReaderTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tree_.AddDir("apps");
    tree_.AddDir("apps/uid_10001");
    tree_.AddFile("apps/uid_10001/memory.current", "123\n");
    tree_.AddFile("apps/uid_10001/memory.high", "max\n");
    tree_.AddFile("apps/uid_10001/memory.stat", "anon 10\nfile 20\nshmem 5\n");
    tree_.AddFile("apps/uid_10001/memory.events.local",
                  "low 0\nhigh 3\nmax 1\noom 0\noom_kill 0\n");
    tree_.AddDir("system");
    tree_.AddDir("system/uid_1000");
    tree_.AddFile("system/uid_1000/memory.current", "456\n");
  }

  MemcgReader CreateReader(MemcgReader::Config config) {
    return MemcgReader(std::move(config), tree_.path());
  }

  enum class What { kAll, kWithEvents, kNew };

  // Reads once (all cgroups, those with events, or the new ones), and returns
  // the decoded message. |result| is what ReadEvents() or ReadNewCgroups()
  // returned.
  MemcgStats Read(MemcgReader* reader,
                  What what = What::kAll,
                  bool* result = nullptr) {
    protozero::HeapBuffered<protos::pbzero::MemcgStats> msg;
    bool asked_for_out = false;
    auto lazy_out = [&] {
      EXPECT_FALSE(asked_for_out);
      asked_for_out = true;
      return msg.get();
    };
    if (what == What::kAll) {
      reader->Read(lazy_out);
    } else {
      bool res = what == What::kWithEvents ? reader->ReadEvents(lazy_out)
                                           : reader->ReadNewCgroups(lazy_out);
      // Nothing is recorded if there was nothing to look at.
      EXPECT_TRUE(res || !asked_for_out);
      if (result)
        *result = res;
    }
    MemcgStats stats;
    EXPECT_TRUE(stats.ParseFromString(msg.SerializeAsString()));
    // The message is asked for once, and only if there's a cgroup to record.
    EXPECT_EQ(asked_for_out, !stats.cgroup().empty());
    return stats;
  }

  MemcgStats ReadEvents(MemcgReader* reader, bool* had_events = nullptr) {
    return Read(reader, What::kWithEvents, had_events);
  }

  MemcgStats ReadNewCgroups(MemcgReader* reader, bool* looked = nullptr) {
    return Read(reader, What::kNew, looked);
  }

  // Creates a cgroup that isn't tracked by |tree_|, for the tests that remove
  // or move it. To be removed with RemoveCgroup().
  void CreateCgroup(const std::string& relative_path,
                    const std::string& current) {
    const std::string dir = tree_.AbsolutePath(relative_path);
    ASSERT_TRUE(base::Mkdir(dir));
    WriteFile(dir + "/memory.current", current);
    WriteFile(dir + "/memory.events.local", "high 0\n");
  }

  void RemoveCgroup(const std::string& relative_path) {
    const std::string dir = tree_.AbsolutePath(relative_path);
    ASSERT_EQ(unlink((dir + "/memory.current").c_str()), 0);
    ASSERT_EQ(unlink((dir + "/memory.events.local").c_str()), 0);
    ASSERT_TRUE(base::Rmdir(dir));
  }

  base::TmpDirTree tree_;
};

TEST_F(MemcgReaderTest, ConfigValidation) {
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.set_poll_period_ms(1);
  std::optional<MemcgReader::Config> config = CreateConfig(config_pb);
  ASSERT_TRUE(config.has_value());
  EXPECT_EQ(config->poll_period_ms, 100u);  // clamped
  // Default scope.
  ASSERT_EQ(config->scopes.size(), 1u);
  EXPECT_TRUE(config->scopes[0].HasLevel(AndroidCgroup::Level::LEVEL_UID));

  // Invalid scope invalidates the whole config.
  config_pb.add_android_scope()->add_level(
      static_cast<MC::AndroidScope::Level>(42));
  EXPECT_FALSE(CreateConfig(config_pb).has_value());
}

TEST_F(MemcgReaderTest, DefaultFields) {
  std::optional<MemcgReader::Config> config = CreateConfig(MC());
  ASSERT_TRUE(config.has_value());
  EXPECT_EQ(config->fields.count(), 3u);
  EXPECT_TRUE(config->fields.test(static_cast<size_t>(MC::MEMCG_CURRENT)));
  EXPECT_TRUE(config->fields.test(static_cast<size_t>(MC::MEMCG_STAT_ANON)));
  EXPECT_TRUE(config->fields.test(static_cast<size_t>(MC::MEMCG_STAT_FILE)));

  // Only fields unknown to this build: not replaced with the default ones.
  MC config_pb;
  config_pb.add_field(static_cast<MC::MemcgField>(999));
  EXPECT_FALSE(CreateConfig(config_pb).has_value());
}

TEST_F(MemcgReaderTest, Read) {
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.add_field(MC::MEMCG_HIGH);
  config_pb.add_field(MC::MEMCG_ZSWAP_CURRENT);  // file doesn't exist
  config_pb.add_field(MC::MEMCG_STAT_ANON);
  config_pb.add_field(MC::MEMCG_STAT_SHMEM);
  config_pb.add_field(MC::MEMCG_EVENTS_LOCAL_ALL);
  std::optional<MemcgReader::Config> config = CreateConfig(config_pb);
  ASSERT_TRUE(config.has_value());

  MemcgReader reader = CreateReader(*config);
  MemcgStats stats = Read(&reader);
  ASSERT_EQ(stats.cgroup().size(), 2u);

  const MemcgStats::Cgroup& app = stats.cgroup()[0];
  EXPECT_EQ(app.android_group(), MemcgStats::GROUP_APPS);
  EXPECT_EQ(app.uid(), 10001u);
  EXPECT_FALSE(app.has_pid());
  EXPECT_EQ(app.current(), 123u);
  EXPECT_EQ(app.high(), kMemcgValueMax);
  EXPECT_FALSE(app.has_zswap_current());
  EXPECT_EQ(app.stat().anon(), 10u);
  EXPECT_EQ(app.stat().shmem(), 5u);
  EXPECT_FALSE(app.stat().has_file());
  EXPECT_EQ(app.events_local().high(), 3u);
  EXPECT_EQ(app.events_local().max(), 1u);
  EXPECT_TRUE(app.events_local().has_oom_kill());
  EXPECT_FALSE(app.events_local().has_oom_group_kill());
  EXPECT_FALSE(app.has_events());

  const MemcgStats::Cgroup& system = stats.cgroup()[1];
  EXPECT_EQ(system.android_group(), MemcgStats::GROUP_SYSTEM);
  EXPECT_EQ(system.uid(), 1000u);
  EXPECT_EQ(system.current(), 456u);
  EXPECT_FALSE(system.has_high());
  EXPECT_FALSE(system.has_stat());
}

TEST_F(MemcgReaderTest, TopAndPidLevels) {
  tree_.AddFile("apps/memory.current", "1000\n");
  tree_.AddDir("apps/uid_10001/pid_42");
  tree_.AddFile("apps/uid_10001/pid_42/memory.current", "7\n");

  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  auto* scope = config_pb.add_android_scope();
  scope->add_group(MC::AndroidScope::GROUP_APPS);
  scope->add_level(MC::AndroidScope::LEVEL_TOP);
  scope->add_level(MC::AndroidScope::LEVEL_PID);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));
  MemcgStats stats = Read(&reader);
  ASSERT_EQ(stats.cgroup().size(), 2u);

  // The group is written after the cgroups below it.
  EXPECT_EQ(stats.cgroup()[0].uid(), 10001u);
  EXPECT_EQ(stats.cgroup()[0].pid(), 42u);
  EXPECT_EQ(stats.cgroup()[0].current(), 7u);

  EXPECT_EQ(stats.cgroup()[1].android_group(), MemcgStats::GROUP_APPS);
  EXPECT_FALSE(stats.cgroup()[1].has_uid());
  EXPECT_FALSE(stats.cgroup()[1].has_pid());
  EXPECT_EQ(stats.cgroup()[1].current(), 1000u);
}

TEST_F(MemcgReaderTest, ReadsLargeFiles) {
  // The wanted key comes after 64KB of keys unknown to this build.
  std::string stat;
  for (size_t i = 0; stat.size() < 64 * 1024; i++)
    stat += "future_key_" + std::to_string(i) + " 1\n";
  stat += "anon 42\n";
  tree_.AddFile("system/uid_1000/memory.stat", stat);

  MC config_pb;
  config_pb.add_field(MC::MEMCG_STAT_ANON);
  config_pb.add_android_scope()->add_uid(1000);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));
  MemcgStats stats = Read(&reader);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].stat().anon(), 42u);
}

TEST_F(MemcgReaderTest, SkipsCgroupsWithoutValues) {
  MC config_pb;
  config_pb.add_field(MC::MEMCG_STAT_ANON);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));
  // system/uid_1000 doesn't have a memory.stat.
  MemcgStats stats = Read(&reader);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].uid(), 10001u);
}

TEST_F(MemcgReaderTest, NewCgroupsArePickedUp) {
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  auto* scope = config_pb.add_android_scope();
  scope->add_level(MC::AndroidScope::LEVEL_PID);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));
  EXPECT_TRUE(Read(&reader).cgroup().empty());

  tree_.AddDir("apps/uid_10001/pid_42");
  tree_.AddFile("apps/uid_10001/pid_42/memory.current", "7\n");
  MemcgStats stats = Read(&reader);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].pid(), 42u);
  EXPECT_EQ(stats.cgroup()[0].current(), 7u);
}

TEST_F(MemcgReaderTest, CacheTtlPolls) {
  MC config_pb;
  config_pb.set_poll_period_ms(1000);
  EXPECT_EQ(CreateConfig(config_pb)->cache_ttl_polls, 0u);
  // Rounded down to a multiple of the poll period.
  config_pb.set_cache_ttl_ms(2999);
  EXPECT_EQ(CreateConfig(config_pb)->cache_ttl_polls, 2u);
  config_pb.set_cache_ttl_ms(999);
  EXPECT_EQ(CreateConfig(config_pb)->cache_ttl_polls, 0u);
  // Shorter than two polls: no caching.
  config_pb.set_cache_ttl_ms(1999);
  EXPECT_EQ(CreateConfig(config_pb)->cache_ttl_polls, 0u);
  // Read once: no caching.
  config_pb.set_poll_period_ms(0);
  config_pb.set_cache_ttl_ms(10000);
  EXPECT_EQ(CreateConfig(config_pb)->cache_ttl_polls, 0u);
}

TEST_F(MemcgReaderTest, WithoutCacheTtlEveryReadRecordsAllValues) {
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.set_poll_period_ms(1000);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));
  for (int i = 0; i < 2; i++) {
    MemcgStats stats = Read(&reader);
    ASSERT_EQ(stats.cgroup().size(), 2u);
    EXPECT_EQ(stats.cgroup()[0].current(), 123u);
    EXPECT_EQ(stats.cgroup()[1].current(), 456u);
  }
}

TEST_F(MemcgReaderTest, CacheTtl) {
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.add_field(MC::MEMCG_HIGH);
  config_pb.add_field(MC::MEMCG_STAT_ANON);
  config_pb.set_poll_period_ms(1000);
  config_pb.set_cache_ttl_ms(4000);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));

  // All values.
  MemcgStats stats = Read(&reader);
  ASSERT_EQ(stats.cgroup().size(), 2u);
  EXPECT_EQ(stats.cgroup()[0].current(), 123u);
  EXPECT_EQ(stats.cgroup()[0].high(), kMemcgValueMax);
  EXPECT_EQ(stats.cgroup()[0].stat().anon(), 10u);
  EXPECT_EQ(stats.cgroup()[1].current(), 456u);
  // system/uid_1000 doesn't have a memory.high or memory.stat.
  EXPECT_FALSE(stats.cgroup()[1].has_high());
  EXPECT_FALSE(stats.cgroup()[1].has_stat());

  // Only the value that changed.
  WriteFile(tree_.AbsolutePath("apps/uid_10001/memory.current"), "124\n");
  stats = Read(&reader);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].uid(), 10001u);
  EXPECT_EQ(stats.cgroup()[0].current(), 124u);
  EXPECT_FALSE(stats.cgroup()[0].has_high());
  EXPECT_FALSE(stats.cgroup()[0].has_stat());

  // A new cgroup has all its values recorded, including zeroes.
  tree_.AddDir("system/uid_1001");
  tree_.AddFile("system/uid_1001/memory.current", "0\n");
  stats = Read(&reader);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].uid(), 1001u);
  EXPECT_TRUE(stats.cgroup()[0].has_current());

  // Nothing changed.
  EXPECT_TRUE(Read(&reader).cgroup().empty());

  // The period elapsed: all values again.
  stats = Read(&reader);
  ASSERT_EQ(stats.cgroup().size(), 3u);
  EXPECT_EQ(stats.cgroup()[0].current(), 124u);
  EXPECT_EQ(stats.cgroup()[0].high(), kMemcgValueMax);
  EXPECT_EQ(stats.cgroup()[0].stat().anon(), 10u);
  EXPECT_TRUE(stats.cgroup()[1].has_current());
  EXPECT_TRUE(stats.cgroup()[2].has_current());
}

TEST_F(MemcgReaderTest, CacheTtlPidCgroups) {
  // Pid cgroups of the same uid, with the same value.
  tree_.AddDir("apps/uid_10001/pid_1");
  tree_.AddFile("apps/uid_10001/pid_1/memory.current", "7\n");
  tree_.AddDir("apps/uid_10001/pid_2");
  tree_.AddFile("apps/uid_10001/pid_2/memory.current", "7\n");

  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.add_android_scope()->add_level(MC::AndroidScope::LEVEL_PID);
  config_pb.set_poll_period_ms(1000);
  config_pb.set_cache_ttl_ms(4000);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));
  MemcgStats stats = Read(&reader);
  ASSERT_EQ(stats.cgroup().size(), 2u);
  EXPECT_EQ(stats.cgroup()[0].current(), 7u);
  EXPECT_EQ(stats.cgroup()[1].current(), 7u);
}

TEST_F(MemcgReaderTest, RecordOnEventsConfig) {
  MC config_pb;
  EXPECT_FALSE(CreateConfig(config_pb)->event_file.has_value());
  config_pb.set_record_on_events(MC::EVENT_FILE_MEMORY_EVENTS_LOCAL);
  EXPECT_EQ(CreateConfig(config_pb)->event_file, MemcgFile::kEventsLocal);
  config_pb.set_record_on_events(MC::EVENT_FILE_MEMORY_EVENTS);
  EXPECT_EQ(CreateConfig(config_pb)->event_file, MemcgFile::kEvents);
  // Unknown to this build: ignored.
  config_pb.set_record_on_events(static_cast<MC::EventFile>(42));
  EXPECT_FALSE(CreateConfig(config_pb)->event_file.has_value());

  // Not recording on events: no fd, and nothing to read.
  MemcgReader reader = CreateReader(*CreateConfig(MC()));
  EXPECT_LT(reader.events_fd(), 0);
  EXPECT_TRUE(ReadEvents(&reader).cgroup().empty());
}

// Recording on events is implemented with inotify, which the other platforms
// that build these tests don't have (see memcg_reader.cc).
#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX_BUT_NOT_QNX) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)

TEST_F(MemcgReaderTest, RecordOnEvents) {
  const std::string events_path =
      tree_.AbsolutePath("apps/uid_10001/memory.events.local");
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.add_field(MC::MEMCG_EVENTS_LOCAL_HIGH);
  config_pb.set_record_on_events(MC::EVENT_FILE_MEMORY_EVENTS_LOCAL);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));
  ASSERT_GE(reader.events_fd(), 0);

  // The cgroups are only watched once they've been read.
  WriteFile(events_path, "high 4\n");
  EXPECT_TRUE(ReadEvents(&reader).cgroup().empty());
  EXPECT_EQ(Read(&reader).cgroup().size(), 2u);
  EXPECT_TRUE(ReadEvents(&reader).cgroup().empty());

  // Only the cgroup with the event is recorded, with all of its values.
  WriteFile(tree_.AbsolutePath("apps/uid_10001/memory.current"), "124\n");
  WriteFile(tree_.AbsolutePath("system/uid_1000/memory.current"), "457\n");
  WriteFile(events_path, "high 5\n");
  bool had_events = false;
  MemcgStats stats = ReadEvents(&reader, &had_events);
  EXPECT_TRUE(had_events);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].uid(), 10001u);
  EXPECT_EQ(stats.cgroup()[0].current(), 124u);
  EXPECT_EQ(stats.cgroup()[0].events_local().high(), 5u);

  // The event is consumed, and changes to the other files aren't events.
  WriteFile(tree_.AbsolutePath("apps/uid_10001/memory.current"), "125\n");
  EXPECT_TRUE(ReadEvents(&reader, &had_events).cgroup().empty());
  EXPECT_FALSE(had_events);
}

TEST_F(MemcgReaderTest, RecordOnEventsSeveralCgroups) {
  tree_.AddFile("system/uid_1000/memory.events.local", "high 0\n");
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.set_record_on_events(MC::EVENT_FILE_MEMORY_EVENTS_LOCAL);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));
  EXPECT_EQ(Read(&reader).cgroup().size(), 2u);

  // Several events of a cgroup are recorded once, as are the events of
  // several cgroups.
  for (const char* events : {"high 4\n", "high 5\n", "high 6\n"}) {
    WriteFile(tree_.AbsolutePath("apps/uid_10001/memory.events.local"), events);
    WriteFile(tree_.AbsolutePath("system/uid_1000/memory.events.local"),
              events);
  }
  MemcgStats stats = ReadEvents(&reader);
  ASSERT_EQ(stats.cgroup().size(), 2u);
  EXPECT_THAT(
      (std::vector<uint32_t>{stats.cgroup()[0].uid(), stats.cgroup()[1].uid()}),
      UnorderedElementsAre(1000u, 10001u));
  EXPECT_TRUE(ReadEvents(&reader).cgroup().empty());
}

TEST_F(MemcgReaderTest, RecordOnEventsOfDescendants) {
  tree_.AddFile("system/uid_1000/memory.events", "oom_kill 0\n");
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.set_record_on_events(MC::EVENT_FILE_MEMORY_EVENTS);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));
  EXPECT_EQ(Read(&reader).cgroup().size(), 2u);

  // The other file isn't watched.
  WriteFile(tree_.AbsolutePath("apps/uid_10001/memory.events.local"),
            "high 4\n");
  EXPECT_TRUE(ReadEvents(&reader).cgroup().empty());

  WriteFile(tree_.AbsolutePath("system/uid_1000/memory.events"),
            "oom_kill 1\n");
  MemcgStats stats = ReadEvents(&reader);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].uid(), 1000u);
  EXPECT_EQ(stats.cgroup()[0].current(), 456u);
}

TEST_F(MemcgReaderTest, RecordOnEventsWithCacheTtl) {
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.add_field(MC::MEMCG_HIGH);
  config_pb.set_poll_period_ms(1000);
  config_pb.set_cache_ttl_ms(4000);
  config_pb.set_record_on_events(MC::EVENT_FILE_MEMORY_EVENTS_LOCAL);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));
  EXPECT_EQ(Read(&reader).cgroup().size(), 2u);

  // Only the value that changed.
  WriteFile(tree_.AbsolutePath("apps/uid_10001/memory.current"), "124\n");
  WriteFile(tree_.AbsolutePath("apps/uid_10001/memory.events.local"),
            "high 4\n");
  MemcgStats stats = ReadEvents(&reader);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].current(), 124u);
  EXPECT_FALSE(stats.cgroup()[0].has_high());

  // Which the next poll doesn't record again.
  EXPECT_TRUE(Read(&reader).cgroup().empty());

  // An event without changed values records nothing.
  WriteFile(tree_.AbsolutePath("apps/uid_10001/memory.events.local"),
            "high 5\n");
  bool had_events = false;
  EXPECT_TRUE(ReadEvents(&reader, &had_events).cgroup().empty());
  EXPECT_TRUE(had_events);
}

TEST_F(MemcgReaderTest, RecordOnEventsNewAndRemovedCgroups) {
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.set_record_on_events(MC::EVENT_FILE_MEMORY_EVENTS_LOCAL);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));
  EXPECT_EQ(Read(&reader).cgroup().size(), 2u);

  // A new cgroup is watched from the next read. Not tracked by |tree_|, since
  // this test removes it.
  const std::string dir = tree_.AbsolutePath("system/uid_1001");
  const std::string current_path = dir + "/memory.current";
  const std::string events_path = dir + "/memory.events.local";
  ASSERT_TRUE(base::Mkdir(dir));
  WriteFile(current_path, "7\n");
  WriteFile(events_path, "high 0\n");
  EXPECT_TRUE(ReadEvents(&reader).cgroup().empty());
  EXPECT_EQ(Read(&reader).cgroup().size(), 3u);

  WriteFile(events_path, "high 1\n");
  MemcgStats stats = ReadEvents(&reader);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].uid(), 1001u);
  EXPECT_EQ(stats.cgroup()[0].current(), 7u);

  // A cgroup that's removed with an unread event.
  auto remove_cgroup = [&] {
    ASSERT_EQ(unlink(current_path.c_str()), 0);
    ASSERT_EQ(unlink(events_path.c_str()), 0);
    ASSERT_TRUE(base::Rmdir(dir));
  };
  WriteFile(events_path, "high 2\n");
  remove_cgroup();
  EXPECT_TRUE(ReadEvents(&reader).cgroup().empty());

  // The other cgroups are still watched.
  WriteFile(tree_.AbsolutePath("apps/uid_10001/memory.events.local"),
            "high 4\n");
  EXPECT_EQ(ReadEvents(&reader).cgroup().size(), 1u);

  // A cgroup that's created again at the same path (e.g. a reused pid) is a
  // new cgroup: watched from the next read.
  ASSERT_TRUE(base::Mkdir(dir));
  WriteFile(current_path, "8\n");
  WriteFile(events_path, "high 0\n");
  EXPECT_TRUE(ReadEvents(&reader).cgroup().empty());
  EXPECT_EQ(Read(&reader).cgroup().size(), 3u);
  WriteFile(events_path, "high 1\n");
  stats = ReadEvents(&reader);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].uid(), 1001u);
  EXPECT_EQ(stats.cgroup()[0].current(), 8u);
  remove_cgroup();
}

TEST_F(MemcgReaderTest, NewCgroups) {
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.set_record_on_events(MC::EVENT_FILE_MEMORY_EVENTS_LOCAL);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));
  ASSERT_GE(reader.hierarchy_fd(), 0);
  EXPECT_EQ(Read(&reader).cgroup().size(), 2u);

  // Nothing was created.
  bool looked = true;
  EXPECT_TRUE(ReadNewCgroups(&reader, &looked).cgroup().empty());
  EXPECT_FALSE(looked);

  // A new cgroup is recorded on its own, without having to Read().
  CreateCgroup("system/uid_1001", "7\n");
  MemcgStats stats = ReadNewCgroups(&reader, &looked);
  EXPECT_TRUE(looked);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].uid(), 1001u);
  EXPECT_EQ(stats.cgroup()[0].current(), 7u);

  // And only once.
  EXPECT_TRUE(ReadNewCgroups(&reader, &looked).cgroup().empty());
  EXPECT_FALSE(looked);

  // It's watched for events from then on.
  WriteFile(tree_.AbsolutePath("system/uid_1001/memory.events.local"),
            "high 1\n");
  stats = ReadEvents(&reader);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].uid(), 1001u);

  // A removed cgroup is something to look at, but nothing to record.
  RemoveCgroup("system/uid_1001");
  EXPECT_TRUE(ReadNewCgroups(&reader, &looked).cgroup().empty());
  EXPECT_TRUE(looked);
  // Which includes the watches that this removes.
  EXPECT_TRUE(ReadNewCgroups(&reader, &looked).cgroup().empty());
  EXPECT_FALSE(looked);
}

TEST_F(MemcgReaderTest, NewProcessCgroups) {
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.set_record_on_events(MC::EVENT_FILE_MEMORY_EVENTS_LOCAL);
  config_pb.add_android_scope()->add_level(MC::AndroidScope::LEVEL_PID);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));
  EXPECT_TRUE(Read(&reader).cgroup().empty());

  // A process of a uid that was there from the start.
  CreateCgroup("apps/uid_10001/pid_42", "7\n");
  MemcgStats stats = ReadNewCgroups(&reader);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].pid(), 42u);

  // A new uid that already has a process when we look.
  ASSERT_TRUE(base::Mkdir(tree_.AbsolutePath("apps/uid_10002")));
  CreateCgroup("apps/uid_10002/pid_43", "8\n");
  stats = ReadNewCgroups(&reader);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].uid(), 10002u);
  EXPECT_EQ(stats.cgroup()[0].pid(), 43u);

  // Another process of that uid: its directory is watched by now.
  CreateCgroup("apps/uid_10002/pid_44", "9\n");
  stats = ReadNewCgroups(&reader);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].pid(), 44u);
  EXPECT_EQ(stats.cgroup()[0].current(), 9u);

  RemoveCgroup("apps/uid_10001/pid_42");
  RemoveCgroup("apps/uid_10002/pid_43");
  RemoveCgroup("apps/uid_10002/pid_44");
  ASSERT_TRUE(base::Rmdir(tree_.AbsolutePath("apps/uid_10002")));
}

TEST_F(MemcgReaderTest, NewCgroupsAreNotPolls) {
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.set_poll_period_ms(1000);
  config_pb.set_cache_ttl_ms(2000);
  config_pb.set_record_on_events(MC::EVENT_FILE_MEMORY_EVENTS_LOCAL);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));
  EXPECT_EQ(Read(&reader).cgroup().size(), 2u);

  // Looking for new cgroups doesn't count towards the caching period, nor
  // does it record the cgroups that were already there.
  CreateCgroup("system/uid_1001", "7\n");
  EXPECT_EQ(ReadNewCgroups(&reader).cgroup().size(), 1u);
  CreateCgroup("system/uid_1002", "8\n");
  EXPECT_EQ(ReadNewCgroups(&reader).cgroup().size(), 1u);

  // So this is the second poll of the period: nothing changed.
  EXPECT_TRUE(Read(&reader).cgroup().empty());
  // And this is the first of the next: all values.
  EXPECT_EQ(Read(&reader).cgroup().size(), 4u);

  RemoveCgroup("system/uid_1001");
  RemoveCgroup("system/uid_1002");
}

TEST_F(MemcgReaderTest, RecreatedCgroupIsRecordedInFull) {
  CreateCgroup("apps/uid_10001/pid_7", "7\n");
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.add_android_scope()->add_level(MC::AndroidScope::LEVEL_PID);
  config_pb.set_poll_period_ms(1000);
  config_pb.set_cache_ttl_ms(10000);
  config_pb.set_record_on_events(MC::EVENT_FILE_MEMORY_EVENTS_LOCAL);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));
  EXPECT_EQ(Read(&reader).cgroup().size(), 1u);
  EXPECT_TRUE(Read(&reader).cgroup().empty());

  // The pid is reused between two polls, by a process with the same value.
  // That's another cgroup (and another process in the trace), so the value
  // isn't skipped as unchanged.
  RemoveCgroup("apps/uid_10001/pid_7");
  CreateCgroup("apps/uid_10001/pid_7", "7\n");
  MemcgStats stats = Read(&reader);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].pid(), 7u);
  EXPECT_EQ(stats.cgroup()[0].current(), 7u);
  EXPECT_TRUE(Read(&reader).cgroup().empty());

  // Likewise when it's found as a new cgroup.
  RemoveCgroup("apps/uid_10001/pid_7");
  CreateCgroup("apps/uid_10001/pid_7", "7\n");
  stats = ReadNewCgroups(&reader);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].current(), 7u);
  EXPECT_TRUE(Read(&reader).cgroup().empty());

  RemoveCgroup("apps/uid_10001/pid_7");
}

TEST_F(MemcgReaderTest, NewCgroupsStopsWatchingRemovedProcessCgroups) {
  ASSERT_TRUE(base::Mkdir(tree_.AbsolutePath("apps/uid_10002")));
  CreateCgroup("apps/uid_10002/pid_42", "7\n");
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.set_record_on_events(MC::EVENT_FILE_MEMORY_EVENTS_LOCAL);
  config_pb.add_android_scope()->add_level(MC::AndroidScope::LEVEL_PID);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));
  EXPECT_EQ(Read(&reader).cgroup().size(), 1u);

  // Mimic a kernel that keeps the watches of a removed cgroup: move the
  // watched cgroup away, which isn't noticed by itself, and have a directory
  // of its name removed.
  const std::string uid_dir = tree_.AbsolutePath("apps/uid_10002");
  ASSERT_EQ(rename((uid_dir + "/pid_42").c_str(), (uid_dir + "/moved").c_str()),
            0);
  ASSERT_TRUE(base::Mkdir(uid_dir + "/pid_42"));
  ASSERT_TRUE(base::Rmdir(uid_dir + "/pid_42"));
  bool looked = false;
  EXPECT_TRUE(ReadNewCgroups(&reader, &looked).cgroup().empty());
  EXPECT_TRUE(looked);
  WriteFile(uid_dir + "/moved/memory.events.local", "high 1\n");
  bool had_events = true;
  EXPECT_TRUE(ReadEvents(&reader, &had_events).cgroup().empty());
  EXPECT_FALSE(had_events);

  // And for the directory of a uid, which was watched for its processes.
  const std::string moved_uid_dir = tree_.AbsolutePath("apps/moved");
  ASSERT_EQ(rename(uid_dir.c_str(), moved_uid_dir.c_str()), 0);
  ASSERT_TRUE(base::Mkdir(uid_dir));
  ASSERT_TRUE(base::Rmdir(uid_dir));
  EXPECT_TRUE(ReadNewCgroups(&reader, &looked).cgroup().empty());
  EXPECT_TRUE(looked);
  // A cgroup that's created in it isn't noticed anymore.
  ASSERT_TRUE(base::Mkdir(moved_uid_dir + "/pid_43"));
  EXPECT_TRUE(ReadNewCgroups(&reader, &looked).cgroup().empty());
  EXPECT_FALSE(looked);

  ASSERT_TRUE(base::Rmdir(moved_uid_dir + "/pid_43"));
  RemoveCgroup("apps/moved/moved");
  ASSERT_TRUE(base::Rmdir(moved_uid_dir));
}

TEST_F(MemcgReaderTest, NewCgroupsWithTopLevelSelectedByUid) {
  tree_.AddFile("system/memory.current", "1000\n");
  tree_.AddFile("system/memory.events.local", "high 0\n");
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.set_record_on_events(MC::EVENT_FILE_MEMORY_EVENTS_LOCAL);
  auto* scope = config_pb.add_android_scope();
  scope->add_uid(1001);
  scope->add_level(MC::AndroidScope::LEVEL_TOP);
  MemcgReader reader = CreateReader(*CreateConfig(config_pb));
  EXPECT_TRUE(Read(&reader).cgroup().empty());

  // The top-level cgroup isn't selected by a uid that came and went.
  CreateCgroup("system/uid_1001", "7\n");
  RemoveCgroup("system/uid_1001");
  bool looked = false;
  EXPECT_TRUE(ReadNewCgroups(&reader, &looked).cgroup().empty());
  EXPECT_TRUE(looked);

  // But it is by one that's there.
  CreateCgroup("system/uid_1001", "7\n");
  MemcgStats stats = ReadNewCgroups(&reader);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_FALSE(stats.cgroup()[0].has_uid());
  EXPECT_EQ(stats.cgroup()[0].current(), 1000u);

  RemoveCgroup("system/uid_1001");
}

#endif  // PERFETTO_OS_LINUX_BUT_NOT_QNX || PERFETTO_OS_ANDROID

TEST_F(MemcgReaderTest, PackageScope) {
  tree_.AddFile("packages.list",
                "com.example.foo 10001 0 /data/user/0/com.example.foo "
                "default:targetSdkVersion=34 none 0 1 1 @system\n"
                "com.example.baz 10003 0 /data/user/0/com.example.baz "
                "default:targetSdkVersion=34 none 0 1 1 @system\n");
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.add_android_scope()->add_package_name("com.example.foo");
  config_pb.add_android_scope()->add_package_name("com.example.baz");
  MemcgReader reader = CreateReader(
      *CreateConfig(config_pb, tree_.AbsolutePath("packages.list")));
  MemcgStats stats = Read(&reader);
  ASSERT_EQ(stats.cgroup().size(), 1u);
  EXPECT_EQ(stats.cgroup()[0].uid(), 10001u);
  EXPECT_EQ(stats.cgroup()[0].current(), 123u);

  // baz is installed, but its uid cgroup only appears once it first runs.
  tree_.AddDir("apps/uid_10003");
  tree_.AddFile("apps/uid_10003/memory.current", "7\n");
  stats = Read(&reader);
  std::vector<std::pair<uint32_t, uint64_t>> uid_and_current;
  for (const MemcgStats::Cgroup& cgroup : stats.cgroup())
    uid_and_current.emplace_back(cgroup.uid(), cgroup.current());
  EXPECT_THAT(uid_and_current,
              UnorderedElementsAre(Pair(10001u, 123u), Pair(10003u, 7u)));
}

TEST_F(MemcgReaderTest, PackagesAreResolvedOnce) {
  MC config_pb;
  config_pb.add_field(MC::MEMCG_CURRENT);
  config_pb.add_android_scope()->add_package_name("com.example.foo");
  // No packages.list yet.
  MemcgReader reader = CreateReader(
      *CreateConfig(config_pb, tree_.AbsolutePath("packages.list")));
  EXPECT_TRUE(Read(&reader).cgroup().empty());

  // Installed after the config was created: not matched.
  tree_.AddFile("packages.list",
                "com.example.foo 10001 0 /data/user/0/com.example.foo "
                "default:targetSdkVersion=34 none 0 1 1 @system\n");
  EXPECT_TRUE(Read(&reader).cgroup().empty());
}

}  // namespace
}  // namespace perfetto
