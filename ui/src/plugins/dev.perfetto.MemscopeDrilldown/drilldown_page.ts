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

// The page: a header with the process and the snapshots, the sidebar, the trail
// of cards, and the assistant. It is a function of the URL, see trail.ts.

import m from 'mithril';
import {classNames} from '../../base/classnames';
import type {MithrilEvent} from '../../base/mithril_utils';
import {Time, type time} from '../../base/time';
import {formatDuration} from '../../components/time_utils';
import type {Trace} from '../../public/trace';
import {Icon} from '../../widgets/icon';
import {RadioGroup} from '../../widgets/radio_group';
import {MemoryOverviewHeader} from '../dev.perfetto.Memscope/views/landing_page/memory_overview_header';
import type {DrilldownAssistant} from './assistant';
import {AssistantBar} from './assistant_bar';
import {CardView} from './card_view';
import {stepLabel} from './cards';
import type {Investigation} from './investigation';
import {type DrilldownSession, slotIcon} from './session';
import {Sidebar} from './sidebar';
import './styles.scss';
import {
  backTo,
  cardToShow,
  drilldownHref,
  type DrillState,
  stepId,
  withSnapshot,
} from './trail';

export interface DrilldownPageAttrs {
  readonly trace: Trace;
  readonly session: DrilldownSession;
  readonly assistant: DrilldownAssistant;
  readonly subpage: string | undefined;
}

export class DrilldownPage implements m.ClassComponent<DrilldownPageAttrs> {
  private scroller?: HTMLElement;
  // The card being read. It is the one at the top of the scroller.
  private focus = 0;
  // The card the page scrolled to by itself, until the user scrolls. When the
  // cards above it load they push it down, so it has to be brought back.
  private destination?: number;
  private isScrollDue = false;
  // As of the last render.
  private lastState?: DrillState;
  private lastLoaded = 0;

  view({attrs}: m.CVnode<DrilldownPageAttrs>): m.Children {
    const {session, assistant, subpage} = attrs;
    const state = session.resolve(subpage);
    const investigation = session.open(state);
    this.updateFocus(session, state);
    return m(
      '.pf-memscope-page.pf-memdrill',
      this.renderHeader(attrs, state),
      m(
        '.pf-memscope-workspace',
        m(Sidebar, {
          session,
          investigation,
          focus: this.focus,
          onVisitCard: (card) => this.goToCard(card),
        }),
        m(
          '.pf-memscope-main',
          m(
            '.pf-memdrill__bar',
            this.renderBreadcrumbs(session.labels(state)),
            this.renderLens(attrs, state),
          ),
          this.renderCards(attrs, investigation),
          m(AssistantBar, {
            assistant,
            isAtOverview: state.trail.length === 0,
          }),
        ),
      ),
    );
  }

  private renderCards(
    attrs: DrilldownPageAttrs,
    investigation: Investigation,
  ): m.Children {
    return m(
      '.pf-memdrill__scroller',
      {
        oncreate: ({dom}) => {
          this.scroller = dom as HTMLElement;
          for (const event of [
            'wheel',
            'touchmove',
            'pointerdown',
            'keydown',
          ]) {
            dom.addEventListener(event, () => (this.destination = undefined), {
              passive: true,
            });
          }
          this.scrollIfDue();
        },
        onupdate: () => this.scrollIfDue(),
        onscroll: (e: MithrilEvent) => {
          // This fires all the time: only redraw if there is a difference.
          const focus = this.destination ?? this.findCardInView();
          e.redraw = focus !== this.focus;
          this.focus = focus;
        },
      },
      [undefined, ...investigation.state.trail].map((step, i) =>
        m(
          '.pf-memdrill__step',
          {key: `${i}/${step === undefined ? '' : stepId(step)}`},
          this.renderCard(attrs, investigation, i),
        ),
      ),
    );
  }

  private renderHeader(
    {trace, session}: DrilldownPageAttrs,
    state: DrillState,
  ): m.Children {
    const {clusters, cur, base} = session.scopeOf(state);
    return m(MemoryOverviewHeader, {
      title: 'Memory Drilldown',
      procs: session.procs,
      selectedUpid: state.upid,
      onUpidChange: (next) =>
        session.navigate(session.overviewOf(next, state.investigationId)),
      clusters,
      activeCluster: cur,
      baseCluster: base,
      formatTimestamp: (ts: time) =>
        formatDuration(trace, Time.diff(ts, trace.traceInfo.start)),
      onSnapshotSelect: (snap) => session.navigate(withSnapshot(state, snap)),
    });
  }

