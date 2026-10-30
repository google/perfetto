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

import type {z} from 'zod';
import {fetchWithTimeout} from '../../base/http_utils';
import {
  type ExtensionServer,
  macrosSchema,
  type Manifest,
  manifestSchema,
  protoDescriptorsSchema,
  type UserInput,
  sqlModulesSchema,
} from './types';
import m from 'mithril';
import {showModal} from '../../widgets/modal';
import {Anchor} from '../../widgets/anchor';
import {CodeSnippet} from '../../widgets/code_snippet';
import {errResult, okResult, type Result} from '../../base/result';
import type {Macro} from '../../core/command_manager';
import type {SqlPackage} from '../../public/extra_sql_packages';
import type {Setting} from '../../public/settings';
import {
  type SkillIndex,
  skillIndexSchema,
  type SkillSource,
} from '../../core/skill_manager';
import {base64Encode, utf8Encode} from '../../base/string_utils';
import {joinPath, makeDisplayUrl, sameServerLocation} from './url_utils';

// =============================================================================
// Helpers
// =============================================================================

const FETCH_TIMEOUT_MS = 10000; // 10 seconds

// Cache name used by the client-side extension cache. Responses are stored
// here keyed by URL so that when the network is unreachable we can serve
// the last-known-good data.
const EXT_CACHE_NAME = 'extension-servers';

interface FetchRequest {
  url: string;
  init: RequestInit;
}

// Builds the final fetch URL and RequestInit from a server location and a
// resource path. All URL construction and auth-specific header/credential
// additions happen here. Exported for testing.
export function buildFetchRequest(
  server: UserInput,
  path: string,
): FetchRequest {
  if (server.type === 'github') {
    const fullPath = joinPath(server.path, path);
    if (server.auth.type === 'github_pat') {
      // Use the GitHub API for authenticated requests (supports private repos).
      const url =
        `https://api.github.com/repos/${server.repo}` +
        `/contents/${fullPath.split('/').map(encodeURIComponent).join('/')}` +
        `?ref=${encodeURIComponent(server.ref)}`;
      const headers: Record<string, string> = {
        Accept: 'application/vnd.github.raw+json',
        Authorization: `token ${server.auth.pat}`,
      };
      return {url, init: {method: 'GET', headers}};
    }
    // Use raw.githubusercontent.com for unauthenticated requests to avoid
    // GitHub API rate limits (403 errors).
    const encodedPath = fullPath.split('/').map(encodeURIComponent).join('/');
    const url =
      `https://raw.githubusercontent.com/${server.repo}` +
      `/${encodeURIComponent(server.ref)}/${encodedPath}`;
    return {url, init: {method: 'GET'}};
  }

  // HTTPS servers — normalize URL in case https:// is missing.
  let baseUrl = server.url.trim();
  if (!baseUrl.includes('://')) {
    baseUrl = `https://${baseUrl}`;
  }
  const url = `${baseUrl.replace(/\/+$/, '')}/${path}`;
  const headers: Record<string, string> = {};
  if (server.auth.type === 'https_basic') {
    const credentials = `${server.auth.username}:${server.auth.password}`;
    headers['Authorization'] = `Basic ${base64Encode(utf8Encode(credentials))}`;
  } else if (server.auth.type === 'https_apikey') {
    const {keyType, key} = server.auth;
    if (keyType === 'bearer') {
      headers['Authorization'] = `Bearer ${key}`;
    } else if (keyType === 'x_api_key') {
      headers['X-API-Key'] = key;
    } else {
      headers[server.auth.customHeaderName] = key;
    }
  } else if (server.auth.type === 'https_sso') {
    return {url, init: {method: 'GET', headers, credentials: 'include'}};
  }
  return {url, init: {method: 'GET', headers}};
}

const SSO_IFRAME_TIMEOUT_MS = 10000; // 10 seconds

