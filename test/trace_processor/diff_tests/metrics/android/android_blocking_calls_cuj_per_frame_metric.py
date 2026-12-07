#!/usr/bin/env python3
# Copyright (C) 2024 The Android Open Source Project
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

import synth_common
from os import sys

SYSUI_PID = 5000
SYSUI_UI_TID = 5020
# WM Shell's main thread, which lives in the SystemUI process.
WMSHELL_TID = 5030
LAUNCHER_PID = 6000
LAUNCHER_UI_TID = 6020

# RenderThread
SYSUI_RTID = 1555
HWUI_TID = 1556
LAUNCHER_RTID = 1655

SYSUI_PACKAGE = "com.android.systemui"
LAUNCHER_PACKAGE = "com.google.android.apps.nexuslauncher"

SYSUI_UID = 10001
LAUNCHER_UID = 10002

LAYER_1 = "TX - first_layer#0"
LAYER_2 = "TX - second_layer#1"
LAYER_3 = "TX - third_layer#2"
LAYER_TASK_LEASH = "TX - Task=42#3"

FIRST_CUJ = "J<BACK_PANEL_ARROW>"
SECOND_CUJ = "J<CUJ_NAME>"
SHELL_CUJ = "J<SHELL_LEASH_ANIMATION>"


def add_expected_surface_frame_events(ts, dur, token, pid):
  trace.add_expected_surface_frame_start_event(
      ts=ts,
      cookie=100000 + token,
      token=token,
      display_frame_token=100 + token,
      pid=pid,
      layer_name='')
  trace.add_frame_end_event(ts=ts + dur, cookie=100000 + token)


def add_actual_surface_frame_events(ts, dur, token, layer, pid):
  cookie = token + 1
  trace.add_actual_surface_frame_start_event(
      ts=ts,
      cookie=100002 + cookie,
      token=token,
      display_frame_token=token + 100,
      pid=pid,
      present_type=1,
      on_time_finish=1,
      gpu_composition=0,
      jank_type=1,
      prediction_type=3,
      layer_name=layer)
  trace.add_frame_end_event(ts=ts + dur, cookie=100002 + cookie)


