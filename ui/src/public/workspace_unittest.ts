// Copyright (C) 2023 The Android Open Source Project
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

import {z} from 'zod';
import {ensureExists} from '../base/assert';
import {
  defineTrackFacet,
  defineTrackRendererId,
  PROCESS_FACET,
  THREAD_FACET,
} from './track_entity';
import {TrackNode, Workspace} from './workspace';

describe('workspace', () => {
  test('getNodeByKey', () => {
    const workspace = new Workspace();
    const track = new TrackNode();
    workspace.addChildLast(track);

    expect(workspace.getTrackById(track.id)).toEqual(track);
  });

  test('getNodeByKey', () => {
    const track = new TrackNode();

    const group = new TrackNode();
    group.addChildLast(track);

    // Add group to workspace AFTER adding the track to the group
    const workspace = new Workspace();
    workspace.addChildLast(group);

    expect(workspace.getTrackById(track.id)).toBe(track);
  });

  test('nested index lookup', () => {
    const track = new TrackNode();

    const group = new TrackNode();

    // Add group to workspace before adding the track to the group
    const workspace = new Workspace();
    workspace.addChildLast(group);
    group.addChildLast(track);

    expect(workspace.getTrackById(track.id)).toBe(track);
  });

  test('nested index lookup after remove', () => {
    const workspace = new Workspace();

    const group = new TrackNode();

    const track = new TrackNode();
    group.addChildLast(track);

    // Add group to workspace
    workspace.addChildLast(group);
    workspace.removeChild(group);

    expect(workspace.getTrackById(track.id)).toBe(undefined);
  });

  test('getTrackById() with explicit id', () => {
    const workspace = new Workspace();

    const group = new TrackNode();

    const track = new TrackNode({id: 'foo'});
    group.addChildLast(track);

    // Add group to workspace
    workspace.addChildLast(group);

    expect(workspace.getTrackById('foo')).toBe(track);
  });

  test('findClosestVisibleAncestor()', () => {
    const child = new TrackNode();
    child.expand(); // Expanding the child node should have no effect

    const parent = new TrackNode();
    parent.expand();
    parent.addChildLast(child);

    // While everything is expanded and the child node is visible, the child
    // should be returned.
    expect(child.findClosestVisibleAncestor()).toBe(child);

    // Collapse the parent node and this parent should be returned, as from the
    // point of view of the root, this is the closest we can get to our target
    // node without expanding any more nodes.
    parent.collapse();
    expect(child.findClosestVisibleAncestor()).toBe(parent);
  });
});

describe('TrackNode.addChildInOrder', () => {
  let container: TrackNode;

  beforeEach(() => {
    container = new TrackNode();
  });

  test('inserts a child into an empty container', () => {
    const child = new TrackNode();

    container.addChildInOrder(child);

    expect(container.children).toHaveLength(1);
    expect(container.children[0]).toBe(child);
  });

  test('inserts a child with a lower sortOrder before an existing child', () => {
    const child1 = new TrackNode({sortOrder: 10});
    const child2 = new TrackNode({sortOrder: 5});

    container.addChildInOrder(child1);
    container.addChildInOrder(child2);

    expect(container.children).toHaveLength(2);
    expect(container.children[0]).toBe(child2);
    expect(container.children[1]).toBe(child1);
  });

  test('inserts a child with a higher sortOrder after an existing child', () => {
    const child1 = new TrackNode({sortOrder: 5});
    const child2 = new TrackNode({sortOrder: 10});

    container.addChildInOrder(child1);
    container.addChildInOrder(child2);

    expect(container.children).toHaveLength(2);
    expect(container.children[0]).toBe(child1);
    expect(container.children[1]).toBe(child2);
  });

  test('inserts a child with the same sortOrder after an existing child', () => {
    const child1 = new TrackNode({sortOrder: 5});
    const child2 = new TrackNode({sortOrder: 5});

    container.addChildInOrder(child1);
    container.addChildInOrder(child2);

    expect(container.children).toHaveLength(2);
    expect(container.children[0]).toBe(child1);
    expect(container.children[1]).toBe(child2);
  });

  test('inserts multiple children and maintains order', () => {
    const child1 = new TrackNode({sortOrder: 15});
    const child2 = new TrackNode({sortOrder: 10});
    const child3 = new TrackNode({sortOrder: 20});

    container.addChildInOrder(child1);
    container.addChildInOrder(child2);
    container.addChildInOrder(child3);

    expect(container.children).toHaveLength(3);
    expect(container.children[0]).toBe(child2);
    expect(container.children[1]).toBe(child1);
    expect(container.children[2]).toBe(child3);
  });

  test('inserts a child with undefined sortOrder as 0', () => {
    const child1 = new TrackNode({sortOrder: 10});

    // sortOrder is undefined, treated as 0
    const child2 = new TrackNode();

    container.addChildInOrder(child1);
    container.addChildInOrder(child2);

    expect(container.children).toHaveLength(2);

    // child2 (sortOrder 0) should be first
    expect(container.children[0]).toBe(child2);
    expect(container.children[1]).toBe(child1);
  });
});

