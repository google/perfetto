/*
 * Copyright (C) 2018 The Android Open Source Project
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

#include "src/traced/probes/ftrace/ftrace_config_muxer.h"

#include <memory>

#include "perfetto/ext/base/utils.h"
#include "protos/perfetto/trace/ftrace/ftrace_event.pbzero.h"
#include "src/traced/probes/ftrace/atrace_wrapper.h"
#include "src/traced/probes/ftrace/compact_sched.h"
#include "src/traced/probes/ftrace/ftrace_stats.h"
#include "src/traced/probes/ftrace/predefined_tracepoints.h"
#include "src/traced/probes/ftrace/proto_translation_table.h"
#include "src/traced/probes/ftrace/test/fake_tracefs.h"
#include "src/traced/probes/ftrace/tracefs.h"
#include "test/gtest_and_gmock.h"

using testing::_;
using testing::AnyNumber;
using testing::Contains;
using testing::ElementsAre;
using testing::ElementsAreArray;
using testing::IsEmpty;
using testing::NiceMock;
using testing::Not;
using testing::Return;
using testing::StartsWith;
using testing::UnorderedElementsAre;
using testing::UnorderedElementsAreArray;

namespace perfetto {
namespace {

constexpr int kFakeSchedSwitchEventId = 1;
constexpr int kFakeSchedWakeupEventId = 10;
constexpr int kCgroupMkdirEventId = 12;
constexpr int kFakePrintEventId = 20;
constexpr int kSysEnterId = 329;

struct FakeSyscallTable {
  static constexpr char names[] =
      "sys_open\0"
      "sys_read\0"
      "sys_uretprobe\0"
      "sys_uprobe\0";
  static constexpr SyscallTable::OffT offsets[]{0, 9, 18, 32};
};

std::string PageSizeKb() {
  return std::to_string(base::GetSysPageSize() / 1024);
}

FtraceConfig CreateFtraceConfig(const std::set<std::string>& names) {
  FtraceConfig config;
  for (const std::string& name : names)
    *config.add_ftrace_events() = name;
  return config;
}

class MockAtraceWrapper : public AtraceWrapper {
 public:
  MOCK_METHOD(bool, RunAtrace, (const std::vector<std::string>&, std::string*));
  MOCK_METHOD(bool, SupportsUserspaceOnly, ());
  MOCK_METHOD(bool, SupportsPreferSdk, ());
};

TEST(ComputeCpuBufferSizeInPagesTest, DifferentCases) {
  constexpr auto test = ComputeCpuBufferSizeInPages;
  auto KbToPages = [](uint64_t kb) {
    return kb * 1024 / base::GetSysPageSize();
  };
  int64_t kNoRamInfo = 0;
  bool kExactSize = false;
  bool kLowerBoundSize = true;
  int64_t kLowRamPages =
      static_cast<int64_t>(KbToPages(3 * (1ULL << 20) + 512 * (1ULL << 10)));
  int64_t kHighRamPages =
      static_cast<int64_t>(KbToPages(7 * (1ULL << 20) + 512 * (1ULL << 10)));

  // No buffer size given: good default.
  EXPECT_EQ(test(0, kExactSize, kNoRamInfo), KbToPages(2048));
  // Default depends on device ram size.
  EXPECT_EQ(test(0, kExactSize, kLowRamPages), KbToPages(2048));
  EXPECT_EQ(test(0, kExactSize, kHighRamPages), KbToPages(8192));

  // buffer_size_lower_bound lets us choose a higher default than given.
  // default > requested:
  EXPECT_EQ(test(4096, kExactSize, kHighRamPages), KbToPages(4096));
  EXPECT_EQ(test(4096, kLowerBoundSize, kHighRamPages), KbToPages(8192));
  // requested > default:
  EXPECT_EQ(test(4096, kExactSize, kLowRamPages), KbToPages(4096));
  EXPECT_EQ(test(4096, kLowerBoundSize, kLowRamPages), KbToPages(4096));
  // requested > default:
  EXPECT_EQ(test(16384, kExactSize, kHighRamPages), KbToPages(16384));
  EXPECT_EQ(test(16384, kLowerBoundSize, kHighRamPages), KbToPages(16384));

  // Your size ends up with less than 1 page per cpu -> 1 page.
  EXPECT_EQ(test(3, kExactSize, kNoRamInfo), 1u);
  // You picked a good size -> your size rounded to nearest page.
  EXPECT_EQ(test(42, kExactSize, kNoRamInfo), KbToPages(42));

  // Sysconf returning an error is ok.
  EXPECT_EQ(test(0, kExactSize, -1), KbToPages(2048));
  EXPECT_EQ(test(4096, kExactSize, -1), KbToPages(4096));
}

// Base fixture that provides some dependencies but doesn't construct a
// FtraceConfigMuxer.
class FtraceConfigMuxerTest : public ::testing::Test {
 protected:
  FtraceConfigMuxerTest() {
    ON_CALL(atrace_wrapper_, RunAtrace).WillByDefault(Return(true));
    ON_CALL(atrace_wrapper_, SupportsUserspaceOnly).WillByDefault(Return(true));
    ON_CALL(atrace_wrapper_, SupportsPreferSdk).WillByDefault(Return(true));
  }

  SyscallTable GetSyscallTable() {
    return SyscallTable::Load<FakeSyscallTable>();
  }

  std::map<std::string, base::FlatSet<GroupAndName>>
  GetAccessiblePredefinedTracePoints(const ProtoTranslationTable* table) {
    return predefined_tracepoints::GetAccessiblePredefinedTracePoints(
        table, &tracefs_);
  }

  // Also creates the tracefs files of the table's events.
  std::unique_ptr<ProtoTranslationTable> CreateFakeTable(
      CompactSchedEventFormat compact_format =
          InvalidCompactSchedEventFormatForTesting()) {
    std::vector<Field> common_fields;
    std::vector<Event> events;
    {
      Event event = {};
      event.name = "sched_switch";
      event.group = "sched";
      event.ftrace_event_id = kFakeSchedSwitchEventId;
      events.push_back(event);
    }

    {
      Event event = {};
      event.name = "sched_wakeup";
      event.group = "sched";
      event.ftrace_event_id = kFakeSchedWakeupEventId;
      events.push_back(event);
    }

    {
      Event event = {};
      event.name = "sched_new";
      event.group = "sched";
      event.ftrace_event_id = 11;
      events.push_back(event);
    }

    {
      Event event = {};
      event.name = "cgroup_mkdir";
      event.group = "cgroup";
      event.ftrace_event_id = kCgroupMkdirEventId;
      events.push_back(event);
    }

    {
      Event event = {};
      event.name = "mm_vmscan_direct_reclaim_begin";
      event.group = "vmscan";
      event.ftrace_event_id = 13;
      events.push_back(event);
    }

    {
      Event event = {};
      event.name = "lowmemory_kill";
      event.group = "lowmemorykiller";
      event.ftrace_event_id = 14;
      events.push_back(event);
    }

    {
      Event event = {};
      event.name = "print";
      event.group = "ftrace";
      event.ftrace_event_id = kFakePrintEventId;
      events.push_back(event);
    }

    {
      Event event = {};
      event.name = "sys_enter";
      event.group = "raw_syscalls";
      event.ftrace_event_id = kSysEnterId;
      events.push_back(event);
    }

    for (const Event& event : events)
      tracefs_.AddEvent(event.group, event.name);
    // Not in the table, but in the "sched" atrace category.
    tracefs_.AddEvent("sched", "sched_cpu_hotplug");
    tracefs_.SetFile("events/raw_syscalls/sys_enter/filter", "");
    tracefs_.SetFile("events/raw_syscalls/sys_exit/filter", "");

    return std::unique_ptr<ProtoTranslationTable>(new ProtoTranslationTable(
        &tracefs_, events, std::move(common_fields),
        ProtoTranslationTable::DefaultPageHeaderSpecForTesting(),
        compact_format, PrintkMap()));
  }

  FakeTracefs tracefs_;
  NiceMock<MockAtraceWrapper> atrace_wrapper_;
};

TEST_F(FtraceConfigMuxerTest, SecondaryInstanceDoNotSupportAtrace) {
  auto fake_table = CreateFakeTable();
  FtraceConfigMuxer model(
      &tracefs_, &atrace_wrapper_, fake_table.get(), GetSyscallTable(),
      GetAccessiblePredefinedTracePoints(fake_table.get()), {},
      /* secondary_instance= */ true);

  FtraceConfig config = CreateFtraceConfig({"sched/sched_switch"});
  *config.add_atrace_categories() = "sched";

  ASSERT_FALSE(model.SetupConfig(/* id= */ 73, config));
}

