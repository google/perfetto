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

#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

#include "perfetto/protozero/scattered_heap_buffer.h"
#include "perfetto/tracing/internal/track_event_internal.h"
#include "protos/perfetto/trace/clock_snapshot.pbzero.h"
#include "protos/perfetto/trace/trace_packet.pbzero.h"
#include "protos/perfetto/trace/trace_packet_defaults.pbzero.h"
#include "protos/perfetto/trace/track_event/thread_descriptor.pbzero.h"
#include "protos/perfetto/trace/track_event/track_descriptor.pbzero.h"
#include "protos/perfetto/trace/track_event/track_event.pbzero.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace {

using protos::pbzero::TracePacket;
using protos::pbzero::TrackEvent;
using ::testing::ElementsAre;
using ::testing::IsEmpty;

struct ReportedEvent {
  uint64_t track_uuid = 0;
  std::string track_name;
  std::string user_data;
  std::string category;
  std::string name;
  uint64_t timestamp_ns = 0;
  uint64_t duration_ns = 0;
  size_t stack_depth = 0;

  bool operator==(const ReportedEvent& other) const {
    return std::tie(track_uuid, track_name, user_data, category, name,
                    timestamp_ns, duration_ns, stack_depth) ==
           std::tie(other.track_uuid, other.track_name, other.user_data,
                    other.category, other.name, other.timestamp_ns,
                    other.duration_ns, other.stack_depth);
  }
};

class TestDelegate : public TrackEventStateTracker::Delegate {
 public:
  TrackEventStateTracker::SessionState* GetSessionState() override {
    return &session_state_;
  }

  void OnTrackUpdated(TrackEventStateTracker::Track& track) override {
    updated_tracks_.push_back(track.uuid);
    std::string tag = "tag:" + track.name;
    track.user_data.assign(tag.begin(), tag.end());
  }

  void OnTrackEvent(
      const TrackEventStateTracker::Track& track,
      const TrackEventStateTracker::ParsedTrackEvent& event) override {
    ReportedEvent reported;
    reported.track_uuid = track.uuid;
    reported.track_name = track.name;
    reported.user_data.assign(track.user_data.begin(), track.user_data.end());
    reported.category = event.category.ToStdString();
    reported.name = event.name.ToStdString();
    reported.timestamp_ns = event.timestamp_ns;
    reported.duration_ns = event.duration_ns;
    reported.stack_depth = event.stack_depth;
    events_.push_back(std::move(reported));
  }

  const TrackEventStateTracker::SessionState& session_state() const {
    return session_state_;
  }
  const std::vector<ReportedEvent>& events() const { return events_; }
  const std::vector<uint64_t>& updated_tracks() const {
    return updated_tracks_;
  }

 private:
  TrackEventStateTracker::SessionState session_state_;
  std::vector<ReportedEvent> events_;
  std::vector<uint64_t> updated_tracks_;
};

class TrackEventStateTrackerTest : public ::testing::Test {
 protected:
  void Process(TrackEventStateTracker::Delegate& delegate,
               protozero::HeapBuffered<TracePacket>& packet,
               bool retain_idle_tracks = false) {
    std::vector<uint8_t> data = packet.SerializeAsArray();
    TracePacket::Decoder decoder(data.data(), data.size());
    TrackEventStateTracker::ProcessTracePacket(delegate, sequence_state_,
                                               decoder, retain_idle_tracks);
  }

  void WriteTrackDescriptor(TrackEventStateTracker::Delegate& delegate,
                            uint64_t uuid,
                            const char* name = nullptr,
                            bool retain_idle_tracks = false) {
    protozero::HeapBuffered<TracePacket> packet;
    auto* desc = packet->set_track_descriptor();
    desc->set_uuid(uuid);
    if (name) {
      desc->set_name(name);
    }
    Process(delegate, packet, retain_idle_tracks);
  }

