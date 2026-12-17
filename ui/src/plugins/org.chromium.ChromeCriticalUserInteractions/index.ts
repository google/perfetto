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

import {
  QUERY_SLICE_TRACK_RENDERER,
  registerQuerySliceTrackRenderer,
} from '../../components/tracks/query_slice_track';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {PerfettoPlugin} from '../../public/plugin';
import type {TrackEventSelection} from '../../public/selection';
import type {Trace} from '../../public/trace';
import {TrackNode} from '../../public/workspace';
import {STR} from '../../trace_processor/query_result';
import {GenericSliceDetailsTab} from './generic_slice_details_tab';
import {PageLoadDetailsPanel} from './page_load_details_panel';
import {StartupDetailsPanel} from './startup_details_panel';
import {WebContentInteractionPanel} from './web_content_interaction_details_panel';

// The scoped_id is not a unique identifier within the table; generate a unique
// id from type and scoped_id on the fly to use for slice selection.
const INTERACTIONS_SQL = `
  SELECT
    hash(type, scoped_id) AS id,
    scoped_id AS scopedId,
    name,
    ts,
    dur,
    type
  FROM chrome_interactions
`;

function createInteractionDetailsPanel(
  trace: Trace,
  id: number,
  type: string,
): TrackEventDetailsPanel {
  switch (type) {
    case 'chrome_page_loads':
      return new PageLoadDetailsPanel(trace, id);
    case 'chrome_startups':
      return new StartupDetailsPanel(trace, id);
    case 'chrome_web_content_interactions':
      return new WebContentInteractionPanel(trace, id);
    default:
      return new GenericSliceDetailsTab(
        trace,
        'chrome_interactions',
        id,
        'Chrome Interaction',
      );
  }
}

class CriticalUserInteractionDetailsPanel implements TrackEventDetailsPanel {
  private inner?: TrackEventDetailsPanel;

  constructor(
    private readonly trace: Trace,
    private readonly eventId: number,
  ) {}

  async load(sel: TrackEventSelection): Promise<void> {
    const res = await this.trace.engine.query(`
      SELECT type
      FROM (${INTERACTIONS_SQL})
      WHERE id = ${this.eventId}
    `);
    const type = res.maybeFirstRow({type: STR})?.type ?? '';
    this.inner = createInteractionDetailsPanel(this.trace, this.eventId, type);
    await this.inner.load?.(sel);
  }

  render() {
    return this.inner?.render();
  }
}

export default class implements PerfettoPlugin {
  static readonly id = 'org.chromium.CriticalUserInteraction';
  async onTraceLoad(ctx: Trace): Promise<void> {
    await ctx.engine.query('include perfetto module chrome.interactions;');

    registerQuerySliceTrackRenderer(ctx);

    const trackKeys = new Set<string>();
    ctx.selection.registerTrackEventDetailsPanel({
      id: 'org.chromium.CriticalUserInteraction.Details',
      name: 'Chrome Interaction',
      priority: 10,
      create(sel, node) {
        if (!trackKeys.has(node.key)) return undefined;
        return new CriticalUserInteractionDetailsPanel(ctx, sel.eventId);
      },
    });

    const uri = `/critical_user_interactions`;

    ctx.commands.registerCommand({
      id: 'org.chromium.CriticalUserInteraction.AddInteractionTrack',
      name: 'Add track: Chrome interactions',
      callback: () => {
        const track = new TrackNode({
          uri,
          name: 'Chrome Interactions',
          renderer: QUERY_SLICE_TRACK_RENDERER.bind({
            sqlSource: INTERACTIONS_SQL,
            hasId: true,
            modules: ['chrome.interactions'],
          }),
        });
        trackKeys.add(track.key);
        ctx.currentWorkspace.addChildInOrder(track);
        track.pin();
      },
    });
  }
}
