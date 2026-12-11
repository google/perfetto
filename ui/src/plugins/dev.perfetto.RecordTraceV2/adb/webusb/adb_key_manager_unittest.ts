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

// jsbn-rsa calls the Netscape-4-era window.crypto.random() under jsdom's
// default navigator.appVersion; mock it since this test does not run RSA math.
vi.mock('jsbn-rsa', () => ({
  BigInteger: {ONE: {shiftLeft: () => ({})}},
  RSAKey: class {},
}));

import {base64Encode} from '../../../../base/string_utils';
import {AdbKey} from './adb_key';
import {AdbKeyManager} from './adb_key_manager';

const VALID_MODULUS = base64Encode(new Uint8Array(256).fill(0x80))
  .replaceAll('+', '-')
  .replaceAll('/', '_')
  .replaceAll('=', '');

const VALID_SERIALIZED_KEY = JSON.stringify({
  n: VALID_MODULUS,
  e: 'AQAB',
  d: 'AQAB',
  p: 'AQAB',
  q: 'AQAB',
  dp: 'AQAB',
  dq: 'AQAB',
  qi: 'AQAB',
});

class FakePasswordCredential {
  readonly type = 'password';
  readonly id: string;
  readonly name: string;
  readonly iconURL: string;
  password: string;

  constructor(data: PasswordCredentialData) {
    this.id = data.id;
    this.name = data.name;
    this.iconURL = data.iconURL;
    this.password = data.password;
  }
}

class FakeCredentials {
  stored?: FakePasswordCredential;
  readonly get = vi.fn(async () => this.stored ?? null);
  readonly store = vi.fn(async (cred: FakePasswordCredential) => {
    this.stored = cred;
  });
  readonly preventSilentAccess = vi.fn(async () => {});
}

function makeFakeKey(): AdbKey {
  const res = AdbKey.deserialize(VALID_SERIALIZED_KEY);
  if (!res.ok) throw new Error(res.error);
  return res.value;
}

