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

import m from 'mithril';
import {z} from 'zod';
import {copyToClipboard} from '../../base/clipboard';
import {
  formatTimezone,
  getLocalTimezoneOffsetMins,
  Time,
  type time,
  timezoneOffsetMap,
} from '../../base/time';
import {exists} from '../../base/utils';
import {JsonSettingsEditor} from '../../components/json_settings_editor';
import QueryPagePlugin from '../../plugins/dev.perfetto.QueryPage';
import {AppImpl} from '../../core/app_impl';
import {openTraceFiles} from '../../core/open_trace_files';
import {macroSchema} from '../../core/command_manager';
import {featureFlags} from '../../core/feature_flags';
import {OmniboxMode} from '../../core/omnibox_manager';
import {
  deserializeAppStatePhase1,
  deserializeAppStatePhase2,
  JsonSerialize,
  parseAppState,
  serializeAppState,
} from '../../core/state_serialization';
import type {TraceImpl} from '../../core/trace_impl';
import {trackMatchesFilter} from '../../core/track_manager';
import {shareTrace} from '../../frontend/trace_share_utils';
import type {PerfettoPlugin} from '../../public/plugin';
import {DurationPrecision, TimestampFormat} from '../../public/timeline';
import {
  DISCORD_URL,
  getTimeSpanOfSelectionOrVisibleWindow,
} from '../../public/utils';
import type {Workspace} from '../../public/workspace';
import {showModal} from '../../widgets/modal';
import {ensureExists} from '../../base/assert';
import type {Setting} from '../../public/settings';
import {toggleHelp} from '../../frontend/help_modal';
import {
  convertTraceToJson,
  convertTraceToSystrace,
  downloadTrace,
  toggleMetatrace,
} from '../../frontend/trace_actions';
import {isMetatracingEnabled} from '../../core/metatracing';
import {TRACECONV_ENABLED} from '../../virtual/build_config';
import {legacyMacrosConfigSchema} from './legacy_macros_schema';
import {Intent} from '../../widgets/common';

const QUICKSAVE_LOCALSTORAGE_KEY = 'quicksave';

const SQL_STATS = `
with first as (select started as ts from sqlstats limit 1)
select
    round((max(ended - started, 0))/1e6) as runtime_ms,
    round((started - first.ts)/1e6) as t_start_ms,
    query
from sqlstats, first
order by started desc`;

const ALL_PROCESSES_QUERY = 'select name, pid from process order by name;';

const CPU_TIME_FOR_PROCESSES = `
select
  process.name,
  sum(dur)/1e9 as cpu_sec
from sched
join thread using(utid)
join process using(upid)
group by upid
order by cpu_sec desc
limit 100;`;

const CYCLES_PER_P_STATE_PER_CPU = `
select
  cpu,
  freq,
  dur,
  sum(dur * freq)/1e6 as mcycles
from (
  select
    cpu,
    value as freq,
    lead(ts) over (partition by cpu order by ts) - ts as dur
  from counter
  inner join cpu_counter_track on counter.track_id = cpu_counter_track.id
  where name = 'cpufreq'
) group by cpu, freq
order by mcycles desc limit 32;`;

const CPU_TIME_BY_CPU_BY_PROCESS = `
select
  process.name as process,
  thread.name as thread,
  cpu,
  sum(dur) / 1e9 as cpu_sec
from sched
inner join thread using(utid)
inner join process using(upid)
group by utid, cpu
order by cpu_sec desc
limit 30;`;

const HEAP_GRAPH_BYTES_PER_TYPE = `
select
  o.upid,
  o.graph_sample_ts,
  c.name,
  sum(o.self_size) as total_self_size
from heap_graph_object o join heap_graph_class c on o.type_id = c.id
group by
 o.upid,
 o.graph_sample_ts,
 c.name
order by total_self_size desc
limit 100;`;

function getOrPromptForTimestamp(tsRaw: unknown): time | undefined {
  if (exists(tsRaw)) {
    if (typeof tsRaw !== 'bigint') {
      throw Error(`${tsRaw} is not a bigint`);
    }
    return Time.fromRaw(tsRaw);
  }
  // No args passed, probably run from the command palette.
  return promptForTimestamp('Enter a timestamp');
}

// Type alias for macro array (inferred from the shared schema)
const macrosConfigSchema = z.array(macroSchema);
type MacrosConfig = z.infer<typeof macrosConfigSchema>;

