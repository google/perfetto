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

// Shared datasets and helpers for hierarchical SVG chart component harness
// fixtures (SunburstSvg, TreemapSvg). Only imported by *.fixture.ts files.

import m from 'mithril';
import {Button, ButtonVariant} from '../../../widgets/button';
import type {HierarchySegment} from './hierarchy_chart';

export const KIB = 1024;
export const MIB = 1024 * 1024;

export function fmtBytes(bytes: number): string {
  const abs = Math.abs(bytes);
  if (abs >= MIB) return `${(bytes / MIB).toFixed(1)} MiB`;
  if (abs >= KIB) return `${(bytes / KIB).toFixed(1)} KiB`;
  return `${bytes} B`;
}

export function deltaBadge(deltaBytes: number): m.Children {
  const sign = deltaBytes > 0 ? '+' : '';
  const color =
    deltaBytes > 0
      ? 'var(--pf-color-danger)'
      : deltaBytes < 0
        ? 'var(--pf-color-success)'
        : 'var(--pf-color-text-muted)';
  return m('span', {style: {color}}, `${sign}${fmtBytes(deltaBytes)}`);
}

export function parseOptionalNumber(
  raw: string | undefined,
): number | undefined {
  if (raw === undefined) return undefined;
  const n = Number(raw);
  return Number.isFinite(n) ? n : undefined;
}

export function wrapFixture(
  width: string,
  render: () => m.Children,
): m.Component {
  return {
    view: () =>
      m(
        '',
        {
          style: {
            width,
            padding: '16px',
            boxSizing: 'border-box',
          },
        },
        render(),
      ),
  };
}