  void WriteTrackEvent(TrackEventStateTracker::Delegate& delegate,
                       TrackEvent::Type type,
                       uint64_t track_uuid,
                       const char* name = nullptr,
                       const char* category = nullptr,
                       bool retain_idle_tracks = false) {
    protozero::HeapBuffered<TracePacket> packet;
    timestamp_ += 10;
    packet->set_timestamp(timestamp_);
    TrackEvent* event = packet->set_track_event();
    event->set_type(type);
    event->set_track_uuid(track_uuid);
    if (name) {
      event->set_name(name);
    }
    if (category) {
      event->add_categories(category);
    }
    Process(delegate, packet, retain_idle_tracks);
  }

  std::vector<uint64_t> TrackUuids(const TestDelegate& delegate) const {
    std::vector<uint64_t> uuids;
    for (const auto& kv : delegate.session_state().tracks) {
      uuids.push_back(kv.first);
    }
    return uuids;
  }

  TrackEventStateTracker::SequenceState sequence_state_;
  uint64_t timestamp_ = 0;
};

TEST_F(TrackEventStateTrackerTest, DropsIdleTracksByDefault) {
  TestDelegate delegate;

  // Call the 3-argument default overload directly.
  auto process_default = [&](protozero::HeapBuffered<TracePacket>& packet) {
    std::vector<uint8_t> data = packet.SerializeAsArray();
    TracePacket::Decoder decoder(data.data(), data.size());
    TrackEventStateTracker::ProcessTracePacket(delegate, sequence_state_,
                                               decoder);
  };

  {
    protozero::HeapBuffered<TracePacket> packet;
    auto* desc = packet->set_track_descriptor();
    desc->set_uuid(42);
    desc->set_name("my_track");
    process_default(packet);
  }
  EXPECT_THAT(TrackUuids(delegate), IsEmpty());

  {
    protozero::HeapBuffered<TracePacket> packet;
    packet->set_timestamp(10);
    auto* event = packet->set_track_event();
    event->set_type(TrackEvent::TYPE_SLICE_BEGIN);
    event->set_track_uuid(42);
    event->set_name("s1");
    event->add_categories("cat");
    process_default(packet);
  }
  EXPECT_THAT(TrackUuids(delegate), ElementsAre(42u));

  {
    protozero::HeapBuffered<TracePacket> packet;
    packet->set_timestamp(20);
    auto* event = packet->set_track_event();
    event->set_type(TrackEvent::TYPE_SLICE_END);
    event->set_track_uuid(42);
    process_default(packet);
  }
  EXPECT_THAT(TrackUuids(delegate), IsEmpty());

  ASSERT_EQ(delegate.events().size(), 2u);
  EXPECT_EQ(delegate.events()[1].track_uuid, 42u);
  EXPECT_EQ(delegate.events()[1].name, "s1");
  EXPECT_EQ(delegate.events()[1].duration_ns, 10u);
}

TEST_F(TrackEventStateTrackerTest, RetainsIdleTracksWhenRequested) {
  TestDelegate delegate;
  constexpr bool kRetain = true;

  WriteTrackDescriptor(delegate, 42, "my_track", kRetain);
  WriteTrackEvent(delegate, TrackEvent::TYPE_SLICE_BEGIN, 42, "s1", "cat",
                  kRetain);
  WriteTrackEvent(delegate, TrackEvent::TYPE_SLICE_END, 42, nullptr, nullptr,
                  kRetain);
  WriteTrackEvent(delegate, TrackEvent::TYPE_INSTANT, 42, "i1", "cat", kRetain);

  EXPECT_THAT(TrackUuids(delegate), ElementsAre(42u));
  ASSERT_EQ(delegate.events().size(), 3u);
  EXPECT_EQ(delegate.events()[2].track_uuid, 42u);
  EXPECT_EQ(delegate.events()[2].track_name, "my_track");
  EXPECT_EQ(delegate.events()[2].user_data, "tag:my_track");
  EXPECT_EQ(delegate.events()[2].name, "i1");
}

