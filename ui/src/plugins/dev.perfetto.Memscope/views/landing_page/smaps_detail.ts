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

// "Smaps detail" tab: every mapping of the active snapshot cluster (or a diff
// between baseline and active clusters), folded into the two-level taxonomy
// (or flat), with regex filtering, optional extra columns and collapsible
// groups.

import m from 'mithril';
import {AsyncMemo} from '../../../../base/async_memo';
import type {time} from '../../../../base/time';
import type {Trace} from '../../../../public/trace';
import {NUM, STR_NULL} from '../../../../trace_processor/query_result';
import {Button} from '../../../../widgets/button';
import {Icon} from '../../../../widgets/icon';
import {RadioGroup} from '../../../../widgets/radio_group';
import {Stack} from '../../../../widgets/stack';
import {TextInput} from '../../../../widgets/text_input';
import {BillboardStrip} from '../../components/billboard';
import {Panel} from '../../components/panel';
import {Table} from '../../components/table';
import {deltaText, formatDelta, statCard} from './mem_format';
import {deltaCell, emptyPanel, loadingPanel} from './section_widgets';
import {MEMMAP_GREY} from './smaps_categories';
import type {SnapshotCluster} from './snapshot_clusters';
import {formatBytesIec} from '../../../../base/bytes_format';
import {
  readStickyParam,
  replaceMatrixParam,
} from '../../heap_dump_explorer/nav_state';

const TITLE = 'Memory Mappings';

export type SmapsGroup = 'anon' | 'file' | 'gfx';

const GROUP_TITLE: Record<SmapsGroup, string> = {
  file: 'File Mappings',
  anon: 'Anonymous Mappings',
  gfx: 'Graphics / Shared Mappings',
};

const GROUP_EMPTY_LABEL: Record<SmapsGroup, string> = {
  file: 'file-backed',
  anon: 'anonymous',
  gfx: 'graphics / shared',
};

// One smaps path (VMA group) at a snapshot, with the full residency split.
interface SmapsPathRow {
  readonly path: string;
  readonly rss: number;
  readonly pss: number;
  readonly anon: number;
  readonly swap: number;
  readonly privateDirty: number;
  readonly privateClean: number;
  readonly sharedDirty: number;
  readonly sharedClean: number;
}

interface SmapsDetailData {
  readonly rows: SmapsPathRow[];
  readonly baseRows?: SmapsPathRow[];
}

// Two-level taxonomy for the tree view: top-level groups and their
// subcategories, in display order. classifyMapping() assigns each path.
const SMAPS_TREE: {
  key: SmapsGroup;
  label: string;
  color: string;
  subs: {key: string; label: string; color: string}[];
}[] = [
  {
    key: 'anon',
    label: 'Anonymous',
    color: '#4285f4',
    subs: [
      {key: 'native_heap', label: 'Native heap', color: '#4285f4'},
      {key: 'java_heap', label: 'Java heap', color: '#f4b400'},
      {key: 'java_other', label: 'Java other / ART', color: '#f4b400'},
      {key: 'stacks', label: 'Thread stacks', color: '#26c6da'},
      {key: 'other_anon', label: 'Other anon', color: MEMMAP_GREY},
    ],
  },
  {
    key: 'file',
    label: 'File-backed',
    color: '#34a853',
    subs: [
      {key: 'java_code', label: 'Java (.jar/.oat/.art)', color: '#34a853'},
      {key: 'so_libs', label: 'Native libs (.so)', color: '#34a853'},
      {key: 'resources', label: 'Resources / APK', color: '#34a853'},
      {key: 'other_file', label: 'Other file-backed', color: '#34a853'},
    ],
  },
  {
    key: 'gfx',
    label: 'Graphics / shared',
    color: '#a142f4',
    subs: [
      {key: 'ashmem', label: 'ashmem / dmabuf', color: '#a142f4'},
      {key: 'gpu', label: 'GPU / driver', color: '#a142f4'},
    ],
  },
];

