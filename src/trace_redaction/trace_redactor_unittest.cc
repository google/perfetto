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

#include "src/trace_redaction/trace_redactor.h"

#include <cstddef>
#include <cstdint>
#include <ostream>
#include <string>
#include <vector>

#include "perfetto/base/build_config.h"
#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/temp_file.h"
#include "protos/perfetto/trace/android/packages_list.gen.h"
#include "protos/perfetto/trace/android/packages_list.pbzero.h"
#include "protos/perfetto/trace/ftrace/ftrace.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event.pbzero.h"
#include "protos/perfetto/trace/ftrace/ftrace_event_bundle.gen.h"
#include "protos/perfetto/trace/ftrace/ftrace_event_bundle.pbzero.h"
#include "protos/perfetto/trace/ftrace/oom.gen.h"
#include "protos/perfetto/trace/ftrace/oom.pbzero.h"
#include "protos/perfetto/trace/ftrace/power.gen.h"
#include "protos/perfetto/trace/ftrace/power.pbzero.h"
#include "protos/perfetto/trace/ftrace/sched.gen.h"
#include "protos/perfetto/trace/ftrace/sched.pbzero.h"
#include "protos/perfetto/trace/ftrace/task.gen.h"
#include "protos/perfetto/trace/ftrace/task.pbzero.h"
#include "protos/perfetto/trace/ps/process_stats.gen.h"
#include "protos/perfetto/trace/ps/process_tree.gen.h"
#include "protos/perfetto/trace/ps/process_tree.pbzero.h"
#include "protos/perfetto/trace/trace.gen.h"
#include "protos/perfetto/trace/trace.pbzero.h"
#include "protos/perfetto/trace/trace_packet.gen.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"
#include "src/base/test/status_matchers.h"
#include "src/trace_redaction/redact_ftrace_events.h"
#include "src/trace_redaction/timeline_validation.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_redaction {
namespace {

class DummyCollect : public CollectPrimitive {
 public:
  base::Status Collect(const protos::pbzero::TracePacket::Decoder& packet,
                       Context* context) const override {
    if (packet.has_trusted_uid() && !context->package_uid.has_value()) {
      context->package_uid = static_cast<uint64_t>(packet.trusted_uid());
    }
    return base::OkStatus();
  }
};

class DummyValidator : public ValidatorPrimitive {
 public:
  base::Status Validate(const Context&) const override {
    return base::ErrStatus("DummyValidator: validation failed");
  }
};

class DummyBuild : public BuildPrimitive {
 public:
  base::Status Build(Context*) const override { return base::OkStatus(); }
};

class DummyTransform : public TransformPrimitive {
 public:
  base::Status Transform(const Context& context,
                         std::string* packet) const override {
    protos::pbzero::TracePacket::Decoder decoder(*packet);
    if (decoder.has_trusted_uid() && context.package_uid.has_value() &&
        static_cast<uint64_t>(decoder.trusted_uid()) != *context.package_uid) {
      packet->clear();
    }
    return base::OkStatus();
  }
};

class DummyAugment : public AugmentPrimitive {
 public:
  base::Status Augment(const Context& context, std::string* packet) override {
    if (emitted_ || !context.package_uid.has_value()) {
      return base::OkStatus();
    }
    emitted_ = true;
    protos::gen::TracePacket gen_packet;
    gen_packet.set_timestamp(999);
    gen_packet.set_trusted_uid(static_cast<int32_t>(*context.package_uid));
    packet->assign(gen_packet.SerializeAsString());
    return base::OkStatus();
  }

 private:
  bool emitted_ = false;
};

template <uint64_t TS>
class DummyAugmentTimestamp : public AugmentPrimitive {
 public:
  base::Status Augment(const Context& context, std::string* packet) override {
    if (emitted_ || !context.package_uid.has_value()) {
      return base::OkStatus();
    }
    emitted_ = true;
    protos::gen::TracePacket gen_packet;
    gen_packet.set_timestamp(TS);
    gen_packet.set_trusted_uid(static_cast<int32_t>(*context.package_uid));
    packet->assign(gen_packet.SerializeAsString());
    return base::OkStatus();
  }

 private:
  bool emitted_ = false;
};

}  // namespace

TEST(TraceRedactorPassTest, DirectPassExecution) {
  protos::gen::Trace trace;
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(100);
    packet->set_trusted_uid(1000);
  }
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(200);
    packet->set_trusted_uid(2000);  // Will be dropped by transform
  }
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(300);
    packet->set_trusted_uid(1000);
  }

  std::string serialized = trace.SerializeAsString();

  TraceRedactorPass pass;
  pass.emplace_collect<DummyCollect>();
  pass.emplace_transform<DummyTransform>();
  pass.emplace_augment<DummyAugment>();

  Context context;
  context.package_uid = 1000;
  std::string output_buffer;
  ASSERT_OK(pass.Redact(serialized, &context, &output_buffer));

  protos::pbzero::Trace::Decoder output_trace(output_buffer);
  std::vector<uint64_t> timestamps;
  for (auto it = output_trace.packet(); it; ++it) {
    protos::pbzero::TracePacket::Decoder p(it->as_bytes());
    timestamps.push_back(p.timestamp());
  }

  // Packets should be: timestamp 100, timestamp 300, and augmented packet 999.
  ASSERT_EQ(timestamps.size(), 3u);
  EXPECT_EQ(timestamps[0], 100u);
  EXPECT_EQ(timestamps[1], 300u);
  EXPECT_EQ(timestamps[2], 999u);
}

TEST(TraceRedactorPassTest, ValidatorErrorHaltsExecution) {
  protos::gen::Trace trace;
  auto* packet = trace.add_packet();
  packet->set_timestamp(100);

  std::string serialized = trace.SerializeAsString();

  TraceRedactorPass pass;
  pass.emplace_validator<DummyValidator>();

  Context context;
  std::string output_buffer;
  auto status = pass.Redact(serialized, &context, &output_buffer);

  ASSERT_FALSE(status.ok());
  ASSERT_EQ(status.message(), "DummyValidator: validation failed");
}

TEST(TraceRedactorPassTest, EmptyTimelineWithTimelineValidationReturnsError) {
  protos::gen::Trace trace;
  auto* packet = trace.add_packet();
  packet->set_timestamp(100);

  std::string serialized = trace.SerializeAsString();

  TraceRedactorPass pass;
  pass.emplace_validator<TimelineValidation>();

  Context context;  // timeline is null / empty
  std::string output_buffer;
  auto status = pass.Redact(serialized, &context, &output_buffer);

  ASSERT_FALSE(status.ok());
  ASSERT_EQ(status.message(),
            "TraceRedactor: No process timeline found. Are sched_free or "
            "process stats data sources missing");
}

TEST(TraceRedactorTest, EmptyTimelineReturnsError) {
  auto input_file = base::TempFile::Create().ValueOrDie();
  auto output_file = base::TempFile::Create().ValueOrDie();

  protos::gen::Trace trace;
  auto* packet = trace.add_packet();
  packet->set_trusted_uid(9999);

  auto* packages = packet->mutable_packages_list();
  auto* package = packages->add_packages();
  package->set_uid(1037);
  package->set_name("com.example.package");

  std::string serialized = trace.SerializeAsString();

  ASSERT_EQ(
      base::WriteAll(input_file.fd(), serialized.data(), serialized.size()),
      static_cast<ssize_t>(serialized.size()));

  TraceRedactor::Config config;
  config.verify = false;

  auto redactor = TraceRedactor::CreateInstance(config);

  Context context;
  context.package_name = "com.example.package";

  auto status =
      redactor->Redact(input_file.path(), output_file.path(), &context);

  ASSERT_FALSE(status.ok());
  ASSERT_EQ(status.message(),
            "TraceRedactor: No process timeline found. Are sched_free or "
            "process stats data sources missing");
}

#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
#define MAYBE_SinglePassAppendsAugmentAtEnd \
  DISABLED_SinglePassAppendsAugmentAtEnd
#else
#define MAYBE_SinglePassAppendsAugmentAtEnd SinglePassAppendsAugmentAtEnd
#endif
TEST(TraceRedactorTest, MAYBE_SinglePassAppendsAugmentAtEnd) {
  auto input_file = base::TempFile::Create().ValueOrDie();
  auto output_file = base::TempFile::Create().ValueOrDie();

  protos::gen::Trace trace;
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(100);
    packet->set_trusted_uid(1000);
  }
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(200);
    packet->set_trusted_uid(2000);  // Will be dropped by transform
  }
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(300);
    packet->set_trusted_uid(1000);
  }

  std::string serialized = trace.SerializeAsString();
  ASSERT_EQ(
      base::WriteAll(input_file.fd(), serialized.data(), serialized.size()),
      static_cast<ssize_t>(serialized.size()));

  TraceRedactor redactor;
  redactor.emplace_collect<DummyCollect>();
  redactor.emplace_transform<DummyTransform>();
  redactor.emplace_augment<DummyAugment>();

  Context context;
  context.package_uid = 1000;
  ASSERT_OK(redactor.Redact(input_file.path(), output_file.path(), &context));

  std::string output_content;
  ASSERT_TRUE(base::ReadFile(output_file.path(), &output_content));

  protos::pbzero::Trace::Decoder output_trace(output_content);
  std::vector<uint64_t> timestamps;
  for (auto it = output_trace.packet(); it; ++it) {
    protos::pbzero::TracePacket::Decoder p(it->as_bytes());
    timestamps.push_back(p.timestamp());
  }

  // Packets should be: timestamp 100, timestamp 300, and augmented packet 999.
  ASSERT_EQ(timestamps.size(), 3u);
  EXPECT_EQ(timestamps[0], 100u);
  EXPECT_EQ(timestamps[1], 300u);
  EXPECT_EQ(timestamps[2], 999u);
}