def add_blocking_calls_per_frame_multiple_cuj_instance(trace, cuj_name):

  # add a new CUJ in trace.
  trace.add_async_atrace_for_thread(
      ts=25_000_000,
      ts_end=77_000_000,
      buf=cuj_name,
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID)
  trace.add_async_atrace_for_thread(
      ts=83_000_000,
      ts_end=102_000_000,
      buf=cuj_name,
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID)

  trace.add_atrace_instant(
      ts=25_000_001,
      buf=cuj_name + "#UIThread",
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID)

  trace.add_atrace_instant(
      ts=83_000_001,
      buf=cuj_name + "#UIThread",
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID)

  trace.add_atrace_instant_for_track(
      ts=25_000_001,
      buf="FT#beginVsync#20",
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID,
      track_name=cuj_name)

  trace.add_atrace_instant_for_track(
      ts=25_000_010,
      buf="FT#layerId#0",
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID,
      track_name=cuj_name)

  trace.add_atrace_instant_for_track(
      ts=76_000_001,
      buf="FT#endVsync#30",
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID,
      track_name=cuj_name)

  trace.add_atrace_instant_for_track(
      ts=83_000_001,
      buf="FT#beginVsync#60",
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID,
      track_name=cuj_name)

  trace.add_atrace_instant_for_track(
      ts=83_000_010,
      buf="FT#layerId#2",
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID,
      track_name=cuj_name)

  trace.add_atrace_instant_for_track(
      ts=101_000_001,
      buf="FT#endVsync#70",
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID,
      track_name=cuj_name)

  # Add Choreographer#doFrame outside CUJ boundary. This frame will not be considered during
  # metric calculation.

  trace.add_frame(
      vsync=15,
      ts_do_frame=9_000_000,
      ts_end_do_frame=15_000_000,
      tid=SYSUI_UI_TID,
      pid=SYSUI_PID)

  trace.add_atrace_for_thread(
      ts=10_000_000,
      ts_end=12_000_000,
      buf="DrawFrames 15",
      tid=SYSUI_RTID,
      pid=SYSUI_PID)

  # Add Choreographer#doFrame slices within CUJ boundary.
  trace.add_frame(
      vsync=20,
      ts_do_frame=26_000_000,
      ts_end_do_frame=32_000_000,
      tid=SYSUI_UI_TID,
      pid=SYSUI_PID)

  trace.add_atrace_for_thread(
      ts=27_000_000,
      ts_end=28_000_000,
      buf="DrawFrames 20",
      tid=SYSUI_RTID,
      pid=SYSUI_PID)

  trace.add_frame(
      vsync=22,
      ts_do_frame=43_000_000,
      ts_end_do_frame=49_000_000,
      tid=SYSUI_UI_TID,
      pid=SYSUI_PID)

  trace.add_atrace_for_thread(
      ts=44_000_000,
      ts_end=45_000_000,
      buf="DrawFrames 22",
      tid=SYSUI_RTID,
      pid=SYSUI_PID)

  trace.add_frame(
      vsync=24,
      ts_do_frame=60_000_000,
      ts_end_do_frame=65_000_000,
      tid=SYSUI_UI_TID,
      pid=SYSUI_PID)

  trace.add_atrace_for_thread(
      ts=61_000_000,
      ts_end=62_000_000,
      buf="DrawFrames 24",
      tid=SYSUI_RTID,
      pid=SYSUI_PID)

  trace.add_frame(
      vsync=65,
      ts_do_frame=84_000_000,
      ts_end_do_frame=89_000_000,
      tid=SYSUI_UI_TID,
      pid=SYSUI_PID)

  trace.add_atrace_for_thread(
      ts=85_000_000,
      ts_end=86_000_000,
      buf="DrawFrames 65",
      tid=SYSUI_RTID,
      pid=SYSUI_PID)

  trace.add_atrace_begin(
      ts=27_000_000, buf="binder transaction", tid=SYSUI_UI_TID, pid=SYSUI_PID)
  trace.add_atrace_end(ts=27_500_000, tid=SYSUI_UI_TID, pid=SYSUI_PID)

  trace.add_atrace_begin(
      ts=27_500_000, buf="binder transaction", tid=SYSUI_UI_TID, pid=SYSUI_PID)
  trace.add_atrace_end(ts=30_000_000, tid=SYSUI_UI_TID, pid=SYSUI_PID)

  trace.add_atrace_begin(
      ts=30_000_000, buf="animation", tid=SYSUI_UI_TID, pid=SYSUI_PID)
  trace.add_atrace_end(ts=32_000_000, tid=SYSUI_UI_TID, pid=SYSUI_PID)

  trace.add_atrace_begin(
      ts=62_000_000, buf="animation", tid=SYSUI_UI_TID, pid=SYSUI_PID)
  trace.add_atrace_end(ts=64_000_000, tid=SYSUI_UI_TID, pid=SYSUI_PID)

  trace.add_atrace_begin(
      ts=86_000_000, buf="binder transaction", tid=SYSUI_UI_TID, pid=SYSUI_PID)
  trace.add_atrace_end(ts=88_500_000, tid=SYSUI_UI_TID, pid=SYSUI_PID)

  trace.add_atrace_begin(
      ts=27_100_000,
      buf="CreateGraphicsPipeline",
      tid=SYSUI_RTID,
      pid=SYSUI_PID)
  trace.add_atrace_end(ts=27_900_000, tid=SYSUI_RTID, pid=SYSUI_PID)

  trace.add_atrace_begin(
      ts=27_100_000,
      buf="drawLayer [TestLayer] 100.0 x 100.0",
      tid=SYSUI_RTID,
      pid=SYSUI_PID)
  trace.add_atrace_end(ts=27_200_000, tid=SYSUI_RTID, pid=SYSUI_PID)

  trace.add_atrace_begin(
      ts=27_200_000,
      buf="Texture upload(1234) 64x64",
      tid=SYSUI_RTID,
      pid=SYSUI_PID)
  trace.add_atrace_end(ts=27_300_000, tid=SYSUI_RTID, pid=SYSUI_PID)

  trace.add_atrace_begin(
      ts=27_300_000, buf="flush layers", tid=SYSUI_RTID, pid=SYSUI_PID)
  trace.add_atrace_end(ts=27_400_000, tid=SYSUI_RTID, pid=SYSUI_PID)

  trace.add_atrace_begin(
      ts=27_400_000, buf="flush commands", tid=SYSUI_RTID, pid=SYSUI_PID)
  trace.add_atrace_end(ts=27_500_000, tid=SYSUI_RTID, pid=SYSUI_PID)

  trace.add_atrace_begin(
      ts=27_500_000, buf="queueBuffer", tid=SYSUI_RTID, pid=SYSUI_PID)
  trace.add_atrace_end(ts=27_600_000, tid=SYSUI_RTID, pid=SYSUI_PID)

  trace.add_sched(
      ts=27_400_000, prev_pid=0, next_pid=HWUI_TID, next_comm="hwuiTask1")
  trace.add_sched(
      ts=27_600_000,
      prev_pid=HWUI_TID,
      next_pid=0,
      prev_comm="hwuiTask1",
      prev_state='S')

  # Add expected and actual frames.
  add_expected_surface_frame_events(
      ts=10_000_000, dur=16_000_000, token=15, pid=SYSUI_PID)
  add_actual_surface_frame_events(
      ts=10_000_000, dur=16_000_000, token=15, layer=LAYER_1, pid=SYSUI_PID)

  add_expected_surface_frame_events(
      ts=27_000_000, dur=16_000_000, token=20, pid=SYSUI_PID)
  add_actual_surface_frame_events(
      ts=27_000_000, dur=7_000_000, token=20, layer=LAYER_1, pid=SYSUI_PID)

  add_expected_surface_frame_events(
      ts=44_000_000, dur=16_000_000, token=22, pid=SYSUI_PID)
  add_actual_surface_frame_events(
      ts=44_000_000, dur=7_000_000, token=22, layer=LAYER_1, pid=SYSUI_PID)

  add_expected_surface_frame_events(
      ts=61_000_000, dur=16_000_000, token=24, pid=SYSUI_PID)
  add_actual_surface_frame_events(
      ts=61_000_000, dur=6_000_000, token=24, layer=LAYER_1, pid=SYSUI_PID)

  add_expected_surface_frame_events(
      ts=85_000_000, dur=16_000_000, token=65, pid=SYSUI_PID)
  add_actual_surface_frame_events(
      ts=85_000_000, dur=6_000_000, token=65, layer=LAYER_3, pid=SYSUI_PID)


