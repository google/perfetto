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
import {afterEach, beforeEach, describe, expect, test} from 'vitest';
import {ensureExists} from '../../base/assert';
import {Time, type time} from '../../base/time';
import {createFakeTraceImpl} from '../../core/fake_trace_impl';
import {raf} from '../../core/raf_scheduler';
import {RealtimeTimestampStyle, TimestampFormat} from '../../public/timeline';
import type {Trace} from '../../public/trace';
import {RealtimeTimestampStyleMenuItem} from './realtime_timestamp_style_menu_items';
import {Timestamp} from './timestamp';

const OCT_1_00_00_00_NS = 1_790_812_800_000_000_000n;
const OCT_1_14_23_05_NS = 1_790_864_585_123_456_789n;
const OCT_2_01_02_03_NS = 1_790_902_923_004_005_006n;

function createTestTrace(opts?: {
  start?: time;
  end?: time;
  unixOffset?: time;
  tzOffMin?: number;
  timestampFormat?: TimestampFormat;
  realtimeTimestampStyle?: RealtimeTimestampStyle;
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
  if (opts?.realtimeTimestampStyle !== undefined) {
    trace.timeline.realtimeTimestampStyle = opts.realtimeTimestampStyle;
  }
  return trace;
}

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

let container: HTMLElement;

beforeEach(() => {
  container = document.createElement('div');
  document.body.appendChild(container);
});

afterEach(() => {
  m.render(container, null);
  container.remove();
});

describe('Timestamp widget', () => {
  test('renders ISO-8601 by default and switches to TimeOfDay for realtime formats', () => {
    const trace = createTestTrace({
      tzOffMin: -420,
      timestampFormat: TimestampFormat.UTC,
    });
    expect(trace.timeline.realtimeTimestampStyle).toBe(
      RealtimeTimestampStyle.Iso8601,
    );

    const renderTs = (ns: bigint) => {
      m.render(container, m(Timestamp, {trace, ts: Time.fromRaw(ns)}));
      return container.textContent;
    };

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

    trace.timeline.timestampFormat = TimestampFormat.UTC;
    trace.timeline.realtimeTimestampStyle = RealtimeTimestampStyle.TimeOfDay;
    expect(renderTs(OCT_1_14_23_05_NS)).toBe('14:23:05.123456789');
    expect(renderTs(OCT_2_01_02_03_NS)).toBe('1d01:02:03.004005006');

    // Boot-clock trace (non-zero unixOffset) in Iso8601 mode.
    const bootTs = 10_000_000_000n;
    const bootTrace = createTestTrace({
      start: Time.fromRaw(0n),
      end: Time.fromRaw(bootTs * 2n),
      unixOffset: Time.fromRaw(bootTs - OCT_1_14_23_05_NS),
      timestampFormat: TimestampFormat.UTC,
    });
    m.render(
      container,
      m(Timestamp, {trace: bootTrace, ts: Time.fromRaw(bootTs)}),
    );
    expect(container.textContent).toBe('2026-10-01T14:23:05.123456789Z');
  });

  test('leaves non-realtime timestamp formats unaffected by realtimeTimestampStyle', () => {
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
      m.render(container, m(Timestamp, {trace, ts}));
      expect(container.textContent).toBe(expected);
    }
  });

  test('includes Realtime display submenu below Time format and toggles style', async () => {
    const trace = createTestTrace({timestampFormat: TimestampFormat.UTC});
    const flush = () =>
      new Promise<void>((resolve) => raf.scheduleFullRedraw(resolve));

    m.mount(container, {
      view: () => m(Timestamp, {trace, ts: Time.fromRaw(OCT_1_14_23_05_NS)}),
    });
    try {
      ensureExists(container.querySelector<HTMLElement>('.pf-anchor')).click();
      await flush();

      const labels = Array.from(
        document.body.querySelectorAll('.pf-popup .pf-menu-item__label'),
      ).map((el) => el.textContent?.trim());
      expect(labels).toEqual([
        'Copy raw value',
        'Time format',
        'Realtime display',
      ]);

      ensureExists(findMenuItem(document.body, 'Realtime display')).click();
      await flush();

      const isoBtn = ensureExists(findMenuItem(document.body, 'ISO-8601'));
      const todBtn = ensureExists(findMenuItem(document.body, 'Time of day'));
      expect(isoBtn.classList.contains('pf-active')).toBe(true);
      expect(todBtn.classList.contains('pf-active')).toBe(false);

      todBtn.click();
      await flush();
      expect(trace.timeline.realtimeTimestampStyle).toBe(
        RealtimeTimestampStyle.TimeOfDay,
      );
      expect(container.textContent).toBe('14:23:05.123456789');

      ensureExists(container.querySelector<HTMLElement>('.pf-anchor')).click();
      await flush();
      ensureExists(findMenuItem(document.body, 'Realtime display')).click();
      await flush();
      ensureExists(findMenuItem(document.body, 'ISO-8601')).click();
      await flush();
      expect(trace.timeline.realtimeTimestampStyle).toBe(
        RealtimeTimestampStyle.Iso8601,
      );
    } finally {
      m.mount(container, null);
    }
  });
});

describe('RealtimeTimestampStyleMenuItem', () => {
  test.each([
    TimestampFormat.UTC,
    TimestampFormat.TraceTz,
    TimestampFormat.CustomTimezone,
  ])('is enabled in %s format even when unixOffset is zero', (fmt) => {
    const trace = createTestTrace({timestampFormat: fmt});
    m.render(container, m(RealtimeTimestampStyleMenuItem, {trace}));
    expect(
      ensureExists(findMenuItem(container, 'Realtime display')).disabled,
    ).toBe(false);
  });

  test.each([
    TimestampFormat.Timecode,
    TimestampFormat.Seconds,
    TimestampFormat.Milliseconds,
    TimestampFormat.Microseconds,
    TimestampFormat.TraceNs,
    TimestampFormat.TraceNsLocale,
  ])('is disabled with tooltip in non-realtime format %s', (fmt) => {
    const trace = createTestTrace({
      timestampFormat: fmt,
      unixOffset: Time.fromRaw(-1_000_000_000_000n),
    });
    m.render(container, m(RealtimeTimestampStyleMenuItem, {trace}));
    const item = ensureExists(findMenuItem(container, 'Realtime display'));
    expect(item.disabled).toBe(true);
    expect(item.title).toBe(
      'Only configurable when using a Realtime or Custom timezone format',
    );
  });
});
