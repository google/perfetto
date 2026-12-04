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

import {describe, expect, it} from 'vitest';
import {Time} from '../../../../base/time';
import {
  clearViewFilters,
  DEFAULT_MEMSCOPE_STATE,
  formatMemorySubpage,
  getStoredSelection,
  mainPaneForView,
  memoryHref,
  type MemoryTab,
  memoryTabKey,
  type MemoryView,
  MEMSCOPE_STATE_SCHEMA,
  parseJavaHeapSubpage,
  parseMemorySubpage,
  tabForMemoryView,
  viewForMemoryTab,
  withAddedTab,
  withClearedDumpState,
  withRemovedTab,
  withStoredSelection,
} from './memory_route';

const TREE_STATE = {
  selectedMetricId: 'self',
  addedMetricIds: ['total'],
  displayMode: 'tree',
  filters: [{kind: 'SHOW_STACK', filter: 'foo'}],
  view: {kind: 'TOP_DOWN'},
};

describe('memory_route', () => {
  it('defaults empty routes to overview', () => {
    expect(parseMemorySubpage(undefined)).toEqual({view: {kind: 'overview'}});
    expect(parseMemorySubpage('')).toEqual({view: {kind: 'overview'}});
    expect(parseMemorySubpage('/42')).toEqual({
      upid: 42,
      view: {kind: 'overview'},
    });
  });

  it('round-trips every MemoryView variant through URL pathname parsing', () => {
    const cases: readonly MemoryView[] = [
      {kind: 'overview'},
      {kind: 'smaps'},
      {kind: 'smaps', filter: '^/data/app/.*\\.so$|dalvik;test=1'},
      {kind: 'native-flamegraph'},
      {kind: 'native-tree'},
      {kind: 'native-allocators'},
      {kind: 'java-flamegraph'},
      {kind: 'java-flamegraph', mode: 'tree'},
      {kind: 'java-flamegraph', mode: 'flat'},
      {kind: 'java-classes'},
      {kind: 'java-classes', rootClass: 'android.view.View$OnClickListener'},
      {kind: 'java-objects'},
      {kind: 'java-objects', cls: 'java.lang.String[]'},
      {kind: 'java-dominators'},
      {kind: 'java-bitmaps'},
      {kind: 'java-bitmaps', filterKey: 'hash123', dimensions: '512 × 512'},
      {kind: 'java-bitmaps', id: 0x42, filterKey: 'abc'},
      {kind: 'java-strings'},
      {kind: 'java-strings', q: 'hello world; a=b/c?d#e'},
      {kind: 'java-arrays'},
      {kind: 'java-arrays', arrayHash: 'arr_987654321'},
      {kind: 'java-callstack'},
      {kind: 'java-duplicates'},
      {kind: 'java-object', id: 0xdeadbeef},
      {kind: 'java-flamegraph-objects'},
      {
        kind: 'java-flamegraph-objects',
        pathHashes: '123,456,789',
        isDominator: true,
      },
    ];

    for (const view of cases) {
      const sub = formatMemorySubpage(42, view);
      expect(sub).not.toContain('?');
      expect(memoryHref(42, view)).toBe(`#!/memory/${sub}`);

      const url = new URL(
        `https://example.com/memory/${sub}?local_cache_key=abc-123`,
      );
      expect(url.pathname).toBe(`/memory/${sub}`);
      const subpage = url.pathname.slice('/memory'.length);
      expect(parseMemorySubpage(subpage)).toEqual({upid: 42, view});
    }
  });

  it('supports legacy routes and query-encoded HDE params', () => {
    expect(parseMemorySubpage('/5/files;filter=anon')).toEqual({
      upid: 5,
      view: {kind: 'smaps', filter: 'anon'},
    });
    expect(parseMemorySubpage('/5/java/bitmaps')).toEqual({
      upid: 5,
      view: {kind: 'java-bitmaps'},
    });
    expect(parseJavaHeapSubpage('classes?root=Foo')).toEqual({
      kind: 'java-classes',
      rootClass: 'Foo',
    });
    expect(parseJavaHeapSubpage('objects_java.lang.String')).toEqual({
      kind: 'java-objects',
      cls: 'java.lang.String',
    });
    expect(parseJavaHeapSubpage('object/0x1a2b')).toEqual({
      kind: 'java-object',
      id: 0x1a2b,
    });
    expect(parseJavaHeapSubpage('overview')).toEqual({
      kind: 'java-duplicates',
    });
    expect(parseJavaHeapSubpage(undefined)).toEqual({
      kind: 'java-flamegraph',
    });
  });

  it('handles malformed percent encoding gracefully', () => {
    expect(parseJavaHeapSubpage('strings;q=%E0%A4%A')).toEqual({
      kind: 'java-strings',
      q: '%E0%A4%A',
    });
  });

  it('maps views to top-level panes and clears view filters', () => {
    expect(mainPaneForView({kind: 'overview'})).toBe('overview');
    expect(mainPaneForView({kind: 'smaps'})).toBe('smaps');
    expect(mainPaneForView({kind: 'native-tree'})).toBe('native');
    expect(mainPaneForView({kind: 'java-object', id: 1})).toBe('java');

    expect(
      clearViewFilters({kind: 'java-objects', cls: 'Foo'}, ['cls']),
    ).toEqual({
      kind: 'java-objects',
    });
    expect(clearViewFilters({kind: 'java-objects'}, ['cls'])).toBeUndefined();
    expect(
      clearViewFilters(
        {kind: 'java-bitmaps', filterKey: 'k', dimensions: '4×4'},
        ['filterKey'],
      ),
    ).toEqual({kind: 'java-bitmaps', dimensions: '4×4'});
  });

  it('validates unified MEMSCOPE_STATE_SCHEMA and per-upid selections', () => {
    expect(MEMSCOPE_STATE_SCHEMA.parse(DEFAULT_MEMSCOPE_STATE)).toEqual({});

    const populated = {
      selections: {
        '3': {kind: 'range', base: '500', sel: '1000'},
        '4': {kind: 'single', sel: {smaps: '100', java: '200'}},
      },
      tabs: [
        {kind: 'flamegraph', pathHashes: 'abc', isDominator: true},
        {kind: 'instance', objId: 42},
      ],
      flamegraphPanelState: TREE_STATE,
      callstackPanelState: TREE_STATE,
    };
    expect(MEMSCOPE_STATE_SCHEMA.parse(populated)).toEqual(populated);

    expect(
      MEMSCOPE_STATE_SCHEMA.safeParse({
        tabs: [{kind: 'instance', objId: '42'}],
      }).success,
    ).toBe(false);
    expect(
      MEMSCOPE_STATE_SCHEMA.safeParse({
        tabs: [{kind: 'unknown', id: 1}],
      }).success,
    ).toBe(false);

    let state = MEMSCOPE_STATE_SCHEMA.parse(DEFAULT_MEMSCOPE_STATE);
    state = withStoredSelection(state, 10, {
      kind: 'range',
      base: Time.fromRaw(1000n),
      sel: Time.fromRaw(2000n),
    });
    expect(getStoredSelection(state, 10)).toEqual({
      kind: 'range',
      base: Time.fromRaw(1000n),
      sel: Time.fromRaw(2000n),
    });
    state = withStoredSelection(state, 10, {
      kind: 'single',
      sel: {smaps: Time.fromRaw(1500n), java: Time.fromRaw(2000n)},
    });
    expect(getStoredSelection(state, 10)).toEqual({
      kind: 'single',
      sel: {smaps: Time.fromRaw(1500n), java: Time.fromRaw(2000n)},
    });
    state = withStoredSelection(state, 10, undefined);
    expect(getStoredSelection(state, 10)).toBeUndefined();
  });

  it('manages unified dynamic tabs and dump state transitions', () => {
    const fgTab: MemoryTab = {
      kind: 'flamegraph',
      pathHashes: '123,456',
      isDominator: true,
    };
    const instTab: MemoryTab = {kind: 'instance', objId: 0x1a};

    expect(tabForMemoryView(viewForMemoryTab(fgTab))).toEqual(fgTab);
    expect(tabForMemoryView(viewForMemoryTab(instTab))).toEqual(instTab);
    expect(tabForMemoryView({kind: 'java-flamegraph'})).toBeUndefined();
    expect(memoryTabKey(fgTab)).not.toBe(memoryTabKey(instTab));

    let state = MEMSCOPE_STATE_SCHEMA.parse(DEFAULT_MEMSCOPE_STATE);
    state = withAddedTab(state, fgTab);
    state = withAddedTab(state, instTab);
    // Re-adding an existing tab is a no-op returning the same reference.
    expect(withAddedTab(state, instTab)).toBe(state);
    expect(state.tabs).toEqual([fgTab, instTab]);

    state = withRemovedTab(state, fgTab);
    expect(state.tabs).toEqual([instTab]);
    state = withRemovedTab(state, instTab);
    expect(state.tabs).toBeUndefined();

    const withDumpData = MEMSCOPE_STATE_SCHEMA.parse({
      selections: {'3': {kind: 'single', sel: {java: '1000'}}},
      tabs: [fgTab, instTab],
      flamegraphPanelState: TREE_STATE,
      callstackPanelState: TREE_STATE,
    });
    const cleared = withClearedDumpState(withDumpData);
    expect(cleared).toEqual({
      selections: {'3': {kind: 'single', sel: {java: '1000'}}},
    });
    expect(withClearedDumpState(cleared)).toBe(cleared);
  });
});
