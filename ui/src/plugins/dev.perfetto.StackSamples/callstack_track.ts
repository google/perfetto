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
import {valueIfAllEqual} from '../../base/array_utils';
import {Icons} from '../../base/semantic_icons';
import {getColorForSlice} from '../../components/colorizer';
import {MenuItem} from '../../widgets/menu';
import {AsyncMemo} from '../../base/async_memo';
import {uuidv4Sql} from '../../base/uuid';
import {Time, type time} from '../../base/time';
import {formatDuration} from '../../components/time_utils';
import {RECT_PATTERN_HATCHED} from '../../base/renderer';
import {SliceTrack} from '../../components/tracks/slice_track';
import type {Trace} from '../../public/trace';
import type {
  Track,
  TrackRenderContext,
  TrackRenderer,
  TrackMouseEvent,
  SnapPoint,
  TrackSetting,
  TrackSettingDescriptor,
} from '../../public/track';
import type {TrackEventSelection} from '../../public/selection';
import type {TimeScale} from '../../base/time_scale';
import {SourceDataset} from '../../trace_processor/dataset';
import {
  LONG,
  NUM,
  STR,
  type InferRowType,
} from '../../trace_processor/query_result';
import {sqlValueToSqliteString} from '../../trace_processor/sql_utils';
import {FlamechartFrameDetailsPanel} from './frame_details_panel';
import {sampleColorScheme} from './sample_colors';
import {
  STACK_SAMPLE_FLAMECHART_TRACK_KIND,
  STACK_SAMPLE_TRACK_KIND,
} from './track_kinds';

type FlamechartColorBy = 'mapping' | 'function';

const colorByDescriptor: TrackSettingDescriptor<FlamechartColorBy> = {
  name: 'Color by',
  description: 'Color frames by code mapping or function name.',
  render(setter, values) {
    const value = valueIfAllEqual(values);
    return m(MenuItem, {label: 'Color by'}, [
      m(MenuItem, {
        label: 'Mapping',
        icon: value === 'mapping' ? Icons.RadioChecked : Icons.RadioUnchecked,
        onclick: () => setter('mapping'),
      }),
      m(MenuItem, {
        label: 'Function name',
        icon: value === 'function' ? Icons.RadioChecked : Icons.RadioUnchecked,
        onclick: () => setter('function'),
      }),
    ]);
  },
};

export interface CallstackTrackConfig {
  readonly source: string;
  readonly utid: number;
  readonly upid: number | undefined;
  // The sessions whose samples make up the flamechart: those whose stacks
  // describe what the thread was doing at each sample's timestamp.
  readonly sessionIds: ReadonlyArray<number>;
  // Sessions of off-cpu samples (stack_capture "off_cpu"): each sample's stack
  // is where the thread was off-cpu, for the sample's weight in nanoseconds,
  // ending at the sample's timestamp.
  readonly offCpuSessionIds?: ReadonlyArray<number>;
}

// Time spans where the thread was not running, per the thread_state table.
interface OffCpuSpans {
  readonly starts: BigInt64Array;
  readonly ends: BigInt64Array;
}

// Translucent black, drawn hatched over the frames so that the stripes, which
// the renderer lightens, stand out against the darkened frames.
const OFF_CPU_COLOR = 0x00000059;

const ROW_SCHEMA = {
  id: NUM,
  ts: LONG,
  dur: LONG,
  depth: NUM,
  name: STR,
  sampleCount: NUM,
  category: NUM,
  mappingName: STR,
  frameId: NUM,
};

type FlamechartRow = InferRowType<typeof ROW_SCHEMA>;