#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
#define MAYBE_MultiPassPipelineExecution DISABLED_MultiPassPipelineExecution
#else
#define MAYBE_MultiPassPipelineExecution MultiPassPipelineExecution
#endif
TEST(TraceRedactorTest, MAYBE_MultiPassPipelineExecution) {
  auto input_file = base::TempFile::Create().ValueOrDie();
  auto output_file = base::TempFile::Create().ValueOrDie();

  protos::gen::Trace trace;
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(10);
    packet->set_trusted_uid(500);
  }

  std::string serialized = trace.SerializeAsString();
  ASSERT_EQ(
      base::WriteAll(input_file.fd(), serialized.data(), serialized.size()),
      static_cast<ssize_t>(serialized.size()));

  TraceRedactor redactor;
  auto* pass1 = redactor.add_pass();
  pass1->emplace_augment<DummyAugment>();

  // Pass 2 also augments a packet
  auto* pass2 = redactor.add_pass();
  pass2->emplace_augment<DummyAugment>();

  Context context;
  context.package_uid = 500;
  ASSERT_OK(redactor.Redact(input_file.path(), output_file.path(), &context));

  std::string output_content;
  ASSERT_TRUE(base::ReadFile(output_file.path(), &output_content));

  protos::pbzero::Trace::Decoder output_trace(output_content);
  std::vector<uint64_t> timestamps;
  for (auto it = output_trace.packet(); it; ++it) {
    protos::pbzero::TracePacket::Decoder p(it->as_bytes());
    timestamps.push_back(p.timestamp());
  }

  // Initial packet (timestamp 10), Pass 1 augmented packet (timestamp 999),
  // Pass 2 augmented packet (timestamp 999)
  ASSERT_EQ(timestamps.size(), 3u);
  EXPECT_EQ(timestamps[0], 10u);
  EXPECT_EQ(timestamps[1], 999u);
  EXPECT_EQ(timestamps[2], 999u);
}

#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
#define MAYBE_ThreePassPipelineExecution DISABLED_ThreePassPipelineExecution
#else
#define MAYBE_ThreePassPipelineExecution ThreePassPipelineExecution
#endif
TEST(TraceRedactorTest, MAYBE_ThreePassPipelineExecution) {
  auto input_file = base::TempFile::Create().ValueOrDie();
  auto output_file = base::TempFile::Create().ValueOrDie();

  protos::gen::Trace trace;
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(10);
    packet->set_trusted_uid(500);
  }
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(20);
    packet->set_trusted_uid(999);  // Will be dropped by pass 2 transform
  }

  std::string serialized = trace.SerializeAsString();
  ASSERT_EQ(
      base::WriteAll(input_file.fd(), serialized.data(), serialized.size()),
      static_cast<ssize_t>(serialized.size()));

  TraceRedactor redactor;

  // Pass 1: Collect package_uid and augment a packet (ts = 100)
  auto* pass1 = redactor.add_pass();
  pass1->emplace_collect<DummyCollect>();
  pass1->emplace_augment<DummyAugmentTimestamp<100>>();

  // Pass 2: Transform (drop untrusted uid 999) and augment a packet (ts = 200)
  auto* pass2 = redactor.add_pass();
  pass2->emplace_transform<DummyTransform>();
  pass2->emplace_augment<DummyAugmentTimestamp<200>>();

  // Pass 3: Augment a packet (ts = 300) - exercises buffer recycling back to
  // buffer_a
  auto* pass3 = redactor.add_pass();
  pass3->emplace_augment<DummyAugmentTimestamp<300>>();

  Context context;
  ASSERT_OK(redactor.Redact(input_file.path(), output_file.path(), &context));

  std::string output_content;
  ASSERT_TRUE(base::ReadFile(output_file.path(), &output_content));

  protos::pbzero::Trace::Decoder output_trace(output_content);
  std::vector<uint64_t> timestamps;
  for (auto it = output_trace.packet(); it; ++it) {
    protos::pbzero::TracePacket::Decoder p(it->as_bytes());
    timestamps.push_back(p.timestamp());
  }

  // Expect:
  // 1. Initial packet (ts = 10)
  // 2. Pass 1 augment (ts = 100)
  // 3. Pass 2 augment (ts = 200)
  // 4. Pass 3 augment (ts = 300)
  // (Initial packet with ts = 20 was dropped by pass 2)
  ASSERT_EQ(timestamps.size(), 4u);
  EXPECT_EQ(timestamps[0], 10u);
  EXPECT_EQ(timestamps[1], 100u);
  EXPECT_EQ(timestamps[2], 200u);
  EXPECT_EQ(timestamps[3], 300u);
}

#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
#define MAYBE_RedactTrace_IsolatesMultiUserInstances \
  DISABLED_RedactTrace_IsolatesMultiUserInstances
#else
#define MAYBE_RedactTrace_IsolatesMultiUserInstances \
  RedactTrace_IsolatesMultiUserInstances
#endif
TEST(TraceRedactorTest, MAYBE_RedactTrace_IsolatesMultiUserInstances) {
  auto input_file = base::TempFile::Create().ValueOrDie();
  auto output_file = base::TempFile::Create().ValueOrDie();

  constexpr uint64_t kUser0Uid = 10234;
  constexpr uint64_t kUser10Uid = 1010234;
  constexpr int32_t kUser0Pid = 100;
  constexpr int32_t kUser10Pid = 200;

  protos::gen::Trace trace;

  // Packet 1: PackagesList containing the package with normalized UID (10234)
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(10);
    packet->set_trusted_uid(9999);
    auto* packages = packet->mutable_packages_list();
    auto* pkg = packages->add_packages();
    pkg->set_name("com.example.app");
    pkg->set_uid(kUser0Uid);
  }

  // Packet 2: ProcessTree containing Process A (User 0) and Process B (User 10)
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(20);
    packet->set_trusted_uid(9999);
    auto* pt = packet->mutable_process_tree();

    auto* pA = pt->add_processes();
    pA->set_pid(kUser0Pid);
    pA->set_ppid(1);
    pA->set_uid(static_cast<uint32_t>(kUser0Uid));

    auto* pB = pt->add_processes();
    pB->set_pid(kUser10Pid);
    pB->set_ppid(1);
    pB->set_uid(static_cast<uint32_t>(kUser10Uid));
  }

  // Packet 3: FtraceEvents with task_rename and sched_switch for both processes
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(30);
    packet->set_trusted_uid(9999);
    auto* bundle = packet->mutable_ftrace_events();
    bundle->set_cpu(0);

    // Event 1: User 0 task_rename
    auto* e1 = bundle->add_event();
    e1->set_timestamp(30);
    e1->set_pid(kUser0Pid);
    auto* rename0 = e1->mutable_task_rename();
    rename0->set_pid(kUser0Pid);
    rename0->set_newcomm("User0App");
    rename0->set_oldcomm("User0App");
    rename0->set_oom_score_adj(0);

    // Event 2: User 0 sched_switch
    auto* e2 = bundle->add_event();
    e2->set_timestamp(31);
    e2->set_pid(kUser0Pid);
    auto* switch0 = e2->mutable_sched_switch();
    switch0->set_prev_pid(kUser0Pid);
    switch0->set_prev_comm("User0App");
    switch0->set_prev_prio(120);
    switch0->set_prev_state(0);
    switch0->set_next_pid(1);
    switch0->set_next_comm("init");
    switch0->set_next_prio(120);

    // Event 3: User 10 task_rename
    auto* e3 = bundle->add_event();
    e3->set_timestamp(32);
    e3->set_pid(kUser10Pid);
    auto* rename10 = e3->mutable_task_rename();
    rename10->set_pid(kUser10Pid);
    rename10->set_newcomm("User10App");
    rename10->set_oldcomm("User10App");
    rename10->set_oom_score_adj(0);

    // Event 4: User 10 sched_switch
    auto* e4 = bundle->add_event();
    e4->set_timestamp(33);
    e4->set_pid(kUser10Pid);
    auto* switch10 = e4->mutable_sched_switch();
    switch10->set_prev_pid(kUser10Pid);
    switch10->set_prev_comm("User10App");
    switch10->set_prev_prio(120);
    switch10->set_prev_state(0);
    switch10->set_next_pid(1);
    switch10->set_next_comm("init");
    switch10->set_next_prio(120);
  }

  std::string serialized = trace.SerializeAsString();
  ASSERT_EQ(
      base::WriteAll(input_file.fd(), serialized.data(), serialized.size()),
      static_cast<ssize_t>(serialized.size()));

  TraceRedactor::Config config;
  auto redactor = TraceRedactor::CreateInstance(config);

  Context context;
  context.package_name = "com.example.app";
  // Target User 10 explicitly
  context.package_uid = kUser10Uid;

  ASSERT_OK(redactor->Redact(input_file.path(), output_file.path(), &context));

  std::string output_content;
  ASSERT_TRUE(base::ReadFile(output_file.path(), &output_content));

  protos::pbzero::Trace::Decoder output_trace(output_content);

  bool found_packages_list = false;
  bool found_user10_rename = false;
  bool found_user10_switch = false;
  bool found_user0_comm = false;

  for (auto it = output_trace.packet(); it; ++it) {
    protos::pbzero::TracePacket::Decoder p(it->as_bytes());

    if (p.has_packages_list()) {
      protos::pbzero::PackagesList::Decoder pl(p.packages_list());
      for (auto pkg_it = pl.packages(); pkg_it; ++pkg_it) {
        protos::pbzero::PackagesList::PackageInfo::Decoder pkg(
            pkg_it->as_bytes());
        if (pkg.name().ToStdString() == "com.example.app") {
          found_packages_list = true;
        }
      }
    }

    if (p.has_ftrace_events()) {
      protos::pbzero::FtraceEventBundle::Decoder bundle(p.ftrace_events());
      for (auto e_it = bundle.event(); e_it; ++e_it) {
        protos::pbzero::FtraceEvent::Decoder e(e_it->as_bytes());

        if (e.has_task_rename()) {
          protos::pbzero::TaskRenameFtraceEvent::Decoder tr(e.task_rename());
          if (tr.newcomm().ToStdString() == "User10App") {
            found_user10_rename = true;
          }
          if (tr.newcomm().ToStdString() == "User0App") {
            found_user0_comm = true;
          }
        }

        if (e.has_sched_switch()) {
          protos::pbzero::SchedSwitchFtraceEvent::Decoder ss(e.sched_switch());
          if (ss.prev_comm().ToStdString() == "User10App") {
            found_user10_switch = true;
          }
          if (ss.prev_comm().ToStdString() == "User0App") {
            found_user0_comm = true;
          }
        }
      }
    }
  }

  // Verify: PackagesList entry was preserved via NormalizeUid
  EXPECT_TRUE(found_packages_list);

  // Verify: User 10 (target) events survive intact
  EXPECT_TRUE(found_user10_rename);
  EXPECT_TRUE(found_user10_switch);

  // Verify: User 0 comm was scrubbed / redacted
  EXPECT_FALSE(found_user0_comm);
}

