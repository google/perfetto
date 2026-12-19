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

import {z} from 'zod';
import {LocalStorage} from '../../core/local_storage';
import {
  LocalSettingsStorage,
  BIGTRACE_SETTINGS_STORAGE_KEY,
} from './settings_storage';
import {channelStorageKey, getReleaseChannel} from './release_channel';
import {
  endpointProblem,
  isLocalEndpoint,
  normalizeEndpoint,
} from './endpoint_url';

export const endpointStorage = new LocalSettingsStorage(
  new LocalStorage(channelStorageKey(BIGTRACE_SETTINGS_STORAGE_KEY)),
);

// The server that serves bigtrace.html can set the default endpoint with
// <meta name="bigtrace-endpoint" content="https://...">, and a release
// channel's own with <meta name="bigtrace-endpoint-<channel>">.
function defaultEndpoint(): string {
  const meta =
    document.querySelector<HTMLMetaElement>(
      `meta[name="bigtrace-endpoint-${getReleaseChannel()}"]`,
    ) ??
    document.querySelector<HTMLMetaElement>('meta[name="bigtrace-endpoint"]');
  return meta?.content ?? '';
}

// `?server=<url>` selects the backend, so a link can open the UI on a given
// one. Stored before the setting is registered, so no reload is asked for,
// and dropped from the address bar. The backend sees every query, so one that
// is neither on this machine nor on the page's origin needs the user's
// confirmation.
function adoptEndpointFromUrl(): void {
  const url = new URL(window.location.href);
  const endpoint = url.searchParams.get('server');
  if (endpoint === null) return;
  if (
    endpointProblem(endpoint) === undefined &&
    (isLocalEndpoint(endpoint, window.location.origin) ||
      window.confirm(`Use the BigTrace backend ${endpoint}?`))
  ) {
    endpointStorage.setStoredValue(
      'bigtraceEndpoint',
      normalizeEndpoint(endpoint),
    );
  }
  url.searchParams.delete('server');
  window.history.replaceState(window.history.state, '', url.toString());
}

adoptEndpointFromUrl();

endpointStorage.register({
  id: 'bigtraceEndpoint',
  name: 'BigTrace Endpoint',
  description: 'The URL of the BigTrace backend service.',
  schema: z.string(),
  defaultValue: defaultEndpoint(),
  requiresReload: true,
});

// The configured BigTrace endpoint URL, or '' if unset. Centralizes the
// null/empty handling call sites would otherwise re-inline.
export function getBigtraceEndpoint(): string {
  const setting = endpointStorage.get('bigtraceEndpoint');
  return setting ? ((setting.get() as string) ?? '') : '';
}
