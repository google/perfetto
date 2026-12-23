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

import {type Bounds2D, Rect2D} from '../../base/geom';
import {FEATURE_ATTRIBUTE, type FeatureName} from '../../base/feature_name';
import {
  OWNER_ATTRIBUTE,
  OWNER_IS_OVERLAY_ATTRIBUTE,
} from '../../base/owner_attribute';
import {PORTAL_ATTRIBUTE} from '../../widgets/portal';
import {
  type Attribution,
  attributionKey,
  findAttributionForElement,
  formatAttribution,
  parseAttributionKey,
  UNATTRIBUTED,
} from '../ownership';
import {type LabeledRect, PaintedRects} from './painted_rects';
import {VisibleRects} from './visible_rects';

/** A part of the screen and its owner (with optional sub-feature). */
export interface OwnedBox {
  readonly bounds: Bounds2D;
  readonly owner: string;
  readonly feature?: FeatureName;
}

/** A point where the snapshot and the page name different owners. */
export interface PointDisagreement {
  readonly x: number;
  readonly y: number;
  /** The owner of what the browser draws at the point. */
  readonly pageOwner: string;
  /** The owner the snapshot gives the point. */
  readonly snapshotOwner: string;
  /** What the browser draws at the point, as tag#id.class. */
  readonly element: string;
}

export interface PointComparison {
  /** Points checked, leaving out those near a box edge. */
  readonly compared: number;
  readonly disagreements: ReadonlyArray<PointDisagreement>;
}

/**
 * Who owns each part of the screen at one moment.
 *
 * It works in three steps:
 *
 * Step 1: read the page. Find every labeled or overlay element and measure the
 * part of it you can see (see VisibleRects).
 *
 * Step 2: paint a flat picture. Paint those boxes outer before inner, so inner
 * labels end up on top, sticky headers over what scrolls under them, and
 * overlays such as popups and dialogs last. Parts nothing is painted on are
 * unattributed.
 *
 * Step 3: now the caller of ScreenSnapshot.take() can ask the following:
 * - findOwnerAt(x, y): who owns a point;
 * - computeShares(): a mapping of how much of the screen each owner takes up;
 * - listRegions(): the picture as boxes that don't overlap, one owner each;
 * - boxes: the raw boxes read in step 1, in the order they're painted;
 * - compareWithPage(): where the picture and the page disagree.
 *
 * E.g.
 *   const snapshot = ScreenSnapshot.take();
 *   snapshot.computeShares();   // Map {'dev.perfetto.Timeline' => 412, ...}
 *   snapshot.findOwnerAt(x, y); // 'dev.perfetto.Sched'
 */
export class ScreenSnapshot {
  private readonly painted: PaintedRects;

  /** Takes a snapshot of the page as it is now. */
  static take(): ScreenSnapshot {
    const viewport = new Rect2D({
      left: 0,
      top: 0,
      right: window.innerWidth,
      bottom: window.innerHeight,
    });
    // Step 1: read the owners and boxes from the DOM.
    const boxes: OwnedBox[] = readOwnedBoxes(viewport);
    // Step 2: paint the flat picture with the boxes. This happens in the
    // constructor.
    return new ScreenSnapshot(viewport, boxes);
  }

  /** Makes a snapshot by painting the given boxes. */
  constructor(
    private readonly viewport: Bounds2D,
    readonly boxes: ReadonlyArray<OwnedBox>,
  ) {
    // Paint the whole viewport first, as unattributed, so parts no box covers
    // are unattributed. It must come first, because later rectangles are
    // painted over earlier ones.
    const background: LabeledRect = {bounds: viewport, label: UNATTRIBUTED};
    const labeled: LabeledRect[] = boxes.map((b) => ({
      bounds: b.bounds,
      label: attributionKey(b),
    }));
    this.painted = new PaintedRects([background, ...labeled]);
  }