#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
#define MAYBE_RedactTrace_IsolatesMultiUserInstances_User0Target \
  DISABLED_RedactTrace_IsolatesMultiUserInstances_User0Target
#else
#define MAYBE_RedactTrace_IsolatesMultiUserInstances_User0Target \
  RedactTrace_IsolatesMultiUserInstances_User0Target
#endif
TEST(TraceRedactorTest,
     MAYBE_RedactTrace_IsolatesMultiUserInstances_User0Target) {
  auto input_file = base::TempFile::Create().ValueOrDie();
  auto output_file = base::TempFile::Create().ValueOrDie();

  constexpr uint64_t kUser0Uid = 10234;
  constexpr uint64_t kUser10Uid = 1010234;
  constexpr int32_t kUser0Pid = 100;
  constexpr int32_t kUser10Pid = 200;

  protos::gen::Trace trace;

  // Packet 1: PackagesList containing the package with normalized UID (10234)
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(10);
    packet->set_trusted_uid(9999);
    auto* packages = packet->mutable_packages_list();
    auto* pkg = packages->add_packages();
    pkg->set_name("com.example.app");
    pkg->set_uid(kUser0Uid);
  }

  // Packet 2: ProcessTree containing Process A (User 0) and Process B (User 10)
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(20);
    packet->set_trusted_uid(9999);
    auto* pt = packet->mutable_process_tree();

    auto* pA = pt->add_processes();
    pA->set_pid(kUser0Pid);
    pA->set_ppid(1);
    pA->set_uid(static_cast<uint32_t>(kUser0Uid));

    auto* pB = pt->add_processes();
    pB->set_pid(kUser10Pid);
    pB->set_ppid(1);
    pB->set_uid(static_cast<uint32_t>(kUser10Uid));
  }

  // Packet 3: FtraceEvents with task_rename and sched_switch for both processes
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(30);
    packet->set_trusted_uid(9999);
    auto* bundle = packet->mutable_ftrace_events();
    bundle->set_cpu(0);

    // Event 1: User 0 task_rename
    auto* e1 = bundle->add_event();
    e1->set_timestamp(30);
    e1->set_pid(kUser0Pid);
    auto* rename0 = e1->mutable_task_rename();
    rename0->set_pid(kUser0Pid);
    rename0->set_newcomm("User0App");
    rename0->set_oldcomm("User0App");
    rename0->set_oom_score_adj(0);

    // Event 2: User 0 sched_switch
    auto* e2 = bundle->add_event();
    e2->set_timestamp(31);
    e2->set_pid(kUser0Pid);
    auto* switch0 = e2->mutable_sched_switch();
    switch0->set_prev_pid(kUser0Pid);
    switch0->set_prev_comm("User0App");
    switch0->set_prev_prio(120);
    switch0->set_prev_state(0);
    switch0->set_next_pid(1);
    switch0->set_next_comm("init");
    switch0->set_next_prio(120);

    // Event 3: User 10 task_rename
    auto* e3 = bundle->add_event();
    e3->set_timestamp(32);
    e3->set_pid(kUser10Pid);
    auto* rename10 = e3->mutable_task_rename();
    rename10->set_pid(kUser10Pid);
    rename10->set_newcomm("User10App");
    rename10->set_oldcomm("User10App");
    rename10->set_oom_score_adj(0);

    // Event 4: User 10 sched_switch
    auto* e4 = bundle->add_event();
    e4->set_timestamp(33);
    e4->set_pid(kUser10Pid);
    auto* switch10 = e4->mutable_sched_switch();
    switch10->set_prev_pid(kUser10Pid);
    switch10->set_prev_comm("User10App");
    switch10->set_prev_prio(120);
    switch10->set_prev_state(0);
    switch10->set_next_pid(1);
    switch10->set_next_comm("init");
    switch10->set_next_prio(120);
  }

  std::string serialized = trace.SerializeAsString();
  ASSERT_EQ(
      base::WriteAll(input_file.fd(), serialized.data(), serialized.size()),
      static_cast<ssize_t>(serialized.size()));

  TraceRedactor::Config config;
  auto redactor = TraceRedactor::CreateInstance(config);

  Context context;
  context.package_name = "com.example.app";
  // Target User 0 explicitly
  context.package_uid = kUser0Uid;

  ASSERT_OK(redactor->Redact(input_file.path(), output_file.path(), &context));

  std::string output_content;
  ASSERT_TRUE(base::ReadFile(output_file.path(), &output_content));

  protos::pbzero::Trace::Decoder output_trace(output_content);

  bool found_packages_list = false;
  bool found_user0_rename = false;
  bool found_user0_switch = false;
  bool found_user10_comm = false;

  for (auto it = output_trace.packet(); it; ++it) {
    protos::pbzero::TracePacket::Decoder p(it->as_bytes());

    if (p.has_packages_list()) {
      protos::pbzero::PackagesList::Decoder pl(p.packages_list());
      for (auto pkg_it = pl.packages(); pkg_it; ++pkg_it) {
        protos::pbzero::PackagesList::PackageInfo::Decoder pkg(
            pkg_it->as_bytes());
        if (pkg.name().ToStdString() == "com.example.app") {
          found_packages_list = true;
        }
      }
    }

    if (p.has_ftrace_events()) {
      protos::pbzero::FtraceEventBundle::Decoder bundle(p.ftrace_events());
      for (auto e_it = bundle.event(); e_it; ++e_it) {
        protos::pbzero::FtraceEvent::Decoder e(e_it->as_bytes());

        if (e.has_task_rename()) {
          protos::pbzero::TaskRenameFtraceEvent::Decoder tr(e.task_rename());
          if (tr.newcomm().ToStdString() == "User0App") {
            found_user0_rename = true;
          }
          if (tr.newcomm().ToStdString() == "User10App") {
            found_user10_comm = true;
          }
        }

        if (e.has_sched_switch()) {
          protos::pbzero::SchedSwitchFtraceEvent::Decoder ss(e.sched_switch());
          if (ss.prev_comm().ToStdString() == "User0App") {
            found_user0_switch = true;
          }
          if (ss.prev_comm().ToStdString() == "User10App") {
            found_user10_comm = true;
          }
        }
      }
    }
  }

  // Verify: PackagesList entry was preserved via NormalizeUid
  EXPECT_TRUE(found_packages_list);

  // Verify: User 0 (target) events survive intact
  EXPECT_TRUE(found_user0_rename);
  EXPECT_TRUE(found_user0_switch);

  // Verify: User 10 comm was scrubbed / redacted
  EXPECT_FALSE(found_user10_comm);
}

#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
#define MAYBE_RedactTrace_SecondaryUserAboveTen \
  DISABLED_RedactTrace_SecondaryUserAboveTen
#else
#define MAYBE_RedactTrace_SecondaryUserAboveTen \
  RedactTrace_SecondaryUserAboveTen
