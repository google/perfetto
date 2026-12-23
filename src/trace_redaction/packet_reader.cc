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

#include "src/trace_redaction/packet_reader.h"

#include <cstdint>

#include "perfetto/protozero/proto_utils.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "src/trace_redaction/proto_util.h"

#include "protos/perfetto/trace/ftrace/ftrace_event.pbzero.h"
#include "protos/perfetto/trace/ftrace/ftrace_event_bundle.pbzero.h"
#include "protos/perfetto/trace/trace.pbzero.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"

namespace perfetto::trace_redaction {
namespace {

using protos::pbzero::FtraceEvent;
using protos::pbzero::FtraceEventBundle;
using protos::pbzero::Trace;
using protos::pbzero::TracePacket;

// A packet with a single ftrace event.
struct EventPacket {
  protozero::Field event{};
  protozero::Field timestamp{};
  uint32_t cpu = 0;
  bool previous_packet_dropped = false;
  // The remaining fields of the packet, serialized.
  std::string other_fields;
};

// Returns false if |packet| has no single ftrace event.
bool ParseEventPacket(protozero::ConstBytes packet, EventPacket* out) {
  protozero::ProtoDecoder decoder(packet);
  out->event = decoder.FindField(TracePacket::kFtraceEventFieldNumber);
  if (!out->event.valid() ||
      out->event.type() !=
          protozero::proto_utils::ProtoWireType::kLengthDelimited) {
    return false;
  }
  protozero::ProtoDecoder event(out->event.as_bytes());
  out->cpu = event.FindField(FtraceEvent::kCpuFieldNumber).as_uint32();
  out->timestamp = {};
  out->previous_packet_dropped = false;
  out->other_fields.clear();
  for (auto field = decoder.ReadField(); field.valid();
       field = decoder.ReadField()) {
    if (field.id() == TracePacket::kFtraceEventFieldNumber)
      continue;
    if (field.id() == TracePacket::kTimestampFieldNumber) {
      out->timestamp = field;
      continue;
    }
    if (field.id() == TracePacket::kPreviousPacketDroppedFieldNumber)
      out->previous_packet_dropped = field.as_bool();
    field.SerializeAndAppendTo(&out->other_fields);
  }
  return true;
}

void AppendEvent(const EventPacket& packet, FtraceEventBundle* bundle) {
  auto* event = bundle->add_event();
  if (packet.timestamp.valid())
    event->set_timestamp(packet.timestamp.as_uint64());
  protozero::ProtoDecoder decoder(packet.event.as_bytes());
  for (auto field = decoder.ReadField(); field.valid();
       field = decoder.ReadField()) {
    if (field.id() != FtraceEvent::kCpuFieldNumber)
      proto_util::AppendField(field, event);
  }
}

}  // namespace

PacketReader::PacketReader(std::string_view trace)
    : trace_(trace.data(), trace.size()) {
  ReadNext();
}

void PacketReader::ReadNext() {
  do {
    next_ = trace_.ReadField();
  } while (next_.valid() && next_.id() != Trace::kPacketFieldNumber);
}

bool PacketReader::Next(protozero::ConstBytes* packet) {
  if (!next_.valid())
    return false;

  EventPacket first;
  if (!ParseEventPacket(next_.as_bytes(), &first)) {
    *packet = next_.as_bytes();
    ReadNext();
    return true;
  }

  protozero::HeapBuffered<TracePacket> message;
  message->AppendRawProtoBytes(first.other_fields.data(),
                               first.other_fields.size());
  auto* bundle = message->set_ftrace_events();
  bundle->set_cpu(first.cpu);
  // The bundle that says where the data of this cpu starts can be overwritten
  // in a ring buffer. As in trace_processor, use the first event left.
  if (first.previous_packet_dropped && first.timestamp.valid())
    bundle->set_previous_bundle_end_timestamp(first.timestamp.as_uint64());
  AppendEvent(first, bundle);

  // Fields such as |interned_data| or |sequence_flags| apply from their packet
  // on, so an event can join only if all its other fields are the same.
  EventPacket event;
  for (ReadNext(); next_.valid(); ReadNext()) {
    if (!ParseEventPacket(next_.as_bytes(), &event) || event.cpu != first.cpu ||
        event.other_fields != first.other_fields) {
      break;
    }
    AppendEvent(event, bundle);
  }

  bundled_packet_ = message.SerializeAsString();
  *packet = {reinterpret_cast<const uint8_t*>(bundled_packet_.data()),
             bundled_packet_.size()};
  return true;
}

}  // namespace perfetto::trace_redaction
