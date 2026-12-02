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

import type {App} from '../../public/app';
import {RecordingManager} from './recording_manager';

describe('RecordingManager.restorePluginStateFromLocalstorage', () => {
  afterEach(() => {
    localStorage.clear();
    vi.restoreAllMocks();
  });

  it('restores saved sessions from valid state', () => {
    localStorage.setItem(
      'recordPlugin',
      JSON.stringify({savedSessions: [{name: 'foo'}]}),
    );
    const recMgr = new RecordingManager({} as App);
    recMgr.restorePluginStateFromLocalstorage();
    expect(recMgr.savedConfigs.map((c) => c.name)).toEqual(['foo']);
  });

  it('falls back to defaults when the state fails the schema', () => {
    const consoleError = vi
      .spyOn(console, 'error')
      .mockImplementation(() => {});
    localStorage.setItem(
      'recordPlugin',
      JSON.stringify({savedSessions: 'not an array'}),
    );
    const recMgr = new RecordingManager({} as App);
    expect(() => recMgr.restorePluginStateFromLocalstorage()).not.toThrow();
    expect(recMgr.savedConfigs).toEqual([]);
    expect(consoleError).toHaveBeenCalled();
  });
});