#endif
TEST(TraceRedactorTest, MAYBE_RedactTrace_SecondaryUserAboveTen) {
  auto input_file = base::TempFile::Create().ValueOrDie();
  auto output_file = base::TempFile::Create().ValueOrDie();

  constexpr uint64_t kUser0Uid = 10234;
  constexpr uint64_t kUser11Uid = 1110234;
  constexpr uint64_t kUser12Uid = 1210234;
  constexpr int32_t kUser11Pid = 300;
  constexpr int32_t kUser12Pid = 400;

  protos::gen::Trace trace;

  // Packet 1: PackagesList containing the package with normalized UID (10234)
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(10);
    packet->set_trusted_uid(9999);
    auto* packages = packet->mutable_packages_list();
    auto* pkg = packages->add_packages();
    pkg->set_name("com.example.app");
    pkg->set_uid(kUser0Uid);
  }

  // Packet 2: ProcessTree containing Process C (User 11) and Process D (User
  // 12)
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(20);
    packet->set_trusted_uid(9999);
    auto* pt = packet->mutable_process_tree();

    auto* pC = pt->add_processes();
    pC->set_pid(kUser11Pid);
    pC->set_ppid(1);
    pC->set_uid(static_cast<uint32_t>(kUser11Uid));

    auto* pD = pt->add_processes();
    pD->set_pid(kUser12Pid);
    pD->set_ppid(1);
    pD->set_uid(static_cast<uint32_t>(kUser12Uid));
  }

  // Packet 3: FtraceEvents with task_rename and sched_switch
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(30);
    packet->set_trusted_uid(9999);
    auto* bundle = packet->mutable_ftrace_events();
    bundle->set_cpu(0);

    // Event 1: User 11 task_rename
    auto* e1 = bundle->add_event();
    e1->set_timestamp(30);
    e1->set_pid(kUser11Pid);
    auto* rename11 = e1->mutable_task_rename();
    rename11->set_pid(kUser11Pid);
    rename11->set_newcomm("User11App");
    rename11->set_oldcomm("User11App");
    rename11->set_oom_score_adj(0);

    // Event 2: User 11 sched_switch
    auto* e2 = bundle->add_event();
    e2->set_timestamp(31);
    e2->set_pid(kUser11Pid);
    auto* switch11 = e2->mutable_sched_switch();
    switch11->set_prev_pid(kUser11Pid);
    switch11->set_prev_comm("User11App");
    switch11->set_prev_prio(120);
    switch11->set_prev_state(0);
    switch11->set_next_pid(1);
    switch11->set_next_comm("init");
    switch11->set_next_prio(120);

    // Event 3: User 12 task_rename
    auto* e3 = bundle->add_event();
    e3->set_timestamp(32);
    e3->set_pid(kUser12Pid);
    auto* rename12 = e3->mutable_task_rename();
    rename12->set_pid(kUser12Pid);
    rename12->set_newcomm("User12App");
    rename12->set_oldcomm("User12App");
    rename12->set_oom_score_adj(0);

    // Event 4: User 12 sched_switch
    auto* e4 = bundle->add_event();
    e4->set_timestamp(33);
    e4->set_pid(kUser12Pid);
    auto* switch12 = e4->mutable_sched_switch();
    switch12->set_prev_pid(kUser12Pid);
    switch12->set_prev_comm("User12App");
    switch12->set_prev_prio(120);
    switch12->set_prev_state(0);
    switch12->set_next_pid(1);
    switch12->set_next_comm("init");
    switch12->set_next_prio(120);
  }

  std::string serialized = trace.SerializeAsString();
  ASSERT_EQ(
      base::WriteAll(input_file.fd(), serialized.data(), serialized.size()),
      static_cast<ssize_t>(serialized.size()));

  TraceRedactor::Config config;
  auto redactor = TraceRedactor::CreateInstance(config);

  Context context;
  context.package_name = "com.example.app";
  // Target User 11 explicitly
  context.package_uid = kUser11Uid;

  ASSERT_OK(redactor->Redact(input_file.path(), output_file.path(), &context));

  std::string output_content;
  ASSERT_TRUE(base::ReadFile(output_file.path(), &output_content));

  protos::pbzero::Trace::Decoder output_trace(output_content);

  bool found_packages_list = false;
  bool found_user11_rename = false;
  bool found_user11_switch = false;
  bool found_user12_comm = false;

  for (auto it = output_trace.packet(); it; ++it) {
    protos::pbzero::TracePacket::Decoder p(it->as_bytes());

    if (p.has_packages_list()) {
      protos::pbzero::PackagesList::Decoder pl(p.packages_list());
      for (auto pkg_it = pl.packages(); pkg_it; ++pkg_it) {
        protos::pbzero::PackagesList::PackageInfo::Decoder pkg(
            pkg_it->as_bytes());
        if (pkg.name().ToStdString() == "com.example.app") {
          found_packages_list = true;
        }
      }
    }

    if (p.has_ftrace_events()) {
      protos::pbzero::FtraceEventBundle::Decoder bundle(p.ftrace_events());
      for (auto e_it = bundle.event(); e_it; ++e_it) {
        protos::pbzero::FtraceEvent::Decoder e(e_it->as_bytes());

        if (e.has_task_rename()) {
          protos::pbzero::TaskRenameFtraceEvent::Decoder tr(e.task_rename());
          if (tr.newcomm().ToStdString() == "User11App") {
            found_user11_rename = true;
          }
          if (tr.newcomm().ToStdString() == "User12App") {
            found_user12_comm = true;
          }
        }

        if (e.has_sched_switch()) {
          protos::pbzero::SchedSwitchFtraceEvent::Decoder ss(e.sched_switch());
          if (ss.prev_comm().ToStdString() == "User11App") {
            found_user11_switch = true;
          }
          if (ss.prev_comm().ToStdString() == "User12App") {
            found_user12_comm = true;
          }
        }
      }
    }
  }

  // Verify: PackagesList entry was preserved via NormalizeUid
  EXPECT_TRUE(found_packages_list);

  // Verify: User 11 (target) events survive intact
  EXPECT_TRUE(found_user11_rename);
  EXPECT_TRUE(found_user11_switch);

  // Verify: User 12 comm was scrubbed / redacted
  EXPECT_FALSE(found_user12_comm);
}

#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
#define MAYBE_RedactTrace_FallbackWithoutTargetUid_RetainsMultiUserInstances \
  DISABLED_RedactTrace_FallbackWithoutTargetUid_RetainsMultiUserInstances
#else
#define MAYBE_RedactTrace_FallbackWithoutTargetUid_RetainsMultiUserInstances \
  RedactTrace_FallbackWithoutTargetUid_RetainsMultiUserInstances
#endif
TEST(TraceRedactorTest,
     MAYBE_RedactTrace_FallbackWithoutTargetUid_RetainsMultiUserInstances) {
  auto input_file = base::TempFile::Create().ValueOrDie();
  auto output_file = base::TempFile::Create().ValueOrDie();

  constexpr uint64_t kUser0Uid = 10336;
  constexpr uint64_t kUser10Uid = 1010336;
  constexpr uint64_t kOtherAppUid = 10999;
  constexpr int32_t kUser0Pid = 100;
  constexpr int32_t kUser10Pid = 200;
  constexpr int32_t kOtherAppPid = 300;

  protos::gen::Trace trace;

  // Packet 1: PackagesList containing the package with normalized UID (10336)
  // and an unrelated package (10999).
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(10);
    packet->set_trusted_uid(9999);
    auto* packages = packet->mutable_packages_list();

    auto* pkg = packages->add_packages();
    pkg->set_name("com.example.app");
    pkg->set_uid(kUser0Uid);

    auto* other_pkg = packages->add_packages();
    other_pkg->set_name("com.other.app");
    other_pkg->set_uid(kOtherAppUid);
  }

  // Packet 2: ProcessTree containing User 0, User 10 (Work Profile), and
  // unrelated app processes.
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(20);
    packet->set_trusted_uid(9999);
    auto* pt = packet->mutable_process_tree();

    auto* pA = pt->add_processes();
    pA->set_pid(kUser0Pid);
    pA->set_ppid(1);
    pA->set_uid(static_cast<uint32_t>(kUser0Uid));

    auto* pB = pt->add_processes();
    pB->set_pid(kUser10Pid);
    pB->set_ppid(1);
    pB->set_uid(static_cast<uint32_t>(kUser10Uid));

    auto* pC = pt->add_processes();
    pC->set_pid(kOtherAppPid);
    pC->set_ppid(1);
    pC->set_uid(static_cast<uint32_t>(kOtherAppUid));
  }

  // Packet 3: FtraceEvents with task_rename and sched_switch for all three
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(30);
    packet->set_trusted_uid(9999);
    auto* bundle = packet->mutable_ftrace_events();
    bundle->set_cpu(0);

    auto* e1 = bundle->add_event();
    e1->set_timestamp(30);
    e1->set_pid(kUser0Pid);
    auto* rename0 = e1->mutable_task_rename();
    rename0->set_pid(kUser0Pid);
    rename0->set_newcomm("ProfileWork_uid_10336");
    rename0->set_oldcomm("ProfileWork_uid_10336");
    rename0->set_oom_score_adj(0);

    auto* e2 = bundle->add_event();
    e2->set_timestamp(31);
    e2->set_pid(kUser0Pid);
    auto* switch0 = e2->mutable_sched_switch();
    switch0->set_prev_pid(kUser0Pid);
    switch0->set_prev_comm("ProfileWork_uid_10336");
    switch0->set_prev_prio(120);
    switch0->set_prev_state(0);
    switch0->set_next_pid(1);
    switch0->set_next_comm("init");
    switch0->set_next_prio(120);

    auto* e3 = bundle->add_event();
    e3->set_timestamp(32);
    e3->set_pid(kUser10Pid);
    auto* rename10 = e3->mutable_task_rename();
    rename10->set_pid(kUser10Pid);
    rename10->set_newcomm("ProfileWork_uid_1010336");
    rename10->set_oldcomm("ProfileWork_uid_1010336");
    rename10->set_oom_score_adj(0);

    auto* e4 = bundle->add_event();
    e4->set_timestamp(33);
    e4->set_pid(kUser10Pid);
    auto* switch10 = e4->mutable_sched_switch();
    switch10->set_prev_pid(kUser10Pid);
    switch10->set_prev_comm("ProfileWork_uid_1010336");
    switch10->set_prev_prio(120);
    switch10->set_prev_state(0);
    switch10->set_next_pid(1);
    switch10->set_next_comm("init");
    switch10->set_next_prio(120);

    auto* e5 = bundle->add_event();
    e5->set_timestamp(34);
    e5->set_pid(kOtherAppPid);
    auto* rename_other = e5->mutable_task_rename();
    rename_other->set_pid(kOtherAppPid);
    rename_other->set_newcomm("OtherApp");
    rename_other->set_oldcomm("OtherApp");
    rename_other->set_oom_score_adj(0);

    auto* e6 = bundle->add_event();
    e6->set_timestamp(35);
    e6->set_pid(kOtherAppPid);
    auto* switch_other = e6->mutable_sched_switch();
    switch_other->set_prev_pid(kOtherAppPid);
    switch_other->set_prev_comm("OtherApp");
    switch_other->set_prev_prio(120);
    switch_other->set_prev_state(0);
    switch_other->set_next_pid(1);
    switch_other->set_next_comm("init");
    switch_other->set_next_prio(120);
  }

  std::string serialized = trace.SerializeAsString();
  ASSERT_EQ(
      base::WriteAll(input_file.fd(), serialized.data(), serialized.size()),
      static_cast<ssize_t>(serialized.size()));

  TraceRedactor::Config config;
  auto redactor = TraceRedactor::CreateInstance(config);

  Context context;
  context.package_name = "com.example.app";
  // Do NOT set context.package_uid: simulate 4-arg CLI invocation when the
  // calling UID flag is disabled.

  ASSERT_OK(redactor->Redact(input_file.path(), output_file.path(), &context));
  EXPECT_TRUE(context.normalize_uid);

  std::string output_content;
  ASSERT_TRUE(base::ReadFile(output_file.path(), &output_content));

  protos::pbzero::Trace::Decoder output_trace(output_content);

  bool found_packages_list = false;
  bool found_user0_process = false;
  bool found_user10_process = false;
  bool found_other_process = false;
  bool found_user0_rename = false;
  bool found_user0_switch = false;
  bool found_user10_rename = false;
  bool found_user10_switch = false;
  bool found_other_comm = false;

  for (auto it = output_trace.packet(); it; ++it) {
    protos::pbzero::TracePacket::Decoder p(it->as_bytes());

    if (p.has_packages_list()) {
      protos::pbzero::PackagesList::Decoder pl(p.packages_list());
      for (auto pkg_it = pl.packages(); pkg_it; ++pkg_it) {
        protos::pbzero::PackagesList::PackageInfo::Decoder pkg(
            pkg_it->as_bytes());
        if (pkg.name().ToStdString() == "com.example.app") {
          found_packages_list = true;
        }
      }
    }

    if (p.has_process_tree()) {
      protos::pbzero::ProcessTree::Decoder pt(p.process_tree());
      for (auto proc_it = pt.processes(); proc_it; ++proc_it) {
        protos::pbzero::ProcessTree::Process::Decoder proc(proc_it->as_bytes());
        if (proc.pid() == kUser0Pid) {
          found_user0_process = true;
        }
        if (proc.pid() == kUser10Pid) {
          found_user10_process = true;
        }
        if (proc.pid() == kOtherAppPid) {
          found_other_process = true;
        }
      }
    }

    if (p.has_ftrace_events()) {
      protos::pbzero::FtraceEventBundle::Decoder bundle(p.ftrace_events());
      for (auto e_it = bundle.event(); e_it; ++e_it) {
        protos::pbzero::FtraceEvent::Decoder e(e_it->as_bytes());

        if (e.has_task_rename()) {
          protos::pbzero::TaskRenameFtraceEvent::Decoder tr(e.task_rename());
          if (tr.newcomm().ToStdString() == "ProfileWork_uid_10336") {
            found_user0_rename = true;
          }
          if (tr.newcomm().ToStdString() == "ProfileWork_uid_1010336") {
            found_user10_rename = true;
          }
          if (tr.newcomm().ToStdString() == "OtherApp") {
            found_other_comm = true;
          }
        }

        if (e.has_sched_switch()) {
          protos::pbzero::SchedSwitchFtraceEvent::Decoder ss(e.sched_switch());
          if (ss.prev_comm().ToStdString() == "ProfileWork_uid_10336") {
            found_user0_switch = true;
          }
          if (ss.prev_comm().ToStdString() == "ProfileWork_uid_1010336") {
            found_user10_switch = true;
          }
          if (ss.prev_comm().ToStdString() == "OtherApp") {
            found_other_comm = true;
          }
        }
      }
    }
  }

  EXPECT_TRUE(found_packages_list);
  // Both User 0 and User 10 (Work Profile) processes and events are retained
  // via fallback normalization when no explicit target_uid is provided.
  EXPECT_TRUE(found_user0_process);
  EXPECT_TRUE(found_user10_process);
  EXPECT_FALSE(found_other_process);
  EXPECT_TRUE(found_user0_rename);
  EXPECT_TRUE(found_user0_switch);
  EXPECT_TRUE(found_user10_rename);
  EXPECT_TRUE(found_user10_switch);
  // Unrelated package events are still redacted.
  EXPECT_FALSE(found_other_comm);
}

