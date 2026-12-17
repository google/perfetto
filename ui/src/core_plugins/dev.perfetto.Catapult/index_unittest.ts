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
import type {Trace} from '../../public/trace';

function makeFakeApp() {
  return {
    commands: {registerCommand: vi.fn()},
    sidebar: {addMenuItem: vi.fn()},
  };
}

function makeFakeTrace() {
  return {
    sidebar: {addMenuItem: vi.fn()},
    traceInfo: {downloadable: true},
  };
}

describe('dev.perfetto.Catapult', () => {
  afterEach(() => {
    vi.resetModules();
  });

  test('skips registering command and menu items when CATAPULT_ENABLED is false', async () => {
    vi.doMock('../../virtual/build_config', () => ({
      CATAPULT_ENABLED: false,
      TRACECONV_ENABLED: true,
    }));
    vi.doMock('./legacy_trace_viewer', () => ({}));
    const {default: CatapultPlugin} = await import('./index');
    const app = makeFakeApp();
    const trace = makeFakeTrace();

    CatapultPlugin.onActivate(app as unknown as App);
    await new CatapultPlugin().onTraceLoad(trace as unknown as Trace);

    expect(app.commands.registerCommand).not.toHaveBeenCalled();
    expect(app.sidebar.addMenuItem).not.toHaveBeenCalled();
    expect(trace.sidebar.addMenuItem).not.toHaveBeenCalled();
  });

  test('registers command and menu items when CATAPULT_ENABLED is true', async () => {
    vi.doMock('../../virtual/build_config', () => ({
      CATAPULT_ENABLED: true,
      TRACECONV_ENABLED: true,
    }));
    vi.doMock('./legacy_trace_viewer', () => ({}));
    const {default: CatapultPlugin} = await import('./index');
    const app = makeFakeApp();
    const trace = makeFakeTrace();

    CatapultPlugin.onActivate(app as unknown as App);
    await new CatapultPlugin().onTraceLoad(trace as unknown as Trace);

    expect(app.commands.registerCommand).toHaveBeenCalledTimes(1);
    expect(app.sidebar.addMenuItem).toHaveBeenCalledTimes(1);
    expect(trace.sidebar.addMenuItem).toHaveBeenCalledTimes(1);
  });
});
