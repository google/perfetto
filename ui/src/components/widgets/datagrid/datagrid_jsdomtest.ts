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

import m from 'mithril';
import {afterEach, beforeEach, describe, expect, test, vi} from 'vitest';
import {prettyDOM, queryAllByRole} from '@testing-library/dom';
import {DataGrid, type DataGridApi, type DataGridAttrs} from './datagrid';
import {InMemoryDataSource} from './in_memory_data_source';
import type {ColumnSchema} from './datagrid_schema';
import type {Column, Filter} from './model';

// These tests render a DataGrid into a jsdom element and query the DOM to
// ensure correctness. It doesn't test styles or layout, only asserting the DOM
// tree.
//
// Each test renders a grid into `container` (jsdom, set globally in
// vitest.config.mjs) and queries it with @testing-library/dom. We render
// manually via m.render, so renderDataGrid() returns a `rerender` thunk to
// flush after interactions (m.redraw is a no-op here). Popup menus mount into a
// Portal on document.body, so menu items are queried there. Failures attach a
// prettyDOM() dump (dumpDom / dumpDom) as the assertion message.
//
// We check inline controls (the "Sort column" and chip "Remove filter" buttons)
// and popup menu items (opened from the column header). Per-cell menu items are
// not tested: the grid virtualizes body rows off the viewport height, which is
// zero under jsdom, so no cells render. The cell "Add filter" is gated on the
// same showFilterControls signal as the column-header one, so nothing goes
// untested.

const SCHEMA: ColumnSchema = {
  name: {title: 'Name', columnType: 'text'},
  value: {title: 'Value', columnType: 'quantitative'},
};

const DATA = [
  {name: 'a', value: 1},
  {name: 'b', value: 2},
];

const COLUMNS: readonly Column[] = [
  {id: 'name', field: 'name'},
  {id: 'value', field: 'value'},
];

const FILTER: Filter = {field: 'value', op: '>', value: 0};

let container: HTMLElement;

beforeEach(() => {
  container = document.createElement('div');
  document.body.appendChild(container);
});

afterEach(() => {
  m.render(container, null);
  container.remove();
});

// Renders the grid into `container`. Returns a `rerender` thunk used to flush
// mithril after a click (we drive m.render manually, so the click handler's
// m.redraw() does not repaint on its own).
//
// Each rerender builds a FRESH vnode: m.render skips re-diffing if handed the
// same vnode object instance, so reusing one would make the re-render a no-op
// and the popup would never mount. A fresh vnode at the same position reuses
// the same DataGrid component instance, so model state (e.g. an open popup)
// still persists across rerenders.
function renderDataGrid(attrs: Partial<DataGridAttrs>) {
  const fullAttrs = {
    schema: SCHEMA,
    data: new InMemoryDataSource(DATA),
    ...attrs,
  };
  const rerender = () => m.render(container, m(DataGrid, fullAttrs));
  rerender();
  return rerender;
}

// Failure message: a pretty-printed dump of the rendered grid, so a mismatch
// shows the actual DOM rather than just a count.
function dumpDom(): string {
  const out = prettyDOM();
  return typeof out === 'string' ? out : '';
}

// Opens a context menu by clicking its trigger button (identified by aria
// label) and returns the labels of the menu items now mounted in the document.
// The menu renders through a Portal attached to document.body, so we query
// there rather than `container`. `rerender` is called after the click to flush
// the manual render so the popup mounts before we query it.
function getMenuItems(rerender: () => void, triggerLabel: string): string[] {
  const menuButton = queryAllByRole(container, 'button', {
    name: triggerLabel,
  })[0]!;
  expect(menuButton, dumpDom()).toBeTruthy();
  menuButton.dispatchEvent(new window.MouseEvent('click', {bubbles: true}));
  rerender();
  // Read the label element specifically: a menu item's textContent also
  // includes its icon's ligature text (e.g. "pivot_table_chart"), so we'd
  // otherwise get the icon name concatenated with the label.
  return Array.from(
    document.body.querySelectorAll<HTMLElement>('.pf-menu-item__label'),
  ).map((el) => el.textContent?.trim() ?? '');
}

// Opens the first column header's context menu (the per-column "⋮" button).
function getColumnMenuItems(rerender: () => void): string[] {
  return getMenuItems(rerender, 'Column menu');
}