#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
#define MAYBE_RedactTrace_FallbackWithoutTargetUid_ProcessTreeBeforeAndAfterPackagesList \
  DISABLED_RedactTrace_FallbackWithoutTargetUid_ProcessTreeBeforeAndAfterPackagesList
#else
#define MAYBE_RedactTrace_FallbackWithoutTargetUid_ProcessTreeBeforeAndAfterPackagesList \
  RedactTrace_FallbackWithoutTargetUid_ProcessTreeBeforeAndAfterPackagesList
#endif
TEST(
    TraceRedactorTest,
    MAYBE_RedactTrace_FallbackWithoutTargetUid_ProcessTreeBeforeAndAfterPackagesList) {
  auto input_file = base::TempFile::Create().ValueOrDie();
  auto output_file = base::TempFile::Create().ValueOrDie();

  constexpr uint64_t kUser0Uid = 10336;
  constexpr uint64_t kUser10Uid = 1010336;
  constexpr uint64_t kUser11Uid = 1110336;
  constexpr int32_t kUser10Pid = 200;
  constexpr int32_t kUser11Pid = 250;

  protos::gen::Trace trace;

  // Packet 1: ProcessTree BEFORE PackagesList (User 10 Work Profile)
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(10);
    packet->set_trusted_uid(9999);
    auto* pt = packet->mutable_process_tree();

    auto* pB = pt->add_processes();
    pB->set_pid(kUser10Pid);
    pB->set_ppid(1);
    pB->set_uid(static_cast<uint32_t>(kUser10Uid));
  }

  // Packet 2: PackagesList containing the package with normalized UID (10336)
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(20);
    packet->set_trusted_uid(9999);
    auto* packages = packet->mutable_packages_list();

    auto* pkg = packages->add_packages();
    pkg->set_name("com.example.app");
    pkg->set_uid(kUser0Uid);
  }

  // Packet 3: ProcessTree AFTER PackagesList (User 11 profile)
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(25);
    packet->set_trusted_uid(9999);
    auto* pt = packet->mutable_process_tree();

    auto* pC = pt->add_processes();
    pC->set_pid(kUser11Pid);
    pC->set_ppid(1);
    pC->set_uid(static_cast<uint32_t>(kUser11Uid));
  }

  // Packet 4: FtraceEvents for User 10 and User 11
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(30);
    packet->set_trusted_uid(9999);
    auto* bundle = packet->mutable_ftrace_events();
    bundle->set_cpu(0);

    auto* e1 = bundle->add_event();
    e1->set_timestamp(30);
    e1->set_pid(kUser10Pid);
    auto* rename10 = e1->mutable_task_rename();
    rename10->set_pid(kUser10Pid);
    rename10->set_newcomm("User10BeforePkgList");
    rename10->set_oldcomm("User10BeforePkgList");
    rename10->set_oom_score_adj(0);

    auto* e2 = bundle->add_event();
    e2->set_timestamp(31);
    e2->set_pid(kUser11Pid);
    auto* rename11 = e2->mutable_task_rename();
    rename11->set_pid(kUser11Pid);
    rename11->set_newcomm("User11AfterPkgList");
    rename11->set_oldcomm("User11AfterPkgList");
    rename11->set_oom_score_adj(0);
  }

  std::string serialized = trace.SerializeAsString();
  ASSERT_EQ(
      base::WriteAll(input_file.fd(), serialized.data(), serialized.size()),
      static_cast<ssize_t>(serialized.size()));

  TraceRedactor::Config config;
  auto redactor = TraceRedactor::CreateInstance(config);

  Context context;
  context.package_name = "com.example.app";

  ASSERT_OK(redactor->Redact(input_file.path(), output_file.path(), &context));
  EXPECT_TRUE(context.normalize_uid);

  std::string output_content;
  ASSERT_TRUE(base::ReadFile(output_file.path(), &output_content));

  protos::pbzero::Trace::Decoder output_trace(output_content);

  bool found_user10_rename = false;
  bool found_user11_rename = false;

  for (auto it = output_trace.packet(); it; ++it) {
    protos::pbzero::TracePacket::Decoder p(it->as_bytes());
    if (p.has_ftrace_events()) {
      protos::pbzero::FtraceEventBundle::Decoder bundle(p.ftrace_events());
      for (auto e_it = bundle.event(); e_it; ++e_it) {
        protos::pbzero::FtraceEvent::Decoder e(e_it->as_bytes());
        if (e.has_task_rename()) {
          protos::pbzero::TaskRenameFtraceEvent::Decoder tr(e.task_rename());
          if (tr.newcomm().ToStdString() == "User10BeforePkgList") {
            found_user10_rename = true;
          }
          if (tr.newcomm().ToStdString() == "User11AfterPkgList") {
            found_user11_rename = true;
          }
        }
      }
    }
  }

  EXPECT_TRUE(found_user10_rename);
  EXPECT_TRUE(found_user11_rename);
}

#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
#define MAYBE_RedactsOomScoreAdjUpdateEvents \
  DISABLED_RedactsOomScoreAdjUpdateEvents
