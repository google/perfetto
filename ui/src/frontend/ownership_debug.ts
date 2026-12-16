// Copyright (C) 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

import './ownership_debug.scss';
import m from 'mithril';
import {hash} from '../base/hash';
import type {AnalyticsInternal} from '../core/analytics/analytics_impl';
import {AppImpl} from '../core/app_impl';
import {MAX_INTERVAL_MS} from '../core/analytics/plugin_usage/interval_controller';
import type {UsagePreview} from '../core/analytics/plugin_usage_reporter';
import {
  attributionKey,
  findAttributionAt,
  formatAttribution,
  parseAttributionKey,
  UNATTRIBUTED,
} from '../core/ownership';
import {
  type PointComparison,
  ScreenSnapshot,
} from '../core/screen_share/screen_snapshot';

const REFRESH_MS = 1000;

// The comparison looks up a point every 8 px, about 32,000 points on a large
// screen, so it runs less often.
const COMPARE_REFRESH_MS = 3000;
const COMPARE_STEP = 8;
const COMPARE_EDGE_BAND = 2;

// Unattributed areas use a fixed, bright color so gaps stand out.
const UNATTRIBUTED_COLOR = 'rgba(255, 0, 255, 0.6)';
const DISAGREEMENT_COLOR = 'rgb(230, 0, 0)';

// Boxes smaller than this get no owner name.
const MIN_LABELED_WIDTH = 80;
const MIN_LABELED_HEIGHT = 14;

function fillFor(owner: string): string {
  if (owner === UNATTRIBUTED) return UNATTRIBUTED_COLOR;
  return `hsla(${hash(owner, 360)}, 75%, 50%, 0.35)`;
}

function outlineFor(owner: string): string {
  if (owner === UNATTRIBUTED) return 'rgba(255, 0, 255, 0.9)';
  return `hsla(${hash(owner, 360)}, 75%, 35%, 0.9)`;
}

// A debug overlay that shows who owns the screen:
// - each owner's area, painted from the labeled boxes, with each box
//   outlined and named;
// - a red dot wherever the browser draws something whose owner differs from
//   what the boxes say;
// - a legend with one table of owners: their share of the screen now and,
//   for the next usage report, their share this interval, mouse time and
//   actions (hold Alt for raw numbers); then the disagreements;
// - a readout next to the pointer with the owner under it.
//
// Everything has `pointer-events: none` and no owner label, so the UI stays
// usable and neither the boxes nor the point lookup see the overlay.
export class OwnershipOverlay {
  private root?: HTMLElement;
  private canvas?: HTMLCanvasElement;
  private legend?: HTMLElement;
  private cursor?: HTMLElement;
  private timer?: ReturnType<typeof setInterval>;
  private snapshot?: ScreenSnapshot;
  private comparison?: PointComparison;
  private comparedAt = 0;
  // Whether Alt is held, to show raw numbers.
  private raw = false;

  constructor(
    // Where the usage preview comes from. Tests pass a fake.
    private readonly getAnalytics: () => Pick<
      AnalyticsInternal,
      'usagePreview'
    > = () => AppImpl.instance.analytics,
  ) {}

  toggle(): void {
    this.root ? this.hide() : this.show();
  }

  private show(): void {
    const root = document.createElement('div');
    root.className = 'pf-ownership-overlay';
    const canvas = document.createElement('canvas');
    canvas.className = 'pf-ownership-overlay__canvas';
    const legend = document.createElement('div');
    legend.className = 'pf-ownership-overlay__legend';
    const cursor = document.createElement('div');
    cursor.className = 'pf-ownership-overlay__cursor';
    root.append(canvas, legend, cursor);
    document.body.appendChild(root);
    this.root = root;
    this.canvas = canvas;
    this.legend = legend;
    this.cursor = cursor;
    window.addEventListener('pointermove', this.onPointerMove);
    window.addEventListener('keydown', this.onKey);
    window.addEventListener('keyup', this.onKey);
    window.addEventListener('blur', this.onBlur);
    this.refresh();
    this.timer = setInterval(() => this.refresh(), REFRESH_MS);
  }

