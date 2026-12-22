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
"""Capture and compare before/after screenshots of Perfetto UI changes.

Subcommands:
  compare  Compute a masked pixel diff between before/after PNGs, auto-crop to
           the changed region, highlight the diff, and render a labeled
           side-by-side PNG (or a single-panel AFTER PNG when --before is
           omitted).
  capture  Capture a deterministic headless Chromium screenshot of a URL.
"""

from __future__ import annotations

import argparse
import json
import math
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from typing import Any, Dict, List, Optional, Tuple

DEFAULT_SHA_MASK_W = 260
DEFAULT_SHA_MASK_H = 95
DEFAULT_PIXEL_THRESHOLD = 12
MIN_PCT_CHANGED_GATE = 0.002


def _import_cairo():
  try:
    import cairo  # pylint: disable=import-outside-toplevel
  except ImportError as exc:
    raise RuntimeError(
        'pycairo is required for `compare` (install python3-cairo or '
        '`pip install pycairo`).') from exc
  return cairo


def parse_size(spec: str) -> Tuple[int, int]:
  """Parse a WxH string (e.g. '260x95') into (width, height)."""
  parts = spec.lower().split('x')
  if len(parts) != 2:
    raise ValueError(f'expected WxH size, got {spec!r}')
  w, h = int(parts[0]), int(parts[1])
  if w < 0 or h < 0:
    raise ValueError(f'size dimensions must be non-negative, got {spec!r}')
  return w, h


def parse_rect(spec: str) -> Dict[str, int]:
  """Parse an 'x,y,w,h' string into a rect dictionary."""
  parts = [p.strip() for p in spec.split(',')]
  if len(parts) != 4:
    raise ValueError(f'expected x,y,w,h rect, got {spec!r}')
  x, y, w, h = (int(p) for p in parts)
  if w <= 0 or h <= 0:
    raise ValueError(f'rect width and height must be positive, got {spec!r}')
  return {'x': x, 'y': y, 'width': w, 'height': h}


def _draw_rounded_rect(ctx, x: float, y: float, w: float, h: float,
                       r: float) -> None:
  r = min(r, w / 2.0, h / 2.0)
  ctx.new_sub_path()
  ctx.arc(x + w - r, y + r, r, -math.pi / 2, 0)
  ctx.arc(x + w - r, y + h - r, r, 0, math.pi / 2)
  ctx.arc(x + r, y + h - r, r, math.pi / 2, math.pi)
  ctx.arc(x + r, y + r, r, math.pi, 3 * math.pi / 2)
  ctx.close_path()