#else
#define MAYBE_RedactsOomScoreAdjUpdateEvents RedactsOomScoreAdjUpdateEvents
#endif
TEST(TraceRedactorTest, MAYBE_RedactsOomScoreAdjUpdateEvents) {
  constexpr int32_t kSystemServerPid = 1000;
  constexpr uint32_t kSystemServerUid = 1000;
  constexpr int32_t kTargetAppPid = 7120;
  constexpr uint64_t kTargetAppUid = 10256;
  constexpr int32_t kOtherAppPid = 8200;
  constexpr uint64_t kOtherAppUid = 10257;

  protos::gen::Trace trace;

  // Packet 1: PackagesList
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(10);
    packet->set_trusted_uid(9999);
    auto* packages = packet->mutable_packages_list();

    auto* target_pkg = packages->add_packages();
    target_pkg->set_name("com.example.target");
    target_pkg->set_uid(kTargetAppUid);

    auto* other_pkg = packages->add_packages();
    other_pkg->set_name("com.example.other");
    other_pkg->set_uid(kOtherAppUid);
  }

  // Packet 2: ProcessTree (system_server, target app, non-target app)
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(20);
    packet->set_trusted_uid(9999);
    auto* pt = packet->mutable_process_tree();

    auto* sys_proc = pt->add_processes();
    sys_proc->set_pid(kSystemServerPid);
    sys_proc->set_ppid(1);
    sys_proc->set_uid(kSystemServerUid);

    auto* target_proc = pt->add_processes();
    target_proc->set_pid(kTargetAppPid);
    target_proc->set_ppid(1);
    target_proc->set_uid(static_cast<uint32_t>(kTargetAppUid));

    auto* other_proc = pt->add_processes();
    other_proc->set_pid(kOtherAppPid);
    other_proc->set_ppid(1);
    other_proc->set_uid(static_cast<uint32_t>(kOtherAppUid));
  }

  // Packet 3: FtraceEventBundle with oom_score_adj_update emitted by
  // system_server (outer pid = 1000) for both target and non-target processes.
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(30);
    packet->set_trusted_uid(9999);
    auto* bundle = packet->mutable_ftrace_events();
    bundle->set_cpu(0);

    auto* e1 = bundle->add_event();
    e1->set_timestamp(30);
    e1->set_pid(kSystemServerPid);
    auto* oom1 = e1->mutable_oom_score_adj_update();
    oom1->set_pid(kTargetAppPid);
    oom1->set_comm("pkg.target");
    oom1->set_oom_score_adj(0);

    auto* e2 = bundle->add_event();
    e2->set_timestamp(31);
    e2->set_pid(kSystemServerPid);
    auto* oom2 = e2->mutable_oom_score_adj_update();
    oom2->set_pid(kOtherAppPid);
    oom2->set_comm("pkg.other");
    oom2->set_oom_score_adj(700);
  }

  std::string serialized = trace.SerializeAsString();

  for (bool use_explicit_uid : {false, true}) {
    auto input_file = base::TempFile::Create().ValueOrDie();
    auto output_file = base::TempFile::Create().ValueOrDie();
    ASSERT_EQ(
        base::WriteAll(input_file.fd(), serialized.data(), serialized.size()),
        static_cast<ssize_t>(serialized.size()));

    TraceRedactor::Config config;
    config.verify = false;
    auto redactor = TraceRedactor::CreateInstance(config);

    Context context;
    context.package_name = "com.example.target";
    if (use_explicit_uid) {
      context.package_uid = kTargetAppUid;
      context.normalize_uid = false;
    }

    ASSERT_OK(
        redactor->Redact(input_file.path(), output_file.path(), &context));

    std::string output_content;
    ASSERT_TRUE(base::ReadFile(output_file.path(), &output_content));

    protos::pbzero::Trace::Decoder output_trace(output_content);
    std::vector<std::string> ftrace_events_bytes;
    for (auto it = output_trace.packet(); it; ++it) {
      protos::pbzero::TracePacket::Decoder p(it->as_bytes());
      if (p.has_ftrace_events()) {
        protos::pbzero::FtraceEventBundle::Decoder bundle(p.ftrace_events());
        for (auto e_it = bundle.event(); e_it; ++e_it) {
          ftrace_events_bytes.emplace_back(e_it->as_std_string());
        }
      }
    }

    // Only the target app's oom_score_adj_update FtraceEvent should remain; the
    // stripped non-target FtraceEvent was removed by DropEmptyFtraceEvents.
    ASSERT_EQ(ftrace_events_bytes.size(), 1u);

    protos::pbzero::FtraceEvent::Decoder surviving_event(
        ftrace_events_bytes.front());
    // Outer writer PID (system_server = 1000) was merged to the synthetic
    // per-CPU thread PID, while inner oom_score_adj_update.pid is preserved.
    EXPECT_NE(surviving_event.pid(), static_cast<uint32_t>(kSystemServerPid));
    ASSERT_TRUE(surviving_event.has_oom_score_adj_update());

    protos::pbzero::OomScoreAdjUpdateFtraceEvent::Decoder oom(
        surviving_event.oom_score_adj_update());
    EXPECT_EQ(oom.pid(), kTargetAppPid);
    EXPECT_FALSE(oom.has_comm());
    EXPECT_EQ(oom.oom_score_adj(), 0);
  }
}

TEST(TraceRedactorTest,
     PassSkippedWhenNoPrimitiveShouldExecuteAndRunsWhenActive) {
  class ConditionalAugment final : public DummyAugmentTimestamp<200> {
   public:
    bool ShouldExecute(const Context& ctx) const override {
      return ctx.synthetic_process != nullptr;
    }
  };

  protos::gen::Trace trace;
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(10);
    packet->set_trusted_uid(500);
  }
  std::string serialized = trace.SerializeAsString();

  auto make_redactor = []() {
    auto redactor = std::make_unique<TraceRedactor>();
    auto* pass1 = redactor->add_pass();
    pass1->emplace_collect<DummyCollect>();
    pass1->emplace_augment<DummyAugmentTimestamp<100>>();

    auto* pass2 = redactor->add_pass();
    pass2->emplace_augment<ConditionalAugment>();
    return redactor;
  };

  // Case 1: synthetic_process is null -> Pass 2 has no active primitives and
  // is skipped.
  {
    auto redactor = make_redactor();
    Context context;
    std::string output;
    ASSERT_OK(redactor->RedactBuffer(serialized, &output, &context));

    protos::pbzero::Trace::Decoder decoded(output);
    std::vector<uint64_t> timestamps;
    for (auto it = decoded.packet(); it; ++it) {
      timestamps.push_back(
          protos::pbzero::TracePacket::Decoder(it->as_bytes()).timestamp());
    }
    EXPECT_THAT(timestamps, testing::ElementsAre(10u, 100u));
  }

  // Case 2: synthetic_process is set -> Pass 2 runs ConditionalAugment.
  {
    auto redactor = make_redactor();
    Context context;
    context.synthetic_process = std::make_unique<SyntheticProcess>();
    context.synthetic_process->AddCpuThread();
    std::string output;
    ASSERT_OK(redactor->RedactBuffer(serialized, &output, &context));

    protos::pbzero::Trace::Decoder decoded(output);
    std::vector<uint64_t> timestamps;
    for (auto it = decoded.packet(); it; ++it) {
      timestamps.push_back(
          protos::pbzero::TracePacket::Decoder(it->as_bytes()).timestamp());
    }
    EXPECT_THAT(timestamps, testing::ElementsAre(10u, 100u, 200u));
  }
}

TEST(TraceRedactorTest, CompressedPacketsFail) {
  protos::gen::Trace trace;
  {
    auto* pkt = trace.add_packet();
    pkt->set_trusted_uid(Context::kTracedProbesUid);
    auto* pkg = pkt->mutable_packages_list()->add_packages();
    pkg->set_name("com.example.app");
    pkg->set_uid(10234);
  }
  {
    auto* pkt = trace.add_packet();
    pkt->set_trusted_uid(Context::kTracedProbesUid);
    pkt->set_timestamp(10);
    auto* proc = pkt->mutable_process_tree()->add_processes();
    proc->set_pid(100);
    proc->set_uid(10234);
  }
  {
    auto* pkt = trace.add_packet();
    pkt->set_trusted_uid(Context::kTracedProbesUid);
    pkt->set_compressed_packets("xyz");
  }

  auto redactor = TraceRedactor::CreateInstance(TraceRedactor::Config());
  Context context;
  context.package_name = "com.example.app";
  std::string output;
  auto status =
      redactor->RedactBuffer(trace.SerializeAsString(), &output, &context);
  ASSERT_FALSE(status.ok());
  EXPECT_THAT(status.message(), testing::HasSubstr("compressed"));
}

TEST(TraceRedactorTest, TruncatedTraceFails) {
  protos::gen::Trace trace;
  {
    auto* pkt = trace.add_packet();
    pkt->set_trusted_uid(Context::kTracedProbesUid);
    auto* pkg = pkt->mutable_packages_list()->add_packages();
    pkg->set_name("com.example.app");
    pkg->set_uid(10234);
  }
  {
    auto* pkt = trace.add_packet();
    pkt->set_trusted_uid(Context::kTracedProbesUid);
    pkt->set_timestamp(10);
    auto* proc = pkt->mutable_process_tree()->add_processes();
    proc->set_pid(100);
    proc->set_uid(10234);
  }

  std::string serialized = trace.SerializeAsString();
  serialized.resize(serialized.size() - 5);

  auto redactor = TraceRedactor::CreateInstance(TraceRedactor::Config());
  Context context;
  context.package_name = "com.example.app";
  std::string output;
  auto status = redactor->RedactBuffer(serialized, &output, &context);
  ASSERT_FALSE(status.ok());
  EXPECT_THAT(status.message(), testing::HasSubstr("trailing bytes"));
}

TEST(TraceRedactorTest, MalformedSystemProcessStatsMissingPidFails) {
  protos::gen::Trace trace;
  {
    auto* pkt = trace.add_packet();
    pkt->set_trusted_uid(Context::kTracedProbesUid);
    auto* pkg = pkt->mutable_packages_list()->add_packages();
    pkg->set_name("com.example.app");
    pkg->set_uid(10234);
  }
  {
    auto* pkt = trace.add_packet();
    pkt->set_trusted_uid(Context::kTracedProbesUid);
    pkt->set_timestamp(10);
    auto* proc = pkt->mutable_process_tree()->add_processes();
    proc->set_pid(100);
    proc->set_uid(10234);
  }
  {
    auto* pkt = trace.add_packet();
    pkt->set_trusted_uid(Context::kTracedProbesUid);
    pkt->set_timestamp(20);
    pkt->mutable_process_stats()->add_processes();  // Missing pid.
  }

  auto redactor = TraceRedactor::CreateInstance(TraceRedactor::Config());
  Context context;
  context.package_name = "com.example.app";
  std::string output;
  EXPECT_FALSE(
      redactor->RedactBuffer(trace.SerializeAsString(), &output, &context)
          .ok());
}