describe('TrackNode.expandAll / collapseAll', () => {
  let foo: TrackNode;
  let bar: TrackNode;
  let baz: TrackNode;
  let qux: TrackNode;

  // Record the order of the onExpand callbacks.
  let log: string[];

  // Helper to create a node and record its name to the log when expanded.
  const node = (name: string) =>
    new TrackNode({name, onExpand: () => log.push(name)});

  // Returns the names of all expanded nodes, in the defined order.
  const getExpandedNames = (): string[] =>
    [foo, bar, baz, qux].filter((n) => !n.collapsed).map((n) => n.name);

  // Before each test, reset the log and build a fresh tree:
  //   foo
  //   ├── bar
  //   │   └── baz
  //   └── qux
  beforeEach(() => {
    log = [];

    foo = node('foo');
    bar = node('bar');
    baz = node('baz');
    qux = node('qux');

    foo.addChildLast(bar);
    bar.addChildLast(baz);
    foo.addChildLast(qux);
  });

  describe('expandAll()', () => {
    test('at the root expands every node including leaves', () => {
      foo.expandAll();

      expect(getExpandedNames()).toEqual(['foo', 'bar', 'baz', 'qux']);
    });

    test('triggers onExpand for every node in depth-first pre-order', () => {
      foo.expandAll();

      expect(log).toEqual(['foo', 'bar', 'baz', 'qux']);
    });

    test('on subtree expands whole subtree but nothing more', () => {
      bar.expandAll();

      expect(getExpandedNames()).toEqual(['bar', 'baz']);
    });

    test('on a partly expanded tree expands the rest in the tree', () => {
      // Setup a partly expanded tree:
      //
      // foo - collapsed
      // ├── bar - expanded
      // │   └── baz - collapsed
      // └── qux - collapsed
      bar.expand();

      // Now expand at the root level
      foo.expandAll();

      // Everything should be expanded, including baz
      // (which was collapsed under an expanded node).
      expect(getExpandedNames()).toEqual(['foo', 'bar', 'baz', 'qux']);
    });
  });

  describe('collapseAll()', () => {
    test('at the root collapses every node including leaves', () => {
      foo.expandAll();
      foo.collapseAll();

      expect(getExpandedNames()).toEqual([]);
    });

    test('on subtree collapses subtree and nothing more', () => {
      foo.expandAll();
      bar.collapseAll();

      expect(getExpandedNames()).toEqual(['foo', 'qux']);
    });

    test('on a partly expanded tree collapses the rest in the tree', () => {
      // Setup a partly expanded tree:
      //
      // foo - collapsed
      // ├── bar - expanded
      // │   └── baz - expanded
      // └── qux - collapsed
      bar.expand();
      baz.expand();

      // Now collapse at the root level
      foo.collapseAll();

      // Everything should be collapsed
      expect(getExpandedNames()).toEqual([]);
    });
  });
});

test('TrackNode::flatTracksOrdered', () => {
  const root = new TrackNode();

  const removeme = new TrackNode({name: 'removeme'});
  root.addChildFirst(removeme);

  const foo = new TrackNode({name: 'foo'});
  root.addChildLast(foo);
  foo.addChildLast(new TrackNode({name: 'fooBar'})); // <-- Note this one is added as a child of foo
  const bar = new TrackNode({name: 'bar'});
  root.addChildLast(bar);
  root.addChildFirst(new TrackNode({name: 'baz'})); // <- Note this one is added first so should appear before the others in flatTracks

  root.removeChild(removeme);

  expect(root.flatTracksOrdered.map(({name}) => name)).toEqual([
    'baz',
    'foo',
    'fooBar',
    'bar',
  ]);
});

