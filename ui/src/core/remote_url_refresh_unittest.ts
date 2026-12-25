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

import {parseRefreshedUrl, refreshRemoteTraceUrl} from './remote_url_refresh';

describe('parseRefreshedUrl', () => {
  test('accepts flat and wrapped http(s) remoteUrl', () => {
    expect(
      parseRefreshedUrl({remoteUrl: 'https://storage.example/v2.tar?sig=1'}),
    ).toBe('https://storage.example/v2.tar?sig=1');
    expect(
      parseRefreshedUrl({
        perfetto: {remoteUrl: 'http://localhost:8000/v2.tar'},
      }),
    ).toBe('http://localhost:8000/v2.tar');
  });

  test('rejects missing or non-http URLs', () => {
    expect(parseRefreshedUrl(null)).toBeUndefined();
    expect(parseRefreshedUrl({})).toBeUndefined();
    expect(
      parseRefreshedUrl({remoteUrl: 'javascript:alert(1)'}),
    ).toBeUndefined();
  });
});

describe('refreshRemoteTraceUrl', () => {
  const originalFetch = globalThis.fetch;

  afterEach(() => {
    globalThis.fetch = originalFetch;
    vi.restoreAllMocks();
  });

  test('returns fresh URL via silent credentialed fetch', async () => {
    const fetchMock = vi.fn().mockResolvedValue({
      ok: true,
      json: async () => ({remoteUrl: 'https://storage.example/v2.tar?sig=ok'}),
    });
    globalThis.fetch = fetchMock as unknown as typeof fetch;

    const url = await refreshRemoteTraceUrl(
      'https://dashboard.example/refresh?id=1',
    );
    expect(url).toBe('https://storage.example/v2.tar?sig=ok');
    expect(fetchMock).toHaveBeenCalledWith(
      'https://dashboard.example/refresh?id=1',
      {credentials: 'include'},
    );
  });

  test('returns undefined on invalid refreshUrl when silent fetch fails', async () => {
    globalThis.fetch = vi
      .fn()
      .mockRejectedValue(new Error('network')) as unknown as typeof fetch;
    const url = await refreshRemoteTraceUrl('not a valid url');
    expect(url).toBeUndefined();
  });
});
