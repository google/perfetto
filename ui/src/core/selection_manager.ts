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

import {assertTrue, assertUnreachable} from '../base/assert';
import type {
  Selection,
  Area,
  SelectionOpts,
  SelectionManager,
  SqlSelectionResolver,
  TrackEventSelection,
  AreaSelectionTab,
  TrackEventSelectionTab,
  SelectionTab,
} from '../public/selection';
import {TimeSpan} from '../base/time';
import {raf} from './raf_scheduler';
import {exists} from '../base/utils';
import type {TrackManagerImpl} from './track_manager';
import type {Engine} from '../trace_processor/engine';
import type {ScrollHelper} from './scroll_helper';
import {carryOwner} from './ownership';
import type {NoteManagerImpl} from './note_manager';
import type {SearchResult} from '../public/search';
import {AsyncLimiter} from '../base/async_limiter';
import m from 'mithril';
import type {SerializedSelection} from './state_serialization_schema';
import {showModal} from '../widgets/modal';
import {NUM, NUM_NULL} from '../trace_processor/query_result';
import {
  ANDROID_LOG_FACET,
  SCHED_SLICE_FACET,
  THREAD_STATE_FACET,
  TP_SLICE_FACET,
} from '../public/track';
import type {TrackNode} from '../public/workspace';

interface SelectionDetailsPanel {
  isLoading: boolean;
  render(): m.Children;
  serializatonState(): unknown;
}

// There are two selection-related states in this class.
// 1. _selection: This is the "input" / locator of the selection, what other
//    parts of the codebase specify (e.g., a tuple of trackUri + eventId) to say
//    "please select this object if it exists".
// 2. _selected{Slice,ThreadState}: This is the resolved selection, that is, the
//    rich details about the object that has been selected. If the input
//    `_selection` is valid, this is filled in the near future. Doing so
//    requires querying the SQL engine, which is an async operation.
export class SelectionManagerImpl implements SelectionManager {
  private readonly detailsPanelLimiter = new AsyncLimiter();
  private _selection: Selection = {kind: 'empty'};
  private readonly detailsPanels = new WeakMap<
    Selection,
    SelectionDetailsPanel
  >();
  public readonly selectionTabs: SelectionTab[] = [];
  private readonly sqlSelectionResolvers: SqlSelectionResolver[] = [];
  private _currentSelectionSubTab?: string;

  constructor(
    private readonly engine: Engine,
    private trackManager: TrackManagerImpl,
    private noteManager: NoteManagerImpl,
    private scrollHelper: ScrollHelper,
    private onSelectionChange: (s: Selection, opts: SelectionOpts) => void,
  ) {}

  clearSelection(): void {
    this.setSelection({kind: 'empty'});
  }

  async selectTrackEvent(
    trackUri: string,
    eventId: number,
    opts?: SelectionOpts,
  ): Promise<void> {
    await this.selectTrackEventInternal(trackUri, eventId, opts);
  }

  selectTrack(uri: string, opts?: SelectionOpts) {
    this.setSelection({kind: 'track', trackUri: uri}, opts);
  }

  selectNote(args: {id: string}, opts?: SelectionOpts) {
    this.setSelection(
      {
        kind: 'note',
        id: args.id,
      },
      opts,
    );
  }

  selectArea(area: Area, opts?: SelectionOpts): void {
    const {start, end} = area;
    assertTrue(start <= end);

    // Resolve TrackNodes once so area selection consumers can inspect typed
    // facets and renderer params directly.
    const trackNodes: TrackNode[] = [];
    for (const uri of area.trackUris) {
      const node = this.trackManager.findTrackNodeByKey(uri);
      if (node !== undefined) {
        trackNodes.push(node);
      }
    }

    this.setSelection(
      {
        ...area,
        kind: 'area',
        trackNodes,
      },
      opts,
    );
  }

  deserialize(serialized: SerializedSelection | undefined) {
    if (serialized === undefined) {
      return;
    }
    this.deserializeInternal(serialized);
  }

  private async deserializeInternal(serialized: SerializedSelection) {
    try {
      switch (serialized.kind) {
        case 'TRACK_EVENT':
          await this.selectTrackEventInternal(
            serialized.trackKey,
            parseInt(serialized.eventId),
            undefined,
            serialized.detailsPanel,
          );
          break;
        case 'AREA':
          this.selectArea({
            start: serialized.start,
            end: serialized.end,
            trackUris: serialized.trackUris,
          });
      }
    } catch {
      showModal({
        title: 'Failed to restore the selected event',
        content: m(
          'div',
          m(
            'p',
            `Due to a version skew between the version of the UI the trace was
             shared with and the version of the UI you are using, we were
             unable to restore the selected event.`,
          ),
          m(
            'p',
            `These backwards incompatible changes are very rare but is in some
             cases unavoidable. We apologise for the inconvenience.`,
          ),
        ),
        buttons: [
          {
            text: 'Continue',
            primary: true,
          },
        ],
      });
    }
  }

