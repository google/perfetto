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

import type m from 'mithril';
import {z} from 'zod';
import type {Transform1D, VerticalBounds} from '../base/geom';
import type {RowLayout} from '../base/renderer';
import type {time} from '../base/time';
import type {TimeScale} from '../base/time_scale';
import type {TrackEventDetailsPanel} from './details_panel';
import type {TrackEventDetails, TrackEventSelection} from './selection';
import type {
  SnapPoint,
  TrackMouseEvent,
  TrackRenderContext,
  TrackSettingDescriptor,
} from './track';

/**
 * A concrete facet value attached to a TrackNode entity.
 */
export interface TrackFacetValue<T = unknown> {
  readonly id: string;
  readonly value: T;
}

/**
 * Descriptor for a typed, Zod-certified facet (property bucket) that can be
 * attached to any TrackNode and queried by systems such as search providers,
 * flow renderers, filters, or area aggregators.
 */
export interface TrackFacetDescriptor<T> {
  readonly id: string;
  readonly schema: z.ZodType<T>;
  of(value: T): TrackFacetValue<T>;
  bind(value: T): TrackFacetValue<T>;
}

/**
 * Defines a typed facet descriptor backed by a Zod schema.
 */
export function defineTrackFacet<T>(
  id: string,
  schema: z.ZodType<T>,
): TrackFacetDescriptor<T> {
  const bind = (value: T): TrackFacetValue<T> => ({id, value});
  return {
    id,
    schema,
    of: bind,
    bind,
  };
}

/**
 * Serializable binding stored on a TrackNode's `renderer` slot, pairing a
 * registered TrackComponent ID with its raw/typed parameter object.
 */
export interface TrackRendererBinding<P = unknown> {
  readonly id: string;
  readonly params: P;
}

/**
 * Static identifier + Zod schema token for a TrackComponent. Can be imported
 * without a Trace instance to construct TrackNodes or inspect renderer params.
 */
export interface TrackRendererId<P> {
  readonly id: string;
  readonly schema: z.ZodType<P>;
  bind(params: P): TrackRendererBinding<P>;
}

/**
 * Defines a static TrackRendererId token with a Zod schema for its params.
 */
export function defineTrackRendererId<P>(
  id: string,
  schema: z.ZodType<P>,
): TrackRendererId<P> {
  return {
    id,
    schema,
    bind: (params: P): TrackRendererBinding<P> => ({id, params}),
  };
}

/**
 * Context passed once when mounting a stateful TrackComponentInstance for a
 * TrackNode.
 */
export interface TrackMountContext {
  readonly trackKey: string;
}

/**
 * Declarative binding between a user-editable TrackSettingDescriptor and a
 * TrackComponent's Zod-validated `params` object. Updates mutate `TrackNode`
 * params directly so settings are persisted to workspaces and permalinks.
 */
export interface TrackParamSetting<P, V = unknown> {
  readonly descriptor: TrackSettingDescriptor<V>;
  getValue(params: P): V;
  setValue(params: P, value: V): P;
}

/**
 * Helper to preserve value type inference when defining a TrackParamSetting.
 */
export function defineTrackParamSetting<P, V>(
  setting: TrackParamSetting<P, V>,
): TrackParamSetting<P, unknown> {
  return setting as TrackParamSetting<P, unknown>;
}

/**
 * Viewport-space slice primitives emitted by a track renderer on each frame.
 * Coordinates `starts` and `ends` are nanosecond offsets relative to `baseTime`.
 */
export interface SliceGeometry {
  readonly kind: 'slices';
  readonly baseTime: time;
  // Event IDs per slice; -1 indicates a mipmap bucket or non-selectable slice.
  readonly ids: Int32Array | Float64Array;
  readonly starts: Float32Array;
  readonly ends: Float32Array;
  readonly depths: Uint16Array;
  readonly counts?: Uint32Array;
  readonly rowLayout: RowLayout;
  readonly count: number;
}

/**
 * Viewport-space point/instant marker primitives emitted by a track renderer.
 */
export interface MarkerGeometry {
  readonly kind: 'markers';
  readonly baseTime: time;
  readonly ids: Int32Array | Float64Array;
  readonly xs: Float32Array;
  readonly depths: Uint16Array;
  readonly markerWidthPx: number;
  readonly rowLayout: RowLayout;
  readonly count: number;
}

/**
 * Viewport-space step-area (counter) primitives emitted by a track renderer.
 */
export interface StepAreaGeometry {
  readonly kind: 'step_area';
  readonly baseTime: time;
  readonly ids?: Int32Array | Float64Array;
  readonly xs: Float32Array;
  readonly xnext: Float32Array;
  readonly ys: Float32Array;
  readonly yTransform: Transform1D;
  readonly count: number;
}

export type TrackGeometryPrimitive =
  SliceGeometry | MarkerGeometry | StepAreaGeometry;

/**
 * Structured geometric description of events rendered in the current viewport.
 * Enables hit-testing, cursor snapping, flow/arrow vertical anchoring, and
 * spatial keyboard navigation without requiring bespoke providers per track.
 */
