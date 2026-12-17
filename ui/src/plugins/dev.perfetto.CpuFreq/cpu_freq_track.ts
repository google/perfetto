// Copyright (C) 2021 The Android Open Source Project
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
import {BigintMath as BIMath} from '../../base/bigint_math';
import {searchSegment} from '../../base/binary_search';
import {deferChunkedTask} from '../../base/chunked_task';
import type {Color} from '../../base/color';
import {AsyncDisposableStack} from '../../base/disposable_stack';
import type {Point2D} from '../../base/geom';
import {assertTrue} from '../../base/assert';
import {Monitor} from '../../base/monitor';
import {
  type CancellationSignal,
  TASK_CANCELLED,
  AsyncMemo,
  AtomicTaskQueue,
} from '../../base/async_memo';
import type {StepAreaBuffers} from '../../base/renderer';
import {type duration, type time, Time} from '../../base/time';
import type {TimeScale} from '../../base/time_scale';
import {checkerboardExcept} from '../../components/checkerboard';
import {colorForCpu} from '../../components/colorizer';
import type {Trace} from '../../public/trace';
import {
  defineTrackComponent,
  defineTrackRendererId,
  type TrackComponentInstance,
  type TrackMouseEvent,
  type TrackRenderContext,
  type TrackRenderer,
} from '../../public/track';
import {Icons} from '../../base/semantic_icons';
import {Anchor} from '../../widgets/anchor';
import {LONG, NUM} from '../../trace_processor/query_result';
import {
  createPerfettoTable,
  createView,
  createVirtualTable,
} from '../../trace_processor/sql_utils';
import {CHUNKED_TASK_BACKGROUND_PRIORITY} from '../../components/tracks/feature_flags';
import {BufferedBounds} from '../../components/tracks/buffered_bounds';

export interface Data {
  start: time;
  end: time;
  resolution: duration;
  length: number;
  timestamps: BigInt64Array;
  minFreqKHz: Uint32Array;
  maxFreqKHz: Uint32Array;
  lastFreqKHz: Uint32Array;
  lastIdleValues: Int8Array;
  // Pre-built buffers for step area rendering.
  // xs: relative timestamps in ns (multiply by pxPerNs and add baseOffsetPx)
  // ys: frequency values in kHz (apply Y transform)
  // minYs/maxYs: min/max freq values for wiggle
  // fills: 1.0 when not idle, 0.0 when idle
  stepAreaBuffers: StepAreaBuffers;
}

// Result from table creation - implements AsyncDisposable for auto-cleanup
interface MipmapTables extends AsyncDisposable {
  freqTableName: string;
  idleTableName: string;
}

export const CPU_FREQ_TRACK_PARAMS_SCHEMA = z.object({
  cpu: z.number(),
  freqTrackId: z.number(),
  idleTrackId: z.number().optional(),
  maximumValue: z.number(),
});

export type CpuFreqTrackParams = z.infer<typeof CPU_FREQ_TRACK_PARAMS_SCHEMA>;

export const CPU_FREQ_TRACK_RENDERER = defineTrackRendererId(
  'dev.perfetto.CpuFreqTrack',
  CPU_FREQ_TRACK_PARAMS_SCHEMA,
);

export function registerCpuFreqTrackRenderer(trace: Trace): void {
  if (trace.tracks.getTrackRenderer(CPU_FREQ_TRACK_RENDERER.id) !== undefined) {
    return;
  }

  trace.tracks.registerTrackRenderer(
    defineTrackComponent<CpuFreqTrackParams>({
      id: CPU_FREQ_TRACK_RENDERER.id,
      schema: CPU_FREQ_TRACK_PARAMS_SCHEMA,
      description: (params) =>
        m('', [
          `Shows the CPU frequency ${params.cpu.toString()} over time.`,
          m('br'),
          m(
            Anchor,
            {
              href: 'https://perfetto.dev/docs/data-sources/cpu-freq',
              target: '_blank',
              icon: Icons.ExternalLink,
            },
            'Documentation',
          ),
        ]),
      createInstance: (): TrackComponentInstance<CpuFreqTrackParams> => {
        let track: CpuFreqTrack | undefined;

        const getOrCreateTrack = (params: CpuFreqTrackParams): CpuFreqTrack => {
          if (track === undefined) {
            track = new CpuFreqTrack(params, trace);
          }
          return track;
        };

        return {
          render(ctx, params) {
            return getOrCreateTrack(params).render(ctx);
          },
          getHeight(params) {
            return getOrCreateTrack(params).getHeight();
          },
          onMouseMove(event, params) {
            getOrCreateTrack(params).onMouseMove(event);
          },
          onMouseOut(params) {
            getOrCreateTrack(params).onMouseOut();
          },
          renderTooltip(params) {
            return getOrCreateTrack(params).renderTooltip();
          },
          [Symbol.dispose]() {
            track?.[Symbol.dispose]();
          },
        };
      },
    }),
  );
}