  toggleTrackAreaSelection(trackUri: string) {
    const curSelection = this._selection;
    if (curSelection.kind !== 'area') return;

    let trackUris = curSelection.trackUris.slice();
    if (!trackUris.includes(trackUri)) {
      trackUris.push(trackUri);
    } else {
      trackUris = trackUris.filter((t) => t !== trackUri);
    }
    this.selectArea({
      ...curSelection,
      trackUris,
    });
  }

  toggleGroupAreaSelection(trackUris: string[]) {
    const curSelection = this._selection;
    if (curSelection.kind !== 'area') return;

    const allTracksSelected = trackUris.every((t) =>
      curSelection.trackUris.includes(t),
    );

    let newTrackUris: string[];
    if (allTracksSelected) {
      // Deselect all tracks in the list
      newTrackUris = curSelection.trackUris.filter(
        (t) => !trackUris.includes(t),
      );
    } else {
      newTrackUris = curSelection.trackUris.slice();
      trackUris.forEach((t) => {
        if (!newTrackUris.includes(t)) {
          newTrackUris.push(t);
        }
      });
    }
    this.selectArea({
      ...curSelection,
      trackUris: newTrackUris,
    });
  }

  get selection(): Selection {
    return this._selection;
  }

  getDetailsPanelForSelection(): SelectionDetailsPanel | undefined {
    return this.detailsPanels.get(this._selection);
  }

  registerSqlSelectionResolver(resolver: SqlSelectionResolver): Disposable {
    this.sqlSelectionResolvers.push(resolver);
    return {
      [Symbol.dispose]: () => {
        const idx = this.sqlSelectionResolvers.indexOf(resolver);
        if (idx !== -1) {
          this.sqlSelectionResolvers.splice(idx, 1);
        }
      },
    };
  }

  async resolveSqlEvents(
    sqlTableName: string,
    ids: ReadonlyArray<number>,
  ): Promise<ReadonlyArray<{eventId: number; trackUri: string}>> {
    if (ids.length === 0) {
      return [];
    }

    const matches: {eventId: number; trackUri: string}[] = [];
    const matchedIds = new Set<number>();
    const addMatch = (match: {eventId: number; trackUri: string}) => {
      if (!matchedIds.has(match.eventId)) {
        matchedIds.add(match.eventId);
        matches.push(match);
      }
    };

    const wsNodes = this.trackManager.getCurrentWorkspaceNodes();

    // 1. Run registered plugin SQL selection resolvers for this table.
    for (const resolver of this.sqlSelectionResolvers) {
      if (resolver.sqlTableName !== sqlTableName) continue;
      const unresolved = ids.filter((id) => !matchedIds.has(id));
      if (unresolved.length === 0) break;
      const resolved = await resolver.resolve(unresolved, wsNodes);
      for (const match of resolved) {
        addMatch(match);
      }
    }

    // 2. Built-in facet-based resolvers for well-known core TraceProcessor
    //    tables (pure ECS TrackNodes, without requiring getDataset()).
    const unresolvedForFacets = ids.filter((id) => !matchedIds.has(id));
    if (unresolvedForFacets.length > 0) {
      if (sqlTableName === 'slice') {
        const trackKeyByTpTrackId = new Map<number, string>();
        for (const node of wsNodes) {
          const facet = node.getFacet(TP_SLICE_FACET);
          if (facet !== undefined && (facet.rootTable ?? 'slice') === 'slice') {
            for (const tid of facet.trackIds) {
              trackKeyByTpTrackId.set(tid, node.key);
            }
          }
        }
        if (trackKeyByTpTrackId.size > 0) {
          const res = await this.engine.query(
            `SELECT id, track_id AS trackId FROM slice WHERE id IN (${unresolvedForFacets.join(',')})`,
          );
          const it = res.iter({id: NUM, trackId: NUM});
          for (; it.valid(); it.next()) {
            const trackUri = trackKeyByTpTrackId.get(it.trackId);
            if (trackUri !== undefined) {
              addMatch({eventId: it.id, trackUri});
            }
          }
        }
      } else if (sqlTableName === 'sched_slice' || sqlTableName === 'sched') {
        const trackKeyByUcpu = new Map<number, string>();
        const trackKeyByCpu = new Map<number, string>();
        for (const node of wsNodes) {
          const facet = node.getFacet(SCHED_SLICE_FACET);
          if (facet !== undefined) {
            if (facet.ucpu !== undefined) {
              trackKeyByUcpu.set(facet.ucpu, node.key);
            }
            trackKeyByCpu.set(facet.cpu, node.key);
          }
        }
        if (trackKeyByUcpu.size > 0 || trackKeyByCpu.size > 0) {
          const res = await this.engine.query(
            `SELECT id, cpu, ucpu FROM sched WHERE id IN (${unresolvedForFacets.join(',')})`,
          );
          const it = res.iter({id: NUM, cpu: NUM, ucpu: NUM});
          for (; it.valid(); it.next()) {
            const trackUri =
              trackKeyByUcpu.get(it.ucpu) ?? trackKeyByCpu.get(it.cpu);
            if (trackUri !== undefined) {
              addMatch({eventId: it.id, trackUri});
            }
          }
        }
      } else if (sqlTableName === 'thread_state') {
        const trackKeyByUtid = new Map<number, string>();
        for (const node of wsNodes) {
          const facet = node.getFacet(THREAD_STATE_FACET);
          if (facet !== undefined) {
            trackKeyByUtid.set(facet.utid, node.key);
          }
        }
        if (trackKeyByUtid.size > 0) {
          const res = await this.engine.query(
            `SELECT id, utid FROM thread_state WHERE id IN (${unresolvedForFacets.join(',')})`,
          );
          const it = res.iter({id: NUM, utid: NUM});
          for (; it.valid(); it.next()) {
            const trackUri = trackKeyByUtid.get(it.utid);
            if (trackUri !== undefined) {
              addMatch({eventId: it.id, trackUri});
            }
          }
        }
      } else if (sqlTableName === 'android_logs') {
        const trackKeyByUtid = new Map<number, string>();
        let globalLogTrackKey: string | undefined;
        for (const node of wsNodes) {
          const facet = node.getFacet(ANDROID_LOG_FACET);
          if (facet !== undefined) {
            if (facet.utid !== undefined) {
              trackKeyByUtid.set(facet.utid, node.key);
            } else if (globalLogTrackKey === undefined) {
              globalLogTrackKey = node.key;
            }
          }
        }
        if (trackKeyByUtid.size > 0 || globalLogTrackKey !== undefined) {
          const res = await this.engine.query(
            `SELECT id, utid FROM android_logs WHERE id IN (${unresolvedForFacets.join(',')})`,
          );
          const it = res.iter({id: NUM, utid: NUM_NULL});
          for (; it.valid(); it.next()) {
            const trackUri =
              (it.utid !== null ? trackKeyByUtid.get(it.utid) : undefined) ??
              globalLogTrackKey;
            if (trackUri !== undefined) {
              addMatch({eventId: it.id, trackUri});
            }
          }
        }
      }
    }

    return matches;
  }

