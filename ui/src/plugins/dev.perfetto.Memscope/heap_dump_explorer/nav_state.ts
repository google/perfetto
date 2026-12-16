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

import {assertUnreachable} from '../../../base/assert';

export type NavState =
  | {view: 'overview'; params: Record<string, never>}
  | {view: 'classes'; params: {rootClass?: string}}
  | {view: 'dominators'; params: Record<string, never>}
  | {view: 'objects'; params: {cls?: string}}
  | {view: 'object'; params: {id: number}}
  | {view: 'bitmaps'; params: {filterKey?: string; dim?: string}}
  | {view: 'strings'; params: {q?: string}}
  | {view: 'arrays'; params: {arrayHash?: string}}
  | {
      view: 'flamegraph-objects';
      params: {pathHashes: string; isDominator?: boolean};
    }
  | {view: 'flamegraph'; params: Record<string, never>}
  | {view: 'callstack'; params: Record<string, never>};

export type NavView = NavState['view'];
export type DefaultNavView = 'overview' | 'flamegraph';

export type HeapDynamicTab =
  | {readonly kind: 'object'; readonly id: number}
  | {
      readonly kind: 'flamegraph-objects';
      readonly pathHashes: string;
      readonly isDominator: boolean;
    };

export const HEAP_SUBROUTES = {
  overview: 'overview',
  flamegraph: 'flamegraph',
  classes: 'classes',
  objects: 'objects',
  dominators: 'dominators',
  bitmaps: 'bitmaps',
  strings: 'strings',
  arrays: 'arrays',
  callstack: 'callstack',
  object: 'object/:id',
  flamegraphObjects: 'flamegraph_objects/:dom/:hashes',
} as const;

const MAX_SAFE_INT_BIGINT = BigInt(Number.MAX_SAFE_INTEGER);
const INT64_MIN = -(1n << 63n);
const INT64_MAX = (1n << 63n) - 1n;

// Parses a signed 64-bit decimal integer (SQLite INT64), returning undefined
// for non-numeric or out-of-range strings.
export function parseInt64(raw: string | undefined): bigint | undefined {
  if (raw === undefined || !/^-?\d+$/.test(raw)) return undefined;
  const v = BigInt(raw);
  if (v < INT64_MIN || v > INT64_MAX) return undefined;
  return v;
}

// Parses a hex (`0x...`) or decimal non-negative safe integer object ID,
// returning undefined for invalid or out-of-range strings.
export function parseHexOrDecId(raw: string | undefined): number | undefined {
  if (raw === undefined || raw === '') return undefined;
  let parsed: bigint;
  if (raw.startsWith('0x') || raw.startsWith('0X')) {
    const hex = raw.slice(2);
    if (!/^[0-9a-fA-F]+$/.test(hex)) return undefined;
    parsed = BigInt(`0x${hex}`);
  } else {
    if (!/^\d+$/.test(raw)) return undefined;
    parsed = BigInt(raw);
  }
  if (parsed < 0n || parsed > MAX_SAFE_INT_BIGINT) return undefined;
  return Number(parsed);
}

// Parses a `'0'` / `'1'` dominator route flag, returning undefined for any
// other value.
export function parseDominatorFlag(
  raw: string | undefined,
): boolean | undefined {
  if (raw === '1') return true;
  if (raw === '0') return false;
  return undefined;
}

// Parses a comma-separated list of signed 64-bit path hashes (as emitted by
// path_hash_stable). Returns undefined if empty or if any entry is invalid.
export function parsePathHashes(
  raw: string | undefined,
): ReadonlyArray<bigint> | undefined {
  if (raw === undefined || raw.trim() === '') return undefined;
  const out: bigint[] = [];
  for (const part of raw.split(',')) {
    const parsed = parseInt64(part.trim());
    if (parsed === undefined) return undefined;
    out.push(parsed);
  }
  return out.length > 0 ? out : undefined;
}

// Validates and normalizes a comma-separated list of int64 path hashes into
// canonical `h1,h2,...` form, or returns undefined if invalid.
export function normalizePathHashes(
  raw: string | undefined,
): string | undefined {
  const parsed = parsePathHashes(raw);
  return parsed !== undefined
    ? parsed.map((h) => h.toString()).join(',')
    : undefined;
}

// Formats `;k=v` matrix parameters onto a path segment. Matrix parameters live
// inside URL.pathname, so Perfetto's Router (which strips unknown `?` query
// args) preserves them verbatim across navigation, reloads, and back/forward.
function formatMatrixParams(
  entries: ReadonlyArray<readonly [string, string | undefined]>,
): string {
  let out = '';
  for (const [key, value] of entries) {
    if (value !== undefined && value !== '') {
      out += `;${key}=${encodeURIComponent(value)}`;
    }
  }
  return out;
}

