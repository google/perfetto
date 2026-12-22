/*
 * Copyright (C) 2017 The Android Open Source Project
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

#include "src/traced/probes/ftrace/ftrace_controller.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <memory>

#include "perfetto/ext/base/file_utils.h"
#include "src/traced/probes/ftrace/compact_sched.h"
#include "src/traced/probes/ftrace/cpu_reader.h"
#include "src/traced/probes/ftrace/ftrace_config_muxer.h"
#include "src/traced/probes/ftrace/ftrace_config_utils.h"
#include "src/traced/probes/ftrace/ftrace_data_source.h"
#include "src/traced/probes/ftrace/proto_translation_table.h"
#include "src/traced/probes/ftrace/test/fake_tracefs.h"
#include "src/traced/probes/ftrace/tracefs.h"
#include "src/tracing/core/trace_writer_for_testing.h"
#include "test/gtest_and_gmock.h"

#include "protos/perfetto/trace/ftrace/ftrace_stats.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_stats.pbzero.h"
#include "protos/perfetto/trace/trace_packet.gen.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"

using testing::_;
using testing::ElementsAre;
using testing::IsEmpty;
using testing::Mock;
using testing::NiceMock;
using testing::StartsWith;
using testing::UnorderedElementsAre;

using Table = perfetto::ProtoTranslationTable;

namespace perfetto {

namespace {

std::string PageSizeKb() {
  return std::to_string(base::GetSysPageSize() / 1024);
}

FtraceConfig CreateFtraceConfig(const std::set<std::string>& names) {
  FtraceConfig config;
  for (const std::string& name : names)
    *config.add_ftrace_events() = name;
  return config;
}

class MockTaskRunner : public base::TaskRunner {
 public:
  MOCK_METHOD(void, PostTask, (std::function<void()>), (override));
  MOCK_METHOD(void,
              PostDelayedTask,
              (std::function<void()>, uint32_t delay_ms),
              (override));
  MOCK_METHOD(void,
              AddFileDescriptorWatch,
              (int fd, std::function<void()>),
              (override));
  MOCK_METHOD(void, RemoveFileDescriptorWatch, (int fd), (override));
  MOCK_METHOD(bool, RunsTasksOnCurrentThread, (), (const, override));
};

// Creates the files of a tracefs instance with the events group/foo and
// group/bar.
std::shared_ptr<FakeTracefs::Files> CreateTracefsFiles() {
  auto files = std::make_shared<FakeTracefs::Files>();
  files->AddEvent("group", "foo");
  files->AddEvent("group", "bar");
  return files;
}

// Returns the writes to |files| since the last call, except for the ones to
// buffer_percent: whether those happen depends on the kernel version of the
// machine running the test.
std::vector<std::string> TakeWrites(FakeTracefs::Files* files) {
  std::vector<std::string> writes;
  for (std::string& write : files->TakeWrites()) {
    if (write.find(" buffer_percent") == std::string::npos)
      writes.push_back(std::move(write));
  }
  return writes;
}

std::unique_ptr<Table> FakeTable(Tracefs* ftrace) {
  std::vector<Field> common_fields;
  std::vector<Event> events;
  {
    events.push_back(Event{});
    auto& event = events.back();
    event.name = "foo";
    event.group = "group";
    event.ftrace_event_id = 1;
  }
  {
    events.push_back(Event{});
    auto& event = events.back();
    event.name = "bar";
    event.group = "group";
    event.ftrace_event_id = 10;
  }

  return std::unique_ptr<Table>(
      new Table(ftrace, events, std::move(common_fields),
                ProtoTranslationTable::DefaultPageHeaderSpecForTesting(),
                InvalidCompactSchedEventFormatForTesting(), PrintkMap()));
}

std::unique_ptr<FtraceConfigMuxer> FakeMuxer(Tracefs* ftrace,
                                             AtraceWrapper* atrace_wrapper,
                                             ProtoTranslationTable* table) {
  return std::unique_ptr<FtraceConfigMuxer>(
      new FtraceConfigMuxer(ftrace, atrace_wrapper, table,
                            SyscallTable(Architecture::kUnknown), {}, {}));
}

class MockAtraceWrapper : public AtraceWrapper {
 public:
  MOCK_METHOD(bool, RunAtrace, (const std::vector<std::string>&, std::string*));
  MOCK_METHOD(bool, SupportsUserspaceOnly, ());
  MOCK_METHOD(bool, SupportsPreferSdk, ());
};

}  // namespace

class TestFtraceController : public FtraceController,
                             public FtraceController::Observer {
 public:
  TestFtraceController(std::unique_ptr<FakeTracefs> tracefs,
                       std::unique_ptr<Table> table,
                       std::unique_ptr<AtraceWrapper> atrace_wrapper,
                       std::unique_ptr<FtraceConfigMuxer> muxer,
                       std::unique_ptr<MockTaskRunner> runner,
                       FakeTracefs* raw_tracefs)
      : FtraceController(std::move(tracefs),
                         std::move(table),
                         std::move(atrace_wrapper),
                         std::move(muxer),
                         runner.get(),
                         /*observer=*/this),
        runner_(std::move(runner)),
        primary_tracefs_(raw_tracefs) {}

  MockTaskRunner* runner() { return runner_.get(); }
  FakeTracefs* tracefs() { return primary_tracefs_; }
  uint32_t tick_period_ms() { return GetTickPeriodMs(); }

  std::unique_ptr<FtraceDataSource> AddFakeDataSource(const FtraceConfig& cfg) {
    std::unique_ptr<FtraceDataSource> data_source(new FtraceDataSource(
        GetWeakPtr(), 0 /* session id */, cfg, nullptr /* trace_writer */));
    if (!AddDataSource(data_source.get()))
      return nullptr;
    return data_source;
  }

  uint64_t NowMs() const override { return 0; }
  void OnFtraceDataWrittenIntoDataSourceBuffers() override {}

  bool InstanceExists(const std::string& instance_name) {
    auto* instance = GetInstance(instance_name);
    return instance != nullptr;
  }

  // Sets the files of the instance |name|, for when it gets created.
  void PrepareInstanceFiles(const std::string& name,
                            std::shared_ptr<FakeTracefs::Files> files) {
    pending_instance_files_[name] = std::move(files);
  }

  std::unique_ptr<FtraceInstanceState> CreateSecondaryInstance(
      const std::string& instance_name) override {
    auto files = std::move(pending_instance_files_[instance_name]);
    PERFETTO_CHECK(files);
    auto tracefs = std::make_unique<FakeTracefs>(
        "/root/instances/" + instance_name + "/", std::move(files));

    auto table = FakeTable(tracefs.get());
    auto muxer = FakeMuxer(tracefs.get(), atrace_wrapper(), table.get());
    return std::unique_ptr<FtraceController::FtraceInstanceState>(
        new FtraceController::FtraceInstanceState(
            std::move(tracefs), std::move(table), std::move(muxer)));
  }

 private:
  TestFtraceController(const TestFtraceController&) = delete;
  TestFtraceController& operator=(const TestFtraceController&) = delete;

  std::unique_ptr<MockTaskRunner> runner_;
  FakeTracefs* primary_tracefs_;
  std::map<std::string, std::shared_ptr<FakeTracefs::Files>>
      pending_instance_files_;
};

