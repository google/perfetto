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

import {QUERY_SLICE_TRACK_RENDERER} from '../../components/tracks/query_slice_track';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {TrackNode} from '../../public/workspace';

const TRACK_NAME = 'Desktop Mode Windows';

export default class implements PerfettoPlugin {
  static readonly id = 'com.android.AndroidDesktopMode';

  async onTraceLoad(ctx: Trace): Promise<void> {
    await ctx.engine.query('INCLUDE PERFETTO MODULE android.desktop_mode');

    ctx.commands.registerCommand({
      id: 'com.android.AddDesktopModeTrack',
      name: 'Add Track: ' + TRACK_NAME,
      callback: () => this.addSimpleTrack(ctx),
    });
  }

  private addSimpleTrack(ctx: Trace) {
    const trackNode = new TrackNode({
      name: TRACK_NAME,
      renderer: QUERY_SLICE_TRACK_RENDERER.bind({
        sqlSource: `
          SELECT
            ts,
            dur,
            ifnull(p.package_name, 'uid=' || dw.uid) AS name
          FROM android_desktop_mode_windows dw
          LEFT JOIN package_list p
            ON CAST (dw.uid AS INT) % 100000 = p.uid
            AND p.uid != 1000
        `,
        modules: ['android.desktop_mode'],
      }),
    });
    ctx.defaultWorkspace.addChildInOrder(trackNode);
    trackNode.pin();
  }
}
