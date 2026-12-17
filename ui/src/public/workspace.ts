// Copyright (C) 2024 The Android Open Source Project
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

import {assertTrue} from '../base/assert';
import {deepFreeze} from '../base/object_utils';
import {errResult, okResult, type Result} from '../base/result';
import {uuidv4} from '../base/uuid';
import type {
  TrackFacetDescriptor,
  TrackFacetValue,
  TrackRendererBinding,
  TrackRendererId,
} from './track_entity';

export interface WorkspaceManager {
  // This is the same of ctx.workspace, exposed for consistency also here.
  readonly currentWorkspace: Workspace;
  readonly all: ReadonlyArray<Workspace>;
  createEmptyWorkspace(displayName: string, id?: string): Workspace;
  removeWorkspace(workspace: Workspace): void;
  switchWorkspace(workspace: Workspace): void;
}

let sessionUniqueIdCounter = 0;

/**
 * Creates a short ID which is unique to this instance of the UI.
 *
 * The advantage of using this over uuidv4() is that the ids produced are
 * significantly shorter, saving memory and making them more human
 * read/write-able which helps when debugging.
 *
 * Note: The ID range will reset every time the UI is restarted, so be careful
 * not rely on these IDs in any medium that can survive between UI instances.
 *
 * TODO(stevegolton): We could possibly move this into its own module and use it
 * everywhere where session-unique ids are required.
 */
function createSessionUniqueId(): string {
  return (sessionUniqueIdCounter++).toString();
}

function reserveSessionIdIfNumeric(id: string): void {
  if (/^\d+$/.test(id)) {
    const parsed = Number(id);
    if (Number.isSafeInteger(parsed) && parsed >= sessionUniqueIdCounter) {
      sessionUniqueIdCounter = parsed + 1;
    }
  }
}

function clonePlainData<T>(value: T): T {
  if (value === undefined || value === null || typeof value !== 'object') {
    return value;
  }
  if (Array.isArray(value)) {
    return value.map((item) => clonePlainData(item)) as unknown as T;
  }
  const copy: Record<string, unknown> = {};
  for (const [k, v] of Object.entries(value)) {
    copy[k] = clonePlainData(v);
  }
  return copy as T;
}

interface SafeParseSchema<P> {
  safeParse(
    data: unknown,
  ): {success: true; data: P} | {success: false; error: {message: string}};
}

type CachedParseResult =
  | {readonly ok: true; readonly data: unknown}
  | {readonly ok: false; readonly message: string};

// WeakMap-backed Zod validation cache keyed by `schema -> (frozen object -> result)`.
// Because `renderer.params` and facet values are deep-frozen on write, validation
// runs at most once per unique immutable object reference and old versions are
// automatically garbage-collected.
const zodValidationCache = new WeakMap<
  object,
  WeakMap<object, CachedParseResult>
>();

function parseWithMemo<P>(
  schema: SafeParseSchema<P>,
  raw: unknown,
):
  | {readonly ok: true; readonly data: P}
  | {readonly ok: false; readonly message: string} {
  if (raw !== null && typeof raw === 'object') {
    let byValue = zodValidationCache.get(schema);
    if (byValue === undefined) {
      byValue = new WeakMap<object, CachedParseResult>();
      zodValidationCache.set(schema, byValue);
    }
    const cached = byValue.get(raw);
    if (cached !== undefined) {
      return cached as
        | {readonly ok: true; readonly data: P}
        | {readonly ok: false; readonly message: string};
    }
    const res = schema.safeParse(raw);
    const outcome: CachedParseResult = res.success
      ? {ok: true, data: deepFreeze(res.data)}
      : {ok: false, message: res.error.message};
    byValue.set(raw, outcome);
    return outcome as
      | {readonly ok: true; readonly data: P}
      | {readonly ok: false; readonly message: string};
  }

  const res = schema.safeParse(raw);
  return res.success
    ? {ok: true, data: deepFreeze(res.data)}
    : {ok: false, message: res.error.message};
}

