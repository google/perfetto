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

import m from 'mithril';
import {download} from '../../base/download_utils';
import {Icons} from '../../base/semantic_icons';
import {Duration} from '../../base/time';
import {AppImpl} from '../../core/app_impl';
import {tarFileListToBlob} from '../../core/trace_stream';
import {Anchor} from '../../widgets/anchor';
import {Button, ButtonVariant} from '../../widgets/button';
import {Callout} from '../../widgets/callout';
import {Card} from '../../widgets/card';
import {Intent} from '../../widgets/common';
import {CopyToClipboardButton} from '../../widgets/copy_to_clipboard_button';
import {Icon} from '../../widgets/icon';
import {MenuItem, PopupMenu} from '../../widgets/menu';
import {closeModal, redrawModal, showModal} from '../../widgets/modal';
import {Spinner} from '../../widgets/spinner';
import {Inline, Stack, StackAuto} from '../../widgets/stack';
import {Tabs} from '../../widgets/tabs';
import {TextInput} from '../../widgets/text_input';
import {Tooltip} from '../../widgets/tooltip';
import {MultiTraceController, type OpenMode} from './multi_trace_controller';
import type {ClockName, TraceFile} from './multi_trace_types';
import {parseOffsetNs} from './multi_trace_types';
import type {AlignmentVerdict} from './trace_analyzer';
import {WasmTraceAnalyzer} from './trace_analyzer';

const MODAL_KEY = 'multi-trace-modal';

const DOCS_URL = 'https://perfetto.dev/docs/visualization/merging-traces';

const COMPARE_ISSUE_URL = 'https://github.com/google/perfetto/issues/2780';

type ModalTab = OpenMode | 'compare';

const TAB_LABELS: Readonly<Record<OpenMode, string>> = {
  merge: 'Combine same run',
  overlay: 'Overlay separate runs',
};

interface DescriptionAttrs {
  readonly text: string;
  readonly docsHref?: string;
}

const Description: m.Component<DescriptionAttrs> = {
  view({attrs}) {
    return m('.pf-multi-trace-modal__description', [
      attrs.text,
      attrs.docsHref !== undefined && [
        ' ',
        m(
          Anchor,
          {href: attrs.docsHref, target: '_blank', icon: Icons.ExternalLink},
          'Learn more',
        ),
      ],
    ]);
  },
};

const StatusPanel: m.Component = {
  view({children}) {
    return m('.pf-multi-trace-modal__status-panel', children);
  },
};

const Help: m.Component = {
  view({children}) {
    return m(
      Tooltip,
      {
        trigger: m(Icon, {
          className: 'pf-multi-trace-modal__help-icon',
          icon: Icons.Help,
        }),
      },
      children,
    );
  },
};

const Footer: m.Component = {
  view({children}) {
    return m(Inline, {className: 'pf-multi-trace-modal__footer'}, children);
  },
};

const ProcessingCallout: m.Component = {
  view({children}) {
    return m(Callout, {intent: Intent.None}, [
      m(Inline, {spacing: 'small'}, [m(Spinner), children]),
    ]);
  },
};

// =============================================================================
// Shell Component
// =============================================================================

interface MultiTraceModalAttrs {
  readonly initialFiles: readonly File[];
}

class MultiTraceModalShell implements m.ClassComponent<MultiTraceModalAttrs> {
  private controller = new MultiTraceController(new WasmTraceAnalyzer(), () =>
    redrawModal(),
  );
  private activeTab: ModalTab = 'merge';

  oncreate({attrs}: m.Vnode<MultiTraceModalAttrs>) {
    this.controller.addFiles(attrs.initialFiles);
  }

  private selectTab(tab: ModalTab) {
    this.activeTab = tab;
    if (tab !== 'compare') {
      this.controller.setMode(tab);
    }
  }

  view() {
    return m(Tabs, {
      className: 'pf-multi-trace-modal',
      variant: 'underline',
      activeTabKey: this.activeTab,
      onTabChange: (key) => {
        if (key === 'merge' || key === 'overlay' || key === 'compare') {
          this.selectTab(key);
        }
      },
      tabs: [
        {
          key: 'merge',
          title: TAB_LABELS.merge,
          content: this.renderMergeMode(),
        },
        {
          key: 'overlay',
          title: TAB_LABELS.overlay,
          content: this.renderOverlayMode(),
        },
        {
          key: 'compare',
          title: 'Compare',
          content: this.renderCompareMode(),
        },
      ],
    });
  }

