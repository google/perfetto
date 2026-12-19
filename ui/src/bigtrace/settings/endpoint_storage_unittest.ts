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

import {afterEach, beforeEach, describe, expect, test, vi} from 'vitest';

// The module reads the meta tags and the release channel at import.
beforeEach(() => {
  vi.resetModules();
  localStorage.clear();
  delete document.body.dataset['perfetto_version'];
  document.head.innerHTML = '';
});

afterEach(() => {
  vi.restoreAllMocks();
  window.history.replaceState(null, '', '/');
});

test('the default endpoint comes from the bigtrace-endpoint meta tag', async () => {
  document.head.innerHTML =
    '<meta name="bigtrace-endpoint" content="https://backend.example/v1">';
  // Imported after the meta tag exists: the default is read at module init.
  const {getBigtraceEndpoint} = await import('./endpoint_storage');
  expect(getBigtraceEndpoint()).toBe('https://backend.example/v1');
});

test('each release channel has its own endpoint', async () => {
  document.head.innerHTML =
    '<meta name="bigtrace-endpoint" content="https://backend.example/v1">' +
    '<meta name="bigtrace-endpoint-canary" content="https://canary.example/v1">';
  document.body.dataset['perfetto_version'] = '{"stable":"v1","canary":"v2"}';
  localStorage.setItem(
    'bigtraceSettings',
    JSON.stringify({bigtraceEndpoint: 'https://chosen.example/v1'}),
  );
  const stable = await import('./endpoint_storage');
  expect(stable.getBigtraceEndpoint()).toBe('https://chosen.example/v1');

  vi.resetModules();
  localStorage.setItem('bigtraceUiChannel', 'canary');
  const canary = await import('./endpoint_storage');
  expect(canary.getBigtraceEndpoint()).toBe('https://canary.example/v1');
});

describe('?server=', () => {
  async function openWith(server: string): Promise<string> {
    window.history.replaceState(
      null,
      '',
      `/?server=${encodeURIComponent(server)}&other=1`,
    );
    const {getBigtraceEndpoint} = await import('./endpoint_storage');
    return getBigtraceEndpoint();
  }

  test('selects a backend on this machine and leaves the address', async () => {
    const confirm = vi.spyOn(window, 'confirm');
    expect(await openWith('http://127.0.0.1:9191/v1/')).toBe(
      'http://127.0.0.1:9191/v1',
    );
    expect(confirm).not.toHaveBeenCalled();
    expect(window.location.search).toBe('?other=1');
  });

  test('asks before using a backend elsewhere', async () => {
    const confirm = vi.spyOn(window, 'confirm').mockReturnValue(true);
    expect(await openWith('https://other.example/v1')).toBe(
      'https://other.example/v1',
    );
    expect(confirm).toHaveBeenCalledOnce();

    vi.resetModules();
    localStorage.clear();
    confirm.mockReturnValue(false);
    expect(await openWith('https://other.example/v1')).toBe('');
  });

  test('ignores what cannot be a backend', async () => {
    const confirm = vi.spyOn(window, 'confirm');
    expect(await openWith('javascript:alert(1)')).toBe('');
    expect(confirm).not.toHaveBeenCalled();
    expect(window.location.search).toBe('?other=1');
  });
});