TEST_F(TrackEventStateTrackerTest, PopulatesTrackUuidWithoutDescriptor) {
  for (bool retain : {true, false}) {
    sequence_state_ = {};
    timestamp_ = 0;
    TestDelegate delegate;

    WriteTrackEvent(delegate, TrackEvent::TYPE_SLICE_BEGIN, 99, "slice", "cat",
                    retain);
    WriteTrackEvent(delegate, TrackEvent::TYPE_SLICE_END, 99, nullptr, nullptr,
                    retain);
    WriteTrackEvent(delegate, TrackEvent::TYPE_INSTANT, 100, "inst", "cat",
                    retain);

    ASSERT_EQ(delegate.events().size(), 3u);
    EXPECT_EQ(delegate.events()[0].track_uuid, 99u);
    EXPECT_EQ(delegate.events()[1].track_uuid, 99u);
    EXPECT_EQ(delegate.events()[1].name, "slice");
    EXPECT_EQ(delegate.events()[1].category, "cat");
    EXPECT_EQ(delegate.events()[1].duration_ns, 10u);
    EXPECT_EQ(delegate.events()[2].track_uuid, 100u);

    if (retain) {
      EXPECT_THAT(TrackUuids(delegate), ElementsAre(99u, 100u));
    } else {
      EXPECT_THAT(TrackUuids(delegate), IsEmpty());
    }
  }
}

TEST_F(TrackEventStateTrackerTest, CounterAndUnspecifiedDoNotCreateTracks) {
  for (bool retain : {true, false}) {
    sequence_state_ = {};
    TestDelegate delegate;

    // Configure incremental clock so we can verify ignored event types still
    // advance the sequence timestamp.
    {
      protozero::HeapBuffered<TracePacket> packet;
      auto* defaults = packet->set_trace_packet_defaults();
      defaults->set_timestamp_clock_id(
          internal::TrackEventIncrementalState::kClockIdIncremental);
      defaults->set_track_event_defaults()->set_track_uuid(1);
      auto* clock = packet->set_clock_snapshot()->add_clocks();
      clock->set_clock_id(
          internal::TrackEventIncrementalState::kClockIdIncremental);
      clock->set_timestamp(1000);
      clock->set_is_incremental(true);
      clock->set_unit_multiplier_ns(1);
      Process(delegate, packet, retain);
    }

    auto send_delta = [&](TrackEvent::Type type, uint64_t delta,
                          uint64_t track_uuid) {
      protozero::HeapBuffered<TracePacket> packet;
      packet->set_timestamp(delta);
      auto* event = packet->set_track_event();
      event->set_type(type);
      event->set_track_uuid(track_uuid);
      Process(delegate, packet, retain);
    };

    send_delta(TrackEvent::TYPE_COUNTER, 50, 500);
    send_delta(TrackEvent::TYPE_UNSPECIFIED, 25, 0);
    EXPECT_THAT(TrackUuids(delegate), IsEmpty());
    EXPECT_THAT(delegate.events(), IsEmpty());

    // Subsequent event should observe the accumulated timestamp (1000+50+25+5).
    send_delta(TrackEvent::TYPE_INSTANT, 5, 501);
    ASSERT_EQ(delegate.events().size(), 1u);
    EXPECT_EQ(delegate.events()[0].track_uuid, 501u);
    EXPECT_EQ(delegate.events()[0].timestamp_ns, 1080u);
    if (retain) {
      EXPECT_THAT(TrackUuids(delegate), ElementsAre(501u));
    } else {
      EXPECT_THAT(TrackUuids(delegate), IsEmpty());
    }
  }
}

TEST_F(TrackEventStateTrackerTest, DropsIdleTracksWhenNotRetained) {
  TestDelegate delegate;

  for (uint64_t uuid = 1; uuid <= 100; ++uuid) {
    WriteTrackDescriptor(delegate, uuid, "performance.measure",
                         /*retain_idle_tracks=*/false);
    EXPECT_THAT(TrackUuids(delegate), IsEmpty());

    WriteTrackEvent(delegate, TrackEvent::TYPE_SLICE_BEGIN, uuid, "measure",
                    "blink.user_timing", /*retain_idle_tracks=*/false);
    EXPECT_THAT(TrackUuids(delegate), ElementsAre(uuid));

    WriteTrackEvent(delegate, TrackEvent::TYPE_SLICE_END, uuid, nullptr,
                    nullptr, /*retain_idle_tracks=*/false);
    EXPECT_THAT(TrackUuids(delegate), IsEmpty());
  }

  EXPECT_EQ(delegate.updated_tracks().size(), 100u);
  ASSERT_EQ(delegate.events().size(), 200u);
  for (size_t i = 0; i < delegate.events().size(); ++i) {
    EXPECT_EQ(delegate.events()[i].track_uuid, i / 2 + 1);
    EXPECT_EQ(delegate.events()[i].name, "measure");
    EXPECT_EQ(delegate.events()[i].category, "blink.user_timing");
    if (i % 2 == 1) {
      EXPECT_EQ(delegate.events()[i].duration_ns, 10u);
    }
  }
}

