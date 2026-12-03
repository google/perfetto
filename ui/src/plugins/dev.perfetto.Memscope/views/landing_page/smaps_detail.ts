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

// Unified "Mappings (smaps)" view: breaks down all virtual memory mappings
// (file-backed, anonymous, graphics/shared) from profiler_smaps by category,
// residency vs virtual mapped size, mlocked footprint, PSS sharing, and clean
// vs dirty pages, with Δ comparison when a timeline range is brushed.

import './smaps_detail.scss';
import m from 'mithril';
import {assertUnreachable} from '../../../../base/assert';
import {AsyncMemo} from '../../../../base/async_memo';
import {clamp} from '../../../../base/math_utils';
import {Time, type time} from '../../../../base/time';
import {ProportionBar} from '../../../../components/widgets/charts/proportion_bar';
import type {Trace} from '../../../../public/trace';
import {LONG, NUM, STR_NULL} from '../../../../trace_processor/query_result';
import {Button} from '../../../../widgets/button';
import {Icon} from '../../../../widgets/icon';
import {RadioGroup} from '../../../../widgets/radio_group';
import {Select} from '../../../../widgets/select';
import {Stack} from '../../../../widgets/stack';
import {TextInput} from '../../../../widgets/text_input';
import {BillboardStrip} from '../../components/billboard';
import {Inset} from '../../components/inset';
import {Panel} from '../../components/panel';
import {ProgressBar} from '../../components/progress_bar';
import {Table} from '../../components/table';
import {deltaText, formatBytes, formatDelta, statCard} from './mem_format';
import {deltaCell, emptyPanel, loadingPanel} from './section_widgets';
import {nearestByTs} from './selection';
import {MEMMAP_GREY} from './smaps_categories';

const TITLE = 'Mappings (smaps)';
const OVERVIEW_HELP =
  'Per-process virtual memory summary from /proc/<pid>/smaps ' +
  '(profiler_smaps), covering resident (RSS), proportional (PSS), anonymous + ' +
  'swap, mlocked, and private dirty memory across mapping categories.';
const BREAKDOWN_HELP =
  'Per-path virtual memory mappings (VMAs) aggregated from ' +
  '/proc/<pid>/smaps (profiler_smaps), grouped by category or flat, with ' +
  'residency vs mapped size, mlocked footprint, and snapshot-to-snapshot ' +
  'deltas.';
const MLOCK_COLOR = '#e37400';
const DEFAULT_GROUP_LIMIT = 40;
const DEFAULT_FLAT_LIMIT = 200;

export type MappingGroupKey = 'file' | 'anon' | 'gfx';

export interface MappingSubCategory {
  readonly key: string;
  readonly label: string;
  readonly color: string;
}

export interface MappingGroupMeta {
  readonly key: MappingGroupKey;
  readonly label: string;
  readonly color: string;
  readonly subs: readonly MappingSubCategory[];
}

export const SMAPS_GROUPS: readonly MappingGroupMeta[] = [
  {
    key: 'file',
    label: 'File-backed',
    color: '#34a853',
    subs: [
      {key: 'so', label: 'Native libs (.so)', color: '#34a853'},
      {key: 'java_code', label: 'Java / ART code', color: '#2e7d46'},
      {key: 'resources', label: 'APKs, fonts & resources', color: '#46b966'},
      {key: 'data', label: 'Databases & caches', color: '#00acc1'},
      {key: 'other_file', label: 'Other files', color: '#7cc596'},
    ],
  },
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
    key: 'gfx',
    label: 'Graphics / shared',
    color: '#a142f4',
    subs: [
      {key: 'ashmem', label: 'ashmem / dmabuf', color: '#a142f4'},
      {key: 'gpu', label: 'GPU / driver', color: '#a142f4'},
    ],
  },
];