// Whether the first header cell container is draggable (i.e. columns are
// reorderable). We read the `draggable` property, not the attribute: the grid
// sets `draggable={true|false}`, which reflects to a `draggable="false"`
// attribute when disabled, so hasAttribute() would be true either way.
function isFirstCellDraggable(): boolean {
  const cell = container.querySelector<HTMLElement>('.pf-grid__cell-container');
  return cell?.draggable === true;
}

describe('DataGrid column controls', () => {
  test('uncontrolled columns show sort buttons', () => {
    const rerender = renderDataGrid({});
    expect(
      queryAllByRole(container, 'button', {name: 'Sort column'}).length,
      dumpDom(),
    ).toBeGreaterThan(0);
    // Also expect that columns are reorderable (draggable)
    expect(isFirstCellDraggable(), dumpDom()).toBe(true);
    // Also assert that the add column and remove column menu items are present,
    // which also only render when columns are mutable.
    const items = getColumnMenuItems(rerender);
    expect(items, dumpDom()).toContain('Add column');
    expect(items, dumpDom()).toContain('Remove column');
  });

  test('controlled columns with onColumnsChanged show sort buttons', () => {
    const rerender = renderDataGrid({
      columns: COLUMNS,
      onColumnsChanged: () => {},
    });
    expect(
      queryAllByRole(container, 'button', {name: 'Sort column'}).length,
      dumpDom(),
    ).toBeGreaterThan(0);
    // Also expect that columns are reorderable (draggable)
    expect(isFirstCellDraggable(), dumpDom()).toBe(true);
    // Also assert that the add column and remove column menu items are present,
    // which also only render when columns are mutable.
    const items = getColumnMenuItems(rerender);
    expect(items, dumpDom()).toContain('Add column');
    expect(items, dumpDom()).toContain('Remove column');
  });

  test('controlled columns without callback hide sort buttons', () => {
    renderDataGrid({
      columns: COLUMNS,
    });
    expect(
      queryAllByRole(container, 'button', {name: 'Sort column'}),
      dumpDom(),
    ).toHaveLength(0);
  });

  test('disableColumnControls hides sort buttons even when uncontrolled', () => {
    const rerender = renderDataGrid({
      disableColumnControls: true,
    });
    expect(
      queryAllByRole(container, 'button', {name: 'Sort column'}),
      dumpDom(),
    ).toHaveLength(0);
    expect(isFirstCellDraggable(), dumpDom()).toBe(false);
    // Also assert that the add column and remove column menu items are present,
    // which also only render when columns are mutable.
    const items = getColumnMenuItems(rerender);
    expect(items, dumpDom()).not.toContain('Add column');
    expect(items, dumpDom()).not.toContain('Remove column');
  });

  test('disableColumnControls overrides a wired callback', () => {
    const rerender = renderDataGrid({
      columns: COLUMNS,
      onColumnsChanged: () => {},
      disableColumnControls: true,
    });
    expect(
      queryAllByRole(container, 'button', {name: 'Sort column'}),
      dumpDom(),
    ).toHaveLength(0);
    expect(isFirstCellDraggable(), dumpDom()).toBe(false);
    // Also assert that the add column and remove column menu items are present,
    // which also only render when columns are mutable.
    const items = getColumnMenuItems(rerender);
    expect(items, dumpDom()).not.toContain('Add column');
    expect(items, dumpDom()).not.toContain('Remove column');
  });
});

describe('DataGrid filter controls', () => {
  test('uncontrolled filters show the chip remove button', () => {
    const rerender = renderDataGrid({
      initialFilters: [FILTER],
    });
    expect(
      queryAllByRole(container, 'button', {name: 'Remove filter'}).length,
      dumpDom(),
    ).toBeGreaterThan(0);
    // The column header menu also offers "Add filter" when filters are mutable.
    expect(getColumnMenuItems(rerender), dumpDom()).toContain('Add filter');
  });

  test('controlled filters with onFiltersChanged show the remove button', () => {
    const rerender = renderDataGrid({
      filters: [FILTER],
      onFiltersChanged: () => {},
    });
    expect(
      queryAllByRole(container, 'button', {name: 'Remove filter'}).length,
      dumpDom(),
    ).toBeGreaterThan(0);
    expect(getColumnMenuItems(rerender), dumpDom()).toContain('Add filter');
  });

  test('controlled filters without callback hide the remove button', () => {
    const rerender = renderDataGrid({
      filters: [FILTER],
    });
    expect(
      queryAllByRole(container, 'button', {name: 'Remove filter'}),
      dumpDom(),
    ).toHaveLength(0);
    // The "Add filter" menu item is gated on the same showFilterControls signal.
    expect(getColumnMenuItems(rerender), dumpDom()).not.toContain('Add filter');
  });

  test('disableFilterControls hides the remove button', () => {
    const rerender = renderDataGrid({
      filters: [FILTER],
      onFiltersChanged: () => {},
      disableFilterControls: true,
    });
    expect(
      queryAllByRole(container, 'button', {name: 'Remove filter'}),
      dumpDom(),
    ).toHaveLength(0);
    expect(getColumnMenuItems(rerender), dumpDom()).not.toContain('Add filter');
  });
});