  private renderMergeMode() {
    return m(Stack, [
      m(Description, {
        text:
          'Combine traces captured during the same run — such as a phone and ' +
          'a watch, or an app trace alongside a system trace — onto one ' +
          'shared timeline. To view unrelated traces separately, open them ' +
          'in separate browser tabs.',
        docsHref: DOCS_URL,
      }),
      m(MergeConfigurator, {controller: this.controller}),
      m(StatusPanel, this.renderMergeStatusPanel()),
      m(Footer, this.renderMergeActions()),
    ]);
  }

  private renderOverlayMode() {
    return m(Stack, [
      m(Description, {
        text:
          'Overlay independent runs of the same workload (such as before and ' +
          'after a code or toolchain change) on one timeline, shifted so ' +
          'they start together. For unrelated traces, open them in separate ' +
          'browser tabs.',
        docsHref: `${DOCS_URL}#overlaying`,
      }),
      m(OverlayConfigurator, {controller: this.controller}),
      m(StatusPanel, this.renderMergeStatusPanel()),
      m(Footer, this.renderMergeActions()),
    ]);
  }

  private renderCompareMode() {
    return m(Stack, [
      m(Description, {
        text:
          'Dedicated side-by-side comparison and diffing for performance ' +
          'regressions or improvements.',
      }),
      m(StatusPanel, [
        m(
          Callout,
          {
            intent: Intent.None,
            icon: Icons.Info,
          },
          m(Stack, {spacing: 'small'}, [
            m('div', [
              'Dedicated trace comparison is not yet supported. To view runs ' +
                'aligned from their start on one timeline today, use ' +
                `"${TAB_LABELS.overlay}". You can +1 `,
              m(
                Anchor,
                {
                  href: COMPARE_ISSUE_URL,
                  target: '_blank',
                },
                'this GitHub issue',
              ),
              ' to prioritize richer comparison features.',
            ]),
            this.renderSwitchModeButton('overlay'),
          ]),
        ),
      ]),
      m(Footer, [
        m(StackAuto),
        m(Button, {
          label: 'Open Traces',
          intent: Intent.Primary,
          variant: ButtonVariant.Filled,
          disabled: true,
        }),
      ]),
    ]);
  }

  private renderMergeStatusPanel() {
    const controller = this.controller;
    if (controller.isAnalyzing()) {
      return m(ProcessingCallout, 'Analyzing traces...');
    }
    switch (controller.getLoadingError()) {
      case 'NO_TRACES':
        return m(
          Callout,
          {icon: Icons.Info},
          'Add at least one trace to open.',
        );
      case 'DUPLICATE_NAMES':
        return m(Callout, {intent: Intent.Danger, icon: Icons.Error}, [
          'Two traces share the same file name. Remove or rename one.',
        ]);
      case 'TRACE_ERROR':
        return m(Callout, {intent: Intent.Danger, icon: Icons.Error}, [
          'Remove the traces that failed to load before opening.',
        ]);
      default:
        break;
    }
    // A config error (bad offset, or an offset that shares a machine with the
    // baseline) takes priority over the verdict, and blocks opening.
    const configError = controller.configError();
    if (configError !== undefined) {
      return m(
        Callout,
        {intent: Intent.Warning, icon: Icons.Warning},
        configError,
      );
    }
    // A verdict means a check finished; otherwise one is running or queued.
    const verdict = controller.alignmentVerdict;
    if (verdict !== undefined) {
      return this.renderVerdict(verdict);
    }
    return m(ProcessingCallout, ['Checking clock alignment...']);
  }