export function classifyMapping(path: string): {
  readonly group: MappingGroupKey;
  readonly sub: string;
} {
  if (/dmabuf|^\/dev\/ashmem/i.test(path)) {
    return {group: 'gfx', sub: 'ashmem'};
  }
  if (/^\/dev\/(kgsl|mali|dri)/i.test(path)) {
    return {group: 'gfx', sub: 'gpu'};
  }
  if (
    path.startsWith('/') &&
    !/^\/memfd:|^\/dev\/(binder|hwbinder|vndbinder|null|zero)/i.test(path)
  ) {
    if (/\.so(\.\d+)*$/i.test(path)) return {group: 'file', sub: 'so'};
    if (/\.(jar|dex|oat|odex|vdex|art)$/i.test(path)) {
      return {group: 'file', sub: 'java_code'};
    }
    if (
      /\.(apk|apex|ttf|otf|ttc|dat|pak|arsc|icu|res)$/i.test(path) ||
      path.includes('/fonts/')
    ) {
      return {group: 'file', sub: 'resources'};
    }
    if (
      /\.(db|sqlite|sqlite3|db-wal|db-shm|wal|shm|cache|idx|ldb|sst|realm)$/i.test(
        path,
      )
    ) {
      return {group: 'file', sub: 'data'};
    }
    return {group: 'file', sub: 'other_file'};
  }
  if (
    /^\[anon:dalvik-(main|large object|zygote|non moving|free list)/i.test(path)
  ) {
    return {group: 'anon', sub: 'java_heap'};
  }
  if (/dalvik|\.art\]$/i.test(path)) {
    return {group: 'anon', sub: 'java_other'};
  }
  if (/^\[stack\]|^\[anon:stack/i.test(path)) {
    return {group: 'anon', sub: 'stacks'};
  }
  if (
    /^\[anon:(scudo|libc_malloc|jemalloc|GWP-ASan|partition_alloc|\.bss)/i.test(
      path,
    ) ||
    path === '[heap]'
  ) {
    return {group: 'anon', sub: 'native_heap'};
  }
  return {group: 'anon', sub: 'other_anon'};
}

export function splitMappingPath(path: string): {
  readonly dir: string;
  readonly base: string;
} {
  if (!path.startsWith('/')) return {dir: '', base: path};
  const idx = path.lastIndexOf('/');
  if (idx < 0) return {dir: '', base: path};
  return {
    dir: path.slice(0, idx + 1),
    base: path.slice(idx + 1) || path,
  };
}

interface SmapsMappingRow {
  readonly path: string;
  readonly isDeleted: boolean;
  readonly vmaCount: number;
  readonly size: number;
  readonly rss: number;
  readonly pss: number;
  readonly anon: number;
  readonly locked: number;
  readonly privateDirty: number;
  readonly privateClean: number;
  readonly sharedDirty: number;
  readonly sharedClean: number;
  readonly swap: number;
}

const ZERO_ROW: SmapsMappingRow = {
  path: '',
  isDeleted: false,
  vmaCount: 0,
  size: 0,
  rss: 0,
  pss: 0,
  anon: 0,
  locked: 0,
  privateDirty: 0,
  privateClean: 0,
  sharedDirty: 0,
  sharedClean: 0,
  swap: 0,
};

interface SmapsSnapshotInfo {
  readonly ts: time;
}

interface MergedMappingRow {
  readonly key: string;
  readonly path: string;
  readonly isDeleted: boolean;
  readonly group: MappingGroupKey;
  readonly sub: string;
  readonly cur: SmapsMappingRow;
  readonly base?: SmapsMappingRow;
}

type MappingSortKey =
  'rss' | 'locked' | 'pss' | 'privateDirty' | 'anonSwap' | 'size';
type MappingFilterMode = 'all' | 'file' | 'anon' | 'locked' | 'deleted';

async function loadSmapsSnapshots(
  trace: Trace,
  upid: number,
): Promise<SmapsSnapshotInfo[]> {
  const out: SmapsSnapshotInfo[] = [];
  const res = await trace.engine.query(`
    SELECT DISTINCT s.ts AS ts
    FROM profiler_smaps s
    WHERE s.upid = ${upid}
    ORDER BY s.ts ASC
  `);
  for (const it = res.iter({ts: LONG}); it.valid(); it.next()) {
    out.push({ts: Time.fromRaw(it.ts)});
  }
  return out;
}

async function loadSmapsMappings(
  trace: Trace,
  upid: number,
  ts: bigint | undefined,
): Promise<SmapsMappingRow[]> {
  const tsFilter =
    ts !== undefined
      ? `s.ts = ${ts}`
      : `s.ts = (SELECT MAX(ts) FROM profiler_smaps WHERE upid = ${upid})`;
  const rows: SmapsMappingRow[] = [];
  const res = await trace.engine.query(`
    SELECT
      COALESCE(NULLIF(s.path_trimmed, ''), NULLIF(s.path, ''), '[unnamed]')
        AS path,
      s.is_deleted AS is_deleted,
      CAST(SUM(CASE WHEN s.aggregate_count > 0 THEN s.aggregate_count ELSE 1 END) AS INT)
        AS vma_count,
      CAST(ifnull(SUM(s.size_kb), 0) * 1024 AS INT) AS size,
      CAST(ifnull(SUM(s.rss_kb), 0) * 1024 AS INT) AS rss,
      CAST(ifnull(SUM(s.proportional_resident_kb), 0) * 1024 AS INT) AS pss,
      CAST(ifnull(SUM(s.anonymous_kb), 0) * 1024 AS INT) AS anon,
      CAST(ifnull(SUM(s.locked_kb), 0) * 1024 AS INT) AS locked,
      CAST(ifnull(SUM(s.private_dirty_kb), 0) * 1024 AS INT) AS private_dirty,
      CAST(ifnull(SUM(s.private_clean_resident_kb), 0) * 1024 AS INT)
        AS private_clean,
      CAST(ifnull(SUM(s.shared_dirty_resident_kb), 0) * 1024 AS INT)
        AS shared_dirty,
      CAST(ifnull(SUM(s.shared_clean_resident_kb), 0) * 1024 AS INT)
        AS shared_clean,
      CAST(ifnull(SUM(s.swap_kb), 0) * 1024 AS INT) AS swap
    FROM profiler_smaps s
    WHERE s.upid = ${upid} AND ${tsFilter}
    GROUP BY path, s.is_deleted
    ORDER BY rss DESC
  `);
  for (
    const it = res.iter({
      path: STR_NULL,
      is_deleted: NUM,
      vma_count: NUM,
      size: NUM,
      rss: NUM,
      pss: NUM,
      anon: NUM,
      locked: NUM,
      private_dirty: NUM,
      private_clean: NUM,
      shared_dirty: NUM,
      shared_clean: NUM,
      swap: NUM,
    });
    it.valid();
    it.next()
  ) {
    rows.push({
      path: it.path ?? '[unnamed]',
      isDeleted: it.is_deleted !== 0,
      vmaCount: it.vma_count,
      size: it.size,
      rss: it.rss,
      pss: it.pss,
      anon: it.anon,
      locked: it.locked,
      privateDirty: it.private_dirty,
      privateClean: it.private_clean,
      sharedDirty: it.shared_dirty,
      sharedClean: it.shared_clean,
      swap: it.swap,
    });
  }
  return rows;
}

function metricOf(row: SmapsMappingRow, key: MappingSortKey): number {
  switch (key) {
    case 'rss':
      return row.rss;
    case 'locked':
      return row.locked;
    case 'pss':
      return row.pss;
    case 'privateDirty':
      return row.privateDirty;
    case 'anonSwap':
      return row.anon + row.swap;
    case 'size':
      return row.size;
    default:
      assertUnreachable(key);
  }
}

export interface SmapsDetailAttrs {
  readonly trace: Trace;
  readonly upid: number;
  readonly selTs?: time;
  readonly baseTs?: time;
  // URL-driven regex filter (e.g. from /smaps;filter=... or Memory Breakdown).
  readonly urlFilter?: string;
  readonly onUrlFilterChange?: (filter: string | undefined) => void;
}

export class SmapsDetail implements m.ClassComponent<SmapsDetailAttrs> {
  private readonly snapshotsSlot = new AsyncMemo<SmapsSnapshotInfo[]>();
  private readonly curSlot = new AsyncMemo<SmapsMappingRow[]>();
  private readonly baseSlot = new AsyncMemo<SmapsMappingRow[]>();
  private flat = false;
  private allCols = false;
  private filterMode: MappingFilterMode = 'all';
  private sortKey: MappingSortKey = 'rss';
  private readonly collapsed = new Set<string>();
  private readonly expandedGroups = new Set<string>();

  onremove() {
    this.snapshotsSlot.dispose();
    this.curSlot.dispose();
    this.baseSlot.dispose();
  }

  view({attrs}: m.Vnode<SmapsDetailAttrs>): m.Children {
    const {trace, upid, selTs, baseTs, urlFilter, onUrlFilterChange} = attrs;
    const pathFilter = urlFilter ?? '';

    const snapshots =
      this.snapshotsSlot.use({
        key: {traceId: trace.traceInfo.uuid, upid},
        compute: () => loadSmapsSnapshots(trace, upid),
      }).data ?? [];

    const resolvedCurSnap =
      snapshots.length > 0
        ? selTs !== undefined
          ? nearestByTs(snapshots, selTs)
          : snapshots[snapshots.length - 1]
        : undefined;

    const resolvedBaseSnap =
      baseTs !== undefined && snapshots.length > 0
        ? nearestByTs(snapshots, baseTs)
        : undefined;

    const comparing =
      resolvedCurSnap !== undefined &&
      resolvedBaseSnap !== undefined &&
      resolvedBaseSnap.ts !== resolvedCurSnap.ts;

    const curTs = resolvedCurSnap?.ts;
    const rows = this.curSlot.use({
      key: {
        traceId: trace.traceInfo.uuid,
        upid,
        ts: curTs?.toString() ?? 'latest',
      },
      compute: () => loadSmapsMappings(trace, upid, curTs),
    }).data;

    const baseRows = comparing
      ? this.baseSlot.use({
          key: {
            traceId: trace.traceInfo.uuid,
            upid,
            ts: resolvedBaseSnap.ts.toString(),
          },
          compute: () => loadSmapsMappings(trace, upid, resolvedBaseSnap.ts),
        }).data
      : undefined;

    if (rows === undefined || (comparing && baseRows === undefined)) {
      return loadingPanel({title: TITLE, help: OVERVIEW_HELP});
    }

    if (
      rows.length === 0 &&
      (baseRows === undefined || baseRows.length === 0)
    ) {
      return emptyPanel({
        title: TITLE,
        help: OVERVIEW_HELP,
        message: 'No smaps data in this trace for this process.',
      });
    }

    // Merge current & baseline rows by (path, isDeleted) when comparing.
    const rowKey = (r: SmapsMappingRow) =>
      `${r.path}\0${r.isDeleted ? '1' : '0'}`;
    const baseByKey = new Map<string, SmapsMappingRow>();
    if (baseRows !== undefined) {
      for (const br of baseRows) {
        baseByKey.set(rowKey(br), br);
      }
    }

    const merged: MergedMappingRow[] = [];
    const seenKeys = new Set<string>();
    for (const r of rows) {
      const k = rowKey(r);
      seenKeys.add(k);
      const {group, sub} = classifyMapping(r.path);
      merged.push({
        key: k,
        path: r.path,
        isDeleted: r.isDeleted,
        group,
        sub,
        cur: r,
        base: comparing ? baseByKey.get(k) : undefined,
      });
    }
    if (comparing && baseRows !== undefined) {
      for (const br of baseRows) {
        const k = rowKey(br);
        if (!seenKeys.has(k)) {
          const {group, sub} = classifyMapping(br.path);
          merged.push({
            key: k,
            path: br.path,
            isDeleted: br.isDeleted,
            group,
            sub,
            cur: {...ZERO_ROW, path: br.path, isDeleted: br.isDeleted},
            base: br,
          });
        }
      }
    }

    const sumCur = (
      list: readonly MergedMappingRow[],
      get: (r: SmapsMappingRow) => number,
    ) => list.reduce((s, item) => s + get(item.cur), 0);
    const sumBase = (
      list: readonly MergedMappingRow[],
      get: (r: SmapsMappingRow) => number,
    ) =>
      list.reduce(
        (s, item) => s + (item.base !== undefined ? get(item.base) : 0),
        0,
      );

    // Whole-snapshot totals (unfiltered, for overview panel).
    const totalSize = sumCur(merged, (r) => r.size);
    const totalRss = sumCur(merged, (r) => r.rss);
    const baseRss = comparing ? sumBase(merged, (r) => r.rss) : 0;
    const totalPss = sumCur(merged, (r) => r.pss);
    const basePss = comparing ? sumBase(merged, (r) => r.pss) : 0;
    const totalAnonSwap = sumCur(merged, (r) => r.anon + r.swap);
    const baseAnonSwap = comparing
      ? sumBase(merged, (r) => r.anon + r.swap)
      : 0;
    const totalLocked = sumCur(merged, (r) => r.locked);
    const baseLocked = comparing ? sumBase(merged, (r) => r.locked) : 0;
    const totalPrivDirty = sumCur(merged, (r) => r.privateDirty);
    const basePrivDirty = comparing
      ? sumBase(merged, (r) => r.privateDirty)
      : 0;
    const totalPrivClean = sumCur(merged, (r) => r.privateClean);
    const totalSharedClean = sumCur(merged, (r) => r.sharedClean);
    const totalSharedDirty = sumCur(merged, (r) => r.sharedDirty);
    const totalSwap = sumCur(merged, (r) => r.swap);

    const fileRows = merged.filter((r) => r.group === 'file');
    const anonRows = merged.filter((r) => r.group === 'anon');
    const mlockedRows = merged.filter(
      (r) => r.cur.locked > 0 || (comparing && (r.base?.locked ?? 0) > 0),
    );
    const deletedRows = merged.filter((r) => r.isDeleted);

    if (this.filterMode === 'deleted' && deletedRows.length === 0) {
      this.filterMode = 'all';
    }

    const rssResidentPct =
      totalSize > 0 ? Math.round((totalRss / totalSize) * 100) : 0;
    const pssRatioPct =
      totalRss > 0 ? Math.round((totalPss / totalRss) * 100) : 0;
    const lockedOfRssPct = totalRss > 0 ? (totalLocked / totalRss) * 100 : 0;

    // Group RSS breakdown for ProportionBar.
    const rssByGroup = new Map<MappingGroupKey, number>();
    for (const item of merged) {
      rssByGroup.set(
        item.group,
        (rssByGroup.get(item.group) ?? 0) + item.cur.rss,
      );
    }
    const groupSegments = SMAPS_GROUPS.map((g) => {
      const bytes = rssByGroup.get(g.key) ?? 0;
      return {
        label: g.label,
        weight: bytes,
        color: g.color,
        value: formatBytes(bytes),
      };
    }).filter((s) => s.weight > 0);

    const pageStateSegments = [
      {
        label: 'Shared clean',
        weight: totalSharedClean,
        color: '#34a853',
        value: formatBytes(totalSharedClean),
      },
      {
        label: 'Private clean',
        weight: totalPrivClean,
        color: '#4285f4',
        value: formatBytes(totalPrivClean),
      },
      {
        label: 'Private dirty',
        weight: totalPrivDirty,
        color: '#f4b400',
        value: formatBytes(totalPrivDirty),
      },
      {
        label: 'Shared dirty',
        weight: totalSharedDirty,
        color: '#a142f4',
        value: formatBytes(totalSharedDirty),
      },
    ].filter((s) => s.weight > 0);

    // Apply scope filter + path search.
    let filtered = merged;
    if (this.filterMode === 'file') {
      filtered = fileRows;
    } else if (this.filterMode === 'anon') {
      filtered = anonRows;
    } else if (this.filterMode === 'locked') {
      filtered = mlockedRows;
    } else if (this.filterMode === 'deleted') {
      filtered = deletedRows;
    }
    if (pathFilter !== '') {
      try {
        const re = new RegExp(pathFilter, 'i');
        filtered = filtered.filter((r) => re.test(r.path));
      } catch {
        const needle = pathFilter.toLowerCase();
        filtered = filtered.filter((r) =>
          r.path.toLowerCase().includes(needle),
        );
      }
    }

    const rowSortScore = (item: MergedMappingRow): number => {
      const curVal = metricOf(item.cur, this.sortKey);
      if (!comparing) return curVal;
      const baseVal =
        item.base !== undefined ? metricOf(item.base, this.sortKey) : 0;
      return Math.abs(curVal - baseVal);
    };

    const extraCols: readonly {
      readonly label: string;
      readonly get: (r: SmapsMappingRow) => number;
      readonly isCount?: boolean;
    }[] = this.allCols
      ? [
          {label: 'Anon', get: (r) => r.anon},
          {label: 'Shared clean', get: (r) => r.sharedClean},
          {label: 'Priv. clean', get: (r) => r.privateClean},
          {label: 'Shared dirty', get: (r) => r.sharedDirty},
          {label: 'Swap', get: (r) => r.swap},
          {label: 'VMAs', get: (r) => r.vmaCount, isCount: true},
        ]
      : [];

    const fmtBytesOrDash = (n: number) => (n > 0 ? formatBytes(n) : '-');

    const renderResidencyBar = (
      size: number,
      rss: number,
      locked: number,
    ): m.Children => {
      const resPct = size > 0 ? clamp((rss / size) * 100, 0, 100) : 0;
      const lockedOfMappedPct =
        size > 0 ? clamp((locked / size) * 100, 0, 100) : 0;
      const lockedOfRssPct = rss > 0 ? clamp((locked / rss) * 100, 0, 100) : 0;
      const tip =
        `Mapped: ${formatBytes(size)} · ` +
        `Resident: ${formatBytes(rss)} (${resPct.toFixed(1)}%) · ` +
        `mlocked: ${formatBytes(locked)} (${lockedOfMappedPct.toFixed(1)}% of mapped` +
        (rss > 0 ? `, ${lockedOfRssPct.toFixed(1)}% of RSS)` : ')');
      return m('td.pf-memscope-mappings__bar-cell', {title: tip}, [
        m('.pf-memscope-mappings__bar-track', [
          resPct > 0 &&
            m('.pf-memscope-mappings__bar-rss', {
              style: {width: `${resPct.toFixed(1)}%`},
            }),
          lockedOfMappedPct > 0 &&
            m('.pf-memscope-mappings__bar-locked', {
              style: {width: `${lockedOfMappedPct.toFixed(1)}%`},
            }),
        ]),
        m('.pf-memscope-mappings__bar-meta', [
          m('span', `${Math.round(resPct)}% res`),
          locked > 0 &&
            m(
              'span.pf-memscope-mappings__bar-locked-txt',
              `· ${Math.round(lockedOfRssPct)}% locked`,
            ),
        ]),
      ]);
    };

    const renderMlockCell = (
      curLocked: number,
      curRss: number,
      baseLockedVal: number | undefined,
      bold = false,
    ): m.Children => {
      const delta =
        baseLockedVal !== undefined ? curLocked - baseLockedVal : undefined;
      const pct =
        curLocked > 0 && curRss > 0
          ? `${((curLocked / curRss) * 100).toFixed(0)}% of RSS`
          : undefined;
      const primary =
        curLocked > 0
          ? m('span.pf-memscope-mappings__mlock-val', formatBytes(curLocked))
          : '-';
      return m(
        bold
          ? 'td.pf-memscope-table__num.pf-memscope-table__size'
          : 'td.pf-memscope-table__num',
        [
          deltaCell(primary, delta, comparing),
          !comparing &&
            pct !== undefined &&
            m('span.pf-memscope-mappings__mlock-pct', pct),
        ],
      );
    };

    const renderNumCell = (
      curVal: number,
      baseVal: number | undefined,
      opts?: {readonly bold?: boolean; readonly isCount?: boolean},
    ): m.Children => {
      const text = opts?.isCount
        ? curVal > 0
          ? curVal.toLocaleString()
          : '-'
        : fmtBytesOrDash(curVal);
      const delta = baseVal !== undefined ? curVal - baseVal : undefined;
      return m(
        opts?.bold
          ? 'td.pf-memscope-table__num.pf-memscope-table__size'
          : 'td.pf-memscope-table__num',
        opts?.isCount ? text : deltaCell(text, delta, comparing),
      );
    };

    const renderMappingRow = (
      item: MergedMappingRow,
      indentClass?: string,
    ): m.Children => {
      const {dir, base} = splitMappingPath(item.path);
      const cur = item.cur;
      const baseRow = item.base;
      return m('tr', {key: item.key}, [
        m(
          'td.pf-memscope-mappings__name-cell',
          {
            className: indentClass,
            title: item.isDeleted ? `${item.path} (deleted)` : item.path,
          },
          [
            m('.pf-memscope-mappings__name-main', [
              cur.locked > 0 &&
                m(Icon, {
                  icon: 'lock',
                  className: 'pf-memscope-mappings__lock-icon',
                }),
              m('span.pf-memscope-mappings__name-base', base),
              item.isDeleted &&
                m('span.pf-memscope-mappings__deleted-tag', 'deleted'),
            ]),
            dir !== '' && m('.pf-memscope-mappings__name-dir', dir),
          ],
        ),
        renderNumCell(cur.size, baseRow?.size),
        renderNumCell(cur.rss, baseRow?.rss, {bold: true}),
        renderResidencyBar(cur.size, cur.rss, cur.locked),
        renderMlockCell(cur.locked, cur.rss, baseRow?.locked),
        renderNumCell(cur.pss, baseRow?.pss),
        renderNumCell(cur.privateDirty, baseRow?.privateDirty),
        extraCols.map((c) =>
          renderNumCell(
            c.get(cur),
            baseRow !== undefined ? c.get(baseRow) : undefined,
            {isCount: c.isCount},
          ),
        ),
      ]);
    };

    const renderSummaryCells = (list: readonly MergedMappingRow[]) => {
      const gSize = sumCur(list, (r) => r.size);
      const gBaseSize = comparing ? sumBase(list, (r) => r.size) : undefined;
      const gRss = sumCur(list, (r) => r.rss);
      const gBaseRss = comparing ? sumBase(list, (r) => r.rss) : undefined;
      const gLocked = sumCur(list, (r) => r.locked);
      const gBaseLocked = comparing
        ? sumBase(list, (r) => r.locked)
        : undefined;
      const gPss = sumCur(list, (r) => r.pss);
      const gBasePss = comparing ? sumBase(list, (r) => r.pss) : undefined;
      const gDirty = sumCur(list, (r) => r.privateDirty);
      const gBaseDirty = comparing
        ? sumBase(list, (r) => r.privateDirty)
        : undefined;
      return [
        renderNumCell(gSize, gBaseSize, {bold: true}),
        renderNumCell(gRss, gBaseRss, {bold: true}),
        renderResidencyBar(gSize, gRss, gLocked),
        renderMlockCell(gLocked, gRss, gBaseLocked, true),
        renderNumCell(gPss, gBasePss, {bold: true}),
        renderNumCell(gDirty, gBaseDirty, {bold: true}),
        extraCols.map((c) =>
          renderNumCell(
            sumCur(list, c.get),
            comparing ? sumBase(list, c.get) : undefined,
            {bold: true, isCount: c.isCount},
          ),
        ),
      ];
    };

    const totalColCount = 7 + extraCols.length;
    const toggleCollapse = (key: string) => {
      if (this.collapsed.has(key)) {
        this.collapsed.delete(key);
      } else {
        this.collapsed.add(key);
      }
    };

    let tableBody: m.Children[];
    if (filtered.length === 0) {
      tableBody = [
        m(
          'tr',
          m(
            'td.pf-memscope-smaps__more',
            {colspan: totalColCount},
            this.filterMode === 'locked'
              ? 'No mlocked mappings match the current filter.'
              : 'No mappings match the current filter.',
          ),
        ),
      ];
    } else if (this.flat) {
      const sorted = filtered
        .slice()
        .sort((a, b) => rowSortScore(b) - rowSortScore(a));
      const showAll = this.expandedGroups.has('__flat__');
      const visible = showAll ? sorted : sorted.slice(0, DEFAULT_FLAT_LIMIT);
      tableBody = visible.map((item) => renderMappingRow(item));
      if (!showAll && sorted.length > DEFAULT_FLAT_LIMIT) {
        tableBody.push(
          m(
            'tr.pf-memscope-smaps__more',
            m(
              'td',
              {colspan: totalColCount},
              m(
                'button.pf-memscope-mappings__more-btn',
                {
                  type: 'button',
                  onclick: () => this.expandedGroups.add('__flat__'),
                },
                `Show all ${sorted.length.toLocaleString()} mappings (${sorted.length - DEFAULT_FLAT_LIMIT} more)`,
              ),
            ),
          ),
        );
      }
    } else {
      const buckets = new Map<string, MergedMappingRow[]>();
      for (const item of filtered) {
        const key = `${item.group}/${item.sub}`;
        const list = buckets.get(key) ?? [];
        list.push(item);
        buckets.set(key, list);
      }

      const listScore = (list: readonly MergedMappingRow[]): number => {
        const curSum = sumCur(list, (r) => metricOf(r, this.sortKey));
        if (!comparing) return curSum;
        const baseSum = sumBase(list, (r) => metricOf(r, this.sortKey));
        return Math.abs(curSum - baseSum);
      };

      tableBody = [];
      for (const g of SMAPS_GROUPS) {
        const subLists = g.subs
          .map((s) => ({
            meta: s,
            items: buckets.get(`${g.key}/${s.key}`) ?? [],
          }))
          .filter((s) => s.items.length > 0)
          .sort((a, b) => listScore(b.items) - listScore(a.items));
        if (subLists.length === 0) continue;

        const groupItems = subLists.flatMap((s) => s.items);
        const groupLockedCount = groupItems.filter(
          (it) => it.cur.locked > 0,
        ).length;

        tableBody.push(
          m(
            'tr.pf-memscope-mappings__group-row',
            {
              key: `grp-${g.key}`,
              onclick: () => toggleCollapse(g.key),
            },
            [
              m('td', [
                m(Icon, {
                  className: 'pf-memscope-smaps__chevron',
                  icon: this.collapsed.has(g.key)
                    ? 'chevron_right'
                    : 'expand_more',
                }),
                m('span.pf-memscope-growth__swatch', {
                  style: {background: g.color},
                }),
                `${g.label} `,
                m(
                  'span.pf-memscope-mappings__group-meta',
                  `(${groupItems.length})`,
                ),
                groupLockedCount > 0 &&
                  m(
                    'span.pf-memscope-mappings__group-mlock',
                    ` · ${groupLockedCount} locked`,
                  ),
              ]),
              ...renderSummaryCells(groupItems),
            ],
          ),
        );
        if (this.collapsed.has(g.key)) continue;

        for (const s of subLists) {
          const subKey = `${g.key}/${s.meta.key}`;
          const subLockedCount = s.items.filter(
            (it) => it.cur.locked > 0,
          ).length;

          tableBody.push(
            m(
              'tr.pf-memscope-mappings__subgroup-row',
              {
                key: `sub-${subKey}`,
                onclick: () => toggleCollapse(subKey),
              },
              [
                m('td.pf-memscope-mappings__lvl1', [
                  m(Icon, {
                    className: 'pf-memscope-smaps__chevron',
                    icon: this.collapsed.has(subKey)
                      ? 'chevron_right'
                      : 'expand_more',
                  }),
                  m('span.pf-memscope-growth__swatch', {
                    style: {background: s.meta.color},
                  }),
                  `${s.meta.label} `,
                  m(
                    'span.pf-memscope-mappings__group-meta',
                    `(${s.items.length})`,
                  ),
                  subLockedCount > 0 &&
                    m(
                      'span.pf-memscope-mappings__group-mlock',
                      ` · ${subLockedCount} locked`,
                    ),
                ]),
                ...renderSummaryCells(s.items),
              ],
            ),
          );
          if (this.collapsed.has(subKey)) continue;

          const sorted = s.items
            .slice()
            .sort((a, b) => rowSortScore(b) - rowSortScore(a));
          const showAll = this.expandedGroups.has(subKey);
          const visible = showAll
            ? sorted
            : sorted.slice(0, DEFAULT_GROUP_LIMIT);
          for (const item of visible) {
            tableBody.push(
              renderMappingRow(item, 'pf-memscope-mappings__lvl2'),
            );
          }
          if (!showAll && sorted.length > DEFAULT_GROUP_LIMIT) {
            tableBody.push(
              m(
                'tr.pf-memscope-smaps__more',
                {key: `more-${subKey}`},
                m(
                  'td.pf-memscope-mappings__lvl2',
                  {colspan: totalColCount},
                  m(
                    'button.pf-memscope-mappings__more-btn',
                    {
                      type: 'button',
                      onclick: () => this.expandedGroups.add(subKey),
                    },
                    `Show all ${sorted.length.toLocaleString()} mappings (${sorted.length - DEFAULT_GROUP_LIMIT} more)`,
                  ),
                ),
              ),
            );
          }
        }
      }
    }

    const tOf = (ts: time) =>
      (Number(ts - trace.traceInfo.start) / 1e9).toFixed(1);
    const curIdx =
      resolvedCurSnap !== undefined ? snapshots.indexOf(resolvedCurSnap) : -1;
    const baseIdx =
      resolvedBaseSnap !== undefined ? snapshots.indexOf(resolvedBaseSnap) : -1;

    return [
      // Panel 1: Mappings Overview
      m(
        Panel,
        m(Panel.Header, {title: TITLE, help: OVERVIEW_HELP}),
        m(
          Panel.Body,
          m(Stack, {spacing: 'large'}, [
            resolvedCurSnap !== undefined &&
              (comparing || snapshots.length > 1) &&
              m('.pf-memscope-memmap__section-header', [
                m(
                  'span.pf-memscope-memmap__section-title',
                  {
                    className: comparing
                      ? 'pf-memscope-memmap__section-title--diff'
                      : 'pf-memscope-memmap__section-title--straight',
                  },
                  comparing && resolvedBaseSnap !== undefined
                    ? `Diffing snapshot #${baseIdx + 1} (t=${tOf(resolvedBaseSnap.ts)}s) → #${curIdx + 1} (t=${tOf(resolvedCurSnap.ts)}s)`
                    : `Snapshot #${curIdx + 1} · t=${tOf(resolvedCurSnap.ts)}s`,
                ),
              ]),
            m(BillboardStrip, [
              statCard([
                {
                  label: 'Total RSS',
                  value: formatBytes(totalRss),
                  sub: comparing
                    ? deltaText(
                        totalRss - baseRss,
                        `Δ ${formatDelta(totalRss - baseRss)} vs baseline`,
                      )
                    : `${rssResidentPct}% of ${formatBytes(totalSize)} mapped`,
                  help:
                    'Resident Set Size across all smaps mappings — physical ' +
                    'RAM currently backing this process, counting shared ' +
                    'pages in full.',
                },
              ]),
              statCard([
                {
                  label: 'Total PSS',
                  value: formatBytes(totalPss),
                  sub: comparing
                    ? deltaText(
                        totalPss - basePss,
                        `Δ ${formatDelta(totalPss - basePss)} vs baseline`,
                      )
                    : `${pssRatioPct}% of RSS (shared cost)`,
                  help:
                    'Proportional Set Size — private pages plus shared pages ' +
                    'divided evenly among all processes mapping them.',
                },
              ]),
              statCard([
                {
                  label: 'Anon + Swap',
                  value: formatBytes(totalAnonSwap),
                  sub: comparing
                    ? deltaText(
                        totalAnonSwap - baseAnonSwap,
                        `Δ ${formatDelta(totalAnonSwap - baseAnonSwap)} vs baseline`,
                      )
                    : totalSwap > 0
                      ? `${formatBytes(totalSwap)} swapped`
                      : 'private anonymous',
                  help:
                    'Anonymous (non-file-backed) resident memory plus ' +
                    'swapped-out pages (anonymous_kb + swap_kb).',
                },
              ]),
              statCard([
                {
                  label: 'mlocked',
                  value: formatBytes(totalLocked),
                  sub: comparing
                    ? deltaText(
                        totalLocked - baseLocked,
                        `Δ ${formatDelta(totalLocked - baseLocked)} vs baseline`,
                      )
                    : totalLocked > 0
                      ? `${lockedOfRssPct.toFixed(1)}% of RSS · ${mlockedRows.length} ${mlockedRows.length === 1 ? 'mapping' : 'mappings'}`
                      : '0 pinned',
                  help:
                    'Memory pinned in RAM via mlock/mlockall that the kernel ' +
                    'cannot evict or swap out under memory pressure.',
                },
              ]),
              statCard([
                {
                  label: 'Private dirty',
                  value: formatBytes(totalPrivDirty),
                  sub: comparing
                    ? deltaText(
                        totalPrivDirty - basePrivDirty,
                        `Δ ${formatDelta(totalPrivDirty - basePrivDirty)} vs baseline`,
                      )
                    : 'unshareable cost',
                  help:
                    'Pages exclusively owned by this process that have been ' +
                    'modified — cannot be shared or cleanly evicted without ' +
                    'swapping.',
                },
              ]),
            ]),
            m('.pf-memscope-mappings__breakdowns', [
              m(
                Inset,
                m('.pf-memscope-mappings__breakdown-card', [
                  m(
                    '.pf-memscope-mappings__breakdown-title',
                    'Resident memory by category',
                  ),
                  m(ProportionBar, {segments: groupSegments}),
                ]),
              ),
              m(
                Inset,
                m('.pf-memscope-mappings__breakdown-card', [
                  m(
                    '.pf-memscope-mappings__breakdown-title',
                    'Page state (RSS) & mlocked share',
                  ),
                  m(ProportionBar, {segments: pageStateSegments}),
                  totalRss > 0 &&
                    m(
                      '.pf-memscope-mappings__mlock-meter',
                      m(ProgressBar, {
                        label: 'mlocked (pinned)',
                        pct: lockedOfRssPct,
                        value: formatBytes(totalLocked),
                        suffix: ` / ${formatBytes(totalRss)} (${lockedOfRssPct.toFixed(1)}%)`,
                        color: MLOCK_COLOR,
                      }),
                    ),
                ]),
              ),
            ]),
          ]),
        ),
      ),

      // Panel 2: Interactive Mappings Table
      m(
        Panel,
        m(Panel.Header, {
          title: 'Mappings Breakdown',
          help: BREAKDOWN_HELP,
          controls: m('.pf-memscope-mappings__bar-legend', [
            m('span.pf-memscope-mappings__bar-legend-item', [
              m(
                'span.pf-memscope-mappings__dot.pf-memscope-mappings__dot--locked',
              ),
              'mlocked',
            ]),
            m('span.pf-memscope-mappings__bar-legend-item', [
              m(
                'span.pf-memscope-mappings__dot.pf-memscope-mappings__dot--rss',
              ),
              'Resident',
            ]),
            m('span.pf-memscope-mappings__bar-legend-item', [
              m(
                'span.pf-memscope-mappings__dot.pf-memscope-mappings__dot--unloaded',
              ),
              'Mapped (not faulted)',
            ]),
          ]),
        }),
        m(
          Panel.Body,
          m(Stack, {spacing: 'medium'}, [
            m('.pf-memscope-mappings__controls', [
              m(
                RadioGroup,
                {
                  selectedValue: this.flat ? 'flat' : 'grouped',
                  onValueChange: (v: string) => {
                    this.flat = v === 'flat';
                  },
                },
                m(
                  RadioGroup.Button,
                  {value: 'grouped', icon: 'account_tree'},
                  'By type',
                ),
                m(
                  RadioGroup.Button,
                  {value: 'flat', icon: 'format_list_bulleted'},
                  'Flat',
                ),
              ),
              m(
                RadioGroup,
                {
                  selectedValue: this.filterMode,
                  onValueChange: (v: string) => {
                    if (
                      v === 'all' ||
                      v === 'file' ||
                      v === 'anon' ||
                      v === 'locked' ||
                      v === 'deleted'
                    ) {
                      this.filterMode = v;
                    }
                  },
                },
                m(RadioGroup.Button, {value: 'all'}, `All (${merged.length})`),
                m(
                  RadioGroup.Button,
                  {value: 'file'},
                  `Files (${fileRows.length})`,
                ),
                m(
                  RadioGroup.Button,
                  {value: 'anon'},
                  `Anon (${anonRows.length})`,
                ),
                m(
                  RadioGroup.Button,
                  {value: 'locked', icon: 'lock'},
                  `mlocked (${mlockedRows.length})`,
                ),
                deletedRows.length > 0 &&
                  m(
                    RadioGroup.Button,
                    {value: 'deleted'},
                    `Deleted (${deletedRows.length})`,
                  ),
              ),
              m('label.pf-memscope-mappings__sort', [
                'Sort:',
                m(
                  Select,
                  {
                    value: this.sortKey,
                    onchange: (e: Event) => {
                      const v = (e.target as HTMLSelectElement).value;
                      if (
                        v === 'rss' ||
                        v === 'locked' ||
                        v === 'pss' ||
                        v === 'privateDirty' ||
                        v === 'anonSwap' ||
                        v === 'size'
                      ) {
                        this.sortKey = v;
                      }
                    },
                  },
                  [
                    m('option', {value: 'rss'}, comparing ? '|Δ RSS|' : 'RSS'),
                    m(
                      'option',
                      {value: 'locked'},
                      comparing ? '|Δ mlocked|' : 'mlocked',
                    ),
                    m('option', {value: 'pss'}, comparing ? '|Δ PSS|' : 'PSS'),
                    m(
                      'option',
                      {value: 'privateDirty'},
                      comparing ? '|Δ Priv. dirty|' : 'Priv. dirty',
                    ),
                    m(
                      'option',
                      {value: 'anonSwap'},
                      comparing ? '|Δ Anon+Swap|' : 'Anon + Swap',
                    ),
                    m(
                      'option',
                      {value: 'size'},
                      comparing ? '|Δ Mapped|' : 'Mapped size',
                    ),
                  ],
                ),
              ]),
              m(TextInput, {
                className: 'pf-memscope-mappings__filter',
                leftIcon: 'search',
                placeholder: 'Filter by regex, e.g. \\.so$ or dalvik|scudo',
                value: pathFilter,
                onInput: (v: string) => {
                  onUrlFilterChange?.(v !== '' ? v : undefined);
                },
              }),
              m(Button, {
                icon: 'view_column',
                label: this.allCols ? 'Compact' : 'All cols',
                active: this.allCols,
                onclick: () => {
                  this.allCols = !this.allCols;
                },
              }),
              m(
                'span.pf-memscope-mappings__count',
                `${filtered.length.toLocaleString()} of ${merged.length.toLocaleString()}`,
              ),
            ]),
            m(Table, [
              m(
                'thead',
                m('tr', [
                  m('th', 'Mapping'),
                  m('th.pf-memscope-table__num', 'Mapped'),
                  m('th.pf-memscope-table__num', 'RSS'),
                  m('th', 'Residency / mlock'),
                  m('th.pf-memscope-table__num', 'mlocked'),
                  m('th.pf-memscope-table__num', 'PSS'),
                  m('th.pf-memscope-table__num', 'Priv. dirty'),
                  extraCols.map((c) => m('th.pf-memscope-table__num', c.label)),
                ]),
              ),
              m('tbody', tableBody),
            ]),
          ]),
        ),
      ),
    ];
  }
}