interface Config {
  cpu: number;
  freqTrackId: number;
  idleTrackId?: number;
  maximumValue: number;
}

// 0.5 Makes the horizontal lines sharp.
const MARGIN_TOP = 4.5;
const RECT_HEIGHT = 20;

interface CpuFreqHover {
  ts: time;
  tsEnd?: time;
  value: number;
  idle: number;
}

function computeHover(
  pos: Point2D | undefined,
  timescale: TimeScale,
  data: Data,
): CpuFreqHover | undefined {
  if (pos === undefined) return undefined;

  const time = timescale.pxToHpTime(pos.x);
  const [left, right] = searchSegment(data.timestamps, time.toTime());
  if (left === -1) return undefined;

  return {
    ts: Time.fromRaw(data.timestamps[left]!),
    tsEnd: right === -1 ? undefined : Time.fromRaw(data.timestamps[right]),
    value: data.lastFreqKHz[left]!,
    idle: data.lastIdleValues[left]!,
  };
}

export class CpuFreqTrack implements TrackRenderer {
  private hover?: CpuFreqHover;

  // Cached color for this CPU (constant for track lifetime).
  private readonly color: Color;

  // Monitor for local hover state (triggers DOM redraw for tooltip).
  private readonly hoverMonitor = new Monitor([
    () => this.hover?.ts,
    () => this.hover?.value,
    () => this.hover?.idle,
  ]);

  // QuerySlot infrastructure
  private readonly queue = new AtomicTaskQueue();
  private readonly tableSlot = new AsyncMemo<MipmapTables>(this.queue);
  private readonly dataSlot = new AsyncMemo<Data>(this.queue);

  // Cached data for rendering (populated from dataSlot)
  private data?: Data;

  // Track the bounds we've requested data for (with padding/skirt)
  // Only refetch when visible window exceeds these bounds
  private readonly bufferedBounds = new BufferedBounds();

  constructor(
    private readonly config: Config,
    private readonly trace: Trace,
  ) {
    this.color = colorForCpu(this.config.cpu);
  }