export interface TrackNodeArgs {
  id: string;
  name: string;
  uri: string;
  pinnedSourceId: string;
  headless: boolean;
  sortOrder: number;
  collapsed: boolean;
  isSummary: boolean;
  removable: boolean;
  subtitle: string;
  chips: ReadonlyArray<string>;
  renderer: TrackRendererBinding<unknown>;
  facets:
    ReadonlyArray<TrackFacetValue<unknown>> | Readonly<Record<string, unknown>>;
  onExpand?: () => void;
}

/**
 * A pure-data entity node representing a track or track group in a workspace.
 * Can optionally bind a `renderer` (`0..1` TrackComponent ID + params) and any
 * number of typed `facets` (`0..N` Zod-validated property buckets).
 */
export class TrackNode {
  // Immutable unique (within the workspace) ID of this track node. Used for
  // efficiently retrieving this node object from a workspace.
  public readonly id: string;

  // A human readable name for this track - displayed in the track shell.
  public name: string;

  // Legacy URI of the track content to display here. Optional for ECS tracks
  // that bind a `renderer` directly on the TrackNode.
  public uri?: string;

  // When this node is a pinned projection created by Workspace.pinTrack(),
  // holds the `id` of the originating TrackNode so both views share identity
  // and TrackComponentInstance state.
  public readonly pinnedSourceId?: string;

  // Optional sort order, which workspaces may or may not take advantage of for
  // sorting when displaying the workspace. Lower numbers appear first.
  public sortOrder?: number;

  // Don't show the header at all for this track, just show its un-nested
  // children. This is helpful to group together tracks that logically belong to
  // the same group (e.g. all ftrace cpu tracks) and ease the job of
  // sorting/grouping plugins.
  public headless: boolean;

  // If true, this track is to be used as a summary for its children. When the
  // group is expanded the track will become sticky to the top of the viewport
  // to provide context for the tracks within, and the content of this track
  // shall be omitted. It will also be squashed down to a smaller height to save
  // vertical space.
  public isSummary: boolean;

  // If true, this node will be removable by the user. It will show a little
  // close button in the track shell which the user can press to remove the
  // track from the workspace.
  public removable: boolean;

  // Optional subtitle displayed underneath the track name in the track shell.
  public subtitle?: string;

  // Optional: A list of strings displayed as "chips" in the track shell.
  public chips?: ReadonlyArray<string>;

  protected _collapsed = true;
  protected _children: Array<TrackNode> = [];
  protected readonly tracksById = new Map<string, TrackNode>();
  protected readonly tracksByUri = new Map<string, TrackNode>();
  private _parent?: TrackNode;
  private _onExpand?: () => void;
  private _renderer?: TrackRendererBinding<unknown>;
  private readonly _facets = new Map<string, unknown>();
  public _workspace?: Workspace;

  get parent(): TrackNode | undefined {
    return this._parent;
  }

  /**
   * Logical key identifying this track's content for selection, pinning, and
   * mounted TrackComponentInstance sharing. Uses `uri` when present (for
   * backwards compatibility), otherwise `pinnedSourceId ?? id`.
   */
  get key(): string {
    return this.uri ?? this.pinnedSourceId ?? this.id;
  }

  /**
   * True if this node has renderable track content (either a bound `renderer`
   * component or a legacy `uri`).
   */
  get hasContent(): boolean {
    return this._renderer !== undefined || this.uri !== undefined;
  }

