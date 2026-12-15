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
import {Time} from '../../../base/time';
import {formatDuration} from '../../../components/time_utils';
import {EmptyState} from '../../../widgets/empty_state';
import {Icon} from '../../../widgets/icon';
import type {RouteHandler, RouterContext} from '../../../widgets/router';
import {
  DEFAULT_PAGE_CALLOUT_PARAM,
  memoryOverviewHref,
} from '../views/landing_page/memory_overview_route';
import type {
  SnapshotCluster,
  SnapshotSelection,
} from '../views/landing_page/snapshot_clusters';
import type {HeapLinks} from './components';
import {
  normalizePathHashes,
  parseDominatorFlag,
  parseHexOrDecId,
} from './nav_state';
import type {HeapDumpExplorerSession} from './session';
import type {HeapDump} from './types';
import {AllObjectsView} from './views/all_objects_view';
import {ArraysView} from './views/arrays_view';
import {BitmapGalleryView} from './views/bitmap_gallery_view';
import {CallstackView} from './views/callstack_view';
import {ClassesView} from './views/classes_view';
import {DominatorsView} from './views/dominators_view';
import {FlamegraphObjectsView} from './views/flamegraph_objects_view';
import {FlamegraphView} from './views/flamegraph_view';
import {ObjectView} from './views/object_view';
import {OverviewView} from './views/overview_view';
import {StringsView} from './views/strings_view';

export interface HeapViewsOpts {
  readonly session: HeapDumpExplorerSession;
  readonly upid: number;
  readonly snapSelection: SnapshotSelection;
  readonly activeCluster: SnapshotCluster;
  readonly baseCluster?: SnapshotCluster;
  // Optional banner rendered at the top of the Java Overview view.
  readonly overviewCallout?: m.Children;
  // Optional outer wrapper applied around every rendered HDE route (e.g.
  // Memscope's `main.pf-memscope-main.pf-memscope-main--fill`).
  readonly wrap?: (content: m.Children) => m.Children;
}

export interface HeapViews {
  readonly overview: RouteHandler;
  readonly flamegraph: RouteHandler;
  readonly classes: RouteHandler;
  readonly objects: RouteHandler;
  readonly dominators: RouteHandler;
  readonly bitmaps: RouteHandler;
  readonly strings: RouteHandler;
  readonly arrays: RouteHandler;
  readonly callstack: RouteHandler;
  readonly object: RouteHandler;
  readonly flamegraphObjects: RouteHandler;
  readonly objectFor: (objId: number) => RouteHandler;
  readonly flamegraphObjectsFor: (
    pathHashes: string,
    isDominator: boolean,
  ) => RouteHandler;
}

function makeHeapLinks(
  session: HeapDumpExplorerSession,
  upid: number,
  snapSelection: SnapshotSelection,
  activeDump: HeapDump,
): HeapLinks {
  return {
    href: (state) => memoryOverviewHref.java(upid, snapSelection, state),
    objectAttrs: (id, label) => ({
      href: memoryOverviewHref.javaObject(upid, snapSelection, id),
      onclick: (e: PointerEvent) => {
        if (
          e.metaKey ||
          e.ctrlKey ||
          e.shiftKey ||
          e.altKey ||
          e.button !== 0
        ) {
          return;
        }
        session.recordInstanceTab(upid, activeDump.ts, id, label);
      },
    }),
  };
}