// Owns sampled-stack preparation, keeping the shared SliceTrack API unchanged.
export class CallstackTrack implements TrackRenderer {
  private readonly inner: SliceTrack<typeof ROW_SCHEMA>;
  private colorBy: FlamechartColorBy = 'function';
  private readonly initializationSlot = new AsyncMemo<boolean>();
  private initializationPromise?: Promise<void>;
  private initialized = false;
  private readonly tableName = `__flamechart_runs_${uuidv4Sql()}`;
  private offCpu: OffCpuSpans = {
    starts: new BigInt64Array(0),
    ends: new BigInt64Array(0),
  };

  constructor(
    private readonly trace: Trace,
    uri: string,
    private readonly config: CallstackTrackConfig,
  ) {
    this.inner = SliceTrack.create({
      trace,
      uri,
      dataset: new SourceDataset({schema: ROW_SCHEMA, src: this.tableName}),
      sliceLayout: {collapsed: false},
      getKey: () => this.colorBy,
      colorizer: (row: FlamechartRow) =>
        this.colorBy === 'function'
          ? getColorForSlice(row.name, {stripTrailingDigits: false})
          : sampleColorScheme(row.category, row.mappingName),
      tooltip: (slice) => {
        return [
          m('div', slice.row.name),
          m(
            'div',
            slice.row.dur === -1n
              ? 'Incomplete (sampled)'
              : `${formatDuration(trace, slice.row.dur)} (sampled)`,
          ),
          m('div', `${slice.row.sampleCount} samples`),
        ];
      },
      detailsPanel: (row: FlamechartRow) => {
        return new FlamechartFrameDetailsPanel(trace, {
          frameId: row.frameId,
          name: row.name,
          ts: Time.fromRaw(row.ts),
          dur: row.dur,
          category: row.category,
          sampleCount: row.sampleCount,
          trackUri: uri,
        });
      },
    });
  }

  get settings(): ReadonlyArray<TrackSetting> {
    const colorBy: TrackSetting<FlamechartColorBy> = {
      descriptor: colorByDescriptor,
      value: this.colorBy,
      update: (value) => {
        if (value === this.colorBy) return;
        this.colorBy = value;
        this.trace.raf.scheduleFullRedraw();
      },
    };
    return [colorBy];
  }

  private initialize(): Promise<void> {
    return (this.initializationPromise ??= this.prepare().then(() => {
      this.initialized = true;
      this.trace.raf.scheduleFullRedraw();
    }));
  }

  render(ctx: TrackRenderContext): void {
    if (!this.initialized) {
      this.initializationSlot.use({
        key: {},
        compute: async () => {
          await this.initialize();
          return true;
        },
      });
      return;
    }
    this.inner.render(ctx);
    this.renderOffCpu(ctx);
  }

  // Hatches each frame over the part of it where the thread was off-cpu: the
  // frame is the stack the thread was in while off-cpu.
  private renderOffCpu(ctx: TrackRenderContext): void {
    const {starts: spanStarts, ends: spanEnds} = this.offCpu;
    if (spanStarts.length === 0) return;
    const rendered = this.inner.getRenderedSlices();
    if (rendered === undefined || rendered.count === 0) return;
    const {start, starts, ends, depths, count, rowLayout} = rendered;
    // Work in ns relative to the start of the rendered slices, like they are.
    const base = BigInt(start);
    const pieceStarts: number[] = [];
    const pieceEnds: number[] = [];
    const pieceDepths: number[] = [];
    for (let i = 0; i < count; i++) {
      const sliceStart = starts[i]!;
      const sliceEnd = ends[i]!;
      // First span ending after the slice starts.
      let lo = 0;
      let hi = spanEnds.length;
      while (lo < hi) {
        const mid = (lo + hi) >> 1;
        if (Number(spanEnds[mid]! - base) <= sliceStart) lo = mid + 1;
        else hi = mid;
      }
      for (let k = lo; k < spanStarts.length; k++) {
        const spanStart = Number(spanStarts[k]! - base);
        if (spanStart >= sliceEnd) break;
        const from = Math.max(spanStart, sliceStart);
        const to = Math.min(Number(spanEnds[k]! - base), sliceEnd);
        if (to <= from) continue;
        pieceStarts.push(from);
        pieceEnds.push(to);
        pieceDepths.push(depths[i]!);
      }
    }
    const n = pieceStarts.length;
    if (n === 0) return;
    const {timescale, renderer} = ctx;
    renderer.drawSlices(
      {
        starts: Float32Array.from(pieceStarts),
        ends: Float32Array.from(pieceEnds),
        depths: Uint16Array.from(pieceDepths),
        colors: new Uint32Array(n).fill(OFF_CPU_COLOR),
        patterns: new Uint8Array(n).fill(RECT_PATTERN_HATCHED),
        count: n,
      },
      rowLayout,
      {
        scale: timescale.durationToPx(1n),
        offset: timescale.timeToPx(start),
      },
    );
  }

