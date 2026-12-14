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
import {AsyncMemo} from '../../../../../base/async_memo';
import {Icons} from '../../../../../base/semantic_icons';
import type {Trace} from '../../../../../public/trace';
import {Anchor} from '../../../../../widgets/anchor';
import {
  OOME_DETAILS_TITLE,
  renderOomeDetailsGrid,
} from '../../../../dev.perfetto.HeapProfile/oome_callstack_common';
import {Panel} from '../../../components/panel';
import {getOome} from '../../../heap_dump_explorer/queries';
import type {HeapDump, OomeData} from '../../../heap_dump_explorer/types';
import {memoryOverviewHref} from '../memory_overview_route';
import type {SnapshotSelection} from '../snapshot_clusters';

export interface OomeSectionAttrs {
  readonly trace: Trace;
  readonly upid: number;
  readonly snapSelection: SnapshotSelection;
  readonly activeDump: HeapDump;
}

export class OomeSection implements m.ClassComponent<OomeSectionAttrs> {
  private readonly slot = new AsyncMemo<OomeData | undefined>();

  onremove() {
    this.slot.dispose();
  }

  view({attrs}: m.Vnode<OomeSectionAttrs>): m.Children {
    const {trace, upid, snapSelection, activeDump} = attrs;
    const oome = this.slot.use({
      key: {
        traceId: trace.traceInfo.uuid,
        upid: activeDump.upid,
        ts: activeDump.ts.toString(),
      },
      compute: () => getOome(trace.engine, activeDump),
    }).data;

    const grid =
      oome !== undefined ? renderOomeDetailsGrid(oome.details) : undefined;
    if (grid === undefined) {
      return null;
    }

    return m(
      Panel,
      m(Panel.Header, {
        title: OOME_DETAILS_TITLE,
        controls: m(
          Anchor,
          {
            href: memoryOverviewHref.javaView(upid, snapSelection, 'callstack'),
            icon: Icons.UpdateSelection,
          },
          'View OOM Callstack',
        ),
      }),
      m(Panel.Body, grid),
    );
  }
}