def add_blocking_call_crossing_frame_boundary(trace, cuj_name):

  # add a new CUJ in trace.
  trace.add_async_atrace_for_thread(
      ts=120_000_000,
      ts_end=145_000_000,
      buf=cuj_name,
      pid=LAUNCHER_PID,
      tid=LAUNCHER_UI_TID)

  trace.add_atrace_instant(
      ts=120_000_001,
      buf=cuj_name + "#UIThread",
      pid=LAUNCHER_PID,
      tid=LAUNCHER_UI_TID)

  trace.add_atrace_instant_for_track(
      ts=120_000_002,
      buf="FT#beginVsync#80",
      pid=LAUNCHER_PID,
      tid=LAUNCHER_UI_TID,
      track_name=cuj_name)

  trace.add_atrace_instant_for_track(
      ts=120_000_010,
      buf="FT#layerId#1",
      pid=LAUNCHER_PID,
      tid=LAUNCHER_UI_TID,
      track_name=cuj_name)

  trace.add_atrace_instant_for_track(
      ts=144_000_001,
      buf="FT#endVsync#90",
      pid=LAUNCHER_PID,
      tid=LAUNCHER_UI_TID,
      track_name=cuj_name)

  # Add Choreographer#doFrame outside CUJ boundary. This frame will not be considered during
  # metric calculation.
  trace.add_frame(
      vsync=75,
      ts_do_frame=103_000_000,
      ts_end_do_frame=110_000_000,
      tid=LAUNCHER_UI_TID,
      pid=LAUNCHER_PID)

  trace.add_atrace_for_thread(
      ts=104_000_000,
      ts_end=105_000_000,
      buf="DrawFrames 75",
      tid=LAUNCHER_RTID,
      pid=LAUNCHER_PID)

  # Add Choreographer#doFrame slices within CUJ boundary.
  trace.add_frame(
      vsync=80,
      ts_do_frame=120_000_000,
      ts_end_do_frame=126_000_000,
      tid=LAUNCHER_UI_TID,
      pid=LAUNCHER_PID)

  trace.add_atrace_for_thread(
      ts=121_000_000,
      ts_end=122_000_000,
      buf="DrawFrames 80",
      tid=LAUNCHER_RTID,
      pid=LAUNCHER_PID)

  trace.add_atrace_for_thread(
      ts=121_500_000,
      ts_end=121_700_000,
      buf="waitForBufferRelease",
      tid=LAUNCHER_RTID,
      pid=LAUNCHER_PID)

  trace.add_frame(
      vsync=82,
      ts_do_frame=141_000_000,
      ts_end_do_frame=143_000_000,
      tid=LAUNCHER_UI_TID,
      pid=LAUNCHER_PID)

  trace.add_atrace_for_thread(
      ts=142_000_000,
      ts_end=142_500_000,
      buf="DrawFrames 82",
      tid=LAUNCHER_RTID,
      pid=LAUNCHER_PID)

  trace.add_atrace_begin(
      ts=127_000_000, buf="animation", tid=LAUNCHER_UI_TID, pid=LAUNCHER_PID)
  trace.add_atrace_end(ts=138_000_000, tid=LAUNCHER_UI_TID, pid=LAUNCHER_PID)

  # Add expected and actual frames.
  add_expected_surface_frame_events(
      ts=104_000_000, dur=16_000_000, token=75, pid=LAUNCHER_PID)
  add_actual_surface_frame_events(
      ts=104_000_000, dur=16_000_000, token=75, layer=LAYER_2, pid=LAUNCHER_PID)

  add_expected_surface_frame_events(
      ts=121_000_000, dur=16_000_000, token=80, pid=LAUNCHER_PID)
  add_actual_surface_frame_events(
      ts=121_000_000, dur=7_000_000, token=80, layer=LAYER_2, pid=LAUNCHER_PID)

  add_expected_surface_frame_events(
      ts=139_000_000, dur=16_000_000, token=82, pid=LAUNCHER_PID)
  add_actual_surface_frame_events(
      ts=139_000_000, dur=6_000_000, token=82, layer=LAYER_2, pid=LAUNCHER_PID)


