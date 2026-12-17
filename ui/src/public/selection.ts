// Copyright (C) 2024 The Android Open Source Project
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
import {arrayEquals} from '../base/array_utils';
import type {FeatureName} from '../base/feature_name';
import type {duration, time, TimeSpan} from '../base/time';
import type {TrackEventDetailsPanel} from './details_panel';
import type {TrackNode} from './workspace';

export interface ContentWithLoadingFlag {
  /**
   * Indicates whether the content is still loading. If true, a loading spinner
   * is shown instead of the tab content.
   */
  readonly isLoading: boolean;

  /**
   * Content to render inside the selection tab.
   */
  readonly content: m.Children;

  /**
   * Optional buttons displayed on the RHS of the aggregation panel.
   */
  readonly buttons?: m.Children;
}

export interface SelectionTab<T = Selection> {
  // Unique id for this tab.
  readonly id: string;

  // A name for this tab.
  readonly name: string;

  // Defines the sort order of this tab - higher values appear first.
  readonly priority?: number;

  // Optional sub-feature name for usage attribution, created with featureName().
  readonly feature?: FeatureName;

  /**
   * Called every Mithril render cycle to render the content of the tab. The
   * returned content will be displayed inside the current selection tab.
   *
   * If undefined is returned then the tab handle will be hidden, which gives
   * the tab the option to dynamically remove itself from the list of tabs if it
   * has nothing relevant to show.
   *
   * The |isLoading| flag is used to avoid flickering. If set to true, we keep
   * hold of the previous vnodes, rendering them instead, for up to 50ms
   * before switching to the new content. This avoids very fast load times
   * from causing flickering loading screens, which can be somewhat jarring.
   */
  render(selection: T): ContentWithLoadingFlag | undefined;
}

export type AreaSelectionTab = SelectionTab<AreaSelection>;

/**
 * Provider that produces a TrackEventDetailsPanel when a track event is
 * selected. Matching providers are ordered by descending `priority` (default 0)
 * and shown together under a tab strip when multiple providers match.
 */
export interface TrackEventDetailsPanelProvider {
  readonly id: string;
  readonly name: string;
  readonly priority?: number;
  readonly feature?: FeatureName;
  create(
    selection: TrackEventSelection,
    node: TrackNode,
  ): TrackEventDetailsPanel | undefined;
}

/**
 * Compare two area selections for equality. Returns true if the selections are
 * equivalent, false otherwise.
 */
export function areaSelectionsEqual(a: AreaSelection, b: AreaSelection) {
  if (a.start !== b.start) return false;
  if (a.end !== b.end) return false;
  if (!arrayEquals(a.trackUris, b.trackUris)) {
    return false;
  }
  return true;
}

/**
 * The serializable identity of an area selection, suitable for use as a memo or
 * cache key. Two selections produce equal keys if and only if
 * `areaSelectionsEqual` considers them equal.
 *
 * Note that `tracks` (the resolved Track objects) is deliberately not part of
 * the key: it is derived from `trackUris` by the selection manager.
 */
export interface AreaSelectionKey {
  readonly start: time;
  readonly end: time;
  readonly trackUris: ReadonlyArray<string>;
}

/**
 * Returns the memo key for an area selection. See `AreaSelectionKey`. Note:
 * This is only necessary because selections are not directly serializable due
 * to the inclusion of derived track data (the tracks field).
 */
export function areaSelectionKey(selection: AreaSelection): AreaSelectionKey {
  return {
    start: selection.start,
    end: selection.end,
    trackUris: selection.trackUris,
  };
}

export interface SelectionManager {
  readonly selection: Selection;

  /**
   * Provides a list of registered selection tabs.
   */
  readonly selectionTabs: ReadonlyArray<SelectionTab>;

  /**
   * Clears the current selection, selects nothing.
   */
  clearSelection(): void;

  /**
   * Select a track event.
   *
   * @param trackUri - The URI of the track to select.
   * @param eventId - The value of the events ID column.
   * @param opts - Additional options.
   */
  selectTrackEvent(
    trackUri: string,
    eventId: number,
    opts?: SelectionOpts,
  ): Promise<void>;