namespace {

std::unique_ptr<TestFtraceController> CreateTestController(
    std::shared_ptr<FakeTracefs::Files> files = CreateTracefsFiles()) {
  std::unique_ptr<MockTaskRunner> runner =
      std::unique_ptr<MockTaskRunner>(new NiceMock<MockTaskRunner>());
  auto tracefs = std::make_unique<FakeTracefs>("/root/", std::move(files));
  auto atrace_wrapper = std::make_unique<NiceMock<MockAtraceWrapper>>();
  auto table = FakeTable(tracefs.get());
  auto muxer = FakeMuxer(tracefs.get(), atrace_wrapper.get(), table.get());

  FakeTracefs* raw_tracefs = tracefs.get();
  return std::unique_ptr<TestFtraceController>(new TestFtraceController(
      std::move(tracefs), std::move(table), std::move(atrace_wrapper),
      std::move(muxer), std::move(runner), raw_tracefs));
}

}  // namespace

TEST(FtraceControllerTest, NonExistentEventsDontCrash) {
  auto controller = CreateTestController();

  FtraceConfig config = CreateFtraceConfig({"not_an_event"});
  EXPECT_TRUE(controller->AddFakeDataSource(config));
}

TEST(FtraceControllerTest, RejectsBadEventNames) {
  auto controller = CreateTestController();

  FtraceConfig config = CreateFtraceConfig({"../try/to/escape"});
  EXPECT_FALSE(controller->AddFakeDataSource(config));
  config = CreateFtraceConfig({"/event"});
  EXPECT_FALSE(controller->AddFakeDataSource(config));
  config = CreateFtraceConfig({"event/"});
  EXPECT_FALSE(controller->AddFakeDataSource(config));
}

