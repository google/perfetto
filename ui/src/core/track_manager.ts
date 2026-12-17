// Copyright (C) 2023 The Android Open Source Project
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

import type m from 'mithril';
import type {FeatureName} from '../base/feature_name';
import type {VerticalBounds} from '../base/geom';
import {Registry} from '../base/registry';
import type {time} from '../base/time';
import type {TimeScale} from '../base/time_scale';
import type {TrackEventDetails} from '../public/selection';
import type {
  Overlay,
  SnapPoint,
  TrackComponent,
  TrackComponentInstance,
  TrackFilterCriteria,
  TrackFilterState,
  TrackGeometry,
  TrackManager,
  TrackMouseEvent,
  TrackRenderContext,
  TrackSetting,
} from '../public/track';
import type {TrackNode} from '../public/workspace';
import {
  findAdjacentVisibleEventInGeometry,
  findSnapPointInGeometry,
  getVerticalBoundsFromGeometry,
  hitTestTrackGeometry,
  type GeometryHitResult,
} from './track_geometry';
import type {TraceImpl} from './trace_impl';
import type {WorkspaceManagerImpl} from './workspace_manager';

/**
 * Internal params-bound view of a mounted `TrackComponentInstance`, exposed on
 * `TrackWrapper.track` for the timeline rendering layer.
 */
export interface BoundTrackInstance {
  readonly rootTableName?: string;
  readonly settings?: ReadonlyArray<TrackSetting<unknown>>;
  render(ctx: TrackRenderContext): TrackGeometry | void;
  getSliceVerticalBounds?(depth: number): VerticalBounds | undefined;
  getHeight?(): number;
  getTrackShellButtons?(): m.Children;
  onMouseMove?(event: TrackMouseEvent): void;
  onMouseClick?(event: TrackMouseEvent): boolean;
  onMouseDoubleClick?(event: TrackMouseEvent): boolean;
  onMouseOut?(): void;
  renderTooltip?(): m.Children;
  getSelectionDetails?(eventId: number): Promise<TrackEventDetails | undefined>;
  getSnapPoint?(
    targetTime: time,
    thresholdPx: number,
    timescale: TimeScale,
  ): SnapPoint | undefined;
}

export interface TrackWrapper {
  readonly key: string;
  readonly pluginId?: string;
  readonly feature?: FeatureName;
  readonly description?: string | (() => m.Children);
  readonly track: BoundTrackInstance;
  render(ctx: TrackRenderContext): void;
  getError(): Error | undefined;
  getGeometry(): TrackGeometry | undefined;
  getEventVerticalBounds(query: {
    readonly eventId?: number;
    readonly depth?: number;
  }): VerticalBounds | undefined;
  hitTestGeometry(
    xPx: number,
    yPx: number,
    timescale: TimeScale,
  ): GeometryHitResult | undefined;
  getSnapPoint(
    targetTime: time,
    thresholdPx: number,
    timescale: TimeScale,
  ): SnapPoint | undefined;
}

export class TrackFilterStateImpl implements TrackFilterState {
  public nameFilter: string = '';
  public criteriaFilters = new Map<string, string[]>();

  // Clear all filters.
  clearAll() {
    this.nameFilter = '';
    this.criteriaFilters.clear();
  }

  // Returns true if any filters are set.
  areFiltersSet() {
    return this.nameFilter !== '' || this.criteriaFilters.size > 0;
  }
}

interface MountedComponentEntry {
  readonly rendererId: string;
  readonly trackKey: string;
  readonly instance: TrackComponentInstance<unknown>;
  error?: Error;
  lastGeometry?: TrackGeometry;
}

/**
 * TrackManager manages reusable TrackComponents (Mithril-style track renderers
 * instantiated per TrackNode and kept alive for the TrackNode's lifetime).
 */
export class TrackManagerImpl implements TrackManager, Disposable {
  private readonly components = new Registry<TrackComponent<unknown>>(
    (c) => c.id,
  );
  private readonly mountedInstances = new Map<string, MountedComponentEntry>();
  private readonly _overlays: Overlay[] = [];
  private readonly workspaces?: WorkspaceManagerImpl;

  // This property is written by scroll_helper.ts and read&cleared by the
  // track_view.ts when revealing tracks in collapsed groups.
  scrollToTrackNodeId?: string;

  // List of registered filter criteria.
  readonly filterCriteria: TrackFilterCriteria[] = [];

  // Current state of the track filters.
  readonly filters = new TrackFilterStateImpl();

  constructor(workspaces?: WorkspaceManagerImpl) {
    this.workspaces = workspaces;
    if (workspaces !== undefined) {
      workspaces.onNodesRemoved = () => this.pruneDetachedInstances();
    }
  }