namespace {

struct ParsedSuspendResumeEvent {
  uint64_t ts = 0;
  uint32_t pid = 0;
  std::string action;
  uint32_t start = 0;
  int32_t val = 0;

  bool operator==(const ParsedSuspendResumeEvent& other) const {
    return ts == other.ts && pid == other.pid && action == other.action &&
           start == other.start && val == other.val;
  }
};

std::ostream& operator<<(std::ostream& os,
                         const ParsedSuspendResumeEvent& event) {
  return os << "{ts=" << event.ts << ", pid=" << event.pid << ", action=\""
            << event.action << "\", start=" << event.start
            << ", val=" << event.val << "}";
}

void AddSuspendResumeEvent(protos::gen::FtraceEventBundle* bundle,
                           uint64_t ts,
                           uint32_t pid,
                           const char* action,
                           uint32_t start,
                           int32_t val) {
  auto* event = bundle->add_event();
  event->set_timestamp(ts);
  event->set_pid(pid);
  auto* sr = event->mutable_suspend_resume();
  sr->set_action(action);
  sr->set_start(start);
  sr->set_val(val);
}

std::vector<ParsedSuspendResumeEvent> ExtractSuspendResumeEvents(
    const protos::gen::FtraceEventBundle& bundle) {
  std::vector<ParsedSuspendResumeEvent> parsed;
  for (const auto& event : bundle.event()) {
    if (!event.has_suspend_resume()) {
      continue;
    }
    const auto& sr = event.suspend_resume();
    parsed.push_back(ParsedSuspendResumeEvent{
        event.timestamp(), event.pid(), sr.action(), sr.start(), sr.val()});
  }
  return parsed;
}

struct ExtractedTraceFtraceEvents {
  size_t total_events = 0;
  std::vector<ParsedSuspendResumeEvent> suspend_resume_events;
};

ExtractedTraceFtraceEvents ExtractTraceFtraceEvents(
    const std::string& trace_bytes) {
  ExtractedTraceFtraceEvents extracted;
  protos::pbzero::Trace::Decoder output_trace(trace_bytes);
  for (auto it = output_trace.packet(); it; ++it) {
    protos::pbzero::TracePacket::Decoder p(it->as_bytes());
    if (!p.has_ftrace_events()) {
      continue;
    }
    protos::pbzero::FtraceEventBundle::Decoder bundle(p.ftrace_events());
    for (auto e_it = bundle.event(); e_it; ++e_it) {
      ++extracted.total_events;
      protos::pbzero::FtraceEvent::Decoder e(e_it->as_bytes());
      if (!e.has_suspend_resume()) {
        continue;
      }
      protos::pbzero::SuspendResumeFtraceEvent::Decoder sr(e.suspend_resume());
      extracted.suspend_resume_events.push_back(ParsedSuspendResumeEvent{
          e.timestamp(), e.pid(), sr.action().ToStdString(), sr.start(),
          sr.val()});
    }
  }
  return extracted;
}

// Builds a minimal trace containing a target package, a non-app kernel
// autosleep thread, allowed S2RAM/S2idle suspend_resume events, and disallowed
// suspend_resume events emitted on kernel/swapper PIDs.
std::string BuildSuspendResumePipelineTrace(int32_t cpu,
                                            uint64_t target_uid,
                                            int32_t target_pid,
                                            int32_t kernel_pid) {
  constexpr uint32_t kKernelUid = 0;
  protos::gen::Trace trace;

  // Packet 1: PackagesList
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(10);
    packet->set_trusted_uid(Context::kTracedProbesUid);
    auto* target_pkg = packet->mutable_packages_list()->add_packages();
    target_pkg->set_name("com.example.target");
    target_pkg->set_uid(target_uid);
  }

  // Packet 2: ProcessTree (target app and non-app kernel autosleep thread)
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(20);
    packet->set_trusted_uid(Context::kTracedProbesUid);
    auto* pt = packet->mutable_process_tree();

    auto* kernel_proc = pt->add_processes();
    kernel_proc->set_pid(kernel_pid);
    kernel_proc->set_ppid(2);
    kernel_proc->set_uid(kKernelUid);

    auto* target_proc = pt->add_processes();
    target_proc->set_pid(target_pid);
    target_proc->set_ppid(1);
    target_proc->set_uid(static_cast<int32_t>(target_uid));
  }

  // Packet 3: FtraceEventBundle with allowed S2RAM/S2idle and disallowed
  // suspend_resume events emitted by pid 0 and kernel_pid.
  {
    auto* packet = trace.add_packet();
    packet->set_timestamp(30);
    packet->set_trusted_uid(Context::kTracedProbesUid);
    auto* bundle = packet->mutable_ftrace_events();
    bundle->set_cpu(static_cast<uint32_t>(cpu));

    const auto kernel_pid_u32 = static_cast<uint32_t>(kernel_pid);
    // Allowed S2RAM pair (syscore_suspend / syscore_resume)
    AddSuspendResumeEvent(bundle, 30, kernel_pid_u32, "syscore_suspend", 1, 0);
    AddSuspendResumeEvent(bundle, 31, 0, "syscore_suspend", 0, 0);
    AddSuspendResumeEvent(bundle, 32, 0, "syscore_resume", 1, 0);
    AddSuspendResumeEvent(bundle, 33, kernel_pid_u32, "syscore_resume", 0, 0);

    // Allowed S2idle pair (timekeeping_freeze)
    AddSuspendResumeEvent(bundle, 34, kernel_pid_u32, "timekeeping_freeze", 1,
                          7);
    AddSuspendResumeEvent(bundle, 35, 0, "timekeeping_freeze", 0, 7);

    // Disallowed actions (must be dropped with no empty shell remaining)
    AddSuspendResumeEvent(bundle, 36, kernel_pid_u32, "dpm_prepare", 1, 2);
    AddSuspendResumeEvent(bundle, 37, 0, "freeze_processes", 1, 4);
  }

  return trace.SerializeAsString();
}

base::Status RedactTraceToString(const std::string& input_trace,
                                 Context* context,
                                 std::string* output_trace) {
  auto input_file = base::TempFile::Create().ValueOrDie();
  auto output_file = base::TempFile::Create().ValueOrDie();
  if (base::WriteAll(input_file.fd(), input_trace.data(), input_trace.size()) !=
      static_cast<ssize_t>(input_trace.size())) {
    return base::ErrStatus("Failed to write input trace temp file");
  }

  TraceRedactor::Config config;
  config.verify = false;
  auto redactor = TraceRedactor::CreateInstance(config);
  auto status =
      redactor->Redact(input_file.path(), output_file.path(), context);
  if (!status.ok()) {
    return status;
  }

  if (!base::ReadFile(output_file.path(), output_trace)) {
    return base::ErrStatus("Failed to read redacted output trace temp file");
  }
  return base::OkStatus();
}

}  // namespace

class RedactFtraceEventsSuspendResumeTest : public testing::Test {
 protected:
  void SetUp() override {
    transform_.emplace_ftrace_filter<FilterFtraceUsingSuspendResume>();
    transform_.emplace_post_filter_modifier<DoNothing>();
  }

  RedactFtraceEvents transform_;
  Context context_;
};

TEST_F(RedactFtraceEventsSuspendResumeTest,
       AllowsApprovedActionsForKernelAndNonAppPids) {
  protos::gen::TracePacket packet;
  auto* bundle = packet.mutable_ftrace_events();
  bundle->set_cpu(0);

  AddSuspendResumeEvent(bundle, 100, 0, "syscore_suspend", 1, 0);
  AddSuspendResumeEvent(bundle, 101, 555, "syscore_resume", 0, 0);
  AddSuspendResumeEvent(bundle, 102, 555, "timekeeping_freeze", 1, 3);

  auto packet_str = packet.SerializeAsString();
  ASSERT_OK(transform_.Transform(context_, &packet_str));

  protos::gen::TracePacket out_packet;
  ASSERT_TRUE(out_packet.ParseFromString(packet_str));
  ASSERT_TRUE(out_packet.has_ftrace_events());
  EXPECT_EQ(out_packet.ftrace_events().event().size(), 3u);
  EXPECT_THAT(
      ExtractSuspendResumeEvents(out_packet.ftrace_events()),
      testing::ElementsAre(
          ParsedSuspendResumeEvent{100, 0, "syscore_suspend", 1, 0},
          ParsedSuspendResumeEvent{101, 555, "syscore_resume", 0, 0},
          ParsedSuspendResumeEvent{102, 555, "timekeeping_freeze", 1, 3}));
}

TEST_F(RedactFtraceEventsSuspendResumeTest, DropsDisallowedActions) {
  protos::gen::TracePacket packet;
  auto* bundle = packet.mutable_ftrace_events();
  bundle->set_cpu(0);

  AddSuspendResumeEvent(bundle, 100, 555, "dpm_prepare", 1, 0);
  AddSuspendResumeEvent(bundle, 101, 555, "freeze_processes", 1, 0);
  AddSuspendResumeEvent(bundle, 102, 555, "not-allowed", 1, 0);
  // Explicit empty action string is dropped (unlike an unset action field).
  AddSuspendResumeEvent(bundle, 103, 555, "", 1, 0);

  auto packet_str = packet.SerializeAsString();
  ASSERT_OK(transform_.Transform(context_, &packet_str));

  protos::gen::TracePacket out_packet;
  ASSERT_TRUE(out_packet.ParseFromString(packet_str));
  ASSERT_TRUE(out_packet.has_ftrace_events());
  EXPECT_THAT(out_packet.ftrace_events().event(), testing::IsEmpty());
}