TEST(FtraceControllerTest, OneSink) {
  auto controller = CreateTestController();
  std::shared_ptr<FakeTracefs::Files> files = controller->tracefs()->files();
  files->SetFile("trace", "data");

  // Adding the data source sets up tracefs and enables the event, but doesn't
  // start tracing or post read tasks yet.
  EXPECT_CALL(*controller->runner(), PostDelayedTask(_, _)).Times(0);
  auto data_source =
      controller->AddFakeDataSource(CreateFtraceConfig({"group/foo"}));
  ASSERT_TRUE(data_source);
  Mock::VerifyAndClearExpectations(controller->runner());
  EXPECT_THAT(TakeWrites(files.get()),
              UnorderedElementsAre(
                  "write tracing_on 0", "write events/enable 0", "clear trace",
                  "write trace_clock boot", StartsWith("write buffer_size_kb "),
                  "write events/group/foo/enable 1"));
  EXPECT_EQ(files->GetFile("tracing_on"), "0");
  EXPECT_EQ(files->GetFile("trace"), "");
  EXPECT_EQ(files->GetFile("events/group/foo/enable"), "1");

  // Starting the data source starts tracing and posts a single recurring read
  // task.
  EXPECT_CALL(*controller->runner(), PostDelayedTask(_, _)).Times(1);
  ASSERT_TRUE(controller->StartDataSource(data_source.get()));
  Mock::VerifyAndClearExpectations(controller->runner());
  EXPECT_THAT(TakeWrites(files.get()), ElementsAre("write tracing_on 1"));

  // Removing the data source clears the state, and restores tracing_on to its
  // initial value.
  files->SetFile("trace", "data");
  data_source.reset();
  EXPECT_THAT(TakeWrites(files.get()),
              UnorderedElementsAre("write events/group/foo/enable 0",
                                   "write tracing_on 0",
                                   "write buffer_size_kb " + PageSizeKb(),
                                   "write events/enable 0", "clear trace",
                                   "write tracing_on 0"));
  EXPECT_EQ(files->GetFile("events/group/foo/enable"), "0");
  EXPECT_EQ(files->GetFile("trace"), "");
  EXPECT_EQ(files->GetFile("buffer_size_kb"), PageSizeKb());
  EXPECT_EQ(files->GetFile("tracing_on"), "0");
}

TEST(FtraceControllerTest, MultipleSinks) {
  auto controller = CreateTestController();
  std::shared_ptr<FakeTracefs::Files> files = controller->tracefs()->files();

  FtraceConfig configA = CreateFtraceConfig({"group/foo"});
  FtraceConfig configB = CreateFtraceConfig({"group/foo", "group/bar"});

  // No read tasks are posted when adding the data sources.
  EXPECT_CALL(*controller->runner(), PostDelayedTask(_, _)).Times(0);
  auto data_sourceA = controller->AddFakeDataSource(configA);
  EXPECT_THAT(TakeWrites(files.get()),
              UnorderedElementsAre(
                  "write tracing_on 0", "write events/enable 0", "clear trace",
                  "write trace_clock boot", StartsWith("write buffer_size_kb "),
                  "write events/group/foo/enable 1"));
  auto data_sourceB = controller->AddFakeDataSource(configB);
  EXPECT_THAT(TakeWrites(files.get()),
              ElementsAre("write events/group/bar/enable 1"));
  Mock::VerifyAndClearExpectations(controller->runner());

  // A single recurring read task is posted when starting the data sources.
  EXPECT_CALL(*controller->runner(), PostDelayedTask(_, _)).Times(1);
  ASSERT_TRUE(controller->StartDataSource(data_sourceA.get()));
  ASSERT_TRUE(controller->StartDataSource(data_sourceB.get()));
  Mock::VerifyAndClearExpectations(controller->runner());
  EXPECT_THAT(TakeWrites(files.get()), ElementsAre("write tracing_on 1"));

  // Removing one of the data sources doesn't change anything.
  data_sourceA.reset();
  EXPECT_THAT(TakeWrites(files.get()), IsEmpty());
  EXPECT_EQ(files->GetFile("tracing_on"), "1");

  // Removing the last data source clears the state.
  data_sourceB.reset();
  EXPECT_THAT(
      TakeWrites(files.get()),
      UnorderedElementsAre(
          "write events/group/foo/enable 0", "write events/group/bar/enable 0",
          "write tracing_on 0", "write buffer_size_kb " + PageSizeKb(),
          "write events/enable 0", "clear trace", "write tracing_on 0"));
  EXPECT_EQ(files->GetFile("tracing_on"), "0");
}