  /** Finds the owner (and optional feature) of the point (x, y). */
  findAttributionAt(x: number, y: number): Attribution {
    const key = this.painted.findLabelAt(x, y);
    return key === undefined ? {owner: UNATTRIBUTED} : parseAttributionKey(key);
  }

  /** Finds the owner of the point (x, y). */
  findOwnerAt(x: number, y: number): string {
    return this.findAttributionAt(x, y).owner;
  }

  /**
   * Lists the flat picture as rectangles that don't overlap, each with the
   * owner (and optional feature) that shows there. Unlike `boxes`, which are
   * the labeled elements as-read and overlap each other, these are only what
   * ends up on top.
   */
  listRegions(): OwnedBox[] {
    return this.painted.listRegions().map((r) => {
      const {owner, feature} = parseAttributionKey(r.label);
      return feature
        ? {bounds: r.bounds, owner, feature}
        : {bounds: r.bounds, owner};
    });
  }

  /**
   * Computes how much of the screen each attribution key covers, out of 1000.
   * Keys are encoded with `attributionKey()` (e.g. `'dev.perfetto.Timeline'`
   * or `'org.kernel.Wattson\0estimates_tab'`). E.g. 412 means that entry shows
   * on 41.2% of the screen.
   */
  computeShares(): Map<string, number> {
    const areas = new Map<string, number>();
    for (const {bounds, owner, feature} of this.listRegions()) {
      const key = attributionKey({owner, feature});
      const area = (bounds.right - bounds.left) * (bounds.bottom - bounds.top);
      areas.set(key, (areas.get(key) ?? 0) + area);
    }
    return toThousandths(areas);
  }

  /**
   * Checks the snapshot against the page: looks up a point every `step`
   * pixels both in the snapshot and by asking the browser what is drawn
   * there, and lists where they name different owners. Where they disagree,
   * the snapshot is wrong, for example because something without a label is
   * drawn on top of a labeled box.
   *
   * Points within `edgeBand` pixels of a box edge are skipped: sub-pixel
   * rounding makes either answer right there.
   */
  compareWithPage(step: number, edgeBand: number): PointComparison {
    const {left, top, right, bottom} = this.viewport;
    let compared = 0;
    const disagreements: PointDisagreement[] = [];
    for (let y = top + step / 2; y < bottom; y += step) {
      for (let x = left + step / 2; x < right; x += step) {
        if (this.painted.measureDistanceToEdge(x, y) < edgeBand) continue;
        compared++;
        const snapshotAttr = this.findAttributionAt(x, y);
        const element = document.elementFromPoint(x, y);
        const pageAttr = findAttributionForElement(element);
        if (attributionKey(pageAttr) !== attributionKey(snapshotAttr)) {
          disagreements.push({
            x,
            y,
            pageOwner: formatAttribution(pageAttr),
            snapshotOwner: formatAttribution(snapshotAttr),
            element: describeElement(element),
          });
        }
      }
    }
    return {compared, disagreements};
  }
}

// Describes an element as tag#id.class, for messages.
function describeElement(el: Element | null): string {
  if (el === null) return '(nothing)';
  const id = el.id ? `#${el.id}` : '';
  const classes = Array.from(el.classList)
    .slice(0, 3)
    .map((c) => `.${c}`)
    .join('');
  return `${el.tagName.toLowerCase()}${id}${classes}`;
}

// Returns the visible part of each labeled element on the page, credited to its
// owner, in the order to paint them: later boxes cover earlier ones.
function readOwnedBoxes(viewport: Rect2D): OwnedBox[] {
  // Measure every element with the same VisibleRects, so elements in the same
  // scrolling list reuse what it measured about that list.
  const visible = new VisibleRects(viewport);
  const page = new StickyOrder();
  const overlays: OwnedBox[] = [];
  // querySelectorAll lists elements in document order, which puts every
  // element before the elements inside it. So inner boxes come later and are
  // painted over outer ones.
  for (const el of Array.from(document.querySelectorAll(ELEMENTS_TO_READ))) {
    // Elements marked only as an overlay, such as a dialog's backdrop, take
    // the attribution around them, as the point lookup does.
    const {owner, feature} = findAttributionForElement(el);
    const boxes = visible
      .of(el)
      .map((bounds) => (feature ? {bounds, owner, feature} : {bounds, owner}));
    if (isInOverlay(el)) {
      overlays.push(...boxes);
    } else {
      page.add(el, boxes);
    }
  }
  return [...page.finish(), ...overlays];
}

