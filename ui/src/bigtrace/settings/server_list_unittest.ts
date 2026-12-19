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

// The modules read the meta tags and the stored endpoint at import.
async function load(head = '') {
  document.head.innerHTML = head;
  return await import('./server_list');
}

const DEFAULT_META =
  '<meta name="bigtrace-endpoint" content="https://backend.example/v1">';
const PAGE_META =
  '<meta name="bigtrace-server" data-name="Workstation"' +
  ' content="http://127.0.0.1:9191/v1/">';

beforeEach(() => {
  vi.resetModules();
  localStorage.clear();
});

afterEach(() => vi.unstubAllGlobals());

describe('server list', () => {
  test('is empty when the page offers no server', async () => {
    const {listServers, activeServer} = await load();
    expect(listServers()).toEqual([]);
    expect(activeServer()).toBeUndefined();
  });

  test('starts with the servers of the page', async () => {
    const {listServers, activeServer} = await load(DEFAULT_META + PAGE_META);
    expect(listServers()).toEqual([
      {
        name: 'backend.example',
        endpoint: 'https://backend.example/v1',
        kind: 'default',
      },
      {
        name: 'Workstation',
        endpoint: 'http://127.0.0.1:9191/v1',
        kind: 'page',
      },
    ]);
    expect(activeServer()?.kind).toBe('default');
  });

  test('skips page servers that are unusable or listed already', async () => {
    const {listServers} = await load(
      DEFAULT_META +
        '<meta name="bigtrace-server" content="https://backend.example/v1/">' +
        '<meta name="bigtrace-server" content="javascript:alert(1)">' +
        '<meta name="bigtrace-server" content="https://other.example/v1">',
    );
    expect(listServers().map((s) => s.name)).toEqual([
      'backend.example',
      'other.example',
    ]);
  });

  test('adds, selects and removes servers', async () => {
    const {addServer, listServers, selectServer, activeServer, removeServer} =
      await load(DEFAULT_META);
    addServer(' Alice ', 'http://127.0.0.1:9191/v1/');
    addServer('', 'https://other.example/v1');
    const [fallback, alice, other] = listServers();
    expect(alice).toEqual({
      name: 'Alice',
      endpoint: 'http://127.0.0.1:9191/v1',
      kind: 'added',
    });
    expect(other?.name).toBe('other.example');

    selectServer(alice!);
    expect(activeServer()).toEqual(alice);

    // The server in use stays listed until another one is picked.
    removeServer('http://127.0.0.1:9191/v1');
    expect(activeServer()).toEqual({
      name: '127.0.0.1:9191',
      endpoint: 'http://127.0.0.1:9191/v1',
      kind: 'unsaved',
    });

    selectServer(fallback!);
    expect(listServers().map((s) => s.kind)).toEqual(['default', 'added']);
  });

  test('refuses duplicates and unusable endpoints', async () => {
    const {addServer, serverProblem} = await load(DEFAULT_META + PAGE_META);
    expect(() => addServer('x', 'https://backend.example/v1/')).toThrow(
      'Already in the list as "backend.example".',
    );
    expect(() => addServer('x', 'http://127.0.0.1:9191/v1')).toThrow(
      'Already in the list as "Workstation".',
    );
    expect(() => addServer('x', 'not a url')).toThrow(/http/);
    expect(serverProblem('https://other.example/v1')).toBeUndefined();
  });

  test('an unsaved server in use can be added', async () => {
    localStorage.setItem(
      'bigtraceSettings',
      JSON.stringify({bigtraceEndpoint: 'http://127.0.0.1:9191/v1'}),
    );
    const {addServer, activeServer} = await load(DEFAULT_META);
    expect(activeServer()?.kind).toBe('unsaved');
    addServer('Folio', 'http://127.0.0.1:9191/v1');
    expect(activeServer()).toMatchObject({name: 'Folio', kind: 'added'});
  });

  test('the origins of all servers are allowed', async () => {
    const {addServer, serverOrigins} = await load(DEFAULT_META + PAGE_META);
    addServer('', 'http://127.0.0.1:9191/other/v1');
    expect(serverOrigins()).toEqual([
      'https://backend.example',
      'http://127.0.0.1:9191',
    ]);
  });
});

describe('probeServer', () => {
  async function probe(fetchImpl: typeof fetch): Promise<boolean> {
    vi.stubGlobal('fetch', fetchImpl);
    const {probeServer} = await import('./server_probe');
    return await probeServer('http://127.0.0.1:9191/v1/', 50);
  }

  test('a server that answers is online', async () => {
    const fetchMock = vi.fn<typeof fetch>(async () => new Response('{}'));
    expect(await probe(fetchMock)).toBe(true);
    expect(fetchMock.mock.calls[0]?.[0]).toBe(
      'http://127.0.0.1:9191/v1/trace_presets',
    );
  });

  test('an HTTP error is an answer', async () => {
    expect(await probe(async () => new Response('', {status: 404}))).toBe(true);
  });

  test('a network error or a timeout is not', async () => {
    expect(
      await probe(async () => {
        throw new TypeError('Failed to fetch');
      }),
    ).toBe(false);
    expect(
      await probe(
        (_url, init) =>
          new Promise((_resolve, reject) => {
            init?.signal?.addEventListener('abort', () =>
              reject(new DOMException('Aborted', 'AbortError')),
            );
          }),
      ),
    ).toBe(false);
  });
});
