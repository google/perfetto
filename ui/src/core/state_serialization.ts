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
  const res: SerializedTrackNode = {
    id: node.id,
  };
  if (node.name !== undefined) res.name = node.name;
  if (node.uri !== undefined) res.uri = node.uri;
  if (node.pinnedSourceId !== undefined) {
    res.pinnedSourceId = node.pinnedSourceId;
  }
  if (node.headless) res.headless = node.headless;
  if (node.sortOrder !== undefined) res.sortOrder = node.sortOrder;
  if (node.collapsed !== undefined) res.collapsed = node.collapsed;
  if (node.isSummary) res.isSummary = node.isSummary;
  if (node.removable) res.removable = node.removable;
  if (node.subtitle !== undefined) res.subtitle = node.subtitle;
  if (node.chips && node.chips.length > 0) res.chips = Array.from(node.chips);
  if (node.renderer !== undefined) {
    res.renderer = {
      id: node.renderer.id,
      params: node.renderer.params,
    };
  }
  if (node.hasFacets) {
    res.facets = node.rawFacets;
  }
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
    id: sNode.id,
    name: sNode.name,
    uri: sNode.uri,
    pinnedSourceId: sNode.pinnedSourceId,
    headless: sNode.headless,
    sortOrder: sNode.sortOrder,
    collapsed: sNode.collapsed,
    isSummary: sNode.isSummary,
    removable: sNode.removable,
    subtitle: sNode.subtitle,
    chips: sNode.chips,
    renderer: sNode.renderer
      ? {id: sNode.renderer.id, params: sNode.renderer.params}
      : undefined,
    facets: sNode.facets,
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
    const detailsPanelState = trace.selection
      .getDetailsPanelsForSelection()
      .map((p) => p.serializatonState())
      .find((s) => s !== undefined);
    selection.push({
      kind: 'TRACK_EVENT',
      trackKey: stateSel.trackUri,
      eventId: stateSel.eventId.toString(),
      detailsPanel: detailsPanelState,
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

  // Separate default-workspace pins of existing tree tracks (stored as keys in
  // `pinnedTracks`) from standalone dynamic pinned nodes like Debug Tracks
  // (stored as full SerializedTrackNodes in `defaultWorkspacePinnedNodes`).
  const pinnedTrackKeys: string[] = [];
  const standalonePinnedNodes: TrackNode[] = [];
  for (const pinned of trace.defaultWorkspace.pinnedTracks) {
    if (trace.defaultWorkspace.tracks.getTrackByUri(pinned.key) !== undefined) {
      pinnedTrackKeys.push(pinned.key);
    } else if (pinned.renderer !== undefined || pinned.uri !== undefined) {
      standalonePinnedNodes.push(pinned);
    }
  }

  return {
    version: SERIALIZED_STATE_VERSION,
    pinnedTracks: pinnedTrackKeys,
    defaultWorkspacePinnedNodes:
      standalonePinnedNodes.length > 0
        ? serializeTrackNodes(standalonePinnedNodes)
        : undefined,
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

  // Restore the pinned tracks for the default workspace, if they exist.
  for (const uri of appState.pinnedTracks) {
    const track = trace.defaultWorkspace.tracks.getTrackByUri(uri);
    if (track) {
      track.pin();
    }
  }

  // Restore standalone dynamic pinned tracks in the default workspace (e.g.
  // Debug Tracks).
  if (appState.defaultWorkspacePinnedNodes !== undefined) {
    deserializeTrackNodes(
      appState.defaultWorkspacePinnedNodes,
      trace.defaultWorkspace.pinnedTracksNode,
    );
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

  // Restore the current selection sub-tab
  if (sel?.kind === 'AREA' && sel.currentSelectionSubTab) {
    trace.selection.setCurrentSelectionSubTab(sel.currentSelectionSubTab);
  }
}

/**
 * Performs JSON serialization, taking care of also serializing BigInt->string.
 * For the matching deserializer see zTime in state_serialization_schema.ts.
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
