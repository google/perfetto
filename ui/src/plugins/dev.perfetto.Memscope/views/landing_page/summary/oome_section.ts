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

import './oome_section.scss';
import m from 'mithril';
import {AsyncMemo} from '../../../../../base/async_memo';
import {classNames} from '../../../../../base/classnames';
import {Icons} from '../../../../../base/semantic_icons';
import type {Trace} from '../../../../../public/trace';
import type {Engine} from '../../../../../trace_processor/engine';
import {
  LONG_NULL,
  NUM,
  NUM_NULL,
  STR,
  STR_NULL,
} from '../../../../../trace_processor/query_result';
import {Anchor} from '../../../../../widgets/anchor';
import {Callout} from '../../../../../widgets/callout';
import {Intent} from '../../../../../widgets/common';
import {CopyToClipboardButton} from '../../../../../widgets/copy_to_clipboard_button';
import {Icon} from '../../../../../widgets/icon';
import {Stack} from '../../../../../widgets/stack';
import {OOME_DETAILS_TITLE} from '../../../../dev.perfetto.HeapProfile/oome_callstack_common';
import {BillboardStrip} from '../../../components/billboard';
import {Inset} from '../../../components/inset';
import {Panel} from '../../../components/panel';
import type {HeapDump} from '../../../heap_dump_explorer/types';
import {formatBytes, statCard} from '../mem_format';
import {memoryOverviewHref} from '../memory_overview_route';
import type {SnapshotSelection} from '../snapshot_clusters';

const DEFAULT_VISIBLE_FRAMES = 10;

const SYSTEM_FRAME_RE =
  /^(?:android|com\.android\.(?:internal|server)|java|javax|dalvik|libcore|sun|jdk)\./;

const UNIT_MULTIPLIER: Record<string, number> = {
  B: 1,
  KB: 1024,
  KiB: 1024,
  MB: 1024 ** 2,
  MiB: 1024 ** 2,
  GB: 1024 ** 3,
  GiB: 1024 ** 3,
};

const OOME_SIZE_RE =
  /\b(?:(target footprint|growth limit)\s+(\d+)|(\d+)\s+free\s+bytes|(\d+)\s+bytes?|(\d+(?:\.\d+)?)\s*(GiB|MiB|KiB|GB|MB|KB|B))\b/gi;

// Formats raw byte counts and KB/MB/GB sizes inside ART's OOME message
// (e.g. "16777232 byte", "4194304 free bytes", "1024KB", "target footprint
// 268435456", "growth limit 268435456") using Memscope's standard MiB formatter.
function formatOomeErrorMsg(msg: string): string {
  return msg.replace(
    OOME_SIZE_RE,
    (
      match,
      labeledPrefix?: string,
      labeledBytes?: string,
      freeBytes?: string,
      plainBytes?: string,
      scaledNum?: string,
      scaledUnit?: string,
    ) => {
      if (labeledPrefix !== undefined && labeledBytes !== undefined) {
        return `${labeledPrefix} ${formatBytes(Number(labeledBytes))}`;
      }
      if (freeBytes !== undefined) {
        return `${formatBytes(Number(freeBytes))} free`;
      }
      if (plainBytes !== undefined) {
        return formatBytes(Number(plainBytes));
      }
      if (scaledNum !== undefined && scaledUnit !== undefined) {
        const mult = UNIT_MULTIPLIER[scaledUnit];
        if (mult !== undefined) {
          return formatBytes(Number(scaledNum) * mult);
        }
      }
      return match;
    },
  );
}

interface OomeCallstackFrame {
  readonly name: string;
  readonly sourceFile?: string;
  readonly lineNumber?: number;
}

interface OomeSectionData {
  readonly allocationSizeBytes?: number;
  readonly totalBytesFree?: number;
  readonly freeBytesUntilOom?: number;
  readonly errorMsg?: string;
  readonly frames: readonly OomeCallstackFrame[];
}

