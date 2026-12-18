// Copyright (C) 2019 The Android Open Source Project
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
import type {ErrorDetails} from '../base/logging';
import {GcsUploader} from '../base/gcs_uploader';
import {raf} from '../core/raf_scheduler';
import {VITE_RELOAD_CANCEL_MSG} from '../core/vite_live_reload';
import {VERSION} from '../virtual/version';
import {getCurrentModalKey, showModal} from '../widgets/modal';
import {AppImpl} from '../core/app_impl';
import {Router} from '../core/router';
import {Button, ButtonVariant} from '../widgets/button';
import {Intent} from '../widgets/common';
import {Checkbox} from '../widgets/checkbox';
import {Anchor} from '../widgets/anchor';
import {Callout} from '../widgets/callout';
import {CodeSnippet} from '../widgets/code_snippet';
import {Icons} from '../base/semantic_icons';
import {mapStackTraceWithMinifiedSourceMap} from '../base/source_map_utils';
import {DISCORD_URL} from '../public/utils';
import {getLoopbackPermission} from '../base/loopback_permission';

const MODAL_KEY = 'crash_modal';

// Never show more than one dialog per 10s.
const MIN_REPORT_PERIOD_MS = 10000;
let timeLastReport = 0;

export function maybeShowErrorDialog(err: ErrorDetails) {
  const now = performance.now();

  // Sentinel thrown by live_reload.ts to cancel Vite's automatic page reload
  // in favour of our debounced confirm prompt. Not a real error.
  if (err.message.includes(VITE_RELOAD_CANCEL_MSG)) return;

  // Here we rely on the exception message from onCannotGrowMemory function
  if (
    err.message.includes('Cannot enlarge memory') ||
    err.stack.some((entry) => entry.name.includes('base::AlignedAlloc')) ||
    err.stack.some((entry) => entry.name.includes('OutOfMemoryHandler')) ||
    err.stack.some((entry) => entry.name.includes('_emscripten_resize_heap')) ||
    err.stack.some((entry) => entry.name.includes('sbrk')) ||
    /^out of memory$/m.exec(err.message)
  ) {
    showOutOfMemoryDialog();
    // Refresh timeLastReport to prevent a different error showing a dialog
    timeLastReport = now;
    return;
  }

  if (err.message.includes('Unable to claim interface')) {
    showWebUSBError();
    timeLastReport = now;
    return;
  }

  if (err.message.includes('ABT: Got no attachments from extension')) {
    showABTError();
    timeLastReport = now;
    return;
  }

  if (
    err.message.includes('A transfer error has occurred') ||
    err.message.includes('The device was disconnected') ||
    err.message.includes('The transfer was cancelled')
  ) {
    showConnectionLostError();
    timeLastReport = now;
    return;
  }

  if (err.message.includes('(ERR:fmt)')) {
    showUnknownFileError();
    return;
  }

  if (err.message.includes('(ERR:dup_machine_traces)')) {
    showDuplicateMachineTracesError();
    return;
  }

  // A trace_processor parse failure. "(ERR:tp-corrupt)" means it determined the
  // trace is genuinely corrupt/truncated; a bare "(ERR:tp-parse)" is a generic
  // failure to parse. Check the more specific corrupt marker first.
  if (err.message.includes('(ERR:tp-corrupt)')) {
    showTraceParseError('corrupt', err.message);
    return;
  }

  if (err.message.includes('(ERR:tp-parse)')) {
    showTraceParseError('parse', err.message);
    return;
  }

  if (err.message.includes('(ERR:trace_fetch)')) {
    showTraceFetchError(err.message);
    return;
  }

  if (err.message.includes('(ERR:rpc_seq)')) {
    showRpcSequencingError();
    return;
  }

  if (err.message.includes('(ERR:ws)')) {
    showWebsocketConnectionIssue(err.message);
    return;
  }

  // This is only for older version of the UI and for ease of tracking across
  // cherry-picks. Newer versions don't have this exception anymore.
  if (err.message.includes('State hash does not match')) {
    showNewerStateError();
    return;
  }

  if (timeLastReport > 0 && now - timeLastReport <= MIN_REPORT_PERIOD_MS) {
    console.log('Suppressing crash dialog, last error notified too soon.');
    return;
  }
  timeLastReport = now;

  // If we are already showing a crash dialog, don't overwrite it with a newer
  // crash. Usually the first crash matters, the rest avalanching effects.
  if (getCurrentModalKey() === MODAL_KEY) {
    return;
  }

  err.stack = mapStackTraceWithMinifiedSourceMap(err.stack);

  showModal({
    key: MODAL_KEY,
    title: 'Oops, something went wrong. Please file a bug.',
    content: () => m(ErrorDialogComponent, err),
  });
}