  getHeight() {
    return this.inner.getHeight();
  }
  getSliceVerticalBounds(depth: number) {
    return this.inner.getSliceVerticalBounds(depth);
  }
  getTrackShellButtons() {
    return this.inner.getTrackShellButtons();
  }
  onMouseMove(event: TrackMouseEvent) {
    this.inner.onMouseMove(event);
  }
  onMouseOut() {
    this.inner.onMouseOut();
  }
  onMouseClick(event: TrackMouseEvent) {
    return this.inner.onMouseClick(event);
  }
  onMouseDoubleClick(event: TrackMouseEvent) {
    return this.inner.onMouseDoubleClick(event);
  }
  renderTooltip() {
    return this.inner.renderTooltip();
  }
  getSnapPoint(
    targetTime: time,
    thresholdPx: number,
    timescale: TimeScale,
  ): SnapPoint | undefined {
    return this.inner.getSnapPoint(targetTime, thresholdPx, timescale);
  }
  getDataset() {
    return this.initialized ? this.inner.getDataset() : undefined;
  }
  async getSelectionDetails(id: number) {
    await this.initialize();
    return this.inner.getSelectionDetails(id);
  }
  detailsPanel(selection: TrackEventSelection) {
    return this.initialized ? this.inner.detailsPanel(selection) : undefined;
  }

  private sampleConstraint(sessionIds: ReadonlyArray<number>): string {
    const {config} = this;
    const source = sqlValueToSqliteString(config.source);
    return [
      `ss.source = ${source}`,
      `tc.utid = ${config.utid}`,
      `ss.session_id in (${sessionIds.join(', ')})`,
    ].join(' and ');
  }

  // Off-cpu samples as (start, end, callsite) spans. The sample's weight is a
  // running total per counter track, so each span's length is the difference
  // to the previous sample on the same track.
  private offCpuSpansSql(): string | undefined {
    const ids = this.config.offCpuSessionIds ?? [];
    if (ids.length === 0) return undefined;
    return `
      select
        ss.ts - (c.value - coalesce(
          lag(c.value) over (partition by c.track_id order by ss.ts), 0
        )) as start,
        ss.ts as end,
        ss.callsite_id
      from stack_sample ss
      join stack_sample_task_context tc on tc.id = ss.task_context_id
      join stack_sample_counter c on c.stack_sample_id = ss.id
      join stack_sample_counter_track ct
        on ct.id = c.track_id and ct.is_timebase
      where ${this.sampleConstraint(ids)}
    `;
  }

  private async loadOffCpu(): Promise<void> {
    const offCpuSamples = this.offCpuSpansSql();
    const result = await this.trace.engine.query(`
      select ts, end from (
        select ts, iif(dur < 0, trace_end(), ts + dur) as end
        from thread_state
        where utid = ${this.config.utid} and state != 'Running'
        ${
          offCpuSamples === undefined
            ? ''
            : `union all
               select cast(start as int) as ts, end from (${offCpuSamples})`
        }
      )
      order by ts
    `);
    // Merge overlapping spans, e.g. the same off-cpu time recorded both as a
    // thread state and as an off-cpu sample.
    const starts: bigint[] = [];
    const ends: bigint[] = [];
    for (const it = result.iter({ts: LONG, end: LONG}); it.valid(); it.next()) {
      const last = ends.length - 1;
      if (last >= 0 && it.ts <= ends[last]!) {
        if (it.end > ends[last]!) ends[last] = it.end;
        continue;
      }
      starts.push(it.ts);
      ends.push(it.end);
    }
    this.offCpu = {
      starts: BigInt64Array.from(starts),
      ends: BigInt64Array.from(ends),
    };
  }

