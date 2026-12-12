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

// Component harness fixtures for TreemapSvg. Only bundled into the component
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
  MINIMAL_SWITCH_DATA,
  parseOptionalNumber,
  SINGLE_CHAIN_DATA,
  wrapFixture,
} from './hierarchy_fixture_data';
import {
  type TreemapSegment,
  TreemapSvg,
  type TreemapSvgAttrs,
} from './treemap_svg';

function makeTreemap(
  args: FixtureArgs,
  attrs: Partial<TreemapSvgAttrs> & {readonly data: TreemapSegment},
): m.Children {
  return m(TreemapSvg, {
    formatValue: fmtBytes,
    width: parseOptionalNumber(args.svgWidth),
    height: parseOptionalNumber(args.height),
    maxVisibleDepth: parseOptionalNumber(args.maxVisibleDepth),
    onSegmentClick: (seg) => record({click: seg.name, value: seg.value}),
    ...attrs,
  });
}

export default {
  // Full 3-level memory breakdown with nested group headers, rich tooltips,
  // legend row slots, and synchronized side legend.
  memory_breakdown: (args) =>
    wrapFixture(args.width ?? '1080px', () =>
      makeTreemap(args, {data: makeMemoryBreakdownData(false, record)}),
    ),

  // Same hierarchy with signed delta badges in the legend (compare mode).
  with_deltas: (args) =>
    wrapFixture(args.width ?? '1180px', () =>
      makeTreemap(args, {data: makeMemoryBreakdownData(true, record)}),
    ),

  // 6-level deep tree with maxVisibleDepth=3 to exercise nested subgroup
  // headers and multi-level zoom breadcrumbs.
  deep_hierarchy: (args) =>
    wrapFixture(args.width ?? '1040px', () =>
      makeTreemap(args, {
        data: makeDeepHierarchyData(record),
        maxVisibleDepth: parseOptionalNumber(args.maxVisibleDepth) ?? 3,
      }),
    ),

  // Flat single-depth treemap (maxVisibleDepth=1, no nested group headers).
  flat_single_depth: (args) =>
    wrapFixture(args.width ?? '1040px', () =>
      makeTreemap(args, {
        data: makeMemoryBreakdownData(false, record),
        maxVisibleDepth: 1,
      }),
    ),

  // Standalone SVG treemap card without the synchronized side legend.
  no_legend: (args) =>
    wrapFixture(args.width ?? '640px', () =>
      makeTreemap(args, {
        data: makeMemoryBreakdownData(false, record),
        showLegend: false,
      }),
    ),

  // Static non-zoomable treemap (clicking only invokes onSegmentClick).
  non_zoomable: (args) =>
    wrapFixture(args.width ?? '1040px', () =>
      makeTreemap(args, {
        data: makeMemoryBreakdownData(false, record),
        zoomable: false,
      }),
    ),

  // Single 100% child chain filling the entire treemap bounds.
  single_item: (args) =>
    wrapFixture(args.width ?? '1040px', () =>
      makeTreemap(args, {data: SINGLE_CHAIN_DATA}),
    ),

  // One dominant tile plus many small tiles (tests squarify aspect ratios,
  // label visibility/truncation thresholds, and legend scroll overflow).
  many_tiny_tiles: (args) =>
    wrapFixture(args.width ?? '1040px', () =>
      makeTreemap(args, {data: MANY_TINY_ITEMS_DATA}),
    ),

  // Duplicate sibling names + extreme dark/light/3-hex/CSS-var colors to test
  // key disambiguation and tile label contrast calculation.
  duplicate_names_and_contrast: (args) =>
    wrapFixture(args.width ?? '1040px', () =>
      makeTreemap(args, {data: DUPLICATE_NAMES_AND_CONTRAST_DATA}),
    ),

  // Compact height in a narrow wrapping container.
  compact_narrow: (args) =>
    wrapFixture(args.width ?? '380px', () =>
      makeTreemap(args, {
        data: makeMemoryBreakdownData(false, record),
        height: parseOptionalNumber(args.height) ?? 240,
      }),
    ),

  // Empty / zero-value root.
  empty: (args) =>
    wrapFixture(args.width ?? '600px', () =>
      makeTreemap(args, {data: EMPTY_HIERARCHY_DATA}),
    ),

  // Interactive snapshot switcher to test resolveTrail preservation and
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
              width: args.width ?? '1040px',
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
            makeTreemap(args, {data}),
          ],
        );
      },
    };
  },
} satisfies FixtureModule;