describe('AdbKeyManager', () => {
  let fakeCredentials: FakeCredentials;
  let origPasswordCredentialDesc: PropertyDescriptor | undefined;
  let origCredentialsDesc: PropertyDescriptor | undefined;

  beforeEach(() => {
    vi.useFakeTimers();
    fakeCredentials = new FakeCredentials();
    origPasswordCredentialDesc = Object.getOwnPropertyDescriptor(
      window,
      'PasswordCredential',
    );
    origCredentialsDesc = Object.getOwnPropertyDescriptor(
      navigator,
      'credentials',
    );
    Object.defineProperty(window, 'PasswordCredential', {
      value: FakePasswordCredential,
      configurable: true,
    });
    Object.defineProperty(navigator, 'credentials', {
      value: fakeCredentials,
      configurable: true,
    });
  });

  afterEach(() => {
    vi.restoreAllMocks();
    vi.useRealTimers();
    if (origPasswordCredentialDesc !== undefined) {
      Object.defineProperty(
        window,
        'PasswordCredential',
        origPasswordCredentialDesc,
      );
    } else {
      delete (window as unknown as {PasswordCredential?: unknown})
        .PasswordCredential;
    }
    if (origCredentialsDesc !== undefined) {
      Object.defineProperty(navigator, 'credentials', origCredentialsDesc);
    } else {
      delete (navigator as unknown as {credentials?: unknown}).credentials;
    }
  });

  test('loads a valid stored credential without prompting', async () => {
    fakeCredentials.stored = new FakePasswordCredential({
      id: 'webusb-adb-key',
      name: 'WebUSB ADB Key',
      iconURL: '',
      password: VALID_SERIALIZED_KEY,
    });
    const confirmSpy = vi.spyOn(window, 'confirm').mockReturnValue(true);
    const generateSpy = vi.spyOn(AdbKey, 'generateNewKeyPair');

    const mgr = new AdbKeyManager();
    const res = await mgr.getOrCreateKey();

    expect(res.ok).toBe(true);
    if (!res.ok) return;
    expect(res.value.serialize()).toBe(VALID_SERIALIZED_KEY);
    expect(confirmSpy).not.toHaveBeenCalled();
    expect(generateSpy).not.toHaveBeenCalled();
    expect(fakeCredentials.store).not.toHaveBeenCalled();
  });

  test('regenerates and overwrites a corrupted stored credential', async () => {
    fakeCredentials.stored = new FakePasswordCredential({
      id: 'webusb-adb-key',
      name: 'WebUSB ADB Key',
      iconURL: '',
      password: '{}x',
    });
    const generatedKey = makeFakeKey();
    const warnSpy = vi.spyOn(console, 'warn').mockImplementation(() => {});
    const confirmSpy = vi.spyOn(window, 'confirm').mockReturnValue(true);
    const generateSpy = vi
      .spyOn(AdbKey, 'generateNewKeyPair')
      .mockResolvedValue(generatedKey);

    const mgr = new AdbKeyManager();
    const res = await mgr.getOrCreateKey();

    expect(res.ok).toBe(true);
    if (!res.ok) return;
    expect(res.value).toBe(generatedKey);
    expect(warnSpy).toHaveBeenCalledTimes(1);
    expect(confirmSpy).toHaveBeenCalledWith(
      'The stored ADB key is corrupted. Generate a new key?',
    );
    expect(generateSpy).toHaveBeenCalledTimes(1);
    expect(fakeCredentials.store).toHaveBeenCalledTimes(1);
    expect(fakeCredentials.stored?.id).toBe('webusb-adb-key');
    expect(fakeCredentials.stored?.password).toBe(generatedKey.serialize());

    // Subsequent managers can now load the overwritten credential cleanly.
    const nextMgr = new AdbKeyManager();
    const nextRes = await nextMgr.getOrCreateKey();
    expect(nextRes.ok).toBe(true);
    expect(confirmSpy).toHaveBeenCalledTimes(1);
    expect(generateSpy).toHaveBeenCalledTimes(1);
  });

  test('returns error if user declines regenerating a corrupted credential', async () => {
    fakeCredentials.stored = new FakePasswordCredential({
      id: 'webusb-adb-key',
      name: 'WebUSB ADB Key',
      iconURL: '',
      password: '{"n":"bad"}',
    });
    const warnSpy = vi.spyOn(console, 'warn').mockImplementation(() => {});
    const confirmSpy = vi.spyOn(window, 'confirm').mockReturnValue(false);
    const generateSpy = vi.spyOn(AdbKey, 'generateNewKeyPair');

    const mgr = new AdbKeyManager();
    const res = await mgr.getOrCreateKey();

    expect(res.ok).toBe(false);
    if (res.ok) return;
    expect(res.error).toContain('corrupted');
    expect(warnSpy).toHaveBeenCalledTimes(1);
    expect(confirmSpy).toHaveBeenCalledTimes(1);
    expect(generateSpy).not.toHaveBeenCalled();
    expect(fakeCredentials.store).not.toHaveBeenCalled();
  });

  test('prompts and generates a new key when no credential is stored', async () => {
    const generatedKey = makeFakeKey();
    const confirmSpy = vi.spyOn(window, 'confirm').mockReturnValue(true);
    const generateSpy = vi
      .spyOn(AdbKey, 'generateNewKeyPair')
      .mockResolvedValue(generatedKey);

    const mgr = new AdbKeyManager();
    const res = await mgr.getOrCreateKey();

    expect(res.ok).toBe(true);
    if (!res.ok) return;
    expect(res.value).toBe(generatedKey);
    expect(confirmSpy).toHaveBeenCalledWith(
      "Couldn't load the ADB key. Generate a new key?",
    );
    expect(generateSpy).toHaveBeenCalledTimes(1);
    expect(fakeCredentials.store).toHaveBeenCalledTimes(1);
  });
});