  private renderVerdict(verdict: AlignmentVerdict) {
    if (verdict.validationError !== undefined) {
      return m(
        Callout,
        {intent: Intent.Danger, icon: Icons.Error},
        `Manifest error: ${verdict.validationError}`,
      );
    }
    if (!verdict.ok) {
      const canSwitchToOverlay =
        this.controller.mode === 'merge' &&
        this.controller.overlayError() === undefined;
      return m(
        Callout,
        {intent: Intent.Warning, icon: Icons.Warning},
        m(Stack, {spacing: 'small'}, [
          m(
            'div',
            `${verdict.droppedEvents.toLocaleString()} events would be ` +
              'dropped: they cannot be placed on the shared timeline, either ' +
              'because their trace shares no clock with it or because an ' +
              'offset moves them before its start. Adjust the alignment, ' +
              `check the manifest${canSwitchToOverlay ? `, or switch to "${TAB_LABELS.overlay}" if these are separate runs` : ''}.`,
          ),
          canSwitchToOverlay && this.renderSwitchModeButton('overlay'),
        ]),
      );
    }
    const warning = this.controller.alignmentWarning();
    if (warning !== undefined) {
      return m(
        Callout,
        {intent: Intent.Warning, icon: Icons.Warning},
        m(Stack, {spacing: 'small'}, [
          m('div', warning.message),
          warning.suggestedMode !== undefined &&
            this.renderSwitchModeButton(warning.suggestedMode),
        ]),
      );
    }
    return m(Callout, {intent: Intent.Success, icon: 'check_circle'}, [
      this.controller.mode === 'overlay'
        ? 'Clocks can be aligned; all traces will start together.'
        : 'Clocks can be aligned on the shared timeline.',
    ]);
  }

  private renderSwitchModeButton(mode: OpenMode) {
    return m(
      Inline,
      m(Button, {
        label: `Switch to ${TAB_LABELS[mode]}`,
        variant: ButtonVariant.Outlined,
        compact: true,
        onclick: () => this.selectTab(mode),
      }),
    );
  }

  private renderMergeActions() {
    const disabled = this.controller.getLoadingError() !== undefined;
    // A config error (e.g. an offset sharing a machine with the baseline) is not
    // openable, but the manifest is still copyable/downloadable for debugging.
    const openBlocked = disabled || this.controller.configError() !== undefined;

    // Alignment runs automatically (debounced) and its result shows in the
    // status callout above; the footer is just the output actions.
    return [
      m(StackAuto),
      m(CopyToClipboardButton, {
        label: 'Copy manifest',
        textToCopy: () => this.controller.getManifestJson(),
        disabled,
      }),
      m(Button, {
        label: 'Download .tar',
        icon: Icons.Download,
        disabled,
        onclick: () => this.downloadTar(),
      }),
      m(Button, {
        label: 'Open Traces',
        intent: Intent.Primary,
        variant: ButtonVariant.Filled,
        disabled: openBlocked,
        onclick: () => this.openTraces(),
      }),
    ];
  }

  private openTraces() {
    if (this.controller.traces.length === 0) {
      return;
    }
    // MULTIPLE_FILES (rather than a one-shot STREAM) retains the file list on
    // the trace source, so the merged trace stays downloadable from the
    // timeline once loaded.
    AppImpl.instance.openTraceFromMultipleFiles(
      this.controller.getMergeFileList(),
    );
    closeModal(MODAL_KEY);
  }

  private async downloadTar() {
    const blob = await tarFileListToBlob(this.controller.getMergeFileList());
    await download({
      content: blob,
      fileName: 'merged-trace.tar',
      mimeType: 'application/x-tar',
    });
  }
}

// =============================================================================
// Merge Configurator (per-file rows)
// =============================================================================

interface MergeConfiguratorAttrs {
  readonly controller: MultiTraceController;
}

class MergeConfigurator implements m.ClassComponent<MergeConfiguratorAttrs> {
  // The trace uuid whose assigned machine is currently being renamed inline,
  // toggled by the per-row edit button. undefined => no rename in progress.
  private editingMachine?: string;

  view({attrs}: m.Vnode<MergeConfiguratorAttrs>) {
    const {controller} = attrs;
    return m(
      Stack,
      {className: 'pf-multi-trace-modal__list-panel', spacing: 'large'},
      [
        this.renderReference(controller),
        controller.traces.map((trace) =>
          this.renderTraceCard(trace, controller),
        ),
        renderAddTracesButton(controller),
      ],
    );
  }