TEST_F(FtraceConfigMuxerTest, CompactSchedConfig) {
  // Set scheduling event format as validated. The pre-parsed format itself
  // doesn't need to be sensible, as the tests won't use it.
  auto format_with_id = CompactSchedSwitchFormat{};
  format_with_id.event_id = kFakeSchedSwitchEventId;
  auto valid_compact_format = CompactSchedEventFormat{
      /*format_valid=*/true, format_with_id, CompactSchedWakingFormat{}};

  std::unique_ptr<ProtoTranslationTable> table =
      CreateFakeTable(valid_compact_format);
  FtraceConfigMuxer muxer(&tracefs_, &atrace_wrapper_, table.get(),
                          GetSyscallTable(),
                          GetAccessiblePredefinedTracePoints(table.get()), {});

  {
    // Explicitly enabled.
    FtraceConfig cfg = CreateFtraceConfig({"sched/sched_switch"});
    cfg.mutable_compact_sched()->set_enabled(true);

    FtraceConfigId id = 42;
    ASSERT_TRUE(muxer.SetupConfig(id, cfg));
    const FtraceDataSourceConfig* ds_config = muxer.GetDataSourceConfig(id);
    ASSERT_TRUE(ds_config);
    EXPECT_THAT(ds_config->event_filter.GetEnabledEvents(),
                Contains(kFakeSchedSwitchEventId));
    EXPECT_TRUE(ds_config->compact_sched.enabled);
  }
  {
    // Implicitly enabled (default).
    FtraceConfig cfg = CreateFtraceConfig({"sched/sched_switch"});

    FtraceConfigId id = 43;
    ASSERT_TRUE(muxer.SetupConfig(id, cfg));
    const FtraceDataSourceConfig* ds_config = muxer.GetDataSourceConfig(id);
    ASSERT_TRUE(ds_config);
    EXPECT_THAT(ds_config->event_filter.GetEnabledEvents(),
                Contains(kFakeSchedSwitchEventId));
    EXPECT_TRUE(ds_config->compact_sched.enabled);
  }
  {
    // Explicitly disabled.
    FtraceConfig cfg = CreateFtraceConfig({"sched/sched_switch"});
    cfg.mutable_compact_sched()->set_enabled(false);

    FtraceConfigId id = 44;
    ASSERT_TRUE(muxer.SetupConfig(id, cfg));
    const FtraceDataSourceConfig* ds_config = muxer.GetDataSourceConfig(id);
    ASSERT_TRUE(ds_config);
    EXPECT_THAT(ds_config->event_filter.GetEnabledEvents(),
                Contains(kFakeSchedSwitchEventId));
    EXPECT_FALSE(ds_config->compact_sched.enabled);
  }
  {
    // Disabled if not recording sched_switch.
    FtraceConfig cfg = CreateFtraceConfig({});

    FtraceConfigId id = 45;
    ASSERT_TRUE(muxer.SetupConfig(id, cfg));
    const FtraceDataSourceConfig* ds_config = muxer.GetDataSourceConfig(id);
    ASSERT_TRUE(ds_config);
    EXPECT_THAT(ds_config->event_filter.GetEnabledEvents(),
                Not(Contains(kFakeSchedSwitchEventId)));
    EXPECT_FALSE(ds_config->compact_sched.enabled);
  }
}

TEST_F(FtraceConfigMuxerTest, AtraceAddedEvents) {
  // Extra event to enable due to predefined events in legacy atrace.
  std::map<std::string, base::FlatSet<GroupAndName>> predefined_events = {
      {"gfx", {GroupAndName("sched", "sched_wakeup")}}};

  // Extra event to enable due to optional vendor mapping.
  std::map<std::string, std::vector<GroupAndName>> vendor_events = {
      {"gfx", {GroupAndName("sched", "sched_switch")}}};

  auto fake_table = CreateFakeTable();
  FtraceConfigMuxer muxer(&tracefs_, &atrace_wrapper_, fake_table.get(),
                          GetSyscallTable(), predefined_events, vendor_events);

  // Case 1: both predefined and vendor events enabled when the category is
  // enabled.
  {
    FtraceConfig cfg;
    *cfg.add_atrace_categories() = "gfx";

    // Userspace atrace enabled (the --only_userspace flag is always set,
    // as we only use that binary to set up the userspace tracing).
    EXPECT_CALL(atrace_wrapper_,
                RunAtrace(ElementsAreArray({"atrace", "--async_start",
                                            "--only_userspace", "gfx"}),
                          _))
        .WillOnce(Return(true));

    FtraceConfigId id = 42;
    ASSERT_TRUE(muxer.SetupConfig(id, cfg));

    // Expected: print (for userspace tracing) + the additional events.
    const FtraceDataSourceConfig* ds_config = muxer.GetDataSourceConfig(id);
    ASSERT_TRUE(ds_config);
    EXPECT_THAT(ds_config->event_filter.GetEnabledEvents(),
                UnorderedElementsAre(kFakePrintEventId, kFakeSchedSwitchEventId,
                                     kFakeSchedWakeupEventId));

    // Cleanup (muxer under test is stateful).
    EXPECT_CALL(atrace_wrapper_,
                RunAtrace(ElementsAreArray(
                              {"atrace", "--async_stop", "--only_userspace"}),
                          _))
        .WillOnce(Return(true));
    ASSERT_TRUE(muxer.RemoveConfig(id));

    testing::Mock::VerifyAndClearExpectations(&atrace_wrapper_);
  }

  // Case 2: "atrace_userspace_only" suppresses the additional events.
  {
    FtraceConfig cfg;
    *cfg.add_atrace_categories() = "gfx";
    cfg.set_atrace_userspace_only(true);

    // Userspace atrace enabled.
    EXPECT_CALL(atrace_wrapper_,
                RunAtrace(ElementsAreArray({"atrace", "--async_start",
                                            "--only_userspace", "gfx"}),
                          _))
        .WillOnce(Return(true));

    FtraceConfigId id = 43;
    ASSERT_TRUE(muxer.SetupConfig(id, cfg));

    // Expected: only print.
    const FtraceDataSourceConfig* ds_config = muxer.GetDataSourceConfig(id);
    ASSERT_TRUE(ds_config);
    EXPECT_THAT(ds_config->event_filter.GetEnabledEvents(),
                UnorderedElementsAre(kFakePrintEventId));

    // Cleanup (muxer under test is stateful).
    EXPECT_CALL(atrace_wrapper_,
                RunAtrace(ElementsAreArray(
                              {"atrace", "--async_stop", "--only_userspace"}),
                          _))
        .WillOnce(Return(true));
    ASSERT_TRUE(muxer.RemoveConfig(id));

    testing::Mock::VerifyAndClearExpectations(&atrace_wrapper_);
  }
}

// Fixture that constructs a FtraceConfigMuxer with a fake
// ProtoTranslationTable.
class FtraceConfigMuxerFakeTableTest : public FtraceConfigMuxerTest {
 protected:
  void SetUp() override {
    // Ignore the writes from constructing the muxer.
    tracefs_.TakeWrites();
  }

  std::unique_ptr<ProtoTranslationTable> table_ = CreateFakeTable();
  FtraceConfigMuxer model_ =
      FtraceConfigMuxer(&tracefs_,
                        &atrace_wrapper_,
                        table_.get(),
                        GetSyscallTable(),
                        GetAccessiblePredefinedTracePoints(table_.get()),
                        {});
};

TEST_F(FtraceConfigMuxerFakeTableTest, GenericSyscallFiltering) {
  FtraceConfig config = CreateFtraceConfig({"raw_syscalls/sys_enter"});
  *config.add_syscall_events() = "sys_open";
  *config.add_syscall_events() = "sys_read";

  FtraceConfigId id = 37;
  ASSERT_TRUE(model_.SetupConfig(id, config));
  ASSERT_TRUE(model_.ActivateConfig(id));

  const std::set<size_t>& filter = model_.GetSyscallFilterForTesting();
  ASSERT_THAT(filter, UnorderedElementsAre(0, 1));
  EXPECT_EQ(tracefs_.GetFile("events/raw_syscalls/sys_enter/filter"),
            "id == 0 || id == 1");
  EXPECT_EQ(tracefs_.GetFile("events/raw_syscalls/sys_exit/filter"),
            "id == 0 || id == 1");
}

TEST_F(FtraceConfigMuxerFakeTableTest, UnknownSyscallFilter) {
  FtraceConfig config = CreateFtraceConfig({"raw_syscalls/sys_enter"});
  config.add_syscall_events("sys_open");
  config.add_syscall_events("sys_not_a_call");

  // Unknown syscall is ignored.
  ASSERT_TRUE(model_.SetupConfig(/*id = */ 73, config));
  ASSERT_THAT(model_.GetSyscallFilterForTesting(), UnorderedElementsAre(0));
  EXPECT_EQ(tracefs_.GetFile("events/raw_syscalls/sys_enter/filter"),
            "id == 0");
}

