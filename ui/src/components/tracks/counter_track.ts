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
import {valueIfAllEqual} from '../../base/array_utils';
import {assertUnreachable} from '../../base/assert';
import {searchSegment} from '../../base/binary_search';
import {HSLColor} from '../../base/color';
import type {Point2D} from '../../base/geom';
import {formatNumber} from '../../base/number_format';
import {
  type CancellationSignal,
  TASK_CANCELLED,
  AsyncMemo,
  AtomicTaskQueue,
} from '../../base/async_memo';
import {Icons} from '../../base/semantic_icons';
import {type duration, type time, Time} from '../../base/time';
import type {TimeScale} from '../../base/time_scale';
import type {Trace} from '../../public/trace';
import type {
  TrackMouseEvent,
  TrackRenderContext,
  TrackRenderer,
  TrackSetting,
  TrackSettingDescriptor,
} from '../../public/track';
import {NUM, NUM_NULL} from '../../trace_processor/query_result';
import {
  createPerfettoTable,
  createVirtualTable,
} from '../../trace_processor/sql_utils';
import {MenuItem} from '../../widgets/menu';
import {checkerboardExcept} from '../checkerboard';
import {BufferedBounds} from './buffered_bounds';
import {RangeSharer} from './range_sharer';

export type ChartHeightSize = 1 | 2 | 4 | 8 | 16 | 32;
export type YMode = 'value' | 'delta' | 'rate';
export type YRange = 'all' | 'viewport';

interface Limits {
  readonly min: number;
  readonly max: number;
}

interface MipmapSeriesTable {
  readonly name: string;
  readonly tableName: string;
  readonly color: HSLColor;
}

interface MipmapTableResult extends AsyncDisposable {
  readonly tableName: string; // The name of the virtual table containing the mipmap data which can be used in SQL queries.
  readonly seriesTables?: ReadonlyArray<MipmapSeriesTable>;
  readonly globalLimits?: Limits; // Min and max values across all samples, or undefined when there are no finite samples.
}

interface StackedSeriesFrame {
  readonly name: string;
  readonly color: HSLColor;
  readonly baselines: Float32Array;
  readonly tops: Float32Array;
  readonly rawValuesF64: Float64Array;
}

interface DataFrame {
  readonly start: time; // Start time of the dataframe
  readonly end: time; // End time of the dataframe
  readonly limits?: Limits; // Min and max values within the dataframe, or undefined when all samples are NULL / empty.
  // Global limits of the table this frame was loaded from. While a rebuilt
  // table's data loads, the previous frame is drawn with its own limits.
  readonly globalLimits?: Limits;
  readonly timestampsRel: Float32Array; // Timestamps relative to dataStart
  readonly timestampsRelNext: Float32Array; // Timestamps of next sample relative to dataStart
  readonly minDisplayValues: Float32Array; // Min value within each bucket
  readonly maxDisplayValues: Float32Array; // Max value within each bucket
  readonly lastDisplayValues: Float32Array; // Final value within each bucket
  readonly lastDisplayValuesF64: Float64Array; // Full-precision final value within each bucket
  // True if any sample/bucket in this dataframe contains +/-Infinity.
  readonly hasNonFinite: boolean;
  // Finite-only copies passed to drawStepArea (aliased to the raw arrays when
  // hasNonFinite is false; +/-Infinity replaced with NaN when true).
  readonly finiteMinDisplayValues: Float32Array;
  readonly finiteMaxDisplayValues: Float32Array;
  readonly finiteLastDisplayValues: Float32Array;
  // Populated when the track is configured with multiple stacked `series`.
  readonly stackedSeries?: ReadonlyArray<StackedSeriesFrame>;
}

interface HoverStackedEntry {
  readonly name: string;
  readonly color: HSLColor;
  readonly value: number;
  readonly top: number;
}

interface HoverState {
  readonly lastDisplayValue: number;
  readonly tsRel: number;
  readonly tsEndRel?: number;
  readonly stackedValues?: ReadonlyArray<HoverStackedEntry>;
}

const BUCKETS_PER_PIXEL = 2;
const TRACK_HEIGHT_PX = 40;
const TRACK_PADDING = 2; // px gap between waveform peak/trough and track edge

const CHART_HEIGHT_LABELS: [string, ChartHeightSize][] = [
  ['Small (1x)', 1],
  ['Medium (2x)', 2],
  ['Large (4x)', 4],
  ['XLarge (8x)', 8],
  ['XXLarge (16x)', 16],
  ['XXXLarge (32x)', 32],
];
const yModeDescriptor: TrackSettingDescriptor<YMode> = {
  name: 'Y Mode',
  description: 'value, delta, rate',
  render(setter, values) {
    const value = valueIfAllEqual(values);
    return m(MenuItem, {label: `Mode (currently: ${value ?? 'mixed'})`}, [
      m(MenuItem, {
        label: 'Value',
        onclick: () => setter('value'),
        icon: value === 'value' ? Icons.RadioChecked : Icons.RadioUnchecked,
      }),
      m(MenuItem, {
        label: 'Delta',
        onclick: () => setter('delta'),
        icon: value === 'delta' ? Icons.RadioChecked : Icons.RadioUnchecked,
      }),
      m(MenuItem, {
        label: 'Rate',
        onclick: () => setter('rate'),
        icon: value === 'rate' ? Icons.RadioChecked : Icons.RadioUnchecked,
      }),
    ]);
  },
};

const yRangeSettingDescriptor: TrackSettingDescriptor<YRange> = {
  name: 'Y-axis range',
  description: 'all, viewport',
  render(setter, values) {
    const value = valueIfAllEqual(values);

    const icon = (() => {
      switch (value) {
        case 'viewport':
          return 'check_box';
        case 'all':
          return 'check_box_outline_blank';
        default:
          return 'indeterminate_check_box';
      }
    })();

    return m(MenuItem, {
      label: 'Zoom on scroll',
      icon,
      onclick: () => {
        switch (value) {
          case 'all':
            setter('viewport');
            break;
          case 'viewport':
          default:
            setter('all');
            break;
        }
      },
    });
  },
};

const yDisplayDescriptor: TrackSettingDescriptor<'zero' | 'minmax' | 'log'> = {
  name: 'Y-axis display',
  description: 'zero, minmax, log',
  render(setter, values) {
    const value = valueIfAllEqual(values);
    return m(MenuItem, {label: `Display (currently: ${value ?? 'mixed'})`}, [
      m(MenuItem, {
        label: 'Zero-based',
        onclick: () => setter('zero'),
        icon: value === 'zero' ? Icons.RadioChecked : Icons.RadioUnchecked,
      }),
      m(MenuItem, {
        label: 'Min/Max',
        onclick: () => setter('minmax'),
        icon: value === 'minmax' ? Icons.RadioChecked : Icons.RadioUnchecked,
      }),
      m(MenuItem, {
        label: 'Log',
        onclick: () => setter('log'),
        icon: value === 'log' ? Icons.RadioChecked : Icons.RadioUnchecked,
      }),
    ]);
  },
};

const yRangeRoundingDescriptor: TrackSettingDescriptor<
  'strict' | 'human_readable'