export function makeMemoryBreakdownData(
  withDeltas: boolean,
  onAction: (event: unknown) => void,
): HierarchySegment {
  const d = (v: number) => (withDeltas ? deltaBadge(v) : undefined);
  return {
    name: 'Resident + swap',
    value: 256 * MIB,
    children: [
      {
        name: 'Anonymous',
        value: 148 * MIB,
        color: 'var(--pf-chart-color-1)',
        delta: d(24.5 * MIB),
        rightContent: m(Button, {
          icon: 'table_rows',
          tooltip: 'Inspect smaps',
          variant: ButtonVariant.Minimal,
          onclick: () => onAction({action: 'open-smaps', segment: 'Anonymous'}),
        }),
        children: [
          {
            name: 'Native heap',
            value: 76 * MIB,
            color: 'var(--pf-chart-color-8)',
            delta: d(18.2 * MIB),
            rightContent: [
              m(Button, {
                icon: 'local_fire_department',
                tooltip: 'Native flamegraph',
                variant: ButtonVariant.Minimal,
                onclick: () =>
                  onAction({action: 'open-native', segment: 'Native heap'}),
              }),
              m(Button, {
                icon: 'timeline',
                tooltip: 'Show in timeline',
                variant: ButtonVariant.Minimal,
                onclick: () =>
                  onAction({action: 'timeline', segment: 'Native heap'}),
              }),
            ],
            children: [
              {
                name: 'libhwui.so',
                value: 34 * MIB,
                delta: d(12.4 * MIB),
                tooltip: [
                  m('.pf-hierarchy-tooltip__name', 'libhwui.so'),
                  m(
                    '.pf-hierarchy-tooltip__value',
                    '34.0 MiB · 13.3% of total',
                  ),
                  m('.pf-hierarchy-tooltip__stack', [
                    m('div', 'android::uirenderer::SkiaPipeline::render'),
                    m('div', 'SkBitmap::allocPixels'),
                    m('div', 'scudo::Allocator::allocate'),
                  ]),
                ],
                rightContent: m(Button, {
                  icon: 'filter_list',
                  tooltip: 'Filter libhwui.so',
                  variant: ButtonVariant.Minimal,
                  onclick: () =>
                    onAction({action: 'filter-lib', lib: 'libhwui.so'}),
                }),
                children: [],
              },
              {
                name: 'libskia.so',
                value: 22 * MIB,
                delta: d(5.1 * MIB),
                children: [],
              },
              {
                name: 'Allocator overhead',
                value: 20 * MIB,
                delta: d(0.7 * MIB),
                tooltip: [
                  m('.pf-hierarchy-tooltip__name', 'Allocator overhead'),
                  m('.pf-hierarchy-tooltip__value', '20.0 MiB'),
                  m(
                    '.pf-hierarchy-tooltip__desc',
                    'Resident native memory not attributed to active profiler ' +
                      'allocations (metadata, fragmentation, pre-trace allocs).',
                  ),
                ],
                children: [],
              },
            ],
          },
          {
            name: 'Java heap',
            value: 46 * MIB,
            color: 'var(--pf-chart-color-3)',
            delta: d(4.8 * MIB),
            rightContent: m(Button, {
              icon: 'donut_large',
              tooltip: 'Open Java Heap',
              variant: ButtonVariant.Minimal,
              onclick: () =>
                onAction({action: 'open-java', segment: 'Java heap'}),
            }),
            children: [
              {
                name: 'Bitmaps',
                value: 21 * MIB,
                delta: d(6.2 * MIB),
                rightContent: m(Button, {
                  icon: 'photo_library',
                  tooltip: 'Open Bitmap Gallery',
                  variant: ButtonVariant.Minimal,
                  onclick: () => onAction({action: 'open-bitmaps'}),
                }),
                children: [],
              },
              {
                name: 'Strings & arrays',
                value: 14 * MIB,
                delta: d(-1.4 * MIB),
                children: [],
              },
              {
                name: 'Unreachable / GC',
                value: 11 * MIB,
                delta: d(0),
                children: [],
              },
            ],
          },
          {
            name: 'Thread stacks',
            value: 16 * MIB,
            color: 'var(--pf-chart-color-6)',
            delta: d(1.5 * MIB),
            children: [],
          },
          {
            name: 'Other anon',
            value: 10 * MIB,
            color: 'var(--pf-chart-color-neutral)',
            delta: d(0),
            children: [],
          },
        ],
      },
      {
        name: 'File-backed',
        value: 68 * MIB,
        color: 'var(--pf-chart-color-4)',
        delta: d(-2.1 * MIB),
        children: [
          {
            name: 'Native libs (.so)',
            value: 29 * MIB,
            delta: d(-1.2 * MIB),
            children: [],
          },
          {
            name: 'Java code (.oat/.dex)',
            value: 21 * MIB,
            delta: d(-0.9 * MIB),
            children: [],
          },
          {
            name: 'Resources / APK',
            value: 12 * MIB,
            delta: d(0),
            children: [],
          },
          {
            name: 'Other files',
            value: 6 * MIB,
            delta: d(0),
            children: [],
          },
        ],
      },
      {
        name: 'Graphics',
        value: 30 * MIB,
        color: 'var(--pf-chart-color-7)',
        delta: d(8.0 * MIB),
        children: [
          {
            name: 'dmabuf / ashmem',
            value: 20 * MIB,
            delta: d(6.0 * MIB),
            children: [],
          },
          {
            name: 'GPU driver',
            value: 10 * MIB,
            delta: d(2.0 * MIB),
            children: [],
          },
        ],
      },
      {
        name: 'Other',
        value: 10 * MIB,
        color: 'var(--pf-chart-color-neutral)',
        delta: d(-0.5 * MIB),
        children: [],
      },
    ],
  };
}