TEST_F(FtraceConfigMuxerFakeTableTest, AllSyscallsLeaveOutTheTrampolines) {
  FtraceConfig config = CreateFtraceConfig({"raw_syscalls/sys_enter"});

  FtraceConfigId id = 38;
  ASSERT_TRUE(model_.SetupConfig(id, config));
  ASSERT_TRUE(model_.ActivateConfig(id));
  ASSERT_THAT(model_.GetSyscallFilterForTesting(), UnorderedElementsAre());
  // Every call but the two the kernel's trampolines make, whose exits
  // carry no number.
  EXPECT_EQ(tracefs_.GetFile("events/raw_syscalls/sys_enter/filter"),
            "id != 2 && id != 3");
  EXPECT_EQ(tracefs_.GetFile("events/raw_syscalls/sys_exit/filter"),
            "id != -1");

  // Cleared once nothing traces syscalls.
  ASSERT_TRUE(model_.RemoveConfig(id));
  EXPECT_EQ(tracefs_.GetFile("events/raw_syscalls/sys_enter/filter"), "0");
  EXPECT_EQ(tracefs_.GetFile("events/raw_syscalls/sys_exit/filter"), "0");
}

TEST_F(FtraceConfigMuxerFakeTableTest, SyscallFilterMuxing) {
  FtraceConfig empty_config = CreateFtraceConfig({});

  FtraceConfig syscall_config = empty_config;
  syscall_config.add_ftrace_events("raw_syscalls/sys_enter");

  FtraceConfig syscall_open_config = syscall_config;
  syscall_open_config.add_syscall_events("sys_open");

  FtraceConfig syscall_read_config = syscall_config;
  syscall_read_config.add_syscall_events("sys_read");

  // Expect no filter for non-syscall config.
  ASSERT_TRUE(model_.SetupConfig(/* id= */ 179239, empty_config));
  ASSERT_THAT(model_.GetSyscallFilterForTesting(), UnorderedElementsAre());

  // Expect no filter for syscall config with no specified events.
  FtraceConfigId syscall_id = 73;
  ASSERT_TRUE(model_.SetupConfig(syscall_id, syscall_config));
  ASSERT_THAT(model_.GetSyscallFilterForTesting(), UnorderedElementsAre());

  // Still expect no filter to satisfy this and the above.
  FtraceConfigId syscall_open_id = 101;
  ASSERT_TRUE(model_.SetupConfig(syscall_open_id, syscall_open_config));
  ASSERT_THAT(model_.GetSyscallFilterForTesting(), UnorderedElementsAre());

  // After removing the generic syscall trace, only the one with filter is left.
  ASSERT_TRUE(model_.RemoveConfig(syscall_id));
  ASSERT_THAT(model_.GetSyscallFilterForTesting(), UnorderedElementsAre(0));

  // With sys_read and sys_open traced separately, filter includes both.
  FtraceConfigId syscall_read_id = 57;
  ASSERT_TRUE(model_.SetupConfig(syscall_read_id, syscall_read_config));
  ASSERT_THAT(model_.GetSyscallFilterForTesting(), UnorderedElementsAre(0, 1));

  // After removing configs with filters, filter is reset to empty.
  ASSERT_TRUE(model_.RemoveConfig(syscall_open_id));
  ASSERT_TRUE(model_.RemoveConfig(syscall_read_id));
  ASSERT_THAT(model_.GetSyscallFilterForTesting(), UnorderedElementsAre());
}

TEST_F(FtraceConfigMuxerFakeTableTest, TurnFtraceOnOff) {
  tracefs_.SetFile("tracing_on", "1");
  FtraceConfig config = CreateFtraceConfig({"sched_switch", "foo"});

  FtraceConfigId id = 97;
  ASSERT_TRUE(model_.SetupConfig(id, config));
  EXPECT_THAT(tracefs_.TakeWrites(),
              UnorderedElementsAre(
                  "write tracing_on 0", "write events/enable 0", "clear trace",
                  StartsWith("write buffer_size_kb "), "write trace_clock boot",
                  "write events/sched/sched_switch/enable 1"));

  ASSERT_TRUE(model_.ActivateConfig(id));
  EXPECT_THAT(tracefs_.TakeWrites(), ElementsAre("write tracing_on 1"));

  const FtraceDataSourceConfig* ds_config = model_.GetDataSourceConfig(id);
  ASSERT_TRUE(ds_config);
  ASSERT_THAT(ds_config->event_filter.GetEnabledEvents(),
              ElementsAreArray({kFakeSchedSwitchEventId}));

  const EventFilter* central_filter = model_.GetCentralEventFilterForTesting();
  ASSERT_THAT(central_filter->GetEnabledEvents(),
              ElementsAreArray({kFakeSchedSwitchEventId}));

  ASSERT_TRUE(model_.RemoveConfig(id));
  EXPECT_THAT(
      tracefs_.TakeWrites(),
      UnorderedElementsAre(
          "write events/sched/sched_switch/enable 0", "write tracing_on 0",
          "write buffer_size_kb " + PageSizeKb(), "write buffer_percent 50",
          "write events/enable 0", "clear trace", "write tracing_on 1"));
  EXPECT_EQ(tracefs_.GetFile("tracing_on"), "1");
}

TEST_F(FtraceConfigMuxerFakeTableTest, FtraceIsAlreadyOn) {
  FtraceConfig config = CreateFtraceConfig({"sched/sched_switch"});

  // If someone is using ftrace already don't stomp on what they are doing.
  tracefs_.SetFile("current_tracer", "function");
  ASSERT_FALSE(model_.SetupConfig(/* id= */ 123, config));
  EXPECT_THAT(tracefs_.TakeWrites(), IsEmpty());
}

TEST_F(FtraceConfigMuxerFakeTableTest, Atrace) {
  FtraceConfig config = CreateFtraceConfig({"sched/sched_switch"});
  *config.add_atrace_categories() = "sched";

  EXPECT_CALL(atrace_wrapper_,
              RunAtrace(ElementsAreArray({"atrace", "--async_start",
                                          "--only_userspace", "sched"}),
                        _))
      .WillOnce(Return(true));

  FtraceConfigId id = 57;
  ASSERT_TRUE(model_.SetupConfig(id, config));

  // "ftrace" group events are always enabled, and therefore the "print" event
  // will show up in the per data source event filter (as we want to record it),
  // but not the central filter (as we're not enabling/disabling it).
  const FtraceDataSourceConfig* ds_config = model_.GetDataSourceConfig(id);
  ASSERT_TRUE(ds_config);
  EXPECT_THAT(ds_config->event_filter.GetEnabledEvents(),
              Contains(kFakeSchedSwitchEventId));
  EXPECT_THAT(ds_config->event_filter.GetEnabledEvents(),
              Contains(kFakePrintEventId));

  const EventFilter* central_filter = model_.GetCentralEventFilterForTesting();
  EXPECT_THAT(central_filter->GetEnabledEvents(),
              Contains(kFakeSchedSwitchEventId));

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(
          ElementsAreArray({"atrace", "--async_stop", "--only_userspace"}), _))
      .WillOnce(Return(true));
  ASSERT_TRUE(model_.RemoveConfig(id));
}

TEST_F(FtraceConfigMuxerFakeTableTest, AtraceTwoApps) {
  FtraceConfig config = CreateFtraceConfig({});
  *config.add_atrace_apps() = "com.google.android.gms.persistent";
  *config.add_atrace_apps() = "com.google.android.gms";

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(
          ElementsAreArray(
              {"atrace", "--async_start", "--only_userspace", "-a",
               "com.google.android.gms,com.google.android.gms.persistent"}),
          _))
      .WillOnce(Return(true));

  FtraceConfigId id = 97;
  ASSERT_TRUE(model_.SetupConfig(id, config));

  const FtraceDataSourceConfig* ds_config = model_.GetDataSourceConfig(id);
  ASSERT_TRUE(ds_config);
  ASSERT_THAT(ds_config->event_filter.GetEnabledEvents(),
              Contains(kFakePrintEventId));

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(
          ElementsAreArray({"atrace", "--async_stop", "--only_userspace"}), _))
      .WillOnce(Return(true));
  ASSERT_TRUE(model_.RemoveConfig(id));
}

TEST_F(FtraceConfigMuxerFakeTableTest, AtraceMultipleConfigs) {
  FtraceConfig config_a = CreateFtraceConfig({});
  *config_a.add_atrace_apps() = "app_a";
  *config_a.add_atrace_categories() = "cat_a";

  FtraceConfig config_b = CreateFtraceConfig({});
  *config_b.add_atrace_apps() = "app_b";
  *config_b.add_atrace_categories() = "cat_b";

  FtraceConfig config_c = CreateFtraceConfig({});
  *config_c.add_atrace_apps() = "app_c";
  *config_c.add_atrace_categories() = "cat_c";

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(ElementsAreArray({"atrace", "--async_start", "--only_userspace",
                                  "cat_a", "-a", "app_a"}),
                _))
      .WillOnce(Return(true));
  FtraceConfigId id_a = 3;
  ASSERT_TRUE(model_.SetupConfig(id_a, config_a));

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(ElementsAreArray({"atrace", "--async_start", "--only_userspace",
                                  "cat_a", "cat_b", "-a", "app_a,app_b"}),
                _))
      .WillOnce(Return(true));
  FtraceConfigId id_b = 13;
  ASSERT_TRUE(model_.SetupConfig(id_b, config_b));

  EXPECT_CALL(atrace_wrapper_,
              RunAtrace(ElementsAreArray({"atrace", "--async_start",
                                          "--only_userspace", "cat_a", "cat_b",
                                          "cat_c", "-a", "app_a,app_b,app_c"}),
                        _))
      .WillOnce(Return(true));
  FtraceConfigId id_c = 23;
  ASSERT_TRUE(model_.SetupConfig(id_c, config_c));

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(ElementsAreArray({"atrace", "--async_start", "--only_userspace",
                                  "cat_a", "cat_c", "-a", "app_a,app_c"}),
                _))
      .WillOnce(Return(true));
  ASSERT_TRUE(model_.RemoveConfig(id_b));

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(ElementsAreArray({"atrace", "--async_start", "--only_userspace",
                                  "cat_c", "-a", "app_c"}),
                _))
      .WillOnce(Return(true));
  ASSERT_TRUE(model_.RemoveConfig(id_a));

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(
          ElementsAreArray({"atrace", "--async_stop", "--only_userspace"}), _))
      .WillOnce(Return(true));
  ASSERT_TRUE(model_.RemoveConfig(id_c));
}