  // Whether to look for leaks or for what is big. A shortcut to the snapshots
  // that answer the question.
  private renderLens(
    {session}: DrilldownPageAttrs,
    state: DrillState,
  ): m.Children {
    const growth = session.growthSnapshots(state.upid);
    if (growth.baseId === undefined) return undefined;
    return m(
      RadioGroup,
      {
        selectedValue: state.snap.baseId === undefined ? 'size' : 'growth',
        onValueChange: (value) =>
          session.navigate(
            withSnapshot(
              state,
              value === 'size' ? {id: state.snap.id} : growth,
            ),
          ),
      },
      m(
        RadioGroup.Button,
        {
          value: 'growth',
          icon: 'trending_up',
          title: 'Compare two snapshots to find leaks',
        },
        'What grew',
      ),
      m(
        RadioGroup.Button,
        {
          value: 'size',
          icon: 'bar_chart',
          title: 'Look at one snapshot to find what uses the most memory',
        },
        "What's big",
      ),
    );
  }

  private renderBreadcrumbs(labels: readonly string[]): m.Children {
    return m(
      'nav.pf-memdrill__crumbs',
      {'aria-label': 'Cards'},
      labels.map((label, i) => [
        i > 0 && m(Icon, {icon: 'chevron_right'}),
        m(
          'button.pf-memdrill__crumb',
          {
            'type': 'button',
            'className': classNames(
              i === this.focus && 'pf-memdrill__crumb--current',
            ),
            'aria-current': i === this.focus ? 'true' : undefined,
            'onclick': () => this.goToCard(i),
          },
          label,
        ),
      ]),
    );
  }

  private renderCard(
    {trace, session}: DrilldownPageAttrs,
    investigation: Investigation,
    index: number,
  ): m.Children {
    const {state} = investigation;
    const slot = session.card(state, index);
    return [
      m(
        '.pf-memdrill__node',
        {
          className: classNames(
            index === this.focus && 'pf-memdrill__node--current',
          ),
          style: {'--pf-memdrill-accent': slot.card?.color},
        },
        m(Icon, {icon: slotIcon(slot)}),
      ),
      m(CardView, {
        slot,
        placeholderTitle: stepLabel(state.trail[index - 1]),
        scope: session.scopeOf(state),
        traceStart: trace.traceInfo.start,
        pickedStep: state.trail[index],
        reason: session.reasonFor(state, index),
        hrefFor: (step) => drilldownHref(investigation.take(index, step)),
        onRevisit: () => this.goToCard(index + 1),
        onSnapshots: (snap) => session.navigate(withSnapshot(state, snap)),
        onOpenExplorer: (href) => trace.navigate(href),
        onRetry: () => session.retry(state, index),
        onClose:
          index === 0
            ? undefined
            : () => session.navigate(backTo(state, index - 1)),
      }),
    ];
  }

  // Decides which card to show, before rendering.
  private updateFocus(session: DrilldownSession, state: DrillState): void {
    const loaded = [undefined, ...state.trail].filter((_, i) => {
      const {card, error} = session.card(state, i);
      return card !== undefined || error !== undefined;
    }).length;
    const card = cardToShow(this.lastState, state);
    if (card !== undefined) {
      this.goToCard(card);
    } else if (loaded !== this.lastLoaded && this.destination !== undefined) {
      this.isScrollDue = true;
    }
    this.lastState = state;
    this.lastLoaded = loaded;
  }

  private goToCard(index: number): void {
    this.focus = index;
    this.destination = index;
    this.isScrollDue = true;
  }

  private scrollIfDue(): void {
    if (!this.isScrollDue || this.destination === undefined) return;
    this.isScrollDue = false;
    const reduceMotion = window.matchMedia('(prefers-reduced-motion: reduce)');
    this.scroller?.children[this.destination]?.scrollIntoView({
      behavior: reduceMotion.matches ? 'auto' : 'smooth',
      block: 'start',
    });
  }

  private findCardInView(): number {
    if (this.scroller === undefined) return 0;
    // A card counts as being read once its top is in the upper third.
    const line =
      this.scroller.getBoundingClientRect().top +
      this.scroller.clientHeight / 3;
    const steps = Array.from(this.scroller.children);
    return Math.max(
      0,
      steps.findLastIndex((s) => s.getBoundingClientRect().top <= line),
    );
  }
}