  async resolveSqlEvent(
    sqlTableName: string,
    id: number,
  ): Promise<{eventId: number; trackUri: string} | undefined> {
    const matches = await this.resolveSqlEvents(sqlTableName, [id]);
    return matches[0];
  }

  async selectSqlEvent(sqlTableName: string, id: number, opts?: SelectionOpts) {
    const event = await this.resolveSqlEvent(sqlTableName, id);
    event && this.selectTrackEvent(event.trackUri, event.eventId, opts);
  }

  private setSelection(selection: Selection, opts?: SelectionOpts) {
    this._selection = selection;
    this.onSelectionChange(selection, opts ?? {});

    if (opts?.scrollToSelection) {
      this.scrollToSelection();
    }
  }

  selectSearchResult(searchResult: SearchResult) {
    const {source, eventId, trackUri} = searchResult;
    if (eventId === undefined) {
      return;
    }
    switch (source) {
      case 'track':
        this.selectTrack(trackUri, {
          clearSearch: false,
          scrollToSelection: true,
        });
        break;
      case 'cpu':
        this.selectSqlEvent('sched_slice', eventId, {
          clearSearch: false,
          scrollToSelection: true,
          switchToCurrentSelectionTab: true,
        });
        break;
      case 'log':
        this.selectSqlEvent('android_logs', eventId, {
          clearSearch: false,
          scrollToSelection: true,
          switchToCurrentSelectionTab: true,
        });
        break;
      case 'slice':
        // Search results only include slices from the slice table for now.
        // When we include annotations we need to pass the correct table.
        this.selectSqlEvent('slice', eventId, {
          clearSearch: false,
          scrollToSelection: true,
          switchToCurrentSelectionTab: true,
        });
        break;
      case 'event':
        this.selectTrackEvent(trackUri, eventId, {
          clearSearch: false,
          scrollToSelection: true,
          switchToCurrentSelectionTab: true,
        });
        break;
      default:
        assertUnreachable(source);
    }
  }

