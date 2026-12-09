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

from python.generators.diff_tests.testing import Csv, Systrace
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite


class Workqueue(TestSuite):

  def test_systrace_workqueue_missing_function(self):
    """workqueue_execute_start lines without a function name are skipped,
    and a well-formed line still makes a slice."""
    return DiffTestBlueprint(
        trace=Systrace(
            """          kworker/0:1-12    [000] .....   100.000000: workqueue_execute_start:
          kworker/0:1-12    [000] .....   100.000010: workqueue_execute_start: work struct 0000000012345678
          kworker/0:1-12    [000] .....   100.000100: workqueue_execute_start: work struct 0000000012345678: function foo
          kworker/0:1-12    [000] .....   100.000200: workqueue_execute_end: work struct 0000000012345678
          """),
        query="""
        SELECT ts, dur, category, name FROM slice;
        """,
        out=Csv("""
        "ts","dur","category","name"
        100000100000,100000,"workqueue","foo"
        """))
