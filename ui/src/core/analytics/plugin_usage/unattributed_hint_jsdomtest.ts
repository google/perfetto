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

import {afterEach, describe, expect, test, vi} from 'vitest';
import {Rect2D} from '../../../base/geom';
import {ScreenSnapshot} from '../../screen_share/screen_snapshot';
import {
  extractStaticPfClass,
  extractStaticRoutePrefix,
  formatUnattributedHint,
  getUnattributedHint,
  MAX_UNATTRIBUTED_HINT_LENGTH,
  sampleUnattributedScreenHint,
} from './unattributed_hint';

afterEach(() => {
  vi.restoreAllMocks();
});

describe('extractStaticPfClass', () => {
  test('extracts a static pf-* class from the element itself', () => {
    const el = document.createElement('div');
    el.className = 'custom-class pf-modal-backdrop another';
    expect(extractStaticPfClass(el)).toBe('pf-modal-backdrop');
  });

  test('walks up to the nearest ancestor with a pf-* class', () => {
    const parent = document.createElement('div');
    parent.className = 'pf-track-shell__header';
    const child = document.createElement('span');
    child.className = 'not-perfetto';
    parent.appendChild(child);

    expect(extractStaticPfClass(child)).toBe('pf-track-shell__header');
  });

  test('handles text nodes by walking from parentElement', () => {
    const parent = document.createElement('div');
    parent.className = 'pf-sidebar__item';
    const text = document.createTextNode('sensitive user trace title');
    parent.appendChild(text);

    expect(extractStaticPfClass(text)).toBe('pf-sidebar__item');
  });

  test('never leaks textContent, aria-label, title, id, data-* attrs, or non-pf classes', () => {
    const el = document.createElement('div');
    el.id = 'secret-trace-id-12345';
    el.className = 'user-class track-secret-name foo_bar';
    el.setAttribute('aria-label', 'Secret Process Name');
    el.setAttribute('title', 'Confidential Trace Tooltip');
    el.setAttribute('data-trace-url', 'https://corp.example.com/secret.pb');
    el.textContent = 'Sensitive thread name or SQL query';

    expect(extractStaticPfClass(el)).toBeUndefined();
  });

  test('rejects malformed or overly long pf-* class names', () => {
    const el = document.createElement('div');
    el.classList.add('pf-has.dot', 'pf-has:colon', `pf-${'a'.repeat(62)}`);
    expect(extractStaticPfClass(el)).toBeUndefined();
  });

  test('returns undefined for null or non-Node event targets', () => {
    expect(extractStaticPfClass(null)).toBeUndefined();
    expect(extractStaticPfClass(window)).toBeUndefined();
  });
});

describe('extractStaticRoutePrefix', () => {
  test('normalizes empty and root hashes to /', () => {
    expect(extractStaticRoutePrefix('')).toBe('/');
    expect(extractStaticRoutePrefix('#!/')).toBe('/');
    expect(extractStaticRoutePrefix('#!/')).toBe('/');
    expect(extractStaticRoutePrefix('#!/?local_cache_key=secret-uuid')).toBe(
      '/',
    );
  });

  test('extracts static route prefix and strips query params, subpaths, and fragments', () => {
    expect(
      extractStaticRoutePrefix(
        '#!/viewer?local_cache_key=1234-secret&url=https://corp.example/trace.pftrace',
      ),
    ).toBe('/viewer');
    expect(extractStaticRoutePrefix('#!/record/probes?device=pixel9')).toBe(
      '/record',
    );
    expect(extractStaticRoutePrefix('#!/query&secret=1')).toBe('/query');
    expect(extractStaticRoutePrefix('#!/explore#graph-node-42')).toBe(
      '/explore',
    );
  });

  test('rejects invalid characters, non-leading-slash hashes, and overlong segments', () => {
    expect(extractStaticRoutePrefix('#!/secret%20trace')).toBeUndefined();
    expect(extractStaticRoutePrefix('#!/trace.pb')).toBeUndefined();
    expect(extractStaticRoutePrefix('#not-a-route')).toBeUndefined();
    expect(extractStaticRoutePrefix('#!//double-slash')).toBeUndefined();
    expect(extractStaticRoutePrefix(`#!/${'a'.repeat(33)}`)).toBeUndefined();
  });
});

describe('getUnattributedHint and formatUnattributedHint', () => {
  test('combines route prefix and static pf-* class without leaking PII', () => {
    const el = document.createElement('div');
    el.id = 'secret-id';
    el.className = 'secret-class pf-omnibox-dropdown';
    el.setAttribute('aria-label', 'Secret ARIA label');
    el.textContent = 'SELECT * FROM secret_table';

    const hint = getUnattributedHint(
      el,
      '#!/viewer?url=https://corp.internal/my_secret_trace.pftrace&local_cache_key=abc',
    );
    expect(hint).toBe('/viewer .pf-omnibox-dropdown');
    expect(hint).not.toContain('secret');
    expect(hint).not.toContain('SELECT');
    expect(hint).not.toContain('local_cache_key');
  });

  test('always stays within GA4 100-character limit', () => {
    const maxRoute = `/${'r'.repeat(32)}`;
    const maxClass = `pf-${'c'.repeat(61)}`;
    const hint = formatUnattributedHint(maxClass, maxRoute);
    expect(hint).toBeDefined();
    expect(hint!.length).toBeLessThanOrEqual(MAX_UNATTRIBUTED_HINT_LENGTH);
  });
});

describe('sampleUnattributedScreenHint', () => {
  test('probes the center of the largest unattributed region', () => {
    const viewport = new Rect2D({left: 0, top: 0, right: 200, bottom: 100});
    // Left half is attributed to 'core'; right half [100..200, 0..100] is unattributed.
    const snapshot = new ScreenSnapshot(viewport, [
      {
        bounds: new Rect2D({left: 0, top: 0, right: 100, bottom: 100}),
        owner: 'core',
      },
    ]);

    const el = document.createElement('div');
    el.className = 'pf-floating-banner';
    const elementFromPoint = vi.fn().mockReturnValue(el);
    Object.defineProperty(document, 'elementFromPoint', {
      value: elementFromPoint,
      configurable: true,
    });

    const hint = sampleUnattributedScreenHint(
      snapshot,
      '#!/viewer?local_cache_key=secret',
    );
    expect(elementFromPoint).toHaveBeenCalledWith(150, 50);
    expect(hint).toBe('/viewer .pf-floating-banner');
  });

  test('returns undefined when the entire screen is attributed', () => {
    const viewport = new Rect2D({left: 0, top: 0, right: 100, bottom: 100});
    const snapshot = new ScreenSnapshot(viewport, [
      {bounds: viewport, owner: 'core'},
    ]);
    expect(sampleUnattributedScreenHint(snapshot, '#!/viewer')).toBeUndefined();
  });
});