TEST(FtraceControllerTest, ControllerMayDieFirst) {
  // The files outlive the controller, which owns the FakeTracefs.
  std::shared_ptr<FakeTracefs::Files> files = CreateTracefsFiles();
  auto controller = CreateTestController(files);

  auto data_source =
      controller->AddFakeDataSource(CreateFtraceConfig({"group/foo"}));
  ASSERT_TRUE(controller->StartDataSource(data_source.get()));
  EXPECT_EQ(files->GetFile("events/group/foo/enable"), "1");
  EXPECT_EQ(files->GetFile("tracing_on"), "1");
  files->TakeWrites();

  // Destroying the controller clears the state.
  controller.reset();
  EXPECT_THAT(TakeWrites(files.get()),
              UnorderedElementsAre("write events/group/foo/enable 0",
                                   "write tracing_on 0",
                                   "write buffer_size_kb " + PageSizeKb(),
                                   "write events/enable 0", "clear trace",
                                   "write tracing_on 0"));
  data_source.reset();
  EXPECT_THAT(TakeWrites(files.get()), IsEmpty());
}

TEST(FtraceControllerTest, BufferSize) {
  auto controller = CreateTestController();
  FakeTracefs* tracefs = controller->tracefs();

  {
    // No buffer size -> good default (exact value depends on the ram size of
    // the machine running this test).
    FtraceConfig config = CreateFtraceConfig({"group/foo"});
    auto data_source = controller->AddFakeDataSource(config);
    ASSERT_TRUE(controller->StartDataSource(data_source.get()));
    EXPECT_THAT(tracefs->GetFile("buffer_size_kb"),
                testing::AnyOf("2048", "8192"));
  }
  // Every time a fake data source is destroyed, the controller will reset the
  // buffer size to a single page.
  EXPECT_EQ(tracefs->GetFile("buffer_size_kb"), PageSizeKb());

  {
    // Your size ends up with less than 1 page per cpu -> 1 page.
    FtraceConfig config = CreateFtraceConfig({"group/foo"});
    config.set_buffer_size_kb(1);
    auto data_source = controller->AddFakeDataSource(config);
    ASSERT_TRUE(controller->StartDataSource(data_source.get()));
    EXPECT_EQ(tracefs->GetFile("buffer_size_kb"), PageSizeKb());
  }

  {
    // You picked a good size -> your size rounded to nearest page.
    FtraceConfig config = CreateFtraceConfig({"group/foo"});
    config.set_buffer_size_kb(65);
    auto data_source = controller->AddFakeDataSource(config);
    ASSERT_TRUE(controller->StartDataSource(data_source.get()));
    EXPECT_EQ(tracefs->GetFile("buffer_size_kb"), "64");
  }

  {
    // You picked a good size -> your size rounded to nearest page.
    FtraceConfig config = CreateFtraceConfig({"group/foo"});
    tracefs->SetNumberOfCpus(2, 2);
    config.set_buffer_size_kb(65);
    auto data_source = controller->AddFakeDataSource(config);
    ASSERT_TRUE(controller->StartDataSource(data_source.get()));
    EXPECT_EQ(tracefs->GetFile("buffer_size_kb"), "64");
  }

  {
    // buffer_size_lower_bound -> default size no less than given.
    FtraceConfig config = CreateFtraceConfig({"group/foo"});
    config.set_buffer_size_kb(4096);
    config.set_buffer_size_lower_bound(true);
    auto data_source = controller->AddFakeDataSource(config);
    ASSERT_TRUE(controller->StartDataSource(data_source.get()));
    EXPECT_THAT(tracefs->GetFile("buffer_size_kb"),
                testing::AnyOf("4096", "8192"));
  }
}

