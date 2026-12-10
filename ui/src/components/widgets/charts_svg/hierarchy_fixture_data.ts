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
    cssColor: '#757575',
    children: [
      {
        name: 'Anonymous',
        value: 148 * MIB,
        cssColor: '#4285f4',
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
            cssColor: '#1a73e8',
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
                cssColor: '#4a8df8',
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
                cssColor: '#6ba4fa',
                delta: d(5.1 * MIB),
                children: [],
              },
              {
                name: 'Allocator overhead',
                value: 20 * MIB,
                cssColor: '#a6c8fa',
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
            cssColor: '#f4b400',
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
                cssColor: '#f6c230',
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
                cssColor: '#f8d05e',
                delta: d(-1.4 * MIB),
                children: [],
              },
              {
                name: 'Unreachable / GC',
                value: 11 * MIB,
                cssColor: '#fce49c',
                delta: d(0),
                children: [],
              },
            ],
          },
          {
            name: 'Thread stacks',
            value: 16 * MIB,
            cssColor: '#26c6da',
            delta: d(1.5 * MIB),
            children: [],
          },
          {
            name: 'Other anon',
            value: 10 * MIB,
            cssColor: '#80868b',
            delta: d(0),
            children: [],
          },
        ],
      },
      {
        name: 'File-backed',
        value: 68 * MIB,
        cssColor: '#34a853',
        delta: d(-2.1 * MIB),
        children: [
          {
            name: 'Native libs (.so)',
            value: 29 * MIB,
            cssColor: '#2e7d46',
            delta: d(-1.2 * MIB),
            children: [],
          },
          {
            name: 'Java code (.oat/.dex)',
            value: 21 * MIB,
            cssColor: '#46b966',
            delta: d(-0.9 * MIB),
            children: [],
          },
          {
            name: 'Resources / APK',
            value: 12 * MIB,
            cssColor: '#7cc596',
            delta: d(0),
            children: [],
          },
          {
            name: 'Other files',
            value: 6 * MIB,
            cssColor: '#a8dab5',
            delta: d(0),
            children: [],
          },
        ],
      },
      {
        name: 'Graphics',
        value: 30 * MIB,
        cssColor: '#a142f4',
        delta: d(8.0 * MIB),
        children: [
          {
            name: 'dmabuf / ashmem',
            value: 20 * MIB,
            cssColor: '#b56af6',
            delta: d(6.0 * MIB),
            children: [],
          },
          {
            name: 'GPU driver',
            value: 10 * MIB,
            cssColor: '#cfa0fa',
            delta: d(2.0 * MIB),
            children: [],
          },
        ],
      },
      {
        name: 'Other',
        value: 10 * MIB,
        cssColor: '#9aa0a6',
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
    cssColor: '#5f6368',
    children: [
      {
        name: 'com.example.app',
        value: 64 * MIB,
        cssColor: '#1a73e8',
        children: [
          {
            name: 'media',
            value: 40 * MIB,
            cssColor: '#3b82f6',
            children: [
              {
                name: 'ImageCache',
                value: 26 * MIB,
                cssColor: '#60a5fa',
                children: [
                  {
                    name: 'LruEntry',
                    value: 18 * MIB,
                    cssColor: '#93c5fd',
                    children: [
                      {
                        name: 'Bitmap (1080x1920)',
                        value: 12 * MIB,
                        cssColor: '#bfdbfe',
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
                        cssColor: '#dbeafe',
                        children: [],
                      },
                    ],
                  },
                  {
                    name: 'Metadata',
                    value: 8 * MIB,
                    cssColor: '#7dd3fc',
                    children: [],
                  },
                ],
              },
              {
                name: 'VideoDecoder',
                value: 14 * MIB,
                cssColor: '#38bdf8',
                children: [],
              },
            ],
          },
          {
            name: 'ui',
            value: 24 * MIB,
            cssColor: '#0ea5e9',
            children: [
              {
                name: 'RecyclerView',
                value: 16 * MIB,
                cssColor: '#38bdf8',
                children: [],
              },
              {
                name: 'ComposeSlotTable',
                value: 8 * MIB,
                cssColor: '#7dd3fc',
                children: [],
              },
            ],
          },
        ],
      },
      {
        name: 'android.*',
        value: 24 * MIB,
        cssColor: '#34a853',
        children: [
          {
            name: 'graphics',
            value: 15 * MIB,
            cssColor: '#5bb974',
            children: [],
          },
          {
            name: 'view',
            value: 9 * MIB,
            cssColor: '#81c995',
            children: [],
          },
        ],
      },
      {
        name: 'java.*',
        value: 12 * MIB,
        cssColor: '#f4b400',
        children: [
          {
            name: 'lang.String',
            value: 7 * MIB,
            cssColor: '#f7c948',
            children: [],
          },
          {
            name: 'util.HashMap',
            value: 5 * MIB,
            cssColor: '#fbe08c',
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
  cssColor: '#5f6368',
  children: [
    {
      name: 'Anonymous',
      value: 64 * MIB,
      cssColor: '#4285f4',
      children: [
        {
          name: 'Single giant arena',
          value: 64 * MIB,
          cssColor: '#6ba4fa',
          children: [
            {
              name: 'DirectByteBuffer',
              value: 48 * MIB,
              cssColor: '#93c5fd',
              children: [],
            },
            {
              name: 'Remaining',
              value: 16 * MIB,
              cssColor: '#dbeafe',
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
  cssColor: '#757575',
  children: [
    {
      name: 'Primary Heap Arena (dominant)',
      value: 96 * MIB,
      cssColor: '#4285f4',
      children: [],
    },
    ...Array.from({length: 18}, (_, i) => {
      const palette = [
        '#34a853',
        '#f4b400',
        '#a142f4',
        '#ea4335',
        '#26c6da',
        '#ff7043',
      ];
      return {
        name: `lib_module_${String(i + 1).padStart(2, '0')}_with_a_very_long_library_name.so`,
        value: (3.8 - i * 0.14) * MIB,
        cssColor: palette[i % palette.length] ?? '#80868b',
        children: [],
      };
    }),
  ],
};

export const DUPLICATE_NAMES_AND_CONTRAST_DATA: HierarchySegment = {
  name: 'Duplicate & Contrast Test',
  value: 100 * MIB,
  cssColor: '#5f6368',
  children: [
    {
      name: 'Shared Bucket',
      value: 35 * MIB,
      cssColor: '#111827', // Very dark -> expects light label text
      children: [
        {name: 'Worker', value: 20 * MIB, cssColor: '#1f2937', children: []},
        {name: 'Worker', value: 15 * MIB, cssColor: '#374151', children: []},
      ],
    },
    {
      name: 'Shared Bucket',
      value: 35 * MIB,
      cssColor: '#fef08a', // Very light -> expects dark label text
      children: [
        {name: 'Buffer', value: 20 * MIB, cssColor: '#fde047', children: []},
        {name: 'Buffer', value: 15 * MIB, cssColor: '#fef9c3', children: []},
      ],
    },
    {
      name: 'Short Hex & Var',
      value: 30 * MIB,
      cssColor: '#0af', // 3-digit hex
      children: [
        {
          name: 'CSS Var Color',
          value: 15 * MIB,
          cssColor: 'var(--pf-color-primary)',
          children: [],
        },
        {
          name: 'White-ish',
          value: 15 * MIB,
          cssColor: '#f3f4f6',
          children: [],
        },
      ],
    },
  ],
};

export const EMPTY_HIERARCHY_DATA: HierarchySegment = {
  name: 'Empty Process',
  value: 0,
  cssColor: '#757575',
  children: [],
};

export const MINIMAL_SWITCH_DATA: HierarchySegment = {
  name: 'Resident + swap',
  value: 148 * MIB,
  cssColor: '#757575',
  children: [
    {
      name: 'Anonymous',
      value: 148 * MIB,
      cssColor: '#4285f4',
      children: [
        {
          name: 'Other anon',
          value: 148 * MIB,
          cssColor: '#80868b',
          children: [],
        },
      ],
    },
  ],
};
