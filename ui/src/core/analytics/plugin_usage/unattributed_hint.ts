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

import {UNATTRIBUTED} from '../../ownership';
import type {ScreenSnapshot} from '../../screen_share/screen_snapshot';

// Strict allowlist for static Perfetto CSS classes. Perfetto's stylesheet
// convention prefixes internal UI classes with `pf-`, so matching only this
// pattern restricts hints to compile-time static strings from the codebase and
// excludes user text, element IDs, ARIA labels, and dynamic attributes.
const PF_CLASS_RE = /^pf-[a-z0-9_-]{1,61}$/i;

// Strict allowlist for the top-level static route prefix (e.g. '/viewer',
// '/record'). Query parameters, fragments, and deeper subpaths are stripped
// before validation so trace URLs, cache keys, or dynamic IDs cannot leak.
const ROUTE_PREFIX_RE = /^\/[a-z0-9_-]{1,32}$/i;

// GA4 restricts event parameter values to 100 characters. With routePrefix at
// most 33 chars ('/' + 32) and pfClass at most 64 chars ('pf-' + 61), the
// combined `${routePrefix} .${pfClass}` format is at most 99 chars.
export const MAX_UNATTRIBUTED_HINT_LENGTH = 100;

/**
 * Extracts the nearest static Perfetto CSS class (`pf-*`) from `target` or its
 * ancestors. Never reads element text, IDs, titles, ARIA labels, or other
 * attributes.
 */
export function extractStaticPfClass(
  target: EventTarget | null,
): string | undefined {
  let cur: Element | null = null;
  if (target instanceof Element) {
    cur = target;
  } else if (target instanceof Node) {
    cur = target.parentElement;
  }
  while (cur !== null) {
    for (const cls of Array.from(cur.classList)) {
      if (PF_CLASS_RE.test(cls)) {
        return cls;
      }
    }
    cur = cur.parentElement;
  }
  return undefined;
}

/**
 * Extracts the top-level static route prefix from a URL hash fragment
 * (e.g. '#!/viewer?local_cache_key=abc' -> '/viewer', '#!/' -> '/').
 * Returns undefined if the route does not match the strict static allowlist.
 */
export function extractStaticRoutePrefix(hash: string): string | undefined {
  let stripped = hash;
  if (stripped.startsWith('#!')) {
    stripped = stripped.slice(2);
  } else if (stripped.startsWith('#')) {
    stripped = stripped.slice(1);
  }
  const pathOnly = stripped.split(/[?&#]/, 1)[0] ?? '';
  if (pathOnly === '' || pathOnly === '/') {
    return '/';
  }
  if (!pathOnly.startsWith('/')) {
    return undefined;
  }
  const nextSlash = pathOnly.indexOf('/', 1);
  const firstSegment =
    nextSlash === -1 ? pathOnly : pathOnly.slice(0, nextSlash);
  return ROUTE_PREFIX_RE.test(firstSegment) ? firstSegment : undefined;
}

/**
 * Formats a static unattributed diagnostic hint from an optional `pf-*` class
 * name and an optional static route prefix.
 */
export function formatUnattributedHint(
  pfClass: string | undefined,
  routePrefix: string | undefined,
): string | undefined {
  if (routePrefix !== undefined && pfClass !== undefined) {
    return `${routePrefix} .${pfClass}`;
  }
  if (pfClass !== undefined) {
    return `.${pfClass}`;
  }
  return routePrefix;
}

/**
 * Returns whether a formatted hint already includes a static `.pf-*` class.
 */
export function hintHasPfClass(hint: string): boolean {
  return hint.startsWith('.pf-') || hint.includes(' .pf-');
}

/**
 * Builds a privacy-safe diagnostic hint for an unattributed DOM event target.
 */
export function getUnattributedHint(
  target: EventTarget | null,
  hash: string = window.location.hash,
): string | undefined {
  return formatUnattributedHint(
    extractStaticPfClass(target),
    extractStaticRoutePrefix(hash),
  );
}

/**
 * Probes the center of the largest unattributed region in `snapshot` and
 * returns a privacy-safe static hint describing what sits there.
 */
export function sampleUnattributedScreenHint(
  snapshot: ScreenSnapshot,
  hash: string = window.location.hash,
): string | undefined {
  let largestArea = 0;
  let centerX = 0;
  let centerY = 0;
  for (const region of snapshot.listRegions()) {
    if (region.owner !== UNATTRIBUTED) continue;
    const {left, top, right, bottom} = region.bounds;
    const area = (right - left) * (bottom - top);
    if (area > largestArea) {
      largestArea = area;
      centerX = (left + right) / 2;
      centerY = (top + bottom) / 2;
    }
  }
  if (largestArea <= 0) return undefined;
  const el =
    typeof document.elementFromPoint === 'function'
      ? document.elementFromPoint(centerX, centerY)
      : null;
  return getUnattributedHint(el, hash);
}
