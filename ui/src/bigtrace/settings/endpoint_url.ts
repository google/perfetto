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

const LOOPBACK_HOSTS = ['localhost', '127.0.0.1', '[::1]'];

function parseHttpUrl(s: string): URL | undefined {
  try {
    const u = new URL(s);
    return u.protocol === 'http:' || u.protocol === 'https:' ? u : undefined;
  } catch {
    return undefined;
  }
}

// Endpoints are stored and compared without surrounding spaces or trailing
// slashes.
export function normalizeEndpoint(endpoint: string): string {
  return endpoint.trim().replace(/\/+$/, '');
}

export function sameEndpoint(a: string, b: string): boolean {
  return normalizeEndpoint(a) === normalizeEndpoint(b);
}

// The origin of `endpoint`, or undefined when it is empty or relative.
export function endpointOrigin(endpoint: string): string | undefined {
  return parseHttpUrl(endpoint)?.origin;
}

// Host of `endpoint`, for labels. Falls back to the raw string when it isn't
// a URL.
export function endpointHost(endpoint: string): string {
  return parseHttpUrl(endpoint)?.host ?? endpoint;
}

// Whether `endpoint` is on this machine or on the page's own origin.
export function isLocalEndpoint(endpoint: string, pageOrigin: string): boolean {
  const u = parseHttpUrl(endpoint);
  return (
    u !== undefined &&
    (u.origin === pageOrigin || LOOPBACK_HOSTS.includes(u.hostname))
  );
}

// Why a page at `pageUrl` cannot use `endpoint` as its backend, or undefined
// if it can.
export function endpointProblem(
  endpoint: string,
  pageUrl: string = window.location.href,
): string | undefined {
  const u = parseHttpUrl(endpoint.trim());
  if (u === undefined) {
    return 'Enter an http:// or https:// URL, e.g. https://your-backend/v1';
  }
  if (u.search !== '' || u.hash !== '' || u.username !== '') {
    return 'The URL must not have a query, fragment or user name.';
  }
  // Browsers block http:// requests from https:// pages ("mixed content"),
  // except to loopback addresses.
  if (
    u.protocol === 'http:' &&
    new URL(pageUrl).protocol === 'https:' &&
    !LOOPBACK_HOSTS.includes(u.hostname)
  ) {
    return (
      'An https:// page can only reach http:// backends on localhost or ' +
      '127.0.0.1. Serve this one over https://.'
    );
  }
  return undefined;
}
