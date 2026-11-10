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
import type {VerticalBounds} from '../base/geom';
import {Registry} from '../base/registry';
import type {time} from '../base/time';
import type {TimeScale} from '../base/time_scale';
import type {TrackEventDetailsPanel} from '../public/details_panel';
import type {TrackEventDetails, TrackEventSelection} from '../public/selection';
import type {
  Overlay,
  SnapPoint,
  Track,
  TrackComponent,
  TrackComponentInstance,
  TrackFilterCriteria,
  TrackFilterState,
  TrackGeometry,
  TrackManager,
  TrackMouseEvent,
  TrackRenderContext,
  TrackRenderer,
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

export interface TrackWrapper {
  readonly track: TrackRenderer;
  readonly desc: Track;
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
 * TrackManager manages both reusable TrackComponents (Mithril-style track
 * renderers instantiated per TrackNode and kept alive for the TrackNode's
 * lifetime) and legacy URI-keyed Track registrations.
 */
export class TrackManagerImpl implements TrackManager, Disposable {
  private readonly tracks = new Registry<TrackWrapperImpl>((x) => x.desc.uri);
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

  registerTrack(trackDesc: Track): Disposable {
    return this.tracks.register(new TrackWrapperImpl(trackDesc));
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

  findTrack(
    predicate: (desc: Track) => boolean | undefined,
  ): Track | undefined {
    for (const t of this.tracks.values()) {
      if (predicate(t.desc)) return t.desc;
    }
    return undefined;
  }

  getAllTracks(): Track[] {
    return Array.from(this.tracks.valuesAsArray().map((t) => t.desc));
  }

  // Look up track info for a given track's URI or logical key.
  getTrack(uri: string): Track | undefined {
    const legacy = this.tracks.tryGet(uri)?.desc;
    if (legacy !== undefined) return legacy;

    const node = this.workspaces?.findTrackByKey(uri);
    if (node !== undefined) {
      return this.getWrappedTrackForNode(node)?.desc;
    }
    return undefined;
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

  // Returns a wrapped track that provides error containment for rendering.
  getWrappedTrack(uri: string): TrackWrapper | undefined {
    const legacy = this.tracks.tryGet(uri);
    if (legacy !== undefined) return legacy;

    const node = this.workspaces?.findTrackByKey(uri);
    if (node !== undefined) {
      return this.getWrappedTrackForNode(node);
    }
    return undefined;
  }

  /**
   * Resolves a TrackWrapper for a TrackNode:
   * - If `node.renderer` is set, validates `node.renderer.params` via the
   *   registered TrackComponent's Zod schema (cached on the node), lazily
   *   mounts a single TrackComponentInstance for `(renderer.id, node.key)`,
   *   and passes updated `params` into all render/lifecycle calls without
   *   recreating the instance.
   * - Otherwise falls back to legacy `node.uri` lookup.
   */
  getWrappedTrackForNode(node: TrackNode): TrackWrapper | undefined {
    const binding = node.renderer;
    if (binding !== undefined) {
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
          const instance = component.createInstance({trackKey: node.key});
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

    if (node.uri !== undefined) {
      return this.tracks.tryGet(node.uri);
    }

    return undefined;
  }

  /**
   * Resolves event timestamp/duration for selection on either a TrackComponent
   * node or a legacy Track.
   */
  async resolveEventBounds(
    trackKey: string,
    eventId: number,
  ): Promise<TrackEventDetails | undefined> {
    const node = this.workspaces?.findTrackByKey(trackKey);
    if (node?.renderer !== undefined) {
      const component = this.components.tryGet(node.renderer.id);
      if (component !== undefined) {
        const parsed = node.parseRendererParams(component.schema);
        if (parsed.ok && component.resolveEventBounds !== undefined) {
          return await component.resolveEventBounds(eventId, parsed.data);
        }
      }
    }

    const legacy = this.tracks.tryGet(trackKey);
    return await legacy?.track.getSelectionDetails?.(eventId);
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
    const wrapper =
      node !== undefined
        ? this.getWrappedTrackForNode(node)
        : this.tracks.tryGet(trackKey);
    const geometry = wrapper?.getGeometry();

    if (direction === 'up' || direction === 'down') {
      if (geometry === undefined) return undefined;
      return findAdjacentVisibleEventInGeometry(geometry, eventId, direction);
    }

    if (node?.renderer !== undefined) {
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

    if (geometry !== undefined && wrapper?.track.getDataset?.() === undefined) {
      return findAdjacentVisibleEventInGeometry(
        geometry,
        eventId,
        direction === 'next' ? 'right' : 'left',
      );
    }

    return undefined;
  }

  /**
   * Creates a details panel for a selected track event on either a
   * TrackComponent node or a legacy Track.
   */
  createDetailsPanel(
    sel: TrackEventSelection,
  ): TrackEventDetailsPanel | undefined {
    const node = this.workspaces?.findTrackByKey(sel.trackUri);
    if (node?.renderer !== undefined) {
      const component = this.components.tryGet(node.renderer.id);
      if (component?.detailsPanel !== undefined) {
        const parsed = node.parseRendererParams(component.schema);
        if (parsed.ok) {
          return component.detailsPanel(sel, parsed.data);
        }
      }
    }
    return this.tracks.tryGet(sel.trackUri)?.track.detailsPanel?.(sel);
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
  uri: string,
  error: Error,
  pluginId?: string,
): TrackWrapper {
  const noopRenderer: TrackRenderer = {
    render: () => {},
  };
  const desc: Track = {
    uri,
    renderer: noopRenderer,
    pluginId,
  };
  return {
    track: noopRenderer,
    desc,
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
 * `params` for a specific TrackNode into the unified TrackWrapper interface.
 */
class ComponentNodeWrapper implements TrackWrapper {
  readonly track: TrackRenderer;
  readonly desc: Track;

  constructor(
    private readonly node: TrackNode,
    private readonly component: TrackComponent<unknown>,
    private readonly entry: MountedComponentEntry,
    private readonly params: unknown,
  ) {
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

    const inst = entry.instance;
    this.track = {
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
      detailsPanel: component.detailsPanel
        ? (sel: TrackEventSelection) =>
            component.detailsPanel!(sel, this.params)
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

    const descFn = component.description;
    this.desc = {
      uri: node.key,
      renderer: this.track,
      description:
        typeof descFn === 'function' ? () => descFn(this.params) : descFn,
      pluginId: component.pluginId,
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

/**
 * Wraps a legacy Track and provides error containment plus optional
 * TrackGeometry capture.
 */
class TrackWrapperImpl implements TrackWrapper {
  public readonly desc: Track;
  private error?: Error;
  private lastGeometry?: TrackGeometry;

  constructor(desc: Track) {
    this.desc = desc;
  }

  render(ctx: TrackRenderContext): void {
    if (this.error !== undefined) {
      return;
    }

    try {
      const geom = this.track.render(ctx);
      if (geom !== undefined) {
        this.lastGeometry = geom;
      }
    } catch (e) {
      this.error = e instanceof Error ? e : new Error(String(e));
    }
  }

  getError(): Error | undefined {
    return this.error;
  }

  get track(): TrackRenderer {
    return this.desc.renderer;
  }

  getGeometry(): TrackGeometry | undefined {
    return this.lastGeometry;
  }

  getEventVerticalBounds(query: {
    readonly eventId?: number;
    readonly depth?: number;
  }): VerticalBounds | undefined {
    if (this.lastGeometry !== undefined) {
      const fromGeom = getVerticalBoundsFromGeometry(this.lastGeometry, query);
      if (fromGeom !== undefined) return fromGeom;
    }
    if (query.depth !== undefined) {
      return this.track.getSliceVerticalBounds?.(query.depth);
    }
    return undefined;
  }

  hitTestGeometry(
    xPx: number,
    yPx: number,
    timescale: TimeScale,
  ): GeometryHitResult | undefined {
    if (this.lastGeometry === undefined) return undefined;
    return hitTestTrackGeometry(this.lastGeometry, xPx, yPx, timescale);
  }

  getSnapPoint(
    targetTime: time,
    thresholdPx: number,
    timescale: TimeScale,
  ): SnapPoint | undefined {
    if (this.track.getSnapPoint !== undefined) {
      return this.track.getSnapPoint(targetTime, thresholdPx, timescale);
    }
    if (this.lastGeometry !== undefined) {
      return findSnapPointInGeometry(
        this.lastGeometry,
        targetTime,
        thresholdPx,
        timescale,
      );
    }
    return undefined;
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