async function loadOomeSectionData(
  engine: Engine,
  upid: number,
): Promise<OomeSectionData | undefined> {
  const detailsRes = await engine.query(`
    INCLUDE PERFETTO MODULE android.memory.heap_graph.oome;
    SELECT
      g.id AS heapGraphId,
      o.allocation_size_bytes AS allocationSizeBytes,
      o.total_bytes_free AS totalBytesFree,
      o.free_bytes_until_oom AS freeBytesUntilOom,
      o.error_msg AS errorMsg
    FROM heap_graph g
    LEFT JOIN android_heap_graph_java_oome_details o ON o.heap_graph_id = g.id
    WHERE g.upid = ${upid} AND g.dump_reason = 'OOME'
    ORDER BY g.ts DESC
    LIMIT 1
  `);
  if (detailsRes.numRows() === 0) {
    return undefined;
  }

  const row = detailsRes.firstRow({
    heapGraphId: NUM,
    allocationSizeBytes: LONG_NULL,
    totalBytesFree: LONG_NULL,
    freeBytesUntilOom: LONG_NULL,
    errorMsg: STR_NULL,
  });

  const framesRes = await engine.query(`
    WITH RECURSIVE callstack AS (
      SELECT c.id, c.parent_id, c.depth, c.frame_id
      FROM stack_profile_callsite c
      WHERE c.id = (
        SELECT hc.callsite_id
        FROM heap_graph_thread_callsite hc
        WHERE hc.heap_graph_id = ${row.heapGraphId}
          AND hc.callsite_id IS NOT NULL
        LIMIT 1
      )

      UNION ALL

      SELECT c.id, c.parent_id, c.depth, c.frame_id
      FROM stack_profile_callsite c
      JOIN callstack ON c.id = callstack.parent_id
    )
    SELECT
      coalesce(f.deobfuscated_name, f.name) AS name,
      s.source_file AS sourceFile,
      s.line_number AS lineNumber
    FROM callstack cs
    JOIN stack_profile_frame f ON cs.frame_id = f.id
    LEFT JOIN stack_profile_symbol s ON f.symbol_set_id = s.symbol_set_id
    ORDER BY cs.depth DESC
  `);

  const frames: OomeCallstackFrame[] = [];
  for (
    const it = framesRes.iter({
      name: STR,
      sourceFile: STR_NULL,
      lineNumber: NUM_NULL,
    });
    it.valid();
    it.next()
  ) {
    frames.push({
      name: it.name,
      sourceFile: it.sourceFile ?? undefined,
      lineNumber:
        it.lineNumber !== null && it.lineNumber >= 0
          ? it.lineNumber
          : undefined,
    });
  }

  return {
    allocationSizeBytes:
      row.allocationSizeBytes !== null
        ? Number(row.allocationSizeBytes)
        : undefined,
    totalBytesFree:
      row.totalBytesFree !== null ? Number(row.totalBytesFree) : undefined,
    freeBytesUntilOom:
      row.freeBytesUntilOom !== null
        ? Number(row.freeBytesUntilOom)
        : undefined,
    errorMsg: row.errorMsg ?? undefined,
    frames,
  };
}

function formatLocation(frame: OomeCallstackFrame): string | undefined {
  if (frame.sourceFile === undefined) return undefined;
  return frame.lineNumber !== undefined
    ? `${frame.sourceFile}:${frame.lineNumber}`
    : frame.sourceFile;
}

function formatStacktraceForCopy(data: OomeSectionData): string {
  const lines: string[] = [];
  if (data.errorMsg !== undefined) {
    lines.push(`java.lang.OutOfMemoryError: ${data.errorMsg}`);
  }
  for (const frame of data.frames) {
    const loc = formatLocation(frame);
    lines.push(
      loc !== undefined ? `\tat ${frame.name}(${loc})` : `\tat ${frame.name}`,
    );
  }
  return lines.join('\n');
}

function renderFrameName(name: string): m.Children {
  const lastDot = name.lastIndexOf('.');
  if (lastDot <= 0 || lastDot === name.length - 1) {
    return name;
  }
  return [
    m('span.pf-memscope-oome__owner', name.slice(0, lastDot + 1)),
    name.slice(lastDot + 1),
  ];
}

export interface OomeSectionAttrs {
  readonly trace: Trace;
  readonly upid: number;
  readonly snapSelection: SnapshotSelection;
  readonly activeDump: HeapDump;
}

export class OomeSection implements m.ClassComponent<OomeSectionAttrs> {
  private readonly slot = new AsyncMemo<OomeSectionData | undefined>();
  private expanded = false;

  onremove() {
    this.slot.dispose();
  }