  private hide(): void {
    clearInterval(this.timer);
    this.timer = undefined;
    window.removeEventListener('pointermove', this.onPointerMove);
    window.removeEventListener('keydown', this.onKey);
    window.removeEventListener('keyup', this.onKey);
    window.removeEventListener('blur', this.onBlur);
    this.raw = false;
    if (this.legend) m.render(this.legend, null);
    if (this.cursor) m.render(this.cursor, null);
    this.root?.remove();
    this.root = undefined;
    this.canvas = undefined;
    this.legend = undefined;
    this.cursor = undefined;
    this.snapshot = undefined;
    this.comparison = undefined;
    this.comparedAt = 0;
  }

  // Holding Alt shows raw numbers; releasing it goes back. Alt alone is no
  // hotkey, so this doesn't clash with anything.
  private readonly onKey = (e: KeyboardEvent) => {
    if (e.key !== 'Alt') return;
    this.raw = e.type === 'keydown';
    this.renderLegend();
  };

  // A key released while the window is in the background never arrives.
  private readonly onBlur = () => {
    this.raw = false;
    this.renderLegend();
  };

  private renderLegend(): void {
    if (!this.legend || !this.snapshot || !this.comparison) return;
    m.render(
      this.legend,
      renderLegend(
        this.snapshot,
        this.comparison,
        this.getAnalytics().usagePreview(),
        this.raw,
      ),
    );
  }

  private readonly onPointerMove = (e: PointerEvent) => {
    this.fadeLegendUnder(e.clientX, e.clientY);
    this.updateCursor(e.clientX, e.clientY);
  };

  // Fades the legend while the pointer is over it, so the UI below can be
  // seen. The legend can't use :hover, because it ignores the pointer.
  private fadeLegendUnder(x: number, y: number): void {
    const legend = this.legend;
    if (!legend) return;
    const r = legend.getBoundingClientRect();
    const over = x >= r.left && x < r.right && y >= r.top && y < r.bottom;
    legend.classList.toggle('pf-ownership-overlay__legend--faded', over);
  }

  // Shows the attribution under the pointer. When the boxes and the point
  // lookup disagree, shows both, in red.
  private updateCursor(x: number, y: number): void {
    const cursor = this.cursor;
    if (!cursor || !this.snapshot) return;
    const snapshotLabel = formatAttribution(
      this.snapshot.findAttributionAt(x, y),
    );
    const pageLabel = formatAttribution(findAttributionAt(x, y));
    m.render(
      cursor,
      snapshotLabel === pageLabel
        ? m('div', snapshotLabel)
        : [
            m(
              '.pf-ownership-overlay__cursor-diff',
              `snapshot: ${snapshotLabel}`,
            ),
            m('.pf-ownership-overlay__cursor-diff', `page: ${pageLabel}`),
          ],
    );
    // Keep the readout inside the window.
    const w = cursor.offsetWidth;
    const h = cursor.offsetHeight;
    const left = x + 14 + w > window.innerWidth ? x - 10 - w : x + 14;
    const top = y + 14 + h > window.innerHeight ? y - 10 - h : y + 14;
    cursor.style.transform = `translate(${left}px, ${top}px)`;
  }

  private refresh(): void {
    const canvas = this.canvas;
    const legend = this.legend;
    if (!canvas || !legend) return;

    const width = window.innerWidth;
    const height = window.innerHeight;
    const snapshot = ScreenSnapshot.take();
    this.snapshot = snapshot;
    const now = performance.now();
    if (!this.comparison || now - this.comparedAt > COMPARE_REFRESH_MS) {
      this.comparison = snapshot.compareWithPage(
        COMPARE_STEP,
        COMPARE_EDGE_BAND,
      );
      this.comparedAt = now;
    }
    const comparison: PointComparison | undefined = this.comparison;

    this.renderLegend();

    const dpr = window.devicePixelRatio;
    canvas.width = Math.round(width * dpr);
    canvas.height = Math.round(height * dpr);
    const ctx = canvas.getContext('2d');
    if (!ctx) return;
    ctx.scale(dpr, dpr);
    drawSnapshot(ctx, snapshot);
    ctx.fillStyle = DISAGREEMENT_COLOR;
    for (const d of comparison.disagreements) {
      ctx.beginPath();
      ctx.arc(d.x, d.y, 2.5, 0, 2 * Math.PI);
      ctx.fill();
    }
  }
}