  // Creates the mipmap tables - called declaratively from render via QuerySlot
  private async createMipmapTables(): Promise<MipmapTables> {
    const trash = new AsyncDisposableStack();

    await this.trace.engine.query(`
      INCLUDE PERFETTO MODULE counters.intervals;
    `);

    let rawFreqIdleTableName: string;

    if (this.config.idleTrackId === undefined) {
      const rawFreqIdleView = await createView({
        engine: this.trace.engine,
        as: `
          select ts, dur, value as freqValue, -1 as idleValue
          from counter_leading_intervals!((
            select id, ts, track_id, value
            from counter
            where track_id = ${this.config.freqTrackId}
          ))
        `,
      });
      trash.use(rawFreqIdleView);
      rawFreqIdleTableName = rawFreqIdleView.name;
    } else {
      const rawFreqTable = await createPerfettoTable({
        engine: this.trace.engine,
        as: `
          select ts, dur, value as freqValue
          from counter_leading_intervals!((
            select id, ts, track_id, value
            from counter
           where track_id = ${this.config.freqTrackId}
          ))
        `,
      });
      trash.use(rawFreqTable);

      const rawIdleTable = await createPerfettoTable({
        engine: this.trace.engine,
        as: `
          select
            ts,
            dur,
            iif(value = 4294967295, -1, cast(value as int)) as idleValue
          from counter_leading_intervals!((
            select id, ts, track_id, value
            from counter
            where track_id = ${this.config.idleTrackId}
          ))
        `,
      });
      trash.use(rawIdleTable);

      const rawFreqIdleJoin = await createVirtualTable({
        engine: this.trace.engine,
        using: `span_join(${rawFreqTable.name}, ${rawIdleTable.name})`,
      });
      trash.use(rawFreqIdleJoin);
      rawFreqIdleTableName = rawFreqIdleJoin.name;
    }

    const freqMipmap = await createVirtualTable({
      engine: this.trace.engine,
      using: `
        __intrinsic_counter_mipmap((
          select ts, freqValue as value
          from ${rawFreqIdleTableName}
        ))
      `,
    });
    trash.use(freqMipmap);

    const idleMipmap = await createVirtualTable({
      engine: this.trace.engine,
      using: `
        __intrinsic_counter_mipmap((
          select ts, idleValue as value
          from ${rawFreqIdleTableName}
        ))
      `,
    });
    trash.use(idleMipmap);

    return {
      freqTableName: freqMipmap.name,
      idleTableName: idleMipmap.name,
      [Symbol.asyncDispose]: () => trash.asyncDispose(),
    };
  }

  private async fetchData(
    freqTableName: string,
    idleTableName: string,
    start: time,
    end: time,
    resolution: duration,
    signal: CancellationSignal,
  ): Promise<Data | typeof TASK_CANCELLED> {
    // The resolution should always be a power of two for the logic of this
    // function to make sense.
    assertTrue(BIMath.popcount(resolution) === 1, `${resolution} not pow of 2`);

    const freqResult = await this.trace.engine.query(`
      SELECT
        min_value as minFreq,
        max_value as maxFreq,
        last_ts as ts,
        last_value as lastFreq
      FROM ${freqTableName}(
        ${start},
        ${end},
        ${resolution}
      );
    `);

    if (signal.isCancelled) return TASK_CANCELLED;

    const idleResult = await this.trace.engine.query(`
      SELECT last_value as lastIdle
      FROM ${idleTableName}(
        ${start},
        ${end},
        ${resolution}
      );
    `);

    if (signal.isCancelled) return TASK_CANCELLED;

    const priority = CHUNKED_TASK_BACKGROUND_PRIORITY.get()
      ? 'background'
      : undefined;
    const task = await deferChunkedTask({priority});

    const freqRows = freqResult.numRows();
    const idleRows = idleResult.numRows();
    assertTrue(freqRows == idleRows);

    // StepAreaBuffers arrays (raw data values, transform applied at render time)
    const xs = new Float32Array(freqRows); // Relative timestamps in ns
    const xnext = new Float32Array(freqRows); // Next relative timestamp in ns
    const ys = new Float32Array(freqRows); // Frequency values in kHz
    const minYs = new Float32Array(freqRows); // Max freq (higher value = lower Y after transform)
    const maxYs = new Float32Array(freqRows); // Min freq (lower value = higher Y after transform)
    const fills = new Float32Array(freqRows); // 1.0 when not idle, 0.0 when idle

    const freqCols = freqResult.decodeColumns({
      ts: LONG,
      minFreq: NUM,
      maxFreq: NUM,
      lastFreq: NUM,
    });
    const idleCols = idleResult.decodeColumns({
      lastIdle: NUM,
    });
    const tsCol = freqCols.ts;
    const minFreqCol = freqCols.minFreq;
    const maxFreqCol = freqCols.maxFreq;
    const lastFreqCol = freqCols.lastFreq;
    const lastIdleCol = idleCols.lastIdle;

    const timestamps = tsCol;
    const minFreqKHz = new Uint32Array(minFreqCol);
    const maxFreqKHz = new Uint32Array(maxFreqCol);
    const lastFreqKHz = new Uint32Array(lastFreqCol);
    const lastIdleValues = new Int8Array(lastIdleCol);

    for (let i = 0; i < freqRows; ++i) {
      if (i % 64 === 0) {
        if (signal.isCancelled) return TASK_CANCELLED;
        if (task.shouldYield()) {
          await task.yield();
        }
      }

      const ts = tsCol[i]!;
      const minFreq = minFreqCol[i]!;
      const maxFreq = maxFreqCol[i]!;
      const lastFreq = lastFreqCol[i]!;
      const lastIdle = lastIdleCol[i]!;

      // Populate step area buffers with raw values
      const x = Number(ts - start);
      xs[i] = Math.max(0, x); // Clamp to the start of the frame
      ys[i] = lastFreq;

      fills[i] = lastIdle < 0 ? 1.0 : 0.0;
      if (i > 0) {
        xnext[i - 1] = x;
        const yprev = ys[i - 1]!;
        minYs[i] = Math.min(minFreq, yprev);
        maxYs[i] = Math.max(maxFreq, yprev);
      } else {
        minYs[i] = minFreq;
        maxYs[i] = maxFreq;
      }
    }

    // The final xnext extends to the end of the frame
    xnext[freqRows - 1] = Number(end - start);

    const data: Data = {
      start,
      end,
      resolution,
      length: freqRows,
      timestamps,
      minFreqKHz,
      maxFreqKHz,
      lastFreqKHz,
      lastIdleValues,
      stepAreaBuffers: {
        xs,
        xnext,
        ys,
        minYs,
        maxYs,
        fillAlpha: fills,
        count: freqRows,
      },
    };

    return data;
  }

