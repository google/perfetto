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

import {RelatedEventsOverlay} from '../../components/related_events/related_events_overlay';
import type {ArrowConnection} from '../../components/related_events/arrow_visualiser';
import {TrackPinningManager} from '../../components/related_events/utils';
import {redrawModal, showModal} from '../../widgets/modal';
import {Select} from '../../widgets/select';
import {Spinner} from '../../widgets/spinner';
import {Form, FormLabel} from '../../widgets/form';
import {STR} from '../../trace_processor/query_result';
import {hasRows} from '../../trace_processor/sql_utils';
import {Time} from '../../base/time';
import {z} from 'zod';
import type {App} from '../../public/app';
import type {Setting} from '../../public/settings';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';

import {
  AndroidInputEventSource,
  type InputChainRow,
} from './android_input_event_source';
import {AndroidInputLifecycleTab} from './tab';
import type {AsyncMemoResult} from '../../base/async_memo';
import type {InputLifecycleExtension, NavTarget} from './extensions/interface';
import {PixelInputLifecycleExtension} from './extensions/pixel_extension';
import {AndroidFramesInputLifecycleExtension} from './extensions/android_frames_extension';

const EXTENSIONS: InputLifecycleExtension[] = [
  new PixelInputLifecycleExtension(),
  new AndroidFramesInputLifecycleExtension(),
];

export default class AndroidInputLifecyclePlugin implements PerfettoPlugin {
  static readonly id = 'com.android.AndroidInputLifecycle';
  static readonly description =
    'Visualise connected input events in the lifecycle from touch to frame, ' +
    'with latencies for the various input stages. Select any slice in the ' +
    'input pipeline to draw arrows and show the Input Lifecycle tab.';

  private static extensionSettings = new Map<string, Setting<boolean>>();

  static onActivate(app: App): void {
    for (const ext of EXTENSIONS) {
      const setting = app.settings.register({
        id: `com.android.AndroidInputLifecycle.extension.${ext.id}`,
        name: `Enable ${ext.name} extension`,
        description: `Enable custom stages in the tab and overlay for ${ext.name} extension.`,
        schema: z.boolean(),
        defaultValue: true,
        requiresReload: true,
      });
      AndroidInputLifecyclePlugin.extensionSettings.set(ext.id, setting);
    }
  }

  static isExtensionEnabled(id: string): boolean {
    return AndroidInputLifecyclePlugin.extensionSettings.get(id)?.get() ?? true;
  }

  private visibleRowIds = new Set<string>();
  private lastAppliedEventId?: number;
  private allEventConnections: ArrowConnection[] = [];
  private activeExcludeSpeculative?: boolean;
  private pinnedApp?: string;
  private pinnedTrackUris: string[] = [];
  private initPromise?: Promise<boolean>;
  private initialized = false;
  private readonly activeExtensions: InputLifecycleExtension[] = [];

  private ensureInitialized(trace: Trace): Promise<boolean> {
    if (this.initPromise === undefined) {
      this.initPromise = this.initialize(trace)
        .then((ok) => {
          this.initialized = true;
          return ok;
        })
        .catch((err) => {
          this.initPromise = undefined;
          throw err;
        });
    }
    return this.initPromise;
  }

  private async initialize(trace: Trace): Promise<boolean> {
    if (
      !(await hasRows(
        trace.engine,
        `SELECT 1 FROM slice WHERE name GLOB 'sendMessage(*'`,
      ))
    ) {
      return false;
    }

    await trace.engine.query('INCLUDE PERFETTO MODULE android.input;');

    const active: InputLifecycleExtension[] = [];
    for (const ext of EXTENSIONS) {
      if (AndroidInputLifecyclePlugin.isExtensionEnabled(ext.id)) {
        if (await ext.isEligible(trace)) {
          if (ext.requiredModules !== undefined) {
            for (const mod of ext.requiredModules) {
              await trace.engine.query(`INCLUDE PERFETTO MODULE ${mod};`);
            }
          }
          active.push(ext);
        }
      }
    }
    this.activeExtensions.push(...active);
    return true;
  }

