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

import m from 'mithril';
import {Gate} from '../base/mithril_utils';

// Context handed to every route handler, redirect function, and layout: the
// resolved path being rendered, the matched pattern (undefined on fallback),
// URI-decoded `:param` values captured from the path, and URI-decoded inline
// `query` params when `paramsDelimiter` is set.
export interface RouterContext {
  readonly path: string;
  readonly pattern?: string;
  readonly params: Record<string, string>;
  readonly query: Record<string, string>;
}

export interface RouteMatch {
  readonly pattern: string;
  // Normalized path without leading/trailing slashes and stripped of inline
  // params (preserving percent-encoding in path segments).
  readonly cacheKey: string;
  readonly params: Record<string, string>;
  readonly query: Record<string, string>;
}

export type RouteHandler = (ctx: RouterContext) => m.Children;

// A declarative redirect entry in `Routes`. Never cached; when matched, Router
// resolves the target path (returning `undefined` from a function declines the
// redirect and falls through to `fallback`) and renders the resolved target in
// the same frame without mutating browser history.
export interface RouteRedirect {
  readonly redirect: string | ((ctx: RouterContext) => string | undefined);
}

export type RouteEntry = RouteHandler | RouteRedirect;

export type RouterLayout = (
  ctx: RouterContext,
  outlet: m.Children,
) => m.Children;

// A routing table: '/'-separated patterns (with `:name` capture segments)
// mapped to a handler that renders the matched page or a redirect entry.
// Entries are matched in declaration order (first match wins), so avoid
// integer-like patterns (e.g. '123') — object keys hoist those ahead of
// everything else.
export type Routes = Readonly<Record<string, RouteEntry>>;

export interface RouterAttrs {
  // The path to resolve, e.g. '/foo/bar/123'.
  readonly path: string;
  // Routing table matched in declaration order (first match wins).
  readonly routes: Routes;
  // Renders when no route matches; omit to render nothing.
  readonly fallback?: RouteHandler;
  // Optional delimiter for inline `k=v` parameters attached to path segments
  // (e.g. `';'` for matrix params like `objects;cls=Foo;k=v`). Stripped before
  // route matching and cache-key computation, and URI-decoded into `ctx.query`.
  readonly paramsDelimiter?: string;
  // Persistent layout wrapper rendered once around the routed outlet (outside
  // any cached Gates), receiving the matched context (with `pattern` undefined
  // on fallback).
  readonly layout?: RouterLayout;
  // When set, each handler pattern in `routes` owns one cache slot holding its
  // most recent concrete match (normalized without leading/trailing slashes and
  // sans inline params). After navigating to another route, that slot stays
  // mounted (hidden with display: none inside a Gate) without re-rendering
  // until it is matched again. Matching the same parameterized pattern with a
  // different concrete path replaces that slot's Gate (unmounting the previous
  // path), while different inline params on the same path share one Gate.
  // Removing a pattern from `routes` evicts its cached Gate. Redirect routes
  // and the fallback are never cached.
  readonly cached?: boolean;
}

interface CacheEntry {
  readonly cacheKey: string;
  readonly ctx: RouterContext;
  readonly children: m.Children;
}

const MAX_REDIRECT_HOPS = 8;

interface ResolvedRoute {
  readonly path: string;
  readonly matched: RouteMatch | undefined;
  readonly handler: RouteHandler | undefined;
}

function isRouteRedirect(entry: RouteEntry): entry is RouteRedirect {
  return typeof entry !== 'function';
}

