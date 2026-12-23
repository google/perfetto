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
import {getDuplicateStrings} from '../../../heap_dump_explorer/queries';
import type {
  DuplicateStringGroup,
  HeapDump,
} from '../../../heap_dump_explorer/types';
import {memoryOverviewHref} from '../memory_overview_route';
import {duplicatePanel, emptyPanel, loadingPanel} from '../section_widgets';
import type {SnapshotSelection} from '../snapshot_clusters';

const TITLE = 'Duplicate Strings';

function makeDuplicateStringSchema(
  upid: number,
  snapSelection: SnapshotSelection,
): ColumnSchema {
  return {
    value: {
      title: 'Value',
      columnType: 'text',
      cellRenderer: (value: SqlValue) => {
        const str = String(value ?? '');
        return m(
          Anchor,
          {
            className: 'pf-hde-break-all pf-hde-str-color',
            href: memoryOverviewHref.javaStrings(upid, snapSelection, {q: str}),
          },
          '"' + (str.length > 200 ? str.slice(0, 200) + '\u2026' : str) + '"',
        );
      },
    },
    copies: {
      title: 'Copies',
      columnType: 'quantitative',
      cellRenderer: (value: SqlValue, row) =>
        m(
          Anchor,
          {
            href: memoryOverviewHref.javaStrings(upid, snapSelection, {
              q: String(row.value ?? ''),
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

export interface DuplicateStringsSectionAttrs {
  readonly trace: Trace;
  readonly upid: number;
  readonly snapSelection: SnapshotSelection;
  readonly activeDump: HeapDump;
}

export class DuplicateStringsSection implements m.ClassComponent<DuplicateStringsSectionAttrs> {
  private readonly slot = new AsyncMemo<readonly DuplicateStringGroup[]>();

  onremove() {
    this.slot.dispose();
  }

  view({attrs}: m.Vnode<DuplicateStringsSectionAttrs>): m.Children {
    const {trace, upid, snapSelection, activeDump} = attrs;
    const groups = this.slot.use({
      key: {
        traceId: trace.traceInfo.uuid,
        upid: activeDump.upid,
        ts: activeDump.ts.toString(),
      },
      compute: () => getDuplicateStrings(trace.engine, activeDump),
    }).data;

    if (groups === undefined) {
      return loadingPanel({title: TITLE});
    }
    if (groups.length === 0) {
      return emptyPanel({
        title: TITLE,
        message: 'No duplicate strings found.',
      });
    }

    return duplicatePanel({
      title: TITLE,
      groupCount: groups.length,
      totalWasted: groups.reduce((acc, g) => acc + g.wastedBytes, 0),
      targetHref: memoryOverviewHref.javaStrings(upid, snapSelection),
      linkLabel: 'View Strings',
      schema: makeDuplicateStringSchema(upid, snapSelection),
      data: groups.map((g) => ({
        value: g.value,
        copies: g.count,
        total_bytes: g.totalBytes,
        wasted_bytes: g.wastedBytes,
      })),
      columns: [
        {id: 'value', field: 'value'},
        {id: 'copies', field: 'copies'},
        {id: 'total_bytes', field: 'total_bytes'},
        {id: 'wasted_bytes', field: 'wasted_bytes'},
      ],
    });
  }
}