export interface TrackGeometry {
  readonly primitives: ReadonlyArray<TrackGeometryPrimitive>;
  readonly rowLayout?: RowLayout;
}

/**
 * Stateful mounted instance of a TrackComponent, analogous to a Mithril
 * ClassComponent instance. Created lazily when a TrackNode is rendered and
 * kept alive for the lifetime of that TrackNode (including across `params`
 * updates) until the TrackNode is removed from its workspace.
 */
export interface TrackComponentInstance<P> {
  render(ctx: TrackRenderContext, params: P): TrackGeometry | void;
  getHeight?(params: P): number;
  getSliceVerticalBounds?(depth: number, params: P): VerticalBounds | undefined;
  getTrackShellButtons?(
    params: P,
    updateParams: (updater: P | ((prev: P) => P)) => void,
  ): m.Children;
  onMouseMove?(event: TrackMouseEvent, params: P): void;
  onMouseClick?(event: TrackMouseEvent, params: P): boolean;
  onMouseDoubleClick?(event: TrackMouseEvent, params: P): boolean;
  onMouseOut?(params: P): void;
  renderTooltip?(params: P): m.Children;
  getSnapPoint?(
    targetTime: time,
    thresholdPx: number,
    timescale: TimeScale,
    params: P,
  ): SnapPoint | undefined;
  [Symbol.dispose]?(): void;
}

/**
 * Reusable track renderer component registered once with `TrackManager` and
 * shared across any number of data-only `TrackNode` entities.
 */
export interface TrackComponent<P = unknown> {
  readonly id: string;
  readonly schema: z.ZodType<P>;
  readonly description?: string | ((params: P) => m.Children);
  readonly rootTableName?: string | ((params: P) => string | undefined);
  readonly settings?: ReadonlyArray<TrackParamSetting<P>>;
  readonly pluginId?: string;

  createInstance(ctx: TrackMountContext): TrackComponentInstance<P>;

  /**
   * Optional async hook for resolving an event's timestamp and duration when
   * the event may be off-screen or collapsed inside a mipmap bucket.
   */
  resolveEventBounds?(
    eventId: number,
    params: P,
  ): Promise<TrackEventDetails | undefined>;

  /**
   * Optional async hook for stepping chronologically to the next/previous event
   * on this track when the adjacent event may be off-screen or mipmap-bucketed.
   */
  findAdjacentEvent?(
    eventId: number,
    direction: 'next' | 'prev',
    params: P,
  ): Promise<number | undefined>;

  /**
   * Optional factory returning a details panel for a selected event on this
   * track.
   */
  detailsPanel?(
    sel: TrackEventSelection,
    params: P,
  ): TrackEventDetailsPanel | undefined;

  /**
   * Optional lifecycle hook invoked when TrackNodes are removed from a
   * workspace, allowing shared component caches to prune unreferenced
   * resources.
   */
  onNodesChanged?(): void;
}

/**
 * Helper to preserve generic parameter inference when defining a TrackComponent.
 */
export function defineTrackComponent<P>(
  component: TrackComponent<P>,
): TrackComponent<P> {
  return component;
}

// =============================================================================
// Well-known domain facets ("BEM" trace-fact facets)
// =============================================================================

export const TP_SLICE_FACET = defineTrackFacet(
  'dev.perfetto.TpSlice',
  z.object({
    trackIds: z.array(z.number()).readonly(),
    rootTable: z.string().optional(),
    depthTableName: z.string().optional(),
  }),
);

export const TP_COUNTER_FACET = defineTrackFacet(
  'dev.perfetto.TpCounter',
  z.object({
    trackId: z.number(),
    unit: z.string().optional(),
    type: z.string().optional(),
    description: z.string().optional(),
  }),
);

export const THREAD_FACET = defineTrackFacet(
  'dev.perfetto.Thread',
  z.object({
    utid: z.number(),
    upid: z.number().optional(),
    isMainThread: z.boolean().optional(),
    isKernelThread: z.boolean().optional(),
  }),
);

export const PROCESS_FACET = defineTrackFacet(
  'dev.perfetto.Process',
  z.object({
    upid: z.number(),
  }),
);

export const CPU_FACET = defineTrackFacet(
  'dev.perfetto.Cpu',
  z.object({
    cpu: z.number(),
    ucpu: z.number().optional(),
  }),
);

export const SCHED_SLICE_FACET = defineTrackFacet(
  'dev.perfetto.SchedSlice',
  z.object({
    cpu: z.number(),
    ucpu: z.number().optional(),
  }),
);

export const THREAD_STATE_FACET = defineTrackFacet(
  'dev.perfetto.ThreadState',
  z.object({
    utid: z.number(),
    upid: z.number().optional(),
  }),
);

export const ANDROID_LOG_FACET = defineTrackFacet(
  'dev.perfetto.AndroidLog',
  z.object({
    utid: z.number().optional(),
    machineId: z.number().optional(),
  }),
);

export const TRACK_KIND_FACET = defineTrackFacet(
  'dev.perfetto.TrackKind',
  z.object({
    kinds: z.array(z.string()).readonly(),
    type: z.string().optional(),
  }),
);