function renderDumpContextBar(
  session: HeapDumpExplorerSession,
  activeCluster: SnapshotCluster,
  activeDump: HeapDump,
  baseCluster: SnapshotCluster | undefined,
  diffable: boolean,
): m.Children {
  const parts: string[] = [];
  if (activeDump.ts !== activeCluster.ts) {
    const dumpOffset = formatDuration(
      session.trace,
      Time.diff(activeDump.ts, session.trace.traceInfo.start),
    );
    const clusterOffset = formatDuration(
      session.trace,
      Time.diff(activeCluster.ts, session.trace.traceInfo.start),
    );
    parts.push(
      `Nearest Java dump @ ${dumpOffset} (snapshot #${activeCluster.id} is at ${clusterOffset}).`,
    );
  }
  if (baseCluster !== undefined && !diffable) {
    parts.push(
      `Java pages don't support diff mode yet — showing the main dump (snapshot #${activeCluster.id}) only.`,
    );
  } else if (
    baseCluster !== undefined &&
    baselineDumpFor(baseCluster, activeDump) === undefined
  ) {
    parts.push('The baseline snapshot has no other Java dump to compare with.');
  }
  if (parts.length === 0) {
    return m.fragment({key: 'dump-context-bar'}, []);
  }

  return m('.pf-hde-dump-selector', {key: 'dump-context-bar'}, [
    m(Icon, {icon: 'info'}),
    m('span.pf-hde-dump-selector__label', parts.join(' ')),
  ]);
}

// The Java dump of the baseline snapshot, unless it is `activeDump` itself.
function baselineDumpFor(
  baseCluster: SnapshotCluster | undefined,
  activeDump: HeapDump,
): HeapDump | undefined {
  const dump = baseCluster?.javaDump;
  return dump === undefined || dump.ts === activeDump.ts ? undefined : dump;
}

interface HeapViewRenderArgs {
  readonly ctx: RouterContext;
  readonly activeDump: HeapDump;
  readonly links: HeapLinks;
  readonly potentiallyMergedClasses: ReadonlySet<string>;
}