  registerTrackRenderer<P>(component: TrackComponent<P>): Disposable {
    return this.components.register(
      component as unknown as TrackComponent<unknown>,
    );
  }

  getTrackRenderer(id: string): TrackComponent<unknown> | undefined {
    return this.components.tryGet(id);
  }

  registerOverlay(overlay: Overlay): Disposable {
    this._overlays.push(overlay);
    return {
      [Symbol.dispose]: () => {
        const index = this._overlays.indexOf(overlay);
        if (index !== -1) {
          this._overlays.splice(index, 1);
        }
      },
    };
  }

  /**
   * Finds a TrackNode in the active or any workspace by its logical key (`uri`
   * or `id`).
   */
  findTrackNodeByKey(key: string): TrackNode | undefined {
    return this.workspaces?.findTrackByKey(key);
  }

  /**
   * Returns all unique content TrackNodes in the current workspace (deduped by
   * `node.key` so pinned twins are only visited once).
   */
  getCurrentWorkspaceNodes(): ReadonlyArray<TrackNode> {
    const ws = this.workspaces?.currentWorkspace;
    if (ws === undefined) return [];
    const seen = new Set<string>();
    const out: TrackNode[] = [];
    for (const node of ws.allNodes) {
      if (!seen.has(node.key)) {
        seen.add(node.key);
        out.push(node);
      }
    }
    return out;
  }

  getEventVerticalBounds(
    trackKey: string,
    query: {readonly eventId?: number; readonly depth?: number},
  ): VerticalBounds | undefined {
    return this.getWrappedTrack(trackKey)?.getEventVerticalBounds(query);
  }

  // Returns a wrapped track for a logical track key (`uri` or `id`).
  getWrappedTrack(key: string): TrackWrapper | undefined {
    const node = this.workspaces?.findTrackByKey(key);
    if (node !== undefined) {
      return this.getWrappedTrackForNode(node);
    }
    return undefined;
  }

  /**
   * Resolves a TrackWrapper for a TrackNode: validates `node.renderer.params`
   * via the registered TrackComponent's Zod schema (memoized via WeakMap on the
   * frozen params object), lazily mounts a single TrackComponentInstance for
   * `(renderer.id, node.key)`, and passes updated `params` into all
   * render/lifecycle calls without recreating the instance.
   */
  getWrappedTrackForNode(node: TrackNode): TrackWrapper | undefined {
    const binding = node.renderer;
    if (binding === undefined) {
      return undefined;
    }

    const component = this.components.tryGet(binding.id);
    if (component === undefined) {
      return createErrorTrackWrapper(
        node.key,
        new Error(
          `Track renderer '${binding.id}' is not registered (its plugin may be disabled).`,
        ),
      );
    }

    const parsed = node.parseRendererParams(component.schema);
    if (!parsed.ok) {
      return createErrorTrackWrapper(
        node.key,
        parsed.error,
        component.pluginId,
      );
    }

    const instanceKey = `${binding.id}::${node.key}`;
    let entry = this.mountedInstances.get(instanceKey);
    if (entry === undefined) {
      try {
        const instance = component.createInstance(
          {trackKey: node.key},
          parsed.data,
        );
        entry = {
          rendererId: binding.id,
          trackKey: node.key,
          instance,
        };
      } catch (e) {
        const err = e instanceof Error ? e : new Error(String(e));
        entry = {
          rendererId: binding.id,
          trackKey: node.key,
          instance: {render: () => {}},
          error: err,
        };
      }
      this.mountedInstances.set(instanceKey, entry);
    }

    return new ComponentNodeWrapper(node, component, entry, parsed.data);
  }

  /**
   * Resolves event timestamp/duration for selection on a TrackComponent node.
   */
  async resolveEventBounds(
    trackKey: string,
    eventId: number,
  ): Promise<TrackEventDetails | undefined> {
    const node = this.workspaces?.findTrackByKey(trackKey);
    if (node?.renderer === undefined) return undefined;
    const component = this.components.tryGet(node.renderer.id);
    if (component?.resolveEventBounds === undefined) return undefined;
    const parsed = node.parseRendererParams(component.schema);
    if (!parsed.ok) return undefined;
    return await component.resolveEventBounds(eventId, parsed.data);
  }

