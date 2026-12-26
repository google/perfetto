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
#include <optional>
#include <string>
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
};

class TestDelegate : public TrackEventStateTracker::Delegate {
 public:
  TrackEventStateTracker::SessionState* GetSessionState() override {
    return &session_state_;
  }

  void OnTrackUpdated(TrackEventStateTracker::Track& track) override {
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

 private:
  TrackEventStateTracker::SessionState session_state_;
  std::vector<ReportedEvent> events_;
};

class TrackEventStateTrackerTest : public ::testing::Test {
 protected:
  void Process(protozero::HeapBuffered<TracePacket>& packet,
               std::optional<bool> retain_idle_tracks = std::nullopt) {
    std::vector<uint8_t> data = packet.SerializeAsArray();
    TracePacket::Decoder decoder(data.data(), data.size());
    if (retain_idle_tracks) {
      TrackEventStateTracker::ProcessTracePacket(delegate_, sequence_state_,
                                                 decoder, *retain_idle_tracks);
    } else {
      TrackEventStateTracker::ProcessTracePacket(delegate_, sequence_state_,
                                                 decoder);
    }
  }

  void WriteTrackDescriptor(
      uint64_t uuid,
      const char* name = nullptr,
      std::optional<bool> retain_idle_tracks = std::nullopt) {
    protozero::HeapBuffered<TracePacket> packet;
    auto* desc = packet->set_track_descriptor();
    desc->set_uuid(uuid);
    if (name) {
      desc->set_name(name);
    }
    Process(packet, retain_idle_tracks);
  }

  void WriteTrackEvent(TrackEvent::Type type,
                       std::optional<uint64_t> track_uuid,
                       const char* name = nullptr,
                       const char* category = nullptr,
                       std::optional<bool> retain_idle_tracks = std::nullopt) {
    protozero::HeapBuffered<TracePacket> packet;
    timestamp_ += 10;
    packet->set_timestamp(timestamp_);
    TrackEvent* event = packet->set_track_event();
    event->set_type(type);
    if (track_uuid) {
      event->set_track_uuid(*track_uuid);
    }
    if (name) {
      event->set_name(name);
    }
    if (category) {
      event->add_categories(category);
    }
    Process(packet, retain_idle_tracks);
  }

  std::vector<uint64_t> TrackUuids() const {
    std::vector<uint64_t> uuids;
    for (const auto& kv : delegate_.session_state().tracks) {
      uuids.push_back(kv.first);
    }
    return uuids;
  }

