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

import m from 'mithril';
import {z} from 'zod';
import {HSLColor} from '../../base/color';
import {getColorForSlice, makeColorScheme} from '../../components/colorizer';
import {QUERY_COUNTER_TRACK_RENDERER} from '../../components/tracks/query_counter_track';
import {QUERY_SLICE_TRACK_RENDERER} from '../../components/tracks/query_slice_track';
import {SliceTrack} from '../../components/tracks/slice_track';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
} from '../../public/track';
import {TrackNode} from '../../public/workspace';
import {SourceDataset} from '../../trace_processor/dataset';
import {LONG, NUM, STR} from '../../trace_processor/query_result';

export const EXAMPLE_CUSTOM_COLOR_SLICE_PARAMS_SCHEMA = z.object({
  mode: z.enum(['arg', 'fixedRed']),
});

export type ExampleCustomColorSliceParams = z.infer<
  typeof EXAMPLE_CUSTOM_COLOR_SLICE_PARAMS_SCHEMA
>;

export const EXAMPLE_CUSTOM_COLOR_SLICE_RENDERER = defineTrackRendererId(
  'com.example.Tracks.CustomColorSlice',
  EXAMPLE_CUSTOM_COLOR_SLICE_PARAMS_SCHEMA,
);

export const EXAMPLE_HELP_TEXT_SLICE_PARAMS_SCHEMA = z.object({});

export type ExampleHelpTextSliceParams = z.infer<
  typeof EXAMPLE_HELP_TEXT_SLICE_PARAMS_SCHEMA
>;

export const EXAMPLE_HELP_TEXT_SLICE_RENDERER = defineTrackRendererId(
  'com.example.Tracks.HelpTextSlice',
  EXAMPLE_HELP_TEXT_SLICE_PARAMS_SCHEMA,
);

export const EXAMPLE_HELP_TEXT_GROUP_PARAMS_SCHEMA = z.object({});

export type ExampleHelpTextGroupParams = z.infer<
  typeof EXAMPLE_HELP_TEXT_GROUP_PARAMS_SCHEMA
>;

export const EXAMPLE_HELP_TEXT_GROUP_RENDERER = defineTrackRendererId(
  'com.example.Tracks.HelpTextGroup',
  EXAMPLE_HELP_TEXT_GROUP_PARAMS_SCHEMA,
);