def compute_pixel_diff(
    before_path: Path,
    after_path: Path,
    sha_mask_w: int = DEFAULT_SHA_MASK_W,
    sha_mask_h: int = DEFAULT_SHA_MASK_H,
    threshold: int = DEFAULT_PIXEL_THRESHOLD,
) -> Dict[str, Any]:
  """Compute masked pixel diff with 16x16 grid clustering for outlier resistance.

  Masks the bottom-left (sha_mask_w x sha_mask_h) region where Perfetto UI
  renders the build version SHA, then computes the changed pixel percentage
  and an outlier-resistant bounding box.
  """
  cairo = _import_cairo()
  bsurf = cairo.ImageSurface.create_from_png(str(before_path))
  asurf = cairo.ImageSurface.create_from_png(str(after_path))
  bw, bh = bsurf.get_width(), bsurf.get_height()
  aw, ah = asurf.get_width(), asurf.get_height()
  if (bw, bh) != (aw, ah):
    return {
        'compatible_dimensions': False,
        'before_dims': [bw, bh],
        'after_dims': [aw, ah],
        'pct_changed': None,
        'gate_passed': False,
        'reason': f'Dimension mismatch: Before {bw}x{bh} vs After {aw}x{ah}',
    }

  w, h = aw, ah
  bdata = memoryview(bsurf.get_data())
  adata = memoryview(asurf.get_data())
  stride = asurf.get_stride()

  mask_y0 = max(0, h - sha_mask_h) if sha_mask_h > 0 else h
  mask_x1 = min(w, sha_mask_w) if sha_mask_w > 0 else 0

  cell_size = 16
  gw = (w + cell_size - 1) // cell_size
  gh = (h + cell_size - 1) // cell_size
  cell_counts = [0] * (gw * gh)

  total_unmasked = 0
  changed = 0
  raw_min_x, raw_min_y = w, h
  raw_max_x, raw_max_y = -1, -1

  for y in range(h):
    row_off = y * stride
    in_mask_y = y >= mask_y0
    cy_row = (y // cell_size) * gw
    for x in range(w):
      if in_mask_y and x < mask_x1:
        continue
      total_unmasked += 1
      off = row_off + (x << 2)
      # Cairo ARGB32 stores channels in BGRA order on little-endian hosts.
      if (abs(bdata[off] - adata[off]) > threshold or
          abs(bdata[off + 1] - adata[off + 1]) > threshold or
          abs(bdata[off + 2] - adata[off + 2]) > threshold):
        changed += 1
        if x < raw_min_x:
          raw_min_x = x
        if x > raw_max_x:
          raw_max_x = x
        if y < raw_min_y:
          raw_min_y = y
        if y > raw_max_y:
          raw_max_y = y
        cell_counts[cy_row + (x // cell_size)] += 1

  pct = (changed / total_unmasked * 100.0) if total_unmasked else 0.0
  raw_bbox = ({
      'x1': raw_min_x,
      'y1': raw_min_y,
      'x2': raw_max_x,
      'y2': raw_max_y,
  } if raw_max_x >= 0 else None)

  # Require >= 3 changed pixels per 16x16 cell when total changed pixels >= 25
  # so a stray 1px scrollbar flicker does not expand the crop to the full page.
  min_cell_px = 3 if changed >= 25 else 1
  c_min_x, c_min_y = w, h
  c_max_x, c_max_y = -1, -1
  for cy in range(gh):
    row_base = cy * gw
    for cx in range(gw):
      if cell_counts[row_base + cx] >= min_cell_px:
        x1 = cx * cell_size
        y1 = cy * cell_size
        x2 = min(w - 1, x1 + cell_size - 1)
        y2 = min(h - 1, y1 + cell_size - 1)
        if x1 < c_min_x:
          c_min_x = x1
        if y1 < c_min_y:
          c_min_y = y1
        if x2 > c_max_x:
          c_max_x = x2
        if y2 > c_max_y:
          c_max_y = y2

  if c_max_x >= 0 and raw_bbox:
    changed_bbox = {
        'x1': max(raw_bbox['x1'], c_min_x),
        'y1': max(raw_bbox['y1'], c_min_y),
        'x2': min(raw_bbox['x2'], c_max_x),
        'y2': min(raw_bbox['y2'], c_max_y),
    }
  else:
    changed_bbox = raw_bbox

  return {
      'compatible_dimensions': True,
      'dimensions': [w, h],
      'masked_sha_box': {
          'x1': 0,
          'y1': mask_y0,
          'x2': mask_x1,
          'y2': h,
      },
      'total_unmasked_pixels': total_unmasked,
      'changed_pixels': changed,
      'pct_changed': round(pct, 4),
      'changed_bbox': changed_bbox,
      'raw_changed_bbox': raw_bbox,
      'gate_passed': pct >= MIN_PCT_CHANGED_GATE,
  }


def compute_crop_rect(
    img_w: int,
    img_h: int,
    changed_bbox: Optional[Dict[str, int]],
    mode: str = 'default',
    harness_rect: Optional[Dict[str, int]] = None,
) -> Tuple[int, int, int, int]:
  """Compute a context-preserving crop rectangle (x1, y1, x2, y2)."""
  if mode == 'component_harness' and harness_rect:
    hx1 = max(0, int(harness_rect['x']) - 24)
    hy1 = max(0, int(harness_rect['y']) - 24)
    hx2 = min(img_w, int(harness_rect['x'] + harness_rect['width']) + 24)
    hy2 = min(img_h, int(harness_rect['y'] + harness_rect['height']) + 24)
    if changed_bbox:
      # Union with changed_bbox so overflowing popups or tooltips are kept.
      hx1 = min(hx1, max(0, changed_bbox['x1'] - 32))
      hy1 = min(hy1, max(0, changed_bbox['y1'] - 32))
      hx2 = max(hx2, min(img_w, changed_bbox['x2'] + 32))
      hy2 = max(hy2, min(img_h, changed_bbox['y2'] + 32))
    if hx2 - hx1 >= 80 and hy2 - hy1 >= 60:
      return hx1, hy1, hx2, hy2

  if not changed_bbox:
    return 0, 0, img_w, img_h

  pad = 80
  cx1 = max(0, changed_bbox['x1'] - pad)
  cy1 = max(0, changed_bbox['y1'] - pad)
  cx2 = min(img_w, changed_bbox['x2'] + pad)
  cy2 = min(img_h, changed_bbox['y2'] + pad)

  # Keep at least a 560x320 context window so small edits stay recognizable.
  min_w, min_h = min(560, img_w), min(320, img_h)
  cw, ch = cx2 - cx1, cy2 - cy1
  if cw < min_w:
    extra = (min_w - cw) // 2
    cx1 = max(0, cx1 - extra)
    cx2 = min(img_w, cx1 + min_w)
    cx1 = max(0, cx2 - min_w)
  if ch < min_h:
    extra = (min_h - ch) // 2
    cy1 = max(0, cy1 - extra)
    cy2 = min(img_h, cy1 + min_h)
    cy1 = max(0, cy2 - min_h)

  return cx1, cy1, cx2, cy2


def render_comparison_png(
    before_path: Optional[Path],
    after_path: Path,
    out_path: Path,
    pixel_diff: Optional[Dict[str, Any]] = None,
    mode: str = 'default',
    harness_rect: Optional[Dict[str, int]] = None,
) -> Dict[str, Any]:
  """Render an auto-cropped, highlighted BEFORE / AFTER PNG via Cairo."""
  cairo = _import_cairo()
  asurf = cairo.ImageSurface.create_from_png(str(after_path))
  img_w, img_h = asurf.get_width(), asurf.get_height()
  changed_bbox = (pixel_diff or {}).get('changed_bbox')

  cx1, cy1, cx2, cy2 = compute_crop_rect(img_w, img_h, changed_bbox, mode,
                                         harness_rect)
  crop_w = max(1, cx2 - cx1)
  crop_h = max(1, cy2 - cy1)

  max_panel_w = 760 if before_path else 1200
  scale = min(1.0, max_panel_w / crop_w)
  panel_w = max(1, int(round(crop_w * scale)))
  panel_h = max(1, int(round(crop_h * scale)))

  outer_pad = 16
  header_h = 36
  gap = 16
  out_path.parent.mkdir(parents=True, exist_ok=True)

  if before_path is None:
    out_w = panel_w + outer_pad * 2
    out_h = header_h + panel_h + outer_pad * 2
    out_surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, out_w, out_h)
    ctx = cairo.Context(out_surf)

    ctx.set_source_rgb(0.059, 0.090, 0.165)  # #0f172a
    ctx.paint()

    ctx.select_font_face('DejaVu Sans', cairo.FONT_SLANT_NORMAL,
                         cairo.FONT_WEIGHT_BOLD)
    ctx.set_font_size(14)
    ctx.set_source_rgb(0.204, 0.827, 0.600)  # #34d399
    ctx.move_to(outer_pad, outer_pad + 18)
    ctx.show_text('AFTER  (new view)')

    px, py = outer_pad, outer_pad + header_h
    ctx.save()
    ctx.rectangle(px, py, panel_w, panel_h)
    ctx.clip()
    ctx.translate(px, py)
    ctx.scale(scale, scale)
    ctx.set_source_surface(asurf, -cx1, -cy1)
    ctx.paint()
    ctx.restore()

    ctx.set_source_rgb(0.200, 0.255, 0.333)  # #334155
    ctx.set_line_width(1.0)
    ctx.rectangle(px - 0.5, py - 0.5, panel_w + 1, panel_h + 1)
    ctx.stroke()

    out_surf.write_to_png(str(out_path))
    return {
        'comparison_path': str(out_path),
        'crop_rect': {
            'x1': cx1,
            'y1': cy1,
            'x2': cx2,
            'y2': cy2,
        },
        'output_dims': [out_w, out_h],
        'highlighted': False,
        'single_panel': True,
    }

  bsurf = cairo.ImageSurface.create_from_png(str(before_path))
  out_w = outer_pad * 2 + panel_w * 2 + gap
  out_h = outer_pad * 2 + header_h + panel_h
  out_surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, out_w, out_h)
  ctx = cairo.Context(out_surf)

  ctx.set_source_rgb(0.059, 0.090, 0.165)  # #0f172a
  ctx.paint()

  draw_highlight = False
  hl_rect = None
  if changed_bbox:
    bw_box = max(1, changed_bbox['x2'] - changed_bbox['x1'])
    bh_box = max(1, changed_bbox['y2'] - changed_bbox['y1'])
    area_ratio = (bw_box * bh_box) / float(crop_w * crop_h)
    if area_ratio < 0.72:
      draw_highlight = True
      hl_pad = 6
      hx1 = max(cx1, changed_bbox['x1'] - hl_pad)
      hy1 = max(cy1, changed_bbox['y1'] - hl_pad)
      hx2 = min(cx2, changed_bbox['x2'] + hl_pad)
      hy2 = min(cy2, changed_bbox['y2'] + hl_pad)
      hl_rect = (hx1 - cx1, hy1 - cy1, hx2 - hx1, hy2 - hy1)

  left_x = outer_pad
  right_x = outer_pad + panel_w + gap
  panel_y = outer_pad + header_h

  ctx.select_font_face('DejaVu Sans', cairo.FONT_SLANT_NORMAL,
                       cairo.FONT_WEIGHT_BOLD)
  ctx.set_font_size(14)
  ctx.set_source_rgb(0.945, 0.961, 0.976)  # #f1f5f9
  ctx.move_to(left_x, outer_pad + 18)
  ctx.show_text('BEFORE')

  ctx.set_source_rgb(0.204, 0.827, 0.600)  # #34d399
  ctx.move_to(right_x, outer_pad + 18)
  ctx.show_text('AFTER')

  if draw_highlight:
    ext = ctx.text_extents('AFTER')
    ctx.select_font_face('DejaVu Sans', cairo.FONT_SLANT_NORMAL,
                         cairo.FONT_WEIGHT_NORMAL)
    ctx.set_font_size(12)
    ctx.set_source_rgb(0.961, 0.620, 0.043)  # #f59e0b
    ctx.move_to(right_x + ext.x_advance + 10, outer_pad + 18)
    ctx.show_text('changed region highlighted')

  # Left panel (BEFORE)
  ctx.save()
  ctx.rectangle(left_x, panel_y, panel_w, panel_h)
  ctx.clip()
  ctx.translate(left_x, panel_y)
  ctx.scale(scale, scale)
  ctx.set_source_surface(bsurf, -cx1, -cy1)
  ctx.paint()
  ctx.restore()

  # Right panel (AFTER) + optional highlight box
  ctx.save()
  ctx.rectangle(right_x, panel_y, panel_w, panel_h)
  ctx.clip()
  ctx.translate(right_x, panel_y)
  ctx.scale(scale, scale)
  ctx.set_source_surface(asurf, -cx1, -cy1)
  ctx.paint()

  if draw_highlight and hl_rect:
    rx, ry, rw, rh = hl_rect
    _draw_rounded_rect(ctx, rx, ry, rw, rh, 6.0 / scale)
    ctx.set_source_rgba(0.961, 0.620, 0.043, 0.08)
    ctx.fill_preserve()
    ctx.set_source_rgba(0.961, 0.620, 0.043, 0.90)
    ctx.set_line_width(2.5 / scale)
    ctx.stroke()
  ctx.restore()

  ctx.set_source_rgb(0.200, 0.255, 0.333)  # #334155
  ctx.set_line_width(1.0)
  ctx.rectangle(left_x - 0.5, panel_y - 0.5, panel_w + 1, panel_h + 1)
  ctx.rectangle(right_x - 0.5, panel_y - 0.5, panel_w + 1, panel_h + 1)
  ctx.stroke()

  out_surf.write_to_png(str(out_path))
  return {
      'comparison_path': str(out_path),
      'crop_rect': {
          'x1': cx1,
          'y1': cy1,
          'x2': cx2,
          'y2': cy2,
      },
      'output_dims': [out_w, out_h],
      'highlighted': draw_highlight,
      'single_panel': False,
  }


def find_chrome_binary(explicit: Optional[str] = None) -> str:
  """Locate a Chrome/Chromium executable on PATH."""
  if explicit:
    return explicit
  for candidate in ('google-chrome', 'chromium', 'chromium-browser'):
    found = shutil.which(candidate)
    if found:
      return found
  raise RuntimeError(
      'No Chrome/Chromium binary found on PATH; pass --chrome /path/to/chrome.')


def capture_url(
    url: str,
    out_path: Path,
    width: int = 1440,
    height: int = 900,
    budget_ms: int = 5000,
    chrome_bin: Optional[str] = None,
) -> Path:
  """Capture a deterministic headless Chromium screenshot of `url`."""
  binary = find_chrome_binary(chrome_bin)
  out_path.parent.mkdir(parents=True, exist_ok=True)
  with tempfile.TemporaryDirectory(prefix='perfetto_ui_shot_') as profile_dir:
    cmd = [
        binary,
        '--headless=new',
        '--disable-gpu',
        '--no-sandbox',
        '--disable-dev-shm-usage',
        '--hide-scrollbars',
        '--no-first-run',
        '--disable-extensions',
        f'--window-size={width},{height}',
        f'--virtual-time-budget={budget_ms}',
        f'--user-data-dir={profile_dir}',
        f'--screenshot={out_path}',
        url,
    ]
    subprocess.run(cmd, check=True)
  return out_path


def _cmd_compare(args: argparse.Namespace) -> int:
  before_path = Path(args.before) if args.before else None
  after_path = Path(args.after)
  out_path = Path(args.out)

  sha_w, sha_h = parse_size(args.sha_mask)
  harness_rect = (
      parse_rect(args.harness_rect) if args.harness_rect else None)

  pixel_diff: Optional[Dict[str, Any]] = None
  if before_path is not None:
    pixel_diff = compute_pixel_diff(
        before_path,
        after_path,
        sha_mask_w=sha_w,
        sha_mask_h=sha_h,
        threshold=args.threshold,
    )
    if not pixel_diff['compatible_dimensions']:
      print(json.dumps({'pixel_diff': pixel_diff}, indent=2))
      return 1

  render_info = render_comparison_png(
      before_path=before_path,
      after_path=after_path,
      out_path=out_path,
      pixel_diff=pixel_diff,
      mode=args.mode,
      harness_rect=harness_rect,
  )
  print(
      json.dumps(
          {
              'pixel_diff': pixel_diff,
              'render': render_info,
          },
          indent=2,
      ))
  return 0


def _cmd_capture(args: argparse.Namespace) -> int:
  out_path = capture_url(
      url=args.url,
      out_path=Path(args.out),
      width=args.width,
      height=args.height,
      budget_ms=args.budget_ms,
      chrome_bin=args.chrome,
  )
  print(json.dumps({'screenshot_path': str(out_path)}, indent=2))
  return 0


def build_parser() -> argparse.ArgumentParser:
  parser = argparse.ArgumentParser(
      description=(
          'Capture and compare before/after screenshots of Perfetto UI changes.'
      ))
  sub = parser.add_subparsers(dest='command', required=True)

  cmp_p = sub.add_parser(
      'compare',
      help='Diff, auto-crop, highlight, and composite before/after PNGs.')
  cmp_p.add_argument(
      '--before',
      help='Before PNG path. Omit to render a single-panel AFTER image.')
  cmp_p.add_argument('--after', required=True, help='After PNG path.')
  cmp_p.add_argument('--out', required=True, help='Output composite PNG path.')
  cmp_p.add_argument(
      '--mode',
      choices=('default', 'component_harness'),
      default='default',
      help='Cropping mode (default: default).')
  cmp_p.add_argument(
      '--harness-rect',
      help='Component harness bounding box as x,y,w,h (used with '
      '--mode=component_harness).')
  cmp_p.add_argument(
      '--sha-mask',
      default=f'{DEFAULT_SHA_MASK_W}x{DEFAULT_SHA_MASK_H}',
      help='Bottom-left WxH region masked out during pixel diff (default: '
      f'{DEFAULT_SHA_MASK_W}x{DEFAULT_SHA_MASK_H}; pass 0x0 to disable).')
  cmp_p.add_argument(
      '--threshold',
      type=int,
      default=DEFAULT_PIXEL_THRESHOLD,
      help='Per-channel RGB delta threshold to count a pixel as changed '
      f'(default: {DEFAULT_PIXEL_THRESHOLD}).')
  cmp_p.set_defaults(func=_cmd_compare)

  cap_p = sub.add_parser(
      'capture',
      help='Capture a deterministic headless Chromium screenshot of a URL.')
  cap_p.add_argument('--url', required=True, help='URL to capture.')
  cap_p.add_argument('--out', required=True, help='Output PNG path.')
  cap_p.add_argument('--width', type=int, default=1440, help='Viewport width.')
  cap_p.add_argument(
      '--height', type=int, default=900, help='Viewport height.')
  cap_p.add_argument(
      '--budget-ms',
      type=int,
      default=5000,
      help='Headless Chrome virtual time budget in milliseconds.')
  cap_p.add_argument(
      '--chrome', help='Path to Chrome/Chromium executable (auto-detected).')
  cap_p.set_defaults(func=_cmd_capture)

  return parser


def main(argv: Optional[List[str]] = None) -> int:
  parser = build_parser()
  args = parser.parse_args(argv)
  try:
    return args.func(args)
  except (RuntimeError, ValueError, FileNotFoundError) as exc:
    sys.stderr.write(f'error: {exc}\n')
    return 1


if __name__ == '__main__':
  sys.exit(main())