  // The single reference everything aligns to: a clock when there are multiple
  // real clocks to choose between, otherwise the baseline trace (clockless
  // sets). Hidden when there is no meaningful choice.
  private renderReference(controller: MultiTraceController) {
    const clocks = controller.availableTraceTimeOptions();
    if (clocks.length > 0) {
      return this.renderReferenceRow(
        renderDropdown(
          controller.traceTime.clock ?? 'auto',
          [
            {value: 'auto', label: 'Automatic (recommended)'},
            ...clocks.map((c) => ({value: c, label: c})),
          ],
          (value) =>
            controller.setTraceTimeClock(
              value === 'auto' ? undefined : (value as ClockName),
            ),
        ),
        'The clock the merged traces share. Automatic lets Perfetto choose; ' +
          'picking one projects every trace onto that clock.',
      );
    }
    const reference = controller.referenceTraceUuid();
    if (reference !== undefined) {
      return this.renderReferenceRow(
        renderDropdown(
          reference,
          controller.traces.map((t) => ({value: t.uuid, label: t.file.name})),
          (uuid) => controller.setAnchor(uuid),
        ),
        'The baseline trace, kept at its own timestamps. Every other trace is ' +
          'positioned relative to it.',
      );
    }
    return undefined;
  }

  private renderReferenceRow(control: m.Children, help: string) {
    return m(Inline, {spacing: 'small'}, [
      m('strong', 'Align to:'),
      control,
      m(Help, help),
    ]);
  }

  private renderTraceCard(trace: TraceFile, controller: MultiTraceController) {
    return m(Card, {key: trace.uuid}, [
      renderTraceCardHeader(trace, controller),
      this.renderConfigControls(trace, controller),
    ]);
  }

  // Per-file controls, shown only where they'd change the merge.
  private renderConfigControls(
    trace: TraceFile,
    controller: MultiTraceController,
  ) {
    if (trace.status === 'error') {
      return m('.pf-multi-trace-modal__config', [
        m(Callout, {intent: Intent.Danger, icon: Icons.Error}, trace.error),
      ]);
    }
    if (trace.status !== 'analyzed') {
      return undefined;
    }
    const a = trace.analysis;
    const isMultiMachine = a.singleMachine === false;
    const children: m.Children[] = [];

    // Clock alignment first. Multi-machine and multi-clock files carry their own
    // snapshots and align automatically; only single-machine single-clock files
    // take a manual placement.
    if (a.singleClock === false || isMultiMachine) {
      children.push(
        m(
          '.pf-multi-trace-modal__note',
          'Carries its own clock snapshots, aligned automatically.',
        ),
      );
    } else if (controller.traces.length >= 2) {
      if (controller.referenceTraceUuid() === trace.uuid) {
        children.push(
          m('.pf-multi-trace-modal__note', 'Baseline. Others align to this.'),
        );
      } else {
        children.push(this.renderAlignControl(trace, controller));
      }
    }

    // Machine identity, independent of clock alignment. A single-machine file's
    // assignment only matters when merging >=2 traces (it tells them apart); a
    // multi-machine trace always offers the per-id remap.
    if (isMultiMachine) {
      children.push(this.renderMachineRemap(trace, controller));
    } else if (controller.traces.length >= 2) {
      children.push(this.renderMachineControl(trace, controller));
    }

    if (children.length === 0) {
      return undefined;
    }
    return m(
      Stack,
      {className: 'pf-multi-trace-modal__config', spacing: 'small'},
      children,
    );
  }