TEST(FtraceControllerTest, PeriodicDrainConfig) {
  auto controller = CreateTestController();

  {
    // No period -> good default.
    FtraceConfig config = CreateFtraceConfig({"group/foo"});
    auto data_source = controller->AddFakeDataSource(config);
    controller->StartDataSource(data_source.get());
    EXPECT_EQ(100u, controller->tick_period_ms());
  }

  {
    // Pick a tiny value -> good default.
    FtraceConfig config = CreateFtraceConfig({"group/foo"});
    config.set_drain_period_ms(0);
    auto data_source = controller->AddFakeDataSource(config);
    controller->StartDataSource(data_source.get());
    EXPECT_EQ(100u, controller->tick_period_ms());
  }

  {
    // Pick a huge value -> good default.
    FtraceConfig config = CreateFtraceConfig({"group/foo"});
    config.set_drain_period_ms(1000 * 60 * 60);
    auto data_source = controller->AddFakeDataSource(config);
    controller->StartDataSource(data_source.get());
    EXPECT_EQ(100u, controller->tick_period_ms());
  }

  {
    // Pick a reasonable value -> get that value.
    FtraceConfig config = CreateFtraceConfig({"group/foo"});
    config.set_drain_period_ms(200);
    auto data_source = controller->AddFakeDataSource(config);
    controller->StartDataSource(data_source.get());
    EXPECT_EQ(200u, controller->tick_period_ms());
  }
}

TEST(FtraceMetadataTest, Clear) {
  FtraceMetadata metadata;
  metadata.pids.insert(2);
  metadata.Clear();
  EXPECT_THAT(metadata.pids, IsEmpty());
}

TEST(FtraceMetadataTest, AddPid) {
  FtraceMetadata metadata;
  metadata.AddPid(1);
  metadata.AddPid(2);
  metadata.AddPid(2);
  metadata.AddPid(3);
  EXPECT_THAT(metadata.pids, ElementsAre(1, 2, 3));
}

TEST(FtraceStatsTest, Write) {
  FtraceStats stats{};
  FtraceCpuStats cpu_stats{};
  cpu_stats.cpu = 0;
  cpu_stats.entries = 1;
  cpu_stats.overrun = 2;
  stats.cpu_stats.push_back(cpu_stats);

  std::unique_ptr<TraceWriterForTesting> writer =
      std::unique_ptr<TraceWriterForTesting>(new TraceWriterForTesting());
  {
    auto packet = writer->NewTracePacket();
    auto* out = packet->set_ftrace_stats();
    stats.Write(out);
  }

  protos::gen::TracePacket result_packet = writer->GetOnlyTracePacket();
  auto result = result_packet.ftrace_stats().cpu_stats()[0];
  EXPECT_EQ(result.cpu(), 0u);
  EXPECT_EQ(result.entries(), 1u);
  EXPECT_EQ(result.overrun(), 2u);
  auto kprobe_stats = result_packet.ftrace_stats().kprobe_stats();
  EXPECT_EQ(kprobe_stats.hits(), 0u);
  EXPECT_EQ(kprobe_stats.misses(), 0u);
}

TEST(FtraceStatsTest, WriteKprobeStats) {
  FtraceStats stats{};
  FtraceKprobeStats kprobe_stats{};
  kprobe_stats.hits = 1;
  kprobe_stats.misses = 2;
  stats.kprobe_stats = kprobe_stats;

  std::unique_ptr<TraceWriterForTesting> writer =
      std::make_unique<TraceWriterForTesting>();
  {
    auto packet = writer->NewTracePacket();
    auto* out = packet->set_ftrace_stats();
    stats.Write(out);
  }

  protos::gen::TracePacket result_packet = writer->GetOnlyTracePacket();
  auto result = result_packet.ftrace_stats();
  EXPECT_EQ(result.kprobe_stats().hits(), 1u);
  EXPECT_EQ(result.kprobe_stats().misses(), 2u);
}

