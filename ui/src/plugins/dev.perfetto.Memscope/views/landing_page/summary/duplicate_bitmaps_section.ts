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
import type {ColumnSchema} from '../../../../../components/widgets/datagrid/datagrid_schema';
import type {Trace} from '../../../../../public/trace';
import type {SqlValue} from '../../../../../trace_processor/query_result';
import {Anchor} from '../../../../../widgets/anchor';
import {sizeRenderer} from '../../../heap_dump_explorer/components';
import {getDuplicateBitmaps} from '../../../heap_dump_explorer/queries';
import type {
  DuplicateBitmapGroup,
  HeapDump,
} from '../../../heap_dump_explorer/types';
import {memoryOverviewHref} from '../memory_overview_route';
import {duplicatePanel, emptyPanel, loadingPanel} from '../section_widgets';
import type {SnapshotSelection} from '../snapshot_clusters';

const TITLE = 'Duplicate Bitmaps';

function makeDuplicateBitmapSchema(
  upid: number,
  snapSelection: SnapshotSelection,
): ColumnSchema {
  return {
    dimensions: {
      title: 'Dimensions',
      columnType: 'text',
    },
    copies: {
      title: 'Copies',
      columnType: 'quantitative',
      cellRenderer: (value: SqlValue, row) =>
        m(
          Anchor,
          {
            href: memoryOverviewHref.javaBitmaps(upid, snapSelection, {
              filterKey: String(row.groupKey ?? ''),
            }),
          },
          String(value),
        ),
    },
    total_bytes: {
      title: 'Total',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
    wasted_bytes: {
      title: 'Wasted',
      columnType: 'quantitative',
      cellRenderer: sizeRenderer,
    },
  };
}

export interface DuplicateBitmapsSectionAttrs {
  readonly trace: Trace;
  readonly upid: number;
  readonly snapSelection: SnapshotSelection;
  readonly activeDump: HeapDump;
}

export class DuplicateBitmapsSection implements m.ClassComponent<DuplicateBitmapsSectionAttrs> {
  private readonly slot = new AsyncMemo<readonly DuplicateBitmapGroup[]>();

  onremove() {
    this.slot.dispose();
  }

  view({attrs}: m.Vnode<DuplicateBitmapsSectionAttrs>): m.Children {
    const {trace, upid, snapSelection, activeDump} = attrs;
    const groups = this.slot.use({
      key: {
        traceId: trace.traceInfo.uuid,
        upid: activeDump.upid,
        ts: activeDump.ts.toString(),
      },
      compute: () => getDuplicateBitmaps(trace.engine, activeDump),
    }).data;

    if (groups === undefined) {
      return loadingPanel({title: TITLE});
    }
    if (groups.length === 0) {
      return emptyPanel({
        title: TITLE,
        message: 'No duplicate bitmaps found.',
      });
    }

    return duplicatePanel({
      title: TITLE,
      groupCount: groups.length,
      totalWasted: groups.reduce((acc, g) => acc + g.wastedBytes, 0),
      targetHref: memoryOverviewHref.javaBitmaps(upid, snapSelection),
      linkLabel: 'View Bitmaps',
      schema: makeDuplicateBitmapSchema(upid, snapSelection),
      data: groups.map((g) => ({
        dimensions: `${g.width} \u00d7 ${g.height}`,
        groupKey: g.groupKey,
        copies: g.count,
        total_bytes: g.totalBytes,
        wasted_bytes: g.wastedBytes,
      })),
      columns: [
        {id: 'dimensions', field: 'dimensions'},
        {id: 'groupKey', field: 'groupKey'},
        {id: 'copies', field: 'copies'},
        {id: 'total_bytes', field: 'total_bytes'},
        {id: 'wasted_bytes', field: 'wasted_bytes'},
      ],
    });
  }
}