  constructor(args?: Partial<TrackNodeArgs>) {
    const {
      id,
      name = '',
      uri,
      pinnedSourceId,
      headless = false,
      sortOrder,
      collapsed = true,
      isSummary = false,
      removable = false,
      subtitle,
      chips,
      renderer,
      facets,
      onExpand,
    } = args ?? {};

    if (id !== undefined) {
      reserveSessionIdIfNumeric(id);
      this.id = id;
    } else {
      this.id = createSessionUniqueId();
    }
    this.uri = uri;
    this.pinnedSourceId = pinnedSourceId;
    this.headless = headless;
    this.name = name;
    this.sortOrder = sortOrder;
    this.isSummary = isSummary;
    this._collapsed = collapsed;
    this.removable = removable;
    this.subtitle = subtitle;
    this.chips = chips;
    this._onExpand = onExpand;
    this._renderer = renderer !== undefined ? deepFreeze(renderer) : undefined;

    if (facets !== undefined) {
      if (Array.isArray(facets)) {
        for (const f of facets) {
          this._facets.set(f.id, deepFreeze(f.value));
        }
      } else {
        const record = facets as Readonly<Record<string, unknown>>;
        for (const [facetId, val] of Object.entries(record)) {
          if (val !== undefined) {
            this._facets.set(facetId, deepFreeze(val));
          }
        }
      }
    }
  }

  // ===========================================================================
  // Renderer slot (`0..1` per TrackNode)
  // ===========================================================================

  get renderer(): TrackRendererBinding<unknown> | undefined {
    return this._renderer;
  }

  /**
   * Binds or updates the renderer on this node without recreating any mounted
   * TrackComponentInstance. Also syncs any pinned twin sharing `this.key` in
   * the same workspace.
   */
  setRenderer(binding: TrackRendererBinding<unknown> | undefined): void {
    const frozen = binding !== undefined ? deepFreeze(binding) : undefined;
    this._setRendererInternal(frozen);
    const ws = this.workspace;
    if (ws !== undefined) {
      const targetKey = this.key;
      for (const peer of ws.allNodes) {
        if (peer !== this && peer.key === targetKey) {
          peer._setRendererInternal(frozen);
        }
      }
    }
  }

  private _setRendererInternal(
    binding: TrackRendererBinding<unknown> | undefined,
  ): void {
    this._renderer = binding;
  }

  /**
   * Updates the typed params for `rendererId` in place without recreating the
   * mounted TrackComponentInstance.
   */
  updateRendererParams<P>(
    rendererId: TrackRendererId<P>,
    updater: P | ((prev: P) => P),
  ): void {
    if (typeof updater === 'function') {
      const current = this.getRendererParams(rendererId);
      if (current === undefined) return;
      const fn = updater as (prev: P) => P;
      this.setRenderer(rendererId.bind(fn(current)));
    } else {
      this.setRenderer(rendererId.bind(updater));
    }
  }

  /**
   * Validates and returns the typed params if this node uses `rendererId`.
   * Results are memoized via WeakMap per immutable params object reference.
   */
  getRendererParams<P>(rendererId: TrackRendererId<P>): P | undefined {
    if (this._renderer?.id !== rendererId.id) {
      return undefined;
    }
    const parsed = this.parseRendererParams(rendererId.schema);
    return parsed.ok ? parsed.data : undefined;
  }

  /**
   * Internal helper used by TrackManager to validate `renderer.params` against
   * a registered TrackComponent's Zod schema (memoized by WeakMap on the
   * immutable params object), returning either the validated data or a
   * descriptive validation Error.
   */
  parseRendererParams<P>(
    schema: SafeParseSchema<P>,
  ):
    | {readonly ok: true; readonly data: P}
    | {readonly ok: false; readonly error: Error} {
    const outcome = parseWithMemo(schema, this._renderer?.params);
    if (outcome.ok) {
      return outcome;
    }
    return {
      ok: false,
      error: new Error(
        `Invalid params for track renderer '${this._renderer?.id ?? '<unknown>'}': ${outcome.message}`,
      ),
    };
  }

  // ===========================================================================
  // Facets bag (`0..N` typed property buckets per TrackNode)
  // ===========================================================================

