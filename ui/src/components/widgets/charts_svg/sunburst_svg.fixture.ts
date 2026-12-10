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

// Component harness fixtures for SunburstSvg. Only bundled into the component
// harness (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import {
  type FixtureArgs,
  type FixtureModule,
  record,
} from '../../../component_harness/registry';
import {Button, ButtonVariant} from '../../../widgets/button';
import {
  DUPLICATE_NAMES_AND_CONTRAST_DATA,
  EMPTY_HIERARCHY_DATA,
  fmtBytes,
  makeDeepHierarchyData,
  makeMemoryBreakdownData,
  MANY_TINY_ITEMS_DATA,
  MIB,
  MINIMAL_SWITCH_DATA,
  parseOptionalNumber,
  SINGLE_CHAIN_DATA,
  wrapFixture,
} from './hierarchy_fixture_data';
import {
  type SunburstSegment,
  SunburstSvg,
  type SunburstSvgAttrs,
} from './sunburst_svg';

const UNACCOUNTED_REMAINDER_DATA: SunburstSegment = {
  name: 'Total RSS',
  value: 200 * MIB,
  cssColor: '#757575',
  children: [
    {
      name: 'Native (partially profiled)',
      value: 100 * MIB,
      cssColor: '#4285f4',
      // Children sum to 55 MiB out of 100 MiB, leaving 45 MiB empty gap in the
      // outer ring to visually show unaccounted memory.
      children: [
        {name: 'libfoo.so', value: 35 * MIB, cssColor: '#6ba4fa', children: []},
        {name: 'libbar.so', value: 20 * MIB, cssColor: '#93c5fd', children: []},
      ],
    },
    {
      name: 'Java (partially profiled)',
      value: 60 * MIB,
      cssColor: '#f4b400',
      // Children sum to 36 MiB out of 60 MiB.
      children: [
        {
          name: 'Reachable',
          value: 36 * MIB,
          cssColor: '#f7c948',
          children: [],
        },
      ],
    },
    // Top-level children sum to 160 MiB out of 200 MiB root total.
  ],
};

function makeSunburst(
  args: FixtureArgs,
  attrs: Partial<SunburstSvgAttrs> & {readonly data: SunburstSegment},
): m.Children {
  return m(SunburstSvg, {
    formatValue: fmtBytes,
    size: parseOptionalNumber(args.size),
    maxVisibleDepth: parseOptionalNumber(args.maxVisibleDepth),
    onSegmentClick: (seg) => record({click: seg.name, value: seg.value}),
    ...attrs,
  });
}

export default {
  // Full 3-level memory breakdown with rich tooltips, legend row slots, and
  // synchronized side legend.
  memory_breakdown: (args) =>
    wrapFixture(args.width ?? '960px', () =>
      makeSunburst(args, {data: makeMemoryBreakdownData(false, record)}),
    ),

  // Same hierarchy with signed delta badges in the legend (compare mode).
  with_deltas: (args) =>
    wrapFixture(args.width ?? '960px', () =>
      makeSunburst(args, {data: makeMemoryBreakdownData(true, record)}),
    ),

  // 6-level deep tree with maxVisibleDepth=3 so outer slices show dashed
  // "has hidden children" strokes and clicking drills deeper via breadcrumbs.
  deep_hierarchy: (args) =>
    wrapFixture(args.width ?? '960px', () =>
      makeSunburst(args, {
        data: makeDeepHierarchyData(record),
        maxVisibleDepth: parseOptionalNumber(args.maxVisibleDepth) ?? 3,
      }),
    ),

  // Standalone SVG sunburst without the synchronized side legend.
  no_legend: (args) =>
    wrapFixture(args.width ?? '420px', () =>
      makeSunburst(args, {
        data: makeMemoryBreakdownData(false, record),
        showLegend: false,
      }),
    ),

  // Static non-zoomable sunburst (clicking only invokes onSegmentClick).
  non_zoomable: (args) =>
    wrapFixture(args.width ?? '960px', () =>
      makeSunburst(args, {
        data: makeMemoryBreakdownData(false, record),
        zoomable: false,
      }),
    ),

  // 100% single-child full-circle rings (exercises the 2x180° SVG arc split).
  single_full_circle: (args) =>
    wrapFixture(args.width ?? '960px', () =>
      makeSunburst(args, {data: SINGLE_CHAIN_DATA}),
    ),

  // Parents whose value exceeds the sum of their children, leaving empty gaps
  // in outer rings for unaccounted memory.
  unaccounted_remainder: (args) =>
    wrapFixture(args.width ?? '960px', () =>
      makeSunburst(args, {data: UNACCOUNTED_REMAINDER_DATA}),
    ),

  // One large slice plus many small slivers (tests label angle thresholds,
  // truncation, and legend scroll overflow).
  many_tiny_slices: (args) =>
    wrapFixture(args.width ?? '960px', () =>
      makeSunburst(args, {data: MANY_TINY_ITEMS_DATA}),
    ),

  // Duplicate sibling names + extreme dark/light/3-hex/CSS-var colors to test
  // key disambiguation and label contrast calculation.
  duplicate_names_and_contrast: (args) =>
    wrapFixture(args.width ?? '960px', () =>
      makeSunburst(args, {data: DUPLICATE_NAMES_AND_CONTRAST_DATA}),
    ),

  // Compact diameter in a narrow wrapping container.
  compact_narrow: (args) =>
    wrapFixture(args.width ?? '360px', () =>
      makeSunburst(args, {
        data: makeMemoryBreakdownData(false, record),
        size: parseOptionalNumber(args.size) ?? 220,
      }),
    ),

  // Empty / zero-value root.
  empty: (args) =>
    wrapFixture(args.width ?? '420px', () =>
      makeSunburst(args, {data: EMPTY_HIERARCHY_DATA}),
    ),

  // Interactive snapshot switcher to test resolveZoomTrail preservation and
  // fallback when underlying tree data changes while zoomed in.
  dynamic_data_switch: (args) => {
    let variant: 'full' | 'deltas' | 'minimal' = 'full';

    return {
      view: () => {
        const data =
          variant === 'full'
            ? makeMemoryBreakdownData(false, record)
            : variant === 'deltas'
              ? makeMemoryBreakdownData(true, record)
              : MINIMAL_SWITCH_DATA;
        return m(
          '',
          {
            style: {
              width: args.width ?? '960px',
              padding: '16px',
              boxSizing: 'border-box',
            },
          },
          [
            m(
              '',
              {style: {display: 'flex', gap: '8px', marginBottom: '12px'}},
              [
                m(Button, {
                  label: 'Full breakdown',
                  variant:
                    variant === 'full'
                      ? ButtonVariant.Filled
                      : ButtonVariant.Outlined,
                  onclick: () => {
                    variant = 'full';
                    record({switchData: variant});
                  },
                }),
                m(Button, {
                  label: 'With deltas',
                  variant:
                    variant === 'deltas'
                      ? ButtonVariant.Filled
                      : ButtonVariant.Outlined,
                  onclick: () => {
                    variant = 'deltas';
                    record({switchData: variant});
                  },
                }),
                m(Button, {
                  label: 'Minimal (drops Native/Java)',
                  variant:
                    variant === 'minimal'
                      ? ButtonVariant.Filled
                      : ButtonVariant.Outlined,
                  onclick: () => {
                    variant = 'minimal';
                    record({switchData: variant});
                  },
                }),
              ],
            ),
            makeSunburst(args, {data}),
          ],
        );
      },
    };
  },
} satisfies FixtureModule;
