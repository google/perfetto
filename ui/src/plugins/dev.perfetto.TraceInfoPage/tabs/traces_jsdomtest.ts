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
import {TracesTab} from './traces';

let container: HTMLElement;

beforeEach(() => {
  container = document.createElement('div');
  document.body.appendChild(container);
});

afterEach(() => {
  m.render(container, null);
  container.remove();
});

describe('TracesTab', () => {
  test('numbers trace headings from 1 while keeping raw traceId rows', () => {
    m.render(
      container,
      m(TracesTab, {
        data: {
          traces: [
            {
              traceId: 2,
              uniqueSessionName: 'session-a',
              traceUuid: 'uuid-a',
              traceType: 'proto',
              traceSizeBytes: 100,
              traceTrigger: null,
              machines: '0',
            },
            {
              traceId: 3,
              uniqueSessionName: null,
              traceUuid: 'uuid-b',
              traceType: 'proto',
              traceSizeBytes: 200,
              traceTrigger: null,
              machines: '0',
            },
            {
              traceId: 4,
              uniqueSessionName: null,
              traceUuid: 'uuid-c',
              traceType: null,
              traceSizeBytes: 300,
              traceTrigger: null,
              machines: '0',
            },
          ],
        },
      }),
    );

    const headings = Array.from(container.querySelectorAll('h3')).map(
      (h) => h.textContent,
    );
    expect(headings).toEqual([
      'Trace 1: session-a',
      'Trace 2: proto',
      'Trace 3',
    ]);

    const traceIdRows = Array.from(container.querySelectorAll('[role="row"]'))
      .map((row) =>
        Array.from(row.querySelectorAll('[role="cell"]')).map(
          (cell) => cell.textContent,
        ),
      )
      .filter(([name]) => name === 'traceId');
    expect(traceIdRows).toEqual([
      ['traceId', '2'],
      ['traceId', '3'],
      ['traceId', '4'],
    ]);
  });
});