  /**
   * Reads and Zod-validates a facet attached to this node. Memoized via WeakMap
   * per immutable facet object reference. Returns `undefined` if not present or
   * invalid.
   */
  getFacet<T>(descriptor: TrackFacetDescriptor<T>): T | undefined {
    if (!this._facets.has(descriptor.id)) {
      return undefined;
    }
    const raw = this._facets.get(descriptor.id);
    const outcome = parseWithMemo(descriptor.schema, raw);
    return outcome.ok ? outcome.data : undefined;
  }

  hasFacet<T>(descriptor: TrackFacetDescriptor<T>): boolean {
    return this.getFacet(descriptor) !== undefined;
  }

  setFacet<T>(descriptor: TrackFacetDescriptor<T>, value: T): void {
    const frozen = deepFreeze(value);
    this._setFacetInternal(descriptor.id, frozen);
    const ws = this.workspace;
    if (ws !== undefined) {
      const targetKey = this.key;
      for (const peer of ws.allNodes) {
        if (peer !== this && peer.key === targetKey) {
          peer._setFacetInternal(descriptor.id, frozen);
        }
      }
    }
  }

  private _setFacetInternal(facetId: string, value: unknown): void {
    this._facets.set(facetId, value);
  }

  removeFacet<T>(descriptor: TrackFacetDescriptor<T>): void {
    this._facets.delete(descriptor.id);
    const ws = this.workspace;
    if (ws !== undefined) {
      const targetKey = this.key;
      for (const peer of ws.allNodes) {
        if (peer !== this && peer.key === targetKey) {
          peer._facets.delete(descriptor.id);
        }
      }
    }
  }

  get rawFacets(): Readonly<Record<string, unknown>> {
    const out: Record<string, unknown> = {};
    for (const [k, v] of this._facets) {
      out[k] = v;
    }
    return out;
  }

  get hasFacets(): boolean {
    return this._facets.size > 0;
  }

  /**
   * Remove this track from it's parent & unpin from the workspace if pinned.
   */
  remove(): void {
    this.workspace?.unpinTrack(this);
    this.parent?.removeChild(this);
  }

  /**
   * Add this track to the list of pinned tracks in its parent workspace.
   *
   * Has no effect if this track is not added to a workspace.
   */
  pin(): void {
    this.workspace?.pinTrack(this);
  }

  /**
   * Remove this track from the list of pinned tracks in its parent workspace.
   *
   * Has no effect if this track is not added to a workspace.
   */
  unpin(): void {
    this.workspace?.unpinTrack(this);
  }

  /**
   * Returns true if this node is added to a workspace as is in the pinned track
   * list of that workspace.
   */
  get isPinned(): boolean {
    return Boolean(this.workspace?.hasPinnedTrack(this));
  }

  /**
   * Find the closest visible ancestor TrackNode.
   *
   * Given the path from the root workspace to this node, find the fist one,
   * starting from the root, which is collapsed. This will be, from the user's
   * point of view, the closest ancestor of this node.
   *
   * Returns undefined if this node is actually visible.
   *
   * TODO(stevegolton): Should it return itself in this case?
   */
  findClosestVisibleAncestor(): TrackNode {
    // Build a path from the root workspace to this node
    const path: TrackNode[] = [];
    let node = this.parent;
    while (node) {
      path.unshift(node);
      node = node.parent;
    }

    // Find the first collapsed track in the path starting from the root. This
    // is effectively the closest we can get to this node without expanding any
    // groups.
    return path.find((node) => node.collapsed) ?? this;
  }

  /**
   * Expand all ancestor nodes.
   */
  reveal(): void {
    let parent = this.parent;
    while (parent) {
      parent.expand();
      parent = parent.parent;
    }
  }

  /**
   * Get all ancestors of this node from root to immediate parent.
   * Returns an empty array if this node has no parent.
   */
  getAncestors(): TrackNode[] {
    const ancestors: TrackNode[] = [];
    let current = this.parent;
    while (current && current.name !== '') {
      ancestors.push(current);
      current = current.parent;
    }
    return ancestors.reverse(); // Return from root to immediate parent
  }

