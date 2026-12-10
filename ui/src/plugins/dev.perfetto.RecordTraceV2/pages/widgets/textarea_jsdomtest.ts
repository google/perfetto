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
import {ensureExists} from '../../../../base/assert';
import {Textarea} from './textarea';

let container: HTMLElement;

beforeEach(() => {
  container = document.createElement('div');
  document.body.appendChild(container);
});

afterEach(() => {
  m.render(container, null);
  container.remove();
});

describe('Textarea', () => {
  test('retains typed text across redraws before blur', () => {
    const onChange = vi.fn();
    const widget = new Textarea({
      placeholder: 'One per line',
      onChange,
    });
    m.render(container, widget.render());

    const el = ensureExists(container.querySelector('textarea'));
    el.value = 'system_server\ncom.example.app';
    el.dispatchEvent(new Event('input', {bubbles: true}));

    // Simulate a Mithril redraw occurring while the textarea still has focus.
    m.render(container, widget.render());

    expect(widget.text).toBe('system_server\ncom.example.app');
    expect(el.value).toBe('system_server\ncom.example.app');
    expect(onChange).toHaveBeenCalledWith('system_server\ncom.example.app');
  });

  test('stays empty when cleared even with a default value', () => {
    const widget = new Textarea({
      placeholder: 'One per line',
      default: 'default_proc',
    });
    m.render(container, widget.render());

    const el = ensureExists(container.querySelector('textarea'));
    el.value = '';
    el.dispatchEvent(new Event('input', {bubbles: true}));
    m.render(container, widget.render());

    expect(widget.text).toBe('');
    expect(el.value).toBe('');
  });
});
