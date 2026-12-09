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

import {z} from 'zod';
import type {App} from '../../public/app';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Setting} from '../../public/settings';
import LlmPlugin from '../dev.perfetto.Llm';
import {
  BRIDGE_PROTOCOL_VERSION,
  BridgeClient,
  type BridgeHello,
} from './bridge_client';
import {
  LOCAL_AGENT_PROTOCOL_ID,
  LocalAgentProtocol,
} from './local_agent_protocol';

const PROVIDER_PREFIX = 'local-agent-';

export default class LlmProtocolLocalAgentPlugin implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.LlmProtocolLocalAgent';
  static readonly description =
    "Registers the 'local-agent' LLM protocol with the dev.perfetto.Llm " +
    'gateway: the agent CLIs installed on this machine (Claude Code, Codex, ' +
    'Gemini CLI, Antigravity), with their own logins, no API key. Needs ' +
    'tools/agent_bridge running locally.';
  static readonly dependencies = [LlmPlugin];

  private static urlSetting: Setting<string>;
  private static bridge: BridgeClient;
  private static providerIds: string[] = [];

  static onActivate(app: App): void {
    const plugin = LlmProtocolLocalAgentPlugin;
    plugin.urlSetting = app.settings.register({
      id: `${plugin.id}#BridgeUrl`,
      name: 'Local agent bridge URL',
      description:
        'Where tools/agent_bridge listens. The agents it finds appear as ' +
        "models in the assistant. The UI's Content Security Policy only " +
        'allows ws://127.0.0.1:9101.',
      schema: z.string(),
      defaultValue: 'ws://127.0.0.1:9101',
    });

    plugin.bridge = new BridgeClient(
      () => plugin.urlSetting.get(),
      (hello) => plugin.onConnectionChange(hello),
    );
    LlmPlugin.gateway.registerProtocol(new LocalAgentProtocol(plugin.bridge));

    app.commands.registerCommand({
      id: `${plugin.id}#Connect`,
      name: 'Local agents: Connect to tools/agent_bridge',
      callback: () => plugin.connect(),
    });

    // One attempt at startup; if the bridge isn't running yet, the command
    // above connects later.
    plugin.connect();
  }

  private static connect(): void {
    LlmProtocolLocalAgentPlugin.bridge.connect().catch((e) => {
      console.info(`Local agents unavailable: ${e.message}`);
    });
  }

  // Advertise each installed agent as a provider. When the bridge goes away
  // the providers stay, so a restarted bridge is picked up again by the next
  // message (sessions reconnect on send).
  private static onConnectionChange(hello?: BridgeHello): void {
    if (hello === undefined) return;
    const plugin = LlmProtocolLocalAgentPlugin;
    const gateway = LlmPlugin.gateway;
    for (const id of plugin.providerIds) gateway.unregisterProvider(id);
    plugin.providerIds = [];
    if (hello.version !== BRIDGE_PROTOCOL_VERSION) {
      console.warn(
        `tools/agent_bridge speaks protocol v${hello.version}, the UI ` +
          `v${BRIDGE_PROTOCOL_VERSION}; update one of them.`,
      );
      return;
    }
    for (const agent of hello.agents) {
      if (!agent.available) continue;
      const id = `${PROVIDER_PREFIX}${agent.id}`;
      gateway.registerProvider({
        id,
        protocol: LOCAL_AGENT_PROTOCOL_ID,
        label: `${agent.label} (local)`,
        credentials: {agent: agent.id},
        models: (agent.models ?? []).map((m) => ({
          id: m.id,
          label: m.label,
          modelName: m.id,
          roles: ['agentic'],
        })),
      });
      plugin.providerIds.push(id);
    }
  }
}