class ErrorDialogComponent implements m.ClassComponent<ErrorDetails> {
  private traceState:
    'NOT_AVAILABLE' | 'NOT_UPLOADED' | 'UPLOADING' | 'UPLOADED';
  private traceType: string = 'No trace loaded';
  private traceData?: ArrayBuffer | File;
  private traceUrl?: string;
  private attachTrace = false;
  private uploadStatus = '';
  private userDescription = '';
  private errorMessage = '';
  private uploader?: GcsUploader;

  constructor() {
    this.traceState = 'NOT_AVAILABLE';
    const traceSource = AppImpl.instance.trace?.traceInfo.source;
    if (traceSource === undefined) return;
    this.traceType = traceSource.type;
    // If the trace is either already uploaded, or comes from a postmessage+url
    // we don't need any re-upload.
    if ('url' in traceSource && traceSource.url !== undefined) {
      this.traceUrl = traceSource.url;
      this.traceState = 'UPLOADED';
      // The trace is already uploaded, so assume the user is fine attaching to
      // the bugreport (this make the checkbox ticked by default).
      this.attachTrace = true;
      return;
    }

    // Only offer to upload the trace if the policy allows it.
    if (!AppImpl.instance.policy.enableTraceUploadForBugReports) return;

    if (traceSource.type === 'FILE') {
      this.traceState = 'NOT_UPLOADED';
      this.traceData = traceSource.file;
      // this.traceSize = this.traceData.size;
    } else if (traceSource.type === 'ARRAY_BUFFER') {
      // Never upload traces the sender didn't allow sharing (e.g. pushed via
      // postMessage) to GCS, not even for bug reports.
      if (traceSource.shareable === false) return;
      this.traceData = traceSource.buffer;
      // this.traceSize = this.traceData.byteLength;
    } else {
      return; // Can't upload HTTP+RPC.
    }
    this.traceState = 'NOT_UPLOADED';
  }

  view(vnode: m.Vnode<ErrorDetails>) {
    const err = vnode.attrs;
    let msg = `UI: ${location.protocol}//${location.host}/${VERSION}\n\n`;

    // Append the trace stack.
    msg += `${err.message}\n`;
    for (const entry of err.stack) {
      msg += ` - ${entry.name} (${entry.location})\n`;
    }
    msg += '\n';

    // Append the trace URL.
    if (this.attachTrace && this.traceUrl) {
      msg += `Trace: ${this.traceUrl}\n`;
    } else if (this.attachTrace && this.traceState === 'UPLOADING') {
      msg += `Trace: uploading...\n`;
    } else {
      msg += `Trace: not available (${this.traceType}). Provide repro steps.\n`;
    }
    msg += `UA: ${navigator.userAgent}\n`;
    msg += `Referrer: ${document.referrer}\n`;
    this.errorMessage = msg;

    let shareTraceSection: m.Vnode | null = null;
    if (this.traceState !== 'NOT_AVAILABLE') {
      shareTraceSection = m(
        'div',
        m(Checkbox, {
          checked: this.attachTrace,
          oninput: (ev: InputEvent) => {
            const checked = (ev.target as HTMLInputElement).checked;
            this.onUploadCheckboxChange(checked);
          },
          label:
            this.traceState === 'UPLOADING'
              ? `Uploading trace... ${this.uploadStatus}`
              : 'Tick to share the current trace and help debugging',
        }),
        m(
          'div.pf-modal-small',
          `This will upload the trace and attach a link to the bug.
          You may leave it unchecked and attach the trace manually to the bug
          if preferred.`,
        ),
      );
    } // if (this.traceState !== 'NOT_AVAILABLE')

    return [
      m(
        'div',
        m('.pf-modal-logs', msg),
        m(
          'span',
          `Please provide any additional details describing
        how the crash occurred:`,
        ),
        m('textarea.pf-modal-textarea', {
          rows: 3,
          maxlength: 1000,
          oninput: (ev: InputEvent) => {
            this.userDescription = (ev.target as HTMLTextAreaElement).value;
          },
          onkeydown: (e: Event) => e.stopPropagation(),
          onkeyup: (e: Event) => e.stopPropagation(),
        }),
        shareTraceSection,
      ),
      m(
        'footer',
        m(Button, {
          onclick: () => this.fileBug(err),
          intent: Intent.Primary,
          variant: ButtonVariant.Filled,
          label: 'File a bug (Googlers only)',
        }),
      ),
    ];
  }

