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

#include "perfetto/tracing/track_event_state_tracker.h"

#include <cstdint>
#include <string>
#include <vector>

#include "perfetto/protozero/scattered_heap_buffer.h"
#include "perfetto/tracing/internal/track_event_internal.h"
#include "protos/perfetto/trace/clock_snapshot.pbzero.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"
#include "protos/perfetto/trace/trace_packet_defaults.pbzero.h"
#include "protos/perfetto/trace/track_event/track_descriptor.pbzero.h"
#include "protos/perfetto/trace/track_event/track_event.pbzero.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace {

using internal::TrackEventIncrementalState;

struct RecordedEvent {
  std::string name;
  uint64_t timestamp_ns;
  uint64_t duration_ns;
  size_t stack_depth;
};

class TestDelegate : public TrackEventStateTracker::Delegate {
 public:
  TrackEventStateTracker::SessionState* GetSessionState() override {
    return &session_state;
  }

  void OnTrackUpdated(TrackEventStateTracker::Track&) override {}

  void OnTrackEvent(
      const TrackEventStateTracker::Track&,
      const TrackEventStateTracker::ParsedTrackEvent& event) override {
    events.push_back({event.name.ToStdString(), event.timestamp_ns,
                      event.duration_ns, event.stack_depth});
  }

  TrackEventStateTracker::SessionState session_state;
  std::vector<RecordedEvent> events;
};

void ProcessPacket(
    TestDelegate& delegate,
    TrackEventStateTracker::SequenceState& sequence_state,
    protozero::HeapBuffered<protos::pbzero::TracePacket>& packet) {
  std::vector<uint8_t> bytes = packet.SerializeAsArray();
  protos::pbzero::TracePacket::Decoder decoder(bytes.data(), bytes.size());
  TrackEventStateTracker::ProcessTracePacket(delegate, sequence_state, decoder);
}

void AddClock(protos::pbzero::ClockSnapshot* snapshot,
              uint32_t clock_id,
              uint64_t timestamp,
              bool is_incremental,
              uint64_t unit_multiplier_ns) {
  auto* clock = snapshot->add_clocks();
  clock->set_clock_id(clock_id);
  clock->set_timestamp(timestamp);
  clock->set_is_incremental(is_incremental);
  if (unit_multiplier_ns != 0)
    clock->set_unit_multiplier_ns(unit_multiplier_ns);
}