// Draws each owner's area, an outline around each labeled box, and the owner's
// name in the corner of each box large enough for it, where the box is on top.
function drawSnapshot(
  ctx: CanvasRenderingContext2D,
  snapshot: ScreenSnapshot,
): void {
  for (const {bounds: r, owner, feature} of snapshot.listRegions()) {
    ctx.fillStyle = fillFor(formatAttribution({owner, feature}));
    ctx.fillRect(r.left, r.top, r.right - r.left, r.bottom - r.top);
  }
  ctx.lineWidth = 1;
  for (const {bounds: b, owner, feature} of snapshot.boxes) {
    ctx.strokeStyle = outlineFor(formatAttribution({owner, feature}));
    ctx.strokeRect(
      b.left + 0.5,
      b.top + 0.5,
      b.right - b.left - 1,
      b.bottom - b.top - 1,
    );
  }
  ctx.font = '10px monospace';
  ctx.textBaseline = 'top';
  for (const {bounds: b, owner, feature} of snapshot.boxes) {
    if (b.right - b.left < MIN_LABELED_WIDTH) continue;
    if (b.bottom - b.top < MIN_LABELED_HEIGHT) continue;
    const x = b.left + 3;
    const y = b.top + 3;
    const attr = {owner, feature};
    if (
      attributionKey(snapshot.findAttributionAt(x, y)) !== attributionKey(attr)
    ) {
      continue;
    }
    const label = formatAttribution(attr);
    const w = ctx.measureText(label).width;
    ctx.fillStyle = 'rgba(255, 255, 255, 0.3)';
    ctx.fillRect(x - 1, y - 1, w + 2, 12);
    ctx.fillStyle = 'rgba(0, 0, 0, 0.45)';
    ctx.fillText(label, x, y);
  }
}

// The summary line, the owners table, the hint, then the disagreements.
function renderLegend(
  snapshot: ScreenSnapshot,
  comparison: PointComparison,
  usage: UsagePreview | undefined,
  raw: boolean,
): m.Children {
  const table = buildOwnersTable(snapshot.computeShares(), usage, raw);
  const groups = new Map<string, number>();
  for (const d of comparison.disagreements) {
    const key = `${d.element}: page ${d.pageOwner} ≠ snapshot ${d.snapshotOwner}`;
    groups.set(key, (groups.get(key) ?? 0) + 1);
  }
  const topGroups = Array.from(groups.entries())
    .sort((a, b) => b[1] - a[1])
    .slice(0, 6);
  return [
    m('.pf-ownership-overlay__title', table.summary),
    m(
      '.pf-ownership-overlay__table',
      m('span'),
      table.header.map((h, i) =>
        m(
          i === 0
            ? 'span.pf-ownership-overlay__header.pf-ownership-overlay__header--owner'
            : 'span.pf-ownership-overlay__header',
          h,
        ),
      ),
      table.rows.map((r) => [
        m('span.pf-ownership-overlay__swatch', {
          style: {background: fillFor(r.owner)},
        }),
        m('span.pf-ownership-overlay__label', r.owner),
        r.cells.map((c) => m('span.pf-ownership-overlay__value', c)),
      ]),
    ),
    table.more > 0 && m('.pf-ownership-overlay__more', `+${table.more} more`),
    m('.pf-ownership-overlay__hint', 'hold Alt for raw numbers'),
    m(
      '.pf-ownership-overlay__title.pf-ownership-overlay__title--diff',
      `Disagreements: ${comparison.disagreements.length} of ` +
        `${comparison.compared} points`,
    ),
    topGroups.map(([key, count]) =>
      m('.pf-ownership-overlay__diff', `${count} × ${key}`),
    ),
  ];
}