  /**
   * Find this node's root node - this may be a workspace or another node.
   */
  get rootNode(): TrackNode {
    let node: TrackNode = this;
    while (node.parent) {
      node = node.parent;
    }
    return node;
  }

  /**
   * Find this node's workspace if it is attached to one.
   */
  get workspace(): Workspace | undefined {
    return this.rootNode._workspace;
  }

  /**
   * Mark this node as un-collapsed, indicating its children should be rendered.
   */
  expand(): void {
    if (this._collapsed) {
      this._collapsed = false;
      this._onExpand?.();
    }
  }

  /**
   * Mark this node as collapsed, indicating its children should not be
   * rendered.
   */
  collapse(): void {
    this._collapsed = true;
  }

  /**
   * Expand this node and all its descendants.
   * Uses a tree-walk to expand descendants in a predictable pattern:
   * depth-first in pre-order.
   */
  expandAll(): void {
    this.expand();
    for (const child of this.children) {
      child.expandAll();
    }
  }

  /**
   * Collapse this node and all its descendants.
   */
  collapseAll(): void {
    this.collapse();
    for (const child of this.children) {
      child.collapseAll();
    }
  }

  /**
   * Toggle the collapsed state.
   */
  toggleCollapsed(): void {
    const wasCollapsed = this._collapsed;
    this._collapsed = !this._collapsed;
    if (wasCollapsed && !this._collapsed) {
      this._onExpand?.();
    }
  }

  /**
   * Whether this node is collapsed, indicating its children should be rendered.
   */
  get collapsed(): boolean {
    return this._collapsed;
  }

  /**
   * Whether this node is expanded - i.e. not collapsed, indicating its children
   * should be rendered.
   */
  get expanded(): boolean {
    return !this._collapsed;
  }

  /**
   * Returns the list of titles representing the full path from the root node to
   * the current node. This path consists only of node titles, workspaces are
   * omitted.
   */
  get fullPath(): ReadonlyArray<string> {
    let fullPath = [this.name];
    let parent = this.parent;
    while (parent) {
      // Ignore headless containers as they don't appear in the tree...
      if (!parent.headless && parent.name !== '') {
        fullPath = [parent.name, ...fullPath];
      }
      parent = parent.parent;
    }
    return fullPath;
  }

  /**
   * True if this node has children, false otherwise.
   */
  get hasChildren(): boolean {
    return this._children.length > 0;
  }

  /**
   * The ordered list of children belonging to this node.
   */
  get children(): ReadonlyArray<TrackNode> {
    return this._children;
  }

  /**
   * Inserts a new child node considering it's sortOrder.
   *
   * The child will be added before the first child whose |sortOrder| is greater
   * than the child node's sort order, or at the end if one does not exist. If
   * |sortOrder| is omitted on either node in the comparison it is assumed to be
   * 0.
   *
   * @param child - The child node to add.
   */
  addChildInOrder(child: TrackNode): Result {
    const insertPoint = this._children.find(
      (n) => (n.sortOrder ?? 0) > (child.sortOrder ?? 0),
    );
    if (insertPoint) {
      return this.addChildBefore(child, insertPoint);
    } else {
      return this.addChildLast(child);
    }
  }

  /**
   * Add a new child node at the end of the list of children.
   *
   * @param child The new child node to add.
   */
  addChildLast(child: TrackNode): Result {
    const result = this.adopt(child);
    if (!result.ok) return result;
    this._children.push(child);
    return result;
  }

  /**
   * Add a new child node at the start of the list of children.
   *
   * @param child The child node to add.
   */
  addChildFirst(child: TrackNode): Result {
    const result = this.adopt(child);
    if (!result.ok) return result;
    this._children.unshift(child);
    return result;
  }