TEST_F(FtraceConfigMuxerFakeTableTest, AtraceFailedConfig) {
  FtraceConfig config_a = CreateFtraceConfig({});
  *config_a.add_atrace_apps() = "app_1";
  *config_a.add_atrace_apps() = "app_2";
  *config_a.add_atrace_categories() = "cat_1";
  *config_a.add_atrace_categories() = "cat_2";

  FtraceConfig config_b = CreateFtraceConfig({});
  *config_b.add_atrace_apps() = "app_fail";
  *config_b.add_atrace_categories() = "cat_fail";

  FtraceConfig config_c = CreateFtraceConfig({});
  *config_c.add_atrace_apps() = "app_1";
  *config_c.add_atrace_apps() = "app_3";
  *config_c.add_atrace_categories() = "cat_1";
  *config_c.add_atrace_categories() = "cat_3";

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(ElementsAreArray({"atrace", "--async_start", "--only_userspace",
                                  "cat_1", "cat_2", "-a", "app_1,app_2"}),
                _))
      .WillOnce(Return(true));
  FtraceConfigId id_a = 7;
  ASSERT_TRUE(model_.SetupConfig(id_a, config_a));

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(ElementsAreArray({"atrace", "--async_start", "--only_userspace",
                                  "cat_1", "cat_2", "cat_fail", "-a",
                                  "app_1,app_2,app_fail"}),
                _))
      .WillOnce(Return(false));
  FtraceConfigId id_b = 17;
  ASSERT_TRUE(model_.SetupConfig(id_b, config_b));

  EXPECT_CALL(atrace_wrapper_,
              RunAtrace(ElementsAreArray({"atrace", "--async_start",
                                          "--only_userspace", "cat_1", "cat_2",
                                          "cat_3", "-a", "app_1,app_2,app_3"}),
                        _))
      .WillOnce(Return(true));
  FtraceConfigId id_c = 47;
  ASSERT_TRUE(model_.SetupConfig(id_c, config_c));

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(ElementsAreArray({"atrace", "--async_start", "--only_userspace",
                                  "cat_1", "cat_2", "-a", "app_1,app_2"}),
                _))
      .WillOnce(Return(true));
  ASSERT_TRUE(model_.RemoveConfig(id_c));

  // Removing the config we failed to enable doesn't change the atrace state
  // so we don't expect a call here.
  ASSERT_TRUE(model_.RemoveConfig(id_b));

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(
          ElementsAreArray({"atrace", "--async_stop", "--only_userspace"}), _))
      .WillOnce(Return(true));
  ASSERT_TRUE(model_.RemoveConfig(id_a));
}

TEST_F(FtraceConfigMuxerFakeTableTest, AtraceDuplicateConfigs) {
  FtraceConfig config_a = CreateFtraceConfig({});
  *config_a.add_atrace_apps() = "app_1";
  *config_a.add_atrace_categories() = "cat_1";

  FtraceConfig config_b = CreateFtraceConfig({});
  *config_b.add_atrace_apps() = "app_1";
  *config_b.add_atrace_categories() = "cat_1";

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(ElementsAreArray({"atrace", "--async_start", "--only_userspace",
                                  "cat_1", "-a", "app_1"}),
                _))
      .WillOnce(Return(true));
  FtraceConfigId id_a = 19;
  ASSERT_TRUE(model_.SetupConfig(id_a, config_a));

  FtraceConfigId id_b = 29;
  ASSERT_TRUE(model_.SetupConfig(id_b, config_b));

  ASSERT_TRUE(model_.RemoveConfig(id_a));

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(
          ElementsAreArray({"atrace", "--async_stop", "--only_userspace"}), _))
      .WillOnce(Return(true));
  ASSERT_TRUE(model_.RemoveConfig(id_b));
}

TEST_F(FtraceConfigMuxerFakeTableTest, AtraceAndFtraceConfigs) {
  FtraceConfig config_a = CreateFtraceConfig({"sched/sched_cpu_hotplug"});

  FtraceConfig config_b = CreateFtraceConfig({"sched/sched_switch"});
  *config_b.add_atrace_categories() = "b";

  FtraceConfig config_c = CreateFtraceConfig({"sched/sched_switch"});

  FtraceConfig config_d = CreateFtraceConfig({"sched/sched_cpu_hotplug"});
  *config_d.add_atrace_categories() = "d";

  FtraceConfigId id_a = 179;
  ASSERT_TRUE(model_.SetupConfig(id_a, config_a));

  EXPECT_CALL(atrace_wrapper_,
              RunAtrace(ElementsAreArray({"atrace", "--async_start",
                                          "--only_userspace", "b"}),
                        _))
      .WillOnce(Return(true));
  FtraceConfigId id_b = 239;
  ASSERT_TRUE(model_.SetupConfig(id_b, config_b));

  FtraceConfigId id_c = 101;
  ASSERT_TRUE(model_.SetupConfig(id_c, config_c));

  EXPECT_CALL(atrace_wrapper_,
              RunAtrace(ElementsAreArray({"atrace", "--async_start",
                                          "--only_userspace", "b", "d"}),
                        _))
      .WillOnce(Return(true));
  FtraceConfigId id_d = 47;
  ASSERT_TRUE(model_.SetupConfig(id_d, config_d));

  EXPECT_CALL(atrace_wrapper_,
              RunAtrace(ElementsAreArray({"atrace", "--async_start",
                                          "--only_userspace", "b"}),
                        _))
      .WillOnce(Return(true));
  ASSERT_TRUE(model_.RemoveConfig(id_d));

  ASSERT_TRUE(model_.RemoveConfig(id_c));

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(
          ElementsAreArray({"atrace", "--async_stop", "--only_userspace"}), _))
      .WillOnce(Return(true));
  ASSERT_TRUE(model_.RemoveConfig(id_b));

  ASSERT_TRUE(model_.RemoveConfig(id_a));
}

TEST_F(FtraceConfigMuxerFakeTableTest, AtraceErrorsPropagated) {
  FtraceConfig config = CreateFtraceConfig({});
  *config.add_atrace_categories() = "cat_1";
  *config.add_atrace_categories() = "cat_2";

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(ElementsAreArray({"atrace", "--async_start", "--only_userspace",
                                  "cat_1", "cat_2"}),
                _))
      .WillOnce([](const std::vector<std::string>&, std::string* err) {
        EXPECT_NE(err, nullptr);
        if (err)
          err->append("foo\nbar\n");
        return true;
      });

  FtraceSetupErrors errors{};
  FtraceConfigId id_a = 23;
  ASSERT_TRUE(model_.SetupConfig(id_a, config, &errors));
  EXPECT_EQ(errors.atrace_errors, "foo\nbar\n");
}

