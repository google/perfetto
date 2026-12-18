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

import {
  loadManifest,
  loadServers,
  buildFetchRequest,
  findEmbedderServer,
} from './extension_server';
import type {Setting} from '../../public/settings';
import {SkillManagerImpl, type SkillSource} from '../../core/skill_manager';
import type {ExtensionServer, UserInput} from './types';

// =============================================================================
// Test Helpers
// =============================================================================

const mockFetch = vi.fn();
global.fetch = mockFetch as unknown as typeof fetch;

function mockJsonResponse(data: unknown, status = 200) {
  return Promise.resolve({
    ok: status >= 200 && status < 300,
    status,
    json: async () => data,
  } as Response);
}

function mockErrorResponse(status = 404) {
  return Promise.resolve({
    ok: false,
    status,
  } as Response);
}

// =============================================================================
// Tests
// =============================================================================

const TEST_SERVER: UserInput = {
  type: 'https',
  url: 'https://server.com',
  auth: {type: 'none'},
};

function testExtServer(
  overrides: {enabledModules?: string[]; enabled?: boolean} = {},
): ExtensionServer {
  return {
    type: 'https',
    url: 'https://server.com',
    enabledModules: overrides.enabledModules ?? ['default'],
    enabled: overrides.enabled ?? true,
    auth: {type: 'none'},
    origin: 'user_added',
  };
}

