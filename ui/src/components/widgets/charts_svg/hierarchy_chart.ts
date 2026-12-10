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

// Shared types, color/text/animation helpers, and interactive chrome
// (breadcrumbs, synchronized breakdown legend, cursor tooltip) for
// hierarchical proportional SVG charts (e.g. SunburstSvg, TreemapSvg).

import m from 'mithril';
import {classNames} from '../../../base/classnames';
import {CursorTooltip} from '../../../widgets/cursor_tooltip';
import {Icon} from '../../../widgets/icon';
import {PopupPosition} from '../../../widgets/popup';
import './hierarchy_chart.scss';

const TOOLTIP_OFFSET_PX = 14;

export interface HierarchySegment {
  // Optional stable key to disambiguate siblings that share the same display
  // name. Falls back to `name`.
  readonly key?: string;
  readonly name: string;
  readonly value: number;
  readonly cssColor: string;
  readonly children: readonly HierarchySegment[];
  // Optional signed delta badge displayed inline in the synchronized legend
  // (e.g. when comparing two snapshots).
  readonly delta?: m.Children;
  // Optional rich tooltip body. When omitted a default tooltip is shown with
  // the name, formatted value, and share.
  readonly tooltip?: m.Children;
  // Optional Mithril content rendered in a slot to the right of this segment's
  // legend row (e.g. compact Buttons, PopupMenus, or links).
  readonly rightContent?: m.Children;
}

export function segmentKey(
  seg: HierarchySegment,
  index: number,
  dup: boolean,
): string {
  const base = seg.key ?? seg.name;
  return dup ? `${base}#${index}` : base;
}

export function parseHexColor(c: string): [number, number, number] | undefined {
  const short = /^#([0-9a-f])([0-9a-f])([0-9a-f])$/i.exec(c);
  if (short !== null) {
    const r = short[1] ?? '0';
    const g = short[2] ?? '0';
    const b = short[3] ?? '0';
    return [parseInt(r + r, 16), parseInt(g + g, 16), parseInt(b + b, 16)];
  }
  const long = /^#([0-9a-f]{2})([0-9a-f]{2})([0-9a-f]{2})$/i.exec(c);
  if (long !== null) {
    return [
      parseInt(long[1] ?? '00', 16),
      parseInt(long[2] ?? '00', 16),
      parseInt(long[3] ?? '00', 16),
    ];
  }
  return undefined;
}

export function isLightColor(bg: string): boolean {
  const rgb = parseHexColor(bg);
  if (rgb === undefined) return true;
  const [r, g, b] = rgb;
  const luminance = (0.299 * r + 0.587 * g + 0.114 * b) / 255;
  return luminance > 0.62;
}

export function contrastLabelFill(bg: string): string {
  return isLightColor(bg) ? 'rgba(0, 0, 0, 0.84)' : 'rgba(255, 255, 255, 0.96)';
}

export function contrastSubLabelFill(bg: string): string {
  return isLightColor(bg) ? 'rgba(0, 0, 0, 0.65)' : 'rgba(255, 255, 255, 0.82)';
}

export function truncateLabel(
  text: string,
  maxChars: number,
  minChars = 2,
): string {
  if (maxChars <= minChars) return '';
  if (text.length <= maxChars) return text;
  return `${text.slice(0, maxChars - 1)}…`;
}

export function easeOutCubic(t: number): number {
  const inv = 1 - t;
  return 1 - inv * inv * inv;
}

export function prefersReducedMotion(): boolean {
  return (
    typeof window !== 'undefined' &&
    typeof window.matchMedia === 'function' &&
    window.matchMedia('(prefers-reduced-motion: reduce)').matches
  );
}

export function defaultHierarchyFormatValue(v: number): string {
  if (v >= 1e9) return `${(v / 1e9).toFixed(2)}G`;
  if (v >= 1e6) return `${(v / 1e6).toFixed(2)}M`;
  if (v >= 1e3) return `${(v / 1e3).toFixed(1)}K`;
  return v.toLocaleString();
}

export interface HierarchyBreadcrumbsAttrs {
  readonly trail: readonly HierarchySegment[];
  readonly onSelectCrumb: (idx: number) => void;
  readonly onReset: () => void;
}

export const HierarchyBreadcrumbs: m.Component<HierarchyBreadcrumbsAttrs> = {
  view({attrs}) {
    const {trail, onSelectCrumb, onReset} = attrs;
    if (trail.length <= 1) return undefined;

    return m('.pf-hierarchy-chart__crumbs', [
      trail.map((seg, idx) => {
        const isLast = idx === trail.length - 1;
        return m(
          'span.pf-hierarchy-chart__crumb-item',
          {key: `${idx}-${seg.key ?? seg.name}`},
          [
            idx > 0 &&
              m(Icon, {
                icon: 'chevron_right',
                className: 'pf-hierarchy-chart__crumb-sep',
              }),
            m(
              'button.pf-hierarchy-chart__crumb',
              {
                type: 'button',
                disabled: isLast,
                className: classNames(
                  isLast && 'pf-hierarchy-chart__crumb--current',
                ),
                onclick: () => onSelectCrumb(idx),
              },
              seg.name,
            ),
          ],
        );
      }),
      m(
        '.pf-hierarchy-chart__crumb-tail',
        m(
          'button.pf-hierarchy-chart__crumb-reset',
          {
            type: 'button',
            onclick: onReset,
          },
          'Reset zoom',
        ),
      ),
    ]);
  },
};

export interface HierarchyLegendChild {
  readonly id: string;
  readonly seg: HierarchySegment;
  readonly displayShare: number;
  readonly isHovered: boolean;
  readonly canZoom: boolean;
  readonly onHover: (hovered: boolean) => void;
  readonly onActivate: () => void;
}