// Classifies one smaps path into a (group, sub) of SMAPS_TREE. Order matters:
// graphics devices before the generic file-backed '/' check, and the dalvik
// heap spaces before the generic dalvik bucket.
function classifyMapping(path: string): {group: SmapsGroup; sub: string} {
  if (/dmabuf|^\/dev\/ashmem/.test(path)) {
    return {group: 'gfx', sub: 'ashmem'};
  }
  if (/^\/dev\/(kgsl|mali|dri)/.test(path)) {
    return {group: 'gfx', sub: 'gpu'};
  }
  if (path.startsWith('/')) {
    if (/\.so$/.test(path)) return {group: 'file', sub: 'so_libs'};
    if (/\.(jar|dex|oat|odex|vdex|art)$/.test(path)) {
      return {group: 'file', sub: 'java_code'};
    }
    if (/\.(apk|ttf|otf|dat)$/.test(path) || path.startsWith('/fonts/')) {
      return {group: 'file', sub: 'resources'};
    }
    return {group: 'file', sub: 'other_file'};
  }
  if (
    /^\[anon:dalvik-(main|large object|zygote|non moving|free list)/.test(path)
  ) {
    return {group: 'anon', sub: 'java_heap'};
  }
  if (/dalvik|\.art\]$/.test(path)) return {group: 'anon', sub: 'java_other'};
  if (/^\[stack\]|^\[anon:stack/.test(path)) {
    return {group: 'anon', sub: 'stacks'};
  }
  if (
    /^\[anon:(scudo|libc_malloc|jemalloc|GWP-ASan|partition_alloc|\.bss)/.test(
      path,
    ) ||
    path === '[heap]'
  ) {
    return {group: 'anon', sub: 'native_heap'};
  }
  return {group: 'anon', sub: 'other_anon'};
}

// Per-path residency at the given smaps snapshot of one process.
async function loadSmapsPaths(
  trace: Trace,
  upid: number,
  ts: time,
): Promise<SmapsPathRow[]> {
  const rows: SmapsPathRow[] = [];
  const res = await trace.engine.query(`
    SELECT
      ifnull(s.path, '') AS path,
      CAST(ifnull(SUM(s.rss_kb), 0) * 1024 AS INT) AS rss,
      CAST(ifnull(SUM(s.proportional_resident_kb), 0) * 1024 AS INT) AS pss,
      CAST(ifnull(SUM(s.anonymous_kb), 0) * 1024 AS INT) AS anon,
      CAST(ifnull(SUM(s.swap_kb), 0) * 1024 AS INT) AS swap,
      CAST(ifnull(SUM(s.private_dirty_kb), 0) * 1024 AS INT) AS private_dirty,
      CAST(ifnull(SUM(s.private_clean_resident_kb), 0) * 1024 AS INT)
        AS private_clean,
      CAST(ifnull(SUM(s.shared_dirty_resident_kb), 0) * 1024 AS INT)
        AS shared_dirty,
      CAST(ifnull(SUM(s.shared_clean_resident_kb), 0) * 1024 AS INT)
        AS shared_clean
    FROM profiler_smaps s
    WHERE s.upid = ${upid} AND s.ts = ${ts}
    GROUP BY path
    ORDER BY rss DESC
  `);
  for (
    const it = res.iter({
      path: STR_NULL,
      rss: NUM,
      pss: NUM,
      anon: NUM,
      swap: NUM,
      private_dirty: NUM,
      private_clean: NUM,
      shared_dirty: NUM,
      shared_clean: NUM,
    });
    it.valid();
    it.next()
  ) {
    rows.push({
      path: it.path ?? '',
      rss: it.rss,
      pss: it.pss,
      anon: it.anon,
      swap: it.swap,
      privateDirty: it.private_dirty,
      privateClean: it.private_clean,
      sharedDirty: it.shared_dirty,
      sharedClean: it.shared_clean,
    });
  }
  return rows;
}

function emptyRow(path: string): SmapsPathRow {
  return {
    path,
    rss: 0,
    pss: 0,
    anon: 0,
    swap: 0,
    privateDirty: 0,
    privateClean: 0,
    sharedDirty: 0,
    sharedClean: 0,
  };
}

// Shared query cache so switching between Memory Mappings filter subpages
// (All, Files, Anon, Graphics/Shared) reuses one smaps fetch per snapshot.
export class SmapsDataCache {
  private readonly slot = new AsyncMemo<SmapsDetailData>();

  use(
    trace: Trace,
    upid: number,
    activeTs: time,
    baseTs: time | undefined,
  ): SmapsDetailData | undefined {
    return this.slot.use({
      key: {
        traceId: trace.traceInfo.uuid,
        upid,
        ts: activeTs,
        baseTs: baseTs ?? null,
      },
      compute: async () => {
        const rows = await loadSmapsPaths(trace, upid, activeTs);
        const baseRows =
          baseTs !== undefined
            ? baseTs === activeTs
              ? rows
              : await loadSmapsPaths(trace, upid, baseTs)
            : undefined;
        return {rows, baseRows};
      },
    }).data;
  }

  dispose(): void {
    this.slot.dispose();
  }
}

export interface SmapsDetailAttrs {
  readonly trace: Trace;
  readonly upid: number;
  readonly activeCluster: SnapshotCluster;
  readonly baseCluster?: SnapshotCluster;
  // Restricts the view (billboards, counts, and table) to a single top-level
  // taxonomy group when set.
  readonly groupFilter?: SmapsGroup;
  // Optional shared cache owned by the parent page across filtered subpages.
  readonly dataCache?: SmapsDataCache;
}

export class SmapsDetail implements m.ClassComponent<SmapsDetailAttrs> {
  private readonly fallbackCache = new SmapsDataCache();
  // View state.
  private smapsFlat = false;
  private smapsAllCols = false;
  private smapsFilter = '';
  // Collapsed group/subgroup keys in the tree.
  private readonly collapsed = new Set<string>();

  onremove() {
    this.fallbackCache.dispose();
  }

  view({attrs}: m.Vnode<SmapsDetailAttrs>): m.Children {
    const {trace, upid, activeCluster, baseCluster, groupFilter, dataCache} =
      attrs;
    const title = groupFilter !== undefined ? GROUP_TITLE[groupFilter] : TITLE;
    const activeTs = activeCluster.smapsTs;
    if (activeTs === undefined) {
      return emptyPanel({
        title,
        message: 'No smaps data in this trace for this process.',
      });
    }

    const baseTs = baseCluster?.smapsTs;
    const cache = dataCache ?? this.fallbackCache;
    const data = cache.use(trace, upid, activeTs, baseTs);
    if (data === undefined) {
      return m('.pf-memscope-charts', loadingPanel({title}));
    }

    const allRows = data.rows;
    const allBaseRows = data.baseRows;
    const comparing = allBaseRows !== undefined && baseCluster !== undefined;
    if (
      allRows.length === 0 &&
      (allBaseRows === undefined || allBaseRows.length === 0)
    ) {
      return emptyPanel({
        title,
        message: 'No smaps data in this trace for this process.',
      });
    }

    const matchesGroup = (r: SmapsPathRow) =>
      groupFilter === undefined ||
      classifyMapping(r.path).group === groupFilter;
    const rows =
      groupFilter !== undefined ? allRows.filter(matchesGroup) : allRows;
    const baseRows =
      allBaseRows !== undefined
        ? groupFilter !== undefined
          ? allBaseRows.filter(matchesGroup)
          : allBaseRows
        : undefined;
    if (
      groupFilter !== undefined &&
      rows.length === 0 &&
      (baseRows === undefined || baseRows.length === 0)
    ) {
      return emptyPanel({
        title,
        message: `No ${GROUP_EMPTY_LABEL[groupFilter]} mappings in this snapshot.`,
      });
    }

    const baseByPath = new Map<string, SmapsPathRow>(
      baseRows?.map((r) => [r.path, r] as const) ?? [],
    );
    const activePaths = new Set(rows.map((r) => r.path));
    // Include mappings present only in the baseline so removed/freed regions
    // appear with negative deltas in diff mode.
    const mergedRows: SmapsPathRow[] =
      baseRows !== undefined
        ? [
            ...rows,
            ...baseRows
              .filter((r) => !activePaths.has(r.path))
              .map((r) => emptyRow(r.path)),
          ]
        : rows;

    const sum = (list: SmapsPathRow[], get: (r: SmapsPathRow) => number) =>
      list.reduce((s, r) => s + get(r), 0);
    const sumBase = (list: SmapsPathRow[], get: (r: SmapsPathRow) => number) =>
      list.reduce((s, r) => {
        const b = baseByPath.get(r.path);
        return s + (b !== undefined ? get(b) : 0);
      }, 0);

    const smapsFilter = readStickyParam('q', this.smapsFilter) ?? '';
    let filtered = mergedRows;
    if (smapsFilter !== '') {
      try {
        const re = new RegExp(smapsFilter, 'i');
        filtered = mergedRows.filter((r) => re.test(r.path));
      } catch {
        const lower = smapsFilter.toLowerCase();
        filtered = mergedRows.filter((r) =>
          r.path.toLowerCase().includes(lower),
        );
      }
    }

    const cols: {label: string; get: (r: SmapsPathRow) => number}[] = this
      .smapsAllCols
      ? [
          {label: 'RSS', get: (r) => r.rss},
          {label: 'PSS', get: (r) => r.pss},
          {label: 'Anon+swap', get: (r) => r.anon + r.swap},
          {label: 'Priv. dirty', get: (r) => r.privateDirty},
          {label: 'Priv. clean', get: (r) => r.privateClean},
          {label: 'Shared dirty', get: (r) => r.sharedDirty},
          {label: 'Shared clean', get: (r) => r.sharedClean},
          {label: 'Swap', get: (r) => r.swap},
        ]
      : [
          {label: 'RSS', get: (r) => r.rss},
          {label: 'Priv. dirty', get: (r) => r.privateDirty},
          {label: 'Swap', get: (r) => r.swap},
        ];

    const fmtCell = (n: number) => (n > 0 ? formatBytesIec(n) : '-');
    const numCells = (r: SmapsPathRow) => {
      const b = baseByPath.get(r.path);
      return cols.map((c) => {
        const cur = c.get(r);
        const delta = comparing && b !== undefined ? cur - c.get(b) : undefined;
        return m(
          'td.pf-memscope-table__num',
          deltaCell(fmtCell(cur), delta, comparing),
        );
      });
    };
    const sumCells = (list: SmapsPathRow[]) =>
      cols.map((c) => {
        const cur = sum(list, c.get);
        const delta = comparing ? cur - sumBase(list, c.get) : undefined;
        return m(
          'td.pf-memscope-table__num.pf-memscope-table__size',
          deltaCell(fmtCell(cur), delta, comparing),
        );
      });

    const toggle = (key: string) => {
      if (this.collapsed.has(key)) {
        this.collapsed.delete(key);
      } else {
        this.collapsed.add(key);
      }
    };
    const chevron = (key: string) =>
      m(Icon, {
        className: 'pf-memscope-smaps__chevron',
        icon: this.collapsed.has(key) ? 'chevron_right' : 'expand_more',
      });
    const swatch = (color: string) =>
      m('span.pf-memscope-growth__swatch', {style: {background: color}});

    const MAX_CHILD_ROWS = 30;
    const pathRow = (r: SmapsPathRow, indent: string) =>
      m('tr', [m(`td.pf-memscope-smaps__path.${indent}`, r.path), numCells(r)]);
    const moreRow = (n: number, indent: string) =>
      m(
        'tr.pf-memscope-smaps__more',
        m(
          `td.${indent}`,
          {colspan: cols.length + 1},
          `… ${n} more mappings (filter to narrow down)`,
        ),
      );

    const sortRows = (list: SmapsPathRow[]) =>
      list.slice().sort((a, b) => {
        if (b.rss !== a.rss) return b.rss - a.rss;
        if (comparing) {
          const da = Math.abs(a.rss - (baseByPath.get(a.path)?.rss ?? 0));
          const db = Math.abs(b.rss - (baseByPath.get(b.path)?.rss ?? 0));
          return db - da;
        }
        return 0;
      });

    let body: m.Child[];
    if (this.smapsFlat) {
      const sorted = sortRows(filtered);
      body = sorted
        .slice(0, 200)
        .map((r) => pathRow(r, 'pf-memscope-smaps__lvl0'));
      if (sorted.length > 200) {
        body.push(moreRow(sorted.length - 200, 'pf-memscope-smaps__lvl0'));
      }
    } else {
      // Bucket each mapping into its (group, sub) of the taxonomy.
      const buckets = new Map<string, SmapsPathRow[]>();
      for (const r of filtered) {
        const {group, sub} = classifyMapping(r.path);
        const key = `${group}/${sub}`;
        const list = buckets.get(key) ?? [];
        list.push(r);
        buckets.set(key, list);
      }

      body = [];
      const visibleGroups =
        groupFilter !== undefined
          ? SMAPS_TREE.filter((g) => g.key === groupFilter)
          : SMAPS_TREE;
      for (const g of visibleGroups) {
        const subLists = g.subs
          .map((s) => ({
            meta: s,
            rows: buckets.get(`${g.key}/${s.key}`) ?? [],
          }))
          .filter((s) => s.rows.length > 0)
          .sort(
            (a, b) => sum(b.rows, (r) => r.rss) - sum(a.rows, (r) => r.rss),
          );
        if (subLists.length === 0) continue;

        if (groupFilter === undefined) {
          const groupRows = subLists.flatMap((s) => s.rows);
          body.push(
            m('tr.pf-memscope-smaps__group', {onclick: () => toggle(g.key)}, [
              m('td', [chevron(g.key), swatch(g.color), ` ${g.label}`]),
              sumCells(groupRows),
            ]),
          );
          if (this.collapsed.has(g.key)) continue;
        }

        const subRowSelector =
          groupFilter !== undefined
            ? 'tr.pf-memscope-smaps__group'
            : 'tr.pf-memscope-smaps__subgroup';
        const subCellSelector =
          groupFilter !== undefined ? 'td' : 'td.pf-memscope-smaps__lvl1';
        const childIndent =
          groupFilter !== undefined
            ? 'pf-memscope-smaps__lvl1'
            : 'pf-memscope-smaps__lvl2';

        for (const s of subLists) {
          const subKey = `${g.key}/${s.meta.key}`;
          body.push(
            m(subRowSelector, {onclick: () => toggle(subKey)}, [
              m(subCellSelector, [
                chevron(subKey),
                swatch(s.meta.color),
                ` ${s.meta.label} `,
                m('span.pf-memscope-smaps__count', `- ${s.rows.length} maps`),
              ]),
              sumCells(s.rows),
            ]),
          );
          if (this.collapsed.has(subKey)) continue;
          const sorted = sortRows(s.rows);
          for (const r of sorted.slice(0, MAX_CHILD_ROWS)) {
            body.push(pathRow(r, childIndent));
          }
          if (sorted.length > MAX_CHILD_ROWS) {
            body.push(moreRow(sorted.length - MAX_CHILD_ROWS, childIndent));
          }
        }
      }
    }

    const totalRss = sum(rows, (r) => r.rss);
    const totalAnonSwap = sum(rows, (r) => r.anon + r.swap);
    const totalPss = sum(rows, (r) => r.pss);
    const totalPrivDirty = sum(rows, (r) => r.privateDirty);
    const totalSwap = sum(rows, (r) => r.swap);
    const baseRss = baseRows !== undefined ? sum(baseRows, (r) => r.rss) : 0;
    const baseAnonSwap =
      baseRows !== undefined ? sum(baseRows, (r) => r.anon + r.swap) : 0;
    const basePss = baseRows !== undefined ? sum(baseRows, (r) => r.pss) : 0;
    const basePrivDirty =
      baseRows !== undefined ? sum(baseRows, (r) => r.privateDirty) : 0;
    const baseSwap = baseRows !== undefined ? sum(baseRows, (r) => r.swap) : 0;

    return m(
      Panel,
      m(Panel.Header, {title}),
      m(
        Panel.Body,
        m(Stack, {spacing: 'large'}, [
          m(BillboardStrip, [
            statCard([
              {
                label: 'Total RSS',
                desc:
                  'Resident Set Size — total physical RAM currently mapped ' +
                  'by this process across all listed mappings, including ' +
                  'pages shared with other processes.',
                value: formatBytesIec(totalRss),
                sub: comparing
                  ? deltaText(
                      totalRss - baseRss,
                      `Δ ${formatDelta(totalRss - baseRss)} vs baseline`,
                    )
                  : `${rows.length} mappings`,
              },
            ]),
            statCard([
              {
                label: 'RSS anon + swap',
                desc:
                  'Anonymous resident memory plus swapped-out pages. Tracks ' +
                  'the process’s private, non-file-backed footprint even ' +
                  'when pages are paged out to zram.',
                value: formatBytesIec(totalAnonSwap),
                sub: comparing
                  ? deltaText(
                      totalAnonSwap - baseAnonSwap,
                      `Δ ${formatDelta(totalAnonSwap - baseAnonSwap)} vs baseline`,
                    )
                  : 'private anon + swapped',
              },
            ]),
            statCard([
              {
                label: 'Total PSS',
                desc:
                  'Proportional Set Size — resident memory with shared pages ' +
                  'divided evenly across the processes sharing them.',
                value: formatBytesIec(totalPss),
                sub: comparing
                  ? deltaText(
                      totalPss - basePss,
                      `Δ ${formatDelta(totalPss - basePss)} vs baseline`,
                    )
                  : 'proportional set size',
              },
            ]),
            statCard([
              {
                label: 'Private dirty',
                desc:
                  'Modified pages owned exclusively by this process that ' +
                  'cannot be discarded cleanly or shared with other processes.',
                value: formatBytesIec(totalPrivDirty),
                sub: comparing
                  ? deltaText(
                      totalPrivDirty - basePrivDirty,
                      `Δ ${formatDelta(totalPrivDirty - basePrivDirty)} vs baseline`,
                    )
                  : 'unshareable cost',
              },
            ]),
            statCard([
              {
                label: 'Swap',
                desc:
                  'Anonymous pages moved out of RAM into swap space ' +
                  '(typically zram on Android).',
                value: formatBytesIec(totalSwap),
                sub: comparing
                  ? deltaText(
                      totalSwap - baseSwap,
                      `Δ ${formatDelta(totalSwap - baseSwap)} vs baseline`,
                    )
                  : 'zram / swapped out',
              },
            ]),
          ]),
          m('.pf-memscope-smaps__controls', [
            m(
              RadioGroup,
              {
                selectedValue: this.smapsFlat ? 'flat' : 'tree',
                onValueChange: (value: string) =>
                  (this.smapsFlat = value === 'flat'),
              },
              m(
                RadioGroup.Button,
                {value: 'tree', icon: 'account_tree'},
                'Tree',
              ),
              m(
                RadioGroup.Button,
                {value: 'flat', icon: 'format_list_bulleted'},
                'Flat',
              ),
            ),
            m(TextInput, {
              className: 'pf-memscope-smaps__filter',
              leftIcon: 'search',
              placeholder: 'Filter by regex, e.g. \\.so$ or dalvik|scudo',
              value: smapsFilter,
              onInput: (value: string) => {
                this.smapsFilter = value;
                replaceMatrixParam('q', value !== '' ? value : undefined);
              },
            }),
            m(Button, {
              icon: 'view_column',
              label: 'All columns',
              active: this.smapsAllCols,
              onclick: () => (this.smapsAllCols = !this.smapsAllCols),
            }),
            m(
              'span.pf-memscope-smaps__counttext',
              `${filtered.length} / ${mergedRows.length} mappings`,
            ),
          ]),
          m(
            Table,
            {className: 'pf-memscope-table--flush'},
            m(
              'thead',
              m('tr', [
                m('th', 'Region / path'),
                cols.map((c) => m('th.pf-memscope-table__num', c.label)),
              ]),
            ),
            m('tbody', body),
          ),
        ]),
      ),
    );
  }
}
