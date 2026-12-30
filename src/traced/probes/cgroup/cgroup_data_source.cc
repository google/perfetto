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

#include "src/traced/probes/cgroup/cgroup_data_source.h"

#include <cstdint>
#include <optional>
#include <utility>

#include "perfetto/base/logging.h"
#include "perfetto/base/task_runner.h"
#include "perfetto/base/time.h"
#include "perfetto/ext/tracing/core/trace_writer.h"
#include "perfetto/tracing/core/data_source_config.h"
#include "protos/perfetto/config/linux/cgroup_config.pbzero.h"
#include "protos/perfetto/trace/linux/memcg_stats.pbzero.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"

namespace perfetto {
namespace {

// When recording on events, the shortest time between two recordings.
constexpr uint32_t kMinEventPeriodMs = 100;

}  // namespace

// static
const ProbesDataSource::Descriptor CgroupDataSource::descriptor = {
    "linux.cgroup",
    Descriptor::kFlagsNone,
    nullptr,
};

CgroupDataSource::CgroupDataSource(const DataSourceConfig& ds_config,
                                   base::TaskRunner* task_runner,
                                   TracingSessionID session_id,
                                   std::unique_ptr<TraceWriter> writer)
    : ProbesDataSource(session_id, &descriptor),
      task_runner_(task_runner),
      writer_(std::move(writer)),
      weak_factory_(this) {
  protos::pbzero::CgroupConfig::Decoder config(ds_config.cgroup_config_raw());
  if (!config.has_memcg_config()) {
    PERFETTO_ELOG("linux.cgroup: no memcg_config, nothing to record");
    return;
  }
  std::optional<MemcgReader::Config> memcg_config =
      MemcgReader::Config::Create(config.memcg_config());
  if (!memcg_config.has_value()) {
    PERFETTO_ELOG("linux.cgroup: invalid memcg_config, nothing to record");
    return;
  }
  memcg_reader_.emplace(std::move(*memcg_config));
}

CgroupDataSource::~CgroupDataSource() {
  if (watching_events_)
    task_runner_->RemoveFileDescriptorWatch(memcg_reader_->events_fd());
  if (watching_hierarchy_)
    task_runner_->RemoveFileDescriptorWatch(memcg_reader_->hierarchy_fd());
}

void CgroupDataSource::Start() {
  if (!memcg_reader_.has_value())
    return;
  Tick();
  WatchEvents();

  // Unlike for the events, new cgroups are looked for without a rate limit:
  // a new cgroup isn't watched for events until then.
  if (int fd = memcg_reader_->hierarchy_fd(); fd >= 0) {
    task_runner_->AddFileDescriptorWatch(
        fd, [weak_this = weak_factory_.GetWeakPtr()] {
          if (weak_this)
            weak_this->WriteStats(What::kNewCgroups);
        });
    watching_hierarchy_ = true;
  }
}

bool CgroupDataSource::WriteStats(What what) {
  // Use a single timestamp per packet for simplicity.
  auto start_ts = static_cast<uint64_t>(base::GetBootTimeNs().count());

  // Only write a packet if there are values to record.
  TraceWriter::TracePacketHandle packet;
  auto lazy_out = [&] {
    packet = writer_->NewTracePacket();
    packet->set_timestamp(start_ts);
    return packet->set_memcg_stats();
  };
  switch (what) {
    case What::kCgroupsWithEvents:
      return memcg_reader_->ReadEvents(lazy_out);
    case What::kNewCgroups:
      return memcg_reader_->ReadNewCgroups(lazy_out);
    case What::kAllCgroups:
      break;
  }
  memcg_reader_->Read(lazy_out);
  return true;
}

void CgroupDataSource::Tick() {
  WriteStats(What::kAllCgroups);

  // Repost if periodic.
  uint32_t period_ms = memcg_reader_->config().poll_period_ms;
  if (period_ms == 0)
    return;
  auto now_ms = static_cast<uint64_t>(base::GetWallTimeMs().count());
  auto delay_ms = static_cast<uint32_t>(period_ms - (now_ms % period_ms));
  task_runner_->PostDelayedTask(
      [weak_this = weak_factory_.GetWeakPtr()] {
        if (weak_this)
          weak_this->Tick();
      },
      delay_ms);
}

void CgroupDataSource::WatchEvents() {
  int fd = memcg_reader_->events_fd();
  if (fd < 0)
    return;
  task_runner_->AddFileDescriptorWatch(
      fd, [weak_this = weak_factory_.GetWeakPtr()] {
        if (weak_this)
          weak_this->OnEvents();
      });
  watching_events_ = true;
}

void CgroupDataSource::OnEvents() {
  // The fd also wakes us up without events, when a watch is removed.
  if (!WriteStats(What::kCgroupsWithEvents))
    return;

  // Rate limit: stop watching the fd for a while. The events that happen in
  // the meantime stay queued in it, so they're recorded once we resume.
  task_runner_->RemoveFileDescriptorWatch(memcg_reader_->events_fd());
  watching_events_ = false;
  task_runner_->PostDelayedTask(
      [weak_this = weak_factory_.GetWeakPtr()] {
        if (weak_this)
          weak_this->WatchEvents();
      },
      kMinEventPeriodMs);
}

void CgroupDataSource::Flush(FlushRequestID, std::function<void()> callback) {
  // Record the events that are still queued (e.g. while rate limited), so that
  // the last ones before the trace is stopped or saved aren't lost.
  if (memcg_reader_.has_value()) {
    WriteStats(What::kNewCgroups);
    WriteStats(What::kCgroupsWithEvents);
  }
  writer_->Flush(std::move(callback));
}

}  // namespace perfetto