test('TrackNode::flatTracks', () => {
  const root = new TrackNode();

  const removeme = new TrackNode({name: 'removeme'});
  root.addChildFirst(removeme);

  const foo = new TrackNode({name: 'foo'});
  root.addChildLast(foo);
  foo.addChildLast(new TrackNode({name: 'fooBar'})); // <-- Note this one is added as a child of foo
  root.addChildLast(new TrackNode({name: 'bar'}));
  root.addChildFirst(new TrackNode({name: 'baz'})); // <- Note this one is added first so should appear before the others in flatTracks

  root.removeChild(removeme);

  expect(root.flatTracks.map(({name}) => name)).toEqual(
    expect.arrayContaining(['baz', 'foo', 'fooBar', 'bar']),
  );
  expect(root.flatTracks.length).toBe(4);
});

test('TrackNode::clone', () => {
  const root = new TrackNode();
  const childA = new TrackNode();
  root.addChildLast(childA);

  const childB = new TrackNode();
  root.addChildLast(childB);

  const cloned = root.clone();

  expect(cloned.id).not.toBe(root.id); // id should be different
  expect(cloned.expanded).toBe(root.expanded);
  expect(cloned.name).toBe(root.name);
  expect(cloned.headless).toBe(root.headless);
  expect(cloned.isSummary).toBe(root.isSummary);
  expect(cloned.removable).toBe(root.removable);
  expect(cloned.children).toStrictEqual([]); // Children should not be copied
});

test('TrackNode::clone(deep)', () => {
  const root = new TrackNode();
  const childA = new TrackNode();
  root.addChildLast(childA);

  const childB = new TrackNode();
  root.addChildLast(childB);

  const cloned = root.clone(true);

  expect(cloned.id).not.toBe(root.id); // id should be different
  expect(cloned.expanded).toBe(root.expanded);
  expect(cloned.name).toBe(root.name);
  expect(cloned.headless).toBe(root.headless);
  expect(cloned.isSummary).toBe(root.isSummary);
  expect(cloned.removable).toBe(root.removable);
  expect(cloned.children).toHaveLength(2);

  expect(cloned.children[0]!.name).toBe(childA.name);
  expect(cloned.children[1]!.name).toBe(childB.name);
});

