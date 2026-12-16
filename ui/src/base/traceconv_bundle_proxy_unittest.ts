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

import type {ErrorDetails} from './logging';

describe('runTraceconv', () => {
  afterEach(() => {
    vi.resetModules();
    vi.unstubAllGlobals();
  });

  test('reports error without spawning worker when TRACECONV_ENABLED is false', async () => {
    vi.doMock('../virtual/build_config', () => ({TRACECONV_ENABLED: false}));
    const workerCtor = vi.fn();
    vi.stubGlobal('Worker', workerCtor);

    const {runTraceconv} = await import('./traceconv_bundle_proxy');
    const errors: ErrorDetails[] = [];
    await runTraceconv(
      {kind: 'ConvertTraceAndDownload', trace: new Blob(), format: 'json'},
      {onError: (e) => errors.push(e)},
    );

    expect(workerCtor).not.toHaveBeenCalled();
    expect(errors).toHaveLength(1);
    expect(errors[0]?.message).toContain('disabled');
  });

  test('terminates worker and resolves on worker error', async () => {
    vi.doMock('../virtual/build_config', () => ({TRACECONV_ENABLED: true}));
    const terminate = vi.fn();
    class FakeWorker {
      onmessage: ((e: MessageEvent) => void) | null = null;
      onerror: ((e: ErrorEvent) => void) | null = null;
      terminate = terminate;
      postMessage() {
        this.onerror?.({message: '404 Not Found'} as ErrorEvent);
      }
    }
    vi.stubGlobal('Worker', FakeWorker);

    const {runTraceconv} = await import('./traceconv_bundle_proxy');
    const errors: ErrorDetails[] = [];
    await runTraceconv(
      {kind: 'ConvertTraceAndDownload', trace: new Blob(), format: 'json'},
      {onError: (e) => errors.push(e)},
    );

    expect(terminate).toHaveBeenCalledTimes(1);
    expect(errors).toHaveLength(1);
    expect(errors[0]?.message).toBe('404 Not Found');
  });
});
