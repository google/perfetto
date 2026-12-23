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

#ifndef SRC_TRACE_REDACTION_PACKET_READER_H_
#define SRC_TRACE_REDACTION_PACKET_READER_H_

#include <cstddef>
#include <string>
#include <string_view>

#include "perfetto/protozero/field.h"
#include "perfetto/protozero/proto_decoder.h"

namespace perfetto::trace_redaction {

// Reads the packets of a trace for the collect and transform primitives.
//
// The primitives look for ftrace events only in |ftrace_events| bundles. So
// packets with a single |ftrace_event| are returned as bundles. Consecutive
// events of a cpu share one bundle, because one bundle per event makes the
// redaction slower and the output bigger.
class PacketReader {
 public:
  explicit PacketReader(std::string_view trace);

  // Returns false at the end of the trace. |packet| is valid until the next
  // call.
  bool Next(protozero::ConstBytes* packet);

  // Size of the data after the last valid packet. Call only after Next()
  // returned false.
  size_t bytes_left() const { return trace_.bytes_left(); }

 private:
  // Sets |next_| to the next packet, or makes it invalid at the end.
  void ReadNext();

  protozero::ProtoDecoder trace_;
  protozero::Field next_{};
  // Backs the packet returned by Next() if it was built from single events.
  std::string bundled_packet_;
};

}  // namespace perfetto::trace_redaction

#endif  // SRC_TRACE_REDACTION_PACKET_READER_H_
