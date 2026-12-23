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

// Draws a Card.

import m from 'mithril';
import {formatBytesIec} from '../../base/bytes_format';
import {classNames} from '../../base/classnames';
import type {time} from '../../base/time';
import {ProportionBar} from '../../components/widgets/charts/proportion_bar';
import {niceRange} from '../../components/widgets/charts_svg/common';
import {LineChartSvg} from '../../components/widgets/charts_svg/line_chart_svg';
import {Button} from '../../widgets/button';
import {Callout} from '../../widgets/callout';
import {Chip} from '../../widgets/chip';
import {Intent} from '../../widgets/common';
import {HelpTooltip} from '../../widgets/help_tooltip';
import {Icon} from '../../widgets/icon';
import {Tooltip} from '../../widgets/tooltip';
import {BitmapImage} from '../dev.perfetto.Memscope/heap_dump_explorer/components';
import {niceKbInterval} from '../dev.perfetto.Memscope/utils';
import {
  deltaColor,
  formatDelta,
} from '../dev.perfetto.Memscope/views/landing_page/mem_format';
import type {
  SnapshotCluster,
  SnapshotSelection,
} from '../dev.perfetto.Memscope/views/landing_page/snapshot_clusters';
import {
  type Card,
  type Composition,
  type ObjectField,
  type Option,
  type OptionList,
  percent,
  rankOf,
  type RetentionPath,
  type RichText,
  type Scope,
  shareOf,
  type SizePoint,
  type StackFrame,
} from './card';
import {fullName} from './cards';
import type {CardSlot} from './session';
import {type Step, stepId} from './trail';
import {classifyTrend, TREND_INFO} from './trend';

// Rows shown before "Show more".
const COLLAPSED_ROWS = 6;
const COLLAPSED_FIELDS = 8;

export interface CardViewAttrs {
  readonly slot: CardSlot;
  // Shown until the card is there to say it better.
  readonly placeholderTitle: string;
  readonly scope: Scope;
  readonly traceStart: time;
  // The step taken from this card, to mark the row that was picked.
  readonly pickedStep?: Step;
  // Why the assistant opened this card.
  readonly reason?: string;
  readonly hrefFor: (step: Step) => string;
  // Clicking the picked row again only scrolls down to its card.
  readonly onRevisit: () => void;
  readonly onSnapshots: (snap: SnapshotSelection) => void;
  readonly onOpenExplorer: (href: string) => void;
  readonly onRetry: () => void;
  readonly onClose?: () => void;
}

export class CardView implements m.ClassComponent<CardViewAttrs> {
  private readonly expanded = new Set<string>();
  // Kept on screen while the card for other snapshots loads.
  private lastSlot?: CardSlot;

  view({attrs}: m.CVnode<CardViewAttrs>): m.Children {
    const isLoading =
      attrs.slot.card === undefined && attrs.slot.error === undefined;
    if (!isLoading) this.lastSlot = attrs.slot;
    const slot = this.lastSlot ?? attrs.slot;
    const {card} = slot;

    return m(
      'article.pf-memdrill-card',
      {
        'className': classNames(
          isLoading && card !== undefined && 'pf-memdrill-card--stale',
        ),
        'style': {'--pf-memdrill-accent': card?.color},
        'aria-busy': isLoading ? 'true' : undefined,
      },
      attrs.reason !== undefined &&
        m(
          '.pf-memdrill-card__reason',
          m(Icon, {icon: 'auto_awesome'}),
          m('span', attrs.reason),
        ),
      this.renderHeader(attrs, card, slot.error !== undefined),
      slot.error !== undefined
        ? m(
            '.pf-memdrill-card__body',
            m(
              Callout,
              {icon: 'error', intent: Intent.Danger},
              slot.error,
              ' ',
              m(Button, {
                label: 'Try again',
                icon: 'refresh',
                compact: true,
                onclick: attrs.onRetry,
              }),
            ),
          )
        : card === undefined
          ? renderSkeleton()
          : this.renderBody(attrs, card, slot.trend),
    );
  }

