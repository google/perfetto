#!/usr/bin/env python3
# Copyright (C) 2026 The Android Open Source Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# A jank CUJ in an app that uses out-of-process rendering (OOPR). Such an app
# has no RenderThread and traces no GPU completion fences: the UI thread
# records each frame inside "DrawFrames <vsync>" >
# "oopr::sync_and_draw_frame: layer=<window> pipe=<id> vsync=<vsync>" within
# Choreographer#doFrame.
#
# The UI thread draws two windows. The CUJ tracks the first one (FT#layerId):
# 1. vsync 10: shade draws, on time.
# 2. vsync 20: shade and status bar both draw. Shade is on time, status bar is
#    janky.
# 3. vsync 30: shade skips its draw, status bar draws and is janky. Only the
#    status bar has an actual frame timeline slice.
# 4. vsync 40: shade draws, misses the deadline.
# 5. vsync 50: shade skips its draw, nothing else draws. The shade has an
#    actual frame timeline slice (transaction only).

from os import sys

import synth_common

# com.android.systemui. Its main thread is the UI thread.
PID = 1000
PROCESS_TRACK = 1234
CUJ_TRACK = 4321
CUJ = "J<OOPR_CUJ>"

WINDOW = "NotificationShade"
LAYER = "TX - NotificationShade#77"
OTHER_WINDOW = "StatusBar"
OTHER_LAYER = "TX - StatusBar#75"

JANK_NONE = 1
JANK_APP_DEADLINE_MISSED = 64
PRESENT_ON_TIME = 1
PRESENT_LATE = 2
PREDICTION_VALID = 1


def add_do_frame(trace, vsync, ts, draws):
  """Adds Choreographer#doFrame with nested OOPR DrawFrames slices.

  Args:
    draws: list of (window_name, skipped) tuples.
  """
  trace.add_atrace_begin(
      ts=ts, tid=PID, pid=PID, buf="Choreographer#doFrame %d" % vsync)
  for i, (window, skipped) in enumerate(draws):
    draw_ts = ts + 500_000 + i * 1_000_000
    draw_end = draw_ts + 800_000
    trace.add_atrace_begin(
        ts=draw_ts, tid=PID, pid=PID, buf="DrawFrames %d" % vsync)
    oopr_ts = draw_ts + 100_000
    oopr_end = draw_end - 100_000
    trace.add_atrace_begin(
        ts=oopr_ts,
        tid=PID,
        pid=PID,
        buf="oopr::sync_and_draw_frame: layer=%s pipe=%d vsync=%d" %
        (window, i + 1, vsync))
    if skipped:
      trace.add_atrace_for_thread(
          ts=oopr_ts + 100_000,
          ts_end=oopr_end - 100_000,
          buf="Frame skipped: NothingToDraw",
          tid=PID,
          pid=PID)
    trace.add_atrace_end(ts=oopr_end, tid=PID, pid=PID)
    trace.add_atrace_end(ts=draw_end, tid=PID, pid=PID)
  trace.add_atrace_end(ts=ts + 4_000_000, tid=PID, pid=PID)


def add_expected_surface_frame(trace, token, ts):
  trace.add_expected_surface_frame_start_event(
      ts=ts,
      cookie=100000 + token,
      token=token,
      display_frame_token=100 + token,
      pid=PID,
      layer_name="")
  trace.add_frame_end_event(ts=ts + 16_000_000, cookie=100000 + token)


def add_actual_surface_frame(trace, token, ts, dur, layer, janky=False):
  cookie = (200000 if layer == LAYER else 300000) + token
  trace.add_actual_surface_frame_start_event(
      ts=ts,
      cookie=cookie,
      token=token,
      display_frame_token=100 + token,
      pid=PID,
      present_type=PRESENT_LATE if janky else PRESENT_ON_TIME,
      on_time_finish=0 if janky else 1,
      gpu_composition=0,
      jank_type=JANK_APP_DEADLINE_MISSED if janky else JANK_NONE,
      prediction_type=PREDICTION_VALID,
      layer_name=layer,
      jank_score=1 if janky else 0)
  trace.add_frame_end_event(ts=ts + dur, cookie=cookie)


trace = synth_common.create_trace()

trace.add_packet()
trace.add_package_list(
    ts=0, name="com.android.systemui", uid=10001, version_code=1)
trace.add_process(pid=PID, ppid=1, cmdline="com.android.systemui", uid=10001)

trace.add_process_track_descriptor(PROCESS_TRACK, pid=PID)
trace.add_track_descriptor(CUJ_TRACK, parent=PROCESS_TRACK)

trace.add_ftrace_packet(cpu=0)

trace.add_atrace_instant(ts=5_001_000, buf=CUJ + "#UIThread", pid=PID, tid=PID)

trace.add_track_event_slice_begin(ts=5_000_000, track=CUJ_TRACK, name=CUJ)
trace.add_track_event_slice(
    ts=5_002_000, dur=0, track=CUJ_TRACK, name="FT#beginVsync#10")
trace.add_track_event_slice(
    ts=5_003_000, dur=0, track=CUJ_TRACK, name="FT#layerId#77")
trace.add_track_event_slice(
    ts=109_000_000, dur=0, track=CUJ_TRACK, name="FT#end#0")
trace.add_track_event_slice(
    ts=109_001_000, dur=0, track=CUJ_TRACK, name="FT#endVsync#50")
trace.add_track_event_slice_end(ts=110_000_000, track=CUJ_TRACK)

trace.add_ftrace_packet(cpu=0)

add_do_frame(trace, vsync=10, ts=10_000_000, draws=[(WINDOW, False)])
add_do_frame(
    trace,
    vsync=20,
    ts=30_000_000,
    draws=[(WINDOW, False), (OTHER_WINDOW, False)])
add_do_frame(
    trace,
    vsync=30,
    ts=50_000_000,
    draws=[(WINDOW, True), (OTHER_WINDOW, False)])
add_do_frame(trace, vsync=40, ts=70_000_000, draws=[(WINDOW, False)])
add_do_frame(trace, vsync=50, ts=90_000_000, draws=[(WINDOW, True)])

add_expected_surface_frame(trace, token=10, ts=10_000_000)
add_actual_surface_frame(
    trace, token=10, ts=10_000_000, dur=3_000_000, layer=LAYER)

add_expected_surface_frame(trace, token=20, ts=30_000_000)
add_actual_surface_frame(
    trace, token=20, ts=30_000_000, dur=3_000_000, layer=LAYER)
add_actual_surface_frame(
    trace,
    token=20,
    ts=30_000_000,
    dur=19_000_000,
    layer=OTHER_LAYER,
    janky=True)

add_expected_surface_frame(trace, token=30, ts=50_000_000)
add_actual_surface_frame(
    trace,
    token=30,
    ts=50_000_000,
    dur=19_000_000,
    layer=OTHER_LAYER,
    janky=True)

add_expected_surface_frame(trace, token=40, ts=70_000_000)
add_actual_surface_frame(
    trace, token=40, ts=70_000_000, dur=19_000_000, layer=LAYER, janky=True)

add_expected_surface_frame(trace, token=50, ts=90_000_000)
add_actual_surface_frame(
    trace, token=50, ts=90_000_000, dur=3_000_000, layer=LAYER)

sys.stdout.buffer.write(trace.trace.SerializeToString())