TEST(TrackEventStateTrackerTest, IncrementalAndAbsoluteWithUnitMultiplier) {
  TestDelegate delegate;
  TrackEventStateTracker::SequenceState sequence_state;

  // Initial state clear with both incremental and absolute scaled clocks.
  {
    protozero::HeapBuffered<protos::pbzero::TracePacket> packet;
    packet->set_trusted_packet_sequence_id(1);
    packet->set_sequence_flags(
        protos::pbzero::TracePacket::SEQ_INCREMENTAL_STATE_CLEARED);
    auto* snapshot = packet->set_clock_snapshot();
    AddClock(snapshot, TrackEventIncrementalState::kClockIdIncremental, 1000,
             true, 1000);
    AddClock(snapshot, TrackEventIncrementalState::kClockIdAbsolute, 1000,
             false, 1000);
    packet->set_trace_packet_defaults()->set_timestamp_clock_id(
        TrackEventIncrementalState::kClockIdIncremental);
    ProcessPacket(delegate, sequence_state, packet);
  }

  // Incremental SLICE_BEGIN at (1000 + 5) * 1000 = 1005000 ns.
  {
    protozero::HeapBuffered<protos::pbzero::TracePacket> packet;
    packet->set_trusted_packet_sequence_id(1);
    packet->set_timestamp(5);
    auto* te = packet->set_track_event();
    te->set_type(protos::pbzero::TrackEvent::TYPE_SLICE_BEGIN);
    te->set_name("Slice");
    ProcessPacket(delegate, sequence_state, packet);
  }

  // Out-of-order INSTANT on kClockIdAbsolute at 1002 * 1000 = 1002000 ns.
  // This must not overwrite the incremental clock state.
  {
    protozero::HeapBuffered<protos::pbzero::TracePacket> packet;
    packet->set_trusted_packet_sequence_id(1);
    packet->set_timestamp(1002);
    packet->set_timestamp_clock_id(
        TrackEventIncrementalState::kClockIdAbsolute);
    auto* te = packet->set_track_event();
    te->set_type(protos::pbzero::TrackEvent::TYPE_INSTANT);
    te->set_name("OutOfOrder");
    ProcessPacket(delegate, sequence_state, packet);
  }

  // Incremental SLICE_END at (1005 + 10) * 1000 = 1015000 ns, duration 10000
  // ns.
  {
    protozero::HeapBuffered<protos::pbzero::TracePacket> packet;
    packet->set_trusted_packet_sequence_id(1);
    packet->set_timestamp(10);
    packet->set_track_event()->set_type(
        protos::pbzero::TrackEvent::TYPE_SLICE_END);
    ProcessPacket(delegate, sequence_state, packet);
  }

  ASSERT_EQ(delegate.events.size(), 3u);
  EXPECT_EQ(delegate.events[0].name, "Slice");
  EXPECT_EQ(delegate.events[0].timestamp_ns, 1005000u);
  EXPECT_EQ(delegate.events[0].duration_ns, 0u);
  EXPECT_EQ(delegate.events[0].stack_depth, 0u);

  EXPECT_EQ(delegate.events[1].name, "OutOfOrder");
  EXPECT_EQ(delegate.events[1].timestamp_ns, 1002000u);
  EXPECT_EQ(delegate.events[1].stack_depth, 1u);

  EXPECT_EQ(delegate.events[2].timestamp_ns, 1015000u);
  EXPECT_EQ(delegate.events[2].duration_ns, 10000u);
  EXPECT_EQ(delegate.events[2].stack_depth, 0u);
}

TEST(TrackEventStateTrackerTest, AbsoluteDefaultClockWithUnitMultiplier) {
  TestDelegate delegate;
  TrackEventStateTracker::SequenceState sequence_state;

  {
    protozero::HeapBuffered<protos::pbzero::TracePacket> packet;
    packet->set_trusted_packet_sequence_id(1);
    packet->set_sequence_flags(
        protos::pbzero::TracePacket::SEQ_INCREMENTAL_STATE_CLEARED);
    AddClock(packet->set_clock_snapshot(),
             TrackEventIncrementalState::kClockIdAbsolute, 100, false, 1000);
    packet->set_trace_packet_defaults()->set_timestamp_clock_id(
        TrackEventIncrementalState::kClockIdAbsolute);
    ProcessPacket(delegate, sequence_state, packet);
  }

  {
    protozero::HeapBuffered<protos::pbzero::TracePacket> packet;
    packet->set_trusted_packet_sequence_id(1);
    packet->set_timestamp(200);
    auto* te = packet->set_track_event();
    te->set_type(protos::pbzero::TrackEvent::TYPE_SLICE_BEGIN);
    te->set_name("AbsSlice");
    ProcessPacket(delegate, sequence_state, packet);
  }

  {
    protozero::HeapBuffered<protos::pbzero::TracePacket> packet;
    packet->set_trusted_packet_sequence_id(1);
    packet->set_timestamp(250);
    packet->set_track_event()->set_type(
        protos::pbzero::TrackEvent::TYPE_SLICE_END);
    ProcessPacket(delegate, sequence_state, packet);
  }

  ASSERT_EQ(delegate.events.size(), 2u);
  EXPECT_EQ(delegate.events[0].timestamp_ns, 200000u);
  EXPECT_EQ(delegate.events[1].timestamp_ns, 250000u);
  EXPECT_EQ(delegate.events[1].duration_ns, 50000u);
}

