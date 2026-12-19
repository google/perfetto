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

import {afterEach, beforeEach, expect, test, vi} from 'vitest';

// The endpoint is read from the meta tag when the modules are imported.
async function loadSettings(response: Response) {
  vi.stubGlobal(
    'fetch',
    vi.fn<typeof fetch>(async () => response),
  );
  const {bigTraceSettingsService} = await import('./bigtrace_settings_service');
  return bigTraceSettingsService.getExecutionSettings();
}

beforeEach(() => {
  vi.resetModules();
  localStorage.clear();
  document.head.innerHTML =
    '<meta name="bigtrace-endpoint" content="https://backend.example/v1">';
});

afterEach(() => vi.unstubAllGlobals());

test('loads the settings of the backend', async () => {
  const body = {setting: [{id: 'limit', number: {defaultValue: 5}}]};
  const settings = await loadSettings(new Response(JSON.stringify(body)));
  expect(settings).toMatchObject([{id: 'limit', defaultValue: 5}]);
});

test('an error carries the detail the backend gives', async () => {
  const body = {detail: 'Origin not allowed: https://ui.example'};
  await expect(
    loadSettings(new Response(JSON.stringify(body), {status: 403})),
  ).rejects.toThrow(
    'Backend returned HTTP 403 for settings request: ' +
      'Origin not allowed: https://ui.example',
  );
});

test('an error without a detail only names the status', async () => {
  await expect(
    loadSettings(new Response('<html>Bad gateway</html>', {status: 502})),
  ).rejects.toThrow('Backend returned HTTP 502 for settings request.');
});
