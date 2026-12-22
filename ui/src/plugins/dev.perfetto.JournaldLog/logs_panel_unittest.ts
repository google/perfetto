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
import {okResult} from '../../base/result';
import {Time, TimeSpan} from '../../base/time';
import type {Trace} from '../../public/trace';
import type {Engine} from '../../trace_processor/engine';
import type {QueryResult} from '../../trace_processor/query_result';
import {
  JournaldLogPanel,
  type JournaldLogFilteringCriteria,
  type JournaldLogPanelAttrs,
} from './logs_panel';

const flushPromises = () => new Promise((resolve) => setTimeout(resolve, 0));

interface FakeEngineState {
  readonly engine: Engine;
  readonly activeTables: Set<string>;
  readonly createdTables: string[];
  readonly droppedTables: string[];
  readonly queriedTables: string[];
}

function createFakeEngineState(): FakeEngineState {
  const activeTables = new Set<string>();
  const createdTables: string[] = [];
  const droppedTables: string[] = [];
  const queriedTables: string[] = [];

  const emptyResult = {
    iter: () => ({valid: () => false, next: () => {}}),
    firstRow: () => ({totalEvents: 0}),
  } as unknown as QueryResult;

  const engine = {
    query: async (sql: string): Promise<QueryResult> => {
      const createMatch = sql.match(/CREATE PERFETTO TABLE (\S+) AS/i);
      if (createMatch !== null) {
        const tableName = createMatch[1]!;
        if (activeTables.has(tableName)) {
          throw new Error(`table ${tableName} already exists`);
        }
        activeTables.add(tableName);
        createdTables.push(tableName);
        return emptyResult;
      }

      const dropMatch = sql.match(/DROP TABLE(?:\s+IF EXISTS)?\s+(\S+)/i);
      if (dropMatch !== null) {
        const tableName = dropMatch[1]!;
        activeTables.delete(tableName);
        droppedTables.push(tableName);
        return emptyResult;
      }

      const fromMatch = sql.match(/\bfrom\s+(\S+)/i);
      if (fromMatch !== null) {
        const tableName = fromMatch[1]!;
        if (!activeTables.has(tableName)) {
          throw new Error(`no such table: ${tableName}`);
        }
        queriedTables.push(tableName);
        if (sql.includes('count(*) as totalEvents')) {
          return {
            firstRow: () => ({totalEvents: 1}),
          } as unknown as QueryResult;
        }
        return {
          iter: () => {
            let done = false;
            return {
              valid: () => !done,
              next: () => {
                done = true;
              },
              id: 1,
              ts: 100n,
              pid: 10n,
              tid: 11n,
              prio: 6,
              upid: 1,
              utid: 2,
              tag: 'systemd',
              msg: 'started',
              isMsgHighlighted: 0,
              isProcessHighlighted: 0,
              processName: 'systemd',
              systemdUnit: 'init.scope',
            };
          },
        } as unknown as QueryResult;
      }

      return emptyResult;
    },
    tryQuery: async (sql: string) => {
      return okResult(await engine.query(sql));
    },
  } as unknown as Engine;

  return {engine, activeTables, createdTables, droppedTables, queriedTables};
}

function createAttrs(
  engine: Engine,
  filter: JournaldLogFilteringCriteria,
): JournaldLogPanelAttrs {
  const trace = {
    engine,
    timeline: {
      visibleWindow: {
        toTimeSpan: () => new TimeSpan(Time.fromRaw(0n), Time.fromRaw(1000n)),
      },
    },
  } as unknown as Trace;
  return {
    trace,
    filter,
    onFilterChange: () => {},
  };
}

describe('JournaldLog LogPanel', () => {
  test('uses unique temp tables across filter changes and disposes old tables', async () => {
    const state = createFakeEngineState();
    const filter1: JournaldLogFilteringCriteria = {
      minimumLevel: 7,
      tags: [],
      textEntry: '',
      hideNonMatching: false,
    };
    const filter2: JournaldLogFilteringCriteria = {
      ...filter1,
      minimumLevel: 3,
    };

    const attrs1 = createAttrs(state.engine, filter1);
    const panel = new JournaldLogPanel({
      attrs: attrs1,
    } as m.CVnode<JournaldLogPanelAttrs>);

    // Initial render schedules viewQuery creation.
    panel.view({attrs: attrs1} as m.CVnode<JournaldLogPanelAttrs>);
    await flushPromises();

    // Second render schedules entriesQuery reading from the first table.
    panel.view({attrs: attrs1} as m.CVnode<JournaldLogPanelAttrs>);
    await flushPromises();

    expect(state.createdTables).toHaveLength(1);
    const firstTable = state.createdTables[0]!;
    expect(state.activeTables).toEqual(new Set([firstTable]));
    expect(state.queriedTables).toEqual([firstTable, firstTable]);

    // Filter change creates a new table before dropping the old one; no collision.
    const attrs2 = createAttrs(state.engine, filter2);
    panel.view({attrs: attrs2} as m.CVnode<JournaldLogPanelAttrs>);
    await flushPromises();
    await flushPromises();

    expect(state.createdTables).toHaveLength(2);
    const secondTable = state.createdTables[1]!;
    expect(secondTable).not.toBe(firstTable);
    expect(state.droppedTables).toEqual([firstTable]);
    expect(state.activeTables).toEqual(new Set([secondTable]));

    // Subsequent render reads entries from the second table.
    panel.view({attrs: attrs2} as m.CVnode<JournaldLogPanelAttrs>);
    await flushPromises();
    expect(state.queriedTables.slice(-2)).toEqual([secondTable, secondTable]);

    // Disposing the panel cleans up the remaining table.
    panel.onremove();
    await flushPromises();
    expect(state.activeTables.size).toBe(0);
    expect(state.droppedTables).toEqual([firstTable, secondTable]);
  });
});