  /**
   * Select a track.
   *
   * @param trackUri - The URI for the track to select.
   * @param opts - Additional options.
   */
  selectTrack(trackUri: string, opts?: SelectionOpts): void;

  /**
   * Resolves events via a sql table name + ids.
   *
   * @param sqlTableName - The name of the SQL table to resolve.
   * @param ids - The IDs of the events in that table.
   */
  resolveSqlEvents(
    sqlTableName: string,
    ids: ReadonlyArray<number>,
  ): Promise<ReadonlyArray<{eventId: number; trackUri: string}>>;

  /**
   * Select a track event via a sql table name + id.
   *
   * @param sqlTableName - The name of the SQL table to resolve.
   * @param id - The ID of the event in that table.
   * @param opts - Additional options.
   */
  selectSqlEvent(sqlTableName: string, id: number, opts?: SelectionOpts): void;

  /**
   * Create an area selection for the purposes of aggregation.
   *
   * @param args - The area to select.
   * @param opts - Additional options.
   */
  selectArea(args: Area, opts?: SelectionOpts): void;

  /**
   * Scroll the timeline horizontally and vertically to reveal the currently
   * selected entity.
   *
   * @param behavior - Controls zoom behavior:
   *   - 'pan' (default): Just pan to center without changing zoom.
   *   - 'focus': Smart zoom that centers and zooms to fit the selection.
   */
  scrollToSelection(behavior?: 'pan' | 'focus'): void;

  /**
   * Returns the smallest time span that contains the currently selected entity.
   *
   * @returns The time span, if a timeline entity is selected, otherwise
   * undefined.
   */
  getTimeSpanOfSelection(): TimeSpan | undefined;

  /**
   * Register a custom SQL selection resolver for `selectSqlEvent` /
   * `resolveSqlEvents` on a specific SQL table name.
   */
  registerSqlSelectionResolver(resolver: SqlSelectionResolver): Disposable;

  /**
   * Register a new tab under the selection details panel.
   */
  registerSelectionTab(tab: SelectionTab): void;

  /**
   * Register a new tab under the area selection details panel.
   */
  registerAreaSelectionTab(tab: AreaSelectionTab): void;

  /**
   * Register a details panel provider for track event selections.
   * Matching providers are ordered by descending `priority` (default 0).
   */
  registerTrackEventDetailsPanel(
    provider: TrackEventDetailsPanelProvider,
  ): Disposable;
}

export type Selection =
  | TrackEventSelection
  | TrackSelection
  | AreaSelection
  | NoteSelection
  | EmptySelection;

/** Defines how changes to selection affect the rest of the UI state */
export interface SelectionOpts {
  clearSearch?: boolean; // Default: true.
  switchToCurrentSelectionTab?: boolean; // Default: true.
  scrollToSelection?: boolean; // Default: false.
}

export interface TrackEventSelection extends TrackEventDetails {
  readonly kind: 'track_event';
  readonly trackUri: string;
  readonly eventId: number;
}

export interface TrackSelection {
  readonly kind: 'track';
  readonly trackUri: string;
}

export interface TrackEventDetails {
  // ts and dur are required by the core, and must be provided.
  readonly ts: time;

  // Note: dur can be 0 for instant events or -1 for DNF slices. Will be
  // undefined if this selection has no duration, i.e. profile / counter
  // samples.
  readonly dur?: duration;
}

export interface Area {
  readonly start: time;
  readonly end: time;
  readonly trackUris: ReadonlyArray<string>;
}

export interface AreaSelection extends Area {
  readonly kind: 'area';

  // Resolved TrackNode entities for Area.trackUris, allowing area selection
  // consumers to inspect typed facets and renderer params directly.
  readonly trackNodes: ReadonlyArray<TrackNode>;
}

export interface NoteSelection {
  readonly kind: 'note';
  readonly id: string;
}

export interface EmptySelection {
  readonly kind: 'empty';
}

export interface SqlSelectionResolver {
  readonly sqlTableName: string;
  readonly resolve: (
    ids: ReadonlyArray<number>,
    nodes: ReadonlyArray<TrackNode>,
  ) => Promise<ReadonlyArray<{trackUri: string; eventId: number}>>;
}
