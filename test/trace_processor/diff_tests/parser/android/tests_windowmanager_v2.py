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

from python.generators.diff_tests.testing import Path
from python.generators.diff_tests.testing import Csv
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite


class WindowManagerV2(TestSuite):

  def test_snapshot_has_expected_rows(self):
    return DiffTestBlueprint(
        trace=Path('windowmanager_v2.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.winscope.windowmanager;
        SELECT
          ts
        FROM
          android_windowmanager;
        """,
        out=Csv("""
        "ts"
        558296470731
        558884171862
        """))

  def test_snapshot_has_expected_args(self):
    return DiffTestBlueprint(
        trace=Path('windowmanager_v2.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.winscope.windowmanager;
        SELECT
          args.key, args.display_value
        FROM
          android_windowmanager AS vc JOIN args ON vc.arg_set_id = args.arg_set_id
        WHERE vc.id = 0
        ORDER BY args.key;
        """,
        out=Csv("""
        "key","display_value"
        "elapsed_realtime_nanos","558296470731"
        "window_manager_service.policy.keyguard_draw_complete","true"
        "window_manager_service.policy.keyguard_occluded_pending","false"
        "window_manager_service.policy.orientation","SCREEN_ORIENTATION_UNSPECIFIED"
        "window_manager_service.policy.rotation","ROTATION_0"
        "window_manager_service.policy.rotation_mode","USER_ROTATION_LOCKED"
        "window_manager_service.policy.screen_on_fully","true"
        "window_manager_service.policy.window_manager_draw_complete","true"
        "window_manager_service.version","2"
        """))

  def test_windowcontainer_has_expected_rows(self):
    return DiffTestBlueprint(
        trace=Path('windowmanager_v2.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.winscope.windowmanager;
        SELECT
          COUNT(*)
        FROM
          android_windowmanager_windowcontainer;
        """,
        out=Csv("""
        "COUNT(*)"
        4
        """))
