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

import './styles.scss';
import m from 'mithril';
import type {AppImpl} from '../../core/app_impl';
import type {PerfettoPlugin} from '../../public/plugin';
import type {RouteArgs} from '../../public/route_schema';
import {
  EMPTY_EXTENSION_CONTENT,
  type ExtensionContent,
  findEmbedderServer,
  loadManifest,
  loadServerFromManifest,
  loadServers,
  mergeExtensionContent,
  showErrorsOnCompletion,
} from './extension_server';
import {
  type ExtensionServer,
  type Manifest,
  type UserInput,
  extensionServerSchema,
  extensionServersSchema,
} from './types';
import type {Setting} from '../../public/settings';
import {Button} from '../../widgets/button';
import {EmptyState} from '../../widgets/empty_state';
import {showAddExtensionServerModal} from './add_extension_server_modal';
import {
  makeDisplayUrl,
  normalizeHttpsUrl,
  sameServerLocation,
  withoutServersAtUrls,
} from './url_utils';
import {copyToClipboard} from '../../base/clipboard';
import {Router} from '../../core/router';
import {
  base64Decode,
  base64Encode,
  utf8Decode,
  utf8Encode,
} from '../../base/string_utils';
import {errResult, type Result} from '../../base/result';
import {showModal} from '../../widgets/modal';

export default class ExtensionServersPlugin implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.ExtensionServers';

  static onActivate(ctx: AppImpl, args: RouteArgs) {
    // Register the extension servers setting
    const setting = ctx.settings.register<ExtensionServer[]>({
      id: 'dev.perfetto.ExtensionServers',
      name: 'Extension Servers',
      description:
        'Configure servers that provide additional macros, SQL modules, proto descriptors, and agent skills.',
      defaultValue: [],
      schema: extensionServersSchema,
      render: renderExtensionServersSettings,
    });

    // Drop entries left behind when the embedder's server moved to a new URL.
    const previousUrls = ctx.embedder.extensionServer?.previousUrls ?? [];
    const servers = setting.get();
    const kept = withoutServersAtUrls(servers, previousUrls);
    if (kept.length !== servers.length) {
      setting.set(kept);
    }

    // Kick off embedder extension server manifest fetch eagerly.
    const embedder = loadEmbedderExtServer(ctx);

    // This must run synchronously during onActivate (before
    // analytics.initialize()), so that analytics gets the answer in time.
    if (embedder) {
      ctx.setIsInternalUser(embedder.manifest.then((r) => r.ok));
    }

    const content = loadAllExtensionContent(setting, embedder).catch(
      (e): ExtensionContent => {
        console.error('ExtensionServers: failed to load servers', e);
        return {
          ...EMPTY_EXTENSION_CONTENT,
          results: [errResult(`Failed to load extension servers: ${e}`)],
        };
      },
    );

    // Register the content synchronously, so that a trace opened at page
    // start waits for the extension servers before its trace processor
    // starts.
    ctx.addMacros(content.then((c) => c.macros));
    ctx.addSqlPackages(content.then((c) => c.sqlPackages));
    ctx.addProtoDescriptors(content.then((c) => c.protoDescriptors));
    ctx.skills.addSources(content.then((c) => c.skillSources));
    content.then((c) => showErrorsOnCompletion(c.results));

    // The shared-server flow waits for the user to confirm a dialog, so it
    // must not delay the content that trace loading waits for. Servers are
    // loaded at page start, so a saved change applies after a reload.
    maybeAddExtServerFromUrl(setting, args)
      .then((saved) => {
        if (saved) showReloadToApplyModal();
      })
      .catch((e) => {
        console.error('ExtensionServers: failed to add shared server', e);
      });
  }
}

// Loads the content of the embedder server and of the configured servers.
async function loadAllExtensionContent(
  setting: Setting<ExtensionServer[]>,
  embedder?: {location: UserInput; manifest: Promise<Result<Manifest>>},
): Promise<ExtensionContent> {
  const nonEmbedderServers = setting
    .get()
    .filter((s) => !embedder || !sameServerLocation(s, embedder.location));
  const contents = await Promise.all([
    maybeAddEmbedderExtServer(setting, embedder),
    loadServers(nonEmbedderServers),
  ]);
  return mergeExtensionContent(contents);
}

function showReloadToApplyModal(): void {
  showModal({
    title: 'Reload to apply the extension server changes',
    content: m(
      'p',
      'Extension servers are loaded when the page starts. Reload the page ' +
        'to load the changed server.',
    ),
    buttons: [
      {
        text: 'Reload',
        primary: true,
        action: () => window.location.reload(),
      },
      {text: 'Later'},
    ],
  });
}

