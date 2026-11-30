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

export type FetchProgressCallback = (loaded: number, total: number) => void;

export interface FetchOptions extends RequestInit {
  /**
   * Called as the request body is uploaded. When provided, the request uses
   * XMLHttpRequest (since native fetch() cannot report upload progress) and
   * schedules a Mithril redraw after each progress event.
   */
  readonly onUploadProgress?: FetchProgressCallback;

  /**
   * Called as the response body is downloaded. When provided, the request uses
   * XMLHttpRequest and schedules a Mithril redraw after each progress event.
   */
  readonly onDownloadProgress?: FetchProgressCallback;
}

const RESPONSE_BODY_METHODS = new Set<PropertyKey>([
  'arrayBuffer',
  'blob',
  'bytes',
  'formData',
  'json',
  'text',
]);

// HTTP status codes that cannot carry a response body per the Fetch spec.
const NULL_BODY_STATUSES = new Set([101, 204, 205, 304]);

// Wraps a Response so body-reading methods (json(), text(), blob(), etc.) also
// schedule a Mithril redraw when they settle, since fetch() resolves once
// headers arrive while the body may finish downloading frames later.
function wrapResponse(response: Response): Response {
  return new Proxy(response, {
    get(target, prop) {
      const value: unknown = Reflect.get(target, prop, target);
      if (typeof value !== 'function') {
        return value;
      }
      if (RESPONSE_BODY_METHODS.has(prop)) {
        return (...args: unknown[]) =>
          (value.apply(target, args) as Promise<unknown>).finally(() =>
            m.redraw(),
          );
      }
      if (prop === 'clone') {
        return () => wrapResponse(value.call(target) as Response);
      }
      return value.bind(target);
    },
  });
}

function parseXhrHeaders(xhr: XMLHttpRequest): Headers {
  const headers = new Headers();
  if (typeof xhr.getAllResponseHeaders !== 'function') {
    return headers;
  }
  const raw = xhr.getAllResponseHeaders();
  if (!raw) return headers;
  for (const line of raw.trim().split(/[\r\n]+/)) {
    const sep = line.indexOf(':');
    if (sep === -1) continue;
    const name = line.slice(0, sep).trim();
    const value = line.slice(sep + 1).trim();
    if (name !== '') {
      headers.append(name, value);
    }
  }
  return headers;
}

function applyHeaders(xhr: XMLHttpRequest, headers: HeadersInit): void {
  if (headers instanceof Headers) {
    headers.forEach((value, key) => xhr.setRequestHeader(key, value));
  } else if (Array.isArray(headers)) {
    for (const [key, value] of headers) {
      xhr.setRequestHeader(key, value);
    }
  } else {
    for (const [key, value] of Object.entries(headers)) {
      xhr.setRequestHeader(key, value);
    }
  }
}

function fetchViaXhr(
  input: RequestInfo | URL,
  init: FetchOptions,
): Promise<Response> {
  return new Promise<Response>((resolve, reject) => {
    const {
      onUploadProgress,
      onDownloadProgress,
      signal,
      method = 'GET',
      headers,
      body,
    } = init;

    if (signal?.aborted) {
      m.redraw();
      reject(new DOMException('The operation was aborted.', 'AbortError'));
      return;
    }

    if (
      typeof ReadableStream !== 'undefined' &&
      body instanceof ReadableStream
    ) {
      m.redraw();
      reject(
        new TypeError(
          'ReadableStream body is not supported with progress callbacks',
        ),
      );
      return;
    }

    const url =
      typeof input === 'string'
        ? input
        : input instanceof URL
          ? input.href
          : input.url;

    let xhr: XMLHttpRequest;
    const onAbort = () => xhr.abort();
    const cleanup = () => {
      signal?.removeEventListener('abort', onAbort);
    };

    try {
      xhr = new XMLHttpRequest();
      xhr.open(method, url, /* async= */ true);

      if (headers !== undefined) {
        applyHeaders(xhr, headers);
      }

      if (onUploadProgress !== undefined) {
        xhr.upload.onprogress = (e: ProgressEvent) => {
          onUploadProgress(e.loaded, e.total);
          m.redraw();
        };
      }

      if (onDownloadProgress !== undefined) {
        xhr.responseType = 'blob';
        xhr.onprogress = (e: ProgressEvent) => {
          onDownloadProgress(e.loaded, e.total);
          m.redraw();
        };
      }

      xhr.onabort = () => {
        cleanup();
        m.redraw();
        reject(new DOMException('The operation was aborted.', 'AbortError'));
      };

      xhr.onerror = () => {
        cleanup();
        m.redraw();
        reject(new TypeError('Network error'));
      };

      xhr.onload = () => {
        cleanup();
        const responseBody = NULL_BODY_STATUSES.has(xhr.status)
          ? null
          : onDownloadProgress !== undefined
            ? (xhr.response as Blob)
            : xhr.responseText;
        const response = new Response(responseBody, {
          status: xhr.status,
          statusText: xhr.statusText ?? '',
          headers: parseXhrHeaders(xhr),
        });
        m.redraw();
        resolve(wrapResponse(response));
      };

      signal?.addEventListener('abort', onAbort, {once: true});
      xhr.send((body as XMLHttpRequestBodyInit | null | undefined) ?? null);
    } catch (e) {
      cleanup();
      m.redraw();
      reject(e);
    }
  });
}

/**
 * Drop-in wrapper around `fetch()` that schedules a Mithril redraw (`m.redraw`)
 * whenever the request settles, when response body readers (`json()`, `text()`,
 * `blob()`, etc.) settle, and after each upload/download progress callback.
 *
 * For Server-Sent Events streams, pair with `parseSse()` in `base/sse.ts`,
 * which schedules a redraw on each received event and when the stream ends.
 */
export function fetchWithRedraw(
  input: RequestInfo | URL,
  init?: FetchOptions,
): Promise<Response> {
  if (
    init !== undefined &&
    (init.onUploadProgress !== undefined ||
      init.onDownloadProgress !== undefined)
  ) {
    return fetchViaXhr(input, init);
  }

  return fetch(input, init).then(
    (response) => {
      m.redraw();
      return wrapResponse(response);
    },
    (err: unknown) => {
      m.redraw();
      throw err;
    },
  );
}
