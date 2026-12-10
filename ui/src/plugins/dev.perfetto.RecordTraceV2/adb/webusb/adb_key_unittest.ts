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

import {describe, expect, test, vi} from 'vitest';

// jsbn-rsa calls the Netscape-4-era window.crypto.random() under jsdom's
// default navigator.appVersion; mock it since this test does not run RSA math.
vi.mock('jsbn-rsa', () => ({
  BigInteger: {ONE: {shiftLeft: () => ({})}},
  RSAKey: class {},
}));

import {base64Encode} from '../../../../base/string_utils';
import {AdbKey} from './adb_key';

const VALID_MODULUS = base64Encode(new Uint8Array(256).fill(0x80))
  .replaceAll('+', '-')
  .replaceAll('/', '_')
  .replaceAll('=', '');

function makeValidJwk(overrides: Record<string, unknown> = {}) {
  return {
    kty: 'RSA',
    alg: 'RS1',
    ext: true,
    key_ops: ['sign'],
    n: VALID_MODULUS,
    e: 'AQAB',
    d: 'AQAB',
    p: 'AQAB',
    q: 'AQAB',
    dp: 'AQAB',
    dq: 'AQAB',
    qi: 'AQAB',
    ...overrides,
  };
}

describe('AdbKey.deserialize', () => {
  test('deserializes a valid serialized JWK and round-trips', () => {
    const res = AdbKey.deserialize(JSON.stringify(makeValidJwk()));
    expect(res.ok).toBe(true);
    if (!res.ok) return;

    expect(res.value.jwkPrivate.n).toBe(VALID_MODULUS);
    expect(res.value.jwkPrivate.e).toBe('AQAB');

    const roundTrip = AdbKey.deserialize(res.value.serialize());
    expect(roundTrip.ok).toBe(true);
    if (!roundTrip.ok) return;
    expect(roundTrip.value.jwkPrivate).toEqual(res.value.jwkPrivate);
  });

  test('returns error on malformed JSON', () => {
    expect(AdbKey.deserialize('{}x').ok).toBe(false);
    expect(AdbKey.deserialize('').ok).toBe(false);
    expect(AdbKey.deserialize('not json').ok).toBe(false);
  });

  test('returns error on non-object JSON or missing fields', () => {
    expect(AdbKey.deserialize('null').ok).toBe(false);
    expect(AdbKey.deserialize('42').ok).toBe(false);
    expect(AdbKey.deserialize('[]').ok).toBe(false);
    expect(AdbKey.deserialize('{}').ok).toBe(false);

    const missingD = makeValidJwk({d: undefined});
    expect(AdbKey.deserialize(JSON.stringify(missingD)).ok).toBe(false);

    const wrongType = makeValidJwk({n: 123});
    expect(AdbKey.deserialize(JSON.stringify(wrongType)).ok).toBe(false);

    const emptyField = makeValidJwk({e: ''});
    expect(AdbKey.deserialize(JSON.stringify(emptyField)).ok).toBe(false);
  });

  test('returns error on invalid base64 or wrong modulus size', () => {
    const badChars = makeValidJwk({d: 'not!valid!base64'});
    expect(AdbKey.deserialize(JSON.stringify(badChars)).ok).toBe(false);

    const badLength = makeValidJwk({e: 'A'});
    expect(AdbKey.deserialize(JSON.stringify(badLength)).ok).toBe(false);

    const shortModulus = makeValidJwk({n: 'AQAB'});
    expect(AdbKey.deserialize(JSON.stringify(shortModulus)).ok).toBe(false);

    const zeroParam = makeValidJwk({e: 'AAAA'});
    expect(AdbKey.deserialize(JSON.stringify(zeroParam)).ok).toBe(false);
  });
});