  // Picks which machine this file belongs to from the shared registry; the
  // selection serializes to files[].machine.name. Host is the default; "Add
  // machine..." creates one (available to every file) and the inline box names
  // it. Renaming here renames the registry entry for every file using it.
  private renderMachineControl(
    trace: TraceFile,
    controller: MultiTraceController,
  ) {
    const config = controller.getConfig(trace.uuid);
    const selectedId = config.machineId;
    const machines = controller.machines;
    const options = [
      {value: 'default', label: 'Default'},
      ...machines.map((mm) => ({
        value: `m:${mm.id}`,
        label: mm.name.trim().length > 0 ? mm.name : '(unnamed)',
      })),
      {value: 'add', label: '+ Add machine...'},
    ];
    const onSelect = (value: string) => {
      if (value === 'default') {
        controller.updateConfig(trace.uuid, {machineId: undefined});
      } else if (value === 'add') {
        controller.updateConfig(trace.uuid, {
          machineId: controller.addMachine(),
        });
        // Jump straight into naming the machine just created.
        this.editingMachine = trace.uuid;
      } else {
        controller.updateConfig(trace.uuid, {
          machineId: Number(value.slice(2)),
        });
      }
    };

    const help = m(
      Help,
      'A machine is one device or host: a phone, a server, a VM. Keep ' +
        '"Default" to merge this trace onto the shared timeline, or assign ' +
        "it to its own machine so the merged trace keeps each device's CPUs, " +
        'processes and threads grouped separately. Add a machine once and ' +
        'pick it for several files to place them all on the same machine.',
    );

    // While renaming, the picker is replaced by an inline name field. The edit
    // is an explicit action (the pencil button below), so the field is not a
    // permanent box morphing next to the picker.
    if (selectedId !== undefined && this.editingMachine === trace.uuid) {
      return m(Inline, {spacing: 'small'}, [
        m('strong', 'Machine:'),
        m(TextInput, {
          autofocus: true,
          placeholder: 'machine name',
          value: machines.find((mm) => mm.id === selectedId)?.name ?? '',
          // Select the prefilled default name so typing replaces it.
          onfocus: (e: FocusEvent) => {
            if (e.target instanceof HTMLInputElement) {
              e.target.select();
            }
          },
          onInput: (value: string) =>
            controller.renameMachine(selectedId, value),
          // Enter or blur finishes the edit.
          onChange: () => {
            this.editingMachine = undefined;
          },
        }),
        m(Button, {
          icon: Icons.Check,
          onclick: () => {
            this.editingMachine = undefined;
          },
        }),
        help,
      ]);
    }

    return m(Inline, {spacing: 'small'}, [
      m('strong', 'Machine:'),
      renderDropdown(
        selectedId !== undefined ? `m:${selectedId}` : 'default',
        options,
        onSelect,
      ),
      // Rename the selected machine (a real machine, not the default).
      selectedId !== undefined &&
        m(Button, {
          icon: Icons.Edit,
          onclick: () => {
            this.editingMachine = trace.uuid;
          },
        }),
      help,
    ]);
  }

  // Name each embedded machine_id of a multi-machine proto. Names are emitted
  // as files[].machines[] only once all are filled (see serializer).
  private renderMachineRemap(
    trace: TraceFile,
    controller: MultiTraceController,
  ) {
    const machines = controller.getConfig(trace.uuid).machines ?? [];
    return m(Stack, {spacing: 'small'}, [
      m(Inline, {spacing: 'small'}, [
        m('strong', `Machines (${machines.length}):`),
        m(
          Help,
          'A machine is one device or host (a phone, a server, a VM). This ' +
            'trace was itself recorded across several of them, each tagged ' +
            'with only a numeric id. Give every id a readable name to label ' +
            'it in the merged trace. The names take effect only once all ids ' +
            'are named.',
        ),
      ]),
      machines.map((mm) =>
        m(Inline, {spacing: 'small', key: mm.id}, [
          m('span', `id ${mm.id} →`),
          m(TextInput, {
            placeholder: 'machine name',
            value: mm.name,
            onInput: (v: string) => {
              const next = machines.map((x) =>
                x.id === mm.id ? {id: x.id, name: v} : x,
              );
              controller.updateConfig(trace.uuid, {machines: next});
            },
          }),
        ]),
      ),
    ]);
  }

  // One sentence on a single line: "Align: [automatically] " or
  // "Align: [by a fixed offset] [N] ns from [file] clock [name]".
  private renderAlignControl(
    trace: TraceFile,
    controller: MultiTraceController,
  ) {
    const config = controller.getConfig(trace.uuid);
    return m(Inline, {spacing: 'small', wrap: true}, [
      m('strong', 'Align:'),
      renderDropdown(
        config.alignMode,
        [
          {value: 'auto', label: 'automatically'},
          {value: 'start', label: 'by start time'},
          {value: 'manual', label: 'by a fixed offset'},
        ],
        (value) =>
          controller.updateConfig(trace.uuid, {
            alignMode: value === 'manual' || value === 'start' ? value : 'auto',
          }),
      ),
      config.alignMode === 'manual' &&
        this.manualFieldChildren(trace, controller),
      config.alignMode === 'start' &&
        this.startFieldChildren(trace, controller),
      m(Help, [
        'Where this trace sits on the shared timeline. Automatically lines ' +
          'it up using its own clocks. By start time moves it so its first ' +
          'event lines up with the first event of the baseline trace. By a ' +
          'fixed offset moves it by a set number of nanoseconds relative to ' +
          'the baseline trace; a positive value moves it later.',
      ]),
    ]);
  }