describe('DataGrid column menu', () => {
  test('uncontrolled grid offers "Group by this column"', () => {
    const rerender = renderDataGrid({});
    const items = getColumnMenuItems(rerender);
    expect(items, dumpDom()).toContain('Group by this column');
  });

  test('disablePivotControls hides "Group by this column"', () => {
    const rerender = renderDataGrid({disablePivotControls: true});
    const items = getColumnMenuItems(rerender);
    expect(items, dumpDom()).not.toContain('Group by this column');
  });

  test('controlled pivot with callback show the pivot controls', () => {
    const rerender = renderDataGrid({
      pivot: {groupBy: [], aggregates: []},
      onPivotChanged: () => {},
    });
    const items = getColumnMenuItems(rerender);
    expect(items, dumpDom()).toContain('Group by this column');
  });

  test('controlled pivot with no callback hides the pivot controls', () => {
    const rerender = renderDataGrid({
      pivot: {groupBy: [], aggregates: []},
    });
    const items = getColumnMenuItems(rerender);
    expect(items, dumpDom()).not.toContain('Group by this column');
  });
});

describe('DataGrid quick filter', () => {
  const QUICK_FILTER_DATA = [
    {name: 'apple', value: 10},
    {name: 'banana', value: 20},
    {name: 'cherry', value: 31},
  ];

  beforeEach(() => {
    vi.useFakeTimers();
  });

  afterEach(() => {
    vi.useRealTimers();
  });

  // Renders a grid over QUICK_FILTER_DATA with the quick filter enabled,
  // capturing the latest DataGrid API.
  function renderQuickFilterGrid(attrs: Partial<DataGridAttrs>) {
    let api: DataGridApi | undefined;
    const rerender = renderDataGrid({
      data: new InMemoryDataSource(QUICK_FILTER_DATA),
      onReady: (a) => (api = a),
      enableQuickFilter: true,
      ...attrs,
    });
    return {rerender, getApi: () => api!};
  }

  // The quick filter sent to the data source (only flat models have one).
  function getModelQuickFilter(api: DataGridApi) {
    const model = api.getModel();
    return model.mode === 'flat' ? model.quickFilter : undefined;
  }

  function getQuickFilterBox(): HTMLInputElement | null {
    return container.querySelector<HTMLInputElement>(
      'input[placeholder="Filter rows\u2026"]',
    );
  }

  function typeInQuickFilterBox(text: string) {
    const input = getQuickFilterBox();
    expect(input, dumpDom()).toBeTruthy();
    input!.value = text;
    input!.dispatchEvent(new window.Event('input', {bubbles: true}));
  }

  test('quick filter box is shown when enabled', () => {
    renderQuickFilterGrid({});
    expect(getQuickFilterBox(), dumpDom()).toBeTruthy();
  });

  test('typing filters rows after the debounce', () => {
    const onQuickFilterChanged = vi.fn();
    const {rerender, getApi} = renderQuickFilterGrid({onQuickFilterChanged});
    expect(getApi().getRowCount()).toBe(3);

    typeInQuickFilterBox('AN');
    rerender();
    // Not applied until the user stops typing.
    expect(getApi().getRowCount()).toBe(3);
    expect(onQuickFilterChanged).not.toHaveBeenCalled();

    vi.advanceTimersByTime(250);
    rerender();
    // Only 'banana' contains 'an' (case-insensitive).
    expect(getApi().getRowCount()).toBe(1);
    expect(getModelQuickFilter(getApi())).toEqual({
      text: 'AN',
      fields: ['name', 'value'],
    });
    expect(onQuickFilterChanged).toHaveBeenCalledWith('AN');
  });

  test('matches numbers by their raw value', () => {
    const {getApi} = renderQuickFilterGrid({initialQuickFilter: '1'});
    // 10 and 31.
    expect(getApi().getRowCount()).toBe(2);
  });

  test('no matches shows the empty state, and "Clear filters" clears it', () => {
    const onQuickFilterChanged = vi.fn();
    const {rerender, getApi} = renderQuickFilterGrid({
      initialQuickFilter: 'zzz',
      onQuickFilterChanged,
    });
    expect(getApi().getRowCount()).toBe(0);
    expect(container.textContent, dumpDom()).toContain(
      'No results match your filters',
    );

    // The empty state isn't exposed to the accessibility tree under jsdom, so
    // find the button by its label instead of by role.
    const clear = Array.from(container.querySelectorAll('button')).find(
      (button) => button.textContent?.includes('Clear filters'),
    );
    expect(clear, dumpDom()).toBeTruthy();
    clear!.dispatchEvent(new window.MouseEvent('click', {bubbles: true}));
    rerender();
    expect(getApi().getRowCount()).toBe(3);
    expect(getQuickFilterBox()?.value).toBe('');
    expect(onQuickFilterChanged).toHaveBeenCalledWith('');
  });

  test('quick filter box is hidden in pivot mode', () => {
    const {getApi} = renderQuickFilterGrid({
      initialQuickFilter: 'x',
      initialPivot: {
        groupBy: [{id: 'g', field: 'name'}],
        aggregates: [{id: 'c', function: 'COUNT'}],
      },
    });
    expect(getQuickFilterBox(), dumpDom()).toBeNull();
    expect(getApi().getModel().mode).toBe('pivot');
  });

  test('quick filter box is shown when drilling down into a pivot group', () => {
    const {getApi} = renderQuickFilterGrid({
      initialColumns: COLUMNS,
      initialQuickFilter: 'an',
      initialPivot: {
        groupBy: [{id: 'g', field: 'name'}],
        aggregates: [{id: 'c', function: 'COUNT'}],
        drillDown: [{field: 'name', value: 'banana'}],
      },
    });
    expect(getQuickFilterBox(), dumpDom()).toBeTruthy();
    expect(getModelQuickFilter(getApi())).toEqual({
      text: 'an',
      fields: ['name', 'value'],
    });
    expect(getApi().getRowCount()).toBe(1);
  });

  test('quick filter is off by default: no box, and its text is ignored', () => {
    const {getApi} = renderQuickFilterGrid({
      enableQuickFilter: undefined,
      initialQuickFilter: 'zzz',
    });
    expect(getQuickFilterBox(), dumpDom()).toBeNull();
    expect(getApi().getRowCount()).toBe(3);
  });

  test('quick filter box is hidden in tree mode', () => {
    renderQuickFilterGrid({
      initialTree: {idField: 'value', parentIdField: 'value'},
    });
    expect(getQuickFilterBox(), dumpDom()).toBeNull();
  });
});