TEST_F(FtraceConfigMuxerFakeTableTest, AtracePreferTrackEvent) {
  const FtraceConfigId id_a = 3;
  FtraceConfig config_a = CreateFtraceConfig({});
  *config_a.add_atrace_categories() = "cat_1";
  *config_a.add_atrace_categories() = "cat_2";
  *config_a.add_atrace_categories() = "cat_3";
  *config_a.add_atrace_categories_prefer_sdk() = "cat_1";
  *config_a.add_atrace_categories_prefer_sdk() = "cat_2";

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(ElementsAreArray({"atrace", "--async_start", "--only_userspace",
                                  "cat_1", "cat_2", "cat_3"}),
                _))
      .WillOnce(Return(true));
  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(ElementsAreArray({"atrace", "--prefer_sdk", "cat_1", "cat_2"}),
                _))
      .WillOnce(Return(true));
  ASSERT_TRUE(model_.SetupConfig(id_a, config_a));

  const FtraceConfigId id_b = 13;
  FtraceConfig config_b = CreateFtraceConfig({});
  *config_b.add_atrace_categories() = "cat_1";
  *config_b.add_atrace_categories() = "cat_2";
  *config_b.add_atrace_categories() = "cat_3";
  *config_b.add_atrace_categories_prefer_sdk() = "cat_2";
  *config_b.add_atrace_categories_prefer_sdk() = "cat_3";

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(ElementsAreArray({"atrace", "--prefer_sdk", "cat_2"}), _))
      .WillOnce(Return(true));
  ASSERT_TRUE(model_.SetupConfig(id_b, config_b));

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(ElementsAreArray({"atrace", "--prefer_sdk", "cat_1", "cat_2"}),
                _))
      .WillOnce(Return(true));
  ASSERT_TRUE(model_.RemoveConfig(id_b));

  const FtraceConfigId id_c = 13;
  FtraceConfig config_c = CreateFtraceConfig({});
  *config_c.add_atrace_categories() = "cat_1";
  *config_c.add_atrace_categories() = "cat_2";
  *config_c.add_atrace_categories() = "cat_3";
  *config_c.add_atrace_categories() = "cat_4";
  *config_c.add_atrace_categories_prefer_sdk() = "cat_1";
  *config_c.add_atrace_categories_prefer_sdk() = "cat_3";
  *config_c.add_atrace_categories_prefer_sdk() = "cat_4";

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(ElementsAreArray({"atrace", "--async_start", "--only_userspace",
                                  "cat_1", "cat_2", "cat_3", "cat_4"}),
                _))
      .WillOnce(Return(true));
  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(ElementsAreArray({"atrace", "--prefer_sdk", "cat_1", "cat_4"}),
                _))
      .WillOnce(Return(true));
  ASSERT_TRUE(model_.SetupConfig(id_c, config_c));

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(ElementsAreArray({"atrace", "--async_start", "--only_userspace",
                                  "cat_1", "cat_2", "cat_3"}),
                _))
      .WillOnce(Return(true));
  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(ElementsAreArray({"atrace", "--prefer_sdk", "cat_1", "cat_2"}),
                _))
      .WillOnce(Return(true));
  ASSERT_TRUE(model_.RemoveConfig(id_c));

  EXPECT_CALL(
      atrace_wrapper_,
      RunAtrace(
          ElementsAreArray({"atrace", "--async_stop", "--only_userspace"}), _))
      .WillOnce(Return(true));
  EXPECT_CALL(atrace_wrapper_,
              RunAtrace(ElementsAreArray({"atrace", "--prefer_sdk"}), _))
      .WillOnce(Return(true));
  ASSERT_TRUE(model_.RemoveConfig(id_a));
}

TEST_F(FtraceConfigMuxerFakeTableTest, SetupClockBoot) {
  FtraceConfig config;
  namespace pb0 = protos::pbzero;

  tracefs_.SetFile("trace_clock", "[local] global boot");
  model_.SetupClockForTesting(config);

  EXPECT_EQ(tracefs_.GetFile("trace_clock"), "local global [boot]");
  // unspecified = boot.
  EXPECT_EQ(model_.ftrace_clock(), pb0::FTRACE_CLOCK_UNSPECIFIED);
}

TEST_F(FtraceConfigMuxerFakeTableTest, SetupClockNoBoot) {
  FtraceConfig config;
  namespace pb0 = protos::pbzero;

  tracefs_.SetFile("trace_clock", "[local] global");
  model_.SetupClockForTesting(config);

  EXPECT_EQ(tracefs_.GetFile("trace_clock"), "local [global]");
  EXPECT_EQ(model_.ftrace_clock(), pb0::FTRACE_CLOCK_GLOBAL);
}

TEST_F(FtraceConfigMuxerFakeTableTest, SetupClockUnknown) {
  FtraceConfig config;
  namespace pb0 = protos::pbzero;

  // empty clock file (inaccessible due to file ACLs?)
  tracefs_.SetFile("trace_clock", "");
  model_.SetupClockForTesting(config);

  EXPECT_THAT(tracefs_.TakeWrites(), IsEmpty());
  EXPECT_EQ(model_.ftrace_clock(), pb0::FTRACE_CLOCK_UNKNOWN);
}

TEST_F(FtraceConfigMuxerFakeTableTest, GetFtraceEvents) {
  FtraceConfig config = CreateFtraceConfig({"sched/sched_switch"});
  std::set<GroupAndName> events =
      model_.GetFtraceEventsForTesting(config, table_.get());

  EXPECT_THAT(events, Contains(GroupAndName("sched", "sched_switch")));
  EXPECT_THAT(events, Not(Contains(GroupAndName("ftrace", "print"))));
}

TEST_F(FtraceConfigMuxerFakeTableTest, GetFtraceEventsAtrace) {
  FtraceConfig config = CreateFtraceConfig({});
  *config.add_atrace_categories() = "sched";
  std::set<GroupAndName> events =
      model_.GetFtraceEventsForTesting(config, table_.get());

  EXPECT_THAT(events, Contains(GroupAndName("sched", "sched_switch")));
  EXPECT_THAT(events, Contains(GroupAndName("sched", "sched_cpu_hotplug")));
  EXPECT_THAT(events, Contains(GroupAndName("ftrace", "print")));
}

TEST_F(FtraceConfigMuxerFakeTableTest, GetFtraceEventsAtraceCategories) {
  FtraceConfig config = CreateFtraceConfig({});
  *config.add_atrace_categories() = "sched";
  *config.add_atrace_categories() = "memreclaim";
  std::set<GroupAndName> events =
      model_.GetFtraceEventsForTesting(config, table_.get());

  EXPECT_THAT(events, Contains(GroupAndName("sched", "sched_switch")));
  EXPECT_THAT(events, Contains(GroupAndName("sched", "sched_cpu_hotplug")));
  EXPECT_THAT(events, Contains(GroupAndName("cgroup", "cgroup_mkdir")));
  EXPECT_THAT(events, Contains(GroupAndName("vmscan",
                                            "mm_vmscan_direct_reclaim_begin")));
  EXPECT_THAT(events,
              Contains(GroupAndName("lowmemorykiller", "lowmemory_kill")));
  EXPECT_THAT(events, Contains(GroupAndName("ftrace", "print")));
}

// Tests the enabling fallback logic that tries to use the "set_event" interface
// if writing the individual xxx/enable file fails.
TEST_F(FtraceConfigMuxerFakeTableTest, FallbackOnSetEvent) {
  tracefs_.SetFile("tracing_on", "1");
  tracefs_.RemoveFile("events/cgroup/cgroup_mkdir/enable");
  FtraceConfig config =
      CreateFtraceConfig({"sched/sched_switch", "cgroup/cgroup_mkdir"});

  FtraceConfigId id = 97;
  ASSERT_TRUE(model_.SetupConfig(id, config));
  EXPECT_THAT(tracefs_.TakeWrites(),
              UnorderedElementsAre(
                  "write tracing_on 0", "write events/enable 0", "clear trace",
                  StartsWith("write buffer_size_kb "), "write trace_clock boot",
                  "write events/sched/sched_switch/enable 1",
                  "write events/cgroup/cgroup_mkdir/enable 1",
                  "append set_event cgroup:cgroup_mkdir"));
  EXPECT_THAT(
      tracefs_.ReadEnabledEvents(),
      UnorderedElementsAre("sched/sched_switch", "cgroup/cgroup_mkdir"));

  ASSERT_TRUE(model_.ActivateConfig(id));
  EXPECT_THAT(tracefs_.TakeWrites(), ElementsAre("write tracing_on 1"));

  const FtraceDataSourceConfig* ds_config = model_.GetDataSourceConfig(id);
  ASSERT_TRUE(ds_config);
  EXPECT_THAT(ds_config->event_filter.GetEnabledEvents(),
              Contains(kFakeSchedSwitchEventId));
  EXPECT_THAT(ds_config->event_filter.GetEnabledEvents(),
              Contains(kCgroupMkdirEventId));

  const EventFilter* central_filter = model_.GetCentralEventFilterForTesting();
  EXPECT_THAT(central_filter->GetEnabledEvents(),
              Contains(kFakeSchedSwitchEventId));
  EXPECT_THAT(central_filter->GetEnabledEvents(),
              Contains(kCgroupMkdirEventId));

  ASSERT_TRUE(model_.RemoveConfig(id));
  EXPECT_THAT(
      tracefs_.TakeWrites(),
      UnorderedElementsAre(
          "write events/sched/sched_switch/enable 0",
          "write events/cgroup/cgroup_mkdir/enable 0",
          "append set_event !cgroup:cgroup_mkdir", "write tracing_on 0",
          "write buffer_size_kb " + PageSizeKb(), "write buffer_percent 50",
          "write events/enable 0", "clear trace", "write tracing_on 1"));
  EXPECT_THAT(tracefs_.ReadEnabledEvents(), IsEmpty());
}

TEST_F(FtraceConfigMuxerFakeTableTest, CompactSchedConfigWithInvalidFormat) {
  // Request compact encoding.
  FtraceConfig config = CreateFtraceConfig({"sched/sched_switch"});
  config.mutable_compact_sched()->set_enabled(true);

  FtraceConfigId id = 67;
  ASSERT_TRUE(model_.SetupConfig(id, config));

  // The translation table says that the scheduling events' format didn't match
  // compile-time assumptions, so we won't enable compact events even if
  // requested.
  const FtraceDataSourceConfig* ds_config = model_.GetDataSourceConfig(id);
  ASSERT_TRUE(ds_config);
  EXPECT_THAT(ds_config->event_filter.GetEnabledEvents(),
              Contains(kFakeSchedSwitchEventId));
  EXPECT_FALSE(ds_config->compact_sched.enabled);
}