// Builds the route handlers for every Heap Dump Explorer view, bound to the
// active snapshot cluster's resolved Java dump.
export function createHeapViews(opts: HeapViewsOpts): HeapViews {
  const {
    session,
    upid,
    snapSelection,
    activeCluster,
    baseCluster,
    overviewCallout,
  } = opts;
  const wrap = opts.wrap ?? ((content: m.Children) => content);
  const {engine, trace} = session;
  const clearNavParam = (key: string) => session.clearNavParam(key);

  const renderEmpty = (title: string): m.Children =>
    wrap(
      m(
        '.pf-hde-page',
        m('.pf-hde-loading', m(EmptyState, {icon: 'memory', title})),
      ),
    );

  // `diffable` views show diff mode themselves instead of a note about it.
  const heapRoute = (
    renderView: (args: HeapViewRenderArgs) => m.Children,
    diffable = false,
  ): RouteHandler => {
    return (ctx) => {
      const activeDump = activeCluster.javaDump;
      if (activeDump === undefined) {
        return renderEmpty('No Java heap dumps for this process');
      }

      const links = makeHeapLinks(session, upid, snapSelection, activeDump);
      const potentiallyMergedClasses =
        session.getPotentiallyMergedClasses(activeDump);

      return wrap(
        m('.pf-hde-page', [
          renderDumpContextBar(
            session,
            activeCluster,
            activeDump,
            baseCluster,
            diffable,
          ),
          m(
            '.pf-hde-page__tabs',
            {key: `${activeDump.upid}:${activeDump.ts}`},
            renderView({
              ctx,
              activeDump,
              links,
              potentiallyMergedClasses,
            }),
          ),
        ]),
      );
    };
  };

  const renderFlamegraphObjects = (
    pathHashes: string | undefined,
    isDominator: boolean,
  ): RouteHandler =>
    heapRoute(({links, potentiallyMergedClasses}) =>
      m(FlamegraphObjectsView, {
        engine,
        links,
        potentiallyMergedClasses,
        pathHashes,
        isDominator,
        showBackToTimeline: true,
      }),
    );

  const renderObject = (objId: number): RouteHandler =>
    heapRoute(({activeDump, links, potentiallyMergedClasses}) =>
      m(ObjectView, {
        engine,
        activeDump,
        links,
        openFlamegraphPivotedAt: (pathHash, label, isDominator) =>
          session.openFlamegraphPivotedAt(
            activeDump.upid,
            snapSelection,
            pathHash,
            label,
            isDominator,
          ),
        params: {id: objId},
        potentiallyMergedClasses,
      }),
    );

  return {
    overview: heapRoute(({ctx, activeDump, links}) =>
      m(OverviewView, {
        engine,
        activeDump,
        hasFieldValues: session.hasFieldValues,
        links,
        callout:
          ctx.query[DEFAULT_PAGE_CALLOUT_PARAM] === '1'
            ? overviewCallout
            : undefined,
      }),
    ),

    flamegraph: heapRoute(
      ({activeDump}) =>
        m(FlamegraphView, {
          trace,
          upid: activeDump.upid,
          ts: activeDump.ts,
          baselineDump: baselineDumpFor(baseCluster, activeDump),
          state: session.flamegraphPanelState,
          onStateChange: session.setFlamegraphPanelState.bind(session),
          onShowObjects: (pathHashes, isDominator) =>
            session.openFlamegraph({
              pathHashes,
              isDominator,
              upid: activeDump.upid,
              ts: activeDump.ts,
              snapSelection,
            }),
        }),
      true,
    ),

    classes: heapRoute(({ctx, activeDump, links, potentiallyMergedClasses}) =>
      m(ClassesView, {
        engine,
        activeDump,
        links,
        clearNavParam,
        potentiallyMergedClasses,
        initialRootClass: ctx.query.root,
      }),
    ),

    objects: heapRoute(({ctx, activeDump, links, potentiallyMergedClasses}) =>
      m(AllObjectsView, {
        engine,
        activeDump,
        links,
        clearNavParam,
        potentiallyMergedClasses,
        initialClass: ctx.query.class,
      }),
    ),

    dominators: heapRoute(({activeDump, links, potentiallyMergedClasses}) =>
      m(DominatorsView, {
        engine,
        activeDump,
        links,
        potentiallyMergedClasses,
      }),
    ),

    bitmaps: heapRoute(({ctx, activeDump, links}) =>
      m(BitmapGalleryView, {
        engine,
        activeDump,
        links,
        clearNavParam,
        hasFieldValues: session.hasFieldValues,
        filterKey: ctx.query.fk,
      }),
    ),

    strings: heapRoute(({ctx, activeDump, links}) =>
      m(StringsView, {
        engine,
        activeDump,
        links,
        clearNavParam,
        initialQuery: ctx.query.q,
        hasFieldValues: session.hasFieldValues,
      }),
    ),

    arrays: heapRoute(({ctx, activeDump, links}) =>
      m(ArraysView, {
        engine,
        activeDump,
        links,
        clearNavParam,
        initialArrayHash: ctx.query.ah,
        hasFieldValues: session.hasFieldValues,
      }),
    ),

    callstack: heapRoute(({activeDump}) =>
      m(CallstackView, {
        trace,
        dump: activeDump,
        state: session.callstackPanelState,
        onStateChange: session.setCallstackPanelState.bind(session),
      }),
    ),

    flamegraphObjectsFor: (pathHashes, isDominator) =>
      renderFlamegraphObjects(pathHashes, isDominator),

    objectFor: (objId) => renderObject(objId),

    flamegraphObjects: (ctx) => {
      const isDominator = parseDominatorFlag(ctx.params.dom);
      const pathHashes = normalizePathHashes(ctx.params.hashes);
      if (isDominator === undefined || pathHashes === undefined) {
        return heapRoute(() =>
          m(
            '.pf-hde-error-text',
            `Invalid flamegraph selection: ${ctx.params.dom ?? ''}/${ctx.params.hashes ?? ''}`,
          ),
        )(ctx);
      }
      return renderFlamegraphObjects(pathHashes, isDominator)(ctx);
    },

    object: (ctx) => {
      const objId = parseHexOrDecId(ctx.params.id);
      if (objId === undefined) {
        return heapRoute(() =>
          m('.pf-hde-error-text', `Invalid object id: ${ctx.params.id ?? ''}`),
        )(ctx);
      }
      return renderObject(objId)(ctx);
    },
  };
}
