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

import './time_utils.scss';
import m from 'mithril';
import {
  Duration,
  type duration,
  formatTimezoneOffset,
  type time,
  Time,
} from '../base/time';
import type {Trace} from '../public/trace';
import {DurationPrecision, TimestampFormat} from '../public/timeline';

const NS_PER_SEC = 1_000_000_000n;
const NS_PER_MIN = 60_000_000_000n;

function renderTimecodeParts(
  prefix: string,
  {millis, micros, nanos}: {millis: string; micros: string; nanos: string},
  suffix?: string,
) {
  return m(
    'span.pf-timecode',
    m('span.pf-timecode-hms', prefix),
    '.',
    m('span.pf-timecode-millis', millis),
    m('span.pf-timecode-micros', micros),
    m('span.pf-timecode-nanos', nanos),
    suffix,
  );
}

export function renderTimecode(time: time) {
  const tc = Time.toTimecode(time);
  return renderTimecodeParts(tc.dhhmmss, tc);
}

export function renderIso8601Timestamp(
  epochNs: bigint,
  tzOffMin: number,
): m.Children {
  const offsetMins = Number.isFinite(tzOffMin) ? Math.trunc(tzOffMin) : 0;
  const localEpochNs = epochNs + BigInt(offsetMins) * NS_PER_MIN;
  const wholeSeconds =
    localEpochNs >= 0n
      ? localEpochNs / NS_PER_SEC
      : (localEpochNs - (NS_PER_SEC - 1n)) / NS_PER_SEC;
  const subSecondNs = localEpochNs - wholeSeconds * NS_PER_SEC;

  const d = new Date(Number(wholeSeconds) * 1000);
  if (Number.isNaN(d.getTime())) {
    return epochNs.toString();
  }
  const dateTimePrefix = d.toISOString().slice(0, -5);
  const tc = Time.toTimecode(Time.fromRaw(subSecondNs));
  const tzSuffix = offsetMins === 0 ? 'Z' : formatTimezoneOffset(offsetMins);

  return renderTimecodeParts(dateTimePrefix, tc, tzSuffix);
}

export function formatDuration(trace: Trace, dur: duration): string {
  const fmt = trace.timeline.timestampFormat;
  switch (fmt) {
    case TimestampFormat.UTC:
    case TimestampFormat.Local:
    case TimestampFormat.TraceTz:
    case TimestampFormat.Timecode:
    case TimestampFormat.CustomTimezone:
      return renderFormattedDuration(trace, dur);
    case TimestampFormat.TraceNs:
      return dur.toString();
    case TimestampFormat.TraceNsLocale:
      return dur.toLocaleString();
    case TimestampFormat.Seconds:
      return Duration.formatSeconds(dur);
    case TimestampFormat.Milliseconds:
      return Duration.formatMilliseconds(dur);
    case TimestampFormat.Microseconds:
      return Duration.formatMicroseconds(dur);
    default:
      const x: never = fmt;
      throw new Error(`Invalid format ${x}`);
  }
}

function renderFormattedDuration(trace: Trace, dur: duration): string {
  const fmt = trace.timeline.durationPrecision;
  switch (fmt) {
    case DurationPrecision.HumanReadable:
      return Duration.humanise(dur);
    case DurationPrecision.Full:
      return Duration.format(dur);
    default:
      const x: never = fmt;
      throw new Error(`Invalid format ${x}`);
  }
}
