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

import {
  SERIALIZED_STATE_VERSION,
  APP_STATE_SCHEMA,
  type SerializedNote,
  type SerializedStoreState,
  type SerializedSelection,
  type SerializedAppState,
  type SerializedTrackNode,
} from './state_serialization_schema';
import {TrackNode} from '../public/workspace';
import type {TraceImpl} from './trace_impl';
import {errResult, okResult, type Result} from '../base/result';
import {HighPrecisionTimeSpan} from '../base/high_precision_time_span';

export function serializeTrackNode(node: TrackNode): SerializedTrackNode {
  const res: SerializedTrackNode = {};
  if (node.name !== undefined) res.name = node.name;
  if (node.uri !== undefined) res.uri = node.uri;
  if (node.headless) res.headless = node.headless;
  if (node.sortOrder !== undefined) res.sortOrder = node.sortOrder;
  if (node.collapsed !== undefined) res.collapsed = node.collapsed;
  if (node.isSummary) res.isSummary = node.isSummary;
  if (node.removable) res.removable = node.removable;
  if (node.subtitle !== undefined) res.subtitle = node.subtitle;
  if (node.chips && node.chips.length > 0) res.chips = Array.from(node.chips);
  if (node.children.length > 0) {
    res.children = serializeTrackNodes(node.children);
  }
  return res;
}

export function serializeTrackNodes(
  nodes: ReadonlyArray<TrackNode>,
): SerializedTrackNode[] {
  return nodes.map(serializeTrackNode);
}

export function deserializeTrackNode(sNode: SerializedTrackNode): TrackNode {
  const node = new TrackNode({
    name: sNode.name,
    uri: sNode.uri,
    headless: sNode.headless,
    sortOrder: sNode.sortOrder,
    collapsed: sNode.collapsed,
    isSummary: sNode.isSummary,
    removable: sNode.removable,
    subtitle: sNode.subtitle,
    chips: sNode.chips,
  });
  if (sNode.children) {
    for (const sChild of sNode.children) {
      const childNode = deserializeTrackNode(sChild);
      node.addChildLast(childNode);
    }
  }
  return node;
}

export function deserializeTrackNodes(
  sNodes: SerializedTrackNode[],
  parent: TrackNode,
): void {
  for (const sNode of sNodes) {
    const node = deserializeTrackNode(sNode);
    parent.addChildLast(node);
  }
}

// Plugins rebuild the default workspace on load. Its node IDs are session-local,
// and groups can have no URI or reuse one under different parents. Match each
// group by its path, counting only siblings with the same key to break ties.
function visitTrackGroups(
  parent: TrackNode,
  visit: (group: TrackNode, path: string[]) => void,
  parentPath: readonly string[] = [],
): void {
  const counts = new Map<string, number>();
  for (const group of parent.children) {
    if (!group.hasChildren) continue;
    const key =
      group.uri === undefined ? `name:${group.name}` : `uri:${group.uri}`;
    const index = counts.get(key) ?? 0;
    counts.set(key, index + 1);
    const path = [...parentPath, `${index}:${key}`];
    visit(group, path);
    visitTrackGroups(group, visit, path);
  }
}

// When it comes to serialization & permalinks there are two different use cases
// 1. Uploading the current trace in a Cloud Storage (GCS) file AND serializing
//    the app state into a different GCS JSON file. This is what happens when
//    clicking on "share trace" on a local file manually opened.
// 2. [future use case] Uploading the current state in a GCS JSON file, but
//    letting the trace file come from a deep-link via postMessage().
//    This is the case when traces are opened via Dashboards (e.g. APC) and we
//    want to persist only the state itself, not the trace file.
//
// In order to do so, we have two layers of serialization
// 1. Serialization of the app state (This file):
//    This is a JSON object that represents the visual app state (pinned tracks,
//    visible viewport bounds, etc) BUT not the trace source.
// 2. An outer layer that contains the app state AND a link to the trace file.
//    (permalink.ts)
//
// In a nutshell:
//   AppState:  {viewport: {...}, pinnedTracks: {...}, notes: {...}}
//   Permalink: {appState: {see above}, traceUrl: 'https://gcs/trace/file'}
//
// This file deals with the app state. permalink.ts deals with the outer layer.