  view({attrs}: m.Vnode<OomeSectionAttrs>): m.Children {
    const {trace, upid, snapSelection, activeDump} = attrs;
    const oome = this.slot.use({
      key: {
        traceId: trace.traceInfo.uuid,
        upid: activeDump.upid,
      },
      compute: () => loadOomeSectionData(trace.engine, activeDump.upid),
    }).data;

    if (oome === undefined) {
      return null;
    }

    const {
      allocationSizeBytes,
      totalBytesFree,
      freeBytesUntilOom,
      errorMsg,
      frames,
    } = oome;

    const hasBillboards =
      allocationSizeBytes !== undefined ||
      freeBytesUntilOom !== undefined ||
      totalBytesFree !== undefined;
    if (!hasBillboards && errorMsg === undefined && frames.length === 0) {
      return null;
    }

    const shortfall =
      allocationSizeBytes !== undefined &&
      freeBytesUntilOom !== undefined &&
      allocationSizeBytes > freeBytesUntilOom
        ? allocationSizeBytes - freeBytesUntilOom
        : undefined;

    const visibleFrames =
      this.expanded || frames.length <= DEFAULT_VISIBLE_FRAMES
        ? frames
        : frames.slice(0, DEFAULT_VISIBLE_FRAMES);

    return m(
      Panel,
      m(Panel.Header, {
        title: m('.pf-memscope-oome__title', [
          m(Icon, {icon: 'error', className: 'pf-memscope-oome__title-icon'}),
          OOME_DETAILS_TITLE,
        ]),
        controls:
          frames.length > 0
            ? m(
                Anchor,
                {
                  href: memoryOverviewHref.javaView(
                    upid,
                    snapSelection,
                    'callstack',
                  ),
                  icon: Icons.UpdateSelection,
                },
                'View OOM Callstack',
              )
            : undefined,
      }),
      m(
        Panel.Body,
        m(Stack, {spacing: 'large'}, [
          errorMsg !== undefined &&
            m(
              Callout,
              {intent: Intent.Danger, icon: 'error'},
              m(
                'span.pf-memscope-oome__message',
                {title: errorMsg},
                formatOomeErrorMsg(errorMsg),
              ),
            ),
          hasBillboards &&
            m(BillboardStrip, [
              allocationSizeBytes !== undefined &&
                statCard([
                  {
                    label: 'Failed allocation',
                    value: formatBytes(allocationSizeBytes),
                    sub:
                      shortfall !== undefined
                        ? `exceeded limit by ${formatBytes(shortfall)}`
                        : 'requested allocation size',
                  },
                ]),
              freeBytesUntilOom !== undefined &&
                statCard([
                  {
                    label: 'Free until OOM',
                    value: formatBytes(freeBytesUntilOom),
                    sub: 'headroom before max heap limit',
                  },
                ]),
              totalBytesFree !== undefined &&
                statCard([
                  {
                    label: 'Free before growth',
                    value: formatBytes(totalBytesFree),
                    sub: 'free in current heap footprint',
                  },
                ]),
            ]),
          frames.length > 0 &&
            m(Inset, {className: 'pf-memscope-oome__stack-box'}, [
              m('.pf-memscope-oome__stack-header', [
                m('.pf-memscope-oome__stack-heading', [
                  m(
                    'span.pf-memscope-oome__stack-label',
                    'Allocation callstack',
                  ),
                  m(
                    'span.pf-memscope-oome__stack-count',
                    `${frames.length} ${frames.length === 1 ? 'frame' : 'frames'}`,
                  ),
                ]),
                m(CopyToClipboardButton, {
                  label: 'Copy',
                  compact: true,
                  textToCopy: () => formatStacktraceForCopy(oome),
                }),
              ]),
              m(
                'ol.pf-memscope-oome__frames',
                visibleFrames.map((frame, i) => {
                  const isTop = i === 0;
                  const isSystem = !isTop && SYSTEM_FRAME_RE.test(frame.name);
                  const loc = formatLocation(frame);
                  return m(
                    'li.pf-memscope-oome__frame',
                    {
                      key: `${i}:${frame.name}`,
                      className: classNames(
                        isTop && 'pf-memscope-oome__frame--top',
                        isSystem && 'pf-memscope-oome__frame--system',
                      ),
                    },
                    [
                      m('span.pf-memscope-oome__idx', String(i)),
                      m('span.pf-memscope-oome__body', [
                        renderFrameName(frame.name),
                        loc !== undefined &&
                          m('span.pf-memscope-oome__loc', `(${loc})`),
                      ]),
                    ],
                  );
                }),
              ),
              frames.length > DEFAULT_VISIBLE_FRAMES &&
                m(
                  'a.pf-memscope-show-more.pf-memscope-oome__toggle',
                  {
                    href: '#',
                    onclick: (e: Event) => {
                      e.preventDefault();
                      this.expanded = !this.expanded;
                    },
                  },
                  this.expanded
                    ? 'Show fewer frames'
                    : `Show all ${frames.length} frames`,
                ),
            ]),
        ]),
      ),
    );
  }
}
