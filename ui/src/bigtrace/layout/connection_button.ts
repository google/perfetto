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
import {Button} from '../../widgets/button';
import {Callout} from '../../widgets/callout';
import {Intent} from '../../widgets/common';
import {Icon} from '../../widgets/icon';
import {Popup, PopupPosition} from '../../widgets/popup';
import {TextInput} from '../../widgets/text_input';
import {bigTraceSettingsStorage} from '../settings/bigtrace_settings_storage';
import {getBigtraceEndpoint} from '../settings/endpoint_storage';
import {sameEndpoint} from '../settings/endpoint_url';
import {
  activeServer,
  addServer,
  type BigtraceServer,
  listServers,
  removeServer,
  selectServer,
  serverProblem,
} from '../settings/server_list';
import {type ProbeState, serverProbes} from '../settings/server_probe';

const STATE_ICON: Record<ProbeState, {intent: Intent; title: string}> = {
  online: {intent: Intent.Success, title: 'Answering'},
  offline: {intent: Intent.Danger, title: 'Not answering'},
  checking: {intent: Intent.None, title: 'Checking…'},
};

// The endpoint is read when modules initialize, so a change needs a reload.
function connectTo(server: BigtraceServer): void {
  selectServer(server);
  window.location.reload();
}

// The backend is the one piece of state that isn't per-query — it's a
// connection, not a configuration — so it lives up here rather than in the
// per-tab settings. Auto-opens once when there's no working backend, which is
// the app's onboarding step now that the settings page is gone.
export class ConnectionButton implements m.ClassComponent {
  private open = false;
  private autoOpened = false;

  view(): m.Children {
    const endpoint = getBigtraceEndpoint();
    // The endpoint ships with a default, so "set" doesn't mean "reachable" —
    // a backend that failed to answer counts as not connected, otherwise this
    // button claims a connection the app doesn't have.
    const connected =
      endpoint !== '' &&
      bigTraceSettingsStorage.execConfigLoadError === undefined;
    if (
      !this.autoOpened &&
      !connected &&
      !bigTraceSettingsStorage.isExecConfigLoading
    ) {
      this.autoOpened = true;
      this.open = true;
    }
    return m(
      Popup,
      {
        trigger: m(Button, {
          icon: connected ? 'cloud_done' : 'cloud_off',
          label: activeServer()?.name ?? 'Connect backend',
          title: connected
            ? endpoint
            : `Not connected to ${endpoint === '' ? 'a backend' : endpoint}`,
          onclick: () => {
            this.open = !this.open;
          },
        }),
        isOpen: this.open,
        onChange: (isOpen: boolean) => {
          this.open = isOpen;
        },
        position: PopupPosition.BottomEnd,
        className: 'pf-bt-connection-popup',
      },
      m(ServerPanel, {connected}),
    );
  }
}

interface ServerPanelAttrs {
  // Whether the backend in use answered the app.
  readonly connected: boolean;
}

// The server picker: the backends to choose from, with whether they answer,
// and a form that adds one.
class ServerPanel implements m.ClassComponent<ServerPanelAttrs> {
  private name = '';
  private endpoint = '';

  oncreate() {
    for (const s of listServers()) void serverProbes.refresh(s.endpoint);
  }

  view({attrs}: m.Vnode<ServerPanelAttrs>): m.Children {
    const loadError = bigTraceSettingsStorage.execConfigLoadError;
    return m('.pf-bt-connection-panel', [
      m('.pf-bt-connection-panel__title', 'BigTrace backend'),
      m(
        '.pf-bt-connection-panel__desc',
        'The service that holds the traces and runs your queries.',
      ),
      m(
        '.pf-bt-server-list',
        listServers().map((s) => this.renderServer(s, attrs.connected)),
      ),
      this.renderAddForm(),
      loadError !== undefined &&
        m(
          Callout,
          {intent: Intent.Danger, icon: 'error'},
          `Couldn't load settings from this backend: ${loadError}`,
        ),
    ]);
  }

  private renderServer(s: BigtraceServer, connected: boolean): m.Children {
    const active = sameEndpoint(s.endpoint, getBigtraceEndpoint());
    // The app itself knows best whether the backend in use answers.
    const state: ProbeState =
      active && connected
        ? 'online'
        : (serverProbes.get(s.endpoint) ?? 'checking');
    // Actions don't select the row they sit in.
    const action = (fn: () => void) => (e: MouseEvent) => {
      e.stopPropagation();
      fn();
    };
    return m(
      '.pf-bt-server',
      {
        className: active ? 'pf-bt-server--active' : '',
        role: 'button',
        tabindex: 0,
        title: active ? `Connected to ${s.endpoint}` : `Use ${s.endpoint}`,
        onclick: () => {
          if (!active) connectTo(s);
        },
        onkeydown: (e: KeyboardEvent) => {
          if (e.key === 'Enter' && e.target === e.currentTarget && !active) {
            connectTo(s);
          }
        },
      },
      [
        m(Icon, {
          icon: 'circle',
          filled: true,
          className: 'pf-bt-server__state',
          ...STATE_ICON[state],
        }),
        m('.pf-bt-server__text', [
          m('.pf-bt-server__name', s.name),
          m(
            '.pf-bt-server__detail',
            s.kind === 'default' ? `Default: ${s.endpoint}` : s.endpoint,
          ),
        ]),
        // The server in use, as menus mark their selection.
        active && m(Icon, {icon: 'check', title: 'In use'}),
        s.kind === 'unsaved' &&
          m(Button, {
            icon: 'bookmark_add',
            title: 'Keep in the list',
            compact: true,
            onclick: action(() => addServer('', s.endpoint)),
          }),
        s.kind === 'added' &&
          m(Button, {
            icon: 'delete',
            title: 'Remove from the list',
            compact: true,
            onclick: action(() => removeServer(s.endpoint)),
          }),
      ],
    );
  }

  // Adding a server connects to it: that is why one is added, and the page's
  // Content-Security-Policy only lets a server through after a reload.
  private renderAddForm(): m.Children {
    const problem =
      this.endpoint.trim() === '' ? undefined : serverProblem(this.endpoint);
    const canAdd = this.endpoint.trim() !== '' && problem === undefined;
    const add = () => {
      if (!canAdd) return;
      addServer(this.name, this.endpoint);
      const added = listServers().find((s) =>
        sameEndpoint(s.endpoint, this.endpoint),
      );
      if (added !== undefined) connectTo(added);
    };
    const onkeydown = (e: KeyboardEvent) => {
      if (e.key === 'Enter') add();
    };
    return [
      m('.pf-bt-server-form', [
        m(TextInput, {
          value: this.name,
          placeholder: 'Name (optional)',
          className: 'pf-bt-server-form__name',
          onkeydown,
          oninput: (e: Event) => {
            this.name = (e.target as HTMLInputElement).value;
          },
        }),
        m(TextInput, {
          value: this.endpoint,
          placeholder: 'https://your-bigtrace-backend/v1',
          className: 'pf-bt-server-form__endpoint',
          onkeydown,
          oninput: (e: Event) => {
            this.endpoint = (e.target as HTMLInputElement).value;
          },
        }),
        m(Button, {
          label: 'Add',
          icon: 'add',
          title: 'Add this backend to the list and connect to it.',
          disabled: !canAdd,
          onclick: add,
        }),
      ]),
      problem !== undefined &&
        m(Callout, {intent: Intent.Danger, icon: 'error'}, problem),
    ];
  }
}
