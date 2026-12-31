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
import {describe, expect, test, vi} from 'vitest';
import {ensureExists} from '../../base/assert';
import {Time, type time} from '../../base/time';
import {createFakeTraceImpl} from '../../core/fake_trace_impl';
import {TimestampFormat} from '../../public/timeline';
import type {Trace} from '../../public/trace';
import {OverlayContainer} from '../../widgets/overlay_container';
import {DurationPrecisionMenuItem} from './duration_precision_menu_items';
import {Timestamp} from './timestamp';
import {TimestampFormatMenuItem} from './timestamp_format_menu';

const OCT_1_00_00_00_NS = 1_790_812_800_000_000_000n;
const OCT_1_14_23_05_NS = 1_790_864_585_123_456_789n;
const OCT_2_01_02_03_NS = 1_790_902_923_004_005_006n;

function createTestTrace(opts?: {
  start?: time;
  end?: time;
  unixOffset?: time;
  tzOffMin?: number;
  timestampFormat?: TimestampFormat;
}): Trace {
  const trace = createFakeTraceImpl({
    traceInfo: {
      start: opts?.start ?? Time.fromRaw(OCT_1_00_00_00_NS),
      end: opts?.end ?? Time.fromRaw(OCT_2_01_02_03_NS),
      unixOffset: opts?.unixOffset ?? Time.ZERO,
      tzOffMin: opts?.tzOffMin ?? 0,
    },
  });
  trace.app.settings.resetAll();
  if (opts?.timestampFormat !== undefined) {
    trace.timeline.timestampFormat = opts.timestampFormat;
  }
  return trace;
}

function renderTimestamp(trace: Trace, ts: time): string | undefined {
  const container = document.createElement('div');
  m.render(container, m(Timestamp, {trace, ts}));
  return container.textContent ?? undefined;
}

describe('Timestamp widget', () => {
  test('renders ISO-8601 for realtime formats', () => {
    const trace = createTestTrace({
      tzOffMin: -420,
      timestampFormat: TimestampFormat.UTC,
    });

    const renderTs = (ns: bigint) => renderTimestamp(trace, Time.fromRaw(ns));

    // Multi-day timestamps keep calendar dates instead of toDomainTime() offsets.
    expect(renderTs(OCT_1_14_23_05_NS)).toBe('2026-10-01T14:23:05.123456789Z');
    expect(renderTs(OCT_2_01_02_03_NS)).toBe('2026-10-02T01:02:03.004005006Z');

    trace.timeline.timestampFormat = TimestampFormat.TraceTz;
    expect(renderTs(OCT_1_14_23_05_NS)).toBe(
      '2026-10-01T07:23:05.123456789-07:00',
    );

    trace.timeline.timestampFormat = TimestampFormat.CustomTimezone;
    trace.timeline.timezoneOverride.set(
      '(UTC+05:30) Mumbai, New Delhi, Kolkata, Colombo',
    );
    expect(renderTs(OCT_1_14_23_05_NS)).toBe(
      '2026-10-01T19:53:05.123456789+05:30',
    );

    // Boot-clock trace (non-zero unixOffset).
    const bootTs = 10_000_000_000n;
    const bootTrace = createTestTrace({
      start: Time.fromRaw(0n),
      end: Time.fromRaw(bootTs * 2n),
      unixOffset: Time.fromRaw(bootTs - OCT_1_14_23_05_NS),
      timestampFormat: TimestampFormat.UTC,
    });
    expect(renderTimestamp(bootTrace, Time.fromRaw(bootTs))).toBe(
      '2026-10-01T14:23:05.123456789Z',
    );
  });

  test('renders non-realtime timestamp formats', () => {
    const trace = createTestTrace({
      start: Time.fromRaw(1_000_000_000n),
      end: Time.fromRaw(10_000_000_000n),
    });
    const ts = Time.fromRaw(3_500_000_000n);
    const cases: ReadonlyArray<[TimestampFormat, string]> = [
      [TimestampFormat.Timecode, '00:00:02.500000000'],
      [TimestampFormat.TraceNs, '3500000000'],
      [TimestampFormat.TraceNsLocale, 3_500_000_000n.toLocaleString()],
      [TimestampFormat.Seconds, '2.5 s'],
      [TimestampFormat.Milliseconds, '2500 ms'],
      [TimestampFormat.Microseconds, '2500000 µs'],
    ];

    for (const [fmt, expected] of cases) {
      trace.timeline.timestampFormat = fmt;
      expect(renderTimestamp(trace, ts)).toBe(expected);
    }
  });
});

function findMenuItem(
  root: ParentNode,
  label: string,
): HTMLButtonElement | undefined {
  return Array.from(
    root.querySelectorAll<HTMLButtonElement>('.pf-menu-item'),
  ).find(
    (el) =>
      el.querySelector('.pf-menu-item__label')?.textContent?.trim() === label,
  );
}

describe('Local timezone format menu & widget', () => {
  test('renders Local ISO-8601 with per-timestamp DST offset', () => {
    const decTs = Time.fromRaw(
      BigInt(Date.UTC(2026, 11, 15, 14, 23, 5)) * 1_000_000n + 123_456_789n,
    );
    const spy = vi
      .spyOn(Date.prototype, 'getTimezoneOffset')
      .mockImplementation(function (this: Date) {
        // Simulate PDT (-07:00) in October, PST (-08:00) in December.
        return this.getUTCMonth() === 9 ? 420 : 480;
      });
    try {
      const trace = createTestTrace({
        start: Time.fromRaw(OCT_1_00_00_00_NS),
        unixOffset: Time.ZERO,
        tzOffMin: 60, // Trace TZ ignored in Local mode.
        timestampFormat: TimestampFormat.Local,
      });

      expect(renderTimestamp(trace, Time.fromRaw(OCT_1_14_23_05_NS))).toBe(
        '2026-10-01T07:23:05.123456789-07:00',
      );
      expect(renderTimestamp(trace, decTs)).toBe(
        '2026-12-15T06:23:05.123456789-08:00',
      );
    } finally {
      spy.mockRestore();
    }
  });

  test('TimestampFormatMenuItem lists and selects Realtime (Local)', () => {
    const spy = vi
      .spyOn(Date.prototype, 'getTimezoneOffset')
      .mockReturnValue(480); // UTC-08:00
    const container = document.createElement('div');
    try {
      const trace = createTestTrace({
        timestampFormat: TimestampFormat.Timecode,
      });
      const rerender = () =>
        m.render(
          container,
          m(OverlayContainer, m(TimestampFormatMenuItem, {trace})),
        );
      rerender();

      ensureExists(findMenuItem(container, 'Time format')).click();
      rerender();

      ensureExists(
        findMenuItem(container, 'Realtime (Local - UTC-08:00)'),
      ).click();
      expect(trace.timeline.timestampFormat).toBe(TimestampFormat.Local);
    } finally {
      m.render(container, null);
      spy.mockRestore();
    }
  });

  test('DurationPrecisionMenuItem is enabled in Local mode', () => {
    const container = document.createElement('div');
    const trace = createTestTrace({timestampFormat: TimestampFormat.Local});
    m.render(container, m(DurationPrecisionMenuItem, {trace}));

    expect(
      ensureExists(findMenuItem(container, 'Duration precision')).disabled,
    ).toBe(false);
  });
});
