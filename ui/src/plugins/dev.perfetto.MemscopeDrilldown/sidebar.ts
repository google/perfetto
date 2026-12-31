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

// Next to the cards: the investigations, the steps of the open one, and where
// to go from the card being read. That is either deeper, to an option on that
// card, or sideways, to another option on the card above it. Looks like the
// sidebar of the Memory Explorer.

import m from 'mithril';
import {formatBytesIec} from '../../base/bytes_format';
import {classNames} from '../../base/classnames';
import {Button} from '../../widgets/button';
import {Icon} from '../../widgets/icon';
import {MenuItem, PopupMenu} from '../../widgets/menu';
import {
  deltaColor,
  formatDelta,
} from '../dev.perfetto.Memscope/views/landing_page/mem_format';
import {byRank, type Option} from './card';
import {fullName} from './cards';
import type {Investigation} from './investigation';
import {type DrilldownSession, slotIcon} from './session';
import {
  drilldownHref,
  drillInto,
  type DrillState,
  type Step,
  stepId,
} from './trail';

// Rows shown before "Show more".
const MAX_INVESTIGATIONS = 5;
const MAX_OPTIONS = 6;

type StepOption = Option & {readonly step: Step};

export interface SidebarAttrs {
  readonly session: DrilldownSession;
  readonly investigation: Investigation;
  // The card being read.
  readonly focus: number;
  readonly onVisitCard: (card: number) => void;
}

export class Sidebar implements m.ClassComponent<SidebarAttrs> {
  private readonly collapsed = new Set<string>();
  private readonly expanded = new Set<string>();

  view({attrs}: m.CVnode<SidebarAttrs>): m.Children {
    return m(
      'aside.pf-memscope-sidebar.pf-memdrill-sidebar',
      {'aria-label': 'Investigations'},
      this.renderInvestigations(attrs),
      this.renderSteps(attrs),
      this.renderDeeper(attrs),
      this.renderAlternatives(attrs),
    );
  }

  private renderInvestigations({
    session,
    investigation: open,
  }: SidebarAttrs): m.Children {
    const all = session.listInvestigations();
    const first = all.slice(0, MAX_INVESTIGATIONS);
    const shown = this.expanded.has('investigations')
      ? all
      : first.includes(open)
        ? first
        : [...first.slice(0, -1), open];
    return this.renderSection({
      title: 'Investigations',
      action: m(Button, {
        icon: 'add',
        title: 'Start a new investigation',
        compact: true,
        onclick: () => session.startInvestigation({...open.state, trail: []}),
      }),
      items: shown.map((investigation) => {
        const {state} = investigation;
        const labels = session.labels(state);
        const {processName = labels[0]} = session.scopeOf(state);
        return renderItem({
          href: drilldownHref(state),
          icon: 'route',
          label: labels.slice(1).slice(-2).join(' › ') || 'New investigation',
          title: [processName, ...labels.slice(1)].join(' › '),
          isActive: investigation === open,
          value: `${labels.length}`,
          onClose:
            all.length > 1
              ? () => session.closeInvestigation(state.investigationId)
              : undefined,
        });
      }),
      footer: this.renderExpander(
        'investigations',
        all.length,
        MAX_INVESTIGATIONS,
      ),
    });
  }

  private renderSteps({
    session,
    investigation,
    focus,
    onVisitCard,
  }: SidebarAttrs): m.Children {
    const {state} = investigation;
    return this.renderSection({
      title: 'Current investigation',
      items: session.labels(state).map((label, i) => {
        const slot = session.card(state, i);
        const reason = session.reasonFor(state, i);
        return renderItem({
          onclick: () => onVisitCard(i),
          icon: slotIcon(slot),
          color: slot.card?.color,
          label,
          isActive: i === focus,
          isMuted: i > focus,
          marks: [
            reason !== undefined &&
              m(Icon, {icon: 'auto_awesome', title: `Assistant: ${reason}`}),
            investigation.hasAlternatives(i) &&
              m(Icon, {
                icon: 'call_split',
                title: 'You also went another way here',
              }),
          ],
        });
      }),
    });
  }

  private renderDeeper(attrs: SidebarAttrs): m.Children {
    const {session, investigation, focus} = attrs;
    const {state} = investigation;
    const {card, error} = session.card(state, focus);
    if (card === undefined) {
      if (error !== undefined) return undefined;
      return this.renderSection({
        title: 'Go deeper from',
        subject: session.labels(state)[focus],
        footer: m(
          '.pf-memdrill-skeleton',
          m('.pf-memdrill-skeleton__line'),
          m('.pf-memdrill-skeleton__line'),
          m('.pf-memdrill-skeleton__line'),
        ),
      });
    }
    return this.renderOptions(
      attrs,
      'Go deeper from',
      'subdirectory_arrow_right',
      focus,
      optionsOn(session, state, focus),
    );
  }

  private renderAlternatives(attrs: SidebarAttrs): m.Children {
    const {session, investigation, focus} = attrs;
    const {state} = investigation;
    const step = state.trail[focus - 1];
    if (step === undefined) return undefined;
    return this.renderOptions(
      attrs,
      'Alternatives to',
      'swap_horiz',
      focus - 1,
      optionsOn(session, state, focus - 1).filter(
        (o) => stepId(o.step) !== stepId(step),
      ),
    );
  }