  /**
   * Add a new child node before an existing child node.
   *
   * @param child The child node to add.
   * @param referenceNode An existing child node. The new node will be added
   * before this node.
   */
  addChildBefore(child: TrackNode, referenceNode: TrackNode): Result {
    // Nodes are the same, nothing to do.
    if (child === referenceNode) return okResult();

    assertTrue(this.children.includes(referenceNode));

    const result = this.adopt(child);
    if (!result.ok) return result;

    const indexOfReference = this.children.indexOf(referenceNode);
    this._children.splice(indexOfReference, 0, child);

    return okResult();
  }

  /**
   * Add a new child node after an existing child node.
   *
   * @param child The child node to add.
   * @param referenceNode An existing child node. The new node will be added
   * after this node.
   */
  addChildAfter(child: TrackNode, referenceNode: TrackNode): Result {
    // Nodes are the same, nothing to do.
    if (child === referenceNode) return okResult();

    assertTrue(this.children.includes(referenceNode));

    const result = this.adopt(child);
    if (!result.ok) return result;

    const indexOfReference = this.children.indexOf(referenceNode);
    this._children.splice(indexOfReference + 1, 0, child);

    return okResult();
  }

  /**
   * Remove a child node from this node.
   *
   * @param child The child node to remove.
   */
  removeChild(child: TrackNode): void {
    const prevWorkspace = this.workspace;
    this._children = this.children.filter((x) => child !== x);
    child._parent = undefined;
    this.removeFromIndex(child);
    this.propagateRemoval(child);
    prevWorkspace?._notifyNodesRemoved();
  }

  /**
   * The flattened list of all descendent nodes in depth first order.
   *
   * Use flatTracks if you don't care about track order, as it's more
   * efficient.
   */
  get flatTracksOrdered(): ReadonlyArray<TrackNode> {
    const tracks: TrackNode[] = [];
    this.collectFlatTracks(tracks);
    return tracks;
  }

  private collectFlatTracks(tracks: TrackNode[]): void {
    for (const child of this.children) {
      tracks.push(child); // Push the current node before its children
      child.collectFlatTracks(tracks); // Recurse to collect child tracks
    }
  }

  /**
   * The flattened list of all descendent nodes in no particular order.
   */
  get flatTracks(): ReadonlyArray<TrackNode> {
    return Array.from(this.tracksById.values());
  }

  /**
   * Remove all children from this node.
   */
  clear(): void {
    const prevWorkspace = this.workspace;
    for (const child of this._children) {
      child._parent = undefined;
    }
    this._children = [];
    this.tracksById.clear();
    this.tracksByUri.clear();
    prevWorkspace?._notifyNodesRemoved();
  }

  /**
   * Get a track node by its id.
   *
   * Note: This is an O(1) operation.
   *
   * @param id The id of the node we want to find.
   * @returns The node or undefined if no such node exists.
   */
  getTrackById(id: string): TrackNode | undefined {
    return this.tracksById.get(id);
  }

  /**
   * Get a track node via its URI or logical key (`key`).
   *
   * Note: This is an O(1) operation.
   *
   * @param uri The uri or key of the track to find.
   * @returns The node or undefined if no such node exists with this URI/key.
   */
  getTrackByUri(uri: string): TrackNode | undefined {
    return this.tracksByUri.get(uri) ?? this.tracksById.get(uri);
  }

  /**
   * Creates an independent copy of this node with a new ID (deep-cloning
   * renderer params and facets so mutations on the copy do not affect the
   * original).
   *
   * @param deep - If true, children are copied too.
   * @returns - A copy of this node.
   */
  clone(deep = false): TrackNode {
    const cloned = new TrackNode({
      name: this.name,
      uri: this.uri,
      headless: this.headless,
      sortOrder: this.sortOrder,
      collapsed: this._collapsed,
      isSummary: this.isSummary,
      removable: this.removable,
      subtitle: this.subtitle,
      chips: this.chips ? [...this.chips] : undefined,
      renderer: this._renderer
        ? {
            id: this._renderer.id,
            params: clonePlainData(this._renderer.params),
          }
        : undefined,
      facets: this.hasFacets ? clonePlainData(this.rawFacets) : undefined,
    });
    if (deep) {
      this.children.forEach((c) => {
        cloned.addChildLast(c.clone(deep));
      });
    }
    return cloned;
  }