> = {
  name: 'Y-axis rounding',
  description: 'strict, human_readable',
  render(setter, values) {
    const value = valueIfAllEqual(values);

    const icon = (() => {
      switch (value) {
        case 'human_readable':
          return Icons.Checkbox;
        case 'strict':
          return Icons.BlankCheckbox;
        default:
          return Icons.IndeterminateCheckbox;
      }
    })();

    return m(MenuItem, {
      label: 'Round y-axis scale',
      icon,
      onclick: () => {
        setter(value === 'strict' ? 'human_readable' : 'strict');
      },
    });
  },
};

const yRangeSharingDescriptor: TrackSettingDescriptor<boolean> = {
  name: 'Share y-axis scale',
  description: 'Share y-axis range with other tracks in the same group',
  render(setter, values) {
    const value = valueIfAllEqual(values);

    const icon = (() => {
      switch (value) {
        case true:
          return Icons.Checkbox;
        case false:
          return Icons.BlankCheckbox;
        default:
          return Icons.IndeterminateCheckbox;
      }
    })();

    return m(MenuItem, {
      label: 'Share y-axis scale',
      icon,
      onclick: () => {
        setter(!(value ?? true));
      },
    });
  },
};

const chartSizeDescriptor: TrackSettingDescriptor<ChartHeightSize> = {
  name: 'Chart height',
  description: '1, 2, 4, 8, 16, 32',
  render(setter, values) {
    const value = valueIfAllEqual(values);
    return m(MenuItem, {label: `Size (currently: ${value ?? 'mixed'})`}, [
      CHART_HEIGHT_LABELS.map(([label, size]) =>
        m(MenuItem, {
          label,
          onclick: () => setter(size),
          icon: value === size ? Icons.RadioChecked : Icons.RadioUnchecked,
        }),
      ),
    ]);
  },
};

export interface CounterSeries {
  /** Display name shown in the hover tooltip for this stacked series. */
  readonly name: string;

  /** SQL source selecting (ts, value) for this series. */
  readonly sqlSource: string | (() => string);

  /** Optional fill color for this series; defaults to an evenly-spaced hue. */
  readonly color?: HSLColor;
}

export interface CounterTrackAttrs {
  /** The trace object used to run queries. */
  readonly trace: Trace;

  /** A unique, reproducible ID for this track. */
  readonly uri: string;

  /**
   * SQL source selecting the necessary data (must expose ts and value).
   * Required unless `series` is provided for stacked counter mode.
   *
   * Pass a function if the data changes after the track is created. It is
   * evaluated on every render and returning a different query rebuilds the
   * track's tables.
   */
  readonly sqlSource?: string | (() => string);

  /**
   * Optional list of counter series to render as a stacked area chart.
   * When provided (non-empty), takes precedence over `sqlSource`.
   */
  readonly series?: ReadonlyArray<CounterSeries>;

  /** Y-axis display mode: 'value' | 'delta' | 'rate'. Defaults to 'value'. */
  readonly yMode?: YMode;

  /** Y-axis range mode: 'all' | 'viewport'. Defaults to 'all'. */
  readonly yRange?: YRange;

  /** Y-axis display style: 'zero' | 'minmax' | 'log'. Defaults to 'zero'. */
  readonly yDisplay?: 'zero' | 'minmax' | 'log';

  /** Y-axis rounding: 'strict' | 'human_readable'. Defaults to 'human_readable'. */
  readonly yRangeRounding?: 'strict' | 'human_readable';

  /** Chart height multiplier. Defaults to 1. */
  readonly chartHeightSize?: ChartHeightSize;

  /** Unit string to display in tooltip and labels. */
  readonly unit?: string;

  /** What to display when yMode is 'rate'. */
  readonly rateUnit?: string;

  /** Override the maximum displayed y value. */
  readonly yOverrideMaximum?: number;

  /** Override the minimum displayed y value. */
  readonly yOverrideMinimum?: number;

  /** Optional key to share y-axis range with other tracks. */
  readonly yRangeSharingKey?: string;

  /** Optional end timestamp past which the counter stops rendering. */
  readonly endTs?: time;

  /** Optional lifecycle callback, called once before the first render. */
  onInit?(): Promise<void>;
}

export class CounterTrack implements TrackRenderer {
  // QuerySlot infrastructure
  private readonly queue = new AtomicTaskQueue();
  private readonly initSlot = new AsyncMemo<AsyncDisposable | void>(this.queue);
  private readonly tableSlot = new AsyncMemo<MipmapTableResult>(this.queue);
  private readonly dataSlot = new AsyncMemo<DataFrame>(this.queue);

  // Buffered bounds tracking
  private readonly bufferedBounds = new BufferedBounds();

  protected readonly trace: Trace;
  protected readonly uri: string;
  private readonly getSqlSource: () => string;
  private readonly series?: ReadonlyArray<CounterSeries>;
  private readonly rangeSharer: RangeSharer;
  private readonly onInitFn?: () => Promise<void>;

  // Mutable display settings (changed via the settings menu)
  protected yMode: YMode;
  private yRange: YRange;
  private yDisplay: 'zero' | 'minmax' | 'log';
  private yRangeRounding: 'strict' | 'human_readable';
  private chartHeightSize: ChartHeightSize;

  // Immutable display options (set from attrs)
  protected readonly endTs?: time;
  private readonly _unit?: string;
  private readonly _rateUnit?: string;
  private readonly yOverrideMaximum?: number;
  private readonly yOverrideMinimum?: number;
  private readonly yRangeSharingKey?: string;

  // Reference to latest rendered data for hover computation.
  // Always set from QuerySlot results — never cleared manually.
  private dataframe?: DataFrame;

  // The current hover state cached from the most recent mouse move event.
  private hover?: HoverState;

  constructor(attrs: CounterTrackAttrs) {
    const {
      trace,
      uri,
      sqlSource,
      series,
      yMode = 'value',
      yRange = 'all',
      yDisplay = 'zero',
      yRangeRounding = 'human_readable',
      chartHeightSize = 1,
      unit,
      rateUnit,
      yOverrideMaximum,
      yOverrideMinimum,
      yRangeSharingKey,
      endTs,
      onInit,
    } = attrs;
    this.trace = trace;
    this.uri = uri;
    this.getSqlSource =
      sqlSource === undefined
        ? () => ''
        : typeof sqlSource === 'string'
          ? () => sqlSource
          : sqlSource;
    this.series =
      series !== undefined && series.length > 0 ? series : undefined;
    this.yMode = yMode;
    this.yRange = yRange;
    this.yDisplay = yDisplay;
    this.yRangeRounding = yRangeRounding;
    this.chartHeightSize = chartHeightSize;
    this._unit = unit;
    this._rateUnit = rateUnit;
    this.yOverrideMaximum = yOverrideMaximum;
    this.yOverrideMinimum = yOverrideMinimum;
    this.yRangeSharingKey = yRangeSharingKey;
    this.endTs = endTs;
    this.rangeSharer = RangeSharer.getRangeSharer(trace);
    this.onInitFn = onInit;
  }

  // -- Static factory methods --

  /**
   * Synchronous factory: creates a counter track directly from attrs.
   * The sqlSource is evaluated lazily on each render.
   */
  static create(attrs: CounterTrackAttrs): CounterTrack {
    return new CounterTrack(attrs);
  }