// Refreshes SSO cookies by loading the server's base URL in a hidden iframe.
// The iframe follows any SSO redirects; once the onload fires, the browser
// should have fresh session cookies. Returns true on success, false on error
// or timeout.
function refreshSsoCookie(url: string): Promise<boolean> {
  return new Promise<boolean>((resolve) => {
    const iframe = document.createElement('iframe');
    iframe.style.display = 'none';
    iframe.src = url;
    const done = (ok: boolean) => {
      iframe.remove();
      resolve(ok);
    };
    const timer = setTimeout(() => done(false), SSO_IFRAME_TIMEOUT_MS);
    iframe.onload = () => {
      clearTimeout(timer);
      done(true);
    };
    iframe.onerror = () => {
      clearTimeout(timer);
      done(false);
    };
    document.body.appendChild(iframe);
  });
}

// Network-first fetch with client-side Cache API fallback.
// On success the response body is cached keyed by URL. On network failure
// or timeout, the last-known-good cached response is returned instead.
//
// HTTP errors (e.g. 403, 404) are intentionally NOT served from cache:
// they indicate a real server-side rejection and the caller needs to see
// them (e.g. the SSO 403-retry logic in fetchJson).
async function fetchWithCache(
  url: string,
  init: RequestInit,
): Promise<Response> {
  // Open the cache once; if the Cache API is unavailable (e.g. in tests)
  // we fall back to plain fetch with no caching.
  let cache: Cache | undefined;
  try {
    cache = await caches.open(EXT_CACHE_NAME);
  } catch {
    // Cache API unavailable — proceed without caching.
  }

  try {
    const response = await fetchWithTimeout(url, init, FETCH_TIMEOUT_MS);
    if (response.ok) {
      // Cache successful responses for offline use.
      await cache?.put(url, response.clone());
    } else {
      // Invalidate on HTTP errors (e.g. 403 revoked access, 404 deleted
      // resource). The caller still sees the error so it can react
      // (e.g. SSO 403-retry in fetchJson).
      await cache?.delete(url);
    }
    return response;
  } catch (networkErr) {
    // Network or timeout error — serve from cache if available.
    const cached = await cache?.match(url);
    if (cached) return cached;
    throw networkErr;
  }
}

// Fetches one resource with the server's auth. For SSO auth a 403 may mean
// the cookie expired: refresh it via an iframe and retry exactly once.
async function fetchResource(
  server: UserInput,
  path: string,
): Promise<Result<{url: string; response: Response}>> {
  const req = buildFetchRequest(server, path);
  let response: Response;
  try {
    response = await fetchWithCache(req.url, req.init);
  } catch (e) {
    return errResult(`Failed to fetch ${req.url}: ${e}`);
  }

  // For SSO auth, a 403 may mean the cookie expired. Try refreshing via
  // an iframe and retry exactly once.
  if (
    response.status === 403 &&
    server.type === 'https' &&
    server.auth.type === 'https_sso'
  ) {
    let baseUrl = server.url.trim();
    if (!baseUrl.includes('://')) {
      baseUrl = `https://${baseUrl}`;
    }
    const refreshed = await refreshSsoCookie(baseUrl.replace(/\/+$/, ''));
    if (refreshed) {
      try {
        response = await fetchWithCache(req.url, req.init);
      } catch (e) {
        return errResult(`Failed to fetch ${req.url} after SSO refresh: ${e}`);
      }
    }
  }

  if (!response.ok) {
    return errResult(`Fetch failed: ${req.url} returned ${response.status}`);
  }
  return okResult({url: req.url, response});
}

async function fetchJson<T extends z.ZodTypeAny>(
  server: UserInput,
  path: string,
  schema: T,
): Promise<Result<z.infer<T>>> {
  const fetched = await fetchResource(server, path);
  if (!fetched.ok) return errResult(fetched.error);
  const {url, response} = fetched.value;
  let json: unknown;
  try {
    json = await response.json();
  } catch (e) {
    return errResult(`Failed to parse JSON from ${url}: ${e}`);
  }
  const result = schema.safeParse(json);
  if (!result.success) {
    return errResult(`Invalid response from ${url}: ${result.error.message}`);
  }
  return okResult(result.data);
}