def add_ignored_latency_cujs(trace):
  cuj_1 = "L<IGNORED_CUJ_1>"
  cuj_2 = "L<IGNORED_CUJ_2>"
  trace.add_async_atrace_for_thread(
      ts=150_000_000,
      ts_end=155_000_000,
      buf=cuj_1,
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID)
  trace.add_async_atrace_for_thread(
      ts=156_000_000,
      ts_end=160_000_000,
      buf=cuj_2,
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID)

  trace.add_atrace_instant(
      ts=150_000_001, buf=cuj_1 + "#UIThread", pid=SYSUI_PID, tid=SYSUI_UI_TID)

  trace.add_atrace_instant(
      ts=156_000_001, buf=cuj_2 + "#UIThread", pid=SYSUI_PID, tid=SYSUI_UI_TID)

  trace.add_atrace_instant_for_track(
      ts=150_000_002,
      buf="FT#beginVsync#90",
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID,
      track_name=cuj_1)

  trace.add_atrace_instant_for_track(
      ts=150_000_010,
      buf="FT#layerId#0",
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID,
      track_name=cuj_1)

  trace.add_atrace_instant_for_track(
      ts=154_000_001,
      buf="FT#endVsync#92",
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID,
      track_name=cuj_1)

  trace.add_atrace_instant_for_track(
      ts=156_000_002,
      buf="FT#beginVsync#94",
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID,
      track_name=cuj_2)

  trace.add_atrace_instant_for_track(
      ts=156_000_010,
      buf="FT#layerId#0",
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID,
      track_name=cuj_2)

  trace.add_atrace_instant_for_track(
      ts=156_000_001,
      buf="FT#endVsync#96",
      pid=SYSUI_PID,
      tid=SYSUI_UI_TID,
      track_name=cuj_2)


