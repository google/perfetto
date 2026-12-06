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

#include "perfetto/tracing/internal/tracing_tls.h"

#include <memory>

#include "perfetto/base/logging.h"
#include "perfetto/tracing/internal/basic_types.h"
#include "perfetto/tracing/internal/data_source_internal.h"

namespace perfetto {
namespace internal {

TracingTLS::~TracingTLS() {
  // Avoid entering trace points while the thread is being torn down.
  // This is the problem: when a thread exits, the at-thread-exit destroys the
  // TracingTLS. As part of that the various TraceWriter for the active data
  // sources are destroyed. A TraceWriter dtor will issue a PostTask on the IPC
  // thread to issue a final flush and unregister its ID with the service.
  // The PostTask, in chromium, might have a trace event that will try to
  // re-enter the tracing system.
  // We fix this by resetting the TLS key to the TracingTLS object that is
  // being destroyed in the platform impl (platform_posix.cc,
  // platform_windows.cc, chromium's platform.cc). We carefully rely on the fact
  // that all the tracing path that will be invoked during thread exit will
  // early out if |is_in_trace_point| == true and will not depend on the other
  // TLS state that has been destroyed.
  is_in_trace_point = true;

  // DestroyAllTraceWriters() destroys the |trace_writer| and the
  // |data_source_custom_tls| of each |per_instance| entry, in both
  // |data_sources_tls| and |track_event_tls|. Call it here, before the member
  // destructors free any DataSourceThreadLocalState.
  // A destructor of a TraceWriter or of a custom state can re-enter a trace
  // point. That trace point reads |root_tls| and then |is_in_trace_point|
  // through the DataSourceThreadLocalState that it cached in
  // DataSource::|tls_state_|, so that state must still be alive.
  // For example, the member destructors free |track_event_tls| first. Then a
  // |trace_writer| in |data_sources_tls| re-enters a track event trace point.
  // That trace point reads |root_tls| from the freed |track_event_tls|.
  DestroyAllTraceWriters();
}

DataSourceThreadLocalState* TracingTLS::GetOrCreateDataSourceTLS(
    size_t ds_index) {
  PERFETTO_DCHECK(ds_index < kMaxDataSources);
  auto& ds_tls = data_sources_tls[ds_index];
  if (!ds_tls)
    ds_tls = std::make_unique<DataSourceThreadLocalState>();
  return ds_tls.get();
}

DataSourceThreadLocalState* TracingTLS::GetOrCreateTrackEventTLS() {
  if (!track_event_tls)
    track_event_tls = std::make_unique<DataSourceThreadLocalState>();
  return track_event_tls.get();
}

void TracingTLS::DestroyAllTraceWriters() {
  auto destroy_all_instances = [](DataSourceThreadLocalState* ds_tls) {
    if (!ds_tls)
      return;
    for (auto& tls_inst : ds_tls->per_instance)
      tls_inst.Reset();
  };
  for (auto& ds_tls : data_sources_tls)
    destroy_all_instances(ds_tls.get());
  destroy_all_instances(track_event_tls.get());
}

}  // namespace internal
}  // namespace perfetto