// Returns a copy of the server with secret fields (e.g. PAT) removed,
// suitable for sharing via URL.
function stripSecrets(server: ExtensionServer): ExtensionServer {
  if (server.auth.type === 'none') return server;
  return {...server, auth: {type: 'none'}};
}

// Shows the add-server modal and appends the result to the setting.
// |prefill| optionally pre-populates the modal (e.g. from a shared link).
async function addServer(
  setting: Setting<ExtensionServer[]>,
  prefill?: ExtensionServer,
): Promise<ExtensionServer | undefined> {
  const result = await showAddExtensionServerModal({prefill});
  if (result) {
    setting.set([...setting.get(), result]);
  }
  return result;
}

// Shows the edit-server modal for the server at |index| and persists changes.
// |override| optionally replaces the server shown in the modal (e.g. with
// merged modules from a shared link).
async function editServer(
  setting: Setting<ExtensionServer[]>,
  index: number,
  override?: ExtensionServer,
): Promise<ExtensionServer | undefined> {
  const existing = override ?? setting.get()[index];
  const result = await showAddExtensionServerModal({existingServer: existing});
  if (result) {
    const updated = [...setting.get()];
    updated[index] = result;
    setting.set(updated);
  }
  return result;
}

function authLabel(server: ExtensionServer): string | undefined {
  if (server.auth.type === 'github_pat') return ' | Auth: PAT';
  if (server.auth.type === 'https_basic') return ' | Auth: Basic';
  if (server.auth.type === 'https_apikey') return ' | Auth: API Key';
  if (server.auth.type === 'https_sso') return ' | Auth: SSO';
  return undefined;
}

export function renderExtensionServersSettings(
  setting: Setting<ExtensionServer[]>,
): m.Children {
  const servers = setting.get();
  const shareServer = (index: number) => {
    const server = servers[index]!;
    const stripped = stripSecrets(server);
    const json = JSON.stringify(stripped);
    const b64 = base64Encode(utf8Encode(json));
    const pluginId = ExtensionServersPlugin.id;
    const url = `${window.location.origin}#!/?${pluginId}:addServer=${encodeURIComponent(b64)}`;
    copyToClipboard(url);
  };
  const deleteServer = (index: number) => {
    const newServers = servers.filter((_, i) => i !== index);
    setting.set(newServers);
  };
  const toggleEnabled = (index: number) => {
    const newServers = [...servers];
    newServers[index] = {
      ...newServers[index]!,
      enabled: !newServers[index]!.enabled,
    };
    setting.set(newServers);
  };
  return m(
    '.pf-extension-servers-settings',
    servers.length === 0
      ? m(
          '.pf-extension-servers-settings__empty',
          m(
            EmptyState,
            {
              title: 'No extension servers configured',
              icon: 'dns',
            },
            m(Button, {
              label: 'Add Server',
              icon: 'add',
              onclick: () => addServer(setting),
            }),
          ),
        )
      : [
          m(
            '.pf-extension-servers-settings__header',
            m(Button, {
              label: 'Add Server',
              icon: 'add',
              onclick: () => addServer(setting),
            }),
          ),
          m(
            '.pf-extension-servers-settings__list',
            // Sort embedder-managed servers to the top, preserving relative order.
            [...servers.keys()]
              .sort((a, b) => {
                const aManaged =
                  servers[a]!.origin === 'embedder_managed' ? 0 : 1;
                const bManaged =
                  servers[b]!.origin === 'embedder_managed' ? 0 : 1;
                return aManaged - bManaged || a - b;
              })
              .map((idx) => {
                const server = servers[idx]!;
                return m(
                  '.pf-extension-servers-settings__item',
                  {key: idx},
                  m(
                    '.pf-extension-servers-settings__item-content',
                    m(
                      '.pf-extension-servers-settings__item-url',
                      makeDisplayUrl(server),
                    ),
                    m(
                      '.pf-extension-servers-settings__item-info',
                      `${server.enabledModules.length} module${server.enabledModules.length === 1 ? '' : 's'}`,
                      authLabel(server),
                      !server.enabled && ' (Disabled)',
                    ),
                  ),
                  m(
                    '.pf-extension-servers-settings__item-actions',
                    m(Button, {
                      icon: server.enabled ? 'toggle_on' : 'toggle_off',
                      title: server.enabled ? 'Disable' : 'Enable',
                      tooltip: server.enabled ? 'Disable' : 'Enable',
                      compact: true,
                      onclick: () => toggleEnabled(idx),
                    }),
                    m(Button, {
                      icon: 'edit',
                      title: 'Edit',
                      tooltip: 'Edit',
                      compact: true,
                      onclick: () => editServer(setting, idx),
                    }),
                    server.origin !== 'embedder_managed' &&
                      m(Button, {
                        icon: 'share',
                        title: 'Share',
                        tooltip: 'Copy shareable URL',
                        compact: true,
                        onclick: () => shareServer(idx),
                      }),
                    server.origin !== 'embedder_managed' &&
                      m(Button, {
                        icon: 'delete',
                        title: 'Delete',
                        tooltip: 'Delete',
                        compact: true,
                        onclick: () => deleteServer(idx),
                      }),
                  ),
                );
              }),
          ),
        ],
  );
}

