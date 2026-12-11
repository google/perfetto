/*
 * Copyright (C) 2023 The Android Open Source Project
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

#ifndef INCLUDE_PERFETTO_PUBLIC_TRACING_SESSION_H_
#define INCLUDE_PERFETTO_PUBLIC_TRACING_SESSION_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include "perfetto/public/abi/backend_type.h"
#include "perfetto/public/abi/heap_buffer.h"
#include "perfetto/public/abi/tracing_session_abi.h"
#include "perfetto/public/compiler.h"
#include "perfetto/public/pb_msg.h"
#include "perfetto/public/protos/config/data_source_config.pzc.h"
#include "perfetto/public/protos/config/trace_config.pzc.h"
#include "perfetto/public/protos/config/track_event/track_event_config.pzc.h"

// Helpers to create and configure tracing sessions from C.
//
// Full custom configs can be built directly with PerfettoHeapBuffer and the
// generated perfetto_protos_TraceConfig* accessors included above. For common
// sessions, PerfettoTraceConfigArgs avoids writing protobuf boilerplate by
// hand.

enum {
  // Default incremental state clear period used by PerfettoTraceConfigArgs for
  // ring-buffer sessions.
  PERFETTO_TRACE_CONFIG_DEFAULT_INCREMENTAL_STATE_CLEAR_PERIOD_MS = 5000,
};

// Arguments for PerfettoTraceConfigWrite() and
// PerfettoTracingSessionSetupWithArgs(). This struct is not ABI-stable, so
// fields can be added and rearranged. Always initialize with
// PERFETTO_TRACE_CONFIG_ARGS_INIT().
struct PerfettoTraceConfigArgs {
  // Size of the single trace buffer in KiB. 0 leaves buffer_size_kb unset.
  uint32_t buffer_size_kb;
  // enum perfetto_protos_TraceConfig_BufferConfig_FillPolicy. 0 leaves it unset
  // (service default is RING_BUFFER).
  uint32_t buffer_fill_policy;
  // Session stop timeout in ms. 0 leaves duration_ms unset.
  uint32_t duration_ms;
  // Periodic file drain interval in ms. 0 leaves it unset.
  uint32_t file_write_period_ms;
  // Maximum trace file size in bytes when writing to a file. 0 leaves it unset.
  uint64_t max_file_size_bytes;
  // Periodic producer flush interval in ms. 0 leaves it unset.
  uint32_t flush_period_ms;
  // Periodic incremental state clear interval in ms. Defaults to
  // PERFETTO_TRACE_CONFIG_DEFAULT_INCREMENTAL_STATE_CLEAR_PERIOD_MS so
  // ring-buffer overruns recover interned state. Ignored when
  // buffer_fill_policy is DISCARD. Set to 0 to omit incremental_state_config.
  uint32_t incremental_state_clear_period_ms;
  // When true, adds a "track_event" data source entry. Also implied when any of
  // the category/tag filter arrays below is non-NULL.
  bool enable_track_event;
  // Optional NULL-terminated arrays of category/tag filter globs.
  const char* const* enabled_categories;
  const char* const* disabled_categories;
  const char* const* enabled_tags;
  const char* const* disabled_tags;
};

#define PERFETTO_TRACE_CONFIG_ARGS_INIT()                           \
  {0,                                                               \
   0,                                                               \
   0,                                                               \
   0,                                                               \
   0,                                                               \
   0,                                                               \
   PERFETTO_TRACE_CONFIG_DEFAULT_INCREMENTAL_STATE_CLEAR_PERIOD_MS, \
   false,                                                           \
   PERFETTO_NULL,                                                   \
   PERFETTO_NULL,                                                   \
   PERFETTO_NULL,                                                   \
   PERFETTO_NULL}

static inline void PerfettoIAppendCStrList(struct PerfettoPbMsg* msg,
                                           int32_t field_id,
                                           const char* const* items) {
  if (!items) {
    return;
  }
  for (size_t i = 0; items[i] != PERFETTO_NULL; i++) {
    PerfettoPbMsgAppendCStrField(msg, field_id, items[i]);
  }
}

// Populates `cfg` from `args`. Callers that need extra TraceConfig fields can
// call this first and append additional fields to `cfg` before finalizing.
static inline void PerfettoTraceConfigWrite(
    struct perfetto_protos_TraceConfig* cfg,
    const struct PerfettoTraceConfigArgs* args) {
  if (!cfg || !args) {
    return;
  }
  if (args->buffer_size_kb > 0 || args->buffer_fill_policy != 0) {
    struct perfetto_protos_TraceConfig_BufferConfig buf;
    perfetto_protos_TraceConfig_begin_buffers(cfg, &buf);
    if (args->buffer_size_kb > 0) {
      perfetto_protos_TraceConfig_BufferConfig_set_size_kb(
          &buf, args->buffer_size_kb);
    }
    if (args->buffer_fill_policy != 0) {
      perfetto_protos_TraceConfig_BufferConfig_set_fill_policy(
          &buf, PERFETTO_STATIC_CAST(
                    enum perfetto_protos_TraceConfig_BufferConfig_FillPolicy,
                    args->buffer_fill_policy));
    }
    perfetto_protos_TraceConfig_end_buffers(cfg, &buf);
  }
  if (args->duration_ms > 0) {
    perfetto_protos_TraceConfig_set_duration_ms(cfg, args->duration_ms);
  }
  if (args->file_write_period_ms > 0) {
    perfetto_protos_TraceConfig_set_file_write_period_ms(
        cfg, args->file_write_period_ms);
  }
  if (args->max_file_size_bytes > 0) {
    perfetto_protos_TraceConfig_set_max_file_size_bytes(
        cfg, args->max_file_size_bytes);
  }
  if (args->flush_period_ms > 0) {
    perfetto_protos_TraceConfig_set_flush_period_ms(cfg, args->flush_period_ms);
  }
  if (args->incremental_state_clear_period_ms > 0 &&
      args->buffer_fill_policy !=
          perfetto_protos_TraceConfig_BufferConfig_DISCARD) {
    struct perfetto_protos_TraceConfig_IncrementalStateConfig is_cfg;
    perfetto_protos_TraceConfig_begin_incremental_state_config(cfg, &is_cfg);
    perfetto_protos_TraceConfig_IncrementalStateConfig_set_clear_period_ms(
        &is_cfg, args->incremental_state_clear_period_ms);
    perfetto_protos_TraceConfig_end_incremental_state_config(cfg, &is_cfg);
  }
  if (args->enable_track_event || args->enabled_categories ||
      args->disabled_categories || args->enabled_tags || args->disabled_tags) {
    struct perfetto_protos_TraceConfig_DataSource ds;
    struct perfetto_protos_DataSourceConfig ds_cfg;
    perfetto_protos_TraceConfig_begin_data_sources(cfg, &ds);
    perfetto_protos_TraceConfig_DataSource_begin_config(&ds, &ds_cfg);
    perfetto_protos_DataSourceConfig_set_cstr_name(&ds_cfg, "track_event");
    if (args->enabled_categories || args->disabled_categories ||
        args->enabled_tags || args->disabled_tags) {
      struct perfetto_protos_TrackEventConfig te_cfg;
      perfetto_protos_DataSourceConfig_begin_track_event_config(&ds_cfg,
                                                                &te_cfg);
      PerfettoIAppendCStrList(
          &te_cfg.msg,
          perfetto_protos_TrackEventConfig_enabled_categories_field_number,
          args->enabled_categories);
      PerfettoIAppendCStrList(
          &te_cfg.msg,
          perfetto_protos_TrackEventConfig_disabled_categories_field_number,
          args->disabled_categories);
      PerfettoIAppendCStrList(
          &te_cfg.msg,
          perfetto_protos_TrackEventConfig_enabled_tags_field_number,
          args->enabled_tags);
      PerfettoIAppendCStrList(
          &te_cfg.msg,
          perfetto_protos_TrackEventConfig_disabled_tags_field_number,
          args->disabled_tags);
      perfetto_protos_DataSourceConfig_end_track_event_config(&ds_cfg, &te_cfg);
    }
    perfetto_protos_TraceConfig_DataSource_end_config(&ds, &ds_cfg);
    perfetto_protos_TraceConfig_end_data_sources(cfg, &ds);
  }
}

static inline struct PerfettoTracingSessionImpl* PerfettoTracingSessionCreate(
    PerfettoBackendTypes backend) {
  if (backend == PERFETTO_BACKEND_IN_PROCESS) {
    return PerfettoTracingSessionInProcessCreate();
  }
  if (backend == PERFETTO_BACKEND_SYSTEM) {
    return PerfettoTracingSessionSystemCreate();
  }
  return PERFETTO_NULL;
}

// Serializes `args` into a TraceConfig and calls
// PerfettoTracingSessionSetupWithFd(). Returns enum
// PerfettoTracingSessionStatus.
static inline uint32_t PerfettoTracingSessionSetupWithArgs(
    struct PerfettoTracingSessionImpl* session,
    const struct PerfettoTraceConfigArgs* args,
    int fd) {
  struct PerfettoPbMsgWriter writer;
  struct PerfettoHeapBuffer* hb;
  struct perfetto_protos_TraceConfig cfg;
  size_t cfg_size;
  void* cfg_buf;
  uint32_t status;

  if (!session || !args) {
    return PERFETTO_TRACING_SESSION_ERROR_INVALID_ARG;
  }

  hb = PerfettoHeapBufferCreate(&writer);
  PerfettoPbMsgInit(&cfg.msg, &writer);
  PerfettoTraceConfigWrite(&cfg, args);
  PerfettoPbMsgFinalize(&cfg.msg);

  cfg_size = PerfettoPbMsgWriterGetWrittenSize(&writer);
  if (cfg_size == 0) {
    PerfettoHeapBufferDestroy(hb, &writer);
    return PerfettoTracingSessionSetupWithFd(session, PERFETTO_NULL, 0, fd);
  }
  cfg_buf = malloc(cfg_size);
  if (!cfg_buf) {
    PerfettoHeapBufferDestroy(hb, &writer);
    return PERFETTO_TRACING_SESSION_ERROR_INVALID_ARG;
  }
  PerfettoHeapBufferCopyInto(hb, &writer, cfg_buf, cfg_size);
  PerfettoHeapBufferDestroy(hb, &writer);

  status = PerfettoTracingSessionSetupWithFd(session, cfg_buf, cfg_size, fd);
  free(cfg_buf);
  return status;
}

#endif  // INCLUDE_PERFETTO_PUBLIC_TRACING_SESSION_H_
