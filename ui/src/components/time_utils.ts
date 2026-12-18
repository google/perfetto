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

function formatIsoYear(rawYear: number): string {
  if (rawYear < 0) {
    return `-${String(-rawYear).padStart(6, '0')}`;
  }
  if (rawYear > 9999) {
    return `+${String(rawYear).padStart(6, '0')}`;
  }
  return String(rawYear).padStart(4, '0');
}

export function renderTimecode(time: time) {
  const {dhhmmss, millis, micros, nanos} = Time.toTimecode(time);
  return m(
    'span.pf-timecode',
    m('span.pf-timecode-hms', dhhmmss),
    '.',
    m('span.pf-timecode-millis', millis),
    m('span.pf-timecode-micros', micros),
    m('span.pf-timecode-nanos', nanos),
  );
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
  const year = formatIsoYear(d.getUTCFullYear());
  const month = String(d.getUTCMonth() + 1).padStart(2, '0');
  const day = String(d.getUTCDate()).padStart(2, '0');
  const hours = String(d.getUTCHours()).padStart(2, '0');
  const minutes = String(d.getUTCMinutes()).padStart(2, '0');
  const seconds = String(d.getUTCSeconds()).padStart(2, '0');
  const dateTimePrefix = `${year}-${month}-${day}T${hours}:${minutes}:${seconds}`;

  const millis = String(subSecondNs / 1_000_000n).padStart(3, '0');
  const micros = String((subSecondNs / 1_000n) % 1_000n).padStart(3, '0');
  const nanos = String(subSecondNs % 1_000n).padStart(3, '0');
  const tzSuffix = offsetMins === 0 ? 'Z' : formatTimezoneOffset(offsetMins);

  return m(
    'span.pf-timecode',
    m('span.pf-timecode-hms', dateTimePrefix),
    '.',
    m('span.pf-timecode-millis', millis),
    m('span.pf-timecode-micros', micros),
    m('span.pf-timecode-nanos', nanos),
    tzSuffix,
  );
}

export function formatDuration(trace: Trace, dur: duration): string {
  const fmt = trace.timeline.timestampFormat;
  switch (fmt) {
    case TimestampFormat.UTC:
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