  // Lists options of card `card`. The title says how they relate to the card
  // being read.
  private renderOptions(
    {session, investigation, focus, onVisitCard}: SidebarAttrs,
    title: string,
    icon: string,
    card: number,
    options: readonly StepOption[],
  ): m.Children {
    if (options.length === 0) return undefined;
    const {state} = investigation;
    const next = state.trail[card];
    const key = `${title}/${state.trail.slice(0, card).map(stepId).join('/')}`;
    const shown = this.expanded.has(key)
      ? options
      : options.slice(0, MAX_OPTIONS);
    return this.renderSection({
      title,
      subject: session.labels(state)[focus],
      items: shown.map((o) => {
        const isOpen = next !== undefined && stepId(next) === stepId(o.step);
        const item = renderItem({
          href: isOpen
            ? undefined
            : drilldownHref(investigation.take(card, o.step)),
          onclick: isOpen ? () => onVisitCard(card + 1) : undefined,
          icon: isOpen ? 'arrow_downward' : icon,
          label: o.label,
          title: fullName(o.step, o.label),
          value:
            o.growth === undefined
              ? formatBytesIec(o.bytes)
              : formatDelta(o.growth),
          valueColor: deltaColor(o.growth ?? 0),
          marks:
            !isOpen &&
            investigation.hasTaken(card, o.step) &&
            m(Icon, {icon: 'call_split', title: 'You went here before'}),
        });
        return m(
          PopupMenu,
          {trigger: item, isContextMenu: true},
          m(MenuItem, {
            icon: 'add',
            label: 'Open in a new investigation',
            onclick: () =>
              session.startInvestigation(drillInto(state, card, o.step)),
          }),
        );
      }),
      footer: this.renderExpander(key, options.length, MAX_OPTIONS),
    });
  }

  private renderSection({
    title,
    subject,
    action,
    items,
    footer,
  }: {
    readonly title: string;
    // What the title is about.
    readonly subject?: string;
    readonly action?: m.Children;
    readonly items?: m.Children;
    readonly footer?: m.Children;
  }): m.Children {
    const isCollapsed = this.collapsed.has(title);
    return m(
      'section.pf-memscope-sidebar__section',
      m(
        '.pf-memdrill-sidebar__header',
        m(
          'button.pf-memscope-sidebar__section-header',
          {
            'type': 'button',
            'aria-expanded': `${!isCollapsed}`,
            'title': subject,
            'onclick': () => {
              if (isCollapsed) {
                this.collapsed.delete(title);
              } else {
                this.collapsed.add(title);
              }
            },
          },
          m(
            'span.pf-memscope-sidebar__label',
            title,
            subject !== undefined && [
              ' ',
              m('b.pf-memdrill-sidebar__subject', subject),
            ],
          ),
          m(Icon, {
            icon: isCollapsed ? 'expand_more' : 'expand_less',
            className: 'pf-memscope-sidebar__section-chevron',
          }),
        ),
        action,
      ),
      !isCollapsed && [m('ul.pf-memscope-sidebar__list', items), footer],
    );
  }

  private renderExpander(key: string, count: number, max: number): m.Children {
    if (count <= max) return undefined;
    const isExpanded = this.expanded.has(key);
    return m(Button, {
      className: 'pf-memdrill-expander',
      label: isExpanded ? 'Show less' : `Show ${count - max} more`,
      icon: isExpanded ? 'expand_less' : 'expand_more',
      compact: true,
      onclick: () => {
        if (isExpanded) {
          this.expanded.delete(key);
        } else {
          this.expanded.add(key);
        }
      },
    });
  }
}

function renderItem(item: {
  readonly href?: string;
  readonly onclick?: () => void;
  readonly icon: string;
  readonly color?: string;
  readonly label: string;
  readonly title?: string;
  readonly isActive?: boolean;
  readonly isMuted?: boolean;
  readonly marks?: m.Children;
  readonly value?: string;
  readonly valueColor?: string;
  readonly onClose?: () => void;
}): m.Vnode {
  const {href, isActive = false} = item;
  return m(
    'li.pf-memscope-sidebar__item',
    {
      className: classNames(
        isActive && 'pf-active',
        item.isMuted && 'pf-memdrill-sidebar__item--muted',
      ),
    },
    m(
      href === undefined
        ? 'button.pf-memscope-sidebar__link[type=button]'
        : 'a.pf-memscope-sidebar__link',
      {
        href,
        'onclick': item.onclick,
        'title': item.title ?? item.label,
        'aria-current': isActive ? 'true' : undefined,
      },
      m(Icon, {
        icon: item.icon,
        className: 'pf-memscope-sidebar__icon',
        style: {color: item.color},
      }),
      m('span.pf-memscope-sidebar__label', item.label),
      item.marks,
      item.value !== undefined &&
        m(
          'span.pf-memdrill-sidebar__value',
          {style: {color: item.valueColor}},
          item.value,
        ),
    ),
    item.onClose !== undefined &&
      m(Button, {
        className: 'pf-memscope-sidebar__close',
        icon: 'close',
        title: 'Close this investigation',
        compact: true,
        onclick: item.onClose,
      }),
  );
}

// Everything that can be opened from the lists of a card. They are put in one
// order, so that what matters most is not under "Show more": first the rows that
// the card points out, then the biggest.
function optionsOn(session: DrilldownSession, state: DrillState, card: number) {
  const options = new Map<string, StepOption>();
  for (const list of session.card(state, card).card?.lists ?? []) {
    for (const {step, ...option} of list.options) {
      if (step === undefined || options.has(stepId(step))) continue;
      options.set(stepId(step), {...option, step});
    }
  }
  return byRank(Array.from(options.values())).sort(
    (a, b) => Number(b.badge !== undefined) - Number(a.badge !== undefined),
  );
}