function registerExampleTrackRenderers(trace: Trace): void {
  if (
    trace.tracks.getTrackRenderer(EXAMPLE_CUSTOM_COLOR_SLICE_RENDERER.id) ===
    undefined
  ) {
    trace.tracks.registerTrackRenderer(
      defineTrackComponent<ExampleCustomColorSliceParams>({
        id: EXAMPLE_CUSTOM_COLOR_SLICE_RENDERER.id,
        schema: EXAMPLE_CUSTOM_COLOR_SLICE_PARAMS_SCHEMA,
        pluginId: 'com.example.Tracks',
        createInstance: ({
          trackKey,
        }): TrackComponentInstance<ExampleCustomColorSliceParams> => {
          const exampleSchema = {
            id: NUM,
            ts: LONG,
            dur: LONG,
            name: STR,
            arg: STR,
          };
          let currentParams: ExampleCustomColorSliceParams | undefined;
          let sliceTrack: SliceTrack<typeof exampleSchema> | undefined;

          const getTrack = (
            params: ExampleCustomColorSliceParams,
          ): SliceTrack<typeof exampleSchema> => {
            if (
              sliceTrack === undefined ||
              currentParams?.mode !== params.mode
            ) {
              sliceTrack?.[Symbol.dispose]();
              currentParams = params;
              sliceTrack = SliceTrack.create({
                trace,
                uri: trackKey,
                dataset: new SourceDataset({
                  src: 'example_events',
                  schema: exampleSchema,
                }),
                colorizer:
                  params.mode === 'arg'
                    ? (row) => getColorForSlice(row.arg)
                    : () => makeColorScheme(new HSLColor({h: 0, s: 50, l: 50})),
              });
            }
            return sliceTrack;
          };

          return {
            render(ctx, params) {
              return getTrack(params).render(ctx);
            },
            getHeight(params) {
              return getTrack(params).getHeight();
            },
            getSliceVerticalBounds(depth, params) {
              return getTrack(params).getSliceVerticalBounds(depth);
            },
            getTrackShellButtons(params) {
              return getTrack(params).getTrackShellButtons();
            },
            onMouseMove(event, params) {
              getTrack(params).onMouseMove(event);
            },
            onMouseClick(event, params) {
              return getTrack(params).onMouseClick(event);
            },
            onMouseDoubleClick(event, params) {
              return getTrack(params).onMouseDoubleClick(event);
            },
            onMouseOut(params) {
              getTrack(params).onMouseOut();
            },
            renderTooltip(params) {
              return getTrack(params).renderTooltip();
            },
            getSnapPoint(targetTime, thresholdPx, timescale, params) {
              return getTrack(params).getSnapPoint(
                targetTime,
                thresholdPx,
                timescale,
              );
            },
            [Symbol.dispose]() {
              sliceTrack?.[Symbol.dispose]();
              sliceTrack = undefined;
            },
          };
        },
      }),
    );
  }

  if (
    trace.tracks.getTrackRenderer(EXAMPLE_HELP_TEXT_SLICE_RENDERER.id) ===
    undefined
  ) {
    trace.tracks.registerTrackRenderer(
      defineTrackComponent<ExampleHelpTextSliceParams>({
        id: EXAMPLE_HELP_TEXT_SLICE_RENDERER.id,
        schema: EXAMPLE_HELP_TEXT_SLICE_PARAMS_SCHEMA,
        pluginId: 'com.example.Tracks',
        description: () => [
          'This track demonstrates how to add help text.',
          m('br'),
          'Use Mithril vnodes for formatting.',
        ],
        createInstance: ({
          trackKey,
        }): TrackComponentInstance<ExampleHelpTextSliceParams> => {
          const sliceTrack = SliceTrack.create({
            trace,
            uri: trackKey,
            dataset: new SourceDataset({
              src: 'example_events',
              schema: {
                id: NUM,
                ts: LONG,
                dur: LONG,
                name: STR,
              },
            }),
          });
          return {
            render(ctx) {
              return sliceTrack.render(ctx);
            },
            getHeight() {
              return sliceTrack.getHeight();
            },
            getSliceVerticalBounds(depth) {
              return sliceTrack.getSliceVerticalBounds(depth);
            },
            getTrackShellButtons() {
              return sliceTrack.getTrackShellButtons();
            },
            onMouseMove(event) {
              sliceTrack.onMouseMove(event);
            },
            onMouseClick(event) {
              return sliceTrack.onMouseClick(event);
            },
            onMouseDoubleClick(event) {
              return sliceTrack.onMouseDoubleClick(event);
            },
            onMouseOut() {
              sliceTrack.onMouseOut();
            },
            renderTooltip() {
              return sliceTrack.renderTooltip();
            },
            getSnapPoint(targetTime, thresholdPx, timescale) {
              return sliceTrack.getSnapPoint(
                targetTime,
                thresholdPx,
                timescale,
              );
            },
            [Symbol.dispose]() {
              sliceTrack[Symbol.dispose]();
            },
          };
        },
      }),
    );
  }

  if (
    trace.tracks.getTrackRenderer(EXAMPLE_HELP_TEXT_GROUP_RENDERER.id) ===
    undefined
  ) {
    trace.tracks.registerTrackRenderer(
      defineTrackComponent<ExampleHelpTextGroupParams>({
        id: EXAMPLE_HELP_TEXT_GROUP_RENDERER.id,
        schema: EXAMPLE_HELP_TEXT_GROUP_PARAMS_SCHEMA,
        pluginId: 'com.example.Tracks',
        description: () => [
          'This is a group track with some help text.',
          m('br'),
          'Use Mithril vnodes for formatting.',
        ],
        createInstance:
          (): TrackComponentInstance<ExampleHelpTextGroupParams> => ({
            render: () => {},
          }),
      }),
    );
  }
}

export default class implements PerfettoPlugin {
  static readonly id = 'com.example.Tracks';
  static readonly description =
    'Example plugin showcasing different ways to create tracks.';