  /**
   * Async factory: materializes the sqlSource into a Perfetto table first,
   * then creates the track using the table name as its source.
   * Prefer this when the underlying query is expensive to re-evaluate.
   * A function sqlSource is evaluated once, at materialization time.
   */
  static async createMaterialized(
    attrs: CounterTrackAttrs,
  ): Promise<CounterTrack> {
    const {sqlSource} = attrs;
    if (sqlSource === undefined) {
      return new CounterTrack(attrs);
    }
    const table = await createPerfettoTable({
      engine: attrs.trace.engine,
      as: typeof sqlSource === 'string' ? sqlSource : sqlSource(),
    });
    return new CounterTrack({...attrs, sqlSource: table.name});
  }

  // -- Public API --

  get unit(): string {
    return this._unit ?? '';
  }

  get rateUnit(): string {
    return this._rateUnit ?? `\u0394${this.unit}/s`;
  }

  // Expose the available settings for this track. This is an ordered list of
  // settings and their descriptors which is used to render both the single and
  // bulk settings menus for this track. When the bulk settings menu is
  // rendered, settings from different tracks are combined using descriptor
  // reference equality.
  get settings(): ReadonlyArray<TrackSetting> {
    const setting = <T>(x: TrackSetting<T>) => x;
    const yRangeSharingKey = this.yRangeSharingKey;

    return [
      setting({
        descriptor: yModeDescriptor,
        value: this.yMode,
        update: (value) => {
          this.yMode = value;
        },
      }),
      setting({
        descriptor: yRangeSettingDescriptor,
        value: this.yRange,
        update: (value) => {
          this.yRange = value;
        },
      }),
      setting({
        descriptor: yDisplayDescriptor,
        value: this.yDisplay,
        update: (value) => {
          this.yDisplay = value;
        },
      }),
      setting({
        descriptor: yRangeRoundingDescriptor,
        value: this.yRangeRounding,
        update: (value) => {
          this.yRangeRounding = value;
        },
      }),
      ...(yRangeSharingKey !== undefined
        ? [
            setting({
              descriptor: yRangeSharingDescriptor,
              value: this.rangeSharer.isEnabled(yRangeSharingKey),
              update: (value) => {
                this.rangeSharer.setEnabled(yRangeSharingKey, value);
              },
            }),
          ]
        : []),
      setting({
        descriptor: chartSizeDescriptor,
        value: this.chartHeightSize,
        update: (value) => {
          this.chartHeightSize = value;
        },
      }),
    ];
  }

  // Returns the height of the track in pixels.
  getHeight() {
    return TRACK_HEIGHT_PX * this.chartHeightSize;
  }

