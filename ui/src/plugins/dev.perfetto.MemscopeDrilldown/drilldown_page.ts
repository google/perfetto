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

// The page: a header with the process and the snapshots, the trail of cards,
// and the assistant. It is a function of the URL, see trail.ts.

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
import type {DrilldownSession} from './session';
import './styles.scss';
import {
  backTo,
  drilldownHref,
  drillInto,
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
  // The card being read, i.e. the one at the top of the scroller.
  private cardInView = 0;
  // The trail as of the last render, to scroll down when it gets a new card.
  private lastTrail?: string;
  // How many cards had loaded by then. Each one that does pushes the ones below
  // it down, so the last card has to be brought back into view...
  private lastLoaded = 0;
  // ...unless the user has gone to look at another one.
  private isFollowing = false;

  view({attrs}: m.CVnode<DrilldownPageAttrs>): m.Children {
    const {session, assistant, subpage} = attrs;
    const state = session.resolve(subpage);
    return m(
      '.pf-memscope-page.pf-memdrill',
      this.renderHeader(attrs, state),
      m(
        '.pf-memdrill__bar',
        this.renderBreadcrumbs(state),
        this.renderLens(attrs, state),
      ),
      m(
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
              dom.addEventListener(event, () => (this.isFollowing = false), {
                passive: true,
              });
            }
            this.followTrail(session, state);
          },
          onupdate: () => this.followTrail(session, state),
          onscroll: (e: MithrilEvent) => {
            // This fires all the time: only redraw if there is a difference.
            const index = this.findCardInView();
            e.redraw = index !== this.cardInView;
            this.cardInView = index;
          },
        },
        [undefined, ...state.trail].map((step, i) =>
          m(
            '.pf-memdrill__step',
            {key: `${i}/${step === undefined ? '' : stepId(step)}`},
            this.renderCard(attrs, state, i),
          ),
        ),
      ),
      m(AssistantBar, {assistant, isAtOverview: state.trail.length === 0}),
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
      onUpidChange: (next) => session.navigate(session.overviewOf(next)),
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

  private renderBreadcrumbs(state: DrillState): m.Children {
    return m(
      'nav.pf-memdrill__crumbs',
      {'aria-label': 'Cards'},
      [undefined, ...state.trail].map((step, i) => [
        i > 0 && m(Icon, {icon: 'chevron_right'}),
        m(
          'button.pf-memdrill__crumb',
          {
            'type': 'button',
            'className': classNames(
              i === this.cardInView && 'pf-memdrill__crumb--current',
            ),
            'aria-current': i === this.cardInView ? 'true' : undefined,
            'onclick': () => this.visitCard(i),
          },
          stepLabel(step),
        ),
      ]),
    );
  }

  private renderCard(
    {trace, session}: DrilldownPageAttrs,
    state: DrillState,
    index: number,
  ): m.Children {
    const slot = session.card(state, index);
    const {card, error} = slot;
    return [
      m(
        '.pf-memdrill__node',
        {
          className: classNames(
            index === this.cardInView && 'pf-memdrill__node--current',
          ),
          style: {'--pf-memdrill-accent': card?.color},
        },
        m(Icon, {
          icon:
            card?.icon ?? (error === undefined ? 'hourglass_empty' : 'error'),
        }),
      ),
      m(CardView, {
        slot,
        placeholderTitle: stepLabel(state.trail[index - 1]),
        scope: session.scopeOf(state),
        traceStart: trace.traceInfo.start,
        pickedStep: state.trail[index],
        reason: session.reasonFor(state, index),
        hrefFor: (step) => drilldownHref(drillInto(state, index, step)),
        onRevisit: () => this.visitCard(index + 1),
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

  // Brings the last card into view when the trail changes, and keeps it there.
  private followTrail(session: DrilldownSession, state: DrillState): void {
    const {upid, trail} = state;
    const key = [upid, ...trail.map(stepId)].join('\n');
    const loaded = [undefined, ...trail].filter((_, i) => {
      const {card, error} = session.card(state, i);
      return card !== undefined || error !== undefined;
    }).length;
    const isFirstRender = this.lastTrail === undefined;
    const isNew = key !== this.lastTrail;
    const hasMoved = loaded !== this.lastLoaded;
    this.lastTrail = key;
    this.lastLoaded = loaded;
    if (isNew) this.isFollowing = true;
    // The overview is at the top already when the page opens.
    if (isFirstRender && trail.length === 0) return;
    if (isNew || (hasMoved && this.isFollowing)) this.scrollTo(trail.length);
  }

  // Goes to a card the user asked for.
  private visitCard(index: number): void {
    this.isFollowing = false;
    this.scrollTo(index);
  }

  private scrollTo(index: number): void {
    const reduceMotion = window.matchMedia('(prefers-reduced-motion: reduce)');
    this.scroller?.children[index]?.scrollIntoView({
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