  async onTraceLoad(trace: Trace): Promise<void> {
    registerExampleTrackRenderers(trace);
    await createDummyData(trace);
    await addBasicSliceTrack(trace);
    await addFilteredSliceTrack(trace);
    await addSliceTrackWithCustomColorizer(trace);
    await addInstantTrack(trace);
    await addFlatSliceTrack(trace);
    await addFixedColorSliceTrack(trace);
    await addNestedTrackGroup(trace);
    addTracksWithHelpText(trace);
    await addIncompleteSlicesTrack(trace);
    await addCounterTracks(trace);
  }
}

// Helper function to create a dummy table with sample slice data.
async function createDummyData(trace: Trace) {
  const traceStartTime = trace.traceInfo.start;
  const traceDur = trace.traceInfo.end - trace.traceInfo.start;
  const tableName = 'example_events';

  await trace.engine.tryQuery(`drop table if exists ${tableName}`);
  await trace.engine.query(`
      create table ${tableName} (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        name TEXT,
        ts INTEGER,
        dur INTEGER,
        arg TEXT
      );

      insert into ${tableName} (name, ts, dur, arg)
      values
        ('Foo', ${traceStartTime}, ${traceDur}, 'aaa'),
        ('Bar', ${traceStartTime}, ${traceDur / 2n}, 'bbb'),
        ('Baz', ${traceStartTime}, ${traceDur / 3n}, 'aaa'),
        ('Qux', ${traceStartTime + traceDur / 2n}, ${traceDur / 2n}, 'bbb')
      ;
    `);
}

// Example 1: A basic slice track showing all data from the table.
async function addBasicSliceTrack(trace: Trace): Promise<void> {
  trace.defaultWorkspace.addChildInOrder(
    new TrackNode({
      name: 'All Example Events',
      renderer: QUERY_SLICE_TRACK_RENDERER.bind({
        sqlSource: 'example_events',
        hasId: true,
        hasDur: true,
        hasName: true,
      }),
    }),
  );
}

// Example 2: A simple slice track filtering data from an existing table.
async function addFilteredSliceTrack(trace: Trace): Promise<void> {
  trace.defaultWorkspace.addChildInOrder(
    new TrackNode({
      name: 'Slices starting with "B"',
      renderer: QUERY_SLICE_TRACK_RENDERER.bind({
        sqlSource: `
          select
            id,
            ts,
            dur,
            name
          from example_events
          where name glob 'B*'
        `,
        hasId: true,
        hasDur: true,
        hasName: true,
      }),
    }),
  );
}

// Example 3: A slice track using a custom colorizer based on arguments.
async function addSliceTrackWithCustomColorizer(trace: Trace): Promise<void> {
  trace.defaultWorkspace.addChildInOrder(
    new TrackNode({
      name: 'Slices colorized by arg',
      renderer: EXAMPLE_CUSTOM_COLOR_SLICE_RENDERER.bind({mode: 'arg'}),
    }),
  );
}

// Example 4: An instant track (no durations).
async function addInstantTrack(trace: Trace): Promise<void> {
  trace.defaultWorkspace.addChildInOrder(
    new TrackNode({
      name: 'Instant Events',
      renderer: QUERY_SLICE_TRACK_RENDERER.bind({
        sqlSource: 'example_events',
        hasId: true,
        hasDur: false,
        hasName: true,
      }),
    }),
  );
}

// Example 5: A slice track with explicit depth (rendered flat).
async function addFlatSliceTrack(trace: Trace): Promise<void> {
  trace.defaultWorkspace.addChildInOrder(
    new TrackNode({
      name: 'Flat Slices (Depth 0)',
      renderer: QUERY_SLICE_TRACK_RENDERER.bind({
        sqlSource: 'select 0 as depth, * from example_events',
        hasId: true,
        hasDur: true,
        hasName: true,
        hasDepth: true,
      }),
    }),
  );
}

// Example 6: A slice track with a fixed color scheme.
async function addFixedColorSliceTrack(trace: Trace): Promise<void> {
  trace.defaultWorkspace.addChildInOrder(
    new TrackNode({
      name: 'Fixed Color Slices (Red)',
      renderer: EXAMPLE_CUSTOM_COLOR_SLICE_RENDERER.bind({mode: 'fixedRed'}),
    }),
  );
}