/**
 * Serializes the current app state into a JSON-friendly POJO that can be stored
 * in a permalink (@see permalink.ts).
 * @returns A @type {SerializedAppState} object, @see state_serialization_schema.ts
 */
export function serializeAppState(trace: TraceImpl): SerializedAppState {
  const vizWindow = trace.timeline.visibleWindow.toTimeSpan();

  const notes = new Array<SerializedNote>();
  for (const [id, note] of trace.notes.notes.entries()) {
    if (note.noteType === 'DEFAULT') {
      notes.push({
        noteType: 'DEFAULT',
        id,
        start: note.timestamp,
        color: note.color,
        text: note.text,
      });
    } else if (note.noteType === 'SPAN') {
      notes.push({
        noteType: 'SPAN',
        id,
        start: note.start,
        end: note.end,
        color: note.color,
        text: note.text,
      });
    }
  }

  const selection = new Array<SerializedSelection>();
  const stateSel = trace.selection.selection;
  if (stateSel.kind === 'track_event') {
    selection.push({
      kind: 'TRACK_EVENT',
      trackKey: stateSel.trackUri,
      eventId: stateSel.eventId.toString(),
      detailsPanel: trace.selection
        .getDetailsPanelForSelection()
        ?.serializatonState(),
    });
  } else if (stateSel.kind === 'area') {
    selection.push({
      kind: 'AREA',
      trackUris: stateSel.trackUris,
      start: stateSel.start,
      end: stateSel.end,
      currentSelectionSubTab: trace.selection.currentSelectionSubTab,
    });
  }

  const store = new Array<SerializedStoreState>();
  for (const [id, pluginState] of trace.storageEntries) {
    store.push({id, state: pluginState});
  }

  const workspaces = trace.workspaces.all
    .filter((w) => w !== trace.defaultWorkspace)
    .map((w) => ({
      id: w.id,
      title: w.title,
      userEditable: w.userEditable,
      pinnedTracks: serializeTrackNodes(w.pinnedTracks),
      tracks: serializeTrackNodes(w.tracks.children),
    }));

  const expandedTrackGroups: string[][] = [];
  visitTrackGroups(trace.defaultWorkspace.tracks, (group, path) => {
    if (group.expanded) expandedTrackGroups.push(path);
  });

  return {
    version: SERIALIZED_STATE_VERSION,
    expandedTrackGroups,
    pinnedTracks: trace.defaultWorkspace.pinnedTracks
      .map((t) => t.uri)
      .filter((uri) => uri !== undefined),
    viewport: {
      start: vizWindow.start,
      end: vizWindow.end,
    },
    notes,
    selection,
    store,
    workspaces,
    currentWorkspace: trace.workspaces.currentWorkspace.id,
  };
}

/**
 * Parses the app state from a JSON blob.
 * @param jsonDecodedObj the output of JSON.parse() that needs validation
 * @returns Either a @type {SerializedAppState} object or an error.
 */
export function parseAppState(
  jsonDecodedObj: unknown,
): Result<SerializedAppState> {
  const parseRes = APP_STATE_SCHEMA.safeParse(jsonDecodedObj);
  if (parseRes.success) {
    if (parseRes.data.version == SERIALIZED_STATE_VERSION) {
      return okResult(parseRes.data);
    } else {
      return errResult(
        `SERIALIZED_STATE_VERSION mismatch ` +
          `(actual: ${parseRes.data.version}, ` +
          `expected: ${SERIALIZED_STATE_VERSION})`,
      );
    }
  }
  return errResult(parseRes.error.toString());
}

/**
 * This function gets invoked after the trace is loaded, but before plugins,
 * track decider and initial selections are run.
 * @param appState the .data object returned by parseAppState() when successful.
 */
export function deserializeAppStatePhase1(
  appState: SerializedAppState,
  trace: TraceImpl,
): void {
  for (const p of appState.store ?? []) {
    trace.setStorageState(p.id, p.state ?? {});
  }
}