type LegacyMacrosConfig = z.infer<typeof legacyMacrosConfigSchema>;

export default class CoreCommands implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.CoreCommands';
  static readonly dependencies = [QueryPagePlugin];

  static macrosSetting: Setting<MacrosConfig> | undefined = undefined;
  static legacyMacrosSetting: Setting<LegacyMacrosConfig> | undefined =
    undefined;

  static onActivate(ctx: AppImpl) {
    // Register global commands (commands that are required even without a trace
    // loaded).
    ctx.commands.registerCommand({
      id: 'dev.perfetto.OpenCommandPalette',
      name: 'Open command palette',
      callback: () => ctx.omnibox.setMode(OmniboxMode.Command),
      defaultHotkey: '!Mod+Shift+P',
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.ShowHelp',
      name: 'Show help',
      callback: () => toggleHelp(),
      defaultHotkey: '?',
    });

    if (ctx.sidebar.enabled) {
      ctx.commands.registerCommand({
        id: 'dev.perfetto.ToggleLeftSidebar',
        name: 'Toggle left sidebar',
        callback: () => {
          ctx.sidebar.toggleVisibility();
        },
        defaultHotkey: '!Mod+B',
      });
    }

    ctx.commands.registerCommand({
      id: 'dev.perfetto.NameTab',
      name: 'Rename current browser tab',
      callback: async () => {
        const name = await ctx.omnibox.prompt('Enter new window title...');
        if (name !== undefined && name !== '') {
          document.title = name;
        }
      },
    });

    // Register the new macros setting (array format)
    const macroSettingsEditor = new JsonSettingsEditor<MacrosConfig>({
      schema: macrosConfigSchema,
      validator: (macros) => {
        const ids = new Set<string>();
        for (const macro of macros) {
          if (ids.has(macro.id)) {
            return `Duplicate macro ID "${macro.id}". Macro IDs must be unique.`;
          }
          ids.add(macro.id);
        }
        return undefined;
      },
      onValidate: (macros) => {
        if (macros.length === 0) {
          return {
            message: 'No macros configured.',
            intent: Intent.Success,
            icon: 'check_circle',
          };
        }

        const definedMacroIds = new Set(macros.map((m) => m.id));

        for (const macro of macros) {
          if (macro.id.trim() === '') {
            return {
              message: 'Macro ID cannot be empty.',
              intent: Intent.Danger,
              icon: 'error',
            };
          }
          if (macro.name.trim() === '') {
            return {
              message: `Macro "${macro.id}" must have a non-empty name.`,
              intent: Intent.Danger,
              icon: 'error',
            };
          }

          for (const command of macro.run) {
            if (command.id.trim() === '') {
              return {
                message: `Macro "${macro.name}" (${macro.id}) contains an empty command ID in its run list.`,
                intent: Intent.Danger,
                icon: 'error',
              };
            }
            if (command.id === macro.id) {
              return {
                message: `Macro "${macro.name}" (${macro.id}) cannot invoke itself (self-reference detected).`,
                intent: Intent.Danger,
                icon: 'error',
              };
            }
            if (
              !ctx.commands.hasCommand(command.id) &&
              !definedMacroIds.has(command.id)
            ) {
              return {
                message: `Macro "${macro.name}" (${macro.id}) references unknown command "${command.id}".`,
                intent: Intent.Danger,
                icon: 'error',
              };
            }
          }
        }

        return {
          message: `All ${macros.length} macro(s) validated successfully.`,
          intent: Intent.Success,
          icon: 'check_circle',
        };
      },
    });
    CoreCommands.macrosSetting = ctx.settings.register({
      id: 'perfetto.CoreCommands#Macros',
      name: 'Macros',
      description:
        'Custom command macros that execute multiple commands in sequence',
      schema: macrosConfigSchema,
      defaultValue: [],
      requiresReload: true,
      render: (setting) => macroSettingsEditor.render(setting),
    });

    // Register the legacy macros setting (dictionary format) - deprecated
    CoreCommands.legacyMacrosSetting = ctx.settings.register({
      id: 'perfetto.CoreCommands#UserDefinedMacros',
      name: 'Macros (Legacy)',
      description:
        'Deprecated: This setting uses the old dictionary format. ' +
        'Your macros have been automatically migrated to the new format above.',
      schema: legacyMacrosConfigSchema,
      defaultValue: {},
      requiresReload: false,
      render: () =>
        m(
          '.pf-legacy-macros-notice',
          m(
            'p',
            'This setting is deprecated. Your macros have been automatically ' +
              'migrated to the new "Macros" setting above.',
          ),
          m(
            'p',
            'Please use the new "Macros" setting to view and edit your macros.',
          ),
        ),
    });

    // Migration: if new setting is empty but legacy has data, migrate
    const newMacros = CoreCommands.macrosSetting.get();
    const legacyMacros = CoreCommands.legacyMacrosSetting.get();
    if (newMacros.length === 0 && Object.keys(legacyMacros).length > 0) {
      const migratedMacros: MacrosConfig = Object.entries(legacyMacros).map(
        ([name, run]) => ({
          id: `dev.perfetto.UserMacro.${name}`,
          name,
          run,
        }),
      );
      CoreCommands.macrosSetting.set(migratedMacros);
    }

    const input = document.createElement('input');
    input.classList.add('trace_file');
    input.setAttribute('type', 'file');
    input.setAttribute('multiple', 'multiple');
    input.style.display = 'none';
    input.addEventListener('change', onInputElementFileSelectionChanged);
    document.body.appendChild(input);

    const OPEN_TRACE_COMMAND_ID = 'dev.perfetto.OpenTrace';
    ctx.commands.registerCommand({
      id: OPEN_TRACE_COMMAND_ID,
      name: 'Open trace file',
      callback: () => {
        input.click();
      },
      defaultHotkey: '!Mod+O',
    });
    ctx.sidebar.addMenuItem({
      commandId: OPEN_TRACE_COMMAND_ID,
      section: 'trace_files',
      icon: 'folder_open',
      sortOrder: 1,
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.CloseTrace',
      name: 'Close trace',
      callback: () => {
        ctx.closeCurrentTrace();
      },
    });

    // Support links shown with or without a trace. The explicit sortOrders
    // keep them after support items that other plugins add without one.
    ctx.sidebar.addMenuItem({
      section: 'support',
      sortOrder: 1,
      text: 'Keyboard shortcuts',
      action: toggleHelp,
      icon: 'help',
    });
    ctx.sidebar.addMenuItem({
      section: 'support',
      sortOrder: 2,
      text: 'Documentation',
      href: ctx.embedder.documentationUrl,
      icon: 'find_in_page',
    });
    ctx.sidebar.addMenuItem({
      section: 'support',
      sortOrder: 3,
      text: 'Ask on Discord',
      href: DISCORD_URL,
      icon: 'forum',
    });
    ctx.sidebar.addMenuItem({
      section: 'support',
      sortOrder: 4,
      text: 'Report a bug',
      // A callback, because the policy can change after startup, once the
      // internal extension server answers.
      href: () => ctx.policy.bugReportUrl,
      icon: 'bug_report',
    });
  }

  // Sidebar items that act on the loaded trace. They're registered through the
  // trace, so they go away when the trace is closed.
  private addTraceSidebarItems(trace: TraceImpl) {
    const app = AppImpl.instance;
    const downloadDisabled = trace.traceInfo.downloadable
      ? false
      : 'Cannot download external trace';

    trace.sidebar.addMenuItem({
      section: 'current_trace',
      sortOrder: 50,
      text: 'Share',
      action: async () => await shareTrace(trace),
      icon: 'share',
      // The policy can change after startup, once the internal extension
      // server answers.
      hidden: () => !app.policy.enableTraceSharing,
    });
    trace.sidebar.addMenuItem({
      section: 'current_trace',
      sortOrder: 51,
      text: 'Download',
      action: async () => await downloadTrace(trace),
      icon: 'file_download',
      disabled: downloadDisabled,
    });

    // The explicit sortOrders keep these after convert items that other
    // plugins add without one.
    if (TRACECONV_ENABLED) {
      trace.sidebar.addMenuItem({
        section: 'convert_trace',
        sortOrder: 1,
        text: 'Convert to .json',
        action: async () => await convertTraceToJson(trace),
        icon: 'file_download',
        disabled: downloadDisabled,
      });
      if (trace.traceInfo.hasFtrace) {
        trace.sidebar.addMenuItem({
          section: 'convert_trace',
          sortOrder: 2,
          text: 'Convert to .systrace',
          action: async () => await convertTraceToSystrace(trace),
          icon: 'file_download',
          disabled: downloadDisabled,
        });
      }
    }

    trace.sidebar.addMenuItem({
      section: 'support',
      sortOrder: 5,
      text: () =>
        isMetatracingEnabled() ? 'Finalize metatrace' : 'Record metatrace',
      action: () => toggleMetatrace(trace.engine),
      icon: () => (isMetatracingEnabled() ? 'download' : 'fiber_smart_record'),
    });
  }

  async onTraceLoad(ctx: TraceImpl): Promise<void> {
    const app = AppImpl.instance;

    this.addTraceSidebarItems(ctx);

    // Rgister macros from settings first.
    const settingMacros = ensureExists(CoreCommands.macrosSetting).get();
    for (const macro of settingMacros) {
      ctx.commands.registerMacro(macro);
    }

    // Register the macros from extras at onTraceReady (the latest time
    // possible).
    ctx.onTraceReady.addListener(async (_) => {
      // Await the promises: we've tried to be async as long as possible but
      // now we need the extras to be loaded.
      const macros = await app.macros();
      for (const macro of macros) {
        ctx.commands.registerMacro(macro, macro.source);
      }
    });

    const queryPlugin = ctx.plugins.getPlugin(QueryPagePlugin);

    ctx.commands.registerCommand({
      id: 'dev.perfetto.RunQueryAllProcesses',
      name: 'Run query: All processes',
      callback: () => {
        queryPlugin.addQueryResultsTab({
          query: ALL_PROCESSES_QUERY,
          title: 'All Processes',
        });
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.RunQueryCpuTimeByProcess',
      name: 'Run query: CPU time by process',
      callback: () => {
        queryPlugin.addQueryResultsTab({
          query: CPU_TIME_FOR_PROCESSES,
          title: 'CPU time by process',
        });
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.RunQueryCyclesByStateByCpu',
      name: 'Run query: cycles by p-state by CPU',
      callback: () => {
        queryPlugin.addQueryResultsTab({
          query: CYCLES_PER_P_STATE_PER_CPU,
          title: 'Cycles by p-state by CPU',
        });
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.RunQueryCyclesByCpuByProcess',
      name: 'Run query: CPU Time by CPU by process',
      callback: () => {
        queryPlugin.addQueryResultsTab({
          query: CPU_TIME_BY_CPU_BY_PROCESS,
          title: 'CPU time by CPU by process',
        });
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.RunQueryHeapGraphBytesPerType',
      name: 'Run query: heap graph bytes per type',
      callback: () => {
        queryPlugin.addQueryResultsTab({
          query: HEAP_GRAPH_BYTES_PER_TYPE,
          title: 'Heap graph bytes per type',
        });
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.DebugSqlPerformance',
      name: 'Debug SQL performance',
      callback: () => {
        queryPlugin.addQueryResultsTab({
          query: SQL_STATS,
          title: 'Recent SQL queries',
        });
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.UnpinAllTracks',
      name: 'Unpin all pinned tracks',
      callback: () => {
        const workspace = ctx.currentWorkspace;
        workspace.pinnedTracks.forEach((t) => workspace.unpinTrack(t));
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.ExpandAllGroups',
      name: 'Expand all track groups',
      callback: () => {
        ctx.currentWorkspace.flatTracks.forEach((track) => track.expand());
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.CollapseAllGroups',
      name: 'Collapse all track groups',
      callback: () => {
        ctx.currentWorkspace.flatTracks.forEach((track) => track.collapse());
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.PanToTimestamp',
      name: 'Pan to timestamp',
      callback: (tsRaw: unknown) => {
        const ts = getOrPromptForTimestamp(tsRaw);
        if (ts !== undefined) {
          ctx.timeline.panIntoView(ts, {align: 'center'});
        }
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.MarkTimestamp',
      name: 'Mark timestamp',
      callback: (tsRaw: unknown) => {
        const ts = getOrPromptForTimestamp(tsRaw);
        if (ts !== undefined) {
          ctx.notes.addNote({
            timestamp: ts,
          });
        }
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.ShowCurrentSelectionTab',
      name: 'Show current selection tab',
      callback: () => {
        ctx.tabs.showTab('current_selection');
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.CreateWorkspace',
      name: 'Create new empty workspace',
      callback: async (rawName: unknown) => {
        const workspaces = ctx.workspaces;
        if (workspaces === undefined) return; // No trace loaded.
        const name =
          typeof rawName === 'string'
            ? rawName
            : await ctx.omnibox.prompt('Give it a name...');
        if (name === undefined || name === '') return;
        workspaces.createEmptyWorkspace(name);
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.CreateWorkspaceAndSwitch',
      name: 'Create new empty workspace and switch to it',
      callback: async (rawName: unknown) => {
        const workspaces = ctx.workspaces;
        if (workspaces === undefined) return; // No trace loaded.
        const name =
          typeof rawName === 'string'
            ? rawName
            : await ctx.omnibox.prompt('Give it a name...');
        if (name === undefined || name === '') return;
        workspaces.switchWorkspace(workspaces.createEmptyWorkspace(name));
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.SwitchWorkspace',
      name: 'Switch to workspace',
      callback: async (rawName: unknown) => {
        const workspaces = ctx.workspaces;
        if (workspaces === undefined) return; // No trace loaded.
        const workspace =
          workspaces.all.find((x) => x.title === rawName) ??
          (await ctx.omnibox.prompt('Choose a workspace...', {
            values: workspaces.all,
            getName: (ws) => ws.title,
          }));
        if (workspace) {
          workspaces.switchWorkspace(workspace);
        }
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.SetTimestampFormat',
      name: 'Set timestamp and duration format',
      callback: async () => {
        const TF = TimestampFormat;
        const {start, unixOffset, tzOffMin} = ctx.traceInfo;
        const localTimeZone = formatTimezone(
          getLocalTimezoneOffsetMins(Time.toDate(start, unixOffset)),
        );
        const timeZone = formatTimezone(tzOffMin);
        const result = await ctx.omnibox.prompt('Select format...', {
          values: [
            {format: TF.Timecode, name: 'Timecode'},
            {format: TF.UTC, name: 'Realtime (UTC)'},
            {format: TF.Local, name: `Realtime (Local - ${localTimeZone})`},
            {format: TF.TraceTz, name: `Realtime (Trace TZ - ${timeZone})`},
            {format: TF.Seconds, name: 'Seconds'},
            {format: TF.Milliseconds, name: 'Milliseconds'},
            {format: TF.Microseconds, name: 'Microseconds'},
            {format: TF.TraceNs, name: 'Trace nanoseconds'},
            {
              format: TF.TraceNsLocale,
              name: 'Trace nanoseconds (with locale-specific formatting)',
            },
            {format: TF.CustomTimezone, name: 'Custom Timezone'},
          ],
          getName: (x) => x.name,
        });
        if (!result) return;

        if (result.format === TF.CustomTimezone) {
          const result = await ctx.omnibox.prompt('Select format...', {
            values: Object.entries(timezoneOffsetMap),
            getName: ([key]) => key,
          });

          if (!result) return;
          ctx.timeline.timezoneOverride.set(result[0]);
        }

        ctx.timeline.timestampFormat = result.format;
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.SetDurationPrecision',
      name: 'Set duration precision',
      callback: async () => {
        const DF = DurationPrecision;
        const result = await ctx.omnibox.prompt(
          'Select duration precision mode...',
          {
            values: [
              {format: DF.Full, name: 'Full'},
              {format: DF.HumanReadable, name: 'Human readable'},
            ],
            getName: (x) => x.name,
          },
        );
        result && (ctx.timeline.durationPrecision = result.format);
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.TogglePerformanceMetrics',
      name: 'Toggle performance metrics',
      callback: () => (ctx.perfDebugging.enabled = !ctx.perfDebugging.enabled),
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.ShareTrace',
      name: 'Share trace',
      callback: () => shareTrace(ctx),
    });
    ctx.commands.registerCommand({
      id: 'dev.perfetto.SearchNext',
      name: 'Go to next search result',
      callback: () => {
        ctx.search.stepForward();
      },
      defaultHotkey: 'Enter',
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.SearchPrev',
      name: 'Go to previous search result',
      callback: () => {
        ctx.search.stepBackwards();
      },
      defaultHotkey: 'Shift+Enter',
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.RunQuery',
      name: 'Runs a SQL query',
      callback: async (rawSql: unknown) => {
        const query =
          typeof rawSql === 'string'
            ? rawSql
            : await ctx.omnibox.prompt('Enter SQL...');
        if (!query) {
          return;
        }
        await ctx.engine.query(query);
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.RunQueryAndShowTab',
      name: 'Runs an SQL query and opens results in a tab',
      callback: async (queryArg: unknown, titleArg?: unknown) => {
        const query =
          typeof queryArg === 'string'
            ? queryArg
            : await ctx.omnibox.prompt('Enter SQL...');
        if (!query) {
          return;
        }

        const title = typeof titleArg === 'string' ? titleArg : 'Command Query';

        ctx.plugins.getPlugin(QueryPagePlugin).addQueryResultsTab({
          query,
          title,
        });
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.SwitchToSearchMode',
      name: 'Switch to search mode',
      callback: () => ctx.omnibox.setMode(OmniboxMode.Search),
      defaultHotkey: '/',
    });
    ctx.commands.registerCommand({
      id: 'dev.perfetto.CopyTimeWindow',
      name: `Copy selected time window to clipboard`,
      callback: async () => {
        const window = await getTimeSpanOfSelectionOrVisibleWindow(ctx);
        const query = `ts >= ${window.start} and ts < ${window.end}`;
        copyToClipboard(query);
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.FocusSelection',
      name: 'Focus current selection',
      callback: () => ctx.selection.scrollToSelection('focus'),
      defaultHotkey: 'F',
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.Deselect',
      name: 'Deselect',
      callback: () => {
        ctx.selection.clearSelection();
      },
      defaultHotkey: 'Escape',
    });

    // Provides a test bed for resolving events using a SQL table name and ID
    // which is used in deep-linking, amongst other places.
    ctx.commands.registerCommand({
      id: 'dev.perfetto.SelectEventByTableNameAndId',
      name: 'Select event by table name and ID',
      callback: async () => {
        const rootTableName = await ctx.omnibox.prompt('Enter table name');
        if (rootTableName === undefined) return;

        const id = await ctx.omnibox.prompt('Enter ID');
        if (id === undefined) return;

        const num = Number(id);
        if (!isFinite(num)) return; // Rules out NaN or +-Infinity

        ctx.selection.selectSqlEvent(rootTableName, num, {
          scrollToSelection: true,
        });
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.SelectAll',
      name: 'Select all',
      callback: () => {
        // This is a dual state command:
        // - If one ore more tracks are already area selected, expand the time
        //   range to include the entire trace, but keep the selection on just
        //   these tracks.
        // - If nothing is selected, or all selected tracks are entirely
        //   selected, then select the entire trace. This allows double tapping
        //   Ctrl+A to select the entire track, then select the entire trace.
        let tracksToSelect: ReadonlyArray<string>;
        const selection = ctx.selection.selection;
        if (selection.kind === 'area') {
          // Something is already selected, let's see if it covers the entire
          // span of the trace or not
          const coversEntireTimeRange =
            ctx.traceInfo.start === selection.start &&
            ctx.traceInfo.end === selection.end;
          if (!coversEntireTimeRange) {
            // If the current selection is an area which does not cover the
            // entire time range, preserve the list of selected tracks and
            // expand the time range.
            tracksToSelect = selection.trackUris;
          } else {
            // If the entire time range is already covered, update the selection
            // to cover all tracks.
            tracksToSelect = ctx.currentWorkspace.flatTracks
              .map((t) => t.uri)
              .filter((uri) => uri !== undefined);
          }
        } else {
          // If the current selection is not an area, select all.
          tracksToSelect = ctx.currentWorkspace.flatTracks
            .map((t) => t.uri)
            .filter((uri) => uri !== undefined);
        }
        const {start, end} = ctx.traceInfo;
        ctx.selection.selectArea({
          start,
          end,
          trackUris: tracksToSelect,
        });
      },
      defaultHotkey: 'Mod+A',
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.ConvertSelectionToArea',
      name: 'Convert selection to area selection',
      callback: () => {
        const selection = ctx.selection.selection;
        const range = ctx.selection.getTimeSpanOfSelection();
        if (selection.kind === 'track_event' && range) {
          ctx.selection.selectArea({
            start: range.start,
            end: range.end,
            trackUris: [selection.trackUri],
          });
        }
      },
      defaultHotkey: 'R',
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.CopyPinnedToWorkspace',
      name: 'Copy pinned tracks to workspace',
      callback: async () => {
        const pinnedTracks = ctx.currentWorkspace.pinnedTracks;
        if (!pinnedTracks.length) {
          window.alert('No pinned tracks to copy');
          return;
        }

        const ws = await this.selectWorkspace(ctx, 'Pinned tracks');
        if (!ws) return;

        for (const pinnedTrack of pinnedTracks) {
          const clone = pinnedTrack.clone();
          ws.addChildLast(clone);
        }
        ctx.workspaces.switchWorkspace(ws);
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.CopyFilteredToWorkspace',
      name: 'Copy filtered tracks to workspace',
      callback: async () => {
        // Copies all filtered tracks as a flat list to a new workspace. This
        // means parents are not included.
        const tracks = ctx.currentWorkspace.flatTracks.filter((track) =>
          trackMatchesFilter(ctx, track),
        );

        if (!tracks.length) {
          window.alert('No filtered tracks to copy');
          return;
        }

        const ws = await this.selectWorkspace(ctx, 'Filtered tracks');
        if (!ws) return;

        for (const track of tracks) {
          const clone = track.clone();
          ws.addChildLast(clone);
        }
        ctx.workspaces.switchWorkspace(ws);
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.CopySelectedTracksToWorkspace',
      name: 'Copy selected tracks to workspace',
      callback: async () => {
        const selection = ctx.selection.selection;

        if (selection.kind !== 'area' || selection.trackUris.length === 0) {
          window.alert('No selected tracks to copy');
          return;
        }

        const workspace = await this.selectWorkspace(ctx);
        if (!workspace) return;

        for (const uri of selection.trackUris) {
          const node = ctx.currentWorkspace.getTrackByUri(uri);
          if (!node) continue;
          const newNode = node.clone();
          workspace.addChildLast(newNode);
        }
        ctx.workspaces.switchWorkspace(workspace);
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.Quicksave',
      name: 'Quicksave UI state to localStorage',
      callback: () => {
        const state = serializeAppState(ctx);
        const json = JsonSerialize(state);
        localStorage.setItem(QUICKSAVE_LOCALSTORAGE_KEY, json);
      },
    });

    ctx.commands.registerCommand({
      id: 'dev.perfetto.Quickload',
      name: 'Quickload UI state from the localStorage',
      callback: () => {
        const json = localStorage.getItem(QUICKSAVE_LOCALSTORAGE_KEY);
        if (json === null) {
          showModal({
            title: 'Nothing saved in the quicksave slot',
            buttons: [{text: 'Dismiss'}],
          });
          return;
        }
        const parsed = JSON.parse(json);
        const state = parseAppState(parsed);
        if (state.ok) {
          deserializeAppStatePhase1(state.value, ctx);
          deserializeAppStatePhase2(state.value, ctx);
        }
      },
    });

    ctx.commands.registerCommand({
      id: `dev.perfetto.RestoreDefaults`,
      name: 'Reset all flags back to default values',
      callback: () => {
        featureFlags.resetAll();
        window.location.reload();
      },
    });
  }

  // Selects a workspace or creates a new one.
  private async selectWorkspace(
    trace: TraceImpl,
    newWorkspaceName = 'Untitled workspace',
  ): Promise<Workspace | undefined> {
    const options = trace.workspaces.all
      .filter((ws) => ws.userEditable)
      .map((ws) => ({title: ws.title, fn: () => ws}))
      .concat([
        {
          title: 'New workspace...',
          fn: () => trace.workspaces.createEmptyWorkspace(newWorkspaceName),
        },
      ]);

    const result = await trace.omnibox.prompt('Select a workspace...', {
      values: options,
      getName: (ws) => ws.title,
    });

    if (!result) return undefined;
    return result.fn();
  }
}

function promptForTimestamp(message: string): time | undefined {
  const tsStr = window.prompt(message);
  if (tsStr !== null) {
    try {
      return Time.fromRaw(BigInt(tsStr));
    } catch {
      window.alert(`${tsStr} is not an integer`);
    }
  }
  return undefined;
}

function onInputElementFileSelectionChanged(e: Event) {
  if (!(e.target instanceof HTMLInputElement)) {
    throw new Error('Not an input element');
  }
  if (!e.target.files) return;
  const files = Array.from(e.target.files);
  // Reset the value so onchange will be fired with the same file.
  e.target.value = '';

  AppImpl.instance.analytics.logEvent({
    kind: 'action',
    category: 'Trace Actions',
    action: 'Open trace from file',
  });
  openTraceFiles(files);
}