// Elements marked with OWNER_IS_OVERLAY_ATTRIBUTE or PORTAL_ATTRIBUTE (and
// their descendants) float above the rest of the app regardless of DOM order,
// so they are painted last in page order among themselves. Overlays without an
// owner label are still included so they cover whatever sits behind them
// (taking the surrounding owner, or unattributed).
function isInOverlay(el: Element): boolean {
  return el.closest(OVERLAY_SELECTOR) !== null;
}

// Reorders boxes so `position: sticky` elements (and their descendants) are
// painted after the elements that follow them within the same parent. That
// keeps sticky headers above content that scrolls underneath them; for nested
// sticky containers, inner headers are flushed before outer ones.
class StickyOrder {
  private readonly painted: OwnedBox[] = [];
  // Sticky elements whose boxes wait to be painted, innermost last.
  private readonly waiting: Array<{el: Element; boxes: OwnedBox[]}> = [];

  // Adds the boxes of `el`, the next element in page order.
  add(el: Element, boxes: ReadonlyArray<OwnedBox>): void {
    this.paintWaitingUntil(el);
    const innermost = this.waiting.at(-1);
    if (innermost?.el.contains(el)) {
      innermost.boxes.push(...boxes);
    } else if (getComputedStyle(el).position === 'sticky') {
      this.waiting.push({el, boxes: [...boxes]});
    } else {
      this.painted.push(...boxes);
    }
  }

  // Returns all boxes in the order to paint them.
  finish(): OwnedBox[] {
    this.paintWaitingUntil(undefined);
    return this.painted;
  }

  // Paints the waiting sticky elements whose parent doesn't hold `el`: every
  // element they could be drawn over has been read.
  private paintWaitingUntil(el: Element | undefined): void {
    for (;;) {
      const innermost = this.waiting.at(-1);
      if (innermost === undefined) return;
      const parent = innermost.el.parentElement;
      if (el !== undefined && parent?.contains(el)) return;
      this.waiting.pop();
      this.painted.push(...innermost.boxes);
    }
  }
}
const OVERLAY_SELECTOR = `[${OWNER_IS_OVERLAY_ATTRIBUTE}], [${PORTAL_ATTRIBUTE}]`;

// The elements a snapshot reads.
const ELEMENTS_TO_READ = `[${OWNER_ATTRIBUTE}], [${FEATURE_ATTRIBUTE}], ${OVERLAY_SELECTOR}`;

// Converts areas to whole thousandths of their total that add up to 1000,
// giving the rounding leftovers to the largest remainders. Leaves out areas
// that round to 0, and returns nothing if the total is 0.
function toThousandths(
  areas: ReadonlyMap<string, number>,
): Map<string, number> {
  let total = 0;
  for (const a of areas.values()) total += a;
  if (total <= 0) return new Map();
  const items = Array.from(areas.entries()).map(([owner, area]) => {
    const exact = (area * 1000) / total;
    const whole = Math.floor(exact);
    return {owner, whole, rest: exact - whole};
  });
  let left = 1000 - items.reduce((sum, i) => sum + i.whole, 0);
  items.sort((a, b) => b.rest - a.rest);
  for (const i of items) {
    if (left <= 0) break;
    i.whole++;
    left--;
  }
  return new Map(
    items.filter((i) => i.whole > 0).map((i) => [i.owner, i.whole]),
  );
}