// Returns the human-readable source label for a module. Used as the command
// palette chip text. Format: "Server Name" for default, "Server: Module" for
// non-default modules.
function sourceLabel(
  manifest: Result<Manifest>,
  modId: string,
): string | undefined {
  if (!manifest.ok) return undefined;
  if (modId === 'default') return manifest.value.name;
  const entry = manifest.value.modules.find((m) => m.id === modId);
  return `${manifest.value.name}: ${entry?.name ?? modId}`;
}

// =============================================================================
// Loading
// =============================================================================

export async function loadManifest(
  server: UserInput,
): Promise<Result<Manifest>> {
  return fetchJson(server, 'manifest', manifestSchema);
}

function modulePath(module: string, manifest: Manifest): string | undefined {
  const entry = manifest.modules.find((m) => m.id === module);
  if (entry === undefined) return undefined;
  return `modules/${module}`;
}

async function loadMacros(
  manifestResult: Result<Manifest>,
  server: UserInput,
  module: string,
) {
  if (!manifestResult.ok) {
    return errResult(manifestResult.error);
  }
  const manifest = manifestResult.value;
  const modPath = modulePath(module, manifest);
  if (modPath === undefined) {
    return errResult(`Module '${module}' not found on server`);
  }
  // Check if macros are supported.
  if (!manifest.features.find((f) => f.name === 'macros')) {
    // Not supported, return empty list.
    return okResult([]);
  }
  const wrapper = await fetchJson(server, `${modPath}/macros`, macrosSchema);
  if (!wrapper.ok) {
    return errResult(wrapper.error);
  }
  // Validate that all macro IDs start with the namespace
  for (const macro of wrapper.value.macros) {
    // TODO(lalitm): remove this once Google3 is properly migrated.
    const isLegacy = macro.id.startsWith('dev.perfetto.UserMacro.');
    if (!macro.id.startsWith(manifest.namespace + '.') && !isLegacy) {
      return errResult(
        `Macro ID '${macro.id}' must start with namespace '${manifest.namespace}.'`,
      );
    }
  }
  return okResult(wrapper.value.macros);
}

async function loadSkillIndex(
  manifestResult: Result<Manifest>,
  server: UserInput,
  module: string,
): Promise<Result<SkillIndex['skills']>> {
  if (!manifestResult.ok) {
    return errResult(manifestResult.error);
  }
  const manifest = manifestResult.value;
  const modPath = modulePath(module, manifest);
  if (modPath === undefined) {
    return errResult(`Module '${module}' not found on server`);
  }
  if (!manifest.features.find((f) => f.name === 'skills')) {
    return okResult([]);
  }
  const index = await fetchJson(server, `${modPath}/skills`, skillIndexSchema);
  if (!index.ok) {
    return errResult(index.error);
  }
  return okResult(index.value.skills);
}

// Returns the saved entry at the embedder's location, if there is one. The UI
// build manages that server, so an entry that the user added there earlier
// becomes embedder-managed: only an embedder-managed server can replace a
// builtin skill.
export function findEmbedderServer(
  setting: Setting<ExtensionServer[]>,
  location: UserInput,
): ExtensionServer | undefined {
  const servers = setting.get();
  const existing = servers.find((s) => sameServerLocation(s, location));
  if (existing === undefined || existing.origin === 'embedder_managed') {
    return existing;
  }
  console.warn(
    `Extension server ${makeDisplayUrl(existing)} is now managed by the ` +
      'embedder',
  );
  const adopted: ExtensionServer = {...existing, origin: 'embedder_managed'};
  setting.set(servers.map((s) => (s === existing ? adopted : s)));
  return adopted;
}

