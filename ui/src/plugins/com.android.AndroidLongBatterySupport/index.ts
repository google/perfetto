// Copyright (C) 2025 The Android Open Source Project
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

import type {Trace} from '../../public/trace';
import StandardGroupsPlugin from '../dev.perfetto.StandardGroups';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Engine} from '../../trace_processor/engine';
import type {RowSchema} from '../../components/tracks/slice_track';
import type {CounterTrackAttrs} from '../../components/tracks/counter_track';
import {QUERY_COUNTER_TRACK_RENDERER} from '../../components/tracks/query_counter_track';
import {QUERY_SLICE_TRACK_RENDERER} from '../../components/tracks/query_slice_track';
import {TrackNode} from '../../public/workspace';
import type {SourceDataset} from '../../trace_processor/dataset';
import {STR} from '../../trace_processor/query_result';

export default class implements PerfettoPlugin {
  static readonly id = 'com.android.AndroidLongBatterySupport';
  static readonly dependencies = [StandardGroupsPlugin];

  readonly groups = new Map<string, TrackNode>();

  getOrCreateGroup(
    ctx: Trace,
    groupName: string,
    groupCollapsed = true,
  ): TrackNode {
    const existingGroup = this.groups.get(groupName);
    if (existingGroup) {
      return existingGroup;
    }

    const group = new TrackNode({
      name: groupName,
      isSummary: true,
      collapsed: groupCollapsed,
    });
    this.groups.set(groupName, group);
    ctx.defaultWorkspace.addChildInOrder(group);
    return group;
  }

  private addTrack(
    ctx: Trace,
    track: TrackNode,
    groupName?: string,
    groupCollapsed = true,
  ): void {
    if (groupName) {
      const group = this.getOrCreateGroup(ctx, groupName, groupCollapsed);
      group.addChildInOrder(track);
    } else {
      ctx.defaultWorkspace.addChildInOrder(track);
    }
  }

  async addSliceTrack<T extends RowSchema>(
    ctx: Trace,
    name: string,
    dataset: SourceDataset<T>,
    groupName: string,
    groupCollapsed = true,
  ) {
    const trackNode = new TrackNode({
      name,
      renderer: QUERY_SLICE_TRACK_RENDERER.bind({
        sqlSource: dataset.src,
        hasId: 'id' in dataset.schema,
        hasDur: 'dur' in dataset.schema,
        hasName: 'name' in dataset.schema,
        hasDepth: 'depth' in dataset.schema,
        hasLayer: 'layer' in dataset.schema,
      }),
    });
    this.addTrack(ctx, trackNode, groupName, groupCollapsed);
  }

  async addCounterTrack(
    ctx: Trace,
    name: string,
    query: string,
    groupName: string,
    config?: Omit<CounterTrackAttrs, 'trace' | 'uri' | 'sqlSource'>,
    groupCollapsed = true,
  ) {
    const trackNode = new TrackNode({
      name,
      renderer: QUERY_COUNTER_TRACK_RENDERER.bind({
        sqlSource: query,
        unit: config?.unit,
        rateUnit: config?.rateUnit,
        yMode: config?.yMode,
        yRange: config?.yRange,
        yDisplay: config?.yDisplay,
        yRangeRounding: config?.yRangeRounding,
        yOverrideMinimum: config?.yOverrideMinimum,
        yOverrideMaximum: config?.yOverrideMaximum,
        yRangeSharingKey: config?.yRangeSharingKey,
        endTs: config?.endTs !== undefined ? String(config.endTs) : undefined,
      }),
    });
    this.addTrack(ctx, trackNode, groupName, groupCollapsed);
  }

  private _features: Promise<Set<string>> | undefined;

  async features(e: Engine): Promise<Set<string>> {
    if (!this._features) {
      this._features = this.findFeatures(e);
    }
    return this._features;
  }

  private async findFeatures(e: Engine): Promise<Set<string>> {
    const features = new Set<string>();

    const addFeatures = async (q: string) => {
      const result = await e.query(q);
      const it = result.iter({feature: STR});
      for (; it.valid(); it.next()) {
        features.add(it.feature);
      }
    };

    await addFeatures(`
      select distinct 'atom.' || s.name as feature
      from track t join slice s on t.id = s.track_id
      where t.name = 'Statsd Atoms'`);

    await addFeatures(`
      select distinct
        case when name like '%wlan%' then 'net.wifi'
            when name like '%rmnet%' then 'net.modem'
            else 'net.other'
        end as feature
      from track
      where name like '%Transmitted' or name like '%Received'`);

    await addFeatures(`
      select distinct 'track.' || lower(name) as feature
      from track where name in ('RIL', 'suspend_backoff') or name like 'battery_stats.%'`);

    await addFeatures(`
      select distinct 'track.battery_stats.*' as feature
      from track where name like 'battery_stats.%'`);

    try {
      await e.query(
        `INCLUDE PERFETTO MODULE
              google3.wireless.android.telemetry.trace_extractor.modules.atom_counters_slices`,
      );
      features.add('google3');
    } catch {}

    // Check if JobScheduler track events are present in the trace
    try {
      const jsEvents = await e.query(`
        SELECT 1 FROM __intrinsic_android_job_scheduler_track_events LIMIT 1
      `);
      if (jsEvents.numRows() > 0) {
        features.add('track_event.jobscheduler');
      }
    } catch {
      // Gracefully handle engines where __intrinsic_android_job_scheduler_track_events is not registered
    }

    return features;
  }

  async onTraceLoad(): Promise<void> {}
}
