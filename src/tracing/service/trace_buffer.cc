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

#include "src/tracing/service/trace_buffer.h"

#include <stddef.h>

namespace perfetto {

TraceBuffer::~TraceBuffer() = default;

bool TraceBuffer::supports_tracing_v2() const {
  return false;
}

bool TraceBuffer::CopyChunkV2Untrusted(const PacketSequenceProperties&,
                                       const protozero::ConstBytes*,
                                       size_t,
                                       bool,
                                       bool) {
  return false;
}

void TraceBuffer::RecordChunkV2DataLoss(ProducerID, WriterID) {}

void TraceBuffer::OnWriteCheckpoint() {}

void TraceBuffer::MaybeCompact() {}

TraceBufferProtoVms* TraceBuffer::protovms() {
  return nullptr;
}

void TraceBuffer::ClearMaxRetentionMs() {}

TraceBuffer_WriterStats::ChunkUsage* TraceBuffer_WriterStats::InsertNewKey(
    ProducerAndWriterID key) {
  return map_.Insert(key, {}).first;
}

}  // namespace perfetto