TEST_F(FtraceConfigMuxerFakeTableTest, SkipGenericEventsOption) {
  static constexpr int kFtraceGenericEventId = 42;
  tracefs_.AddEvent("sched", "generic", R"(name: generic
ID: 42
format:
	field:int common_pid;	offset:0;	size:4;	signed:1;

	field:u32 field_a;	offset:4;	size:4;	signed:0;
	field:int field_b;	offset:8;	size:4;	signed:1;

print fmt: "unused")");

  // Data source asking for one known and one generic event.
  FtraceConfig config_default =
      CreateFtraceConfig({"sched/sched_switch", "sched/generic"});

  // As above, but with an option to suppress generic events.
  FtraceConfig config_with_disable =
      CreateFtraceConfig({"sched/sched_switch", "sched/generic"});
  config_with_disable.set_disable_generic_events(true);

  {
    FtraceConfigId id = 123;
    ASSERT_TRUE(model_.SetupConfig(id, config_default));
    const FtraceDataSourceConfig* ds_config = model_.GetDataSourceConfig(id);
    ASSERT_TRUE(ds_config);
    // Both events enabled for the data source by default.
    EXPECT_THAT(
        ds_config->event_filter.GetEnabledEvents(),
        UnorderedElementsAre(kFakeSchedSwitchEventId, kFtraceGenericEventId));
  }
  {
    FtraceConfigId id = 321;
    ASSERT_TRUE(model_.SetupConfig(id, config_with_disable));
    const FtraceDataSourceConfig* ds_config = model_.GetDataSourceConfig(id);
    ASSERT_TRUE(ds_config);
    // Only the statically known event is enabled.
    EXPECT_THAT(ds_config->event_filter.GetEnabledEvents(),
                UnorderedElementsAre(kFakeSchedSwitchEventId));
  }
}

TEST_F(FtraceConfigMuxerFakeTableTest, Funcgraph) {
  // Leftovers from a previous session, to be cleared.
  tracefs_.SetFile("set_ftrace_filter", "foo");
  tracefs_.SetFile("set_graph_function", "bar");

  FtraceConfig config;
  config.set_enable_function_graph(true);
  *config.add_function_filters() = "sched*";
  *config.add_function_filters() = "handle_mm_fault";

  *config.add_function_graph_roots() = "sched*";
  *config.add_function_graph_roots() = "*mm_fault";

  // Set up config, assert that the tracefs writes happened:
  FtraceConfigId id = 43;
  ASSERT_TRUE(model_.SetupConfig(id, config));
  EXPECT_EQ(tracefs_.GetFile("set_ftrace_filter"), "sched*\nhandle_mm_fault");
  EXPECT_EQ(tracefs_.GetFile("set_graph_function"), "sched*\n*mm_fault");
  EXPECT_EQ(tracefs_.GetFile("current_tracer"), "function_graph");

  // Toggle config on and off, tracer won't be reset yet:
  ASSERT_TRUE(model_.ActivateConfig(id));
  ASSERT_TRUE(model_.RemoveConfig(id));
  EXPECT_EQ(tracefs_.GetFile("current_tracer"), "function_graph");

  // Emulate ftrace_controller's call to ResetCurrentTracer (see impl comments
  // for why RemoveConfig is insufficient).
  ASSERT_TRUE(model_.ResetCurrentTracer());
  EXPECT_EQ(tracefs_.GetFile("set_ftrace_filter"), "");
  EXPECT_EQ(tracefs_.GetFile("set_graph_function"), "");
  EXPECT_EQ(tracefs_.GetFile("current_tracer"), "nop");
}

TEST_F(FtraceConfigMuxerFakeTableTest, PreserveFtraceBufferNotSetBufferSizeKb) {
  tracefs_.SetFile("tracing_on", "1");
  tracefs_.SetFile("trace", "data");
  tracefs_.SetFile("buffer_size_kb", "1234");
  FtraceConfig config = CreateFtraceConfig({"sched/sched_switch"});
  config.set_preserve_ftrace_buffer(true);

  FtraceConfigId id = 44;
  ASSERT_TRUE(model_.SetupConfig(id, config));

  // Only the event got enabled, the buffer and the tracing state are intact.
  EXPECT_THAT(tracefs_.TakeWrites(),
              ElementsAre("write events/sched/sched_switch/enable 1"));
}

TEST_F(FtraceConfigMuxerFakeTableTest, TidFilter) {
  FtraceConfig config;
  config.add_tids_to_trace(123);
  config.add_tids_to_trace(456);

  FtraceConfigId id = 43;
  ASSERT_TRUE(model_.SetupConfig(id, config));
  ASSERT_TRUE(model_.GetExclusiveFeatureActiveForTesting());
  EXPECT_EQ(tracefs_.GetFile("set_event_pid"), "123 456");

  ASSERT_TRUE(model_.RemoveConfig(id));
  ASSERT_FALSE(model_.GetExclusiveFeatureActiveForTesting());
  EXPECT_EQ(tracefs_.GetFile("set_event_pid"), "");
}

TEST_F(FtraceConfigMuxerFakeTableTest, TracingCpuMask) {
  tracefs_.SetFile("tracing_cpumask", "000000");
  FtraceConfig config;
  config.set_tracing_cpumask("ffffff");

  FtraceConfigId id = 43;
  ASSERT_TRUE(model_.SetupConfig(id, config));
  ASSERT_TRUE(model_.GetExclusiveFeatureActiveForTesting());
  EXPECT_EQ(tracefs_.GetFile("tracing_cpumask"), "ffffff");

  // The cpumask is restored.
  ASSERT_TRUE(model_.RemoveConfig(id));
  ASSERT_FALSE(model_.GetExclusiveFeatureActiveForTesting());
  EXPECT_EQ(tracefs_.GetFile("tracing_cpumask"), "000000");
}

TEST_F(FtraceConfigMuxerFakeTableTest, TracefsOptions) {
  tracefs_.SetFile("options/record-tgid", "0");
  tracefs_.SetFile("options/trace_printk", "1");
  FtraceConfig config;
  auto* opt1 = config.add_tracefs_options();
  opt1->set_name("record-tgid");
  opt1->set_state(FtraceConfig::TracefsOption::STATE_ENABLED);
  auto* opt2 = config.add_tracefs_options();
  opt2->set_name("trace_printk");
  opt2->set_state(FtraceConfig::TracefsOption::STATE_DISABLED);

  FtraceConfigId id = 43;
  ASSERT_TRUE(model_.SetupConfig(id, config));
  ASSERT_TRUE(model_.GetExclusiveFeatureActiveForTesting());
  EXPECT_EQ(tracefs_.GetFile("options/record-tgid"), "1");
  EXPECT_EQ(tracefs_.GetFile("options/trace_printk"), "0");

  // The options are restored.
  ASSERT_TRUE(model_.RemoveConfig(id));
  ASSERT_FALSE(model_.GetExclusiveFeatureActiveForTesting());
  EXPECT_EQ(tracefs_.GetFile("options/record-tgid"), "0");
  EXPECT_EQ(tracefs_.GetFile("options/trace_printk"), "1");
}

TEST_F(FtraceConfigMuxerFakeTableTest, TracefsOptionsInvalid) {
  FtraceConfig config;
  auto* opt1 = config.add_tracefs_options();
  opt1->set_name("invalid;option");
  opt1->set_state(FtraceConfig::TracefsOption::STATE_ENABLED);

  FtraceConfigId id = 43;
  ASSERT_FALSE(model_.SetupConfig(id, config));
}

TEST_F(FtraceConfigMuxerFakeTableTest, TracefsOptionsNotFound) {
  FtraceConfig config;
  auto* opt1 = config.add_tracefs_options();
  opt1->set_name("not-found-option");
  opt1->set_state(FtraceConfig::TracefsOption::STATE_ENABLED);

  FtraceConfigId id = 43;
  ASSERT_FALSE(model_.SetupConfig(id, config));
}

TEST_F(FtraceConfigMuxerFakeTableTest,
       ExclusiveFeatureFailsIfAnotherConfigActive) {
  FtraceConfig regular_config;
  FtraceConfigId regular_id = 1;
  ASSERT_TRUE(model_.SetupConfig(regular_id, regular_config));

  FtraceConfig advanced_config;
  advanced_config.add_tids_to_trace(123);
  FtraceConfigId advanced_id = 2;
  FtraceSetupErrors errors;
  ASSERT_FALSE(model_.SetupConfig(advanced_id, advanced_config, &errors));
  EXPECT_EQ(errors.exclusive_feature_error,
            "Attempted to start an ftrace session with advanced features "
            "while another session was active.");
  EXPECT_EQ(tracefs_.GetFile("set_event_pid"), "");

  ASSERT_TRUE(model_.RemoveConfig(regular_id));
}

