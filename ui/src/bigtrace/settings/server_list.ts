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
import {endpointStorage, getBigtraceEndpoint} from './endpoint_storage';
import {
  endpointHost,
  endpointOrigin,
  endpointProblem,
  normalizeEndpoint,
  sameEndpoint,
} from './endpoint_url';

// Where a server of the picker comes from:
// - 'default': the page's default endpoint (<meta name="bigtrace-endpoint">);
// - 'page': a server the page offers besides the default, with
//   <meta name="bigtrace-server" content="https://..." data-name="A name">;
// - 'added': a server the user added;
// - 'unsaved': the endpoint in use when it is none of the above (e.g. from
//   `?server=`).
export type ServerKind = 'default' | 'page' | 'added' | 'unsaved';

export interface BigtraceServer {
  readonly name: string;
  readonly endpoint: string;
  readonly kind: ServerKind;
}

const addedServers = endpointStorage.register({
  id: 'bigtraceServers',
  name: 'BigTrace servers',
  description: 'The servers added to the server picker.',
  schema: z.array(z.object({name: z.string(), endpoint: z.string()})),
  defaultValue: [],
});

function endpointSetting() {
  return endpointStorage.get<string>('bigtraceEndpoint');
}

function pageServers(): BigtraceServer[] {
  const metas = document.querySelectorAll<HTMLMetaElement>(
    'meta[name="bigtrace-server"]',
  );
  return Array.from(metas, (meta) => {
    const endpoint = normalizeEndpoint(meta.content);
    const name = meta.dataset['name'] ?? endpointHost(endpoint);
    return {name, endpoint, kind: 'page' as const};
  }).filter((s) => endpointProblem(s.endpoint) === undefined);
}

// The servers the user can pick from, without duplicates: the page's, the
// added ones, and the one in use.
export function listServers(): BigtraceServer[] {
  const servers: BigtraceServer[] = [];
  const add = (s: BigtraceServer) => {
    if (s.endpoint === '') return;
    if (servers.some((x) => sameEndpoint(x.endpoint, s.endpoint))) return;
    servers.push(s);
  };
  const defaultEndpoint = endpointSetting()?.defaultValue ?? '';
  add({
    name: endpointHost(defaultEndpoint),
    endpoint: defaultEndpoint,
    kind: 'default',
  });
  pageServers().forEach(add);
  for (const s of addedServers.get()) add({...s, kind: 'added'});
  const current = getBigtraceEndpoint();
  add({name: endpointHost(current), endpoint: current, kind: 'unsaved'});
  return servers;
}

export function activeServer(): BigtraceServer | undefined {
  const endpoint = getBigtraceEndpoint();
  return listServers().find((s) => sameEndpoint(s.endpoint, endpoint));
}

// The origins of the servers, for the page's Content-Security-Policy: the one
// in use, and the others so that the picker can tell whether they answer.
export function serverOrigins(): string[] {
  const origins = listServers().map((s) => endpointOrigin(s.endpoint));
  return Array.from(new Set(origins.filter((o) => o !== undefined)));
}

// Why a server at `endpoint` cannot be added to the picker, or undefined if
// it can.
export function serverProblem(endpoint: string): string | undefined {
  const problem = endpointProblem(endpoint);
  if (problem !== undefined) return problem;
  const existing = listServers().find(
    (s) => s.kind !== 'unsaved' && sameEndpoint(s.endpoint, endpoint),
  );
  return existing && `Already in the list as "${existing.name}".`;
}

// Adds a server to the picker, named after its host unless `name` is given.
// Throws with the reason if it can't be added.
export function addServer(name: string, endpoint: string): void {
  const problem = serverProblem(endpoint);
  if (problem !== undefined) throw new Error(problem);
  const normalized = normalizeEndpoint(endpoint);
  addedServers.set([
    ...addedServers.get(),
    {name: name.trim() || endpointHost(normalized), endpoint: normalized},
  ]);
}

export function removeServer(endpoint: string): void {
  addedServers.set(
    addedServers.get().filter((s) => !sameEndpoint(s.endpoint, endpoint)),
  );
}

// Makes `server` the one the app talks to. The endpoint is read when modules
// initialize, so the caller reloads the page afterwards.
export function selectServer(server: BigtraceServer): void {
  endpointSetting()?.set(server.endpoint);
}