  async onTraceLoad(trace: Trace): Promise<void> {
    const source = new AndroidInputEventSource(
      trace,
      this.activeExtensions,
      () => this.ensureInitialized(trace),
    );
    const pinningManager = new TrackPinningManager(trace);

    trace.tracks.registerOverlay(
      new RelatedEventsOverlay(trace, () => this.getConnections(trace, source)),
    );

    trace.selection.registerTrackEventSelectionTab({
      id: 'android_input_lifecycle',
      name: 'Input Lifecycle',
      render: () => {
        const {data: rows, isPending} = this.useRows(trace, source);
        if (!rows || rows.length === 0) return undefined;
        return {
          isLoading: isPending,
          content: m(AndroidInputLifecycleTab, {
            trace,
            rows,
            visibleRowIds: this.visibleRowIds,
            pinningManager,
            onToggleVisibility: (rowId) => this.toggleVisibility(rowId),
            onToggleAllVisibility: () => this.toggleAllVisibility(rows),
            activeExtensions: this.activeExtensions,
          }),
        };
      },
    });

    trace.commands.registerCommand({
      id: 'com.android.AndroidInputLifecycle.drawAllArrowsWithSpeculative',
      name: 'Android: Draw all input arrows (With speculative)',
      callback: async () => {
        await this.toggleDrawAllArrows(trace, source, false);
      },
    });

    trace.commands.registerCommand({
      id: 'com.android.AndroidInputLifecycle.drawAllArrowsNoSpeculative',
      name: 'Android: Draw all input arrows (No speculative)',
      callback: async () => {
        await this.toggleDrawAllArrows(trace, source, true);
      },
    });

    trace.commands.registerCommand({
      id: 'com.android.AndroidInputLifecycle.pinTracks',
      name: 'Android: Pin input pipeline related tracks',
      callback: async () => {
        let loading = true;
        let closed = false;
        let apps: string[] = [];
        let selectedApp: string | undefined;
        let loadError: string | undefined;

        void this.getUniqueInputApps(trace)
          .then((result) => {
            apps = result;
            selectedApp = apps[0];
          })
          .catch((err) => {
            loadError = String(err);
          })
          .finally(() => {
            loading = false;
            if (!closed) {
              redrawModal();
            }
          });

        await showModal({
          title: 'Pin input pipeline tracks for app',
          icon: 'help',
          onClose: () => {
            closed = true;
          },
          content: () => {
            if (loading) {
              return m(
                'div',
                {style: {display: 'flex', alignItems: 'center', gap: '8px'}},
                m(Spinner, {easing: true}),
                m('span', 'Loading input apps...'),
              );
            }
            if (loadError !== undefined) {
              return m('p', `Failed to load input apps: ${loadError}`);
            }
            if (apps.length === 0) {
              return m(
                'p',
                'No Android apps were found receiving input in this trace.',
              );
            }
            return m(
              Form,
              m(
                FormLabel,
                {for: 'app-select'},
                'Select the Android app you want to check:',
              ),
              m(
                Select,
                {
                  id: 'app-select',
                  onchange: (e: Event) => {
                    const target = e.target as HTMLSelectElement;
                    selectedApp = target.value;
                  },
                },
                apps.map((app) =>
                  m('option', {value: app, selected: app === selectedApp}, app),
                ),
              ),
            );
          },
          buttons: [
            {
              text: 'Pin Tracks',
              primary: true,
              disabled: () => loading || selectedApp === undefined,
              action: async () => {
                if (selectedApp === undefined) return;
                this.pinnedApp = selectedApp;
                pinningManager.unpinTracks(this.pinnedTrackUris);

                const rows = await source.getRowsForApp(selectedApp);
                this.pinnedTrackUris = source.getTrackUrisSortedByStage(rows);
                pinningManager.pinTracks(this.pinnedTrackUris);

                if (this.activeExcludeSpeculative !== undefined) {
                  this.allEventConnections = this.extractConnectionsFromRows(
                    source,
                    rows,
                  );
                }
              },
            },
            {
              text: 'Cancel',
            },
          ],
        });
      },
    });
  }

