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
import {ensureDefined} from './assert';
import {fetchWithRedraw} from './fetch';
import {parseSse} from './sse';

class FakeXhr {
  static latest: FakeXhr | undefined;
  static reset(): void {
    FakeXhr.latest = undefined;
  }

  method = '';
  url = '';
  responseType = '';
  readonly headers = new Map<string, string>();
  body: unknown;
  aborted = false;
  status = 0;
  statusText = '';
  responseText = '';
  response: unknown;

  readonly upload: {onprogress?: (e: ProgressEvent) => void} = {};
  onprogress?: (e: ProgressEvent) => void;
  onabort?: () => void;
  onerror?: () => void;
  onload?: () => void;

  constructor() {
    FakeXhr.latest = this;
  }
  open(method: string, url: string): void {
    this.method = method;
    this.url = url;
  }
  setRequestHeader(name: string, value: string): void {
    this.headers.set(name, value);
  }
  send(body: unknown): void {
    this.body = body;
  }
  abort(): void {
    this.aborted = true;
    this.onabort?.();
  }
  respond(status: number, body: string | Blob): void {
    this.status = status;
    if (typeof body === 'string') {
      this.responseText = body;
    } else {
      this.response = body;
    }
    this.onload?.();
  }
  uploadProgress(loaded: number, total: number): void {
    this.upload.onprogress?.({loaded, total} as ProgressEvent);
  }
  downloadProgress(loaded: number, total: number): void {
    this.onprogress?.({loaded, total} as ProgressEvent);
  }
  fail(): void {
    this.onerror?.();
  }
}

describe('fetchWithRedraw', () => {
  let redrawSpy: ReturnType<typeof vi.spyOn>;

  beforeEach(() => {
    FakeXhr.reset();
    redrawSpy = vi.spyOn(m, 'redraw').mockImplementation(() => {});
  });

  afterEach(() => {
    redrawSpy.mockRestore();
    vi.unstubAllGlobals();
  });

  test('calls m.redraw on resolve and on response body read', async () => {
    vi.stubGlobal(
      'fetch',
      vi.fn().mockResolvedValue(Response.json({hello: 'world'})),
    );

    const resp = await fetchWithRedraw('https://example.com/data');
    expect(redrawSpy).toHaveBeenCalledTimes(1);

    const json = await resp.json();
    expect(json).toEqual({hello: 'world'});
    expect(redrawSpy).toHaveBeenCalledTimes(2);
  });

  test('calls m.redraw on fetch rejection', async () => {
    vi.stubGlobal(
      'fetch',
      vi.fn().mockRejectedValue(new TypeError('Failed to fetch')),
    );

    await expect(fetchWithRedraw('https://example.com/fail')).rejects.toThrow(
      'Failed to fetch',
    );
    expect(redrawSpy).toHaveBeenCalledTimes(1);
  });

  test('uses XHR and redraws on upload progress and completion', async () => {
    vi.stubGlobal('XMLHttpRequest', FakeXhr);
    const onUploadProgress = vi.fn();

    const pending = fetchWithRedraw('https://example.com/upload', {
      method: 'POST',
      headers: {Authorization: 'Bearer tok'},
      body: new Blob(['abc']),
      onUploadProgress,
    });

    const xhr = ensureDefined(FakeXhr.latest);
    expect(xhr.headers.get('Authorization')).toBe('Bearer tok');

    xhr.uploadProgress(1, 3);
    expect(onUploadProgress).toHaveBeenCalledWith(1, 3);
    expect(redrawSpy).toHaveBeenCalledTimes(1);

    xhr.respond(200, JSON.stringify({id: '42'}));
    const resp = await pending;
    expect(redrawSpy).toHaveBeenCalledTimes(2);
    expect(await resp.json()).toEqual({id: '42'});
  });

  test('uses XHR with blob response and redraws on download progress', async () => {
    vi.stubGlobal('XMLHttpRequest', FakeXhr);
    const onDownloadProgress = vi.fn();

    const pending = fetchWithRedraw('https://example.com/file.bin', {
      onDownloadProgress,
    });

    const xhr = ensureDefined(FakeXhr.latest);
    expect(xhr.responseType).toBe('blob');

    xhr.downloadProgress(5, 10);
    expect(onDownloadProgress).toHaveBeenCalledWith(5, 10);
    expect(redrawSpy).toHaveBeenCalledTimes(1);

    const payload = new Blob([new Uint8Array([1, 2, 3])]);
    xhr.respond(200, payload);
    const resp = await pending;
    expect(redrawSpy).toHaveBeenCalledTimes(2);
    expect(resp.ok).toBe(true);
  });

  test('aborts XHR request and redraws', async () => {
    vi.stubGlobal('XMLHttpRequest', FakeXhr);
    const controller = new AbortController();

    const pending = fetchWithRedraw('https://example.com/upload', {
      method: 'POST',
      body: 'data',
      signal: controller.signal,
      onUploadProgress: () => {},
    });

    controller.abort();
    await expect(pending).rejects.toThrow();
    expect(FakeXhr.latest?.aborted).toBe(true);
    expect(redrawSpy).toHaveBeenCalledTimes(1);
  });
});

describe('parseSse redraws', () => {
  let redrawSpy: ReturnType<typeof vi.spyOn>;

  beforeEach(() => {
    redrawSpy = vi.spyOn(m, 'redraw').mockImplementation(() => {});
  });

  afterEach(() => {
    redrawSpy.mockRestore();
  });

  test('calls m.redraw on each SSE event and on stream end', async () => {
    const encoder = new TextEncoder();
    const stream = new ReadableStream<Uint8Array>({
      start(controller) {
        controller.enqueue(
          encoder.encode('data: {"n":1}\n\ndata: {"n":2}\n\ndata: [DONE]\n\n'),
        );
        controller.close();
      },
    });

    const events: unknown[] = [];
    for await (const evt of parseSse(stream)) {
      events.push(evt);
    }

    expect(events).toEqual([{n: 1}, {n: 2}]);
    // Once per event + once in finally when the stream ends.
    expect(redrawSpy).toHaveBeenCalledTimes(3);
  });
});
