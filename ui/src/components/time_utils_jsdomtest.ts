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
import {describe, expect, test} from 'vitest';
import {ensureExists} from '../base/assert';
import {Time} from '../base/time';
import {createFakeTraceImpl} from '../core/fake_trace_impl';
import {DurationPrecision, TimestampFormat} from '../public/timeline';
import {formatDuration, renderIso8601Timestamp} from './time_utils';

function render(epochNs: bigint, tzOffMin = 0): string | undefined {
  const container = document.createElement('div');
  m.render(container, renderIso8601Timestamp(epochNs, tzOffMin));
  return container.textContent ?? undefined;
}

// 2026-10-01T14:23:05.000000000Z in Unix epoch nanoseconds.
const OCT_1_14_23_05_NS = 1_790_864_585_000_000_000n;

describe('renderIso8601Timestamp', () => {
  test('renders UTC with nanosecond precision and CSS digit-group spans', () => {
    const container = document.createElement('div');
    m.render(
      container,
      renderIso8601Timestamp(OCT_1_14_23_05_NS + 123_456_789n, 0),
    );
    const el = ensureExists(container.querySelector('.pf-timecode'));
    // No literal whitespace in DOM textContent so copy-paste yields RFC 3339.
    expect(el.textContent).toBe('2026-10-01T14:23:05.123456789Z');
    expect(el.querySelector('.pf-timecode-hms')?.textContent).toBe(
      '2026-10-01T14:23:05',
    );
    expect(el.querySelector('.pf-timecode-millis')?.textContent).toBe('123');
    expect(el.querySelector('.pf-timecode-micros')?.textContent).toBe('456');
    expect(el.querySelector('.pf-timecode-nanos')?.textContent).toBe('789');

    expect(render(OCT_1_14_23_05_NS + 1n)).toBe(
      '2026-10-01T14:23:05.000000001Z',
    );
  });

  test('renders signed timezone offsets including date rollovers', () => {
    expect(render(OCT_1_14_23_05_NS, 0)).toBe('2026-10-01T14:23:05.000000000Z');
    expect(render(OCT_1_14_23_05_NS, -420)).toBe(
      '2026-10-01T07:23:05.000000000-07:00',
    );
    expect(render(OCT_1_14_23_05_NS, 330)).toBe(
      '2026-10-01T19:53:05.000000000+05:30',
    );
    expect(render(OCT_1_14_23_05_NS, -210)).toBe(
      '2026-10-01T10:53:05.000000000-03:30',
    );
    // Roll backwards across midnight.
    const twoAmUtc = BigInt(Date.UTC(2026, 9, 1, 2, 0, 0)) * 1_000_000n;
    expect(render(twoAmUtc, -420)).toBe('2026-09-30T19:00:00.000000000-07:00');
    // Roll forwards across midnight (UTC+14:00).
    expect(render(OCT_1_14_23_05_NS, 840)).toBe(
      '2026-10-02T04:23:05.000000000+14:00',
    );
  });

  test('handles epoch, negative timestamps, expanded years, and overflow', () => {
    expect(render(0n)).toBe('1970-01-01T00:00:00.000000000Z');
    expect(render(-1n)).toBe('1969-12-31T23:59:59.999999999Z');
    expect(render(-1_000_000_000n)).toBe('1969-12-31T23:59:59.000000000Z');
    expect(render(-1_000_000_001n)).toBe('1969-12-31T23:59:58.999999999Z');
    expect(render(0n, -420)).toBe('1969-12-31T17:00:00.000000000-07:00');
    expect(render(Time.MAX)).toBe('2262-04-11T23:47:16.854775807Z');

    const early = new Date(0);
    early.setUTCFullYear(70, 2, 4);
    early.setUTCHours(5, 6, 7, 0);
    expect(render(BigInt(early.getTime()) * 1_000_000n)).toBe(
      '0070-03-04T05:06:07.000000000Z',
    );

    // ECMA-262 expanded years (6 digits with leading sign).
    const bce = new Date(0);
    bce.setUTCFullYear(-5, 0, 2);
    bce.setUTCHours(3, 4, 5, 0);
    expect(render(BigInt(bce.getTime()) * 1_000_000n)).toBe(
      '-000005-01-02T03:04:05.000000000Z',
    );
    const farFuture = new Date(0);
    farFuture.setUTCFullYear(12345, 0, 2);
    farFuture.setUTCHours(3, 4, 5, 0);
    expect(render(BigInt(farFuture.getTime()) * 1_000_000n)).toBe(
      '+012345-01-02T03:04:05.000000000Z',
    );

    // Non-finite offset falls back to UTC; out-of-Date-range falls back to ns.
    expect(render(OCT_1_14_23_05_NS, Number.NaN)).toBe(
      '2026-10-01T14:23:05.000000000Z',
    );
    const outOfRange = 10_000_000_000_000_000n * 1_000_000n;
    expect(render(outOfRange)).toBe(outOfRange.toString());
  });
});

describe('formatDuration', () => {
  test('formats durations using durationPrecision in Local mode', () => {
    const trace = createFakeTraceImpl();
    trace.timeline.timestampFormat = TimestampFormat.Local;

    trace.timeline.durationPrecision = DurationPrecision.Full;
    expect(formatDuration(trace, 63_200_000_000n)).toBe('1m 3s 200ms');

    trace.timeline.durationPrecision = DurationPrecision.HumanReadable;
    expect(formatDuration(trace, 63_200_000_000n)).toBe('63.20s');
  });
});
