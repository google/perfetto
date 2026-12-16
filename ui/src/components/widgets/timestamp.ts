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
import {assertUnreachable} from '../../base/assert';
import {copyToClipboard} from '../../base/clipboard';
import {Icons} from '../../base/semantic_icons';
import {type time, Time} from '../../base/time';
import {Anchor} from '../../widgets/anchor';
import {MenuDivider, MenuItem, PopupMenu} from '../../widgets/menu';
import type {Trace} from '../../public/trace';
import {RealtimeTimestampStyleMenuItem} from './realtime_timestamp_style_menu_items';
import {TimestampFormatMenuItem} from './timestamp_format_menu';
import {renderIso8601Timestamp, renderTimecode} from '../time_utils';
import {RealtimeTimestampStyle, TimestampFormat} from '../../public/timeline';

// import {MenuItem, PopupMenu2} from './menu';

interface TimestampAttrs {
  trace: Trace;
  // The timestamp to print, this should be the absolute, raw timestamp as
  // found in trace processor.
  ts: time;
  // Custom text value to show instead of the default HH:MM:SS.mmm uuu nnn
  // formatting.
  display?: m.Children;
  extraMenuItems?: m.Child[];
}

export class Timestamp implements m.ClassComponent<TimestampAttrs> {
  view({attrs}: m.Vnode<TimestampAttrs>) {
    const {trace, ts} = attrs;
    const timeline = trace.timeline;
    return m(
      PopupMenu,
      {
        trigger: m(
          Anchor,
          {
            onmouseover: () => (timeline.hoverCursorTimestamp = ts),
            onmouseout: () => (timeline.hoverCursorTimestamp = undefined),
          },
          attrs.display ?? this.formatTimestamp(trace, ts),
        ),
      },
      m(MenuItem, {
        icon: Icons.Copy,
        label: `Copy raw value`,
        onclick: () => {
          copyToClipboard(ts.toString());
        },
      }),
      m(TimestampFormatMenuItem, {trace}),
      m(RealtimeTimestampStyleMenuItem, {trace}),
      attrs.extraMenuItems ? [m(MenuDivider), attrs.extraMenuItems] : null,
    );
  }

  private formatTimestamp(trace: Trace, ts: time): m.Children {
    const timeline = trace.timeline;
    const fmt = timeline.timestampFormat;
    switch (fmt) {
      case TimestampFormat.UTC:
        return this.renderRealtimeTimestamp(trace, ts, 0);
      case TimestampFormat.TraceTz:
        return this.renderRealtimeTimestamp(
          trace,
          ts,
          trace.traceInfo.tzOffMin,
        );
      case TimestampFormat.CustomTimezone:
        return this.renderRealtimeTimestamp(
          trace,
          ts,
          timeline.customTimezoneOffset,
        );
      case TimestampFormat.Timecode:
        return renderTimecode(timeline.toDomainTime(ts));
      case TimestampFormat.TraceNs:
        return timeline.toDomainTime(ts).toString();
      case TimestampFormat.TraceNsLocale:
        return timeline.toDomainTime(ts).toLocaleString();
      case TimestampFormat.Seconds:
        return Time.formatSeconds(timeline.toDomainTime(ts));
      case TimestampFormat.Milliseconds:
        return Time.formatMilliseconds(timeline.toDomainTime(ts));
      case TimestampFormat.Microseconds:
        return Time.formatMicroseconds(timeline.toDomainTime(ts));
      default:
        assertUnreachable(fmt);
    }
  }

  private renderRealtimeTimestamp(
    trace: Trace,
    ts: time,
    tzOffMin: number,
  ): m.Children {
    const style = trace.timeline.realtimeTimestampStyle;
    switch (style) {
      case RealtimeTimestampStyle.Iso8601:
        return renderIso8601Timestamp(
          Time.diff(ts, trace.traceInfo.unixOffset),
          tzOffMin,
        );
      case RealtimeTimestampStyle.TimeOfDay:
        return renderTimecode(trace.timeline.toDomainTime(ts));
      default:
        assertUnreachable(style);
    }
  }
}