TEST_F(TrackEventStateTrackerTest, KeepsTracksWithNestedOpenSlices) {
  TestDelegate delegate;
  constexpr bool kNoRetain = false;

  WriteTrackDescriptor(delegate, 1, "t1", kNoRetain);
  WriteTrackDescriptor(delegate, 2, "t2", kNoRetain);
  EXPECT_THAT(TrackUuids(delegate), IsEmpty());

  WriteTrackEvent(delegate, TrackEvent::TYPE_SLICE_BEGIN, 1, "outer", "c1",
                  kNoRetain);
  WriteTrackEvent(delegate, TrackEvent::TYPE_SLICE_BEGIN, 2, "other", "c2",
                  kNoRetain);
  WriteTrackEvent(delegate, TrackEvent::TYPE_SLICE_BEGIN, 1, "inner", "c1",
                  kNoRetain);
  // Descriptor update while track 1 has open slices updates it in place.
  WriteTrackDescriptor(delegate, 1, "t1_updated", kNoRetain);
  EXPECT_THAT(TrackUuids(delegate), ElementsAre(1u, 2u));

  WriteTrackEvent(delegate, TrackEvent::TYPE_SLICE_END, 1, nullptr, nullptr,
                  kNoRetain);
  EXPECT_THAT(TrackUuids(delegate), ElementsAre(1u, 2u));

  WriteTrackEvent(delegate, TrackEvent::TYPE_SLICE_END, 2, nullptr, nullptr,
                  kNoRetain);
  EXPECT_THAT(TrackUuids(delegate), ElementsAre(1u));

  WriteTrackEvent(delegate, TrackEvent::TYPE_SLICE_END, 1, nullptr, nullptr,
                  kNoRetain);
  EXPECT_THAT(TrackUuids(delegate), IsEmpty());

  ASSERT_EQ(delegate.events().size(), 6u);
  EXPECT_EQ(delegate.events()[3].track_uuid, 1u);
  EXPECT_EQ(delegate.events()[3].track_name, "t1_updated");
  EXPECT_EQ(delegate.events()[3].name, "inner");
  EXPECT_EQ(delegate.events()[3].stack_depth, 1u);
  EXPECT_EQ(delegate.events()[4].track_uuid, 2u);
  EXPECT_EQ(delegate.events()[4].name, "other");
  EXPECT_EQ(delegate.events()[5].track_uuid, 1u);
  EXPECT_EQ(delegate.events()[5].name, "outer");
  EXPECT_EQ(delegate.events()[5].stack_depth, 0u);
}

TEST_F(TrackEventStateTrackerTest, InstantAndUnmatchedEndWhenNotRetained) {
  TestDelegate delegate;
  constexpr bool kNoRetain = false;

  // Instant on an idle track does not insert into SessionState::tracks.
  WriteTrackEvent(delegate, TrackEvent::TYPE_INSTANT, 10, "i0", "cat",
                  kNoRetain);
  EXPECT_THAT(TrackUuids(delegate), IsEmpty());

  // Unmatched slice end on an idle track does not insert.
  WriteTrackEvent(delegate, TrackEvent::TYPE_SLICE_END, 11, nullptr, nullptr,
                  kNoRetain);
  EXPECT_THAT(TrackUuids(delegate), IsEmpty());

  // Instant on a track with an open slice preserves stack_depth and does not
  // evict the open track.
  WriteTrackEvent(delegate, TrackEvent::TYPE_SLICE_BEGIN, 12, "open", "cat",
                  kNoRetain);
  WriteTrackEvent(delegate, TrackEvent::TYPE_INSTANT, 12, "nested_i", "cat",
                  kNoRetain);
  EXPECT_THAT(TrackUuids(delegate), ElementsAre(12u));
  WriteTrackEvent(delegate, TrackEvent::TYPE_SLICE_END, 12, nullptr, nullptr,
                  kNoRetain);
  EXPECT_THAT(TrackUuids(delegate), IsEmpty());

  ASSERT_EQ(delegate.events().size(), 5u);
  EXPECT_EQ(delegate.events()[0].track_uuid, 10u);
  EXPECT_EQ(delegate.events()[0].stack_depth, 0u);
  EXPECT_EQ(delegate.events()[1].track_uuid, 11u);
  EXPECT_EQ(delegate.events()[3].track_uuid, 12u);
  EXPECT_EQ(delegate.events()[3].stack_depth, 1u);
}