  private renderHeader(
    attrs: CardViewAttrs,
    card: Card | undefined,
    hasFailed: boolean,
  ): m.Children {
    const {base} = attrs.scope;
    const explorerHref = card?.explorerHref;
    return m(
      'header.pf-memdrill-card__header',
      m(
        '.pf-memdrill-card__titles',
        m(
          '.pf-memdrill-card__kind',
          card?.kind ?? (hasFailed ? 'Could not load' : 'Loading'),
        ),
        m(
          'h2.pf-memdrill-card__title',
          {
            className: classNames(card?.isCode && 'pf-memdrill-code'),
            title: card?.subtitle,
          },
          card?.title ?? attrs.placeholderTitle,
        ),
        card?.subtitle !== undefined &&
          card.subtitle !== card.title &&
          m('.pf-memdrill-card__subtitle', card.subtitle),
      ),
      card !== undefined &&
        m(
          '.pf-memdrill-card__size',
          m(
            '.pf-memdrill-card__size-row',
            m('span.pf-memdrill-card__bytes', formatBytesIec(card.bytes)),
            card.growth !== undefined &&
              base !== undefined &&
              m(
                'span.pf-memdrill-card__growth',
                {
                  style: {color: deltaColor(card.growth)},
                  title: `Change since #${base.id}`,
                },
                formatDelta(card.growth),
              ),
          ),
          m(
            '.pf-memdrill-card__measure',
            card.measure,
            card.growth !== undefined &&
              base !== undefined &&
              `, change since #${base.id}`,
          ),
        ),
      m(
        '.pf-memdrill-card__actions',
        explorerHref !== undefined &&
          m(Button, {
            icon: 'open_in_new',
            title: 'See every detail in the Memory Explorer',
            compact: true,
            onclick: () => attrs.onOpenExplorer(explorerHref),
          }),
        attrs.onClose !== undefined &&
          m(Button, {
            icon: 'close',
            title: 'Close this card and the ones below',
            compact: true,
            onclick: attrs.onClose,
          }),
      ),
    );
  }

  private renderBody(
    attrs: CardViewAttrs,
    card: Card,
    trend: readonly SizePoint[] | undefined,
  ): m.Children {
    const {scope, traceStart} = attrs;
    return m(
      '.pf-memdrill-card__body',
      card.insight !== undefined &&
        m(
          Callout,
          {icon: 'lightbulb', intent: Intent.Primary},
          renderRich(card.insight),
        ),
      (card.composition !== undefined ||
        card.trend !== undefined ||
        card.image !== undefined ||
        (card.facts?.length ?? 0) > 0) &&
        m(
          '.pf-memdrill-card__glance',
          card.composition !== undefined &&
            m(CompositionChart, {
              composition: card.composition,
              scope,
              traceStart,
              onSnapshots: attrs.onSnapshots,
            }),
          card.trend !== undefined &&
            m(TrendChart, {
              title: card.trend.title,
              points: trend,
              color: card.color,
              scope,
              traceStart,
            }),
          card.image !== undefined &&
            m('.pf-memdrill-image', m(BitmapImage, card.image)),
          card.facts !== undefined &&
            m(
              '.pf-memdrill-facts',
              card.facts.map((f) =>
                m(
                  '.pf-memdrill-fact',
                  m('.pf-memdrill-label', f.label),
                  m('.pf-memdrill-fact__value', f.value),
                  f.detail !== undefined &&
                    m('.pf-memdrill-fact__detail', f.detail),
                ),
              ),
            ),
        ),
      card.split !== undefined &&
        m(
          'section',
          m('.pf-memdrill-label', card.split.title),
          m(ProportionBar, {
            segments: card.split.segments.map((s) => ({
              label: s.label,
              weight: s.bytes,
              color: s.color,
              value: [
                formatBytesIec(s.bytes),
                s.growth !== undefined &&
                  m(
                    'span.pf-memdrill-split-growth',
                    {style: {color: deltaColor(s.growth)}},
                    formatDelta(s.growth),
                  ),
              ],
            })),
          }),
        ),
      card.paths !== undefined &&
        m(
          'section',
          m('.pf-memdrill-label', card.paths.title),
          card.paths.paths.map((p) => renderPath(p, attrs.hrefFor)),
        ),
      card.stack !== undefined && this.renderStack(card.stack),
      card.lists.map((list) => this.renderList(attrs, list)),
      card.fields !== undefined &&
        card.fields.length > 0 &&
        this.renderFields(card.fields, attrs.hrefFor),
      card.caveat !== undefined && m('.pf-memdrill-card__caveat', card.caveat),
    );
  }

