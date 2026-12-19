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

import {afterEach, beforeEach, describe, expect, test} from 'vitest';
import m from 'mithril';
import {
  OWNER_ATTRIBUTE,
  OWNER_IS_OVERLAY_ATTRIBUTE,
} from '../base/owner_attribute';
import {
  closeModal,
  maybeRenderFullscreenModalDialog,
  Modal,
  showModal,
} from './modal';

describe('Modal ownership attribution', () => {
  let container: HTMLElement;

  beforeEach(() => {
    container = document.createElement('div');
    document.body.appendChild(container);
    // jsdom does not implement scrollIntoView.
    HTMLElement.prototype.scrollIntoView = () => {};
  });

  afterEach(() => {
    closeModal();
    m.render(container, null);
    container.remove();
  });

  test('fullscreen modal backdrop gets default owner and overlay attribute', () => {
    void showModal({title: 'Share trace', content: m('p', 'Hello')});
    m.render(container, maybeRenderFullscreenModalDialog('core'));

    const backdrop = container.querySelector('.pf-modal-backdrop');
    expect(backdrop).not.toBeNull();
    expect(backdrop?.getAttribute(OWNER_ATTRIBUTE)).toBe('core');
    expect(backdrop?.hasAttribute(OWNER_IS_OVERLAY_ATTRIBUTE)).toBe(true);
  });

  test('explicit modal owner overrides default fullscreen owner', () => {
    void showModal({
      title: 'Plugin dialog',
      owner: 'dev.perfetto.Custom',
      content: m('p', 'Body'),
    });
    m.render(container, maybeRenderFullscreenModalDialog('core'));

    const backdrop = container.querySelector('.pf-modal-backdrop');
    expect(backdrop?.getAttribute(OWNER_ATTRIBUTE)).toBe('dev.perfetto.Custom');
  });

  test('nested modal without explicit owner omits data-owner to inherit enclosing owner', () => {
    m.render(
      container,
      m(
        'div',
        {[OWNER_ATTRIBUTE]: 'dev.perfetto.HeapProfile'},
        m(Modal, {title: 'Incomplete flamegraph'}, m('p', 'Details')),
      ),
    );

    const backdrop = container.querySelector('.pf-modal-backdrop');
    expect(backdrop).not.toBeNull();
    expect(backdrop?.hasAttribute(OWNER_ATTRIBUTE)).toBe(false);
    expect(backdrop?.hasAttribute(OWNER_IS_OVERLAY_ATTRIBUTE)).toBe(true);
  });
});