export function makeDeepHierarchyData(
  onAction: (event: unknown) => void,
): HierarchySegment {
  return {
    name: 'Java Heap',
    value: 100 * MIB,
    children: [
      {
        name: 'com.example.app',
        value: 64 * MIB,
        children: [
          {
            name: 'media',
            value: 40 * MIB,
            children: [
              {
                name: 'ImageCache',
                value: 26 * MIB,
                children: [
                  {
                    name: 'LruEntry',
                    value: 18 * MIB,
                    children: [
                      {
                        name: 'Bitmap (1080x1920)',
                        value: 12 * MIB,
                        rightContent: m(Button, {
                          icon: 'photo_library',
                          tooltip: 'Inspect Bitmap',
                          variant: ButtonVariant.Minimal,
                          onclick: () => onAction({action: 'inspect-bitmap'}),
                        }),
                        children: [],
                      },
                      {
                        name: 'Bitmap (512x512)',
                        value: 6 * MIB,
                        children: [],
                      },
                    ],
                  },
                  {
                    name: 'Metadata',
                    value: 8 * MIB,
                    children: [],
                  },
                ],
              },
              {
                name: 'VideoDecoder',
                value: 14 * MIB,
                children: [],
              },
            ],
          },
          {
            name: 'ui',
            value: 24 * MIB,
            children: [
              {
                name: 'RecyclerView',
                value: 16 * MIB,
                children: [],
              },
              {
                name: 'ComposeSlotTable',
                value: 8 * MIB,
                children: [],
              },
            ],
          },
        ],
      },
      {
        name: 'android.*',
        value: 24 * MIB,
        children: [
          {
            name: 'graphics',
            value: 15 * MIB,
            children: [],
          },
          {
            name: 'view',
            value: 9 * MIB,
            children: [],
          },
        ],
      },
      {
        name: 'java.*',
        value: 12 * MIB,
        children: [
          {
            name: 'lang.String',
            value: 7 * MIB,
            children: [],
          },
          {
            name: 'util.HashMap',
            value: 5 * MIB,
            children: [],
          },
        ],
      },
    ],
  };
}

export const SINGLE_CHAIN_DATA: HierarchySegment = {
  name: 'Process',
  value: 64 * MIB,
  children: [
    {
      name: 'Anonymous',
      value: 64 * MIB,
      children: [
        {
          name: 'Single giant arena',
          value: 64 * MIB,
          children: [
            {
              name: 'DirectByteBuffer',
              value: 48 * MIB,
              children: [],
            },
            {
              name: 'Remaining',
              value: 16 * MIB,
              children: [],
            },
          ],
        },
      ],
    },
  ],
};

export const MANY_TINY_ITEMS_DATA: HierarchySegment = {
  name: 'All Mappings',
  value: 150 * MIB,
  children: [
    {
      name: 'Primary Heap Arena (dominant)',
      value: 96 * MIB,
      children: [],
    },
    ...Array.from({length: 18}, (_, i) => ({
      name: `lib_module_${String(i + 1).padStart(2, '0')}_with_a_very_long_library_name.so`,
      value: (3.8 - i * 0.14) * MIB,
      children: [],
    })),
  ],
};

export const DUPLICATE_NAMES_AND_CONTRAST_DATA: HierarchySegment = {
  name: 'Duplicate & Contrast Test',
  value: 100 * MIB,
  children: [
    {
      name: 'Shared Bucket',
      value: 35 * MIB,
      color: 'var(--pf-chart-color-8)',
      children: [
        {name: 'Worker', value: 20 * MIB, children: []},
        {name: 'Worker', value: 15 * MIB, children: []},
      ],
    },
    {
      name: 'Shared Bucket',
      value: 35 * MIB,
      color: 'var(--pf-chart-color-3)',
      children: [
        {name: 'Buffer', value: 20 * MIB, children: []},
        {name: 'Buffer', value: 15 * MIB, children: []},
      ],
    },
    {
      name: 'Theme Tokens',
      value: 30 * MIB,
      color: 'var(--pf-chart-color-6)',
      children: [
        {
          name: 'Primary Token',
          value: 15 * MIB,
          color: 'var(--pf-color-primary)',
          children: [],
        },
        {
          name: 'Neutral Token',
          value: 15 * MIB,
          color: 'var(--pf-chart-color-neutral)',
          children: [],
        },
      ],
    },
  ],
};

export const EMPTY_HIERARCHY_DATA: HierarchySegment = {
  name: 'Empty Process',
  value: 0,
  children: [],
};

export const MINIMAL_SWITCH_DATA: HierarchySegment = {
  name: 'Resident + swap',
  value: 148 * MIB,
  children: [
    {
      name: 'Anonymous',
      value: 148 * MIB,
      color: 'var(--pf-chart-color-1)',
      children: [
        {
          name: 'Other anon',
          value: 148 * MIB,
          color: 'var(--pf-chart-color-neutral)',
          children: [],
        },
      ],
    },
  ],
};