  getHeight() {
    return MARGIN_TOP + RECT_HEIGHT;
  }

  renderTooltip(): m.Children {
    if (this.hover === undefined) {
      return undefined;
    }

    let text = `${this.hover.value.toLocaleString()}kHz`;

    // Display idle value if current hover is idle.
    if (this.hover.idle !== -1) {
      // Display the idle value +1 to be consistent with catapult.
      text += ` (Idle: ${(this.hover.idle + 1).toLocaleString()})`;
    }

    return text;
  }

  render({
    ctx,
    size,
    timescale,
    colors,
    renderer,
    visibleWindow,
    resolution,
  }: TrackRenderContext): void {
    // Step 1: Declaratively ensure mipmap tables exist
    const tableResult = this.tableSlot.use({
      // Key is constant - tables only need to be created once
      key: {
        freqTrackId: this.config.freqTrackId,
        idleTrackId: this.config.idleTrackId,
      },
      compute: () => this.createMipmapTables(),
    });

    // Step 2: Declaratively fetch data from the tables with buffered bounds
    const visibleSpan = visibleWindow.toTimeSpan();
    const bounds = this.bufferedBounds.update(visibleSpan, resolution);

    // Use the stable loaded bounds as the key - only changes when we decide to refetch
    const dataResult = this.dataSlot.use({
      key: {
        start: bounds.start,
        end: bounds.end,
        resolution: bounds.resolution,
      },
      compute: async (signal) => {
        const result = await this.trace.taskTracker.track(
          this.fetchData(
            tableResult.data!.freqTableName,
            tableResult.data!.idleTableName,
            bounds.start,
            bounds.end,
            bounds.resolution,
            signal,
          ),
          'Loading CPU freq',
        );
        this.trace.raf.scheduleCanvasRedraw();
        return result;
      },
      retainOn: ['start', 'end', 'resolution'],
      enabled: tableResult.data !== undefined,
    });

    // Cache data for mouse event handlers
    this.data = dataResult.data;

    // TODO: fonts and colors should come from the CSS and not hardcoded here.
    const data = this.data;
    if (!data) return;

    const endPx = size.width;
    const zeroY = MARGIN_TOP + RECT_HEIGHT;

    // Quantize the Y axis to quarters of powers of tens (7.5K, 10K, 12.5K).
    let yMax = this.config.maximumValue;
    const kUnits = ['', 'K', 'M', 'G', 'T', 'E'];
    const exp = Math.ceil(Math.log10(Math.max(yMax, 1)));
    const pow10 = Math.pow(10, exp);
    yMax = Math.ceil(yMax / (pow10 / 4)) * (pow10 / 4);
    const unitGroup = Math.floor(exp / 3);
    const num = yMax / Math.pow(10, unitGroup * 3);
    // The values we have for cpufreq are in kHz so +1 to unitGroup.
    const yLabel = `${num} ${kUnits[unitGroup + 1]}Hz`;

    let saturation = 45;
    if (this.trace.timeline.hoveredUtid !== undefined) {
      saturation = 0;
    }

    const fillColor = this.color.setHSL({s: saturation, l: 50}).setAlpha(0.6);

    // Build transform for converting raw data to screen coordinates.
    // X: screenX = x * pxPerNs + baseOffsetPx (ns -> pixels)
    // Y: screenY = y * (-RECT_HEIGHT / yMax) + zeroY (kHz -> pixels, inverted)
    const pxPerNs = timescale.durationToPx(1n);
    const baseOffsetPx = timescale.timeToPx(data.start);
    const transform = {
      offsetX: baseOffsetPx,
      scaleX: pxPerNs,
      offsetY: zeroY,
      scaleY: -RECT_HEIGHT / yMax,
    };

    renderer.drawStepArea(
      data.stepAreaBuffers,
      transform,
      fillColor,
      MARGIN_TOP,
      MARGIN_TOP + RECT_HEIGHT,
    );

    ctx.font = '10px Roboto Condensed';

    if (this.hover !== undefined) {
      ctx.fillStyle = this.color.setHSL({s: 45, l: 75}).cssString;
      ctx.strokeStyle = this.color.setHSL({s: 45, l: 45}).cssString;

      const hoverRelNs = Number(this.hover.ts) - Number(data.start);
      const xStart = Math.floor(hoverRelNs * pxPerNs + baseOffsetPx);
      const xEnd =
        this.hover.tsEnd === undefined
          ? endPx
          : Math.floor(
              (Number(this.hover.tsEnd) - Number(data.start)) * pxPerNs +
                baseOffsetPx,
            );
      const y = zeroY - Math.round((this.hover.value / yMax) * RECT_HEIGHT);

      // Highlight line.
      ctx.beginPath();
      ctx.moveTo(xStart, y);
      ctx.lineTo(xEnd, y);
      ctx.lineWidth = 3;
      ctx.stroke();
      ctx.lineWidth = 1;

      // Draw change marker.
      ctx.beginPath();
      ctx.arc(
        xStart,
        y,
        3 /* r*/,
        0 /* start angle*/,
        2 * Math.PI /* end angle*/,
      );
      ctx.fill();
      ctx.stroke();
    }

    // Write the Y scale on the top left corner.
    ctx.textBaseline = 'alphabetic';
    ctx.fillStyle = colors.COLOR_BACKGROUND;
    ctx.globalAlpha = 0.6;
    ctx.fillRect(0, 0, 42, 18);
    ctx.globalAlpha = 1;
    ctx.fillStyle = colors.COLOR_TEXT;
    ctx.textAlign = 'left';
    ctx.fillText(`${yLabel}`, 4, 14);

    // If the cached trace slices don't fully cover the visible time range,
    // show a gray rectangle with a "Loading..." label.
    checkerboardExcept(
      ctx,
      this.getHeight(),
      Math.max(0, timescale.timeToPx(Time.MIN)),
      Math.min(size.width, timescale.timeToPx(Time.MAX)),
      timescale.timeToPx(data.start),
      timescale.timeToPx(data.end),
    );
  }

  onMouseMove({x, y, timescale}: TrackMouseEvent) {
    const data = this.data;
    if (data === undefined) return;
    this.hover = computeHover({x, y}, timescale, data);
    if (this.hoverMonitor.ifStateChanged()) {
      this.trace.raf.scheduleFullRedraw();
    }
  }

  onMouseOut() {
    this.hover = undefined;
    if (this.hoverMonitor.ifStateChanged()) {
      this.trace.raf.scheduleFullRedraw();
    }
  }

  [Symbol.dispose](): void {
    this.dataSlot.dispose();
    this.tableSlot.dispose();
  }
}
