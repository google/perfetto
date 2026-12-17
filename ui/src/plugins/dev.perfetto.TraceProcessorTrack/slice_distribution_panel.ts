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
import {Icons} from '../../base/semantic_icons';
import type {duration} from '../../base/time';
import {
  type DistributionScope,
  findSliceTrackDataset,
  findWholeTraceSliceDataset,
  sliceDistributionConfig,
} from '../../components/details/slice_details';
import {
  buildInstancesQuery,
  DistributionSummary,
  HISTOGRAM_HELP,
  SCOPE_HELP,
  helpIcon,
  openDistributionTab,
  renderDistributionPlaceholder,
  titleWithHelp,
} from '../../components/distribution_panel';
import {extensions} from '../../components/extensions';
import {formatDuration} from '../../components/time_utils';
import type {TrackEventDetailsPanel} from '../../public/details_panel';
import type {TrackEventSelection} from '../../public/selection';
import type {Trace} from '../../public/trace';
import type {Dataset} from '../../trace_processor/dataset';
import {LONG, NUM, STR_NULL} from '../../trace_processor/query_result';
import {Button} from '../../widgets/button';
import {DetailsShell} from '../../widgets/details_shell';
import {EmptyState} from '../../widgets/empty_state';
import {GridLayout, GridLayoutColumn} from '../../widgets/grid_layout';
import {MenuItem, PopupMenu} from '../../widgets/menu';
import {Section} from '../../widgets/section';

interface SliceDistributionInfo {
  readonly name?: string;
  readonly trackId: number;
  readonly dur: duration;
}

export class SliceDistributionDetailsPanel implements TrackEventDetailsPanel {
  private loaded = false;
  private sliceInfo?: SliceDistributionInfo;
  private distributionScope: DistributionScope = 'track';
  private distributionBrush?: {start: number; end: number};
  private cachedWholeTraceDataset?: {dataset: Dataset | undefined};

  constructor(private readonly trace: Trace) {}

  async load(selection: TrackEventSelection): Promise<void> {
    this.distributionBrush = undefined;
    const result = await this.trace.engine.query(
      `SELECT name, track_id AS trackId, dur FROM slice WHERE id = ${selection.eventId}`,
    );
    const row = result.maybeFirstRow({
      name: STR_NULL,
      trackId: NUM,
      dur: LONG,
    });
    if (row !== undefined) {
      this.sliceInfo = {
        name: row.name ?? undefined,
        trackId: row.trackId,
        dur: row.dur,
      };
    }
    this.loaded = true;
  }

  render(): m.Children {
    if (!this.loaded) {
      return m(DetailsShell, {
        title: 'Distribution',
        description: 'Loading...',
      });
    }

    const sliceName = this.sliceInfo?.name;
    if (this.sliceInfo === undefined || sliceName === undefined) {
      return m(
        DetailsShell,
        {title: 'Distribution'},
        m(EmptyState, {title: 'No distribution available for this slice'}),
      );
    }

    const trackDataset = findSliceTrackDataset(
      this.trace,
      this.sliceInfo.trackId,
    );
    if (trackDataset === undefined) {
      return m(
        DetailsShell,
        {title: 'Distribution', description: sliceName},
        m(EmptyState, {title: 'No distribution available for this track'}),
      );
    }

    return m(
      DetailsShell,
      {title: 'Distribution', description: sliceName},
      m(
        GridLayout,
        m(
          GridLayoutColumn,
          m(
            Section,
            {
              title: titleWithHelp(
                `Histogram for '${sliceName}'`,
                HISTOGRAM_HELP,
              ),
            },
            this.renderScopePicker(),
            this.renderLoadedBody(
              sliceName,
              trackDataset,
              Number(this.sliceInfo.dur),
            ),
          ),
        ),
      ),
    );
  }

  private renderLoadedBody(
    sliceName: string,
    trackDataset: Dataset,
    sliceDur: number,
  ): m.Children {
    const dataset = this.activeDataset(trackDataset);
    if (dataset === undefined) return renderDistributionPlaceholder();
    const brush = this.distributionBrush;
    return [
      m(DistributionSummary, {
        trace: this.trace,
        dataset,
        filter: {col: 'name', eq: sliceName},
        valueColumn: 'dur',
        highlightValue: sliceDur,
        brush,
        onBrushChange: (b) => {
          this.distributionBrush = b;
        },
      }),
      brush !== undefined &&
        m(
          '.pf-thread-slice-distribution-link',
          m(Button, {
            label: 'Add debug track for selection',
            icon: Icons.Add,
            onclick: () => this.addBrushedDebugTrack(sliceName, dataset, brush),
          }),
        ),
      m(
        '.pf-thread-slice-distribution-link',
        m(Button, {
          label: 'View matching slices',
          icon: Icons.ExternalLink,
          onclick: () =>
            openDistributionTab(
              this.trace,
              sliceDistributionConfig(
                this.trace,
                sliceName,
                dataset,
                this.distributionScope,
              ),
            ),
        }),
      ),
    ];
  }

  private addBrushedDebugTrack(
    sliceName: string,
    dataset: Dataset,
    brush: {readonly start: number; readonly end: number},
  ): void {
    const config = sliceDistributionConfig(
      this.trace,
      sliceName,
      dataset,
      this.distributionScope,
    );
    const fmt = (v: number) =>
      formatDuration(this.trace, BigInt(Math.round(v)));
    extensions.addDebugSliceTrack({
      trace: this.trace,
      data: {sqlSource: buildInstancesQuery(config, brush)},
      title: `${config.title} [${fmt(brush.start)} - ${fmt(brush.end)}]`,
    });
  }

  private activeDataset(trackDataset: Dataset): Dataset | undefined {
    return this.distributionScope === 'track'
      ? trackDataset
      : this.getWholeTraceDataset();
  }

  private getWholeTraceDataset(): Dataset | undefined {
    if (this.cachedWholeTraceDataset === undefined) {
      this.cachedWholeTraceDataset = {
        dataset: findWholeTraceSliceDataset(this.trace),
      };
    }
    return this.cachedWholeTraceDataset.dataset;
  }

  private renderScopePicker(): m.Children {
    const scope = this.distributionScope;
    const label = scope === 'track' ? 'This track' : 'Across whole trace';
    return m(
      '.pf-thread-slice-distribution-scope',
      'Scope: ',
      helpIcon(SCOPE_HELP),
      m(
        PopupMenu,
        {
          trigger: m(Button, {
            label,
            rightIcon: Icons.ContextMenu,
            compact: true,
          }),
        },
        m(MenuItem, {
          label: 'This track',
          active: scope === 'track',
          onclick: () => {
            this.distributionScope = 'track';
            this.distributionBrush = undefined;
          },
        }),
        m(MenuItem, {
          label: 'Across whole trace',
          active: scope === 'all',
          onclick: () => {
            this.distributionScope = 'all';
            this.distributionBrush = undefined;
          },
        }),
      ),
    );
  }
}