TEST_F(RedactFtraceEventsSuspendResumeTest, DefersNonSuspendResumeEvents) {
  protos::gen::TracePacket packet;
  auto* bundle = packet.mutable_ftrace_events();
  bundle->set_cpu(0);

  auto* event = bundle->add_event();
  event->set_timestamp(100);
  event->set_pid(555);
  auto* sched = event->mutable_sched_switch();
  sched->set_prev_pid(555);
  sched->set_prev_comm("kworker");
  sched->set_prev_prio(120);
  sched->set_prev_state(0);
  sched->set_next_pid(0);
  sched->set_next_comm("swapper");
  sched->set_next_prio(120);

  auto packet_str = packet.SerializeAsString();
  ASSERT_OK(transform_.Transform(context_, &packet_str));

  protos::gen::TracePacket out_packet;
  ASSERT_TRUE(out_packet.ParseFromString(packet_str));
  ASSERT_TRUE(out_packet.has_ftrace_events());
  ASSERT_EQ(out_packet.ftrace_events().event().size(), 1u);
  EXPECT_TRUE(out_packet.ftrace_events().event().at(0).has_sched_switch());
}

TEST_F(RedactFtraceEventsSuspendResumeTest, AllowsSuspendResumeWithoutAction) {
  protos::gen::TracePacket packet;
  auto* bundle = packet.mutable_ftrace_events();
  bundle->set_cpu(0);

  auto* event = bundle->add_event();
  event->set_timestamp(100);
  event->set_pid(0);
  auto* sr = event->mutable_suspend_resume();
  sr->set_start(1);
  sr->set_val(0);

  auto packet_str = packet.SerializeAsString();
  ASSERT_OK(transform_.Transform(context_, &packet_str));

  protos::gen::TracePacket out_packet;
  ASSERT_TRUE(out_packet.ParseFromString(packet_str));
  ASSERT_TRUE(out_packet.has_ftrace_events());
  ASSERT_EQ(out_packet.ftrace_events().event().size(), 1u);
  EXPECT_TRUE(out_packet.ftrace_events().event().at(0).has_suspend_resume());
}

namespace {

void VerifyRedactsSuspendResumeEvents(bool use_explicit_uid) {
  constexpr int32_t kCpu = 0;
  constexpr uint64_t kTargetAppUid = 10256;
  constexpr int32_t kTargetAppPid = 7120;
  constexpr int32_t kKernelAutosleepPid = 555;

  const std::string input_trace = BuildSuspendResumePipelineTrace(
      kCpu, kTargetAppUid, kTargetAppPid, kKernelAutosleepPid);

  Context context;
  context.package_name = "com.example.target";
  if (use_explicit_uid) {
    context.package_uid = kTargetAppUid;
    context.normalize_uid = false;
  }

  std::string output_trace;
  ASSERT_OK(RedactTraceToString(input_trace, &context, &output_trace));
  EXPECT_EQ(context.normalize_uid, !use_explicit_uid);
  ASSERT_NE(context.synthetic_process, nullptr);

  const auto expected_synth_pid =
      static_cast<uint32_t>(context.synthetic_process->RunningOn(kCpu));
  ASSERT_NE(expected_synth_pid, static_cast<uint32_t>(kKernelAutosleepPid));

  const auto extracted = ExtractTraceFtraceEvents(output_trace);
  // Only the 6 allowed suspend_resume events should survive; the 2 disallowed
  // events must be dropped with no empty FtraceEvent shells left behind.
  EXPECT_EQ(extracted.total_events, 6u);
  EXPECT_THAT(extracted.suspend_resume_events,
              testing::ElementsAre(
                  ParsedSuspendResumeEvent{30, expected_synth_pid,
                                           "syscore_suspend", 1, 0},
                  ParsedSuspendResumeEvent{31, 0, "syscore_suspend", 0, 0},
                  ParsedSuspendResumeEvent{32, 0, "syscore_resume", 1, 0},
                  ParsedSuspendResumeEvent{33, expected_synth_pid,
                                           "syscore_resume", 0, 0},
                  ParsedSuspendResumeEvent{34, expected_synth_pid,
                                           "timekeeping_freeze", 1, 7},
                  ParsedSuspendResumeEvent{35, 0, "timekeeping_freeze", 0, 7}));
}

}  // namespace

#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
#define MAYBE_RedactsSuspendResumeEvents_PackageNameFallback \
  DISABLED_RedactsSuspendResumeEvents_PackageNameFallback
#else
#define MAYBE_RedactsSuspendResumeEvents_PackageNameFallback \
  RedactsSuspendResumeEvents_PackageNameFallback
#endif
TEST(TraceRedactorTest, MAYBE_RedactsSuspendResumeEvents_PackageNameFallback) {
  VerifyRedactsSuspendResumeEvents(/*use_explicit_uid=*/false);
}

#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
#define MAYBE_RedactsSuspendResumeEvents_ExplicitUid \
  DISABLED_RedactsSuspendResumeEvents_ExplicitUid
#else
#define MAYBE_RedactsSuspendResumeEvents_ExplicitUid \
  RedactsSuspendResumeEvents_ExplicitUid
#endif
TEST(TraceRedactorTest, MAYBE_RedactsSuspendResumeEvents_ExplicitUid) {
  VerifyRedactsSuspendResumeEvents(/*use_explicit_uid=*/true);
}

#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
#define MAYBE_SingleEventMatchesBundled DISABLED_SingleEventMatchesBundled
#else
#define MAYBE_SingleEventMatchesBundled SingleEventMatchesBundled
#endif
TEST(TraceRedactorTest, MAYBE_SingleEventMatchesBundled) {
  constexpr uint64_t kTargetUid = 10100;
  constexpr uint64_t kForeignUid = 10200;
  constexpr int32_t kTargetPid = 1001;
  constexpr int32_t kForeignPid = 2002;
  constexpr uint32_t kCpu = 2;

  std::vector<protos::gen::FtraceEvent> events(4);
  events[0].set_pid(static_cast<uint32_t>(kForeignPid));
  {
    auto* s = events[0].mutable_sched_switch();
    s->set_prev_comm("foreign_app");
    s->set_prev_pid(kForeignPid);
    s->set_prev_prio(120);
    s->set_prev_state(0);
    s->set_next_comm("target_app");
    s->set_next_pid(kTargetPid);
    s->set_next_prio(120);
  }
  events[1].set_pid(static_cast<uint32_t>(kTargetPid));
  {
    auto* w = events[1].mutable_sched_waking();
    w->set_comm("foreign_app");
    w->set_pid(kForeignPid);
    w->set_prio(120);
    w->set_target_cpu(kCpu);
  }
  events[2].set_pid(static_cast<uint32_t>(kTargetPid));
  events[2].mutable_print()->set_buf("C|1001|target_marker|1\n");
  events[3].set_pid(static_cast<uint32_t>(kForeignPid));
  events[3].mutable_print()->set_buf("C|2002|foreign_secret|1\n");

  auto redact = [&](bool single_event) {
    protos::gen::Trace trace;
    {
      auto* pkt = trace.add_packet();
      pkt->set_timestamp(10);
      pkt->set_trusted_uid(Context::kTracedProbesUid);
      auto* pkg = pkt->mutable_packages_list()->add_packages();
      pkg->set_name("com.example.target");
      pkg->set_uid(kTargetUid);
      auto* foreign = pkt->mutable_packages_list()->add_packages();
      foreign->set_name("com.example.foreign");
      foreign->set_uid(kForeignUid);
    }
    {
      auto* pkt = trace.add_packet();
      pkt->set_timestamp(20);
      pkt->set_trusted_uid(Context::kTracedProbesUid);
      auto* pt = pkt->mutable_process_tree();
      auto* p1 = pt->add_processes();
      p1->set_pid(kTargetPid);
      p1->set_ppid(1);
      p1->set_uid(static_cast<int32_t>(kTargetUid));
      auto* p2 = pt->add_processes();
      p2->set_pid(kForeignPid);
      p2->set_ppid(1);
      p2->set_uid(static_cast<int32_t>(kForeignUid));
    }

    if (single_event) {
      for (size_t i = 0; i < events.size(); ++i) {
        auto* pkt = trace.add_packet();
        pkt->set_timestamp(100 + i * 10);
        pkt->set_trusted_uid(Context::kTracedProbesUid);
        *pkt->mutable_ftrace_event() = events[i];
        pkt->mutable_ftrace_event()->set_cpu(kCpu);
      }
    } else {
      auto* pkt = trace.add_packet();
      pkt->set_timestamp(100);
      pkt->set_trusted_uid(Context::kTracedProbesUid);
      auto* bundle = pkt->mutable_ftrace_events();
      bundle->set_cpu(kCpu);
      for (size_t i = 0; i < events.size(); ++i) {
        auto* e = bundle->add_event();
        *e = events[i];
        e->set_timestamp(100 + i * 10);
      }
    }

    std::string out_bytes;
    Context ctx;
    ctx.package_name = "com.example.target";
    EXPECT_TRUE(
        RedactTraceToString(trace.SerializeAsString(), &ctx, &out_bytes).ok());
    EXPECT_EQ(out_bytes.find("foreign_app"), std::string::npos);
    EXPECT_EQ(out_bytes.find("foreign_secret"), std::string::npos);

    protos::gen::Trace out_trace;
    EXPECT_TRUE(out_trace.ParseFromString(out_bytes));
    std::vector<protos::gen::FtraceEvent> out;
    for (const auto& pkt : out_trace.packet()) {
      EXPECT_FALSE(pkt.has_ftrace_event());
      if (!pkt.has_ftrace_events())
        continue;
      for (const auto& ev : pkt.ftrace_events().event()) {
        out.push_back(ev);
      }
    }
    return out;
  };

  auto bundled = redact(false);
  auto single = redact(true);
  ASSERT_FALSE(bundled.empty());
  EXPECT_EQ(single, bundled);
}

}  // namespace perfetto::trace_redaction