  private onUploadCheckboxChange(checked: boolean) {
    this.attachTrace = checked;

    if (
      checked &&
      this.traceData !== undefined &&
      this.traceState === 'NOT_UPLOADED'
    ) {
      this.traceState = 'UPLOADING';
      this.uploadStatus = '';
      const uploader = new GcsUploader(this.traceData, {
        onProgress: () => {
          raf.scheduleFullRedraw();
          this.uploadStatus = uploader.getEtaString();
          if (uploader.state === 'UPLOADED') {
            this.traceState = 'UPLOADED';
            this.traceUrl = uploader.uploadedUrl;
          } else if (uploader.state === 'ERROR') {
            this.traceState = 'NOT_UPLOADED';
            this.uploadStatus = uploader.error;
          }
        },
      });
      this.uploader = uploader;
    } else if (!checked && this.uploader) {
      this.uploader.abort();
    }
  }

  private fileBug(err: ErrorDetails) {
    const errTitle = err.message.split('\n', 1)[0]!.substring(0, 80);
    let url = 'https://goto.google.com/perfetto-ui-bug';
    url += '?title=' + encodeURIComponent(`UI Error: ${errTitle}`);
    url += '&description=';
    if (this.userDescription !== '') {
      url += encodeURIComponent(
        'User description:\n' + this.userDescription + '\n\n',
      );
    }
    url += encodeURIComponent(this.errorMessage);
    // 8kb is common limit on request size so restrict links to that long:
    url = url.substring(0, 8000);
    window.open(url, '_blank');
  }
}

function showOutOfMemoryDialog() {
  const url =
    'https://perfetto.dev/docs/quickstart/trace-analysis#get-trace-processor';

  const tpCmd =
    'curl -LO https://get.perfetto.dev/trace_processor\n' +
    'chmod +x ./trace_processor\n' +
    './trace_processor --httpd /path/to/trace.pftrace\n' +
    '# Reload the UI, it will prompt to use the HTTP+RPC interface';
  showModal({
    title: 'Oops! Your WASM trace processor ran out of memory',
    content: m(
      'div',
      m(
        'span',
        'The in-memory representation of the trace is too big ' +
          'for the browser memory limits.',
      ),
      m('br'),
      m(
        'span',
        'You can work around this problem by using the trace_processor ' +
          'native binary as an accelerator for the UI as follows:',
      ),
      m('br'),
      m('br'),
      m('.pf-modal-bash', tpCmd),
      m('br'),
      m('span', 'For details see '),
      m(Anchor, {href: url, target: '_blank', icon: Icons.ExternalLink}, url),
    ),
  });
}

function showUnknownFileError() {
  showModal({
    title: 'Cannot open this file',
    content: () =>
      m(
        '.pf-error-dialog',
        m(
          Callout,
          {icon: Icons.Info},
          "The file opened doesn't look like a Perfetto trace or any " +
            'other format recognized by the Perfetto trace processor.',
        ),
        m(
          'div',
          m('span.pf-error-dialog__list-label', 'Formats supported'),
          m(
            'ul.pf-error-dialog__list',
            m('li', 'Perfetto protobuf trace'),
            m('li', 'Chrome JSON (chrome://tracing)'),
            m('li', 'Firefox Profiler / Gecko JSON'),
            m('li', 'Android systrace and ftrace text'),
            m('li', 'Android bugreport zip, logcat and dumpstate text'),
            m('li', 'ART method trace and ART hprof heap dump'),
            m('li', 'Linux perf.data and perf script text'),
            m('li', 'Simpleperf proto'),
            m('li', 'macOS Instruments XML export'),
            m('li', 'Fuchsia trace (.fxt)'),
            m('li', 'pprof profile'),
            m('li', 'Collapsed / folded stacks'),
            m('li', 'Ninja build log'),
            m('li', 'Archives of the above (.zip, .tar, .gz)'),
          ),
        ),
        m(
          'p.pf-error-dialog__note',
          'See ',
          m(
            Anchor,
            {
              href: 'https://perfetto.dev/docs/getting-started/other-formats',
              target: '_blank',
              icon: Icons.ExternalLink,
            },
            'the docs',
          ),
          ' for details on each format.',
        ),
      ),
  });
}

