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

#ifndef SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_GPU_GRAPH_SEQUENCE_STATE_H_
#define SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_GPU_GRAPH_SEQUENCE_STATE_H_

#include <cstdint>

#include "perfetto/ext/base/flat_hash_map.h"
#include "src/trace_processor/importers/proto/packet_sequence_state_generation.h"
#include "src/trace_processor/tables/profiler_tables_py.h"

namespace perfetto::trace_processor {

class TraceProcessorContext;

// Per-incremental-state cache mapping sequence-scoped InternedGpuGraph and
// InternedGpuGraphNode IIDs to their materialized rows in gpu_graph and
// gpu_graph_node.
//
// Lives on `IncrementalState` so distinct packet sequences and
// SEQ_INCREMENTAL_STATE_CLEARED intervals each get their own IID namespace.
struct GpuGraphSequenceState : PacketSequenceStateGeneration::CustomState {
  explicit GpuGraphSequenceState(TraceProcessorContext*);
  ~GpuGraphSequenceState() override;

  base::FlatHashMap<uint64_t, tables::GpuGraphTable::Id> graphs;
  base::FlatHashMap<uint64_t, tables::GpuGraphNodeTable::Id> nodes;
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_GPU_GRAPH_SEQUENCE_STATE_H_