// Strips `;key=...` matrix params from every path segment in a `#!...` hash,
// preserving any `?` route args or trailing `#` fragment.
export function stripMatrixParamFromHash(hash: string, key: string): string {
  const prefix = hash.startsWith('#!') ? '#!' : '';
  const body = hash.slice(prefix.length);
  const suffixIdx = body.search(/[?#]/);
  const pathPart = suffixIdx === -1 ? body : body.slice(0, suffixIdx);
  const suffix = suffixIdx === -1 ? '' : body.slice(suffixIdx);

  const cleanedPath = pathPart
    .split('/')
    .map((segment) => {
      if (!segment.includes(';')) return segment;
      const parts = segment.split(';');
      const kept: string[] = [parts[0] ?? ''];
      for (let i = 1; i < parts.length; i++) {
        const part = parts[i];
        if (part === undefined || part === '') continue;
        const eq = part.indexOf('=');
        const rawKey = eq === -1 ? part : part.slice(0, eq);
        let decodedKey = rawKey;
        try {
          decodedKey = decodeURIComponent(rawKey);
        } catch {
          // Leave malformed keys intact rather than throwing.
        }
        if (decodedKey !== key) {
          kept.push(part);
        }
      }
      return kept.join(';');
    })
    .join('/');

  return `${prefix}${cleanedPath}${suffix}`;
}

// Reads the first `;key=value` matrix parameter from a `#!...` hash.
export function readMatrixParamFromHash(
  hash: string,
  key: string,
): string | undefined {
  const body = hash.startsWith('#!') ? hash.slice(2) : hash;
  const suffixIdx = body.search(/[?#]/);
  const pathPart = suffixIdx === -1 ? body : body.slice(0, suffixIdx);
  for (const segment of pathPart.split('/')) {
    if (!segment.includes(';')) continue;
    const parts = segment.split(';');
    for (let i = 1; i < parts.length; i++) {
      const part = parts[i];
      if (!part) continue;
      const eq = part.indexOf('=');
      if (eq === -1) continue;
      try {
        if (decodeURIComponent(part.slice(0, eq)) === key) {
          return decodeURIComponent(part.slice(eq + 1));
        }
      } catch {
        // Ignore malformed segments.
      }
    }
  }
  return undefined;
}

// Sets or removes a `;key=value` matrix parameter on the last path segment of
// a `#!...` hash, preserving any `?` route args or trailing `#` fragment.
export function setMatrixParamInHash(
  hash: string,
  key: string,
  value: string | undefined,
): string {
  const stripped = stripMatrixParamFromHash(hash, key);
  if (value === undefined || value === '') return stripped;
  const prefix = stripped.startsWith('#!') ? '#!' : '';
  const body = stripped.slice(prefix.length);
  const suffixIdx = body.search(/[?#]/);
  const pathPart = suffixIdx === -1 ? body : body.slice(0, suffixIdx);
  const suffix = suffixIdx === -1 ? '' : body.slice(suffixIdx);
  return `${prefix}${pathPart};${encodeURIComponent(key)}=${encodeURIComponent(value)}${suffix}`;
}

// Updates a `;key=value` matrix param in window.location.hash in place via
// history.replaceState (no history entry or hashchange event) so filters stay
// bookmarkable and reload-safe without tripping Router's livelock guard.
export function replaceMatrixParam(
  key: string,
  value: string | undefined,
): void {
  if (typeof window === 'undefined') return;
  const currentHash = window.location.hash;
  const nextHash = setMatrixParamInHash(currentHash, key, value);
  if (nextHash !== currentHash) {
    window.history.replaceState(null, '', nextHash);
  }
}

// Reads a sticky matrix parameter from window.location.hash when active on a
// Memory Explorer route (where replaceMatrixParam updates the hash in place),
// falling back to Router's parsed query param otherwise.
export function readStickyParam(
  key: string,
  fallback?: string,
): string | undefined {
  if (
    typeof window === 'undefined' ||
    !window.location.hash.includes('memory/')
  ) {
    return fallback;
  }
  return readMatrixParamFromHash(window.location.hash, key);
}

export function stateToSubpage(state: NavState): string {
  switch (state.view) {
    case 'overview':
      return HEAP_SUBROUTES.overview;
    case 'classes':
      return (
        HEAP_SUBROUTES.classes +
        formatMatrixParams([['root', state.params.rootClass]])
      );
    case 'dominators':
      return HEAP_SUBROUTES.dominators;
    case 'objects':
      return (
        HEAP_SUBROUTES.objects +
        formatMatrixParams([['class', state.params.cls]])
      );
    case 'object':
      return `object/0x${state.params.id.toString(16)}`;
    case 'bitmaps':
      return (
        HEAP_SUBROUTES.bitmaps +
        formatMatrixParams([
          ['fk', state.params.filterKey],
          ['dim', state.params.dim],
        ])
      );
    case 'strings':
      return (
        HEAP_SUBROUTES.strings + formatMatrixParams([['q', state.params.q]])
      );
    case 'arrays':
      return (
        HEAP_SUBROUTES.arrays +
        formatMatrixParams([['ah', state.params.arrayHash]])
      );
    case 'flamegraph-objects': {
      const {pathHashes, isDominator} = state.params;
      const flag = isDominator ? '1' : '0';
      return `flamegraph_objects/${flag}/${encodeURIComponent(pathHashes)}`;
    }
    case 'flamegraph':
      return HEAP_SUBROUTES.flamegraph;
    case 'callstack':
      return HEAP_SUBROUTES.callstack;
    default:
      assertUnreachable(state);
  }
}