/**
 * This function gets invoked after the trace controller has run and all plugins
 * have executed.
 * @param appState the .data object returned by parseAppState() when successful.
 * @param trace the target trace object to manipulate.
 */
export function deserializeAppStatePhase2(
  appState: SerializedAppState,
  trace: TraceImpl,
): void {
  if (appState.viewport !== undefined) {
    const newViewport = HighPrecisionTimeSpan.fromTime(
      appState.viewport.start,
      appState.viewport.end,
    );
    trace.timeline.setVisibleWindow(newViewport);
  }

  if (appState.expandedTrackGroups !== undefined) {
    const expanded = new Set(
      appState.expandedTrackGroups.map((p) => JSON.stringify(p)),
    );
    visitTrackGroups(trace.defaultWorkspace.tracks, (group, path) => {
      if (expanded.has(JSON.stringify(path))) {
        group.expand();
      } else {
        group.collapse();
      }
    });
  }

  // Restore the pinned tracks for the default workspace, if they exist.
  for (const uri of appState.pinnedTracks) {
    const track = trace.defaultWorkspace.getTrackByUri(uri);
    if (track) {
      track.pin();
    }
  }

  // Restore non-default workspaces. The serialized state is the source of
  // truth: remove all existing non-default workspaces (including any created
  // by plugins) and recreate exactly what was serialized.
  const serializedWorkspaces = appState.workspaces;
  if (serializedWorkspaces) {
    // Delete all non-default workspaces
    for (const ws of trace.workspaces.all) {
      if (ws !== trace.defaultWorkspace) {
        trace.workspaces.removeWorkspace(ws);
      }
    }

    for (const ws of serializedWorkspaces) {
      const workspace = trace.workspaces.createEmptyWorkspace(ws.title, ws.id);
      if (ws.userEditable !== undefined) {
        workspace.userEditable = ws.userEditable;
      }
      deserializeTrackNodes(ws.tracks, workspace.tracks);
      deserializeTrackNodes(ws.pinnedTracks, workspace.pinnedTracksNode);
    }
  }

  if (appState.currentWorkspace !== undefined) {
    const targetWs = trace.workspaces.all.find(
      (w) => w.id === appState.currentWorkspace,
    );
    if (targetWs) {
      trace.workspaces.switchWorkspace(targetWs);
    }
  }

  // Restore notes.
  for (const note of appState.notes) {
    const commonArgs = {
      id: note.id,
      timestamp: note.start,
      color: note.color,
      text: note.text,
    };
    if (note.noteType === 'DEFAULT') {
      trace.notes.addNote({...commonArgs});
    } else if (note.noteType === 'SPAN') {
      trace.notes.addSpanNote({
        ...commonArgs,
        start: commonArgs.timestamp,
        end: note.end,
      });
    }
  }

  // Restore the selection
  const sel = appState.selection[0];
  trace.selection.deserialize(sel);

  // Scroll vertically without panning the saved time window. Older links had
  // no group state, so reveal the event unless its group was explicitly closed.
  if (
    sel?.kind === 'TRACK_EVENT' &&
    trace.currentWorkspace === trace.defaultWorkspace
  ) {
    const track = trace.defaultWorkspace.getTrackByUri(sel.trackKey);
    if (
      track &&
      (appState.expandedTrackGroups === undefined ||
        track.findClosestVisibleAncestor() === track)
    ) {
      trace.scrollTo({track: {uri: sel.trackKey, expandGroup: true}});
    }
  }

  // Restore the current selection sub-tab
  if (sel?.kind === 'AREA' && sel.currentSelectionSubTab) {
    trace.selection.setCurrentSelectionSubTab(sel.currentSelectionSubTab);
  }
}

/**
 * Performs JSON serialization, taking care of also serializing BigInt->string.
 * For the matching deserializer see zType in state_serialization_schema.ts.
 * @param obj A POJO, typically a SerializedAppState or PermalinkState.
 * @returns JSON-encoded string.
 */
export function JsonSerialize(obj: Object): string {
  return JSON.stringify(obj, (_key, value) => {
    if (typeof value === 'bigint') {
      return value.toString();
    }
    return value;
  });
}
