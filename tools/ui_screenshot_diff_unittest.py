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
"""Unit tests for tools/ui_screenshot_diff.py.

Run: python3 -m unittest tools/ui_screenshot_diff_unittest.py
"""

import os
from pathlib import Path
import sys
import tempfile
import unittest

import cairo

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ui_screenshot_diff  # pylint: disable=wrong-import-position


def _write_solid_png(path: Path, width: int, height: int, rgb, rects=None):
  """Write a solid RGB PNG with optional filled rectangles (x, y, w, h, rgb)."""
  surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, width, height)
  ctx = cairo.Context(surf)
  ctx.set_source_rgb(*rgb)
  ctx.paint()
  for x, y, w, h, col in (rects or []):
    ctx.set_source_rgb(*col)
    ctx.rectangle(x, y, w, h)
    ctx.fill()
  surf.write_to_png(str(path))


class UiScreenshotDiffTest(unittest.TestCase):

  def setUp(self):
    self.tmp = tempfile.TemporaryDirectory()
    self.addCleanup(self.tmp.cleanup)
    self.root = Path(self.tmp.name)

  def test_parse_helpers(self):
    self.assertEqual(ui_screenshot_diff.parse_size('260x95'), (260, 95))
    self.assertEqual(ui_screenshot_diff.parse_size('0x0'), (0, 0))
    with self.assertRaises(ValueError):
      ui_screenshot_diff.parse_size('260')
    with self.assertRaises(ValueError):
      ui_screenshot_diff.parse_size('-1x10')

    self.assertEqual(
        ui_screenshot_diff.parse_rect('10,20,300,200'),
        {
            'x': 10,
            'y': 20,
            'width': 300,
            'height': 200,
        },
    )
    with self.assertRaises(ValueError):
      ui_screenshot_diff.parse_rect('10,20,0,200')

  def test_identical_images_fail_gate(self):
    before = self.root / 'before.png'
    after = self.root / 'after.png'
    _write_solid_png(before, 800, 600, (0.1, 0.1, 0.1))
    _write_solid_png(after, 800, 600, (0.1, 0.1, 0.1))

    diff = ui_screenshot_diff.compute_pixel_diff(before, after)
    self.assertTrue(diff['compatible_dimensions'])
    self.assertEqual(diff['changed_pixels'], 0)
    self.assertEqual(diff['pct_changed'], 0.0)
    self.assertIsNone(diff['changed_bbox'])
    self.assertFalse(diff['gate_passed'])

  def test_sha_mask_ignores_bottom_left_version_box(self):
    before = self.root / 'before.png'
    after = self.root / 'after.png'
    _write_solid_png(before, 800, 600, (0.1, 0.1, 0.1))
    # Change only inside the bottom-left 260x95 SHA mask region.
    _write_solid_png(
        after,
        800,
        600,
        (0.1, 0.1, 0.1),
        rects=[(10, 520, 120, 40, (0.9, 0.2, 0.2))],
    )

    masked = ui_screenshot_diff.compute_pixel_diff(before, after)
    self.assertEqual(masked['changed_pixels'], 0)
    self.assertFalse(masked['gate_passed'])

    unmasked = ui_screenshot_diff.compute_pixel_diff(
        before, after, sha_mask_w=0, sha_mask_h=0)
    self.assertEqual(unmasked['changed_pixels'], 120 * 40)
    self.assertTrue(unmasked['gate_passed'])

  def test_outlier_clustering_ignores_stray_pixel(self):
    before = self.root / 'before.png'
    after = self.root / 'after.png'
    _write_solid_png(before, 1000, 700, (0.1, 0.1, 0.1))
    # Real 40x30 UI change at (400, 200) plus a stray 1x1 flicker at (990, 10).
    _write_solid_png(
        after,
        1000,
        700,
        (0.1, 0.1, 0.1),
        rects=[
            (400, 200, 40, 30, (0.9, 0.9, 0.1)),
            (990, 10, 1, 1, (0.9, 0.9, 0.1)),
        ],
    )

    diff = ui_screenshot_diff.compute_pixel_diff(before, after)
    self.assertTrue(diff['gate_passed'])
    self.assertEqual(diff['raw_changed_bbox']['x2'], 990)
    # Clustered 16x16 cell bbox excludes the stray 1px outlier at x=990.
    self.assertLessEqual(diff['changed_bbox']['x2'], 447)
    self.assertGreaterEqual(diff['changed_bbox']['x1'], 400)

  def test_dimension_mismatch(self):
    before = self.root / 'before.png'
    after = self.root / 'after.png'
    _write_solid_png(before, 800, 600, (0.1, 0.1, 0.1))
    _write_solid_png(after, 640, 480, (0.1, 0.1, 0.1))

    diff = ui_screenshot_diff.compute_pixel_diff(before, after)
    self.assertFalse(diff['compatible_dimensions'])
    self.assertFalse(diff['gate_passed'])

  def test_compute_crop_rect_enforces_minimum_context(self):
    x1, y1, x2, y2 = ui_screenshot_diff.compute_crop_rect(
        1440, 900, {
            'x1': 700,
            'y1': 400,
            'x2': 720,
            'y2': 420,
        })
    self.assertGreaterEqual(x2 - x1, 560)
    self.assertGreaterEqual(y2 - y1, 320)
    self.assertGreaterEqual(x1, 0)
    self.assertLessEqual(x2, 1440)
    self.assertGreaterEqual(y1, 0)
    self.assertLessEqual(y2, 900)

  def test_compute_crop_rect_component_harness_unions_popup(self):
    x1, y1, x2, y2 = ui_screenshot_diff.compute_crop_rect(
        1440,
        900,
        changed_bbox={
            'x1': 200,
            'y1': 120,
            'x2': 500,
            'y2': 380,
        },
        mode='component_harness',
        harness_rect={
            'x': 220,
            'y': 140,
            'width': 160,
            'height': 100,
        },
    )
    # Includes both the harness frame (+24) and the overflowing popup (+32).
    self.assertEqual((x1, y1, x2, y2), (168, 88, 532, 412))

  def test_render_side_by_side_and_single_panel(self):
    before = self.root / 'before.png'
    after = self.root / 'after.png'
    _write_solid_png(before, 1200, 800, (0.12, 0.14, 0.18))
    _write_solid_png(
        after,
        1200,
        800,
        (0.12, 0.14, 0.18),
        rects=[(500, 300, 80, 40, (0.2, 0.8, 0.5))],
    )
    diff = ui_screenshot_diff.compute_pixel_diff(before, after)

    side_by_side = self.root / 'diff.png'
    info = ui_screenshot_diff.render_comparison_png(
        before, after, side_by_side, pixel_diff=diff)
    self.assertTrue(side_by_side.is_file())
    self.assertFalse(info['single_panel'])
    self.assertTrue(info['highlighted'])
    surf = cairo.ImageSurface.create_from_png(str(side_by_side))
    self.assertEqual([surf.get_width(), surf.get_height()], info['output_dims'])

    single = self.root / 'single.png'
    single_info = ui_screenshot_diff.render_comparison_png(
        None,
        after,
        single,
        mode='component_harness',
        harness_rect={
            'x': 480,
            'y': 280,
            'width': 120,
            'height': 80,
        },
    )
    self.assertTrue(single.is_file())
    self.assertTrue(single_info['single_panel'])
    self.assertFalse(single_info['highlighted'])


if __name__ == '__main__':
  unittest.main()
