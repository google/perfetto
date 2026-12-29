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
# The UI thread draws two windows. The CUJ tracks the shade (FT#layerId). A
# frame counts only if the shade itself submitted new content:
#  vsync 10: shade draws, on time.                                   Counted.
#  vsync 20: shade and status bar draw. Only the status bar is janky. Counted.
#  vsync 30: shade skips its draw but moves, status bar draws.       Not counted.
#  vsync 40: shade draws, misses the deadline.                       Counted.
#  vsync 50: shade skips its draw but moves.                         Not counted.
#  vsync 60: shade is dropped by backpressure, which traces no "Frame skipped"
#            slice. Its timeline slice lasts until the next draw.    Not counted.
#  vsync 70: as vsync 60, but the status bar draws.                  Not counted.
#  vsync 80: shade submits a frame that is then overwritten.         Counted.
#  vsync 90: the trace ends during DrawFrames.                       Not counted.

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
PRESENT_DROPPED = 4
PREDICTION_VALID = 1


def add_do_frame(trace, vsync, ts, draws, finished=True):
  """Adds a doFrame whose DrawFrames run on the UI thread.

  Args:
    draws: list of (window, slice traced inside the draw or None) tuples.
    finished: if False, the trace ends in the middle of the last draw.
  """
  trace.add_atrace_begin(
      ts=ts, tid=PID, pid=PID, buf="Choreographer#doFrame %d" % vsync)
  for i, (window, child) in enumerate(draws):
    draw_ts = ts + 500_000 + i * 1_000_000
    trace.add_atrace_begin(
        ts=draw_ts, tid=PID, pid=PID, buf="DrawFrames %d" % vsync)
    trace.add_atrace_begin(
        ts=draw_ts + 100_000,
        tid=PID,
        pid=PID,
        buf="oopr::sync_and_draw_frame: layer=%s pipe=%d vsync=%d" %
        (window, i + 1, vsync))
    if not finished:
      return
    if child:
      trace.add_atrace_for_thread(
          ts=draw_ts + 200_000,
          ts_end=draw_ts + 600_000,
          buf=child,
          tid=PID,
          pid=PID)
    trace.add_atrace_end(ts=draw_ts + 700_000, tid=PID, pid=PID)
    trace.add_atrace_end(ts=draw_ts + 800_000, tid=PID, pid=PID)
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


def add_actual_surface_frame(trace,
                             token,
                             ts,
                             dur,
                             layer=LAYER,
                             is_buffer=True,
                             present_type=PRESENT_ON_TIME):
  janky = present_type == PRESENT_LATE
  cookie = (200000 if layer == LAYER else 300000) + token
  trace.add_actual_surface_frame_start_event(
      ts=ts,
      cookie=cookie,
      token=token,
      display_frame_token=100 + token,
      pid=PID,
      present_type=present_type,
      on_time_finish=0 if janky else 1,
      gpu_composition=0,
      jank_type=JANK_APP_DEADLINE_MISSED if janky else JANK_NONE,
      prediction_type=PREDICTION_VALID,
      layer_name=layer,
      jank_score=1 if janky else 0,
      is_buffer=is_buffer)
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
    ts=189_000_000, dur=0, track=CUJ_TRACK, name="FT#end#0")
trace.add_track_event_slice(
    ts=189_001_000, dur=0, track=CUJ_TRACK, name="FT#endVsync#90")
trace.add_track_event_slice_end(ts=190_000_000, track=CUJ_TRACK)

trace.add_ftrace_packet(cpu=0)

DRAWN = "oopr::emit_scene_packet: layer=%s pipe=%d kind=Frame"
SHADE_DRAWS = (WINDOW, DRAWN % (WINDOW, 1))
SHADE_SKIPS = (WINDOW, "Frame skipped: NothingToDraw")
SHADE_IS_DROPPED = (WINDOW, None)
STATUS_BAR_DRAWS = (OTHER_WINDOW, DRAWN % (OTHER_WINDOW, 2))

add_do_frame(trace, 10, 10_000_000, [SHADE_DRAWS])
add_do_frame(trace, 20, 30_000_000, [SHADE_DRAWS, STATUS_BAR_DRAWS])
add_do_frame(trace, 30, 50_000_000, [SHADE_SKIPS, STATUS_BAR_DRAWS])
add_do_frame(trace, 40, 70_000_000, [SHADE_DRAWS])
add_do_frame(trace, 50, 90_000_000, [SHADE_SKIPS])
add_do_frame(trace, 60, 110_000_000, [SHADE_IS_DROPPED])
add_do_frame(trace, 70, 130_000_000, [SHADE_IS_DROPPED, STATUS_BAR_DRAWS])
add_do_frame(trace, 80, 150_000_000, [SHADE_DRAWS])
add_do_frame(trace, 90, 170_000_000, [SHADE_DRAWS], finished=False)

for vsync in range(10, 100, 10):
  add_expected_surface_frame(trace, vsync, vsync * 2_000_000 - 10_000_000)

add_actual_surface_frame(trace, 10, 10_000_000, 3_000_000)
add_actual_surface_frame(trace, 20, 30_000_000, 3_000_000)
add_actual_surface_frame(
    trace,
    20,
    30_000_000,
    19_000_000,
    layer=OTHER_LAYER,
    present_type=PRESENT_LATE)
add_actual_surface_frame(trace, 30, 50_000_000, 2_000_000, is_buffer=False)
add_actual_surface_frame(trace, 30, 50_000_000, 3_000_000, layer=OTHER_LAYER)
add_actual_surface_frame(
    trace, 40, 70_000_000, 19_000_000, present_type=PRESENT_LATE)
add_actual_surface_frame(trace, 50, 90_000_000, 2_000_000, is_buffer=False)
# Tie the two longest durations so percentile interpolation does not depend
# on floating-point rounding in the SQLite build.
add_actual_surface_frame(
    trace,
    60,
    110_000_000,
    42_000_000,
    is_buffer=False,
    present_type=PRESENT_DROPPED)
add_actual_surface_frame(
    trace,
    70,
    130_000_000,
    42_000_000,
    is_buffer=False,
    present_type=PRESENT_DROPPED)
add_actual_surface_frame(trace, 70, 130_000_000, 3_000_000, layer=OTHER_LAYER)
add_actual_surface_frame(
    trace, 80, 150_000_000, 4_000_000, present_type=PRESENT_DROPPED)
add_actual_surface_frame(trace, 90, 170_000_000, 3_000_000)

sys.stdout.buffer.write(trace.trace.SerializeToString())