// Example 7: Creating a nested group of tracks in the workspace.
async function addNestedTrackGroup(trace: Trace): Promise<void> {
  const basicBinding = QUERY_SLICE_TRACK_RENDERER.bind({
    sqlSource: 'example_events',
    hasId: true,
    hasDur: true,
    hasName: true,
  });

  // Create track nodes for the hierarchy
  const trackRoot = new TrackNode({
    name: 'Nested Track Group',
  });
  const track1 = new TrackNode({
    name: 'Nested 1',
    renderer: basicBinding,
  });
  const track2 = new TrackNode({
    name: 'Nested 2',
    renderer: basicBinding,
  });
  const track11 = new TrackNode({
    name: 'Nested 1.1',
    renderer: basicBinding,
  });
  const track12 = new TrackNode({
    name: 'Nested 1.2',
    renderer: basicBinding,
  });
  const track121 = new TrackNode({
    name: 'Nested 1.2.1',
    renderer: basicBinding,
  });
  const track21 = new TrackNode({
    name: 'Nested 2.1',
    renderer: basicBinding,
  });

  // Build the hierarchy
  trace.defaultWorkspace.addChildInOrder(trackRoot);
  trackRoot.addChildLast(track1);
  trackRoot.addChildLast(track2);
  track1.addChildLast(track11);
  track1.addChildLast(track12);
  track12.addChildLast(track121);
  track2.addChildLast(track21);

  // Example commands demonstrating workspace manipulation with nested tracks
  trace.commands.registerCommand({
    id: 'com.example.CloneNestedGroupToNewWorkspace',
    name: 'Clone nested group to new workspace',
    callback: () => {
      const ws = trace.workspaces.createEmptyWorkspace('New workspace');
      // Clone only the group node (shallow clone)
      ws.addChildLast(trackRoot.clone());
      trace.workspaces.switchWorkspace(ws);
    },
  });

  trace.commands.registerCommand({
    id: 'com.example.DeepCloneNestedGroupToNewWorkspace',
    name: 'Clone nested group and children to new workspace',
    callback: () => {
      const ws = trace.workspaces.createEmptyWorkspace('Deep workspace');
      // Clone the group node and all its descendants (deep clone)
      ws.addChildLast(trackRoot.clone(true));
      trace.workspaces.switchWorkspace(ws);
    },
  });
}

function addTracksWithHelpText(trace: Trace) {
  const groupNode = addGroupWithHelpText(trace);
  groupNode.addChildLast(
    new TrackNode({
      name: 'Track with Help Text',
      renderer: EXAMPLE_HELP_TEXT_SLICE_RENDERER.bind({}),
    }),
  );
}

function addGroupWithHelpText(trace: Trace) {
  const groupNode = new TrackNode({
    name: 'Group with Help Text',
    renderer: EXAMPLE_HELP_TEXT_GROUP_RENDERER.bind({}),
  });
  trace.defaultWorkspace.addChildInOrder(groupNode);
  return groupNode;
}

// Example 8: A track with incomplete slices (dur = -1) at various depth levels.
async function addIncompleteSlicesTrack(trace: Trace): Promise<void> {
  const traceStartTime = trace.traceInfo.start;
  const traceDur = trace.traceInfo.end - trace.traceInfo.start;
  const tableName = 'incomplete_events';

  // Create a table with incomplete slices at different depths
  await trace.engine.tryQuery(`drop table if exists ${tableName}`);
  await trace.engine.query(`
    create table ${tableName} (
      id INTEGER PRIMARY KEY AUTOINCREMENT,
      name TEXT,
      ts INTEGER,
      dur INTEGER,
      depth INTEGER
    );

    insert into ${tableName} (name, ts, dur, depth)
    values
      -- Complete slices for context
      ('Complete 0', ${traceStartTime}, ${traceDur / 4n}, 0),
      ('Complete 1', ${traceStartTime + traceDur / 3n}, ${traceDur / 4n}, 1),
      ('Complete 2', ${traceStartTime + traceDur / 2n}, ${traceDur / 4n}, 2),
      -- Incomplete slices (dur = -1) at various depths
      ('Incomplete at depth 0', ${traceStartTime + traceDur / 8n}, -1, 0),
      ('Incomplete at depth 1', ${traceStartTime + traceDur / 6n}, -1, 1),
      ('Incomplete at depth 2', ${traceStartTime + traceDur / 5n}, -1, 2),
      ('Incomplete at depth 3', ${traceStartTime + traceDur / 4n}, -1, 3)
    ;
  `);

  trace.defaultWorkspace.addChildInOrder(
    new TrackNode({
      name: 'Incomplete Slices (Various Depths)',
      renderer: QUERY_SLICE_TRACK_RENDERER.bind({
        sqlSource: tableName,
        hasId: true,
        hasDur: true,
        hasName: true,
        hasDepth: true,
      }),
    }),
  );
}