// The skills of one server's enabled modules, as one skill source. Each file
// is fetched from modules/{id}/skill_files/{skill}/{path} when an agent reads
// it.
function createServerSkillSource(
  server: ExtensionServer,
  namespace: string,
  indexes: ReadonlyArray<{module: string; skills: SkillIndex['skills']}>,
): SkillSource {
  const moduleOfSkill = new Map<string, string>();
  const skills: SkillIndex['skills'] = [];
  for (const index of indexes) {
    for (const skill of index.skills) {
      if (moduleOfSkill.has(skill.name)) {
        console.warn(
          `Skills: ${makeDisplayUrl(server)} module ${index.module}: ` +
            `"${skill.name}" is a duplicate`,
        );
        continue;
      }
      moduleOfSkill.set(skill.name, index.module);
      skills.push(skill);
    }
  }
  return {
    id: makeDisplayUrl(server),
    embedderManaged: server.origin === 'embedder_managed',
    loadIndex: async () => ({namespace, skills}),
    async fetchFile(skill: string, path: string) {
      const mod = moduleOfSkill.get(skill);
      if (mod === undefined) throw new Error(`Unknown skill "${skill}"`);
      const fetched = await fetchResource(
        server,
        `modules/${mod}/skill_files/${skill}/${path}`,
      );
      if (!fetched.ok) throw new Error(fetched.error);
      return fetched.value.response.text();
    },
  };
}

async function loadSqlPackage(
  manifestResult: Result<Manifest>,
  server: UserInput,
  module: string,
) {
  if (!manifestResult.ok) {
    return errResult(manifestResult.error);
  }
  const manifest = manifestResult.value;
  const modPath = modulePath(module, manifest);
  if (modPath === undefined) {
    return errResult(`Module '${module}' not found on server`);
  }
  // Check if sql_modules are supported.
  if (!manifest.features.find((f) => f.name === 'sql_modules')) {
    // Not supported, return empty list.
    return okResult([]);
  }
  const wrapper = await fetchJson(
    server,
    `${modPath}/sql_modules`,
    sqlModulesSchema,
  );
  if (!wrapper.ok) {
    return errResult(wrapper.error);
  }
  for (const sqlModule of wrapper.value.sql_modules) {
    if (!sqlModule.name.startsWith(manifest.namespace + '.')) {
      return errResult(
        `SQL module name '${sqlModule.name}' must start with namespace '${manifest.namespace}.'`,
      );
    }
  }
  return okResult([
    {
      name: manifest.namespace,
      modules: wrapper.value.sql_modules,
    },
  ]);
}

async function loadProtoDescriptors(
  manifestResult: Result<Manifest>,
  server: UserInput,
  module: string,
) {
  if (!manifestResult.ok) {
    return errResult(manifestResult.error);
  }
  const manifest = manifestResult.value;
  const modPath = modulePath(module, manifest);
  if (modPath === undefined) {
    return errResult(`Module '${module}' not found on server`);
  }
  // Check if proto_descriptors are supported.
  if (!manifest.features.find((f) => f.name === 'proto_descriptors')) {
    // Not supported, return empty list.
    return okResult([]);
  }
  const wrapper = await fetchJson(
    server,
    `${modPath}/proto_descriptors`,
    protoDescriptorsSchema,
  );
  if (!wrapper.ok) {
    return errResult(wrapper.error);
  }
  return okResult(wrapper.value.proto_descriptors);
}

// =============================================================================
// Initialization
// =============================================================================

// Content loaded from one or more extension servers.
export interface ExtensionContent {
  readonly macros: ReadonlyArray<Macro & {source?: string}>;
  readonly sqlPackages: ReadonlyArray<SqlPackage>;
  readonly protoDescriptors: ReadonlyArray<string>;
  readonly skillSources: ReadonlyArray<SkillSource>;
  // Per-module load results, used to report errors.
  readonly results: ReadonlyArray<Result<unknown>>;
}

export const EMPTY_EXTENSION_CONTENT: ExtensionContent = {
  macros: [],
  sqlPackages: [],
  protoDescriptors: [],
  skillSources: [],
  results: [],
};