describe('extension_server', () => {
  beforeEach(() => {
    mockFetch.mockClear();
  });

  describe('loadManifest', () => {
    test('validates manifest schema', async () => {
      const manifest = {
        name: 'Test',
        namespace: 'test',
        features: [{name: 'macros'}, {name: 'sql_modules'}],
        modules: [{id: 'default', name: 'Default'}],
      };
      mockFetch.mockImplementation(() => mockJsonResponse(manifest));

      const result = await loadManifest(TEST_SERVER);
      expect(result.ok).toBe(true);
      if (result.ok) {
        expect(result.value).toEqual(manifest);
      }
    });

    test('returns error for HTTP failures', async () => {
      mockFetch.mockImplementation(() => mockErrorResponse(404));
      const result = await loadManifest(TEST_SERVER);
      expect(result.ok).toBe(false);
    });

    test('returns error for invalid JSON', async () => {
      mockFetch.mockImplementation(() => mockJsonResponse('invalid'));
      const result = await loadManifest(TEST_SERVER);
      expect(result.ok).toBe(false);
    });

    test('returns error for missing required fields', async () => {
      // Missing namespace and features
      mockFetch.mockImplementation(() =>
        mockJsonResponse({name: 'Test', modules: [{id: 'test', name: 'Test'}]}),
      );
      const result = await loadManifest(TEST_SERVER);
      expect(result.ok).toBe(false);
    });
  });

  describe('loadServers', () => {
    test('handles empty server list', async () => {
      const content = await loadServers([]);

      expect(mockFetch).not.toHaveBeenCalled();
      expect(content.macros).toEqual([]);
      expect(content.sqlPackages).toEqual([]);
      expect(content.protoDescriptors).toEqual([]);
    });

    test('skips disabled servers', async () => {
      const manifest = {
        name: 'Test',
        namespace: 'test',
        features: [{name: 'macros'}],
        modules: [{id: 'default', name: 'Default'}],
      };
      mockFetch.mockImplementation(() => mockJsonResponse(manifest));

      const content = await loadServers([testExtServer({enabled: false})]);

      expect(mockFetch).not.toHaveBeenCalled();
      expect(content.macros).toEqual([]);
    });

    test('loads extensions for each enabled module', async () => {
      const manifest = {
        name: 'Test Server',
        namespace: 'test',
        features: [
          {name: 'macros'},
          {name: 'sql_modules'},
          {name: 'proto_descriptors'},
        ],
        modules: [
          {id: 'default', name: 'Default'},
          {id: 'android', name: 'Android'},
        ],
      };

      mockFetch.mockImplementation((url: string) => {
        if (url.endsWith('/manifest')) {
          return mockJsonResponse(manifest);
        }
        if (url.includes('/macros')) {
          return mockJsonResponse({
            macros: [{id: 'test.macro1', name: 'Test Macro', run: []}],
          });
        }
        if (url.includes('/sql_modules')) {
          return mockJsonResponse({
            sql_modules: [{name: 'test.module', sql: 'SELECT 1'}],
          });
        }
        if (url.includes('/proto_descriptors')) {
          return mockJsonResponse({
            proto_descriptors: ['base64descriptor'],
          });
        }
        return mockErrorResponse(404);
      });

      const content = await loadServers([testExtServer()]);

      expect(content.macros.map((m) => m.id)).toEqual(['test.macro1']);
      expect(content.sqlPackages).toHaveLength(1);
      expect(content.protoDescriptors).toEqual(['base64descriptor']);
    });

    test('loads macros when feature is supported', async () => {
      const manifest = {
        name: 'Test',
        namespace: 'myext',
        features: [{name: 'macros'}],
        modules: [{id: 'default', name: 'Default'}],
      };
      // Macro IDs must start with namespace
      const macros = [{id: 'myext.macro1', name: 'My Macro', run: []}];

      mockFetch.mockImplementation((url: string) => {
        if (url.endsWith('/manifest')) {
          return mockJsonResponse(manifest);
        }
        if (url.includes('/macros')) {
          return mockJsonResponse({macros});
        }
        return mockErrorResponse(404);
      });

      const {macros: macrosResult} = await loadServers([testExtServer()]);
      expect(macrosResult).toEqual(macros.map((m) => ({...m, source: 'Test'})));
    });

    test('returns empty array when feature is not supported', async () => {
      const manifest = {
        name: 'Test',
        namespace: 'test',
        features: [], // No features supported
        modules: [{id: 'default', name: 'Default'}],
      };

      mockFetch.mockImplementation((url: string) => {
        if (url.endsWith('/manifest')) {
          return mockJsonResponse(manifest);
        }
        return mockErrorResponse(404);
      });

      const {
        macros,
        sqlPackages,
        protoDescriptors: protos,
      } = await loadServers([testExtServer()]);

      expect(macros).toEqual([]);
      expect(sqlPackages).toEqual([]);
      expect(protos).toEqual([]);
    });

    test('returns empty array when module not found', async () => {
      const manifest = {
        name: 'Test',
        namespace: 'test',
        features: [{name: 'macros'}],
        modules: [{id: 'other', name: 'Other'}], // 'default' is not available
      };

      mockFetch.mockImplementation((url: string) => {
        if (url.endsWith('/manifest')) {
          return mockJsonResponse(manifest);
        }
        return mockErrorResponse(404);
      });

      const {macros} = await loadServers([
        testExtServer(), // Requesting 'default' module which doesn't exist
      ]);

      expect(macros).toEqual([]);
    });

    test('handles fetch failures gracefully', async () => {
      mockFetch.mockImplementation(() => mockErrorResponse(500));

      const {
        macros,
        sqlPackages,
        protoDescriptors: protos,
      } = await loadServers([testExtServer()]);

      expect(macros).toEqual([]);
      expect(sqlPackages).toEqual([]);
      expect(protos).toEqual([]);
    });

    test('coalesces multiple modules from same server', async () => {
      const manifest = {
        name: 'Test',
        namespace: 'test',
        features: [{name: 'macros'}],
        modules: [
          {id: 'default', name: 'Default'},
          {id: 'android', name: 'Android'},
        ],
      };

      mockFetch.mockImplementation((url: string) => {
        if (url.endsWith('/manifest')) {
          return mockJsonResponse(manifest);
        }
        if (url.includes('/default/macros')) {
          return mockJsonResponse({
            macros: [{id: 'test.default1', name: 'Default Macro', run: []}],
          });
        }
        if (url.includes('/android/macros')) {
          return mockJsonResponse({
            macros: [{id: 'test.android1', name: 'Android Macro', run: []}],
          });
        }
        return mockErrorResponse(404);
      });

      const {macros} = await loadServers([
        testExtServer({enabledModules: ['default', 'android']}),
      ]);
      expect(macros.map((m) => m.id).sort()).toEqual([
        'test.android1',
        'test.default1',
      ]);
      expect(macros.find((m) => m.id === 'test.default1')?.source).toBe('Test');
      expect(macros.find((m) => m.id === 'test.android1')?.source).toBe(
        'Test: Android',
      );
    });

    test('merges sql_modules from multiple modules into one package', async () => {
      // Regression test: prior to coalescing, each module on the same server
      // produced a SqlPackage keyed by the server's namespace. The backend
      // (registerSqlPackages with allow_override=true) silently overwrote
      // earlier registrations, so only the last module's modules survived.
      const manifest = {
        name: 'Test',
        namespace: 'test',
        features: [{name: 'sql_modules'}],
        modules: [
          {id: 'default', name: 'Default'},
          {id: 'android', name: 'Android'},
        ],
      };

      mockFetch.mockImplementation((url: string) => {
        if (url.endsWith('/manifest')) {
          return mockJsonResponse(manifest);
        }
        if (url.includes('/default/sql_modules')) {
          return mockJsonResponse({
            sql_modules: [{name: 'test.default_helpers', sql: 'SELECT 1'}],
          });
        }
        if (url.includes('/android/sql_modules')) {
          return mockJsonResponse({
            sql_modules: [{name: 'test.android_helpers', sql: 'SELECT 2'}],
          });
        }
        return mockErrorResponse(404);
      });

      const {sqlPackages} = await loadServers([
        testExtServer({enabledModules: ['default', 'android']}),
      ]);
      expect(sqlPackages).toHaveLength(1);
      expect(sqlPackages[0]?.name).toBe('test');
      expect(sqlPackages[0]?.modules.map((m) => m.name).sort()).toEqual([
        'test.android_helpers',
        'test.default_helpers',
      ]);
    });

    test('loads sql packages with correct structure', async () => {
      const manifest = {
        name: 'Test',
        namespace: 'myext',
        features: [{name: 'sql_modules'}],
        modules: [{id: 'default', name: 'Default'}],
      };

      mockFetch.mockImplementation((url: string) => {
        if (url.endsWith('/manifest')) {
          return mockJsonResponse(manifest);
        }
        if (url.includes('/sql_modules')) {
          return mockJsonResponse({
            sql_modules: [
              {name: 'myext.helpers', sql: 'CREATE TABLE t(x INT)'},
              {name: 'myext.utils', sql: 'SELECT 1'},
            ],
          });
        }
        return mockErrorResponse(404);
      });

      const {sqlPackages} = await loadServers([testExtServer()]);
      expect(sqlPackages).toHaveLength(1);
      expect(sqlPackages[0]?.name).toBe('myext');
      expect(sqlPackages[0]?.modules).toHaveLength(2);
    });

    test('rejects macros with invalid namespace prefix', async () => {
      const manifest = {
        name: 'Test',
        namespace: 'myext',
        features: [{name: 'macros'}],
        modules: [{id: 'default', name: 'Default'}],
      };

      mockFetch.mockImplementation((url: string) => {
        if (url.endsWith('/manifest')) {
          return mockJsonResponse(manifest);
        }
        if (url.includes('/macros')) {
          // Macro ID doesn't start with namespace
          return mockJsonResponse({
            macros: [{id: 'wrong.macro1', name: 'Bad Macro', run: []}],
          });
        }
        return mockErrorResponse(404);
      });

      // Should return empty array due to validation failure
      const {macros} = await loadServers([testExtServer()]);
      expect(macros).toEqual([]);
    });

    test('rejects sql modules with invalid namespace prefix', async () => {
      const manifest = {
        name: 'Test',
        namespace: 'myext',
        features: [{name: 'sql_modules'}],
        modules: [{id: 'default', name: 'Default'}],
      };

      mockFetch.mockImplementation((url: string) => {
        if (url.endsWith('/manifest')) {
          return mockJsonResponse(manifest);
        }
        if (url.includes('/sql_modules')) {
          // SQL module name doesn't start with namespace
          return mockJsonResponse({
            sql_modules: [{name: 'wrong.module', sql: 'SELECT 1'}],
          });
        }
        return mockErrorResponse(404);
      });

      // Should return empty array due to validation failure
      const {sqlPackages} = await loadServers([testExtServer()]);
      expect(sqlPackages).toEqual([]);
    });
  });

  describe('skills', () => {
    const manifest = {
      name: 'Acme',
      namespace: 'com.acme',
      features: [{name: 'skills'}],
      modules: [
        {id: 'default', name: 'Default'},
        {id: 'gpu', name: 'GPU'},
      ],
    };
    const skillIndex = (name: string, replaces?: string) => ({
      skills: [
        {
          name,
          description: `The ${name} skill.`,
          files: [
            {path: 'SKILL.md', bytes: 20},
            {path: 'workflows/x.md', bytes: 5},
          ],
          ...(replaces === undefined ? {} : {replaces}),
        },
      ],
    });

    function serveSkills(replaces?: string) {
      const requested: string[] = [];
      mockFetch.mockImplementation((url: string) => {
        requested.push(url);
        if (url.endsWith('/manifest')) return mockJsonResponse(manifest);
        if (url.endsWith('/modules/default/skills')) {
          return mockJsonResponse(skillIndex('perfetto', replaces));
        }
        if (url.endsWith('/modules/gpu/skills')) {
          return mockJsonResponse(skillIndex('gpu-extra'));
        }
        if (url.includes('/skill_files/')) {
          return Promise.resolve({
            ok: true,
            status: 200,
            text: async () => `text of ${url}`,
          } as Response);
        }
        return mockErrorResponse(404);
      });
      return requested;
    }

    const NO_BUILTIN: SkillSource = {
      id: 'builtin',
      loadIndex: async () => ({skills: []}),
      fetchFile: async () => '',
    };
    const BUILTIN_PERFETTO: SkillSource = {
      id: 'builtin',
      loadIndex: async () => skillIndex('perfetto'),
      fetchFile: async () => 'builtin text',
    };

    // A skill manager with `builtin` and the skill sources of `servers`.
    function skillsOf(servers: ExtensionServer[], builtin = NO_BUILTIN) {
      const skills = new SkillManagerImpl(builtin);
      skills.addSources(loadServers(servers).then((c) => c.skillSources));
      return skills;
    }

    test('lists server skills under the namespace, files on demand', async () => {
      const requested = serveSkills();
      const skills = skillsOf([
        testExtServer({enabledModules: ['default', 'gpu']}),
      ]);

      const list = await skills.list();
      expect(list.map((s) => s.name)).toEqual([
        'com.acme/gpu-extra',
        'com.acme/perfetto',
      ]);
      expect(requested.some((u) => u.includes('/skill_files/'))).toBe(false);

      const text = await skills.readFile(
        'com.acme/gpu-extra',
        '$SKILL_ROOT/workflows/x.md',
      );
      expect(text).toBe(
        'text of https://server.com/modules/gpu/skill_files/gpu-extra/workflows/x.md',
      );
    });

    test('the embedder-managed server can replace a builtin skill', async () => {
      serveSkills('perfetto');
      const skills = skillsOf(
        [{...testExtServer(), origin: 'embedder_managed'}],
        BUILTIN_PERFETTO,
      );
      const list = await skills.list();
      expect(list.map((s) => s.name)).toEqual(['perfetto']);
      expect(await skills.readFile('perfetto', 'SKILL.md')).toBe(
        'text of https://server.com/modules/default/skill_files/perfetto/SKILL.md',
      );
    });

    test('a user-added entry at the embedder location can replace', async () => {
      serveSkills('perfetto');
      let saved: ExtensionServer[] = [testExtServer()];
      const setting = {
        get: () => saved,
        set: (v: ExtensionServer[]) => {
          saved = v;
        },
      } as unknown as Setting<ExtensionServer[]>;
      vi.spyOn(console, 'warn').mockImplementation(() => {});

      const server = findEmbedderServer(setting, {
        type: 'https',
        url: 'https://server.com',
        auth: {type: 'none'},
      });
      expect(server?.origin).toBe('embedder_managed');
      expect(saved.map((s) => s.origin)).toEqual(['embedder_managed']);

      const skills = skillsOf([server!], BUILTIN_PERFETTO);
      const list = await skills.list();
      expect(list.map((s) => s.name)).toEqual(['perfetto']);
      expect(await skills.readFile('perfetto', 'SKILL.md')).toBe(
        'text of https://server.com/modules/default/skill_files/perfetto/SKILL.md',
      );
    });

    test('no skills when the feature is not declared', async () => {
      mockFetch.mockImplementation((url: string) =>
        url.endsWith('/manifest')
          ? mockJsonResponse({...manifest, features: []})
          : mockErrorResponse(404),
      );
      expect(await skillsOf([testExtServer()]).list()).toEqual([]);
    });

    test('a failed skill index is reported with the other errors', async () => {
      mockFetch.mockImplementation((url: string) =>
        url.endsWith('/manifest')
          ? mockJsonResponse(manifest)
          : mockErrorResponse(404),
      );
      const content = await loadServers([testExtServer()]);
      const errors = content.results.flatMap((r) => (r.ok ? [] : [r.error]));
      expect(errors).toEqual([
        'Fetch failed: https://server.com/modules/default/skills returned 404',
      ]);
    });

    test('no skill source when the manifest fails', async () => {
      mockFetch.mockImplementation(() => mockErrorResponse(404));
      const content = await loadServers([testExtServer()]);
      expect(content.skillSources).toEqual([]);
    });
  });

  describe('buildFetchRequest', () => {
    test('builds GitHub API URL with PAT auth header', () => {
      const server: UserInput = {
        type: 'github',
        repo: 'owner/repo',
        ref: 'main',
        path: '/',
        auth: {type: 'github_pat', pat: 'ghp_test123'},
      };
      const req = buildFetchRequest(server, 'manifest');
      expect(req.url).toBe(
        'https://api.github.com/repos/owner/repo/contents/manifest?ref=main',
      );
      expect(
        (req.init.headers as Record<string, string>)['Authorization'],
      ).toBe('token ghp_test123');
    });

    test('builds raw.githubusercontent.com URL without auth', () => {
      const server: UserInput = {
        type: 'github',
        repo: 'owner/repo',
        ref: 'v2',
        path: '/extensions',
        auth: {type: 'none'},
      };
      const req = buildFetchRequest(server, 'manifest');
      expect(req.url).toBe(
        'https://raw.githubusercontent.com/owner/repo/v2/extensions/manifest',
      );
    });

    test('strips trailing slash from HTTPS URL', () => {
      const server: UserInput = {
        type: 'https',
        url: 'https://example.com/ext/',
        auth: {type: 'none'},
      };
      const req = buildFetchRequest(server, 'manifest');
      expect(req.url).toBe('https://example.com/ext/manifest');
    });
  });
});