export interface HierarchyLegendItem {
  readonly id: string;
  readonly seg: HierarchySegment;
  readonly barShare: number;
  readonly displayShare: number;
  readonly isHovered: boolean;
  readonly canZoom: boolean;
  readonly onHover: (hovered: boolean) => void;
  readonly onActivate: () => void;
  readonly children: readonly HierarchyLegendChild[];
}

export interface HierarchyLegendAttrs {
  readonly items: readonly HierarchyLegendItem[];
  readonly formatValue: (value: number) => string;
  readonly className?: string;
}

export const HierarchyLegend: m.Component<HierarchyLegendAttrs> = {
  view({attrs}) {
    const {items, formatValue, className} = attrs;
    if (items.length === 0) return undefined;

    return m('.pf-hierarchy-chart__legend', {className}, [
      items.map((item) =>
        m('.pf-hierarchy-chart__legend-group', {key: item.id}, [
          m('.pf-hierarchy-chart__legend-item', [
            m(
              'button.pf-hierarchy-chart__legend-row.pf-hierarchy-chart__legend-row--parent',
              {
                type: 'button',
                className: classNames(
                  item.isHovered && 'pf-hierarchy-chart__legend-row--active',
                  item.canZoom && 'pf-hierarchy-chart__legend-row--zoomable',
                ),
                onmouseenter: () => item.onHover(true),
                onmouseleave: () => item.onHover(false),
                onclick: item.onActivate,
              },
              [
                m('span.pf-hierarchy-chart__swatch', {
                  style: {background: item.seg.cssColor},
                }),
                m('span.pf-hierarchy-chart__legend-name', item.seg.name),
                m(
                  'span.pf-hierarchy-chart__legend-bar',
                  m('span.pf-hierarchy-chart__legend-bar-fill', {
                    style: {
                      width: `${Math.min(100, Math.max(2, item.barShare * 100)).toFixed(1)}%`,
                      background: item.seg.cssColor,
                    },
                  }),
                ),
                m(
                  'span.pf-hierarchy-chart__legend-val',
                  formatValue(item.seg.value),
                ),
                item.seg.delta !== undefined &&
                  m('span.pf-hierarchy-chart__legend-delta', item.seg.delta),
                m(
                  'span.pf-hierarchy-chart__legend-pct',
                  `${(item.displayShare * 100).toFixed(1)}%`,
                ),
                item.canZoom &&
                  m(Icon, {
                    icon: 'chevron_right',
                    className: 'pf-hierarchy-chart__legend-chevron',
                  }),
              ],
            ),
            item.seg.rightContent !== undefined &&
              m('.pf-hierarchy-chart__legend-slot', item.seg.rightContent),
          ]),
          item.children.length > 0 &&
            m(
              '.pf-hierarchy-chart__legend-children',
              item.children.map((child) =>
                m('.pf-hierarchy-chart__legend-item', {key: child.id}, [
                  m(
                    'button.pf-hierarchy-chart__legend-row.pf-hierarchy-chart__legend-row--child',
                    {
                      type: 'button',
                      className: classNames(
                        child.isHovered &&
                          'pf-hierarchy-chart__legend-row--active',
                        child.canZoom &&
                          'pf-hierarchy-chart__legend-row--zoomable',
                      ),
                      onmouseenter: () => child.onHover(true),
                      onmouseleave: () => child.onHover(false),
                      onclick: child.onActivate,
                    },
                    [
                      m(
                        'span.pf-hierarchy-chart__swatch.pf-hierarchy-chart__swatch--sm',
                        {
                          style: {background: child.seg.cssColor},
                        },
                      ),
                      m('span.pf-hierarchy-chart__legend-name', child.seg.name),
                      m(
                        'span.pf-hierarchy-chart__legend-val',
                        formatValue(child.seg.value),
                      ),
                      child.seg.delta !== undefined &&
                        m(
                          'span.pf-hierarchy-chart__legend-delta',
                          child.seg.delta,
                        ),
                      m(
                        'span.pf-hierarchy-chart__legend-pct',
                        `${(child.displayShare * 100).toFixed(1)}%`,
                      ),
                      child.canZoom &&
                        m(Icon, {
                          icon: 'chevron_right',
                          className: 'pf-hierarchy-chart__legend-chevron',
                        }),
                    ],
                  ),
                  child.seg.rightContent !== undefined &&
                    m(
                      '.pf-hierarchy-chart__legend-slot',
                      child.seg.rightContent,
                    ),
                ]),
              ),
            ),
        ]),
      ),
    ]);
  },
};

export interface HierarchyTooltipAttrs {
  readonly seg: HierarchySegment;
  readonly share: number;
  readonly formatValue: (value: number) => string;
  readonly hint?: string;
}

export const HierarchyTooltip: m.Component<HierarchyTooltipAttrs> = {
  view({attrs}) {
    const {seg, share, formatValue, hint} = attrs;
    return m(
      CursorTooltip,
      {
        position: PopupPosition.BottomStart,
        offset: TOOLTIP_OFFSET_PX,
        skidOffset: TOOLTIP_OFFSET_PX,
      },
      m('.pf-hierarchy-tooltip', [
        seg.tooltip ?? [
          m('.pf-hierarchy-tooltip__name', seg.name),
          m(
            '.pf-hierarchy-tooltip__value',
            `${formatValue(seg.value)} · ${(share * 100).toFixed(1)}%`,
          ),
        ],
        hint !== undefined && m('.pf-hierarchy-tooltip__hint', hint),
      ]),
    );
  },
};