function resolveRoute(
  initialPath: string,
  routes: Routes,
  paramsDelimiter?: string,
): ResolvedRoute {
  const patterns = Object.keys(routes);
  let currentPath = initialPath;

  for (let hop = 0; hop <= MAX_REDIRECT_HOPS; hop++) {
    const matched = matchRoute(currentPath, patterns, paramsDelimiter);
    if (matched === undefined) {
      return {
        path: currentPath,
        matched: undefined,
        handler: undefined,
      };
    }
    const entry = routes[matched.pattern];
    if (entry === undefined) {
      return {
        path: currentPath,
        matched: undefined,
        handler: undefined,
      };
    }
    if (!isRouteRedirect(entry)) {
      return {path: currentPath, matched, handler: entry};
    }
    if (hop === MAX_REDIRECT_HOPS) {
      return {
        path: currentPath,
        matched: undefined,
        handler: undefined,
      };
    }
    const ctx: RouterContext = {
      path: currentPath,
      pattern: matched.pattern,
      params: matched.params,
      query: matched.query,
    };
    const next =
      typeof entry.redirect === 'function'
        ? entry.redirect(ctx)
        : entry.redirect;
    if (next === undefined) {
      return {
        path: currentPath,
        matched: undefined,
        handler: undefined,
      };
    }
    currentPath = next;
  }

  return {
    path: currentPath,
    matched: undefined,
    handler: undefined,
  };
}

// Pure route matcher shared by Router and external callers that need to
// inspect a path against the same route table without rendering.
export function matchRoute(
  path: string,
  patterns: Iterable<string>,
  paramsDelimiter?: string,
): RouteMatch | undefined {
  const parsed = parseInputPath(path, paramsDelimiter);
  if (parsed === undefined) return undefined;
  const {segments, query} = parsed;
  for (const pattern of patterns) {
    const params = matchSegments(splitSegments(pattern), segments);
    if (params !== undefined) {
      return {
        pattern,
        cacheKey: segments.join('/'),
        params,
        query,
      };
    }
  }
  return undefined;
}

// A tiny router component. Routes are matched in order (first match wins)
// against '/'-separated segments; a `:name` segment captures its value into
// `params`. If no route matches (including when a segment or inline param
// contains malformed percent-encoding), `fallback` (if set) runs; otherwise
// nothing is rendered.
//
//   m(Router, {
//     path: '/object/123',
//     routes: {
//       'overview': () => m(OverviewView, {...}),
//       'object/:id': ({params: {id}}) => m(ObjectView, {id}),
//     },
//     fallback: () => m('div', 'Not found'),
//   });
//
// Only the matched handler is called, so a route only pays for its page when
// actually matched. In `cached` mode, previously matched routes also stay
// mounted (but hidden, and not re-rendered).
export function Router(): m.Component<RouterAttrs> {
  // Cached mode: one slot per handler pattern, holding its most recent concrete
  // match.
  const cache = new Map<string, CacheEntry>();
  let lastActive:
    {readonly pattern: string; readonly cacheKey: string} | undefined;

  return {
    view({attrs}) {
      const {path, routes, cached, fallback, paramsDelimiter, layout} = attrs;
      const resolved = resolveRoute(path, routes, paramsDelimiter);

      const {matched, handler: matchedHandler} = resolved;
      const ctx: RouterContext =
        matched !== undefined
          ? {
              path: resolved.path,
              pattern: matched.pattern,
              params: matched.params,
              query: matched.query,
            }
          : {path: resolved.path, params: {}, query: {}};

      const matchedChildren: m.Children =
        matchedHandler !== undefined ? matchedHandler(ctx) : null;

      if (!cached) {
        cache.clear();
        lastActive = undefined;
        const outlet =
          matched !== undefined ? matchedChildren : (fallback?.(ctx) ?? null);
        return layout !== undefined ? layout(ctx, outlet) : outlet;
      }

      // Drop cache slots for patterns removed from `routes` or replaced by a
      // redirect entry.
      for (const pattern of cache.keys()) {
        const entry = Object.hasOwn(routes, pattern)
          ? routes[pattern]
          : undefined;
        if (entry === undefined || isRouteRedirect(entry)) {
          cache.delete(pattern);
        }
      }

      // Re-render a hiding route once so its Gate receives fresh vnodes on the
      // open -> closed transition (letting onupdate hooks such as Popup react
      // to display: none without re-rendering already-hidden routes). Skip when
      // the same pattern is being replaced by a new concrete path (unmounting)
      // or the same concrete path moved between patterns (staying open).
      if (
        lastActive !== undefined &&
        lastActive.pattern !== matched?.pattern &&
        lastActive.cacheKey !== matched?.cacheKey
      ) {
        const closing = cache.get(lastActive.pattern);
        if (closing !== undefined) {
          const closingEntry = routes[lastActive.pattern];
          if (closingEntry !== undefined && !isRouteRedirect(closingEntry)) {
            cache.set(lastActive.pattern, {
              ...closing,
              children: closingEntry(closing.ctx),
            });
          }
        }
      }

      if (matched !== undefined) {
        // If this concrete path previously lived in another slot (e.g. promoted
        // from a catch-all pattern to a literal route), transfer ownership so
        // two slots never emit duplicate Gate keys.
        for (const [pattern, entry] of cache) {
          if (
            pattern !== matched.pattern &&
            entry.cacheKey === matched.cacheKey
          ) {
            cache.delete(pattern);
          }
        }
        cache.set(matched.pattern, {
          cacheKey: matched.cacheKey,
          ctx,
          children: matchedChildren,
        });
      }
      lastActive =
        matched !== undefined
          ? {pattern: matched.pattern, cacheKey: matched.cacheKey}
          : undefined;

      // Rendered in routes declaration order so switching routes never moves
      // existing DOM.
      const gates: m.Children[] = [];
      for (const pattern of Object.keys(routes)) {
        const entry = cache.get(pattern);
        if (entry === undefined) continue;
        gates.push(
          m(
            Gate,
            {key: entry.cacheKey, open: pattern === matched?.pattern},
            entry.children,
          ),
        );
      }

      const outlet: m.Children = [
        gates,
        matched === undefined && m.fragment({}, [fallback?.(ctx)]),
      ];
      return layout !== undefined ? layout(ctx, outlet) : outlet;
    },
  };
}

