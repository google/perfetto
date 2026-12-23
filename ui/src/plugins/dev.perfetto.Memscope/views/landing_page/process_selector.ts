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

import './process_selector.scss';
import m from 'mithril';
import {classNames} from '../../../../base/classnames';
import {MenuItem, PopupMenu} from '../../../../widgets/menu';
import {PopupPosition} from '../../../../widgets/popup';
import type {ProcMemStat, ProcWithMem} from './proc_mem_stats';
import {Selector} from './selector';

export interface ProcessSelectorAttrs {
  readonly procs: ProcWithMem;
  readonly selectedUpid?: number;
  readonly onUpidChange?: (upid: number) => void;
}

export class ProcessSelector implements m.ClassComponent<ProcessSelectorAttrs> {
  view({attrs}: m.CVnode<ProcessSelectorAttrs>): m.Children {
    const {procs, selectedUpid, onUpidChange} = attrs;
    const selectedProc =
      selectedUpid !== undefined
        ? procs.find((p) => p.upid === selectedUpid)
        : undefined;
    const selectable = isProcessSelectable(procs, selectedProc);
    if (!shouldShowProcessSelector(procs, selectedProc)) {
      return undefined;
    }

    const selectedName = selectedProc
      ? processDisplayName(selectedProc)
      : undefined;
    const isSelectedUnnamed =
      selectedProc !== undefined && !hasProcName(selectedProc);

    const valueContent: m.Children = [
      selectedProc !== undefined &&
        hasValidPid(selectedProc) &&
        m('span.pf-memscope-process-pid', `PID ${selectedProc.pid}`),
      m(
        'span.pf-memscope-process-trigger__name',
        {
          className: classNames(
            (selectedProc === undefined || isSelectedUnnamed) &&
              'pf-memscope-process-trigger__name--placeholder',
          ),
          title: selectedName,
        },
        selectedName ?? 'Select process',
      ),
    ];

    return m(
      Selector,
      selectable
        ? m(
            PopupMenu,
            {
              position: PopupPosition.BottomStart,
              className: 'pf-popup-menu pf-memscope-process-popup',
              trigger: m(
                Selector.Trigger,
                m(Selector.Label, 'Process'),
                m(
                  Selector.Value,
                  {rightIcon: 'keyboard_arrow_down'},
                  valueContent,
                ),
              ),
            },
            procs.map((p) => {
              const name = processDisplayName(p);
              const unnamed = !hasProcName(p);
              const sources = procSourcesSummary(p);
              return m(MenuItem, {
                key: p.upid,
                active: p.upid === selectedProc?.upid,
                label: m('.pf-memscope-process-menu-item', [
                  hasValidPid(p) &&
                    m('span.pf-memscope-process-pid', `PID ${p.pid}`),
                  m(
                    'span.pf-memscope-process-menu-item__name',
                    {
                      className: classNames(
                        unnamed &&
                          'pf-memscope-process-menu-item__name--unnamed',
                      ),
                      title: name,
                    },
                    name,
                  ),
                  sources !== undefined &&
                    m('span.pf-memscope-process-menu-item__sources', sources),
                ]),
                onclick: () => onUpidChange?.(p.upid),
              });
            }),
          )
        : [m(Selector.Label, 'Process'), m(Selector.Value, valueContent)],
    );
  }
}

const UNNAMED_PROCESS_LABEL = '<unnamed process>';
const UNKNOWN_PROCESS_LABEL = '<unknown process>';

function hasValidPid(p: ProcMemStat): boolean {
  return p.pid > 0;
}

function hasProcName(p: ProcMemStat): boolean {
  return p.procName !== undefined && p.procName !== '';
}

function hasProcessIdentity(p: ProcMemStat): boolean {
  return hasValidPid(p) || hasProcName(p);
}

function isProcessSelectable(
  procs: ProcWithMem,
  selectedProc: ProcMemStat | undefined,
): boolean {
  return procs.length > 1 || (procs.length > 0 && selectedProc === undefined);
}

export function shouldShowProcessSelector(
  procs: ProcWithMem,
  selectedProc: ProcMemStat | undefined,
): boolean {
  return (
    isProcessSelectable(procs, selectedProc) ||
    (selectedProc !== undefined && hasProcessIdentity(selectedProc))
  );
}

function processDisplayName(p: ProcMemStat): string {
  if (hasProcName(p)) return p.procName!;
  return hasValidPid(p) ? UNNAMED_PROCESS_LABEL : UNKNOWN_PROCESS_LABEL;
}

function procSourcesSummary(p: ProcMemStat): string | undefined {
  const parts: string[] = [];
  if (p.heapDumps > 0) parts.push(`${p.heapDumps} java_hprof`);
  if (p.nativeDumps > 0) parts.push(`${p.nativeDumps} heapprofd`);
  if (p.smapsSnapshots > 0) parts.push(`${p.smapsSnapshots} smaps`);
  return parts.length > 0 ? parts.join(', ') : undefined;
}
