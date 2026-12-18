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
import {assertUnreachable} from '../../base/assert';
import {MenuItem} from '../../widgets/menu';
import type {Trace} from '../../public/trace';
import {RealtimeTimestampStyle, TimestampFormat} from '../../public/timeline';

interface RealtimeTimestampStyleMenuItemAttrs {
  readonly trace: Trace;
}

function realtimeFormatHasEffect(fmt: TimestampFormat): boolean {
  switch (fmt) {
    case TimestampFormat.UTC:
    case TimestampFormat.TraceTz:
    case TimestampFormat.CustomTimezone:
      return true;
    case TimestampFormat.Timecode:
    case TimestampFormat.TraceNs:
    case TimestampFormat.TraceNsLocale:
    case TimestampFormat.Seconds:
    case TimestampFormat.Milliseconds:
    case TimestampFormat.Microseconds:
      return false;
    default:
      assertUnreachable(fmt);
  }
}

export class RealtimeTimestampStyleMenuItem implements m.ClassComponent<RealtimeTimestampStyleMenuItemAttrs> {
  view({attrs}: m.CVnode<RealtimeTimestampStyleMenuItemAttrs>) {
    const {timeline} = attrs.trace;
    function renderMenuItem(value: RealtimeTimestampStyle, label: string) {
      return m(MenuItem, {
        label,
        active: value === timeline.realtimeTimestampStyle,
        onclick: () => {
          timeline.realtimeTimestampStyle = value;
        },
      });
    }

    const enabled = realtimeFormatHasEffect(timeline.timestampFormat);

    return m(
      MenuItem,
      {
        label: 'Realtime display',
        disabled: !enabled,
        title: enabled
          ? undefined
          : 'Only configurable when using a Realtime or Custom timezone format',
      },
      renderMenuItem(RealtimeTimestampStyle.Iso8601, 'ISO-8601'),
      renderMenuItem(RealtimeTimestampStyle.TimeOfDay, 'Time of day'),
    );
  }
}