TEST_F(TrackEventStateTrackerTest, ReusedTrackReportsUuidAfterPruning) {
  TestDelegate delegate;
  constexpr bool kNoRetain = false;

  WriteTrackDescriptor(delegate, 42, "reused", kNoRetain);
  for (int i = 0; i < 3; ++i) {
    WriteTrackEvent(delegate, TrackEvent::TYPE_SLICE_BEGIN, 42, "slice", "cat",
                    kNoRetain);
    WriteTrackEvent(delegate, TrackEvent::TYPE_SLICE_END, 42, nullptr, nullptr,
                    kNoRetain);
  }
  WriteTrackEvent(delegate, TrackEvent::TYPE_INSTANT, 42, "instant", "cat",
                  kNoRetain);

  ASSERT_EQ(delegate.events().size(), 7u);
  for (const ReportedEvent& event : delegate.events()) {
    EXPECT_EQ(event.track_uuid, 42u);
  }
  EXPECT_THAT(TrackUuids(delegate), IsEmpty());
}

TEST_F(TrackEventStateTrackerTest,
       DefaultThreadTrackUnaffectedWhenNotRetained) {
  TestDelegate delegate;
  constexpr bool kNoRetain = false;

  // Set default thread track via TracePacketDefaults, then emit its descriptor.
  {
    protozero::HeapBuffered<TracePacket> packet;
    packet->set_trace_packet_defaults()
        ->set_track_event_defaults()
        ->set_track_uuid(777);
    Process(delegate, packet, kNoRetain);
  }
  {
    protozero::HeapBuffered<TracePacket> packet;
    auto* desc = packet->set_track_descriptor();
    desc->set_uuid(777);
    auto* thread = desc->set_thread();
    thread->set_pid(123);
    thread->set_tid(456);
    thread->set_thread_name("MainThread");
    Process(delegate, packet, kNoRetain);
  }
  EXPECT_THAT(TrackUuids(delegate), IsEmpty());

  // Emit slice on default thread track (no track_uuid on TrackEvent).
  {
    protozero::HeapBuffered<TracePacket> packet;
    packet->set_timestamp(100);
    auto* event = packet->set_track_event();
    event->set_type(TrackEvent::TYPE_SLICE_BEGIN);
    event->set_name("work");
    event->add_categories("toplevel");
    Process(delegate, packet, kNoRetain);
  }
  {
    protozero::HeapBuffered<TracePacket> packet;
    packet->set_timestamp(125);
    auto* event = packet->set_track_event();
    event->set_type(TrackEvent::TYPE_SLICE_END);
    Process(delegate, packet, kNoRetain);
  }

  EXPECT_THAT(TrackUuids(delegate), IsEmpty());
  ASSERT_EQ(delegate.events().size(), 2u);
  EXPECT_EQ(delegate.events()[0].track_uuid, 777u);
  EXPECT_EQ(delegate.events()[0].track_name, "MainThread");
  EXPECT_EQ(delegate.events()[0].user_data, "tag:MainThread");
  EXPECT_EQ(delegate.events()[1].track_uuid, 777u);
  EXPECT_EQ(delegate.events()[1].track_name, "MainThread");
  EXPECT_EQ(delegate.events()[1].duration_ns, 25u);
}

}  // namespace
}  // namespace perfetto