  private renderList(attrs: CardViewAttrs, list: OptionList): m.Children {
    const {base} = attrs.scope;
    const {options} = list;
    const comparing = options.some((o) => o.growth !== undefined);
    const hasSeries = options.some((o) => (o.series?.length ?? 0) > 2);
    const rows = this.expanded.has(list.title)
      ? options
      : options.slice(0, COLLAPSED_ROWS);
    const scale = Math.max(1, ...options.map(rankOf));

    return m(
      'section.pf-memdrill-list',
      {className: classNames(!hasSeries && 'pf-memdrill-list--no-series')},
      m(
        '.pf-memdrill-list__header',
        m(
          '.pf-memdrill-label',
          list.title,
          list.help !== undefined && m(HelpTooltip, list.help),
        ),
        hasSeries &&
          m('.pf-memdrill-label.pf-memdrill-list__series', 'Over time'),
        m(
          '.pf-memdrill-label.pf-memdrill-list__num',
          comparing && base !== undefined ? `Since #${base.id}` : 'Size',
        ),
        m(
          '.pf-memdrill-label.pf-memdrill-list__num.pf-memdrill-list__second',
          comparing ? 'Size' : 'Share',
        ),
      ),
      options.length === 0
        ? m('.pf-memdrill-list__empty', 'Nothing here')
        : rows.map((o) =>
            renderOption(attrs, o, {
              comparing,
              hasSeries,
              fraction: Math.max(0, rankOf(o)) / scale,
              share:
                list.total === undefined
                  ? shareOf(o, options)
                  : o.bytes / Math.max(1, list.total),
            }),
          ),
      this.renderExpander(list.title, options.length, COLLAPSED_ROWS),
    );
  }