  /**
   * Finds the adjacent event on a track:
   * - For `'up'` / `'down'`, uses rendered viewport `TrackGeometry`.
   * - For `'next'` / `'prev'`, uses `TrackComponent.findAdjacentEvent` if
   *   implemented, falling back to visible `TrackGeometry` if available.
   */
  async findAdjacentEvent(
    trackKey: string,
    eventId: number,
    direction: 'next' | 'prev' | 'up' | 'down',
  ): Promise<number | undefined> {
    const node = this.workspaces?.findTrackByKey(trackKey);
    if (node === undefined) return undefined;
    const wrapper = this.getWrappedTrackForNode(node);
    const geometry = wrapper?.getGeometry();

    if (direction === 'up' || direction === 'down') {
      if (geometry === undefined) return undefined;
      return findAdjacentVisibleEventInGeometry(geometry, eventId, direction);
    }

    if (node.renderer !== undefined) {
      const component = this.components.tryGet(node.renderer.id);
      if (component?.findAdjacentEvent !== undefined) {
        const parsed = node.parseRendererParams(component.schema);
        if (parsed.ok) {
          return await component.findAdjacentEvent(
            eventId,
            direction,
            parsed.data,
          );
        }
      }
    }

    if (geometry !== undefined) {
      return findAdjacentVisibleEventInGeometry(
        geometry,
        eventId,
        direction === 'next' ? 'right' : 'left',
      );
    }

    return undefined;
  }

  /**
   * Disposes any mounted TrackComponentInstance whose TrackNode is no longer
   * present in any workspace.
   */
  pruneDetachedInstances(): void {
    if (this.workspaces === undefined) {
      return;
    }

    if (this.mountedInstances.size > 0) {
      const activeInstanceKeys = new Set<string>();
      for (const ws of this.workspaces.all) {
        for (const node of ws.allNodes) {
          if (node.renderer !== undefined) {
            activeInstanceKeys.add(`${node.renderer.id}::${node.key}`);
          }
        }
      }

      for (const [instanceKey, entry] of this.mountedInstances) {
        if (!activeInstanceKeys.has(instanceKey)) {
          this.mountedInstances.delete(instanceKey);
          entry.instance[Symbol.dispose]?.();
        }
      }
    }

    for (const component of this.components.values()) {
      component.onNodesChanged?.();
    }
  }

  get mountedInstanceCount(): number {
    return this.mountedInstances.size;
  }

  registerTrackFilterCriteria(filter: TrackFilterCriteria): void {
    this.filterCriteria.push(filter);
  }

  get trackFilterCriteria(): ReadonlyArray<TrackFilterCriteria> {
    return this.filterCriteria;
  }

  get overlays(): ReadonlyArray<Overlay> {
    return this._overlays;
  }

  [Symbol.dispose](): void {
    for (const entry of this.mountedInstances.values()) {
      entry.instance[Symbol.dispose]?.();
    }
    this.mountedInstances.clear();
  }
}

function createErrorTrackWrapper(
  key: string,
  error: Error,
  pluginId?: string,
): TrackWrapper {
  const noopRenderer: BoundTrackInstance = {
    render: () => {},
  };
  return {
    key,
    pluginId,
    track: noopRenderer,
    render: () => {},
    getError: () => error,
    getGeometry: () => undefined,
    getEventVerticalBounds: () => undefined,
    hitTestGeometry: () => undefined,
    getSnapPoint: () => undefined,
  };
}

/**
 * Adapts a TrackComponent + mounted TrackComponentInstance + Zod-validated
 * `params` for a specific TrackNode into the TrackWrapper interface.
 */
class ComponentNodeWrapper implements TrackWrapper {
  readonly key: string;
  readonly pluginId?: string;
  readonly description?: string | (() => m.Children);
  readonly track: BoundTrackInstance;