  private async prepare(): Promise<void> {
    const {trace, tableName} = this;
    const engine = trace.engine;
    const constraint = this.sampleConstraint(this.config.sessionIds);
    const offCpuSamples = this.offCpuSpansSql();
    await engine.query('include perfetto module callstacks.stack_profile;');
    await engine.query('include perfetto module std.trees.table_conversion;');
    await engine.query('include perfetto module std.stack_sample.flamechart;');
    await engine.query('include perfetto module std.stack_sample.mapping;');
    await this.loadOffCpu();
    await engine.query(`
      create perfetto table ${tableName} as
      select row_number() over (order by ts, depth) as id, *
      from (
        select
          r.ts,
          r.dur,
          r.depth as depth,
          iif(f.name = '', 'unknown', f.name) as name,
          r.sample_count as sampleCount,
          coalesce(mp.category, 3) as category,
          coalesce(mp.name, '') as mappingName,
          r.id as frameId
        from _stack_sample_flamechart_runs!(
          _tree_from_table!(
            (select id, parent_id, name from _callstack_spc_forest),
            (name)
          ),
          (
            select ss.ts, fl.id as leaf_id
            from stack_sample ss
            join stack_sample_task_context tc on tc.id = ss.task_context_id
            join _callstack_spc_forest fl
              on fl.callsite_id = ss.callsite_id
              and fl.is_leaf_function_in_callsite_frame
            where ${constraint}
            ${
              offCpuSamples === undefined
                ? ''
                : `union all
                   select cast(o.start as int) as ts, fl.id as leaf_id
                   from (${offCpuSamples}) o
                   join _callstack_spc_forest fl
                     on fl.callsite_id = o.callsite_id
                     and fl.is_leaf_function_in_callsite_frame`
            }
            order by ts
          )
        ) as r
        join _callstack_spc_forest as f on f.id = r.id
        left join _stack_sample_mapping_classification mp on mp.id = f.mapping_id
      )
    `);
  }
}

export function createCallstackTrack(
  trace: Trace,
  uri: string,
  config: CallstackTrackConfig,
): Track {
  const renderer = new CallstackTrack(trace, uri, config);
  const track: Track = {
    uri,
    description:
      "This track shows the thread's sampled callstacks over time. Each row " +
      'is a stack depth, and each block represents a frame observed in ' +
      'consecutive samples, from every event whose stack shows what the ' +
      'thread was doing at that time. Unlike instrumented slices, block ' +
      'boundaries and durations are inferred from samples, not recorded ' +
      'function entry and exit times. Calls between samples may be missed. ' +
      'Hatched spans are when the thread was not running, when the trace ' +
      'records it; the frames under them are the stack it was in. Frames ' +
      'still open at the last sample extend to trace end as incomplete.',
    tags: {
      // Area selections of this track aggregate the samples of the sessions
      // it draws. Automatic sample-track discovery excludes the flamechart
      // kind.
      kinds: [STACK_SAMPLE_TRACK_KIND, STACK_SAMPLE_FLAMECHART_TRACK_KIND],
      utid: config.utid,
      upid: config.upid,
      stackSampleSource: config.source,
      stackSampleSessionIds: [
        ...config.sessionIds,
        ...(config.offCpuSessionIds ?? []),
      ],
    },
    renderer,
  };
  return track;
}