describe('TrackNode ECS facets, renderer slot, and URI-less pinning', () => {
  const TEST_RENDERER = defineTrackRendererId(
    'test.renderer',
    z.object({
      sql: z.string(),
      options: z.object({scale: z.number()}),
    }),
  );

  const CUSTOM_FACET = defineTrackFacet(
    'test.customFacet',
    z.object({tags: z.array(z.string())}),
  );

  test('validates, mutates, and removes facets', () => {
    const node = new TrackNode({
      name: 'Thread Slice',
      facets: [
        PROCESS_FACET.bind({upid: 42}),
        THREAD_FACET.of({utid: 7, isMainThread: true}),
      ],
    });

    expect(node.hasFacet(PROCESS_FACET)).toBe(true);
    expect(node.getFacet(PROCESS_FACET)).toEqual({upid: 42});
    expect(node.getFacet(THREAD_FACET)).toEqual({
      utid: 7,
      isMainThread: true,
    });
    expect(node.hasFacet(CUSTOM_FACET)).toBe(false);
    expect(node.getFacet(CUSTOM_FACET)).toBeUndefined();

    node.setFacet(CUSTOM_FACET, {tags: ['gpu', 'render']});
    expect(node.hasFacet(CUSTOM_FACET)).toBe(true);
    expect(node.getFacet(CUSTOM_FACET)).toEqual({tags: ['gpu', 'render']});

    node.removeFacet(PROCESS_FACET);
    expect(node.hasFacet(PROCESS_FACET)).toBe(false);
    expect(node.getFacet(PROCESS_FACET)).toBeUndefined();
  });

  test('returns undefined when raw facet fails Zod validation', () => {
    const node = new TrackNode({
      name: 'Corrupted Facet Track',
      facets: {
        [PROCESS_FACET.id]: {upid: 'not-a-number'},
      },
    });

    expect(node.hasFacet(PROCESS_FACET)).toBe(false);
    expect(node.getFacet(PROCESS_FACET)).toBeUndefined();
  });

  test('manages renderer binding, updates params, and isolates clone()', () => {
    const node = new TrackNode({
      name: 'Query Track',
      renderer: TEST_RENDERER.bind({
        sql: 'SELECT * FROM slice',
        options: {scale: 1},
      }),
      facets: [CUSTOM_FACET.bind({tags: ['a']})],
    });

    expect(node.hasContent).toBe(true);
    expect(node.getRendererParams(TEST_RENDERER)).toEqual({
      sql: 'SELECT * FROM slice',
      options: {scale: 1},
    });

    node.updateRendererParams(TEST_RENDERER, (prev) => ({
      ...prev,
      options: {scale: prev.options.scale * 2},
    }));
    expect(node.getRendererParams(TEST_RENDERER)).toEqual({
      sql: 'SELECT * FROM slice',
      options: {scale: 2},
    });

    const cloned = node.clone();
    expect(cloned.id).not.toBe(node.id);
    expect(cloned.getRendererParams(TEST_RENDERER)).toEqual({
      sql: 'SELECT * FROM slice',
      options: {scale: 2},
    });

    // Renderer params are deep-frozen, so mutating nested objects throws
    const rawParams = ensureExists(node.renderer).params as {
      options: {scale: number};
    };
    expect(() => {
      rawParams.options.scale = 999;
    }).toThrow(TypeError);
    expect(cloned.getRendererParams(TEST_RENDERER)?.options.scale).toBe(2);
  });

  test('deep-freezes renderer params and facets and memoizes Zod validation via WeakMap', () => {
    const schema = z.object({
      sql: z.string(),
      nested: z.object({limit: z.number()}),
    });
    const safeParseSpy = vi.spyOn(schema, 'safeParse');
    const rendererId = defineTrackRendererId('test.MemoRenderer', schema);

    const facetSchema = z.object({
      tags: z.array(z.string()),
    });
    const facetSpy = vi.spyOn(facetSchema, 'safeParse');
    const facetDesc = defineTrackFacet('test.MemoFacet', facetSchema);

    const paramsObj = {sql: 'SELECT 1', nested: {limit: 10}};
    const facetObj = {tags: ['a', 'b']};

    const node = new TrackNode({
      name: 'Memo Track',
      renderer: rendererId.bind(paramsObj),
      facets: [facetDesc.bind(facetObj)],
    });

    // Construction deep-freezes params and facets in place
    expect(() => {
      paramsObj.nested.limit = 99;
    }).toThrow(TypeError);
    expect(() => {
      facetObj.tags.push('c');
    }).toThrow(TypeError);

    // Repeated reads run Zod validation at most once per unique object reference
    expect(node.getRendererParams(rendererId)).toEqual({
      sql: 'SELECT 1',
      nested: {limit: 10},
    });
    expect(node.getRendererParams(rendererId)).toEqual({
      sql: 'SELECT 1',
      nested: {limit: 10},
    });
    expect(safeParseSpy).toHaveBeenCalledTimes(1);

    expect(node.getFacet(facetDesc)).toEqual({tags: ['a', 'b']});
    expect(node.getFacet(facetDesc)).toEqual({tags: ['a', 'b']});
    expect(facetSpy).toHaveBeenCalledTimes(1);

    // A second TrackNode sharing the same frozen object reference reuses the memo
    const node2 = new TrackNode({
      name: 'Memo Track 2',
      renderer: rendererId.bind(paramsObj),
      facets: [facetDesc.bind(facetObj)],
    });
    expect(node2.getRendererParams(rendererId)).toEqual({
      sql: 'SELECT 1',
      nested: {limit: 10},
    });
    expect(node2.getFacet(facetDesc)).toEqual({tags: ['a', 'b']});
    expect(safeParseSpy).toHaveBeenCalledTimes(1);
    expect(facetSpy).toHaveBeenCalledTimes(1);

    // Replacing with a new object validates the new reference once and deep-freezes it
    const nextParams = {sql: 'SELECT 2', nested: {limit: 20}};
    node.updateRendererParams(rendererId, nextParams);
    expect(() => {
      nextParams.nested.limit = 0;
    }).toThrow(TypeError);
    expect(node.getRendererParams(rendererId)?.nested.limit).toBe(20);
    expect(node.getRendererParams(rendererId)?.nested.limit).toBe(20);
    expect(safeParseSpy).toHaveBeenCalledTimes(2);
  });

  test('pins, unpins, and looks up ECS TrackNodes by ID without cloning', () => {
    const ws = new Workspace();
    const node = new TrackNode({
      name: 'Dynamic ECS Track',
      renderer: TEST_RENDERER.bind({
        sql: 'SELECT 1',
        options: {scale: 1},
      }),
      facets: [PROCESS_FACET.bind({upid: 10})],
    });
    ws.addChildLast(node);

    expect(ws.getTrackById(node.id)).toBe(node);
    expect(node.isPinned).toBe(false);

    node.pin();
    expect(node.isPinned).toBe(true);
    expect(ws.pinnedTrackIds).toEqual([node.id]);
    expect(ws.pinnedTracks).toEqual([node]);
    expect(ws.allNodes).toEqual([node]);

    // Pinning again is a no-op
    node.pin();
    expect(ws.pinnedTrackIds).toEqual([node.id]);

    // Updating params or facets on the node is immediately visible via pinnedTracks
    node.updateRendererParams(TEST_RENDERER, {
      sql: 'SELECT 2',
      options: {scale: 5},
    });
    node.setFacet(PROCESS_FACET, {upid: 99});

    expect(ws.pinnedTracks[0]!.getRendererParams(TEST_RENDERER)).toEqual({
      sql: 'SELECT 2',
      options: {scale: 5},
    });
    expect(ws.pinnedTracks[0]!.getFacet(PROCESS_FACET)).toEqual({upid: 99});

    node.unpin();
    expect(node.isPinned).toBe(false);
    expect(ws.pinnedTrackIds).toEqual([]);
    expect(ws.pinnedTracks).toEqual([]);
  });

  test('pinTrack() adds detached tracks to workspace and pins them', () => {
    const ws = new Workspace();
    const debugNode = new TrackNode({
      name: 'Debug Slice',
      removable: true,
      renderer: TEST_RENDERER.bind({
        sql: 'SELECT ts, dur, name FROM slice',
        options: {scale: 1},
      }),
    });
    ws.pinTrack(debugNode);

    expect(ws.getTrackById(debugNode.id)).toBe(debugNode);
    expect(debugNode.workspace).toBe(ws);
    expect(debugNode.isPinned).toBe(true);
    expect(ws.pinnedTracks).toEqual([debugNode]);
  });

  test('reorderPinnedTrack() reorders pinnedTrackIds', () => {
    const ws = new Workspace();
    const a = new TrackNode({id: 'a', name: 'A'});
    const b = new TrackNode({id: 'b', name: 'B'});
    const c = new TrackNode({id: 'c', name: 'C'});
    ws.addChildLast(a);
    ws.addChildLast(b);
    ws.addChildLast(c);
    a.pin();
    b.pin();
    c.pin();

    expect(ws.pinnedTrackIds).toEqual(['a', 'b', 'c']);

    ws.reorderPinnedTrack('c', 'a', 'before');
    expect(ws.pinnedTrackIds).toEqual(['c', 'a', 'b']);

    ws.reorderPinnedTrack('c', 'b', 'after');
    expect(ws.pinnedTrackIds).toEqual(['a', 'b', 'c']);

    ws.reorderPinnedTrack('a', 'b', 'after');
    expect(ws.pinnedTrackIds).toEqual(['b', 'a', 'c']);

    // No-ops for same id or unknown ids
    ws.reorderPinnedTrack('a', 'a', 'before');
    ws.reorderPinnedTrack('missing', 'a', 'before');
    ws.reorderPinnedTrack('a', 'missing', 'after');
    expect(ws.pinnedTrackIds).toEqual(['b', 'a', 'c']);
  });

  test('removing nodes or groups prunes their IDs from pinnedTrackIds', () => {
    const ws = new Workspace();
    const group = new TrackNode({id: 'g', name: 'Group'});
    const child1 = new TrackNode({id: 'c1', name: 'Child 1'});
    const child2 = new TrackNode({id: 'c2', name: 'Child 2'});
    const sibling = new TrackNode({id: 's', name: 'Sibling'});
    group.addChildLast(child1);
    group.addChildLast(child2);
    ws.addChildLast(group);
    ws.addChildLast(sibling);

    child1.pin();
    child2.pin();
    sibling.pin();
    expect(ws.pinnedTrackIds).toEqual(['c1', 'c2', 's']);

    // Removing a single pinned node
    child1.remove();
    expect(ws.pinnedTrackIds).toEqual(['c2', 's']);

    // Removing an ancestor group prunes pinned descendants
    ws.removeChild(group);
    expect(ws.pinnedTrackIds).toEqual(['s']);

    // Clearing the workspace prunes remaining pins
    ws.tracks.clear();
    expect(ws.pinnedTrackIds).toEqual([]);
  });

  test('moving a pinned node within the same workspace preserves its pin', () => {
    const ws = new Workspace();
    const groupA = new TrackNode({id: 'ga', name: 'Group A'});
    const groupB = new TrackNode({id: 'gb', name: 'Group B'});
    const track = new TrackNode({id: 't', name: 'Track'});
    groupA.addChildLast(track);
    ws.addChildLast(groupA);
    ws.addChildLast(groupB);

    track.pin();
    expect(track.isPinned).toBe(true);

    // Move track from groupA to groupB in the same workspace
    groupB.addChildLast(track);
    expect(track.isPinned).toBe(true);
    expect(ws.pinnedTrackIds).toEqual(['t']);
    expect(ws.pinnedTracks).toEqual([track]);
  });
});