  // The manual-offset inputs, as inline tokens of the Align sentence: a free-
  // text offset (so a partial "-" survives) relative to the baseline trace.
  // Invalid text is flagged rather than silently dropped.
  private manualFieldChildren(
    trace: TraceFile,
    controller: MultiTraceController,
  ): m.Children[] {
    const uuid = trace.uuid;
    const offsetText = controller.getConfig(uuid).offsetText ?? '';
    const offsetInvalid =
      offsetText.trim().length > 0 && parseOffsetNs(offsetText) === undefined;
    const baseline = controller.baselineName(uuid);
    return [
      m(TextInput, {
        className: offsetInvalid
          ? 'pf-multi-trace-modal__offset--invalid'
          : undefined,
        placeholder: 'offset',
        value: offsetText,
        onInput: (v: string) => controller.updateConfig(uuid, {offsetText: v}),
      }),
      m('span', 'ns'),
      offsetInvalid && m('span.pf-multi-trace-modal__hint', '(whole number)'),
      baseline !== undefined &&
        m('span.pf-multi-trace-modal__note', `from ${baseline}`),
    ];
  }

  private startFieldChildren(
    trace: TraceFile,
    controller: MultiTraceController,
  ): m.Children[] {
    const baseline = controller.baselineName(trace.uuid);
    if (baseline === undefined) {
      return [];
    }
    const offset = controller.startOffsetNs(trace.uuid);
    return [
      m('span.pf-multi-trace-modal__note', `of ${baseline}`),
      offset !== undefined &&
        m(
          'span.pf-multi-trace-modal__note',
          `(shifted ${offset < 0n ? 'earlier' : 'later'} by ` +
            `${Duration.humanise(offset < 0n ? -offset : offset)})`,
        ),
    ];
  }
}

// =============================================================================
// Overlay Configurator
// =============================================================================

class OverlayConfigurator implements m.ClassComponent<MergeConfiguratorAttrs> {
  view({attrs}: m.Vnode<MergeConfiguratorAttrs>) {
    const {controller} = attrs;
    const baseline = controller.overlayBaselineUuid();
    return m(
      Stack,
      {className: 'pf-multi-trace-modal__list-panel', spacing: 'large'},
      [
        controller.traces.length >= 2 &&
          baseline !== undefined &&
          m(Inline, {spacing: 'small'}, [
            m('strong', 'Baseline:'),
            renderDropdown(
              baseline,
              controller.traces.map((t) => ({
                value: t.uuid,
                label: t.file.name,
              })),
              (uuid) => controller.setOverlayBaseline(uuid),
            ),
            m(
              Help,
              'The trace kept at its own timestamps. Every other trace is ' +
                'shifted to start at the same time.',
            ),
          ]),
        controller.traces.map((trace) =>
          m(Card, {key: trace.uuid}, [
            renderTraceCardHeader(trace, controller),
            this.renderShift(trace, controller, trace.uuid === baseline),
          ]),
        ),
        renderAddTracesButton(controller),
      ],
    );
  }

  private renderShift(
    trace: TraceFile,
    controller: MultiTraceController,
    isBaseline: boolean,
  ) {
    if (trace.status === 'error') {
      return m('.pf-multi-trace-modal__config', [
        m(Callout, {intent: Intent.Danger, icon: Icons.Error}, trace.error),
      ]);
    }
    if (trace.status !== 'analyzed' || controller.traces.length < 2) {
      return undefined;
    }
    if (isBaseline) {
      return m('.pf-multi-trace-modal__note', 'Baseline.');
    }
    const offset = controller.startOffsetNs(trace.uuid);
    if (offset === undefined) {
      return undefined;
    }
    const text =
      offset === 0n
        ? 'Starts together with the baseline.'
        : `Shifted ${offset < 0n ? 'earlier' : 'later'} by ` +
          `${Duration.humanise(offset < 0n ? -offset : offset)} to start ` +
          'with the baseline.';
    return m('.pf-multi-trace-modal__note', text);
  }
}