  TestDelegate delegate_;
  TrackEventStateTracker::SequenceState sequence_state_;
  uint64_t timestamp_ = 0;
};

TEST_F(TrackEventStateTrackerTest, DropsIdleTracksByDefault) {
  WriteTrackDescriptor(42, "measure");
  EXPECT_THAT(TrackUuids(), IsEmpty());

  // Reusing the track after its state is dropped still reports track_uuid.
  for (int i = 0; i < 2; ++i) {
    WriteTrackEvent(TrackEvent::TYPE_SLICE_BEGIN, 42, "s", "cat");
    EXPECT_THAT(TrackUuids(), ElementsAre(42u));
    WriteTrackEvent(TrackEvent::TYPE_SLICE_END, 42);
    EXPECT_THAT(TrackUuids(), IsEmpty());
  }

  ASSERT_EQ(delegate_.events().size(), 4u);
  for (size_t i = 0; i < delegate_.events().size(); ++i) {
    EXPECT_EQ(delegate_.events()[i].track_uuid, 42u);
    EXPECT_EQ(delegate_.events()[i].name, "s");
    EXPECT_EQ(delegate_.events()[i].category, "cat");
  }
  EXPECT_EQ(delegate_.events()[1].duration_ns, 10u);
  EXPECT_EQ(delegate_.events()[3].duration_ns, 10u);
}

TEST_F(TrackEventStateTrackerTest, RetainsIdleTracksWhenRequested) {
  WriteTrackDescriptor(42, "my_track", /*retain_idle_tracks=*/true);
  WriteTrackEvent(TrackEvent::TYPE_SLICE_BEGIN, 42, "s1", "cat", true);
  WriteTrackEvent(TrackEvent::TYPE_SLICE_END, 42, nullptr, nullptr, true);
  WriteTrackEvent(TrackEvent::TYPE_INSTANT, 42, "i1", "cat", true);
  // Track without a prior descriptor still gets Track::uuid populated.
  WriteTrackEvent(TrackEvent::TYPE_INSTANT, 99, "i2", "cat", true);

  EXPECT_THAT(TrackUuids(), ElementsAre(42u, 99u));
  ASSERT_EQ(delegate_.events().size(), 4u);
  EXPECT_EQ(delegate_.events()[2].track_uuid, 42u);
  EXPECT_EQ(delegate_.events()[2].track_name, "my_track");
  EXPECT_EQ(delegate_.events()[2].user_data, "tag:my_track");
  EXPECT_EQ(delegate_.events()[3].track_uuid, 99u);
}

TEST_F(TrackEventStateTrackerTest, KeepsTracksWithNestedOpenSlices) {
  WriteTrackEvent(TrackEvent::TYPE_SLICE_BEGIN, 1, "outer", "c1");
  WriteTrackEvent(TrackEvent::TYPE_SLICE_BEGIN, 2, "other", "c2");
  WriteTrackEvent(TrackEvent::TYPE_SLICE_BEGIN, 1, "inner", "c1");
  // Descriptor update while track 1 has open slices updates it in place.
  WriteTrackDescriptor(1, "t1_updated");
  EXPECT_THAT(TrackUuids(), ElementsAre(1u, 2u));

  WriteTrackEvent(TrackEvent::TYPE_SLICE_END, 1);
  EXPECT_THAT(TrackUuids(), ElementsAre(1u, 2u));
  WriteTrackEvent(TrackEvent::TYPE_SLICE_END, 2);
  EXPECT_THAT(TrackUuids(), ElementsAre(1u));
  WriteTrackEvent(TrackEvent::TYPE_SLICE_END, 1);
  EXPECT_THAT(TrackUuids(), IsEmpty());

  ASSERT_EQ(delegate_.events().size(), 6u);
  EXPECT_EQ(delegate_.events()[3].track_name, "t1_updated");
  EXPECT_EQ(delegate_.events()[3].name, "inner");
  EXPECT_EQ(delegate_.events()[3].stack_depth, 1u);
  EXPECT_EQ(delegate_.events()[4].name, "other");
  EXPECT_EQ(delegate_.events()[5].name, "outer");
  EXPECT_EQ(delegate_.events()[5].stack_depth, 0u);
}

TEST_F(TrackEventStateTrackerTest, InstantAndUnmatchedEndDoNotInsertTracks) {
  WriteTrackEvent(TrackEvent::TYPE_INSTANT, 10, "i0", "cat");
  WriteTrackEvent(TrackEvent::TYPE_SLICE_END, 11);
  EXPECT_THAT(TrackUuids(), IsEmpty());

  // Instant on an open track preserves stack_depth and keeps the track open.
  WriteTrackEvent(TrackEvent::TYPE_SLICE_BEGIN, 12, "open", "cat");
  WriteTrackEvent(TrackEvent::TYPE_INSTANT, 12, "nested_i", "cat");
  EXPECT_THAT(TrackUuids(), ElementsAre(12u));
  WriteTrackEvent(TrackEvent::TYPE_SLICE_END, 12);
  EXPECT_THAT(TrackUuids(), IsEmpty());

  ASSERT_EQ(delegate_.events().size(), 5u);
  EXPECT_EQ(delegate_.events()[0].track_uuid, 10u);
  EXPECT_EQ(delegate_.events()[0].stack_depth, 0u);
  EXPECT_EQ(delegate_.events()[1].track_uuid, 11u);
  EXPECT_EQ(delegate_.events()[3].track_uuid, 12u);
  EXPECT_EQ(delegate_.events()[3].stack_depth, 1u);
}

TEST_F(TrackEventStateTrackerTest, CounterAndUnspecifiedDoNotCreateTracks) {
  for (bool retain : {false, true}) {
    delegate_ = {};
    sequence_state_ = {};

    protozero::HeapBuffered<TracePacket> init;
    auto* defaults = init->set_trace_packet_defaults();
    defaults->set_timestamp_clock_id(
        internal::TrackEventIncrementalState::kClockIdIncremental);
    defaults->set_track_event_defaults()->set_track_uuid(1);
    auto* clock = init->set_clock_snapshot()->add_clocks();
    clock->set_clock_id(
        internal::TrackEventIncrementalState::kClockIdIncremental);
    clock->set_timestamp(1000);
    clock->set_is_incremental(true);
    clock->set_unit_multiplier_ns(1);
    Process(init, retain);

    auto send_delta = [&](TrackEvent::Type type, uint64_t delta,
                          uint64_t track_uuid) {
      protozero::HeapBuffered<TracePacket> packet;
      packet->set_timestamp(delta);
      auto* event = packet->set_track_event();
      event->set_type(type);
      event->set_track_uuid(track_uuid);
      Process(packet, retain);
    };

    send_delta(TrackEvent::TYPE_COUNTER, 50, 500);
    send_delta(TrackEvent::TYPE_UNSPECIFIED, 25, 0);
    EXPECT_THAT(TrackUuids(), IsEmpty());
    EXPECT_THAT(delegate_.events(), IsEmpty());

    // Ignored event types still advance the incremental timestamp.
    send_delta(TrackEvent::TYPE_INSTANT, 5, 501);
    ASSERT_EQ(delegate_.events().size(), 1u);
    EXPECT_EQ(delegate_.events()[0].track_uuid, 501u);
    EXPECT_EQ(delegate_.events()[0].timestamp_ns, 1080u);
    EXPECT_EQ(delegate_.session_state().tracks.count(501), retain ? 1u : 0u);
  }
}

TEST_F(TrackEventStateTrackerTest, DefaultThreadTrackUnaffected) {
  {
    protozero::HeapBuffered<TracePacket> packet;
    packet->set_trace_packet_defaults()
        ->set_track_event_defaults()
        ->set_track_uuid(777);
    Process(packet);
  }
  {
    protozero::HeapBuffered<TracePacket> packet;
    auto* desc = packet->set_track_descriptor();
    desc->set_uuid(777);
    auto* thread = desc->set_thread();
    thread->set_pid(123);
    thread->set_tid(456);
    thread->set_thread_name("MainThread");
    Process(packet);
  }
  EXPECT_THAT(TrackUuids(), IsEmpty());

  WriteTrackEvent(TrackEvent::TYPE_SLICE_BEGIN, std::nullopt, "work",
                  "toplevel");
  WriteTrackEvent(TrackEvent::TYPE_SLICE_END, std::nullopt);
  EXPECT_THAT(TrackUuids(), IsEmpty());

  ASSERT_EQ(delegate_.events().size(), 2u);
  EXPECT_EQ(delegate_.events()[0].track_uuid, 777u);
  EXPECT_EQ(delegate_.events()[0].track_name, "MainThread");
  EXPECT_EQ(delegate_.events()[0].user_data, "tag:MainThread");
  EXPECT_EQ(delegate_.events()[1].track_uuid, 777u);
  EXPECT_EQ(delegate_.events()[1].duration_ns, 10u);
}

}  // namespace
}  // namespace perfetto