function showDuplicateMachineTracesError() {
  showModal({
    title: 'Cannot merge traces captured on the same machine',
    content: () =>
      m(
        '.pf-error-dialog',
        m(
          Callout,
          {icon: Icons.Info},
          'Merging traces from the same machine is not supported yet.',
        ),
        m(
          'p.pf-error-dialog__note',
          'If these traces are from different machines, assign each file to ' +
            'a separate machine when opening them or in ',
          m('code', 'perfetto_manifest.json'),
          '.',
        ),
      ),
  });
}

type TraceParseErrorVariant = 'corrupt' | 'parse';

function showTraceParseError(variant: TraceParseErrorVariant, message: string) {
  showModal({
    title:
      variant === 'corrupt'
        ? 'Trace file corrupt'
        : 'Unable to parse the trace',
    content: () => m(TraceParseErrorComponent, {variant, message}),
  });
}

// Pull the useful part out of a trace_processor parse error. The raw message
// looks like: "Trace parse failure: <inner> (ERR:tp-corrupt) (ERR:tp-parse)".
// We surface just <inner> without the markers, falling back to the full
// message (with markers stripped) if the pattern doesn't match. The legacy
// "Trace parse failure (<inner>) (ERR:tp-parse)" format is also handled for
// older trace_processor servers.
function extractTraceParseDetails(message: string): string {
  let inner = message.replace(/^Trace parse failure: /, '');
  const legacy = /^Trace parse failure \((.*)\) \(ERR:tp-parse\)/s.exec(inner);
  if (legacy) {
    inner = legacy[1]!;
  }
  return inner.replace(/\s*\(ERR:tp-(?:corrupt|parse)\)/g, '').trim();
}

// "If you think this is a Perfetto bug, please file a bug <attaching>."
// pointing at the policy's bug tracker.
function fileBugNote(attaching: string): m.Children {
  const bugUrl = AppImpl.instance.policy.bugReportUrl;
  return m(
    'p.pf-error-dialog__note',
    'If you think this is a Perfetto bug, please ',
    m(
      Anchor,
      {href: bugUrl, target: '_blank', icon: Icons.ExternalLink},
      'file a bug',
    ),
    ` ${attaching}.`,
  );
}

function askOnDiscordNote(): m.Children {
  return m(
    'p.pf-error-dialog__note',
    'Not sure what went wrong? Ask in #help on ',
    m(
      Anchor,
      {href: DISCORD_URL, target: '_blank', icon: Icons.ExternalLink},
      'Discord',
    ),
    '.',
  );
}

interface TraceParseErrorAttrs {
  readonly variant: TraceParseErrorVariant;
  readonly message: string;
}

class TraceParseErrorComponent implements m.ClassComponent<TraceParseErrorAttrs> {
  view({attrs}: m.Vnode<TraceParseErrorAttrs>): m.Children {
    const {variant, message} = attrs;
    const details = extractTraceParseDetails(message);

    const explanation =
      variant === 'corrupt'
        ? 'The trace file looks damaged or truncated. This is usually caused ' +
          'by an incomplete download or a problem on the device while the ' +
          'trace was being recorded, and is normally not a Perfetto bug.'
        : 'Perfetto could not make sense of this file. It may be malformed, ' +
          'use an unsupported feature, or have hit a trace_processor bug.';

    const whatToDo =
      variant === 'corrupt'
        ? 'Try re-recording the trace, or re-downloading it if it came from ' +
          'somewhere else.'
        : undefined;

    return m(
      '.pf-error-dialog',
      m(
        Callout,
        {
          icon: variant === 'corrupt' ? Icons.Warning : 'error',
          intent: variant === 'corrupt' ? Intent.Warning : Intent.Danger,
        },
        explanation,
      ),
      m(CodeSnippet, {
        text: details,
        language: 'Error details',
        class: 'pf-error-dialog__code',
      }),
      whatToDo !== undefined && m('p.pf-error-dialog__note', whatToDo),
      fileBugNote('attaching the trace'),
      askOnDiscordNote(),
    );
  }
}

