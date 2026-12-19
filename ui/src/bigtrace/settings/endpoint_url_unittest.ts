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

import {describe, expect, test} from 'vitest';
import {
  endpointHost,
  endpointOrigin,
  endpointProblem,
  isLocalEndpoint,
  normalizeEndpoint,
  sameEndpoint,
} from './endpoint_url';

test('endpoints compare without spaces and trailing slashes', () => {
  expect(normalizeEndpoint(' http://127.0.0.1:9191/v1/ ')).toBe(
    'http://127.0.0.1:9191/v1',
  );
  expect(sameEndpoint('https://a.example/v1', 'https://a.example/v1/')).toBe(
    true,
  );
  expect(sameEndpoint('https://a.example/v1', 'https://a.example/v2')).toBe(
    false,
  );
});

test('origin and host of an endpoint', () => {
  expect(endpointOrigin('http://127.0.0.1:9191/v1')).toBe(
    'http://127.0.0.1:9191',
  );
  expect(endpointOrigin('')).toBeUndefined();
  expect(endpointOrigin('/v1')).toBeUndefined();
  expect(endpointHost('http://127.0.0.1:9191/v1')).toBe('127.0.0.1:9191');
  expect(endpointHost('/v1')).toBe('/v1');
});

test('loopback and same-origin endpoints are local', () => {
  const page = 'https://ui.example';
  expect(isLocalEndpoint('http://127.0.0.1:9191/v1', page)).toBe(true);
  expect(isLocalEndpoint('http://localhost:9191/v1', page)).toBe(true);
  expect(isLocalEndpoint('http://[::1]:9191/v1', page)).toBe(true);
  expect(isLocalEndpoint('https://ui.example/v1', page)).toBe(true);
  expect(isLocalEndpoint('https://other.example/v1', page)).toBe(false);
  expect(isLocalEndpoint('http://127.0.0.1.other.example/v1', page)).toBe(
    false,
  );
  expect(isLocalEndpoint('javascript:alert(1)', page)).toBe(false);
});

describe('endpointProblem', () => {
  const page = 'https://ui.example/bigtrace.html';

  test('accepts http(s) URLs', () => {
    expect(endpointProblem('https://backend.example/v1', page)).toBeUndefined();
    expect(endpointProblem('http://127.0.0.1:9191/v1', page)).toBeUndefined();
    expect(
      endpointProblem('http://backend.example/v1', 'http://localhost:10000/'),
    ).toBeUndefined();
  });

  test('rejects what is not a plain http(s) URL', () => {
    expect(endpointProblem('backend.example/v1', page)).toMatch(/http/);
    expect(endpointProblem('ftp://backend.example/v1', page)).toMatch(/http/);
    expect(endpointProblem('https://backend.example/v1?a=b', page)).toMatch(
      /query/,
    );
    expect(endpointProblem('https://me@backend.example/v1', page)).toMatch(
      /user name/,
    );
  });

  test('rejects mixed content other than loopback', () => {
    expect(endpointProblem('http://backend.example/v1', page)).toMatch(
      /https:\/\/ page/,
    );
  });
});