  scrollToSelection(behavior?: 'pan' | 'focus') {
    const uri = (() => {
      switch (this.selection.kind) {
        case 'track_event':
        case 'track':
          return this.selection.trackUri;
        case 'area':
          // For area selections, scroll to the top track
          return this.selection.trackUris.length > 0
            ? this.selection.trackUris[0]
            : undefined;
        case 'note':
          // Notes have no associated track, so only scroll horizontally
          return undefined;
        case 'empty':
          return undefined;
        default:
          return undefined;
      }
    })();
    const range = this.getTimeSpanOfSelection();
    // Note: DEFAULT notes return a TimeSpan with start === end (duration 0),
    // so they're handled as instant events in the scroll helper.
    this.scrollHelper.scrollTo({
      time: range ? {...range, behavior} : undefined,
      track: uri ? {uri, expandGroup: true} : undefined,
    });
  }

  private async selectTrackEventInternal(
    trackUri: string,
    eventId: number,
    opts?: SelectionOpts,
    serializedDetailsPanel?: unknown,
  ) {
    const node = this.trackManager.findTrackNodeByKey(trackUri);
    if (!node) {
      throw new Error(
        `Unable to resolve selection details: Track ${trackUri} not found`,
      );
    }

    const details = await this.trackManager.resolveEventBounds(
      trackUri,
      eventId,
    );
    if (!exists(details)) {
      throw new Error(
        `Unable to resolve selection details: Track ${trackUri} returned no details for event ${eventId}`,
      );
    }

    const selection: TrackEventSelection = {
      ...details,
      kind: 'track_event',
      trackUri,
      eventId,
    };
    this.createTrackEventDetailsPanel(selection, serializedDetailsPanel);
    this.setSelection(selection, opts);
  }

  private createTrackEventDetailsPanel(
    selection: TrackEventSelection,
    serializedState: unknown,
  ) {
    const panel = this.trackManager.createDetailsPanel(selection);
    if (!panel) {
      return;
    }

    if (panel.serialization && serializedState !== undefined) {
      const res = panel.serialization.schema.safeParse(serializedState);
      if (res.success) {
        panel.serialization.state = res.data;
      }
    }

    const detailsPanel: SelectionDetailsPanel = {
      render: () => panel.render(),
      serializatonState: () => panel.serialization?.state,
      isLoading: true,
    };
    // Associate this details panel with this selection object
    this.detailsPanels.set(selection, detailsPanel);

    this.detailsPanelLimiter.schedule(async () => {
      await panel?.load?.(selection);
      detailsPanel.isLoading = false;
      raf.scheduleFullRedraw();
    });
  }

  getTimeSpanOfSelection(): TimeSpan | undefined {
    const sel = this.selection;
    if (sel.kind === 'area') {
      return new TimeSpan(sel.start, sel.end);
    } else if (sel.kind === 'note') {
      const selectedNote = this.noteManager.getNote(sel.id);
      if (selectedNote !== undefined) {
        const kind = selectedNote.noteType;
        switch (kind) {
          case 'SPAN':
            return new TimeSpan(selectedNote.start, selectedNote.end);
          case 'DEFAULT':
            // A TimeSpan where start === end is treated as an instant event.
            return new TimeSpan(selectedNote.timestamp, selectedNote.timestamp);
          default:
            assertUnreachable(kind);
        }
      }
    } else if (sel.kind === 'track_event') {
      switch (sel.dur) {
        case undefined:
        case -1n:
          // Events without a duration or with duration -1 (DNF) slices are just
          // treated as if they were instant events.
          return TimeSpan.fromTimeAndDuration(sel.ts, 0n);
        default:
          return TimeSpan.fromTimeAndDuration(sel.ts, sel.dur);
      }
    }

    return undefined;
  }

  registerSelectionTab(tab: SelectionTab): void {
    this.selectionTabs.push(tab);
  }

  registerAreaSelectionTab(tab: AreaSelectionTab): void {
    this.registerSelectionTab(
      carryOwner<SelectionTab>(tab, {
        id: tab.id,
        name: tab.name,
        priority: tab.priority,
        feature: tab.feature,
        render: (selection) =>
          selection.kind === 'area' ? tab.render(selection) : undefined,
      }),
    );
  }

  registerTrackEventSelectionTab(tab: TrackEventSelectionTab): void {
    this.registerSelectionTab(
      carryOwner<SelectionTab>(tab, {
        id: tab.id,
        name: tab.name,
        priority: tab.priority,
        feature: tab.feature,
        render: (selection) =>
          selection.kind === 'track_event' ? tab.render(selection) : undefined,
      }),
    );
  }

  get currentSelectionSubTab(): string | undefined {
    return this._currentSelectionSubTab;
  }

  setCurrentSelectionSubTab(id: string | undefined): void {
    this._currentSelectionSubTab = id;
  }
}