// Returns the URL if a trace on this computer failed with no HTTP response.
function getBlockedLocalTraceUrl(message: string): string | undefined {
  const match = /Could not fetch the trace at (\S+?): (.*)/.exec(message);
  if (match === null) {
    return undefined;
  }
  const url = match[1] ?? '';
  const cause = match[2] ?? '';
  if (/\bHTTP \d{3}\b/.test(cause)) {
    // The server responded, so the browser did not block the request.
    return undefined;
  }
  if (!isLocalUrl(url)) {
    return undefined;
  }
  return url;
}

function isLocalUrl(url: string): boolean {
  return /^https?:\/\/(localhost|127\.[\d.]+|\[::1\])(:\d+)?(\/|$)/.test(url);
}

type Browser = 'chrome' | 'edge' | 'firefox' | 'safari';

function detectBrowser(): Browser {
  const ua = navigator.userAgent;
  if (ua.includes('Firefox/')) {
    return 'firefox';
  }
  if (ua.includes('Edg/')) {
    return 'edge';
  }
  if (ua.includes('Chrome/')) {
    return 'chrome';
  }
  if (ua.includes('Safari/')) {
    return 'safari';
  }
  return 'chrome';
}

function chromeSteps(): m.Children[] {
  return [
    ['Click the ', m('b', 'icon to the left of the address bar'), '.'],
    ['Turn on ', m('b', 'Apps on device'), '.'],
    ['Click ', m('b', 'Reload page'), '.'],
  ];
}

function firefoxSteps(): m.Children[] {
  return [
    ['Click the ', m('b', 'settings icon'), ' in the address bar.'],
    ['Clear the block next to ', m('b', 'Access this device'), '.'],
    [
      'Click ',
      m('b', 'Reload page'),
      ', then ',
      m('b', 'Allow'),
      ' when asked.',
    ],
  ];
}

function safariSteps(): m.Children[] {
  return [
    ['Open this link in ', m('b', 'Chrome'), ' or ', m('b', 'Firefox'), ', or'],
    ['Save the trace to a file and ', m('b', 'open the file'), '.'],
  ];
}

function showLocalTraceBlockedError(url: string, details: string) {
  let title = 'Your browser blocked access to the trace';
  let reason = 'but your browser blocked it.';
  let heading: string;
  let steps: m.Children[];
  let canReload = true;
  switch (detectBrowser()) {
    case 'chrome':
      heading = 'To fix this in Chrome:';
      steps = chromeSteps();
      break;
    case 'edge':
      heading = 'To fix this in Edge:';
      steps = chromeSteps();
      break;
    case 'firefox':
      heading = 'To fix this in Firefox:';
      steps = firefoxSteps();
      break;
    case 'safari':
      title = 'Safari blocked access to the trace';
      reason =
        "but Safari doesn't let websites load files from your computer " +
        'this way.';
      heading = 'To open this trace, either:';
      steps = safariSteps();
      canReload = false;
      break;
  }

  showModal({
    title,
    content: () =>
      m(
        '.pf-error-dialog',
        m(
          'p.pf-error-dialog__note',
          'Perfetto tried to load the trace from this computer (',
          m('code', url),
          '), ',
          reason,
        ),
        m(
          Callout,
          {icon: 'build', intent: Intent.Primary},
          m('b', heading),
          m(
            'ol.pf-error-dialog__list',
            steps.map((step) => m('li', step)),
          ),
        ),
        canReload &&
          m(
            'p.pf-error-dialog__note',
            'Still not working? Check that the program serving the trace ' +
              'is still running.',
          ),
        m(CodeSnippet, {
          text: details,
          language: 'Error details',
          class: 'pf-error-dialog__code',
        }),
        askOnDiscordNote(),
      ),
    buttons: canReload
      ? [{text: 'Reload page', primary: true, action: () => location.reload()}]
      : [],
  });
}

