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

#ifndef SRC_PROFILING_PERF_SPE_SCRUBBER_H_
#define SRC_PROFILING_PERF_SPE_SCRUBBER_H_

#include <stddef.h>
#include <stdint.h>

namespace perfetto::profiling {

// Walks an ARM Statistical Profiling Extension (SPE) raw AUX buffer in place
// and overwrites DATA_VA (address packet index 2) and DATA_PA (address packet
// index 3) packets with ARM SPE PAD bytes (0x00), preserving all other packets
// (PC, TGT, latency counters, events, data source, context, timestamp,
// operation type, and END).
void ScrubSpeDataAddresses(uint8_t* buf, size_t len);

}  // namespace perfetto::profiling

#endif  // SRC_PROFILING_PERF_SPE_SCRUBBER_H_