describe('DataGrid column descriptions', () => {
  const DESC_SCHEMA: ColumnSchema = {
    shallow: {
      title: 'Shallow',
      description: 'Memory used by this object alone.',
      columnType: 'quantitative',
    },
    retained: {
      title: 'Retained',
      description: 'Memory freed when this object is garbage-collected.',
      columnType: 'quantitative',
    },
    name: {
      title: 'Name',
      description: '',
      columnType: 'text',
    },
    args: {
      parameterized: true,
      title: 'Args',
    },
  };

  const DESC_DATA = [
    {'shallow': 100, 'retained': 500, 'name': 'a', 'args.foo': 'bar'},
    {'shallow': 200, 'retained': 800, 'name': 'b', 'args.foo': 'baz'},
  ];

  test('renders info icons in headers and plain labels in Add column submenu', () => {
    const rerender = renderDataGrid({
      schema: DESC_SCHEMA,
      data: new InMemoryDataSource(DESC_DATA),
    });

    // Only columns with `description` render an info icon in the header.
    expect(
      container.querySelectorAll('.pf-data-grid__col-info'),
      dumpDom(),
    ).toHaveLength(2);

    // Open column menu and expand "Add column".
    const items = getColumnMenuItems(rerender);
    expect(items, dumpDom()).toContain('Add column');
    const addColLabel = Array.from(
      document.body.querySelectorAll<HTMLElement>('.pf-menu-item__label'),
    ).find((el) => el.textContent?.trim() === 'Add column');
    expect(addColLabel, dumpDom()).toBeTruthy();
    addColLabel!
      .closest('button')!
      .dispatchEvent(new window.MouseEvent('click', {bubbles: true}));
    rerender();
    m.redraw.sync();

    const menuLabels = Array.from(
      document.body.querySelectorAll<HTMLElement>('.pf-menu-item__label'),
    ).map((el) => el.textContent?.trim() ?? '');
    expect(menuLabels, dumpDom()).toContain('Shallow');
    expect(menuLabels, dumpDom()).toContain('Retained');
    expect(
      document.body.querySelectorAll('.pf-popup .pf-data-grid__col-info'),
      dumpDom(),
    ).toHaveLength(0);

    // Closing the menu must not throw or detach header info icons.
    const menuButton = queryAllByRole(container, 'button', {
      name: 'Column menu',
    })[0]!;
    menuButton.dispatchEvent(new window.MouseEvent('click', {bubbles: true}));
    expect(() => rerender()).not.toThrow();
    expect(
      container.querySelectorAll('.pf-data-grid__col-info'),
      dumpDom(),
    ).toHaveLength(2);
  });

  test('filter and drill-down chips omit info icons and preserve parameterized key styling', () => {
    const rerender = renderDataGrid({
      schema: DESC_SCHEMA,
      data: new InMemoryDataSource(DESC_DATA),
      initialFilters: [
        {field: 'shallow', op: '>', value: 50},
        {field: 'args.foo', op: '=', value: 'bar'},
      ],
      initialPivot: {
        groupBy: [{id: 'g', field: 'name'}],
        aggregates: [{id: 'c', function: 'COUNT'}],
        drillDown: [{field: 'shallow', value: 100}],
      },
    });

    // No info icons inside toolbar chips.
    expect(
      container.querySelectorAll(
        '.pf-data-grid__toolbar .pf-data-grid__col-info',
      ),
      dumpDom(),
    ).toHaveLength(0);
    const toolbarText =
      container.querySelector('.pf-data-grid__toolbar')?.textContent ?? '';
    expect(toolbarText, dumpDom()).toContain('Shallow > 50');
    expect(toolbarText, dumpDom()).toContain('Shallow = 100');
    // Parameterized column retains .pf-param-key styling in filter chips.
    expect(
      container.querySelector('.pf-data-grid__toolbar .pf-param-key')
        ?.textContent,
      dumpDom(),
    ).toBe('[foo]');

    // Removing a filter chip does not throw or detach header info icons.
    const removeBtn = queryAllByRole(container, 'button', {
      name: 'Remove filter',
    })[0]!;
    removeBtn.dispatchEvent(new window.MouseEvent('click', {bubbles: true}));
    expect(() => rerender()).not.toThrow();
    expect(
      container.querySelectorAll('.pf-data-grid__col-info'),
      dumpDom(),
    ).toHaveLength(2);
  });

  test('pivot mode renders fresh info icons on groupBy and repeated aggregate headers', () => {
    const rerender = renderDataGrid({
      schema: DESC_SCHEMA,
      data: new InMemoryDataSource(DESC_DATA),
      initialPivot: {
        groupBy: [{id: 'g', field: 'shallow'}],
        aggregates: [
          {id: 'a1', function: 'SUM', field: 'shallow'},
          {id: 'a2', function: 'AVG', field: 'shallow'},
        ],
      },
    });

    // GroupBy + both aggregates each get their own fresh info icon.
    expect(
      container.querySelectorAll('.pf-data-grid__col-info'),
      dumpDom(),
    ).toHaveLength(3);

    // Open an aggregate column's menu and expand "Add column".
    const menuButtons = queryAllByRole(container, 'button', {
      name: 'Column menu',
    });
    expect(menuButtons.length, dumpDom()).toBeGreaterThanOrEqual(2);
    menuButtons[1]!.dispatchEvent(
      new window.MouseEvent('click', {bubbles: true}),
    );
    rerender();
    const addAggLabel = Array.from(
      document.body.querySelectorAll<HTMLElement>('.pf-menu-item__label'),
    ).find((el) => el.textContent?.trim() === 'Add column');
    expect(addAggLabel, dumpDom()).toBeTruthy();
    addAggLabel!
      .closest('button')!
      .dispatchEvent(new window.MouseEvent('click', {bubbles: true}));
    rerender();
    m.redraw.sync();

    const menuLabels = Array.from(
      document.body.querySelectorAll<HTMLElement>('.pf-menu-item__label'),
    ).map((el) => el.textContent?.trim() ?? '');
    expect(menuLabels, dumpDom()).toContain('Shallow');
    expect(menuLabels, dumpDom()).toContain('Retained');
    expect(
      document.body.querySelectorAll('.pf-popup .pf-data-grid__col-info'),
      dumpDom(),
    ).toHaveLength(0);
  });
});