TEST_F(FtraceConfigMuxerFakeTableTest,
       AnotherConfigFailsIfExclusiveFeatureActive) {
  FtraceConfig advanced_config;
  advanced_config.add_tids_to_trace(123);
  FtraceConfigId advanced_id = 1;

  ASSERT_TRUE(model_.SetupConfig(advanced_id, advanced_config));
  ASSERT_TRUE(model_.GetExclusiveFeatureActiveForTesting());
  EXPECT_EQ(tracefs_.GetFile("set_event_pid"), "123");

  FtraceConfig regular_config;
  FtraceConfigId regular_id = 2;
  FtraceSetupErrors errors;
  ASSERT_FALSE(model_.SetupConfig(regular_id, regular_config, &errors));
  EXPECT_EQ(errors.exclusive_feature_error,
            "Attempted to start an ftrace session while another session with "
            "advanced features was active.");

  ASSERT_TRUE(model_.RemoveConfig(advanced_id));
  ASSERT_FALSE(model_.GetExclusiveFeatureActiveForTesting());
  EXPECT_EQ(tracefs_.GetFile("set_event_pid"), "");
}

class MockProtoTranslationTable : public ProtoTranslationTable {
 public:
  MockProtoTranslationTable(const Tracefs* tracefs,
                            const std::vector<Event>& events,
                            std::vector<Field> common_fields,
                            FtracePageHeaderSpec ftrace_page_header_spec,
                            CompactSchedEventFormat compact_sched_format)
      : ProtoTranslationTable(tracefs,
                              events,
                              common_fields,
                              ftrace_page_header_spec,
                              compact_sched_format,
                              PrintkMap()) {}
  MOCK_METHOD(Event*,
              CreateGenericEvent,
              (const GroupAndName& group_and_name),
              (override));
  MOCK_METHOD(Event*,
              CreateKprobeEvent,
              (const GroupAndName& group_and_name),
              (override));
  MOCK_METHOD(const Event*,
              GetEvent,
              (const GroupAndName& group_and_name),
              (const, override));
};

// Fixture that constructs a FtraceConfigMuxer with a mock
// ProtoTranslationTable.
class FtraceConfigMuxerMockTableTest : public FtraceConfigMuxerTest {
 protected:
  void SetUp() override {
    // Ignore the writes from constructing the muxer.
    tracefs_.TakeWrites();
  }

  // The writes of setting up a config enabling |events|.
  std::vector<testing::Matcher<std::string>> SetupWrites(
      const std::vector<std::string>& events) {
    std::vector<testing::Matcher<std::string>> writes = {
        "write tracing_on 0", "write events/enable 0", "clear trace",
        StartsWith("write buffer_size_kb "), "write trace_clock boot"};
    for (const std::string& event : events)
      writes.push_back("write events/" + event + "/enable 1");
    return writes;
  }

  std::unique_ptr<MockProtoTranslationTable> GetMockTable() {
    std::vector<Field> common_fields;
    std::vector<Event> events;
    return std::unique_ptr<MockProtoTranslationTable>(
        new MockProtoTranslationTable(
            &tracefs_, events, std::move(common_fields),
            ProtoTranslationTable::DefaultPageHeaderSpecForTesting(),
            InvalidCompactSchedEventFormatForTesting()));
  }

  std::unique_ptr<MockProtoTranslationTable> mock_table_ = GetMockTable();
  FtraceConfigMuxer model_ =
      FtraceConfigMuxer(&tracefs_,
                        &atrace_wrapper_,
                        mock_table_.get(),
                        GetSyscallTable(),
                        GetAccessiblePredefinedTracePoints(mock_table_.get()),
                        {});
};

TEST_F(FtraceConfigMuxerMockTableTest, AddGenericEvent) {
  tracefs_.AddEvent("power", "cpu_frequency");
  FtraceConfig config = CreateFtraceConfig({"power/cpu_frequency"});

  EXPECT_CALL(*mock_table_, GetEvent(GroupAndName("power", "cpu_frequency")))
      .Times(AnyNumber());

  static constexpr int kExpectedEventId = 77;
  Event event_to_return;
  event_to_return.name = "cpu_frequency";
  event_to_return.group = "power";
  event_to_return.ftrace_event_id = kExpectedEventId;
  ON_CALL(*mock_table_, GetEvent(GroupAndName("power", "cpu_frequency")))
      .WillByDefault(Return(&event_to_return));
  EXPECT_CALL(*mock_table_, GetEvent(GroupAndName("power", "cpu_frequency")));

  FtraceConfigId id = 7;
  ASSERT_TRUE(model_.SetupConfig(id, config));
  EXPECT_THAT(tracefs_.TakeWrites(),
              UnorderedElementsAreArray(SetupWrites({"power/cpu_frequency"})));

  ASSERT_TRUE(model_.ActivateConfig(id));
  EXPECT_THAT(tracefs_.TakeWrites(), ElementsAre("write tracing_on 1"));

  const FtraceDataSourceConfig* ds_config = model_.GetDataSourceConfig(id);
  ASSERT_TRUE(ds_config);
  ASSERT_THAT(ds_config->event_filter.GetEnabledEvents(),
              ElementsAreArray({kExpectedEventId}));

  const EventFilter* central_filter = model_.GetCentralEventFilterForTesting();
  ASSERT_THAT(central_filter->GetEnabledEvents(),
              ElementsAreArray({kExpectedEventId}));
}

class FtraceConfigMuxerMockTableParamTest
    : public FtraceConfigMuxerMockTableTest,
      public testing::WithParamInterface<
          std::pair<perfetto::protos::gen::FtraceConfig_KprobeEvent_KprobeType,
                    std::string>> {};

TEST_P(FtraceConfigMuxerMockTableParamTest, AddKprobeEvent) {
  auto kprobe_type = std::get<0>(GetParam());
  std::string group_name(std::get<1>(GetParam()));
  std::string probe = group_name + "/fuse_file_write_iter";
  // The kernel creates the event when the probe is added to kprobe_events.
  tracefs_.AddEvent(group_name, "fuse_file_write_iter");

  FtraceConfig config;
  FtraceConfig::KprobeEvent kprobe_event;

  kprobe_event.set_probe("fuse_file_write_iter");
  kprobe_event.set_type(kprobe_type);
  *config.add_kprobe_events() = kprobe_event;

  static constexpr int kExpectedEventId = 77;
  Event event_to_return_kprobe;
  event_to_return_kprobe.name = "fuse_file_write_iter";
  event_to_return_kprobe.group = group_name.c_str();
  event_to_return_kprobe.ftrace_event_id = kExpectedEventId;
  event_to_return_kprobe.proto_field_id =
      protos::pbzero::FtraceEvent::kKprobeEventFieldNumber;
  EXPECT_CALL(*mock_table_,
              GetEvent(GroupAndName(group_name, "fuse_file_write_iter")))
      .WillOnce(Return(nullptr));
  EXPECT_CALL(*mock_table_, CreateKprobeEvent(GroupAndName(
                                group_name, "fuse_file_write_iter")))
      .WillOnce(Return(&event_to_return_kprobe));

  FtraceConfigId id = 7;
  ASSERT_TRUE(model_.SetupConfig(id, config));
  std::string kprobe_def =
      kprobe_type == protos::gen::FtraceConfig::KprobeEvent::KPROBE_TYPE_KPROBE
          ? "p"
          : "r" + std::string(kKretprobeDefaultMaxactives);
  auto expected_writes = SetupWrites({probe});
  expected_writes.push_back("append kprobe_events " + kprobe_def + ":" + probe +
                            " fuse_file_write_iter");
  EXPECT_THAT(tracefs_.TakeWrites(),
              UnorderedElementsAreArray(expected_writes));

  ASSERT_TRUE(model_.ActivateConfig(id));

  const FtraceDataSourceConfig* ds_config = model_.GetDataSourceConfig(id);
  ASSERT_TRUE(ds_config);
  ASSERT_THAT(ds_config->event_filter.GetEnabledEvents(),
              ElementsAre(kExpectedEventId));

  const EventFilter* central_filter = model_.GetCentralEventFilterForTesting();
  ASSERT_THAT(central_filter->GetEnabledEvents(),
              ElementsAre(kExpectedEventId));
}

INSTANTIATE_TEST_SUITE_P(
    KprobeTypes,
    FtraceConfigMuxerMockTableParamTest,
    testing::Values(
        std::make_pair(
            protos::gen::FtraceConfig::KprobeEvent::KPROBE_TYPE_KPROBE,
            kKprobeGroup),
        std::make_pair(
            protos::gen::FtraceConfig::KprobeEvent::KPROBE_TYPE_KRETPROBE,
            kKretprobeGroup)));