TEST(TrackEventStateTrackerTest, CustomIncrementalClocksAndStateClear) {
  constexpr uint32_t kCustomClockNs = 70;
  constexpr uint32_t kCustomClockScaled = 71;

  TestDelegate delegate;
  TrackEventStateTracker::SequenceState sequence_state;

  {
    protozero::HeapBuffered<protos::pbzero::TracePacket> packet;
    packet->set_trusted_packet_sequence_id(1);
    packet->set_sequence_flags(
        protos::pbzero::TracePacket::SEQ_INCREMENTAL_STATE_CLEARED);
    auto* snapshot = packet->set_clock_snapshot();
    // Unset unit_multiplier_ns defaults to 1 ns.
    AddClock(snapshot, kCustomClockNs, 500, true, 0);
    AddClock(snapshot, kCustomClockScaled, 10, true, 250);
    packet->set_trace_packet_defaults()->set_timestamp_clock_id(kCustomClockNs);
    ProcessPacket(delegate, sequence_state, packet);
  }

  // Event on default clock 70 at 500 + 20 = 520 ns.
  {
    protozero::HeapBuffered<protos::pbzero::TracePacket> packet;
    packet->set_trusted_packet_sequence_id(1);
    packet->set_timestamp(20);
    auto* te = packet->set_track_event();
    te->set_type(protos::pbzero::TrackEvent::TYPE_INSTANT);
    te->set_name("DefaultCustom");
    ProcessPacket(delegate, sequence_state, packet);
  }

  // Non-TrackEvent packet advances clock 71 to (10 + 4) * 250 = 3500 ns.
  {
    protozero::HeapBuffered<protos::pbzero::TracePacket> packet;
    packet->set_trusted_packet_sequence_id(1);
    packet->set_timestamp(4);
    packet->set_timestamp_clock_id(kCustomClockScaled);
    packet->set_track_descriptor()->set_uuid(999);
    ProcessPacket(delegate, sequence_state, packet);
  }

  // Event on clock 71 at 3500 + 2 * 250 = 4000 ns.
  {
    protozero::HeapBuffered<protos::pbzero::TracePacket> packet;
    packet->set_trusted_packet_sequence_id(1);
    packet->set_timestamp(2);
    packet->set_timestamp_clock_id(kCustomClockScaled);
    auto* te = packet->set_track_event();
    te->set_type(protos::pbzero::TrackEvent::TYPE_INSTANT);
    te->set_name("ScaledCustom");
    ProcessPacket(delegate, sequence_state, packet);
  }

  // State clear on the same packet as a fresh ClockSnapshot preserves the new
  // snapshot while dropping prior clocks.
  {
    protozero::HeapBuffered<protos::pbzero::TracePacket> packet;
    packet->set_trusted_packet_sequence_id(1);
    packet->set_sequence_flags(
        protos::pbzero::TracePacket::SEQ_INCREMENTAL_STATE_CLEARED);
    AddClock(packet->set_clock_snapshot(), kCustomClockScaled, 100, true, 100);
    ProcessPacket(delegate, sequence_state, packet);
  }

  {
    protozero::HeapBuffered<protos::pbzero::TracePacket> packet;
    packet->set_trusted_packet_sequence_id(1);
    packet->set_timestamp(3);
    packet->set_timestamp_clock_id(kCustomClockScaled);
    auto* te = packet->set_track_event();
    te->set_type(protos::pbzero::TrackEvent::TYPE_INSTANT);
    te->set_name("AfterClear");
    ProcessPacket(delegate, sequence_state, packet);
  }

  ASSERT_EQ(delegate.events.size(), 3u);
  EXPECT_EQ(delegate.events[0].name, "DefaultCustom");
  EXPECT_EQ(delegate.events[0].timestamp_ns, 520u);

  EXPECT_EQ(delegate.events[1].name, "ScaledCustom");
  EXPECT_EQ(delegate.events[1].timestamp_ns, 4000u);

  EXPECT_EQ(delegate.events[2].name, "AfterClear");
  EXPECT_EQ(delegate.events[2].timestamp_ns, 10300u);
}

}  // namespace
}  // namespace perfetto