  // Called every render cycle to draw the track to the timeline.
  render(trackCtx: TrackRenderContext): void {
    const {ctx, size, timescale, colors, renderer} = trackCtx;

    // Fetch data declaratively — all state flows through QuerySlot caches
    const result = this.useData(trackCtx);
    if (result === undefined) {
      return; // No data ready yet
    }

    const {limits, counters: data} = result;

    // Keep a reference for hover computation
    this.dataframe = data;

    const {
      timestampsRel,
      timestampsRelNext,
      limits: displayValueRange,
      finiteMinDisplayValues,
      finiteMaxDisplayValues,
      finiteLastDisplayValues,
      start: dataStart,
    } = data;

    const fillAlpha = new Float32Array(timestampsRel.length).fill(1.0);

    // Choose a range for the y-axis
    const {yMin, yMax} = this.computeYRange(limits, displayValueRange);

    const trackHeight = this.getHeight();
    const endPx = size.width;

    // Use hue to differentiate the scale of the counter value
    const exp = Math.ceil(Math.log10(Math.max(yMax, 1)));
    const expCapped = Math.min(exp - 3, 9);
    const hue = (180 - Math.floor(expCapped * (180 / 6)) + 360) % 360;
    const fillColor = new HSLColor([hue, 45, 50], 0.6);

    // Pre-compute conversion factors for fast timestamp-to-pixel conversion.
    const pxPerNs = timescale.durationToPx(1n);
    const baseOffsetPx = timescale.timeToPx(dataStart);

    const calculateX = (relNs: number) => {
      return Math.floor(relNs * pxPerNs + baseOffsetPx);
    };

    const yRange = yMax - yMin;

    // Suppress padding on the side where zero is the boundary — the baseline
    // sits flush against the edge by design.
    const padTop = yMax === 0 ? 0 : TRACK_PADDING;
    const padBottom = yMin === 0 ? 0 : TRACK_PADDING;

    // The -1 ensures yMin never reaches trackHeight (the first pixel of the
    // next track).
    const drawHeight = trackHeight - padTop - padBottom - 1;
    const zeroY = padTop + drawHeight * (yMax / yRange);

    // Draw the counter graph using the renderer
    const count = timestampsRel.length;
    if (count >= 1) {
      // Build transform: raw data -> screen coordinates
      // X: screenX = relNs * pxPerNs + baseOffsetPx
      // Y: screenY = value * scaleY + offsetY (where y=0 maps to zeroY)
      const transform = {
        offsetX: baseOffsetPx,
        scaleX: pxPerNs,
        offsetY: zeroY,
        scaleY: -drawHeight / yRange,
      };

      if (data.stackedSeries !== undefined) {
        for (const s of data.stackedSeries) {
          renderer.drawStepArea(
            {
              xs: timestampsRel,
              ys: s.tops,
              minYs: s.tops,
              maxYs: s.tops,
              baselines: s.baselines,
              xnext: timestampsRelNext,
              fillAlpha,
              count,
            },
            transform,
            s.color,
            0,
            trackHeight,
          );
        }
      } else {
        renderer.drawStepArea(
          {
            xs: timestampsRel,
            ys: finiteLastDisplayValues,
            minYs: finiteMinDisplayValues,
            maxYs: finiteMaxDisplayValues,
            xnext: timestampsRelNext,
            fillAlpha,
            count,
          },
          transform,
          fillColor,
          0,
          trackHeight,
        );

        if (data.hasNonFinite) {
          this.drawInfIntervals(ctx, data, trackHeight, endPx, calculateX);
        }
      }
    }

    const hover = this.hover;
    if (hover !== undefined && count >= 1) {
      // Convert hover timestamps to relative for calculateX
      const rawXStart = calculateX(hover.tsRel);
      const xStart = Math.max(0, rawXStart);
      const xEnd =
        hover.tsEndRel !== undefined ? calculateX(hover.tsEndRel) : endPx;

      if (hover.stackedValues !== undefined) {
        for (const entry of hover.stackedValues) {
          if (!Number.isFinite(entry.top)) continue;
          const y = Math.round(
            padTop + drawHeight - ((entry.top - yMin) / yRange) * drawHeight,
          );
          ctx.fillStyle = entry.color.setAlpha(1).cssString;
          ctx.strokeStyle = entry.color.setAlpha(1).cssString;
          ctx.beginPath();
          ctx.moveTo(xStart, y);
          ctx.lineTo(xEnd, y);
          ctx.lineWidth = 2;
          ctx.stroke();
          ctx.lineWidth = 1;
          if (rawXStart >= -6) {
            ctx.beginPath();
            ctx.arc(xStart, y, 3, 0, 2 * Math.PI);
            ctx.fill();
          }
        }
      } else {
        const isPosInf = hover.lastDisplayValue === Infinity;
        const isNegInf = hover.lastDisplayValue === -Infinity;
        ctx.fillStyle = isPosInf
          ? '#f59e0b'
          : isNegInf
            ? '#8b5cf6'
            : `hsl(${hue}, 45%, 75%)`;
        ctx.strokeStyle = isPosInf
          ? '#b45309'
          : isNegInf
            ? '#6d28d9'
            : `hsl(${hue}, 45%, 45%)`;

        const y = isPosInf
          ? 2
          : isNegInf
            ? trackHeight - 2
            : Math.round(
                padTop +
                  drawHeight -
                  ((hover.lastDisplayValue - yMin) / yRange) * drawHeight,
              );

        // Highlight line.
        ctx.beginPath();
        ctx.moveTo(xStart, y);
        ctx.lineTo(xEnd, y);
        ctx.lineWidth = 2;
        ctx.stroke();
        ctx.lineWidth = 1;

        // Draw change marker if it would be visible.
        if (rawXStart >= -6) {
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
      }
    }

    // Write the Y range labels.
    ctx.font = '10px Roboto Condensed';
    ctx.textAlign = 'left';
    ctx.fillStyle = colors.COLOR_TEXT;

    if (yMax !== 0) {
      this.drawLabel(ctx, colors, this.formatYValue(yMax), 0, 0, 'top');
    }

    // Draw the min label as long as it's not 0
    if (yMin !== 0) {
      this.drawLabel(
        ctx,
        colors,
        this.formatYValue(yMin),
        0,
        trackHeight,
        'bottom',
      );
    }

    // If the cached trace slices don't fully cover the visible time range,
    // show a gray rectangle with a "Loading..." label.
    const loadedBounds = this.bufferedBounds.bounds;
    checkerboardExcept(
      ctx,
      this.getHeight(),
      Math.max(0, timescale.timeToPx(Time.MIN)),
      Math.min(size.width, timescale.timeToPx(Time.MAX)),
      timescale.timeToPx(loadedBounds.start),
      timescale.timeToPx(loadedBounds.end),
    );
  }

  onMouseMove({x, y, timescale}: TrackMouseEvent) {
    const newHover = this.findSampleAtPos({x, y}, timescale);
    if (JSON.stringify(newHover) !== JSON.stringify(this.hover)) {
      m.redraw();
    }
    this.hover = newHover;
  }

  onMouseOut() {
    if (this.hover) {
      m.redraw();
    }
    this.hover = undefined;
  }

  renderTooltip(): m.Children {
    if (!this.hover) return undefined;
    if (this.hover.stackedValues !== undefined) {
      const rows = this.hover.stackedValues
        .slice()
        .reverse()
        .map((entry) =>
          m(
            'div',
            {
              style: {
                display: 'flex',
                alignItems: 'center',
                justifyContent: 'space-between',
                gap: '8px',
              },
            },
            [
              m(
                'span',
                {
                  style: {
                    display: 'inline-flex',
                    alignItems: 'center',
                    gap: '4px',
                  },
                },
                [
                  m('span', {
                    style: {
                      width: '8px',
                      height: '8px',
                      borderRadius: '2px',
                      background: entry.color.setAlpha(1).cssString,
                      display: 'inline-block',
                    },
                  }),
                  entry.name,
                ],
              ),
              m(
                'strong',
                Number.isNaN(entry.value)
                  ? 'NULL'
                  : this.formatYValue(
                      entry.value,
                      (v, unit) => `${v.toLocaleString()}${unit}`,
                    ),
              ),
            ],
          ),
        );
      const totalText = this.formatYValue(
        this.hover.lastDisplayValue,
        (v, unit) => `${v.toLocaleString()}${unit}`,
      );
      return m('.pf-track__tooltip', [
        ...rows,
        m(
          'div',
          {
            style: {
              display: 'flex',
              justifyContent: 'space-between',
              gap: '8px',
              borderTop: '1px solid currentColor',
              marginTop: '3px',
              paddingTop: '3px',
            },
          },
          [m('span', 'Total'), m('strong', totalText)],
        ),
      ]);
    }
    const text = this.formatYValue(
      this.hover.lastDisplayValue,
      (v, unit) => `${v.toLocaleString()}${unit}`,
    );
    return m('.pf-track__tooltip', text);
  }

  // -- Private methods --

  private findSampleAtPos(
    pos: Point2D,
    timescale: TimeScale,
  ): HoverState | undefined {
    const data = this.dataframe;
    if (!data) return undefined;

    const time = timescale.pxToHpTime(pos.x).toTime();
    if (this.endTs !== undefined && time >= this.endTs) {
      return undefined;
    }

    // Convert the screen position to a relative NS offset matching timestampsRel.
    const relNs = Number(time - data.start);
    const [left, right] = searchSegment(data.timestampsRel, relNs);
    if (left === -1) return undefined;

    const tsRel = data.timestampsRel[left];
    const lastDisplayValue = data.lastDisplayValuesF64[left];
    if (
      tsRel === undefined ||
      lastDisplayValue === undefined ||
      Number.isNaN(lastDisplayValue)
    ) {
      return undefined;
    }

    const stackedValues =
      data.stackedSeries !== undefined
        ? data.stackedSeries.map((s) => ({
            name: s.name,
            color: s.color,
            value: s.rawValuesF64[left] ?? NaN,
            top: s.tops[left] ?? NaN,
          }))
        : undefined;

    return {
      tsRel,
      tsEndRel:
        right === -1
          ? this.endTs !== undefined && this.endTs < data.end
            ? data.timestampsRelNext[left]
            : undefined
          : data.timestampsRel[right],
      lastDisplayValue,
      stackedValues,
    };
  }

  private useData(
    trackCtx: TrackRenderContext,
  ): {counters: DataFrame; limits?: Limits} | undefined {
    const {size, visibleWindow} = trackCtx;

    // Step 0: Call onInit with a constant key
    const initResult = this.initSlot.use({
      key: {init: true},
      compute: () => this.onInitFn?.() ?? Promise.resolve(),
    });

    if (initResult.isPending) {
      return undefined;
    }

    // Step 1: Get the mipmap table (created once per SQL source + options)
    // Include yMode and yDisplay in key since they affect the value expression
    const {yMode, yDisplay} = this;

    // A sqlSource can change faster than its table builds. Keep rendering the
    // previous table until the new one is ready.
    const seriesSources = this.series?.map((s) =>
      typeof s.sqlSource === 'string' ? s.sqlSource : s.sqlSource(),
    );
    const sqlSource =
      seriesSources !== undefined ? seriesSources.join('\0') : this.sqlSource;
    const tableResult = this.tableSlot.use({
      key: {
        sqlSource,
        yMode,
        yDisplay,
      },
      compute: () =>
        this.series !== undefined && seriesSources !== undefined
          ? this.createStackedMipmapTables(this.series, seriesSources)
          : this.createMipmapTable(sqlSource),
      retainOn: ['sqlSource'],
    });

    const table = tableResult.data;
    if (table === undefined) return undefined;

    // Step 2: Calculate buffered bounds and fetch counter data
    const visibleSpan = visibleWindow.toTimeSpan();
    const windowSizePx = Math.max(1, size.width);
    const bucketSize = this.computeBucketSize(
      visibleSpan.duration,
      windowSizePx,
    );
    const bounds = this.bufferedBounds.update(visibleSpan, bucketSize);

    // Step 3: Fetch counter data using QuerySlot. While the table is being
    // rebuilt (e.g. after a dynamic sqlSource changed), keep returning the
    // previous data instead of flashing an empty track.
    const queryStart = bounds.start;
    const queryEnd = bounds.end;
    const dataResult = this.dataSlot.use({
      key: {
        start: bounds.start,
        end: bounds.end,
        resolution: bounds.resolution,
        yMode,
        yDisplay,
        tableName: table.tableName,
      },
      compute: async (signal) => {
        return await this.trace.taskTracker.track(
          table.seriesTables !== undefined
            ? this.fetchStackedCounterData(
                table,
                table.seriesTables,
                queryStart,
                queryEnd,
                bounds.resolution,
                signal,
              )
            : this.fetchCounterData(
                table,
                queryStart,
                queryEnd,
                bounds.resolution,
                signal,
              ),
          'Loading counters',
        );
      },
      retainOn: ['start', 'end', 'resolution', 'tableName'],
    });

    const counters = dataResult.data;
    if (counters === undefined) return undefined;

    return {counters, limits: counters.globalLimits};
  }

  // Compute the range of values to display and range label.
  private computeYRange(
    // Global min/max across the entire counter track (all data).
    globalLimits: Limits | undefined,
    // Min/max of display values in the currently visible viewport.
    viewportLimits: Limits | undefined,
  ): {
    yMin: number;
    yMax: number;
  } {
    const {
      yRange,
      yDisplay,
      yRangeRounding,
      yOverrideMaximum: overrideYMax,
      yOverrideMinimum: overrideYMin,
    } = this;

    const limits = yRange === 'viewport' ? viewportLimits : globalLimits;
    const sharingConfig = {
      yRangeSharingKey: this.yRangeSharingKey,
      yMode: this.yMode,
      yDisplay: this.yDisplay,
      chartHeightSize: this.chartHeightSize,
    };

    let yMin: number;
    let yMax: number;

    if (limits === undefined) {
      // No finite samples in this track/viewport. Avoid contributing a
      // synthetic [0, 0] to RangeSharer (which would pull sibling minmax/log
      // tracks toward 0), while still adopting an existing shared range.
      const shared = this.rangeSharer.getRange(sharingConfig);
      yMin = shared?.[0] ?? 0;
      yMax = shared?.[1] ?? 0;
      if (overrideYMax !== undefined) {
        yMax =
          shared !== undefined ? Math.max(overrideYMax, yMax) : overrideYMax;
      }
      if (overrideYMin !== undefined) {
        yMin =
          shared !== undefined ? Math.min(overrideYMin, yMin) : overrideYMin;
      }
    } else {
      yMin = limits.min;
      yMax = limits.max;

      if (yDisplay === 'zero') {
        yMin = Math.min(0, yMin);
        yMax = Math.max(0, yMax);
      }

      if (overrideYMax !== undefined) {
        yMax = Math.max(overrideYMax, yMax);
      }

      if (overrideYMin !== undefined) {
        yMin = Math.min(overrideYMin, yMin);
      }

      if (yRangeRounding === 'human_readable') {
        if (yDisplay === 'log') {
          yMax = Math.log(roundUp(Math.exp(yMax)));
          yMin = Math.log(roundDown(Math.exp(yMin)));
        } else {
          yMax = roundUp(yMax);
          yMin = roundDown(yMin);
        }
      }

      [yMin, yMax] = this.rangeSharer.share(sharingConfig, [yMin, yMax]);
    }

    // A constant series has an empty range, which would divide by zero when
    // scaling values to pixels. Fall back to a range including zero instead.
    if (yMin === yMax) {
      if (yMax > 0) {
        yMin = 0;
      } else if (yMin < 0) {
        yMax = 0;
      } else {
        yMax = 1;
      }
    }

    return {
      yMin,
      yMax,
    };
  }

  private drawInfIntervals(
    ctx: CanvasRenderingContext2D,
    data: DataFrame,
    trackHeight: number,
    endPx: number,
    calculateX: (relNs: number) => number,
  ): void {
    const {
      timestampsRel,
      timestampsRelNext,
      minDisplayValues,
      maxDisplayValues,
      lastDisplayValues,
    } = data;
    const count = timestampsRel.length;

    const posPattern = getHatchPattern(ctx, 'rgba(217, 119, 6, 0.16)');
    const negPattern = getHatchPattern(ctx, 'rgba(124, 58, 237, 0.16)');

    ctx.save();
    ctx.font = 'bold 9px Roboto Condensed';
    ctx.textAlign = 'center';
    ctx.textBaseline = 'middle';

    for (let i = 0; i < count; i++) {
      const last = lastDisplayValues[i];
      const max = maxDisplayValues[i];
      const min = minDisplayValues[i];

      const isPosInfLast = last === Infinity;
      const isNegInfLast = last === -Infinity;
      const hasPosInf = isPosInfLast || max === Infinity;
      const hasNegInf = isNegInfLast || min === -Infinity;
      if (!hasPosInf && !hasNegInf) continue;

      const x0 = Math.max(0, calculateX(timestampsRel[i]!));
      const x1 = Math.min(endPx, calculateX(timestampsRelNext[i]!));
      if (x1 <= 0 || x0 >= endPx) continue;
      const width = Math.max(2, x1 - x0);

      if (isPosInfLast || isNegInfLast) {
        const isPos = isPosInfLast;
        const accent = isPos ? '#d97706' : '#7c3aed';
        const pattern = isPos ? posPattern : negPattern;

        // Subtle diagonal hatch across the span so +/-Inf is clearly distinct
        // from both finite filled series and empty NULL gaps.
        ctx.fillStyle =
          pattern ??
          (isPos ? 'rgba(217, 119, 6, 0.10)' : 'rgba(124, 58, 237, 0.10)');
        ctx.fillRect(x0, 0, width, trackHeight);

        // Bold 2px cap pinned to the top (+Inf) or bottom (-Inf) edge.
        ctx.fillStyle = accent;
        ctx.fillRect(x0, isPos ? 0 : trackHeight - 2, width, 2);

        // Compact +∞ / -∞ badge when the interval is wide enough.
        if (width >= 26) {
          const label = isPos ? '+∞' : '-∞';
          const badgeW = 20;
          const badgeH = 12;
          const bx = x0 + (width - badgeW) / 2;
          const by = isPos ? 4 : trackHeight - badgeH - 4;
          ctx.fillStyle = accent;
          ctx.beginPath();
          ctx.roundRect(bx, by, badgeW, badgeH, 3);
          ctx.fill();
          ctx.fillStyle = '#ffffff';
          ctx.fillText(label, bx + badgeW / 2, by + badgeH / 2 + 0.5);
        }
      } else {
        // Zoomed-out bucket with finite last value but an embedded +/-Inf spike:
        // draw a crisp 2px edge cap so spikes remain visible at any zoom level.
        const capW = Math.max(3, width);
        if (hasPosInf) {
          ctx.fillStyle = '#d97706';
          ctx.fillRect(x0, 0, capW, 2);
        }
        if (hasNegInf) {
          ctx.fillStyle = '#7c3aed';
          ctx.fillRect(x0, trackHeight - 2, capW, 2);
        }
      }
    }

    ctx.restore();
  }

  private drawLabel(
    ctx: CanvasRenderingContext2D,
    colors: TrackRenderContext['colors'],
    text: string,
    x: number,
    y: number,
    baseline: CanvasTextBaseline,
  ): void {
    const pad = 2;
    const leftPad = 4;
    ctx.textBaseline = baseline;
    const metrics = ctx.measureText(text);
    const textHeight =
      metrics.actualBoundingBoxAscent + metrics.actualBoundingBoxDescent;
    const rectY = y - metrics.actualBoundingBoxAscent - pad;
    ctx.fillStyle = colors.COLOR_BACKGROUND;
    ctx.globalAlpha = 0.6;
    ctx.fillRect(
      0,
      rectY,
      leftPad +
        metrics.actualBoundingBoxLeft +
        metrics.actualBoundingBoxRight +
        pad,
      textHeight + 2 * pad,
    );
    ctx.fillStyle = colors.COLOR_TEXT;
    ctx.globalAlpha = 1;
    ctx.fillText(text, x + leftPad, y);
  }

  private formatYValue(
    value: number,
    fmt: (v: number, unit: string) => string = formatNumber,
  ): string {
    const {yMode, yDisplay} = this;
    const v = yDisplay === 'log' ? Math.exp(value) : value;

    if (!Number.isFinite(v)) {
      const sym = v === Infinity ? '+∞' : v === -Infinity ? '-∞' : 'NaN';
      const unitStr = yMode === 'rate' ? this.rateUnit : this.unit;
      const prefix = yMode === 'delta' ? '\u0394' : '';
      return unitStr ? `${prefix}${sym} ${unitStr}` : `${prefix}${sym}`;
    }

    switch (yMode) {
      case 'value':
        return fmt(v, this.unit);
      case 'delta':
        return `\u0394${fmt(v, this.unit)}`;
      case 'rate':
        return fmt(v, this.rateUnit);
      default:
        assertUnreachable(yMode);
    }
  }

  // Returns the SQL query feeding the counter mipmap table. The underlying
  // sqlSource has `ts` and `value` columns.
  private getMipmapSourceQuery(sqlSource: string): string {
    const {yMode, yDisplay} = this;
    const rawQuery = `
      SELECT
        ts,
        ${counterValueExpression(yMode)} AS value
      FROM (${sqlSource})
    `;

    if (yDisplay === 'log') {
      // Preserve NULL samples as gaps instead of mapping ln(NULL) to 0.
      return `
        SELECT
          ts,
          CASE
            WHEN value IS NULL THEN NULL
            ELSE ifnull(ln(value), 0)
          END AS value
        FROM (${rawQuery})
      `;
    }
    return rawQuery;
  }

  // Compute bucket size for a given time span and pixel width
  private computeBucketSize(
    spanDuration: duration,
    windowSizePx: number,
  ): duration {
    const nsPerPx = Math.max(1, Number(spanDuration) / windowSizePx);
    const bucketNs = nsPerPx / BUCKETS_PER_PIXEL;
    const exp = Math.ceil(Math.log2(Math.max(1, bucketNs)));
    return BigInt(Math.pow(2, exp)) as duration;
  }

  private async createStackedMipmapTables(
    series: ReadonlyArray<CounterSeries>,
    seriesSources: ReadonlyArray<string>,
  ): Promise<MipmapTableResult> {
    const created: MipmapTableResult[] = [];
    const seriesTables: MipmapSeriesTable[] = [];
    try {
      for (let i = 0; i < series.length; i++) {
        const s = series[i]!;
        const res = await this.createMipmapTable(seriesSources[i]!);
        created.push(res);
        const hue = Math.round(
          ((i * 360) / Math.max(series.length, 1) + 200) % 360,
        );
        seriesTables.push({
          name: s.name,
          tableName: res.tableName,
          color: s.color ?? new HSLColor([hue, 55, 50], 0.75),
        });
      }
    } catch (e) {
      for (const t of created) {
        await t[Symbol.asyncDispose]();
      }
      throw e;
    }

    // Upper bound on stacked global limits is the sum of per-series extrema.
    let globalMin = 0;
    let globalMax = 0;
    let hasLimits = false;
    for (const t of created) {
      if (t.globalLimits === undefined) continue;
      hasLimits = true;
      if (t.globalLimits.min < 0) globalMin += t.globalLimits.min;
      if (t.globalLimits.max > 0) globalMax += t.globalLimits.max;
    }

    return {
      tableName: seriesTables.map((t) => t.tableName).join(','),
      seriesTables,
      globalLimits: hasLimits ? {min: globalMin, max: globalMax} : undefined,
      [Symbol.asyncDispose]: async () => {
        for (const t of created) {
          await t[Symbol.asyncDispose]();
        }
      },
    };
  }

  private async fetchStackedCounterData(
    table: MipmapTableResult,
    seriesTables: ReadonlyArray<MipmapSeriesTable>,
    start: time,
    end: time,
    resolution: duration,
    signal: CancellationSignal,
  ): Promise<DataFrame> {
    const effectiveEnd =
      this.endTs !== undefined ? Time.min(end, this.endTs) : end;
    if (effectiveEnd <= start) {
      const empty = new Float32Array(0);
      return {
        start,
        end,
        timestampsRel: empty,
        timestampsRelNext: empty,
        minDisplayValues: empty,
        maxDisplayValues: empty,
        lastDisplayValues: empty,
        lastDisplayValuesF64: new Float64Array(0),
        hasNonFinite: false,
        finiteMinDisplayValues: empty,
        finiteMaxDisplayValues: empty,
        finiteLastDisplayValues: empty,
        stackedSeries: [],
        limits: {min: 0, max: 0},
        globalLimits: table.globalLimits,
      };
    }

    const rawSeries: Array<{
      readonly name: string;
      readonly color: HSLColor;
      readonly timestampsRel: Float64Array;
      readonly valuesF64: Float64Array;
    }> = [];

    for (const st of seriesTables) {
      const queryRes = await this.engine.query(`
        SELECT
          MAX(0, MIN(last_ts - ${start}, ${effectiveEnd} - ${start})) AS tsRel,
          last_value AS lastDisplayValue
        FROM ${st.tableName}(
          ${start},
          ${effectiveEnd},
          ${resolution}
        );
      `);
      if (signal.isCancelled) throw TASK_CANCELLED;
      const cols = queryRes.decodeColumns(
        {tsRel: NUM, lastDisplayValue: NUM},
        {nullAsNaN: true},
      );
      rawSeries.push({
        name: st.name,
        color: st.color,
        timestampsRel: cols.tsRel,
        valuesF64: cols.lastDisplayValue,
      });
    }

    const merged = mergeStackedSeries(rawSeries, Number(effectiveEnd - start));
    return {
      start,
      end,
      timestampsRel: merged.timestampsRel,
      timestampsRelNext: merged.timestampsRelNext,
      minDisplayValues: merged.totalsF32,
      maxDisplayValues: merged.totalsF32,
      lastDisplayValues: merged.totalsF32,
      lastDisplayValuesF64: merged.totalsF64,
      hasNonFinite: false,
      finiteMinDisplayValues: merged.totalsF32,
      finiteMaxDisplayValues: merged.totalsF32,
      finiteLastDisplayValues: merged.totalsF32,
      stackedSeries: merged.series,
      limits: merged.limits,
      globalLimits: table.globalLimits,
    };
  }

  // Creates the mipmap table - called declaratively from render via QuerySlot
  private async createMipmapTable(
    sqlSource: string,
  ): Promise<MipmapTableResult> {
    const table = await createVirtualTable({
      engine: this.engine,
      using: `__intrinsic_counter_mipmap((
        ${this.getMipmapSourceQuery(sqlSource)}
      ))`,
    });

    // Fetch the global limits across all time, as a single bucket. A changed
    // sqlSource rebuilds the table, which reloads them.
    const limitsQuery = await this.engine.query(`
      SELECT
        min_value AS min,
        max_value AS max
      FROM ${table.name}(
        ${Time.MIN},
        ${Time.MAX},
        ${Time.MAX - Time.MIN}
      );
    `);

    const limits = limitsQuery.maybeFirstRow({
      min: NUM_NULL,
      max: NUM_NULL,
    });
    let globalLimits: Limits | undefined =
      limits !== undefined && limits.min !== null && limits.max !== null
        ? {min: limits.min, max: limits.max}
        : undefined;

    // If any sample is +/-Infinity, exclude infinities so the Y-axis scales to
    // the finite values instead of collapsing them to a flat line.
    if (
      globalLimits !== undefined &&
      (!Number.isFinite(globalLimits.min) || !Number.isFinite(globalLimits.max))
    ) {
      const finiteLimitsQuery = await this.engine.query(`
        SELECT
          MIN(CASE WHEN ABS(value) < 9e999 THEN value END) AS min,
          MAX(CASE WHEN ABS(value) < 9e999 THEN value END) AS max
        FROM (${this.getMipmapSourceQuery(sqlSource)})
      `);
      const finiteLimits = finiteLimitsQuery.maybeFirstRow({
        min: NUM_NULL,
        max: NUM_NULL,
      });
      globalLimits =
        finiteLimits !== undefined &&
        finiteLimits.min !== null &&
        finiteLimits.max !== null
          ? {min: finiteLimits.min, max: finiteLimits.max}
          : undefined;
    }

    return {
      tableName: table.name,
      globalLimits,
      [Symbol.asyncDispose]: async () => {
        await table[Symbol.asyncDispose]();
      },
    };
  }

  // Fetches counter data for the given bounds - called from QuerySlot
  private async fetchCounterData(
    table: MipmapTableResult,
    start: time,
    end: time,
    resolution: duration,
    signal: CancellationSignal,
  ): Promise<DataFrame> {
    const effectiveEnd =
      this.endTs !== undefined ? Time.min(end, this.endTs) : end;
    if (effectiveEnd <= start) {
      const empty = new Float32Array(0);
      return {
        start,
        end,
        timestampsRel: empty,
        timestampsRelNext: empty,
        minDisplayValues: empty,
        maxDisplayValues: empty,
        lastDisplayValues: empty,
        lastDisplayValuesF64: new Float64Array(0),
        hasNonFinite: false,
        finiteMinDisplayValues: empty,
        finiteMaxDisplayValues: empty,
        finiteLastDisplayValues: empty,
        limits: undefined,
        globalLimits: table.globalLimits,
      };
    }

    const queryRes = await this.engine.query(`
      SELECT
        min_value AS minDisplayValue,
        max_value AS maxDisplayValue,
        MAX(0, MIN(last_ts - ${start}, ${effectiveEnd} - ${start})) AS tsRel,
        last_value AS lastDisplayValue
      FROM ${table.tableName}(
        ${start},
        ${effectiveEnd},
        ${resolution}
      );
    `);

    if (signal.isCancelled) throw TASK_CANCELLED;

    const cols = queryRes.decodeColumns(
      {
        tsRel: NUM,
        minDisplayValue: NUM,
        maxDisplayValue: NUM,
        lastDisplayValue: NUM,
      },
      {nullAsNaN: true},
    );
    const tsRelCol = cols.tsRel;
    const minCol = cols.minDisplayValue;
    const maxCol = cols.maxDisplayValue;
    const lastCol = cols.lastDisplayValue;

    const numRows = queryRes.numRows();
    const timestampsRel = new Float32Array(tsRelCol);
    const minDisplayValues = new Float32Array(minCol);
    const maxDisplayValues = new Float32Array(maxCol);
    const lastDisplayValues = new Float32Array(lastCol);

    let min = Infinity;
    let max = -Infinity;
    let hasNonFinite = false;
    for (let row = 0; row < numRows; row++) {
      const rowMin = minCol[row];
      const rowMax = maxCol[row];
      const rowLast = lastCol[row];
      if (rowMin !== undefined) {
        if (Number.isFinite(rowMin)) {
          min = Math.min(min, rowMin);
        } else if (!Number.isNaN(rowMin)) {
          hasNonFinite = true;
        }
      }
      if (rowMax !== undefined) {
        if (Number.isFinite(rowMax)) {
          max = Math.max(max, rowMax);
        } else if (!Number.isNaN(rowMax)) {
          hasNonFinite = true;
        }
      }
      if (
        rowLast !== undefined &&
        !Number.isFinite(rowLast) &&
        !Number.isNaN(rowLast)
      ) {
        hasNonFinite = true;
      }
    }

    let finiteMinDisplayValues = minDisplayValues;
    let finiteMaxDisplayValues = maxDisplayValues;
    let finiteLastDisplayValues = lastDisplayValues;
    if (hasNonFinite) {
      finiteMinDisplayValues = new Float32Array(numRows);
      finiteMaxDisplayValues = new Float32Array(numRows);
      finiteLastDisplayValues = new Float32Array(numRows);
      for (let row = 0; row < numRows; row++) {
        const mn = minDisplayValues[row]!;
        const mx = maxDisplayValues[row]!;
        const ls = lastDisplayValues[row]!;
        finiteMinDisplayValues[row] = Number.isFinite(mn) ? mn : NaN;
        finiteMaxDisplayValues[row] = Number.isFinite(mx) ? mx : NaN;
        finiteLastDisplayValues[row] = Number.isFinite(ls) ? ls : NaN;
      }
    }
    const limits: Limits | undefined = min <= max ? {min, max} : undefined;

    // timestampsRelNext[i] = timestampsRel[i+1], last element = effectiveEnd - start.
    const timestampsRelNext = new Float32Array(numRows);
    if (numRows > 1) {
      timestampsRelNext.set(timestampsRel.subarray(1));
    }
    if (numRows > 0) {
      timestampsRelNext[numRows - 1] = Number(effectiveEnd - start);
    }

    return {
      start,
      end,
      timestampsRel,
      timestampsRelNext,
      minDisplayValues,
      maxDisplayValues,
      lastDisplayValues,
      lastDisplayValuesF64: lastCol,
      hasNonFinite,
      finiteMinDisplayValues,
      finiteMaxDisplayValues,
      finiteLastDisplayValues,
      limits,
      globalLimits: table.globalLimits,
    };
  }

  protected get engine() {
    return this.trace.engine;
  }

  // The current SQL source, re-evaluated on every access if it's a function.
  protected get sqlSource(): string {
    return this.getSqlSource();
  }
}

// Returns a SQL expression that computes the display value from a table
// with `ts` and `value` columns, given the counter mode.
export function counterValueExpression(yMode: YMode): string {
  switch (yMode) {
    case 'value':
      return 'value';
    case 'delta':
      return 'lead(value, 1, value) over (order by ts) - value';
    case 'rate':
      return '(lead(value, 1, value) over (order by ts) - value) / ((lead(ts, 1, 100) over (order by ts) - ts) / 1e9)';
    default:
      assertUnreachable(yMode);
  }
}

// Returns the display label for a counter value given the mode.
export function counterDisplayLabel(yMode: YMode): string {
  switch (yMode) {
    case 'value':
      return 'Value';
    case 'delta':
      return 'Delta';
    case 'rate':
      return 'Rate';
    default:
      assertUnreachable(yMode);
  }
}

// Returns the unit string for a counter value given the mode.
export function counterDisplayUnit(
  yMode: YMode,
  unit: string,
  rateUnit: string,
): string {
  switch (yMode) {
    case 'value':
      return unit;
    case 'delta':
      return `\u0394${unit}`;
    case 'rate':
      return rateUnit;
    default:
      assertUnreachable(yMode);
  }
}

// Rounds n up to the next human-readable value.
function roundUp(n: number): number {
  if (n === 0) return 0;
  const exp = Math.ceil(Math.log10(Math.abs(n)));
  const step = Math.pow(10, exp) / 20;
  return Math.ceil(n / step) * step;
}

// Rounds n down to the previous human-readable value.
function roundDown(n: number): number {
  if (n === 0) return 0;
  const exp = Math.ceil(Math.log10(Math.abs(n)));
  const step = Math.pow(10, exp) / 20;
  return Math.floor(n / step) * step;
}

export function mergeStackedSeries(
  rawSeries: ReadonlyArray<{
    readonly name: string;
    readonly color: HSLColor;
    readonly timestampsRel: Float64Array;
    readonly valuesF64: Float64Array;
  }>,
  endRelNs: number,
): {
  readonly timestampsRel: Float32Array;
  readonly timestampsRelNext: Float32Array;
  readonly totalsF32: Float32Array;
  readonly totalsF64: Float64Array;
  readonly series: ReadonlyArray<StackedSeriesFrame>;
  readonly limits: Limits;
} {
  const numSeries = rawSeries.length;
  // Collect sorted unique timestamps across all series.
  const allTs: number[] = [];
  for (const s of rawSeries) {
    for (let i = 0; i < s.timestampsRel.length; i++) {
      allTs.push(s.timestampsRel[i]!);
    }
  }
  allTs.sort((a, b) => a - b);

  const uniqueTs: number[] = [];
  for (let i = 0; i < allTs.length; i++) {
    const t = allTs[i]!;
    if (uniqueTs.length === 0 || uniqueTs[uniqueTs.length - 1] !== t) {
      uniqueTs.push(t);
    }
  }

  const n = uniqueTs.length;
  const timestampsRel = new Float32Array(uniqueTs);
  const timestampsRelNext = new Float32Array(n);
  if (n > 1) {
    timestampsRelNext.set(timestampsRel.subarray(1));
  }
  if (n > 0) {
    timestampsRelNext[n - 1] = endRelNs;
  }

  const cursors = new Int32Array(numSeries);
  const currentVals = new Float64Array(numSeries).fill(NaN);
  const baselinesArr = rawSeries.map(() => new Float32Array(n));
  const topsArr = rawSeries.map(() => new Float32Array(n));
  const rawValsArr = rawSeries.map(() => new Float64Array(n));
  const totalsF64 = new Float64Array(n);
  const totalsF32 = new Float32Array(n);

  let min = 0;
  let max = 0;

  for (let i = 0; i < n; i++) {
    const t = uniqueTs[i]!;
    let cumPos = 0;
    let cumNeg = 0;
    let total = 0;
    let anyValid = false;

    for (let s = 0; s < numSeries; s++) {
      const tsArr = rawSeries[s]!.timestampsRel;
      const valArr = rawSeries[s]!.valuesF64;
      let c = cursors[s]!;
      while (c < tsArr.length && tsArr[c]! <= t) {
        currentVals[s] = valArr[c]!;
        c++;
      }
      cursors[s] = c;

      const v = currentVals[s]!;
      rawValsArr[s]![i] = v;
      if (Number.isFinite(v)) {
        anyValid = true;
        total += v;
        if (v >= 0) {
          baselinesArr[s]![i] = cumPos;
          cumPos += v;
          topsArr[s]![i] = cumPos;
        } else {
          baselinesArr[s]![i] = cumNeg;
          cumNeg += v;
          topsArr[s]![i] = cumNeg;
        }
      } else {
        baselinesArr[s]![i] = NaN;
        topsArr[s]![i] = NaN;
      }
    }

    totalsF64[i] = anyValid ? total : NaN;
    totalsF32[i] = anyValid ? total : NaN;
    if (anyValid) {
      min = Math.min(min, cumNeg);
      max = Math.max(max, cumPos);
    }
  }

  const series: StackedSeriesFrame[] = rawSeries.map((s, idx) => ({
    name: s.name,
    color: s.color,
    baselines: baselinesArr[idx]!,
    tops: topsArr[idx]!,
    rawValuesF64: rawValsArr[idx]!,
  }));

  return {
    timestampsRel,
    timestampsRelNext,
    totalsF32,
    totalsF64,
    series,
    limits: {min, max},
  };
}

const hatchPatternCache = new Map<string, CanvasPattern | null>();

function getHatchPattern(
  ctx: CanvasRenderingContext2D,
  strokeStyle: string,
): CanvasPattern | null {
  const cached = hatchPatternCache.get(strokeStyle);
  if (cached !== undefined) return cached;
  if (typeof document === 'undefined') return null;

  const tile = document.createElement('canvas');
  tile.width = 8;
  tile.height = 8;
  const tctx = tile.getContext('2d');
  if (tctx === null) return null;

  tctx.strokeStyle = strokeStyle;
  tctx.lineWidth = 1.5;
  tctx.beginPath();
  tctx.moveTo(-2, 10);
  tctx.lineTo(10, -2);
  tctx.moveTo(-2, 2);
  tctx.lineTo(2, -2);
  tctx.moveTo(6, 10);
  tctx.lineTo(10, 6);
  tctx.stroke();

  const pattern = ctx.createPattern(tile, 'repeat');
  hatchPatternCache.set(strokeStyle, pattern);
  return pattern;
}