  private adopt(child: TrackNode): Result {
    if (child === this || child.getTrackById(this.id)) {
      return errResult(
        'Cannot move track into itself or one of its descendants',
      );
    }

    if (child.parent) {
      child.parent.removeChild(child);
    }
    child._parent = this;
    this.addToIndex(child);
    this.propagateAddition(child);

    return okResult();
  }

  private addToIndex(child: TrackNode) {
    this.tracksById.set(child.id, child);
    for (const [id, node] of child.tracksById) {
      this.tracksById.set(id, node);
    }

    this.tracksByUri.set(child.key, child);
    if (child.uri !== undefined) {
      this.tracksByUri.set(child.uri, child);
    }
    for (const [uri, node] of child.tracksByUri) {
      this.tracksByUri.set(uri, node);
    }
  }

  private removeFromIndex(child: TrackNode) {
    this.tracksById.delete(child.id);
    for (const [id] of child.tracksById) {
      this.tracksById.delete(id);
    }

    if (this.tracksByUri.get(child.key) === child) {
      this.tracksByUri.delete(child.key);
    }
    if (child.uri !== undefined && this.tracksByUri.get(child.uri) === child) {
      this.tracksByUri.delete(child.uri);
    }
    for (const [uri, node] of child.tracksByUri) {
      if (this.tracksByUri.get(uri) === node) {
        this.tracksByUri.delete(uri);
      }
    }
  }

  private propagateAddition(node: TrackNode): void {
    if (this.parent) {
      this.parent.addToIndex(node);
      this.parent.propagateAddition(node);
    }
  }

  private propagateRemoval(node: TrackNode): void {
    if (this.parent) {
      this.parent.removeFromIndex(node);
      this.parent.propagateRemoval(node);
    }
  }
}

/**
 * Defines a workspace containing a track tree and a pinned area.
 */
export class Workspace {
  public title = '<untitled-workspace>';
  // Unique identifier for this workspace. Must be globally unique as it is
  // persisted in permalink state to track and restore workspaces across
  // sessions.
  public readonly id: string;
  public userEditable: boolean = true;

  // Dummy node to contain the pinned tracks
  public readonly pinnedTracksNode = new TrackNode();
  public readonly tracks = new TrackNode();
  public _onNodesRemoved?: () => void;

  get pinnedTracks(): ReadonlyArray<TrackNode> {
    return this.pinnedTracksNode.children;
  }

  /**
   * Returns all TrackNodes across both the main track tree and pinned area.
   */
  get allNodes(): ReadonlyArray<TrackNode> {
    return [...this.tracks.flatTracks, ...this.pinnedTracksNode.flatTracks];
  }

  constructor(id?: string) {
    this.id = id ?? uuidv4();
    this.pinnedTracksNode._workspace = this;
    this.tracks._workspace = this;

    // Expanding these nodes makes the logic work
    this.pinnedTracksNode.expand();
    this.tracks.expand();
  }

  _notifyNodesRemoved(): void {
    this._onNodesRemoved?.();
  }

  /**
   * Reset the entire workspace including the pinned tracks.
   */
  clear(): void {
    this.pinnedTracksNode.clear();
    this.tracks.clear();
  }

  /**
   * Adds a track node to this workspace's pinned area, preserving its logical
   * `key`, `renderer`, and `facets` so it shares the same mounted
   * TrackComponentInstance as the tree node.
   */
  pinTrack(track: TrackNode): void {
    if (this.hasPinnedTrack(track)) return;
    const cloned = new TrackNode({
      uri: track.uri,
      pinnedSourceId: track.pinnedSourceId ?? track.id,
      name: track.name,
      subtitle: track.subtitle,
      removable: track.removable,
      chips: track.chips,
      renderer: track.renderer,
      facets: track.hasFacets ? track.rawFacets : undefined,
    });
    this.pinnedTracksNode.addChildLast(cloned);
  }

