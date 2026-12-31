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

// The strip at the bottom of the page: what the assistant is doing or just
// said, and a box to ask it something.

import markdownit from 'markdown-it';
import m from 'mithril';
import {Anchor} from '../../widgets/anchor';
import {Button, ButtonVariant} from '../../widgets/button';
import {Intent} from '../../widgets/common';
import {Icon} from '../../widgets/icon';
import {LinearProgress} from '../../widgets/linear_progress';
import IntellettoPlugin from '../dev.perfetto.Intelletto';
import {renderMarkdown} from '../dev.perfetto.Intelletto/markdown';
import {PromptBox} from '../dev.perfetto.Intelletto/prompt_box';
import {LLM_PROVIDER_SETTING_ID} from '../dev.perfetto.Llm';
import type {AssistantStatus, DrilldownAssistant} from './assistant';

const MODELS_HREF = `#!/settings/${encodeURIComponent(LLM_PROVIDER_SETTING_ID)}`;

const FIRST_QUESTIONS = ['Is anything leaking?', 'What uses the most memory?'];
const NEXT_QUESTIONS = ['Keep digging', 'What should I change?'];

export interface AssistantBarAttrs {
  readonly assistant: DrilldownAssistant;
  readonly isAtOverview: boolean;
}

export class AssistantBar implements m.ClassComponent<AssistantBarAttrs> {
  // Model output must not be able to inject markup or fetch images.
  private readonly md = markdownit({html: false}).disable('image');

  view({attrs}: m.CVnode<AssistantBarAttrs>): m.Children {
    const {assistant, isAtOverview} = attrs;
    const {status} = assistant;
    const model = IntellettoPlugin.selectedModel;
    const isWorking = status.kind === 'working';
    const ask = (question: string) => {
      if (model !== undefined) void assistant.ask(question, model);
    };

    return m(
      'footer.pf-memdrill-assistant',
      m(LinearProgress, {state: isWorking ? 'indeterminate' : 'none'}),
      m(
        '.pf-memdrill-assistant__content',
        m(
          '.pf-memdrill-assistant__status',
          status.kind === 'error'
            ? m(Icon, {icon: 'error', intent: Intent.Danger})
            : m(Icon, {icon: 'auto_awesome'}),
          m(
            '.pf-memdrill-assistant__text',
            {'aria-live': 'polite'},
            model === undefined
              ? [
                  m(Anchor, {href: MODELS_HREF}, 'Add an LLM'),
                  ' to have the assistant drill down for you.',
                ]
              : this.renderStatus(status),
          ),
          model !== undefined &&
            !isWorking &&
            (isAtOverview ? FIRST_QUESTIONS : NEXT_QUESTIONS).map((question) =>
              m(Button, {
                label: question,
                compact: true,
                rounded: true,
                variant: ButtonVariant.Outlined,
                onclick: () => ask(question),
              }),
            ),
        ),
        m(PromptBox, {
          isAgentRunning: isWorking,
          models: IntellettoPlugin.models,
          selectedModel: model,
          onSelectModel: (picked) => {
            IntellettoPlugin.selectedModel = picked;
          },
          configureModelsHref: MODELS_HREF,
          onSendMessage: ask,
          onCancel: () => assistant.stop(),
          placeholder: 'Ask the assistant to find something…',
          rows: 1,
        }),
      ),
    );
  }

  private renderStatus(status: AssistantStatus): m.Children {
    switch (status.kind) {
      case 'idle':
        return 'Click through the cards, or let the assistant do it.';
      case 'working':
        return `${status.doing}…`;
      case 'done':
        return renderMarkdown(this.md, status.reply);
      case 'stopped':
        return 'Stopped. Over to you.';
      case 'error':
        return status.message;
    }
  }
}