def add_shell_cuj_without_draw_frames(trace, cuj_name):
  # A WM Shell style CUJ: every Choreographer#doFrame on wmshell.main only
  # applies a SurfaceControl transaction to a task leash, tagged with the
  # frame's vsync id. SurfaceFlinger therefore emits an actual frame timeline
  # slice for the leash layer, but RenderThread never draws (no DrawFrames).
  # The thread is declared here, after the other CUJs, so that the utids of
  # the threads used by the other CUJs are unchanged.
  trace.add_packet()
  trace.add_thread(
      tid=WMSHELL_TID,
      tgid=SYSUI_PID,
      cmdline="wmshell.main",
      name="wmshell.main")
  trace.add_ftrace_packet(cpu=0)

  trace.add_async_atrace_for_thread(
      ts=200_000_000,
      ts_end=270_000_000,
      buf=cuj_name,
      pid=SYSUI_PID,
      tid=WMSHELL_TID)

  trace.add_atrace_instant(
      ts=200_000_001,
      buf=cuj_name + "#UIThread",
      pid=SYSUI_PID,
      tid=WMSHELL_TID)

  trace.add_atrace_instant_for_track(
      ts=200_000_002,
      buf="FT#beginVsync#100",
      pid=SYSUI_PID,
      tid=WMSHELL_TID,
      track_name=cuj_name)

  trace.add_atrace_instant_for_track(
      ts=200_000_010,
      buf="FT#layerId#3",
      pid=SYSUI_PID,
      tid=WMSHELL_TID,
      track_name=cuj_name)

  trace.add_atrace_instant_for_track(
      ts=269_000_001,
      buf="FT#endVsync#106",
      pid=SYSUI_PID,
      tid=WMSHELL_TID,
      track_name=cuj_name)

  # Frames 100, 102 and 106: leash transactions only (actual timeline slice,
  # no DrawFrames). They are frames of the CUJ.
  leash_frames = ((100, 201_000_000), (102, 218_000_000), (106, 252_000_000))
  for vsync, ts in leash_frames:
    trace.add_frame(
        vsync=vsync,
        ts_do_frame=ts,
        ts_end_do_frame=ts + 3_000_000,
        tid=WMSHELL_TID,
        pid=SYSUI_PID)

  # Frame 104: RenderThread ran DrawFrames but queued nothing ("Frame skipped:
  # NothingToDraw"), so there is no actual frame timeline slice. It is not a
  # frame of the CUJ.
  trace.add_frame(
      vsync=104,
      ts_do_frame=235_000_000,
      ts_end_do_frame=238_000_000,
      tid=WMSHELL_TID,
      pid=SYSUI_PID)
  trace.add_atrace_for_thread(
      ts=236_000_000,
      ts_end=236_500_000,
      buf="DrawFrames 104",
      tid=SYSUI_RTID,
      pid=SYSUI_PID)

  # Blocking calls on wmshell.main during frames 100, 102 and 106.
  for ts, name in ((202_000_000, "binder transaction"),
                   (219_000_000, "animation"), (253_000_000, "animation")):
    trace.add_atrace_begin(ts=ts, buf=name, tid=WMSHELL_TID, pid=SYSUI_PID)
    trace.add_atrace_end(ts=ts + 1_000_000, tid=WMSHELL_TID, pid=SYSUI_PID)

  # Blocking call on wmshell.main during frame 104, which is not a frame.
  trace.add_atrace_begin(
      ts=237_000_000, buf="binder transaction", tid=WMSHELL_TID, pid=SYSUI_PID)
  trace.add_atrace_end(ts=237_500_000, tid=WMSHELL_TID, pid=SYSUI_PID)

  # RenderThread work during frame 102, which RenderThread did not draw: not
  # attributed to the frame.
  trace.add_atrace_begin(
      ts=220_000_000, buf="queueBuffer", tid=SYSUI_RTID, pid=SYSUI_PID)
  trace.add_atrace_end(ts=220_500_000, tid=SYSUI_RTID, pid=SYSUI_PID)

  # Expected and actual frames, added after all atrace events. Frame 104 has
  # neither, like the skipped frames in real traces.
  for vsync, ts in leash_frames:
    add_expected_surface_frame_events(
        ts=ts - 500_000, dur=16_600_000, token=vsync, pid=SYSUI_PID)
    add_actual_surface_frame_events(
        ts=ts - 500_000,
        dur=4_500_000,
        token=vsync,
        layer=LAYER_TASK_LEASH,
        pid=SYSUI_PID)


def add_process(trace, package_name, uid, pid):
  trace.add_package_list(ts=0, name=package_name, uid=uid, version_code=1)
  trace.add_process(pid=pid, ppid=pid, cmdline=package_name, uid=uid)
  trace.add_thread(tid=pid, tgid=pid, cmdline="MainThread", name="MainThread")


def setup_trace():
  trace = synth_common.create_trace()
  trace.add_packet()
  add_process(trace, package_name=SYSUI_PACKAGE, uid=SYSUI_UID, pid=SYSUI_PID)
  add_process(
      trace, package_name=LAUNCHER_PACKAGE, uid=LAUNCHER_UID, pid=LAUNCHER_PID)

  trace.add_thread(
      tid=SYSUI_UI_TID,
      tgid=SYSUI_PID,
      cmdline="BackPanelUiThre",
      name="BackPanelUiThre")
  trace.add_thread(
      tid=SYSUI_RTID,
      tgid=SYSUI_PID,
      cmdline="RenderThread",
      name="RenderThread")
  trace.add_thread(
      tid=HWUI_TID, tgid=SYSUI_PID, cmdline="hwuiTask1", name="hwuiTask1")
  trace.add_thread(
      tid=LAUNCHER_RTID,
      tgid=LAUNCHER_PID,
      cmdline="RenderThread",
      name="RenderThread")

  trace.add_ftrace_packet(cpu=0)
  return trace


trace = setup_trace()
add_blocking_calls_per_frame_multiple_cuj_instance(trace, FIRST_CUJ)
trace.add_ftrace_packet(cpu=0)
add_blocking_call_crossing_frame_boundary(trace, SECOND_CUJ)
trace.add_ftrace_packet(cpu=0)
add_ignored_latency_cujs(trace)
trace.add_ftrace_packet(cpu=0)
add_shell_cuj_without_draw_frames(trace, SHELL_CUJ)
sys.stdout.buffer.write(trace.trace.SerializeToString())