TEST(FtraceStatsTest, KprobeProfileParseEmpty) {
  std::string text;

  FtraceStats stats{};
  EXPECT_TRUE(DumpKprobeStats(text, &stats));
}

TEST(FtraceStatsTest, KprobeProfileParseEmptyLines) {
  std::string text = R"(

)";

  FtraceStats stats{};
  EXPECT_TRUE(DumpKprobeStats(text, &stats));
}

TEST(FtraceStatsTest, KprobeProfileParseValid) {
  std::string text = R"(  _binder_inner_proc_lock  1   8
  _binder_inner_proc_unlock                        2   9
  _binder_node_inner_unlock                        3  10
  _binder_node_unlock                              4  11
)";

  FtraceStats stats{};
  EXPECT_TRUE(DumpKprobeStats(text, &stats));

  EXPECT_EQ(stats.kprobe_stats.hits, 10u);
  EXPECT_EQ(stats.kprobe_stats.misses, 38u);
}

TEST(FtraceStatsTest, KprobeProfileMissingValuesParseInvalid) {
  std::string text = R"(  _binder_inner_proc_lock  1   8
  _binder_inner_proc_unlock                        2
)";

  FtraceStats stats{};
  EXPECT_FALSE(DumpKprobeStats(text, &stats));

  EXPECT_EQ(stats.kprobe_stats.hits, 0u);
  EXPECT_EQ(stats.kprobe_stats.misses, 0u);
}

TEST(FtraceControllerTest, OnlySecondaryInstance) {
  auto controller = CreateTestController();
  std::shared_ptr<FakeTracefs::Files> primary = controller->tracefs()->files();
  std::shared_ptr<FakeTracefs::Files> secondary = CreateTracefsFiles();
  controller->PrepareInstanceFiles("secondary", secondary);

  FtraceConfig config = CreateFtraceConfig({"group/foo"});
  config.set_instance_name("secondary");

  // AddDataSource will initialise the tracefs instance, enable the event
  // through the muxer, but not yet enable tracing_on.
  EXPECT_CALL(*controller->runner(), PostDelayedTask(_, _)).Times(0);
  std::unique_ptr<FtraceDataSource> data_source =
      controller->AddFakeDataSource(config);
  ASSERT_NE(nullptr, data_source);
  Mock::VerifyAndClearExpectations(controller->runner());
  EXPECT_EQ(secondary->GetFile("tracing_on"), "0");
  EXPECT_EQ(secondary->GetFile("events/group/foo/enable"), "1");

  // StartDataSource will simply enable the event and post a ReadTick.
  EXPECT_CALL(*controller->runner(), PostDelayedTask(_, _)).Times(1);
  ASSERT_TRUE(controller->StartDataSource(data_source.get()));
  Mock::VerifyAndClearExpectations(controller->runner());
  EXPECT_EQ(secondary->GetFile("tracing_on"), "1");

  // RemoveDataSource will reset the tracefs instance.
  controller->RemoveDataSource(data_source.get());
  EXPECT_EQ(secondary->GetFile("events/group/foo/enable"), "0");
  EXPECT_EQ(secondary->GetFile("buffer_size_kb"), PageSizeKb());

  // Controller forgot about the instance.
  EXPECT_FALSE(controller->InstanceExists("secondary"));

  // The primary instance wasn't touched throughout the entire test.
  EXPECT_THAT(TakeWrites(primary.get()), IsEmpty());
}

