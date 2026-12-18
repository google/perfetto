// Copyright (C) 2022 The Android Open Source Project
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

import {assetSrc} from '../../../../base/assets';
import {AsyncLazy} from '../../../../base/async_lazy';
import {errResult, okResult, type Result} from '../../../../base/result';
import {exists} from '../../../../base/utils';
import {AdbKey} from './adb_key';

// How long we will store the key in memory
const KEY_IN_MEMORY_TIMEOUT = 1000 * 60 * 30; // 30 minutes

export class AdbKeyManager {
  private expiryTimerId = -1;
  private key = new AsyncLazy<AdbKey>();

  // Finds a key, by priority:
  // - Look in memory (i.e. this.key)
  // - Look in the credential store.
  // - Finally creates one from scratch if needed.
  async getOrCreateKey(): Promise<Result<AdbKey>> {
    this.refreshKeyExpiry();
    return this.key.getOrCreate(async () => {
      // 2. We try to get the private key from the browser.
      // The mediation is set as 'optional', because we use
      // 'preventSilentAccess', which sometimes requests the user to click
      // on a button to allow the auth, but sometimes only shows a
      // notification and does not require the user to click on anything.
      // If we had set mediation to 'required', the user would have been
      // asked to click on a button every time.
      let credentialCorrupted = false;
      if (hasPasswordCredential()) {
        const options: PasswordCredentialRequestOptions = {
          password: true,
          mediation: 'optional',
        };
        const credential = await navigator.credentials.get(options);
        await navigator.credentials.preventSilentAccess();
        if (exists(credential) && 'password' in credential) {
          const password = credential.password;
          const keyRes =
            typeof password === 'string'
              ? AdbKey.deserialize(password)
              : errResult('Stored credential has no password');
          if (keyRes.ok) {
            return keyRes;
          }
          // The Credential Management API has no delete() method, so fall
          // through to generate a new key and overwrite the corrupted entry
          // via navigator.credentials.store() with the same id.
          console.warn(
            'Stored WebUSB ADB key is corrupted, ignoring it:',
            keyRes.error,
          );
          credentialCorrupted = true;
        }
      }

      // This can happen in three cases:
      // 1. The very first time when we have no credentials saved.
      // 2. If the user (accidentally) dismisses the "sign in" dialog.
      // 3. If the stored credential is corrupted and cannot be deserialized.
      // We use this UX to prevent that if the user accidentally clicks Escape,
      // we invalidate the key and generate a new one, which would be
      // unauthorized.
      const confirmMsg = credentialCorrupted
        ? 'The stored ADB key is corrupted. Generate a new key?'
        : "Couldn't load the ADB key. Generate a new key?";
      if (!confirm(confirmMsg)) {
        return errResult(
          credentialCorrupted
            ? 'The stored ADB key is corrupted and could not be loaded.'
            : "Couldn't load the ADB Key. " +
                'Did you dismiss the sign-in dialog',
        );
      }

      // 3. We generate a new key pair.
      const newKey = await AdbKey.generateNewKeyPair();
      await storeKeyInBrowserCredentials(newKey);
      return okResult(newKey);
    });
  }

  private refreshKeyExpiry() {
    if (this.expiryTimerId >= 0) {
      clearTimeout(this.expiryTimerId);
    }
    this.expiryTimerId = self.setTimeout(
      () => this.key.reset(),
      KEY_IN_MEMORY_TIMEOUT,
    );
  }
}

// Shared process-wide AdbKeyManager so the cached in-memory key survives page
// unmounts/remounts and is shared across plugins.
export const adbKeyManager = new AdbKeyManager();

// Update credential store with the given key.
async function storeKeyInBrowserCredentials(key: AdbKey): Promise<void> {
  if (!hasPasswordCredential()) {
    return;
  }
  const credential = new PasswordCredential({
    id: 'webusb-adb-key',
    password: key.serialize(),
    name: 'WebUSB ADB Key',
    iconURL: assetSrc('assets/favicon.png'),
  });
  // The 'Save password?' Chrome dialogue only appears if the key is
  // not already stored in Chrome.
  await navigator.credentials.store(credential);
  // 'preventSilentAccess' guarantees the user is always notified when
  // credentials are accessed. Sometimes the user is asked to click a button
  // and other times only a notification is shown temporarily.
  await navigator.credentials.preventSilentAccess();
}

function hasPasswordCredential() {
  return 'PasswordCredential' in window;
}