  /**
   * Removes a track node from this workspace's pinned area.
   */
  unpinTrack(track: TrackNode): void {
    const targetKey = track.key;
    const foundNode = this.pinnedTracksNode.children.find(
      (t) => t.key === targetKey,
    );
    if (foundNode) {
      this.pinnedTracksNode.removeChild(foundNode);
    }
  }

  /**
   * Check if this workspace has a pinned track with the same logical key as
   * |track|.
   */
  hasPinnedTrack(track: TrackNode): boolean {
    const targetKey = track.key;
    return this.pinnedTracksNode.flatTracks.some((p) => p.key === targetKey);
  }

  /**
   * Get a track node via its URI or logical key (`key`). Checks the main track
   * tree first, then falls back to standalone pinned tracks (e.g. debug tracks).
   */
  getTrackByUri(uri: string): TrackNode | undefined {
    return (
      this.tracks.getTrackByUri(uri) ?? this.pinnedTracksNode.getTrackByUri(uri)
    );
  }

  /**
   * Get a track node by its id.
   *
   * Note: This is an O(1) operation.
   *
   * @param id The id of the node we want to find.
   * @returns The node or undefined if no such node exists.
   */
  getTrackById(id: string): TrackNode | undefined {
    return (
      this.tracks.getTrackById(id) || this.pinnedTracksNode.getTrackById(id)
    );
  }

  /**
   * The ordered list of children belonging to this node.
   */
  get children(): ReadonlyArray<TrackNode> {
    return this.tracks.children;
  }

  /**
   * Inserts a new child node considering it's sortOrder.
   *
   * The child will be added before the first child whose |sortOrder| is greater
   * than the child node's sort order, or at the end if one does not exist. If
   * |sortOrder| is omitted on either node in the comparison it is assumed to be
   * 0.
   *
   * @param child - The child node to add.
   */
  addChildInOrder(child: TrackNode): Result {
    return this.tracks.addChildInOrder(child);
  }

  /**
   * Add a new child node at the end of the list of children.
   *
   * @param child The new child node to add.
   */
  addChildLast(child: TrackNode): Result {
    return this.tracks.addChildLast(child);
  }

  /**
   * Add a new child node at the start of the list of children.
   *
   * @param child The child node to add.
   */
  addChildFirst(child: TrackNode): Result {
    return this.tracks.addChildFirst(child);
  }

  /**
   * Add a new child node before an existing child node.
   *
   * @param child The child node to add.
   * @param referenceNode An existing child node. The new node will be added
   * before this node.
   */
  addChildBefore(child: TrackNode, referenceNode: TrackNode): Result {
    return this.tracks.addChildBefore(child, referenceNode);
  }

  /**
   * Add a new child node after an existing child node.
   *
   * @param child The child node to add.
   * @param referenceNode An existing child node. The new node will be added
   * after this node.
   */
  addChildAfter(child: TrackNode, referenceNode: TrackNode): Result {
    return this.tracks.addChildAfter(child, referenceNode);
  }

  /**
   * Remove a child node from this node.
   *
   * @param child The child node to remove.
   */
  removeChild(child: TrackNode): void {
    this.tracks.removeChild(child);
  }

  /**
   * The flattened list of all descendent nodes in depth first order.
   *
   * Use flatTracks if you don't care about track order, as it's more
   * efficient.
   */
  get flatTracksOrdered() {
    return this.tracks.flatTracksOrdered;
  }

  /**
   * The flattened list of all descendent nodes in no particular order.
   */
  get flatTracks() {
    return this.tracks.flatTracks;
  }
}
