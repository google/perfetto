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

import {defer} from '../../base/deferred';
import {base64Encode, utf8Encode} from '../../base/string_utils';
import {initializeAppImplForTesting} from '../../core/fake_trace_impl';
import {showModal} from '../../widgets/modal';
import {showAddExtensionServerModal} from './add_extension_server_modal';
import ExtensionServersPlugin from './index';
import type {ExtensionServer} from './types';

vi.mock('./add_extension_server_modal', () => ({
  showAddExtensionServerModal: vi.fn(),
}));
vi.mock('../../widgets/modal', async (importOriginal) => ({
  ...(await importOriginal<object>()),
  showModal: vi.fn(),
}));

const mockFetch = vi.fn();
global.fetch = mockFetch as unknown as typeof fetch;

function mockJsonResponse(data: unknown) {
  return Promise.resolve({
    ok: true,
    status: 200,
    json: async () => data,
  } as Response);
}

const SERVER: ExtensionServer = {
  type: 'https',
  url: 'https://server.com',
  enabledModules: ['default'],
  enabled: true,
  auth: {type: 'none'},
  origin: 'user_added',
};

const MANIFEST = {
  name: 'Test',
  namespace: 'test',
  features: [{name: 'sql_modules'}, {name: 'proto_descriptors'}],
  modules: [{id: 'default', name: 'Default'}],
};

// Fakes the network: the manifest answer comes from |manifest|, the
// default module serves one SQL module and |descriptor|.
function mockServer(manifest: Promise<Response>, descriptor: string) {
  mockFetch.mockImplementation((url: string) => {
    switch (url) {
      case 'https://server.com/manifest':
        return manifest;
      case 'https://server.com/modules/default/sql_modules':
        return mockJsonResponse({
          sql_modules: [{name: 'test.helpers', sql: 'SELECT 1'}],
        });
      case 'https://server.com/modules/default/proto_descriptors':
        return mockJsonResponse({proto_descriptors: [descriptor]});
      default:
        // The embedder extension server, if any, is not reachable.
        return Promise.resolve({ok: false, status: 404} as Response);
    }
  });
}

// Route args of a shared link that adds |server|.
function addServerArgs(server: ExtensionServer) {
  return {addServer: base64Encode(utf8Encode(JSON.stringify(server)))};
}

describe('ExtensionServersPlugin', () => {
  // The app is a singleton, so each test activates the plugin again.
  afterEach(() => {
    initializeAppImplForTesting().settings.unregister(
      ExtensionServersPlugin.id,
    );
    vi.mocked(showModal).mockClear();
  });

  test('content registered at activation waits for a delayed manifest', async () => {
    const manifestResponse = defer<Response>();
    mockServer(manifestResponse, 'base64descriptor');

    const app = initializeAppImplForTesting();
    app.settings.updateStoredValue(ExtensionServersPlugin.id, [SERVER]);
    ExtensionServersPlugin.onActivate(app, {});

    // A trace opened at page start reads these right after activation.
    const descriptors = app.protoDescriptors();
    const sqlPackages = app.sqlPackages();
    let resolved = false;
    descriptors.then(() => (resolved = true));
    await new Promise((r) => setTimeout(r, 0));
    expect(resolved).toBe(false);

    manifestResponse.resolve(await mockJsonResponse(MANIFEST));
    expect(await descriptors).toEqual(['base64descriptor']);
    expect((await sqlPackages).map((p) => p.name)).toEqual(['test']);
  });

  test('a shared-server dialog does not delay the content', async () => {
    // The user never answers the dialog.
    vi.mocked(showAddExtensionServerModal).mockReturnValue(
      new Promise(() => {}),
    );
    mockServer(mockJsonResponse(MANIFEST), 'dialogdescriptor');

    const app = initializeAppImplForTesting();
    app.settings.updateStoredValue(ExtensionServersPlugin.id, [SERVER]);
    ExtensionServersPlugin.onActivate(
      app,
      addServerArgs({...SERVER, url: 'https://other.com'}),
    );

    expect(await app.protoDescriptors()).toContain('dialogdescriptor');
    expect(showAddExtensionServerModal).toHaveBeenCalled();
  });

  test('a server saved from a shared link asks for a reload', async () => {
    const shared: ExtensionServer = {...SERVER, url: 'https://other.com'};
    vi.mocked(showAddExtensionServerModal).mockResolvedValue(shared);
    mockServer(mockJsonResponse(MANIFEST), 'base64descriptor');

    const app = initializeAppImplForTesting();
    app.settings.updateStoredValue(ExtensionServersPlugin.id, []);
    ExtensionServersPlugin.onActivate(app, addServerArgs(shared));

    await vi.waitFor(() => expect(showModal).toHaveBeenCalled());
    expect(showModal).toHaveBeenCalledWith(
      expect.objectContaining({
        title: 'Reload to apply the extension server changes',
      }),
    );
  });
});