// Builds the UserInput location and kicks off the manifest fetch for the
// embedder extension server. Returns undefined if no embedder server is
// configured.
function loadEmbedderExtServer(ctx: AppImpl) {
  const extServer = ctx.embedder.extensionServer;
  if (extServer === undefined) return undefined;
  const location: UserInput = {
    type: 'https',
    url: normalizeHttpsUrl(extServer.url),
    auth:
      extServer.authType === 'https_sso' ? {type: 'https_sso'} : {type: 'none'},
  };
  return {location, manifest: loadManifest(location)};
}

// If the embedder extension server isn't already in the user's saved settings,
// persist it and initialize it. If it is already there, just initialize it.
// The manifest is pre-loaded so the fetch is shared with internal user detection.
async function maybeAddEmbedderExtServer(
  setting: Setting<ExtensionServer[]>,
  embedder?: {location: UserInput; manifest: Promise<Result<Manifest>>},
): Promise<ExtensionContent> {
  if (!embedder) return EMPTY_EXTENSION_CONTENT;
  const {location} = embedder;
  const manifest = await embedder.manifest;
  if (!manifest.ok) return EMPTY_EXTENSION_CONTENT;

  // If already configured by the user, initialize the existing entry.
  const existing = findEmbedderServer(setting, location);
  if (existing) {
    return loadServerFromManifest(existing, Promise.resolve(manifest));
  }

  // Otherwise, persist a new server entry and initialize it.
  const hasDefault = manifest.value.modules.some((m) => m.id === 'default');
  const server: ExtensionServer = {
    ...location,
    enabledModules: hasDefault ? ['default'] : [],
    enabled: true,
    origin: 'embedder_managed',
  };
  setting.set([...setting.get(), server]);
  return loadServerFromManifest(server, Promise.resolve(manifest));
}

// Handles the "share extension server" flow. When a user clicks a shared URL
// like `#!/?dev.perfetto.ExtensionServers:addServer=<base64>`, this function:
//
// 1. Decodes the base64 payload into an ExtensionServer (with secrets stripped
//    by the sharer via stripSecrets()).
// 2. If a server with the same location already exists, opens the edit modal
//    with the shared link's enabled modules merged in, so the user can review.
// 3. Otherwise, opens the add-server modal pre-populated with the shared
//    server's fields (including enabledModules).
//
// In both cases the user must confirm before any changes are persisted.
// Returns true if the user saved a change.
async function maybeAddExtServerFromUrl(
  setting: Setting<ExtensionServer[]>,
  args: RouteArgs,
): Promise<boolean> {
  const encoded = args.addServer;
  if (typeof encoded !== 'string' || encoded === '') return false;

  let json: string;
  try {
    json = utf8Decode(base64Decode(encoded));
  } catch {
    console.warn('ExtensionServers: failed to base64-decode addServer arg');
    return false;
  }

  const parsed = extensionServerSchema.safeParse(JSON.parse(json));
  if (!parsed.success) {
    console.warn('ExtensionServers: invalid addServer payload', parsed.error);
    return false;
  }
  const prefill = parsed.data;

  const servers = setting.get();
  const dupIdx = servers.findIndex((s) => sameServerLocation(s, prefill));
  let saved: ExtensionServer | undefined;
  if (dupIdx !== -1) {
    // Server already configured — replace its enabled modules with those from
    // the shared link and open the edit modal so the user can review.
    saved = await editServer(setting, dupIdx, {
      ...servers[dupIdx]!,
      enabledModules: prefill.enabledModules,
    });
  } else {
    saved = await addServer(setting, prefill);
  }
  // Clean the URL regardless of whether the user saved or cancelled.
  Router.navigate('#!/');
  return saved !== undefined;
}
