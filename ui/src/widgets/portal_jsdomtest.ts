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

import m from 'mithril';
import {afterEach, beforeEach, describe, expect, test} from 'vitest';
import {getPortalOrigin, Portal, PORTAL_ATTRIBUTE} from './portal';

let container: HTMLElement;

beforeEach(() => {
  container = document.createElement('div');
  document.body.appendChild(container);
});

afterEach(() => {
  m.render(container, null);
  container.remove();
});

describe('Portal', () => {
  test('marks the detached container with data-portal and records its origin', () => {
    m.render(container, m('.host', m(Portal, m('.popup'))));

    const host = container.querySelector('.host');
    const popup = document.querySelector('.popup');
    const portalEl = popup?.parentElement;

    expect(container.querySelector('.popup')).toBeNull();
    expect(portalEl).not.toBeNull();
    expect(portalEl!.hasAttribute(PORTAL_ATTRIBUTE)).toBe(true);

    const origin = getPortalOrigin(portalEl!);
    expect(origin).toBeDefined();
    expect(origin!.parentElement).toBe(host);
    expect(getPortalOrigin(container)).toBeUndefined();
    expect(getPortalOrigin(popup!)).toBeUndefined();
  });

  test('links nested portals back to their parent portal containers', () => {
    m.render(
      container,
      m('.host', m(Portal, m('.outer', m(Portal, m('.inner'))))),
    );

    const host = container.querySelector('.host');
    const outer = document.querySelector('.outer');
    const inner = document.querySelector('.inner');
    const outerPortalEl = outer!.parentElement!;
    const innerPortalEl = inner!.parentElement!;

    expect(outerPortalEl.hasAttribute(PORTAL_ATTRIBUTE)).toBe(true);
    expect(innerPortalEl.hasAttribute(PORTAL_ATTRIBUTE)).toBe(true);

    const innerOrigin = getPortalOrigin(innerPortalEl);
    expect(innerOrigin?.parentElement).toBe(outer);

    const outerOrigin = getPortalOrigin(outerPortalEl);
    expect(outerOrigin?.parentElement).toBe(host);
  });

  test('clears the origin mapping when unmounted', () => {
    m.render(container, m('.host', m(Portal, m('.popup'))));
    const portalEl = document.querySelector('.popup')!.parentElement!;
    expect(getPortalOrigin(portalEl)).toBeDefined();

    m.render(container, null);
    expect(document.querySelector('.popup')).toBeNull();
    expect(getPortalOrigin(portalEl)).toBeUndefined();
  });
});