// How many owners the table lists; the rest are counted.
const MAX_TABLE_ROWS = 8;

const NOT_MEASURED = '–';

/**
 * Builds the owners table: for each owner on screen now or active in the
 * running interval, its share of the screen now, and for the next usage
 * report its share of the screen this interval, mouse time and actions
 * (clicks and commands). Sorted by share this interval, then now; top
 * MAX_TABLE_ROWS. With `raw`, shows the numbers as measured: thousandths,
 * samples and milliseconds.
 */
export function buildOwnersTable(
  sharesNow: ReadonlyMap<string, number>,
  usage: UsagePreview | undefined,
  raw: boolean,
): {
  summary: string;
  header: string[];
  rows: Array<{owner: string; cells: string[]}>;
  more: number;
} {
  const counts = usage?.counts ?? new Map();
  const totalSamples = Array.from(counts.values()).reduce(
    (sum, c) => sum + c.screenSamples,
    0,
  );
  const keys = new Set([...sharesNow.keys(), ...counts.keys()]);
  const active = Array.from(keys)
    .map((key) => ({
      owner: formatAttribution(parseAttributionKey(key)),
      now: sharesNow.get(key) ?? 0,
      c: counts.get(key),
    }))
    .filter(
      ({now, c}) =>
        now > 0 ||
        (c !== undefined &&
          (c.screenSamples > 0 || c.mouseMs > 0 || c.interactions > 0)),
    )
    .sort(
      (a, b) =>
        (b.c?.screenSamples ?? 0) - (a.c?.screenSamples ?? 0) || b.now - a.now,
    );
  const rows = active.slice(0, MAX_TABLE_ROWS).map(({owner, now, c}) => {
    const nowCell = raw ? String(now) : `${Math.round(now / 10)}`;
    if (usage === undefined) {
      return {
        owner,
        cells: [nowCell, NOT_MEASURED, NOT_MEASURED, NOT_MEASURED],
      };
    }
    if (c === undefined) {
      return {owner, cells: [nowCell, '0', raw ? '0' : '0.0', '0']};
    }
    const interval = raw
      ? String(c.screenSamples)
      : String(
          totalSamples > 0
            ? Math.round((100 * c.screenSamples) / totalSamples)
            : 0,
        );
    const mouse = raw ? String(c.mouseMs) : (c.mouseMs / 1000).toFixed(1);
    return {owner, cells: [nowCell, interval, mouse, String(c.interactions)]};
  });
  return {
    summary: summarize(usage),
    header: raw
      ? ['owner', 'current samples', 'interval samples', 'mouse ms', 'actions']
      : ['owner', 'current %', 'interval %', 'mouse s', 'actions'],
    rows,
    more: active.length - rows.length,
  };
}

// "Interval 0:42 / 1:00 · trace 1a2b3c4d · next report: 5 rows".
function summarize(usage: UsagePreview | undefined): string {
  if (usage === undefined) {
    return 'Usage: not measured (advanced analytics is off)';
  }
  const elapsed =
    usage.elapsedMs === undefined ? '-' : formatMinutes(usage.elapsedMs);
  const trace = usage.traceLoadId?.slice(0, 8) ?? 'none';
  return (
    `Interval ${elapsed} / ${formatMinutes(MAX_INTERVAL_MS)} · ` +
    `trace ${trace} · next report: ${usage.counts.size} rows`
  );
}

// Formats a duration as m:ss.
function formatMinutes(ms: number): string {
  const totalSeconds = Math.floor(ms / 1000);
  const seconds = totalSeconds % 60;
  return `${Math.floor(totalSeconds / 60)}:${String(seconds).padStart(2, '0')}`;
}

export const ownershipOverlay = new OwnershipOverlay();
