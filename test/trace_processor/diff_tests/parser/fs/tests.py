#!/usr/bin/env python3
# Copyright (C) 2023 The Android Open Source Project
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

from python.generators.diff_tests.testing import Path, DataPath, Metric
from python.generators.diff_tests.testing import Csv, Json, TextProto
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite


class Fs(TestSuite):

  def test_f2fs_iostat(self):
    return DiffTestBlueprint(
        trace=Path('f2fs_iostat.textproto'),
        query="""
        SELECT
          name,
          ts,
          value
        FROM
          counter AS c
        JOIN
          counter_track AS ct
          ON c.track_id = ct.id
        ORDER BY name, ts;
        """,
        out=Path('f2fs_iostat.out'))

  def test_f2fs_iostat_latency(self):
    return DiffTestBlueprint(
        trace=Path('f2fs_iostat_latency.textproto'),
        query="""
        SELECT
          name,
          ts,
          value
        FROM
          counter AS c
        JOIN
          counter_track AS ct
          ON c.track_id = ct.id
        ORDER BY name, ts;
        """,
        out=Path('f2fs_iostat_latency.out'))

  def test_filemap_folio_order_and_access_events(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          ftrace_events {
            cpu: 0
            event {
              timestamp: 1000
              pid: 42
              mm_filemap_add_to_page_cache {
                pfn: 500 i_ino: 101 index: 4 s_dev: 65029 order: 3
              }
            }
            event {
              timestamp: 2000
              pid: 42
              mm_filemap_delete_from_page_cache {
                pfn: 500 i_ino: 101 index: 4 s_dev: 65029 order: 1
              }
            }
            event {
              timestamp: 3000
              pid: 42
              mm_filemap_fault {
                i_ino: 101 s_dev: 65029 index: 4
              }
            }
            event {
              timestamp: 4000
              pid: 42
              mm_filemap_get_pages {
                i_ino: 101 s_dev: 65029 index: 4 last_index: 11
              }
            }
            event {
              timestamp: 5000
              pid: 42
              mm_filemap_map_pages {
                i_ino: 101 s_dev: 65029 index: 12 last_index: 27
              }
            }
          }
        }
        """),
        query="""
        SELECT
          ts,
          name,
          extract_arg(arg_set_id, 'i_ino') AS i_ino,
          extract_arg(arg_set_id, 's_dev') AS s_dev,
          extract_arg(arg_set_id, 'index') AS idx,
          extract_arg(arg_set_id, 'last_index') AS last_idx,
          extract_arg(arg_set_id, 'order') AS folio_order
        FROM ftrace_event
        ORDER BY ts;
        """,
        out=Csv("""
        "ts","name","i_ino","s_dev","idx","last_idx","folio_order"
        1000,"mm_filemap_add_to_page_cache",101,65029,4,"[NULL]",3
        2000,"mm_filemap_delete_from_page_cache",101,65029,4,"[NULL]",1
        3000,"mm_filemap_fault",101,65029,4,"[NULL]","[NULL]"
        4000,"mm_filemap_get_pages",101,65029,4,11,"[NULL]"
        5000,"mm_filemap_map_pages",101,65029,12,27,"[NULL]"
        """))