  private renderExpander(
    key: string,
    count: number,
    collapsedCount: number,
  ): m.Children {
    if (count <= collapsedCount) return undefined;
    const isExpanded = this.expanded.has(key);
    return m(Button, {
      className: 'pf-memdrill-expander',
      label: isExpanded ? 'Show less' : `Show ${count - collapsedCount} more`,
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

  private renderStack(frames: readonly StackFrame[]): m.Children {
    const showRuntime = this.expanded.has('runtime');
    const shown = mergeRepeats(
      frames.filter((f) => showRuntime || f.category !== 'runtime'),
    );
    const hidden = frames.filter((f) => f.category === 'runtime').length;
    const culprit = shown.find(({frame}) => frame.category === 'app');
    return m(
      'section',
      m('.pf-memdrill-label', 'Call stack'),
      m(
        'ol.pf-memdrill-stack',
        shown.map(({frame, times}) =>
          m(
            'li.pf-memdrill-stack__frame',
            {
              className: classNames(
                `pf-memdrill-stack__frame--${frame.category}`,
              ),
            },
            m('span.pf-memdrill-stack__name', {title: frame.name}, frame.name),
            times > 1 && m('span.pf-memdrill-stack__times', `×${times}`),
            culprit?.frame === frame &&
              m(Chip, {
                label: 'Your code',
                intent: Intent.Primary,
                compact: true,
                rounded: true,
              }),
            m(
              'span.pf-memdrill-stack__where',
              frame.source ?? frame.library ?? '',
            ),
          ),
        ),
      ),
      hidden > 0 &&
        m(Button, {
          className: 'pf-memdrill-expander',
          label: showRuntime
            ? 'Hide runtime frames'
            : `Show ${hidden} runtime frames`,
          icon: showRuntime ? 'expand_less' : 'expand_more',
          compact: true,
          onclick: () => {
            if (showRuntime) {
              this.expanded.delete('runtime');
            } else {
              this.expanded.add('runtime');
            }
          },
        }),
    );
  }

  private renderFields(
    fields: readonly ObjectField[],
    hrefFor: (step: Step) => string,
  ): m.Children {
    const shown = this.expanded.has('fields')
      ? fields
      : fields.slice(0, COLLAPSED_FIELDS);
    return m(
      'section',
      m('.pf-memdrill-label', 'Fields'),
      m(
        '.pf-memdrill-fields',
        shown.map((f) => [
          m('span.pf-memdrill-fields__name', f.name),
          f.step !== undefined
            ? m('a.pf-memdrill-fields__value', {href: hrefFor(f.step)}, f.value)
            : m('span.pf-memdrill-fields__value', f.value),
          m(
            'span.pf-memdrill-fields__size',
            f.bytes !== undefined && formatBytesIec(f.bytes),
          ),
        ]),
      ),
      this.renderExpander('fields', fields.length, COLLAPSED_FIELDS),
    );
  }
}

function renderOption(
  attrs: CardViewAttrs,
  option: Option,
  opts: {
    readonly comparing: boolean;
    readonly hasSeries: boolean;
    readonly fraction: number;
    readonly share: number;
  },
): m.Children {
  const {step, growth} = option;
  const isPicked =
    step !== undefined &&
    attrs.pickedStep !== undefined &&
    stepId(step) === stepId(attrs.pickedStep);
  const bar = m(
    '.pf-memdrill-bar',
    m('.pf-memdrill-bar__fill', {style: {width: percent(opts.fraction)}}),
  );
  const cells = [
    m(
      '.pf-memdrill-option__what',
      m('span.pf-memdrill-swatch'),
      m(
        '.pf-memdrill-option__names',
        m(
          '.pf-memdrill-option__label',
          m(
            'span.pf-memdrill-option__text',
            {
              className: classNames(option.isCode && 'pf-memdrill-code'),
              title: fullName(option.step, option.label),
            },
            option.label,
          ),
          option.badge !== undefined &&
            m(Chip, {
              label: option.badge,
              intent: Intent.Warning,
              compact: true,
              rounded: true,
            }),
        ),
        option.detail !== undefined &&
          m('.pf-memdrill-option__detail', option.detail),
      ),
    ),
    opts.hasSeries &&
      m(
        '.pf-memdrill-list__series.pf-memdrill-spark',
        renderSparkline(option.series),
      ),
    m(
      '.pf-memdrill-option__rank',
      bar,
      opts.comparing
        ? m(
            'span.pf-memdrill-option__value',
            {style: {color: deltaColor(growth ?? 0)}},
            formatDelta(growth ?? 0),
          )
        : m('span.pf-memdrill-option__value', formatBytesIec(option.bytes)),
    ),
    m(
      '.pf-memdrill-option__second.pf-memdrill-list__second',
      opts.comparing ? formatBytesIec(option.bytes) : percent(opts.share),
    ),
    m(Icon, {
      className: 'pf-memdrill-option__go',
      icon: step === undefined ? '' : isPicked ? 'south' : 'chevron_right',
    }),
  ];
  const style = {'--pf-memdrill-option': option.color};
  if (step === undefined) {
    return m('.pf-memdrill-option', {style}, cells);
  }
  return m(
    'a.pf-memdrill-option.pf-memdrill-option--link',
    {
      'className': classNames(isPicked && 'pf-memdrill-option--picked'),
      style,
      'href': attrs.hrefFor(step),
      'aria-current': isPicked ? 'true' : undefined,
      'onclick': (e: MouseEvent) => {
        if (!isPicked || e.ctrlKey || e.metaKey || e.shiftKey) return;
        e.preventDefault();
        attrs.onRevisit();
      },
    },
    cells,
  );
}

function renderSparkline(series: readonly number[] | undefined): m.Children {
  if (series === undefined || series.length < 2) return undefined;
  const W = 80;
  const H = 22;
  const max = Math.max(...series, 1);
  const points = series.map((v, i) => {
    const x = (i / (series.length - 1)) * (W - 4) + 2;
    const y = H - 2 - (v / max) * (H - 4);
    return `${x.toFixed(1)},${y.toFixed(1)}`;
  });
  const [lastX, lastY] = points[points.length - 1]!.split(',');
  return m(
    'svg',
    {'width': W, 'height': H, 'aria-hidden': 'true'},
    m('polygon', {points: `2,${H} ${points.join(' ')} ${W - 2},${H}`}),
    m('polyline', {points: points.join(' ')}),
    m('circle', {cx: lastX, cy: lastY, r: 2}),
  );
}

// Consecutive frames with the same name (overloads, inlining) become one.
function mergeRepeats(frames: readonly StackFrame[]) {
  const out: Array<{frame: StackFrame; times: number}> = [];
  for (const frame of frames) {
    const last = out.at(-1);
    if (last !== undefined && last.frame.name === frame.name) {
      last.times++;
    } else {
      out.push({frame, times: 1});
    }
  }
  return out;
}

function renderPath(
  path: RetentionPath,
  hrefFor: (step: Step) => string,
): m.Children {
  const last = path.nodes.length - 1;
  return m(
    '.pf-memdrill-path',
    path.nodes.map((n, i) =>
      m(
        '.pf-memdrill-path__node',
        {
          className: classNames(
            n.isApp && 'pf-memdrill-path__node--app',
            n.isCulprit && 'pf-memdrill-path__node--culprit',
          ),
        },
        m('span.pf-memdrill-path__dot'),
        m(
          '.pf-memdrill-path__text',
          n.step !== undefined
            ? m('a.pf-memdrill-path__class', {href: hrefFor(n.step)}, n.label)
            : m('span.pf-memdrill-path__class', n.label),
          n.field !== undefined && m('span.pf-memdrill-path__field', n.field),
          n.root !== undefined &&
            m('span.pf-memdrill-path__root', `GC root: ${n.root}`),
          n.isCulprit &&
            m(Chip, {
              label: 'Your reference',
              icon: 'content_cut',
              intent: Intent.Warning,
              compact: true,
              rounded: true,
            }),
          i === last &&
            path.count > 1 &&
            m(
              'span.pf-memdrill-path__count',
              `×${path.count.toLocaleString()} · ${formatBytesIec(path.bytes)}`,
            ),
        ),
      ),
    ),
  );
}

function renderRich(text: RichText): m.Children {
  return text.map((t) => (typeof t === 'string' ? t : m('b', t.b)));
}

function renderSkeleton(): m.Children {
  return m(
    '.pf-memdrill-card__body.pf-memdrill-skeleton',
    m('.pf-memdrill-skeleton__line'),
    m('.pf-memdrill-skeleton__block'),
    m('.pf-memdrill-skeleton__line'),
    m('.pf-memdrill-skeleton__line'),
    m('.pf-memdrill-skeleton__line'),
  );
}

interface TrendChartAttrs {
  readonly title: string;
  // Undefined while loading.
  readonly points: readonly SizePoint[] | undefined;
  readonly color: string;
  readonly scope: Scope;
  readonly traceStart: time;
}

class TrendChart implements m.ClassComponent<TrendChartAttrs> {
  view({attrs}: m.CVnode<TrendChartAttrs>): m.Children {
    const {title, points, color, scope, traceStart} = attrs;
    const sizes = points?.map((p) => p.bytes) ?? [];
    const shape = classifyTrend(sizes);
    const info = shape && TREND_INFO[shape];
    return m(
      '.pf-memdrill-chart.pf-memdrill-chart--trend',
      m(
        '.pf-memdrill-chart__header',
        m('.pf-memdrill-label', title),
        info !== undefined &&
          m(
            Tooltip,
            {
              trigger: m(Chip, {
                label: info.label,
                icon: info.icon,
                intent: info.intent,
                compact: true,
                rounded: true,
              }),
            },
            info.meaning,
          ),
      ),
      m(LineChartSvg, {
        data: points && {
          series: [
            {
              name: title,
              color,
              points: points.map((p) => ({
                x: seconds(p.ts, traceStart),
                y: p.bytes,
              })),
            },
          ],
        },
        height: 132,
        stacked: true,
        gridLines: 'horizontal',
        formatXValue: formatSeconds,
        formatYValue: formatBytesIec,
        yAxisMinInterval: byteInterval(sizes),
        markers: snapshotMarkers(scope, traceStart),
        ...timeRange([...scope.clusters, ...(points ?? [])], traceStart),
      }),
    );
  }
}

interface CompositionChartAttrs {
  readonly composition: Composition;
  readonly scope: Scope;
  readonly traceStart: time;
  readonly onSnapshots: (snap: SnapshotSelection) => void;
}

class CompositionChart implements m.ClassComponent<CompositionChartAttrs> {
  view({attrs}: m.CVnode<CompositionChartAttrs>): m.Children {
    const {composition, scope, traceStart, onSnapshots} = attrs;
    const {snapshots, regions} = composition;
    const at = (c: SnapshotCluster) => seconds(c.ts, traceStart);
    const nearest = (x: number) =>
      snapshots.reduce((a, b) =>
        Math.abs(at(b) - x) < Math.abs(at(a) - x) ? b : a,
      );
    const totals = snapshots.map((_, i) =>
      regions.reduce((sum, r) => sum + r.bytes[i]!, 0),
    );
    return m(
      '.pf-memdrill-chart',
      m(
        '.pf-memdrill-chart__header',
        m('.pf-memdrill-label', 'Memory over time'),
        m(
          'span.pf-memdrill-chart__hint',
          'Click to pick a snapshot, drag to compare two',
        ),
      ),
      m(LineChartSvg, {
        data: {
          series: regions.map((r) => ({
            name: r.label,
            color: r.color,
            points: snapshots.map((c, i) => ({x: at(c), y: r.bytes[i]!})),
          })),
        },
        height: 200,
        stacked: true,
        showLegend: true,
        gridLines: 'horizontal',
        formatXValue: formatSeconds,
        formatYValue: formatBytesIec,
        yAxisMinInterval: byteInterval(totals),
        markers: snapshotMarkers(scope, traceStart),
        ...timeRange(scope.clusters, traceStart),
        selection: scope.base && {
          start: Math.min(at(scope.base), at(scope.cur)),
          end: Math.max(at(scope.base), at(scope.cur)),
        },
        onPointClick: (x) => onSnapshots({id: nearest(x).id}),
        onBrush: ({start, end}) => {
          const from = nearest(start);
          const to = nearest(end);
          onSnapshots(
            from.id === to.id ? {id: to.id} : {id: to.id, baseId: from.id},
          );
        },
      }),
    );
  }
}

function seconds(ts: time, start: time): number {
  return Number(ts - start) / 1e9;
}

function formatSeconds(s: number): string {
  return `${s.toFixed(0)}s`;
}

// All charts span all the snapshots, so that they line up from card to card.
function timeRange(points: ReadonlyArray<{readonly ts: time}>, start: time) {
  const times = points.map((p) => seconds(p.ts, start));
  return {xAxisMin: Math.min(...times), xAxisMax: Math.max(...times)};
}

// An axis interval that gives round MiB labels. The chart takes it as a minimum:
// it must not be smaller than the decimal one the chart would pick by itself.
function byteInterval(sizes: readonly number[]): number {
  const max = Math.max(1, ...sizes);
  const interval = niceKbInterval(max / 1024) * 1024;
  const [first = 0, second = 0] = niceRange(0, max).ticks;
  return second - first > interval ? interval * 2 : interval;
}

function snapshotMarkers({cur, base}: Scope, start: time) {
  return [
    ...(base === undefined
      ? []
      : [{x: seconds(base.ts, start), color: 'var(--pf-color-primary)'}]),
    {x: seconds(cur.ts, start), color: 'var(--pf-color-success)'},
  ];
}