// Example 9: Counter tracks demonstrating different counter options.
async function addCounterTracks(trace: Trace): Promise<void> {
  const traceStartTime = trace.traceInfo.start;
  const traceDur = trace.traceInfo.end - trace.traceInfo.start;
  const tableName = 'example_counter';

  // Create a counter table with a sine wave pattern
  await trace.engine.tryQuery(`drop table if exists ${tableName}`);
  await trace.engine.query(`
    create table ${tableName} (
      id INTEGER PRIMARY KEY AUTOINCREMENT,
      ts INTEGER,
      value REAL
    );
  `);

  const numPoints = 2000;
  const values: string[] = [];
  for (let i = 0; i < numPoints; i++) {
    const ts = traceStartTime + (traceDur * BigInt(i)) / BigInt(numPoints);
    const value = 50 * Math.sin((10 * Math.PI * i) / numPoints);
    values.push(`(${ts}, ${value.toFixed(2)})`);
  }
  await trace.engine.query(`
    insert into ${tableName} (ts, value) values ${values.join(',')};
  `);

  const ws = trace.defaultWorkspace;

  ws.addChildInOrder(
    new TrackNode({
      name: 'Sine Wave Counter',
      renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
        sqlSource: `select ts, value from ${tableName}`,
      }),
    }),
  );
  ws.addChildInOrder(
    new TrackNode({
      name: 'Shared Range Counter 1',
      renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
        sqlSource: `select ts, value from ${tableName}`,
        yRangeSharingKey: 'example_shared',
      }),
    }),
  );
  ws.addChildInOrder(
    new TrackNode({
      name: 'Shared Range Counter 2',
      renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
        sqlSource: `select ts, value * 0.5 + 20 as value from ${tableName}`,
        yRangeSharingKey: 'example_shared',
      }),
    }),
  );
  ws.addChildInOrder(
    new TrackNode({
      name: 'Negative Values Counter',
      renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
        sqlSource: `select ts, value - 40 as value from ${tableName}`,
      }),
    }),
  );
  ws.addChildInOrder(
    new TrackNode({
      name: 'Negative Only Counter',
      renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
        sqlSource: `select ts, value - 100 as value from ${tableName}`,
      }),
    }),
  );
  ws.addChildInOrder(
    new TrackNode({
      name: 'Large Values Counter (~GBs)',
      renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
        sqlSource: `select ts, (value + 50) * 20000000 as value from ${tableName}`,
      }),
    }),
  );
  ws.addChildInOrder(
    new TrackNode({
      name: 'Small Values Counter (~µs)',
      renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
        sqlSource: `select ts, (value + 50) * 0.000001 as value from ${tableName}`,
      }),
    }),
  );
  ws.addChildInOrder(
    new TrackNode({
      name: 'Frequency Counter (Hz)',
      renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
        sqlSource: `select ts, (value + 50) * 30000000 as value from ${tableName}`,
        unit: 'Hz',
      }),
    }),
  );
  ws.addChildInOrder(
    new TrackNode({
      name: 'Power Counter (W)',
      renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
        sqlSource: `select ts, (value + 50) * 0.001 as value from ${tableName}`,
        unit: 'W',
      }),
    }),
  );
  ws.addChildInOrder(
    new TrackNode({
      name: 'Memory Counter (B)',
      renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
        sqlSource: `select ts, (value + 50) * 1000000 as value from ${tableName}`,
        unit: 'B',
      }),
    }),
  );
  ws.addChildInOrder(
    new TrackNode({
      name: 'Duration Counter (s)',
      renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
        sqlSource: `select ts, (value + 50) * 0.0001 as value from ${tableName}`,
        unit: 's',
      }),
    }),
  );
  ws.addChildInOrder(
    new TrackNode({
      name: 'Frame Rate Counter (fps)',
      renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
        sqlSource: `select ts, (value + 50) * 200000 as value from ${tableName}`,
        unit: 'fps',
      }),
    }),
  );
}