  // Fetch or reuse cached row data for the currently selected slice. Can call
  // this function every render cycle without performance concerns, as the
  // underlying data slot will ensure the query is only executed once per
  // sliceId. On first load for a given selection, the row containing the
  // selected slice is made visible so that its arrows are drawn.
  private useRows(
    trace: Trace,
    source: AndroidInputEventSource,
  ): AsyncMemoResult<InputChainRow[]> {
    const selection = trace.selection.selection;
    if (
      selection.kind !== 'track_event' ||
      trace.tracks.getTrack(selection.trackUri)?.renderer.rootTableName !==
        'slice'
    ) {
      this.lastAppliedEventId = undefined;
      this.visibleRowIds.clear();
      return {data: [], isPending: false};
    }

    const result = source.use(selection.eventId);
    if (!result.isPending && this.lastAppliedEventId !== selection.eventId) {
      this.lastAppliedEventId = selection.eventId;
      this.visibleRowIds.clear();
      const row = result.data.find((r) =>
        Array.from(r.stagesData.values()).some(
          (s) => s.nav?.id === selection.eventId,
        ),
      );
      if (row) this.visibleRowIds.add(row.uiRowId);
    }
    return result;
  }

  private getConnections(
    trace: Trace,
    source: AndroidInputEventSource,
  ): ArrowConnection[] {
    const connections: ArrowConnection[] = [...this.allEventConnections];
    const {data: rows} = this.useRows(trace, source);
    if (!rows) return connections;

    const visibleRows = rows.filter((r) => this.visibleRowIds.has(r.uiRowId));
    connections.push(...this.extractConnectionsFromRows(source, visibleRows));
    return connections;
  }

  private async getUniqueInputApps(trace: Trace): Promise<string[]> {
    if (!(await this.ensureInitialized(trace))) {
      return [];
    }
    const query = `
      SELECT DISTINCT process_name
      FROM android_input_events
      -- Filter for actual app window channels (e.g. "process/activity" containing a "/")
      -- and exclude system channels (like "PointerEventDispatcher" or "[Gesture Monitor]").
      WHERE process_name IS NOT NULL AND event_channel LIKE '%/%'
      ORDER BY process_name;
    `;
    const result = await trace.engine.query(query);
    const apps: string[] = [];
    const it = result.iter({process_name: STR});
    for (; it.valid(); it.next()) {
      apps.push(it.process_name);
    }
    return apps;
  }

  private async toggleDrawAllArrows(
    trace: Trace,
    source: AndroidInputEventSource,
    excludeSpeculative: boolean,
  ): Promise<void> {
    if (this.activeExcludeSpeculative === excludeSpeculative) {
      this.allEventConnections = [];
      this.activeExcludeSpeculative = undefined;
      return;
    }

    if (!this.initialized) {
      trace.omnibox.showStatusMessage('Loading input lifecycle...');
    }

    const rows = await source.getRowsForApp(this.pinnedApp, excludeSpeculative);
    this.allEventConnections = this.extractConnectionsFromRows(source, rows);
    this.activeExcludeSpeculative = excludeSpeculative;
  }

  private extractConnectionsFromRows(
    source: AndroidInputEventSource,
    rows: InputChainRow[],
  ): ArrowConnection[] {
    const specs = source.getStageSpecs();
    const connections: ArrowConnection[] = [];
    for (const row of rows) {
      const steps: NavTarget[] = [];
      for (const spec of specs) {
        const stageData = row.stagesData.get(spec.key);
        if (stageData?.nav) {
          steps.push(stageData.nav);
        }
      }

      for (let i = 0; i < steps.length - 1; i++) {
        const start = steps[i]!;
        const end = steps[i + 1]!;
        connections.push({
          start: {
            trackUri: start.trackUri,
            ts: Time.add(start.ts, start.dur),
            depth: start.depth,
          },
          end: {
            trackUri: end.trackUri,
            ts: end.ts,
            depth: end.depth,
          },
        });
      }
    }
    return connections;
  }

  private toggleVisibility(rowId: string) {
    if (this.visibleRowIds.has(rowId)) {
      this.visibleRowIds.delete(rowId);
    } else {
      this.visibleRowIds.add(rowId);
    }
  }

  private toggleAllVisibility(rows: InputChainRow[]) {
    const allVisible = rows.every((r) => this.visibleRowIds.has(r.uiRowId));
    if (allVisible) {
      this.visibleRowIds.clear();
    } else {
      rows.forEach((r) => this.visibleRowIds.add(r.uiRowId));
    }
  }
}