TEST_F(FtraceConfigMuxerMockTableTest, AddKprobeBothEvent) {
  tracefs_.AddEvent("perfetto_kprobes", "fuse_file_write_iter");
  tracefs_.AddEvent("perfetto_kretprobes", "fuse_file_write_iter");

  FtraceConfig config;
  FtraceConfig::KprobeEvent kprobe_event;

  kprobe_event.set_probe("fuse_file_write_iter");
  kprobe_event.set_type(
      protos::gen::FtraceConfig::KprobeEvent::KPROBE_TYPE_BOTH);
  *config.add_kprobe_events() = kprobe_event;

  std::string g1(kKprobeGroup);
  static constexpr int kExpectedEventId = 77;
  Event event_to_return_kprobe;
  event_to_return_kprobe.name = "fuse_file_write_iter";
  event_to_return_kprobe.group = g1.c_str();
  event_to_return_kprobe.ftrace_event_id = kExpectedEventId;
  event_to_return_kprobe.proto_field_id =
      protos::pbzero::FtraceEvent::kKprobeEventFieldNumber;
  EXPECT_CALL(*mock_table_, GetEvent(GroupAndName("perfetto_kprobes",
                                                  "fuse_file_write_iter")))
      .WillOnce(Return(nullptr));
  EXPECT_CALL(*mock_table_, CreateKprobeEvent(GroupAndName(
                                "perfetto_kprobes", "fuse_file_write_iter")))
      .WillOnce(Return(&event_to_return_kprobe));

  std::string g2(kKretprobeGroup);
  static constexpr int kExpectedEventId2 = 78;
  Event event_to_return_kretprobe;
  event_to_return_kretprobe.name = "fuse_file_write_iter";
  event_to_return_kretprobe.group = g2.c_str();
  event_to_return_kretprobe.ftrace_event_id = kExpectedEventId2;
  event_to_return_kretprobe.proto_field_id =
      protos::pbzero::FtraceEvent::kKprobeEventFieldNumber;
  EXPECT_CALL(*mock_table_, GetEvent(GroupAndName("perfetto_kretprobes",
                                                  "fuse_file_write_iter")))
      .WillOnce(Return(nullptr));
  EXPECT_CALL(*mock_table_, CreateKprobeEvent(GroupAndName(
                                "perfetto_kretprobes", "fuse_file_write_iter")))
      .WillOnce(Return(&event_to_return_kretprobe));

  FtraceConfigId id = 7;
  ASSERT_TRUE(model_.SetupConfig(id, config));
  auto expected_writes =
      SetupWrites({"perfetto_kprobes/fuse_file_write_iter",
                   "perfetto_kretprobes/fuse_file_write_iter"});
  expected_writes.push_back(
      "append kprobe_events "
      "p:perfetto_kprobes/fuse_file_write_iter fuse_file_write_iter");
  expected_writes.push_back("append kprobe_events r" +
                            std::string(kKretprobeDefaultMaxactives) +
                            ":perfetto_kretprobes/fuse_file_write_iter "
                            "fuse_file_write_iter");
  EXPECT_THAT(tracefs_.TakeWrites(),
              UnorderedElementsAreArray(expected_writes));

  ASSERT_TRUE(model_.ActivateConfig(id));

  const FtraceDataSourceConfig* ds_config = model_.GetDataSourceConfig(id);
  ASSERT_TRUE(ds_config);
  ASSERT_THAT(ds_config->event_filter.GetEnabledEvents(),
              UnorderedElementsAre(kExpectedEventId, kExpectedEventId2));

  const EventFilter* central_filter = model_.GetCentralEventFilterForTesting();
  ASSERT_THAT(central_filter->GetEnabledEvents(),
              UnorderedElementsAre(kExpectedEventId, kExpectedEventId2));
}

TEST_F(FtraceConfigMuxerMockTableTest, AddAllEvents) {
  tracefs_.AddEvent("sched", "sched_switch");
  tracefs_.AddEvent("sched", "sched_new_event");
  FtraceConfig config = CreateFtraceConfig({"sched/*"});

  // Non-generic event.
  static constexpr int kSchedSwitchEventId = 1;
  Event sched_switch = {"sched_switch", "sched", {}, 0, 0, 0};
  sched_switch.ftrace_event_id = kSchedSwitchEventId;
  ON_CALL(*mock_table_, GetEvent(GroupAndName("sched", "sched_switch")))
      .WillByDefault(Return(&sched_switch));
  EXPECT_CALL(*mock_table_, GetEvent(GroupAndName("sched", "sched_switch")))
      .Times(AnyNumber());

  // Generic event.
  static constexpr int kGenericEventId = 2;
  Event event_to_return;
  event_to_return.name = "sched_new_event";
  event_to_return.group = "sched";
  event_to_return.ftrace_event_id = kGenericEventId;
  ON_CALL(*mock_table_, GetEvent(GroupAndName("sched", "sched_new_event")))
      .WillByDefault(Return(&event_to_return));
  EXPECT_CALL(*mock_table_, GetEvent(GroupAndName("sched", "sched_new_event")));

  FtraceConfigId id = 13;
  ASSERT_TRUE(model_.SetupConfig(id, config));
  EXPECT_THAT(tracefs_.TakeWrites(),
              UnorderedElementsAreArray(SetupWrites(
                  {"sched/sched_switch", "sched/sched_new_event"})));

  ASSERT_TRUE(model_.ActivateConfig(id));

  const FtraceDataSourceConfig* ds_config = model_.GetDataSourceConfig(id);
  ASSERT_TRUE(ds_config);
  ASSERT_THAT(ds_config->event_filter.GetEnabledEvents(),
              ElementsAreArray({kSchedSwitchEventId, kGenericEventId}));

  const EventFilter* central_filter = model_.GetCentralEventFilterForTesting();
  ASSERT_THAT(central_filter->GetEnabledEvents(),
              ElementsAreArray({kSchedSwitchEventId, kGenericEventId}));
}

TEST_F(FtraceConfigMuxerMockTableTest, TwoWildcardGroups) {
  tracefs_.AddEvent("group_one", "foo");
  tracefs_.AddEvent("group_two", "foo");
  FtraceConfig config = CreateFtraceConfig({"group_one/*", "group_two/*"});

  static constexpr int kEventId1 = 1;
  Event event1;
  event1.name = "foo";
  event1.group = "group_one";
  event1.ftrace_event_id = kEventId1;
  ON_CALL(*mock_table_, GetEvent(GroupAndName("group_one", "foo")))
      .WillByDefault(Return(&event1));
  EXPECT_CALL(*mock_table_, GetEvent(GroupAndName("group_one", "foo")));

  static constexpr int kEventId2 = 2;
  Event event2;
  event2.name = "foo";
  event2.group = "group_two";
  event2.ftrace_event_id = kEventId2;
  ON_CALL(*mock_table_, GetEvent(GroupAndName("group_two", "foo")))
      .WillByDefault(Return(&event2));
  EXPECT_CALL(*mock_table_, GetEvent(GroupAndName("group_two", "foo")));

  FtraceConfigId id = 23;
  ASSERT_TRUE(model_.SetupConfig(id, config));
  ASSERT_TRUE(model_.ActivateConfig(id));

  const FtraceDataSourceConfig* ds_config = model_.GetDataSourceConfig(id);
  ASSERT_TRUE(ds_config);
  ASSERT_THAT(ds_config->event_filter.GetEnabledEvents(),
              ElementsAreArray({kEventId1, kEventId2}));

  const EventFilter* central_filter = model_.GetCentralEventFilterForTesting();
  ASSERT_THAT(central_filter->GetEnabledEvents(),
              ElementsAreArray({kEventId1, kEventId2}));
}

TEST_F(FtraceConfigMuxerMockTableTest, AddSameNameEvents) {
  tracefs_.AddEvent("group_one", "foo");
  tracefs_.AddEvent("group_two", "foo");
  FtraceConfig config = CreateFtraceConfig({"group_one/foo", "group_two/foo"});

  static constexpr int kEventId1 = 1;
  Event event1;
  event1.name = "foo";
  event1.group = "group_one";
  event1.ftrace_event_id = kEventId1;
  ON_CALL(*mock_table_, GetEvent(GroupAndName("group_one", "foo")))
      .WillByDefault(Return(&event1));
  EXPECT_CALL(*mock_table_, GetEvent(GroupAndName("group_one", "foo")));

  static constexpr int kEventId2 = 2;
  Event event2;
  event2.name = "foo";
  event2.group = "group_two";
  event2.ftrace_event_id = kEventId2;
  ON_CALL(*mock_table_, GetEvent(GroupAndName("group_two", "foo")))
      .WillByDefault(Return(&event2));
  EXPECT_CALL(*mock_table_, GetEvent(GroupAndName("group_two", "foo")));

  FtraceConfigId id = 5;
  ASSERT_TRUE(model_.SetupConfig(id, config));
  ASSERT_TRUE(model_.ActivateConfig(id));

  const FtraceDataSourceConfig* ds_config = model_.GetDataSourceConfig(id);
  ASSERT_THAT(ds_config->event_filter.GetEnabledEvents(),
              ElementsAreArray({kEventId1, kEventId2}));

  const EventFilter* central_filter = model_.GetCentralEventFilterForTesting();
  ASSERT_THAT(central_filter->GetEnabledEvents(),
              ElementsAreArray({kEventId1, kEventId2}));
}

}  // namespace
}  // namespace perfetto
