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

const TRUSTED_ORIGINS_KEY = 'trustedOrigins';

const TRUSTED_ORIGINS: ReadonlyArray<string> = [
  'https://chrometto.googleplex.com',
  'https://uma.googleplex.com',
  'https://android-build.googleplex.com',
];

// Returns whether incoming postMessage() requests from |origin| should be
// trusted automatically without requiring a user prompt.
export function isTrustedOrigin(origin: string): boolean {
  if (origin === window.origin) return true;
  if (origin === 'null') return false;
  if (TRUSTED_ORIGINS.includes(origin)) return true;
  if (isUserTrustedOrigin(origin)) return true;

  let hostname: string;
  try {
    hostname = new URL(origin).hostname;
  } catch {
    return false;
  }
  if (hostname.endsWith('.corp.google.com')) return true;
  if (hostname.endsWith('.c.googlers.com')) return true;
  if (hostname.endsWith('.proxy.googlers.com')) return true;
  if (
    hostname === 'localhost' ||
    hostname === '127.0.0.1' ||
    hostname === '[::1]'
  ) {
    return true;
  }
  return false;
}

// Returns whether the user saved this origin as always trusted.
function isUserTrustedOrigin(origin: string): boolean {
  const trustedOrigins = window.localStorage.getItem(TRUSTED_ORIGINS_KEY);
  if (trustedOrigins === null) return false;
  try {
    const parsed: unknown = JSON.parse(trustedOrigins);
    return Array.isArray(parsed) && parsed.includes(origin);
  } catch {
    return false;
  }
}

// Saves the given origin as an always-trusted origin.
// This is used for user convenience: if it fails for any reason, it's not a
// big deal.
export function saveUserTrustedOrigin(origin: string): void {
  const s = window.localStorage.getItem(TRUSTED_ORIGINS_KEY);
  try {
    const parsed: unknown = JSON.parse(s ?? '[]');
    const origins: string[] = Array.isArray(parsed)
      ? parsed.filter((item): item is string => typeof item === 'string')
      : [];
    if (origins.includes(origin)) return;
    origins.push(origin);
    window.localStorage.setItem(TRUSTED_ORIGINS_KEY, JSON.stringify(origins));
  } catch (e) {
    console.warn('unable to save trusted origins to localStorage', e);
  }
}