async function showTraceFetchError(message: string) {
  const details = message.replace(/\s*\(ERR:trace_fetch\)/g, '').trim();
  const blockedUrl = getBlockedLocalTraceUrl(message);
  // If access is granted, the browser did not block it: the server is down.
  if (
    blockedUrl !== undefined &&
    (await getLoopbackPermission()) !== 'granted'
  ) {
    showLocalTraceBlockedError(blockedUrl, details);
    return;
  }
  showModal({
    title: 'Could not fetch the trace',
    content: () =>
      m(
        '.pf-error-dialog',
        m(
          Callout,
          {icon: Icons.Warning, intent: Intent.Warning},
          'Perfetto could not download the trace. This usually means the ' +
            'URL is wrong or no longer valid, the server is unreachable, ' +
            'or it does not allow cross-origin requests. It is normally ' +
            'not a Perfetto bug.',
        ),
        m(CodeSnippet, {
          text: details,
          language: 'Error details',
          class: 'pf-error-dialog__code',
        }),
        m(
          'p.pf-error-dialog__note',
          'Check that the trace URL is reachable from your browser and ' +
            'try again.',
        ),
        fileBugNote('including the trace URL'),
        askOnDiscordNote(),
      ),
  });
}

function showWebUSBError() {
  showModal({
    title: 'A WebUSB error occurred',
    content: m(
      'div',
      m(
        'span',
        `Cannot access the USB interface for ADB. This can happen when:`,
      ),
      m('br'),
      m('br'),
      m(
        'ul',
        m('li', 'Another tool is already using ADB (e.g., chrome://inspect)'),
        m('li', 'ADB server is running on the host machine'),
        m('li', 'Another profiling tool has exclusive access to the device'),
      ),
      m('br'),
      m('span', 'Try the following solutions:'),
      m('br'),
      m('br'),
      m(
        'ol',
        m('li', 'Close chrome://inspect or other debugging tools'),
        m('li', 'Run the command below to kill the ADB server:'),
      ),
      m('.pf-modal-bash', '> adb kill-server'),
      m('br'),
      m('span', '3. Disconnect and reconnect your device'),
      m('br'),
      m('br'),
      m(
        'span',
        'Note: Perfetto and chrome://inspect cannot be used simultaneously as they both require exclusive access to the USB ADB interface.',
      ),
    ),
  });
}

function showABTError() {
  showModal({
    title: 'An ABT error occurred',
    content: m(
      'div',
      m(
        'span',
        `The Android Bug Tool (ABT) Chrome extension did not pass a valid file.`,
      ),
    ),
  });
}

function showRpcSequencingError() {
  showModal({
    title: 'A TraceProcessor RPC error occurred',
    content: m(
      'div',
      m('p', 'The trace processor RPC sequence ID was broken'),
      m(
        'p',
        `This can happen when using a HTTP trace processor instance and
either accidentally sharing this between multiple tabs or
restarting the trace processor while still in use by UI.`,
      ),
      m(
        'p',
        `Please refresh this tab and ensure that trace processor is used
at most one tab at a time.`,
      ),
    ),
  });
}

function showNewerStateError() {
  showModal({
    title: 'Cannot deserialize the permalink',
    content: m(
      'div',
      m('p', "The state hash doesn't match."),
      m(
        'p',
        'This usually happens when the permalink is generated by a version ' +
          'the UI that is newer than the current version, e.g., when a ' +
          'colleague created the permalink using the Canary or Autopush ' +
          'channel and you are trying to open it using Stable channel.',
      ),
      m(
        'p',
        'Try switching to Canary or Autopush channel from the Flags page ' +
          ' and try again.',
      ),
    ),
    buttons: [
      {
        text: 'Take me to the flags page',
        primary: true,
        action: () => Router.navigate('#!/flags/releaseChannel'),
      },
    ],
  });
}

function showWebsocketConnectionIssue(message: string): void {
  showModal({
    title: 'Unable to connect to the device via websocket',
    content: m(
      'div',
      m('div', 'trace_processor_shell --httpd is unreachable or crashed.'),
      m('pre', message),
    ),
  });
}

function showConnectionLostError(): void {
  showModal({
    title: 'Connection with the ADB device lost',
    content: m(
      'div',
      m('span', `Please connect the device again to restart the recording.`),
      m('br'),
    ),
  });
}