export function mergeExtensionContent(
  contents: ReadonlyArray<ExtensionContent>,
): ExtensionContent {
  return {
    macros: contents.flatMap((c) => c.macros),
    sqlPackages: contents.flatMap((c) => c.sqlPackages),
    protoDescriptors: contents.flatMap((c) => c.protoDescriptors),
    skillSources: contents.flatMap((c) => c.skillSources),
    results: contents.flatMap((c) => c.results),
  };
}

// Loads a single server's enabled modules given an already in-flight manifest
// promise. SQL modules are coalesced into a single package keyed by the
// server's namespace: the trace_processor backend stores packages by name, so
// one package per module would silently overwrite earlier registrations.
export async function loadServerFromManifest(
  server: ExtensionServer,
  manifestPromise: Promise<Result<Manifest>>,
): Promise<ExtensionContent> {
  const manifest = await manifestPromise;
  const mods = server.enabledModules;
  const [macroRs, sqlRs, descRs, skillRs] = await Promise.all([
    Promise.all(mods.map((mod) => loadMacros(manifest, server, mod))),
    Promise.all(mods.map((mod) => loadSqlPackage(manifest, server, mod))),
    Promise.all(mods.map((mod) => loadProtoDescriptors(manifest, server, mod))),
    Promise.all(mods.map((mod) => loadSkillIndex(manifest, server, mod))),
  ]);

  const macros = macroRs.flatMap((r, i) => {
    if (!r.ok) return [];
    const source = sourceLabel(manifest, mods[i]!);
    return r.value.map((macro) => ({...macro, source}));
  });
  const sqlModules = sqlRs.flatMap((r) =>
    r.ok ? r.value.flatMap((p) => p.modules) : [],
  );
  const sqlPackages =
    manifest.ok && sqlModules.length > 0
      ? [{name: manifest.value.namespace, modules: sqlModules}]
      : [];
  const protoDescriptors = descRs.flatMap((r) => (r.ok ? r.value : []));
  const skillIndexes = skillRs.flatMap((r, i) =>
    r.ok ? [{module: mods[i]!, skills: r.value}] : [],
  );
  const skillSources = manifest.ok
    ? [createServerSkillSource(server, manifest.value.namespace, skillIndexes)]
    : [];

  return {
    macros,
    sqlPackages,
    protoDescriptors,
    skillSources,
    results: [...macroRs, ...sqlRs, ...descRs, ...skillRs],
  };
}

// Fetches the manifests of the enabled servers and loads their content.
export async function loadServers(
  servers: ReadonlyArray<ExtensionServer>,
): Promise<ExtensionContent> {
  const contents = await Promise.all(
    servers
      .filter((server) => server.enabled)
      .map((server) => loadServerFromManifest(server, loadManifest(server))),
  );
  return mergeExtensionContent(contents);
}

// When all the extension loading promises complete, show a modal if there
// were any errors. Deduplicate errors since a manifest fetch failure
// propagates to all downstream loaders (macros, sql_modules, etc.).
export function showErrorsOnCompletion(
  results: ReadonlyArray<Result<unknown>>,
): void {
  const uniqueErrors = [
    ...new Set(results.filter((r) => !r.ok).map((r) => r.error)),
  ];
  if (uniqueErrors.length > 0) {
    const n = uniqueErrors.length;
    showModal({
      title: `${n} error${n === 1 ? '' : 's'} while querying extension servers`,
      content: m(
        'div',
        m(CodeSnippet, {
          text: uniqueErrors.map((e) => `• ${e}`).join('\n'),
          class: 'pf-ext-server-errors',
        }),
        m('p', [
          'For more information see the ',
          m(
            Anchor,
            {
              href: 'https://perfetto.dev/docs/visualization/extension-servers#troubleshooting',
              target: '_blank',
            },
            'extension servers documentation',
          ),
          '.',
        ]),
      ),
      buttons: [{text: 'OK', primary: true}],
    });
  }
}