// Splits a path into non-empty segments, ignoring a leading and trailing '/'.
function splitSegments(path: string): string[] {
  return path.split('/').filter((segment) => segment.length > 0);
}

interface ParsedInputPath {
  readonly segments: string[];
  readonly query: Record<string, string>;
}

// Splits `path` into bare segments and, when `paramsDelimiter` is set, strips
// delimiter-separated `k=v` inline params from each segment and URI-decodes
// them into `query`. Returns undefined if any inline param has malformed
// percent-encoding.
function parseInputPath(
  path: string,
  paramsDelimiter?: string,
): ParsedInputPath | undefined {
  const rawSegments = splitSegments(path);
  const query: Record<string, string> = {};
  if (paramsDelimiter === undefined || paramsDelimiter === '') {
    return {segments: rawSegments, query};
  }

  const segments: string[] = [];
  for (const raw of rawSegments) {
    const parts = raw.split(paramsDelimiter);
    const bare = parts[0] ?? '';
    for (let i = 1; i < parts.length; i++) {
      const part = parts[i];
      if (part === undefined || part === '') continue;
      const eq = part.indexOf('=');
      if (eq === -1) {
        const key = safeDecode(part);
        if (key === undefined) return undefined;
        if (key !== '') query[key] = '';
      } else {
        const key = safeDecode(part.slice(0, eq));
        const value = safeDecode(part.slice(eq + 1));
        if (key === undefined || value === undefined) return undefined;
        if (key !== '') query[key] = value;
      }
    }
    if (bare !== '') {
      segments.push(bare);
    }
  }
  return {segments, query};
}

// Matches `pattern` segments against `input` segments. `:name` segments capture
// (decoded) into the returned params object; literal segments must be equal.
// Returns undefined on any mismatch, including a segment-count difference or a
// captured segment that cannot be URI-decoded.
function matchSegments(
  pattern: string[],
  input: string[],
): Record<string, string> | undefined {
  if (pattern.length !== input.length) return undefined;
  const params: Record<string, string> = {};
  for (const [i, p] of pattern.entries()) {
    const segment = input[i];
    if (segment === undefined) return undefined;
    if (p.startsWith(':')) {
      const value = safeDecode(segment);
      if (value === undefined) return undefined;
      params[p.slice(1)] = value;
    } else if (p !== segment) {
      return undefined;
    }
  }
  return params;
}

// decodeURIComponent throws a URIError on malformed input (e.g. '%E0%A4').
function safeDecode(segment: string): string | undefined {
  try {
    return decodeURIComponent(segment);
  } catch {
    return undefined;
  }
}
