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
import {Combobox} from './combobox';

// DOM tests for the keyboard navigation of Combobox.
//
// The combobox is mounted into `container` (jsdom) as a controlled component
// and driven with synthetic focus/keydown events on its input. The popup
// content is rendered in a portal, so items are queried from `document`.
//
// Exceptions thrown from DOM event handlers don't propagate to the code that
// dispatched the event: they are reported as 'error' events on window, which
// we collect in `errors`.

let container: HTMLElement;
let errors: string[];
let origScrollIntoView: typeof Element.prototype.scrollIntoView;

function onWindowError(e: ErrorEvent) {
  errors.push(e.message);
  // Stop jsdom from also dumping the error on the console.
  e.preventDefault();
}

beforeEach(() => {
  container = document.createElement('div');
  document.body.appendChild(container);
  errors = [];
  window.addEventListener('error', onWindowError);
  // Not implemented by jsdom, but called by the highlighted item.
  origScrollIntoView = Element.prototype.scrollIntoView;
  Element.prototype.scrollIntoView = () => {};
});

afterEach(() => {
  m.mount(container, null);
  container.remove();
  window.removeEventListener('error', onWindowError);
  Element.prototype.scrollIntoView = origScrollIntoView;
});

function mountCombobox(suggestions: ReadonlyArray<string>) {
  let value = '';
  m.mount(container, {
    view: () =>
      m(Combobox, {
        suggestions,
        value,
        onChange: (v: string) => {
          value = v;
        },
      }),
  });
  const input = container.querySelector('input')!;

  const focus = () => {
    input.focus();
    m.redraw.sync();
  };
  const press = (key: string) => {
    input.dispatchEvent(
      new KeyboardEvent('keydown', {key, bubbles: true, cancelable: true}),
    );
    m.redraw.sync();
  };
  const items = () =>
    Array.from(document.querySelectorAll<HTMLElement>('.pf-combobox__item'));
  const highlightedIdx = () =>
    items().findIndex((el) => el.classList.contains('pf-highlight'));

  return {focus, press, items, highlightedIdx, getValue: () => value};
}

describe('Combobox keyboard navigation', () => {
  test('arrow keys move the highlight and enter selects', () => {
    const cb = mountCombobox(['apple', 'banana', 'cherry']);
    cb.focus();
    expect(cb.highlightedIdx()).toBe(0);

    cb.press('ArrowDown');
    expect(cb.highlightedIdx()).toBe(1);

    cb.press('Enter');
    expect(cb.getValue()).toBe('banana');
    expect(cb.items()).toHaveLength(0);
    expect(errors).toEqual([]);
  });

  test('arrow down past the last item clamps', () => {
    const cb = mountCombobox(['apple', 'banana']);
    cb.focus();
    cb.press('ArrowDown');
    cb.press('ArrowDown');
    cb.press('ArrowDown');
    expect(cb.highlightedIdx()).toBe(1);
  });

  test('arrow down on a closed popup opens it on the first item', () => {
    const cb = mountCombobox(['apple', 'banana', 'cherry']);
    cb.focus();
    cb.press('Escape');
    expect(cb.items()).toHaveLength(0);

    // The popup is closed, but the input is still focused.
    cb.press('ArrowDown');
    expect(cb.items()).toHaveLength(3);
    expect(cb.highlightedIdx()).toBe(0);

    cb.press('Enter');
    expect(cb.getValue()).toBe('apple');
    expect(errors).toEqual([]);
  });

  test('enter with nothing to select does not throw', () => {
    const cb = mountCombobox([]);
    cb.focus();
    cb.press('Enter');
    expect(cb.getValue()).toBe('');
    expect(errors).toEqual([]);
  });
});