  constructor(
    private readonly node: TrackNode,
    private readonly component: TrackComponent<unknown>,
    private readonly entry: MountedComponentEntry,
    private readonly params: unknown,
  ) {
    this.key = node.key;
    this.pluginId = component.pluginId;
    const descFn = component.description;
    this.description =
      typeof descFn === 'function' ? () => descFn(this.params) : descFn;

    const settings: ReadonlyArray<TrackSetting<unknown>> | undefined =
      component.settings?.map((s) => ({
        descriptor: s.descriptor,
        value: s.getValue(params),
        update: (nextVal: unknown) => {
          const nextParams = s.setValue(this.params, nextVal);
          this.node.setRenderer({id: this.component.id, params: nextParams});
        },
      }));

    const updateParams = (
      updater: unknown | ((prev: unknown) => unknown),
    ): void => {
      const nextParams =
        typeof updater === 'function'
          ? (updater as (prev: unknown) => unknown)(this.params)
          : updater;
      this.node.setRenderer({id: this.component.id, params: nextParams});
    };

    const rootTableFn = component.rootTableName;
    const rootTableName =
      typeof rootTableFn === 'function'
        ? rootTableFn(this.params)
        : rootTableFn;

    const inst = entry.instance;
    this.track = {
      rootTableName,
      settings,
      render: (ctx: TrackRenderContext) => this.render(ctx),
      getHeight: inst.getHeight
        ? () => inst.getHeight!(this.params)
        : undefined,
      getSliceVerticalBounds: (depth: number) =>
        this.getEventVerticalBounds({depth}),
      getTrackShellButtons: inst.getTrackShellButtons
        ? (): m.Children =>
            inst.getTrackShellButtons!(this.params, updateParams)
        : undefined,
      onMouseMove: inst.onMouseMove
        ? (event: TrackMouseEvent) => inst.onMouseMove!(event, this.params)
        : undefined,
      onMouseClick: inst.onMouseClick
        ? (event: TrackMouseEvent) => inst.onMouseClick!(event, this.params)
        : undefined,
      onMouseDoubleClick: inst.onMouseDoubleClick
        ? (event: TrackMouseEvent) =>
            inst.onMouseDoubleClick!(event, this.params)
        : undefined,
      onMouseOut: inst.onMouseOut
        ? () => inst.onMouseOut!(this.params)
        : undefined,
      renderTooltip: inst.renderTooltip
        ? () => inst.renderTooltip!(this.params)
        : undefined,
      getSelectionDetails: component.resolveEventBounds
        ? (eventId: number) =>
            component.resolveEventBounds!(eventId, this.params)
        : undefined,
      getSnapPoint: (
        targetTime: time,
        thresholdPx: number,
        timescale: TimeScale,
      ) => {
        if (inst.getSnapPoint !== undefined) {
          return inst.getSnapPoint(
            targetTime,
            thresholdPx,
            timescale,
            this.params,
          );
        }
        if (this.entry.lastGeometry !== undefined) {
          return findSnapPointInGeometry(
            this.entry.lastGeometry,
            targetTime,
            thresholdPx,
            timescale,
          );
        }
        return undefined;
      },
    };
  }

  render(ctx: TrackRenderContext): void {
    if (this.entry.error !== undefined) {
      return;
    }
    try {
      const geom = this.entry.instance.render(ctx, this.params);
      if (geom !== undefined) {
        this.entry.lastGeometry = geom;
      }
    } catch (e) {
      this.entry.error = e instanceof Error ? e : new Error(String(e));
    }
  }

  getError(): Error | undefined {
    return this.entry.error;
  }

  getGeometry(): TrackGeometry | undefined {
    return this.entry.lastGeometry;
  }

  getEventVerticalBounds(query: {
    readonly eventId?: number;
    readonly depth?: number;
  }): VerticalBounds | undefined {
    if (this.entry.lastGeometry !== undefined) {
      const fromGeom = getVerticalBoundsFromGeometry(
        this.entry.lastGeometry,
        query,
      );
      if (fromGeom !== undefined) return fromGeom;
    }
    if (
      query.depth !== undefined &&
      this.entry.instance.getSliceVerticalBounds !== undefined
    ) {
      return this.entry.instance.getSliceVerticalBounds(
        query.depth,
        this.params,
      );
    }
    return undefined;
  }

  hitTestGeometry(
    xPx: number,
    yPx: number,
    timescale: TimeScale,
  ): GeometryHitResult | undefined {
    if (this.entry.lastGeometry === undefined) return undefined;
    return hitTestTrackGeometry(this.entry.lastGeometry, xPx, yPx, timescale);
  }

  getSnapPoint(
    targetTime: time,
    thresholdPx: number,
    timescale: TimeScale,
  ): SnapPoint | undefined {
    return this.track.getSnapPoint?.(targetTime, thresholdPx, timescale);
  }
}

// Returns true if a track matches the configured track filters.
export function trackMatchesFilter(
  trace: TraceImpl,
  track: TrackNode,
): boolean {
  const filters = trace.tracks.filters;

  // Check the name filter.
  if (filters.nameFilter !== '') {
    // Split terms on commas and remove the whitespace.
    const nameFilters = filters.nameFilter
      .split(',')
      .map((s) => s.trim())
      .filter((s) => s !== '');

    // At least one of the name filter terms must match.
    const trackTitleLower = track.name.toLowerCase();
    if (
      !nameFilters.some((nameFilter) =>
        trackTitleLower.includes(nameFilter.toLowerCase()),
      )
    ) {
      return false;
    }
  }

  // Check all the criteria filters.
  for (const [criteriaName, values] of filters.criteriaFilters) {
    const criteriaFilter = trace.tracks.trackFilterCriteria.find(
      (c) => c.name === criteriaName,
    );

    if (!criteriaFilter) {
      continue;
    }

    // At least one of the criteria filters must match.
    if (!values.some((value) => criteriaFilter.predicate(track, value))) {
      return false;
    }
  }

  return true;
}
