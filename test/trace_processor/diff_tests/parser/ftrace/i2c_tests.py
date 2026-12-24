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

from python.generators.diff_tests.testing import Csv, TextProto
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite


class I2c(TestSuite):

  # The names of the first 256 adapters are interned upfront, 300 is past them.
  def test_i2c_adapter_names(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet { ftrace_events {
          cpu: 1
          event {
            timestamp: 1000
            pid: 10
            i2c_read { adapter_nr: 1 msg_nr: 0 addr: 80 flags: 1 len: 2 }
          }
          event {
            timestamp: 1500
            pid: 10
            i2c_result { adapter_nr: 1 nr_msgs: 1 ret: 1 }
          }
          event {
            timestamp: 2000
            pid: 10
            i2c_write { adapter_nr: 300 msg_nr: 0 addr: 80 flags: 0 len: 2 }
          }
          event {
            timestamp: 2700
            pid: 10
            i2c_result { adapter_nr: 300 nr_msgs: 1 ret: 1 }
          }
        }}
        """),
        query="""
        SELECT name, ts, dur FROM slice ORDER BY ts
        """,
        out=Csv("""
        "name","ts","dur"
        "i2c-1",1000,500
        "i2c-300",2000,700
        """))