// =============================================================================
// Trace card pieces shared by both modes
// =============================================================================

// Themed dropdown, in place of a native <select>.
function renderDropdown(
  value: string,
  options: ReadonlyArray<{value: string; label: string}>,
  onSelect: (value: string) => void,
) {
  const current = options.find((o) => o.value === value);
  return m(
    PopupMenu,
    {
      trigger: m(Button, {
        label: current?.label ?? value,
        rightIcon: Icons.ContextMenu,
      }),
    },
    options.map((o) =>
      m(MenuItem, {
        label: o.label,
        rightIcon: o.value === value ? Icons.Check : undefined,
        onclick: () => onSelect(o.value),
      }),
    ),
  );
}

function renderAddTracesButton(controller: MultiTraceController) {
  return m(
    'button.pf-multi-trace-modal__add-card',
    {onclick: () => addTraces(controller)},
    m(Icon, {icon: Icons.Add}),
    'Add more traces',
  );
}

function renderTraceCardHeader(
  trace: TraceFile,
  controller: MultiTraceController,
) {
  return m(Inline, [
    renderTraceInfo(trace),
    m(StackAuto),
    renderCardActions(trace, controller),
  ]);
}

function renderTraceInfo(trace: TraceFile) {
  return m(Stack, {spacing: 'large'}, [
    m('.pf-multi-trace-modal__name', trace.file.name),
    m(Inline, {className: 'pf-multi-trace-modal__meta', spacing: 'large'}, [
      m(Inline, {className: 'pf-multi-trace-modal__size'}, [
        m('strong', 'Size:'),
        m('span', `${(trace.file.size / (1024 * 1024)).toFixed(1)} MB`),
      ]),
      trace.status === 'analyzed' &&
        m(Inline, {className: 'pf-multi-trace-modal__format'}, [
          m('strong', 'Format:'),
          m('span', trace.analysis.format),
        ]),
      renderTraceStatus(trace),
    ]),
  ]);
}

function renderCardActions(trace: TraceFile, controller: MultiTraceController) {
  return m(Button, {
    icon: Icons.Delete,
    onclick: () => controller.removeTrace(trace.uuid),
    disabled: controller.isAnalyzing(),
  });
}

function renderTraceStatus(trace: TraceFile) {
  const statusInfo = getStatusInfo(trace);
  const progressText =
    trace.status === 'analyzing'
      ? ` (${(trace.progress * 100).toFixed(0)}%)`
      : '';
  return m(
    Inline,
    {className: 'pf-multi-trace-modal__status-wrapper', spacing: 'small'},
    [
      trace.status === 'analyzing' && m(Spinner),
      m(
        '.pf-multi-trace-modal__status' + statusInfo.class,
        `${statusInfo.text}${progressText}`,
      ),
    ],
  );
}

// =============================================================================
// Public API & Helpers
// =============================================================================

export function showMultiTraceModal(initialFiles: ReadonlyArray<File>) {
  showModal({
    title: 'Open Multiple Traces',
    icon: 'library_books',
    key: MODAL_KEY,
    className: 'pf-multi-trace-modal-override',
    content: () => m(MultiTraceModalShell, {initialFiles}),
  });
}

function addTraces(controller: MultiTraceController) {
  const input = document.createElement('input');
  input.type = 'file';
  input.multiple = true;
  input.addEventListener('change', () => {
    if (input.files) {
      controller.addFiles([...input.files]);
    }
  });
  input.click();
}

function getStatusInfo(trace: TraceFile) {
  switch (trace.status) {
    case 'analyzed':
      return {
        class: '.pf-multi-trace-modal__status--analyzed',
        text: 'Analyzed',
      };
    case 'analyzing':
      return {
        class: '.pf-multi-trace-modal__status--analyzing',
        text: 'Analyzing...',
      };
    case 'not-analyzed':
      return {
        class: '',
        text: 'Not analyzed',
      };
    case 'error':
      return {
        class: '.pf-multi-trace-modal__status--error',
        text: 'Error',
      };
    default:
      return {
        class: '',
        text: 'Unknown',
      };
  }
}