TEST(FtraceControllerTest, DefaultAndSecondaryInstance) {
  auto controller = CreateTestController();
  std::shared_ptr<FakeTracefs::Files> primary = controller->tracefs()->files();
  std::shared_ptr<FakeTracefs::Files> secondary = CreateTracefsFiles();
  controller->PrepareInstanceFiles("secondary", secondary);

  FtraceConfig primary_cfg = CreateFtraceConfig({"group/foo"});
  FtraceConfig secondary_cfg = CreateFtraceConfig({"group/bar"});
  secondary_cfg.set_instance_name("secondary");

  // AddDataSource will initialise the tracefs instances, enable the events
  // through the muxers, but not yet enable tracing_on.
  EXPECT_CALL(*controller->runner(), PostDelayedTask(_, _)).Times(0);
  std::unique_ptr<FtraceDataSource> primary_ds =
      controller->AddFakeDataSource(primary_cfg);
  std::unique_ptr<FtraceDataSource> secondary_ds =
      controller->AddFakeDataSource(secondary_cfg);
  ASSERT_NE(nullptr, primary_ds);
  ASSERT_NE(nullptr, secondary_ds);
  ASSERT_NE(primary_ds->config_id(), secondary_ds->config_id());
  Mock::VerifyAndClearExpectations(controller->runner());
  EXPECT_EQ(primary->GetFile("tracing_on"), "0");
  EXPECT_EQ(primary->GetFile("events/group/foo/enable"), "1");
  EXPECT_EQ(primary->GetFile("events/group/bar/enable"), "0");
  EXPECT_EQ(secondary->GetFile("tracing_on"), "0");
  EXPECT_EQ(secondary->GetFile("events/group/foo/enable"), "0");
  EXPECT_EQ(secondary->GetFile("events/group/bar/enable"), "1");

  // StartDataSource will simply enable the events and post two ReadTicks (one
  // per instance having the first data source activated), with the first tick
  // becoming obsolete.
  EXPECT_CALL(*controller->runner(), PostDelayedTask(_, _)).Times(2);
  ASSERT_TRUE(controller->StartDataSource(primary_ds.get()));
  ASSERT_TRUE(controller->StartDataSource(secondary_ds.get()));
  Mock::VerifyAndClearExpectations(controller->runner());
  EXPECT_EQ(primary->GetFile("tracing_on"), "1");
  EXPECT_EQ(secondary->GetFile("tracing_on"), "1");

  // RemoveDataSource will reset the tracefs instances.
  controller->RemoveDataSource(primary_ds.get());
  controller->RemoveDataSource(secondary_ds.get());
  EXPECT_EQ(primary->GetFile("events/group/foo/enable"), "0");
  EXPECT_EQ(secondary->GetFile("events/group/bar/enable"), "0");

  // Controller forgot about the secondary instance.
  EXPECT_FALSE(controller->InstanceExists("secondary"));
}

TEST(FtraceControllerTest, TracefsInstanceFilepaths) {
  std::optional<std::string> path;
  path = FtraceController::AbsolutePathForInstance("/root/", "test");
  EXPECT_EQ(*path, "/root/instances/test/");

  // named directory should stay under instances/
  path = FtraceController::AbsolutePathForInstance("/root/", "test/test");
  EXPECT_FALSE(path.has_value());
  path = FtraceController::AbsolutePathForInstance("/root/", "..");
  EXPECT_FALSE(path.has_value());

  // special-cased pkvm path
  path = FtraceController::AbsolutePathForInstance("/root/", "hyp");
  EXPECT_EQ(*path, "/root/hyp/");
}

TEST(FtraceControllerTest, PollSupportedOnKernelVersion) {
  auto test = [](auto s) {
    return FtraceController::PollSupportedOnKernelVersion(s);
  };
  // Linux 6.9 or above are ok
  EXPECT_TRUE(test("6.9.13-1-amd64"));
  EXPECT_TRUE(test("6.9.0-1-amd64"));
  EXPECT_TRUE(test("6.9.25-android14-11-g"));
  // before 6.9
  EXPECT_FALSE(test("5.15.200-1-amd"));

  // Android: check allowlisted GKI versions

  // sublevel matters:
  EXPECT_TRUE(test("6.1.87-android14-4-0"));
  EXPECT_FALSE(test("6.1.80-android14-4-0"));
  // sublevel matters:
  EXPECT_TRUE(test("6.6.27-android15-8-suffix"));
  EXPECT_FALSE(test("6.6.26-android15-8-suffix"));
  // android13 instead of android14 (clarification: this is part of the kernel
  // version, and is unrelated to the system image version).
  EXPECT_FALSE(test("6.1.87-android13-4-0"));
}

}  // namespace perfetto
