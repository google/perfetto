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

import m from 'mithril';
import {classNames} from '../../base/classnames';
import type {Size2D} from '../../base/geom';
import type {HighPrecisionTimeSpan} from '../../base/high_precision_time_span';
import type {Renderer} from '../../base/renderer';
import {calculateResolution} from '../../base/resolution';
import {Icons} from '../../base/semantic_icons';
import {TimeScale} from '../../base/time_scale';
import type {RequiredField} from '../../base/utils';
import {renderTrackSettingMenu} from '../../components/track_settings_renderer';
import {AppImpl} from '../../core/app_impl';
import {PerfStats, runningStatStr} from '../../core/perf_stats';
import type {TraceImpl} from '../../core/trace_impl';
import type {TrackWrapper} from '../../core/track_manager';
import {COLOR_ACCENT} from '../../frontend/css_constants';
import type {CanvasColors} from '../../public/canvas_colors';
import type {Trace} from '../../public/trace';
import type {Track, TrackRenderer} from '../../public/track';
import type {TrackNode, Workspace} from '../../public/workspace';
import {Anchor, linkify} from '../../widgets/anchor';
import {Button} from '../../widgets/button';
import {CodeSnippet} from '../../widgets/code_snippet';
import {MenuDivider, MenuItem, MenuTitle, PopupMenu} from '../../widgets/menu';
import {showModal} from '../../widgets/modal';
import {Popup} from '../../widgets/popup';
import {Tree, TreeNode} from '../../widgets/tree';
import type {TrackTreeItem, TrackTreeMovePosition} from './views/track_tree';

export interface TrackEntry {
  readonly node: TrackNode;
  readonly descriptor?: Track;
  readonly renderer?: TrackWrapper;
}

export function mapTrackNodes(
  trace: TraceImpl,
  rootNode: TrackNode,
  opts: {
    readonly showHeadlessTracks: boolean;
    readonly minTrackHeightPx: number;
    readonly canRemoveNodes: boolean;
    readonly scrollToNewTracks: boolean;
    readonly trackFilter?: (track: TrackNode) => boolean;
    readonly filtersApplied: boolean;
  },
): {
  readonly tracks: TrackTreeItem[];
  readonly entriesById: Map<string, TrackEntry>;
} {
  const {
    showHeadlessTracks,
    minTrackHeightPx,
    canRemoveNodes,
    scrollToNewTracks,
    trackFilter,
    filtersApplied,
  } = opts;
  const entriesById = new Map<string, TrackEntry>();

  const filterMatches = (node: TrackNode): boolean => {
    if (!trackFilter) return true;
    if (trackFilter(node)) return true;
    return node.children.some(filterMatches);
  };

  const mapNode = (node: TrackNode): TrackTreeItem | undefined => {
    if (!filterMatches(node)) return undefined;

    if (node.headless && !showHeadlessTracks) {
      const children: TrackTreeItem[] = [];
      for (const child of node.children) {
        const mapped = mapNode(child);
        if (mapped !== undefined) children.push(mapped);
      }
      return {
        id: node.id,
        title: node.name,
        headless: true,
        children,
      };
    }

    const descriptor = node.uri ? trace.tracks.getTrack(node.uri) : undefined;
    const renderer = node.uri
      ? trace.tracks.getWrappedTrack(node.uri)
      : undefined;
    entriesById.set(node.id, {node, descriptor, renderer});

    let children: TrackTreeItem[] | undefined;
    if ((node.expanded || filtersApplied) && node.hasChildren) {
      children = [];
      for (const child of node.children) {
        const mapped = mapNode(child);
        if (mapped !== undefined) children.push(mapped);
      }
      if (children.length === 0) {
        children = undefined;
      }
    }

    let scrollIntoView = false;
    if (trace.tracks.scrollToTrackNodeId === node.id) {
      trace.tracks.scrollToTrackNodeId = undefined;
      scrollIntoView = true;
    }

    const hasTooltip = descriptor?.renderer.renderTooltip !== undefined;

    return {
      id: node.id,
      title: node.name,
      subtitle: node.subtitle,
      ref: node.fullPath.join('/'),
      heightPx: getTrackHeight(
        node,
        renderer?.track,
        showHeadlessTracks,
        minTrackHeightPx,
      ),
      children,
      collapsible: !filtersApplied && node.hasChildren,
      collapsed: !filtersApplied && node.collapsed,
      headless: node.headless,
      summary: node.isSummary,
      chips: node.chips,
      buttons: () =>
        renderTrackButtons(trace, node, renderer, descriptor, canRemoveNodes),
      error: renderer?.getError(),
      highlight: isTrackHighlighted(trace, node),
      selected: isTrackSelected(trace, node),
      scrollToOnCreate: scrollToNewTracks || scrollIntoView,
      pluginId: renderer?.desc.pluginId,
      feature: renderer?.desc.feature,
      renderTooltip: hasTooltip
        ? () => descriptor?.renderer.renderTooltip?.()
        : undefined,
    };
  };

  const tracks: TrackTreeItem[] = [];
  for (const child of rootNode.children) {
    const mapped = mapNode(child);
    if (mapped !== undefined) tracks.push(mapped);
  }
  return {tracks, entriesById};
}

export const TRACK_MIN_HEIGHT_SETTING = 'dev.perfetto.TrackMinHeightPx';
export const DEFAULT_TRACK_MIN_HEIGHT_PX = 18;
export const MINIMUM_TRACK_MIN_HEIGHT_PX = DEFAULT_TRACK_MIN_HEIGHT_PX;

export function getTrackMinHeightPx(): number {
  return (
    (AppImpl.instance.settings.get(TRACK_MIN_HEIGHT_SETTING)?.get() as
      number | undefined) ?? DEFAULT_TRACK_MIN_HEIGHT_PX
  );
}

export function getTrackHeight(
  node: TrackNode,
  track: TrackRenderer | undefined,
  showHeadless = false,
  minHeightPx = getTrackMinHeightPx(),
): number {
  // Headless tracks have an effective height of 0, unless we're explicitly
  // showing them.
  if (node.headless && !showHeadless) return 0;

  // Expanded summary tracks don't show any data, so make them a little more
  // compact to save space.
  if (node.isSummary && node.expanded) return minHeightPx;

  const trackHeight = track?.getHeight?.();
  if (trackHeight === undefined) return minHeightPx;

  // Limit the minimum height of a track, and also round up to the nearest
  // integer, as sub-integer DOM alignment can cause issues e.g. with sticky
  // positioning.
  return Math.ceil(Math.max(trackHeight, minHeightPx));
}

export function renderTrackButtons(
  trace: TraceImpl,
  node: TrackNode,
  renderer: TrackWrapper | undefined,
  descriptor: Track | undefined,
  removable: boolean,
): m.Children {
  const description = renderer?.desc.description;
  return [
    // Hover-only buttons first
    renderer?.track.getTrackShellButtons?.(),
    description !== undefined &&
      renderHelpButton(
        typeof description === 'function'
          ? description()
          : linkify(description),
      ),
    (removable || node.removable) && renderCloseButton(node),
    renderTrackMenuButton(trace, node, descriptor),
    // Always-visible buttons last (pin button is visible when pinned)
    // We don't want summary tracks to be pinned as they rarely have
    // useful information.
    !node.isSummary && renderPinButton(node),
    // Area selection (when in area selection mode is always visible so put
    // it at the end)
    renderAreaSelectionCheckbox(trace, node),
  ];
}

export function isTrackHighlighted(trace: TraceImpl, node: TrackNode): boolean {
  // The track should be highlighted if the current search result matches this
  // track or one of its children.
  const searchIndex = trace.search.resultIndex;
  const searchResults = trace.search.searchResults;

  if (searchIndex !== -1 && searchResults !== undefined) {
    const uri = searchResults.trackUris[searchIndex]!;
    if (uri === node.uri || node.getTrackByUri(uri)) {
      return true;
    }
  }

  const curSelection = trace.selection;
  if (
    curSelection.selection.kind === 'track' &&
    curSelection.selection.trackUri === node.uri
  ) {
    return true;
  }

  return false;
}

// Returns true if this track is part of the current selection, either because
// it's directly selected, or - for summary tracks - because one of its
// children is.
export function isTrackSelected(trace: TraceImpl, node: TrackNode): boolean {
  const selection = trace.selection.selection;

  switch (selection.kind) {
    case 'area':
      if (node.isSummary) {
        return selection.trackUris.some((uri) => node.getTrackByUri(uri));
      }
      return node.uri !== undefined && selection.trackUris.includes(node.uri);
    case 'track':
    case 'track_event':
      if (node.isSummary) {
        return Boolean(node.getTrackByUri(selection.trackUri));
      }
      return node.uri === selection.trackUri;
    default:
      return false;
  }
}

export function moveTrackNode(
  draggedNodeId: string,
  targetNode: TrackNode,
  position: TrackTreeMovePosition,
): void {
  const nodeToMove = targetNode.workspace?.getTrackById(draggedNodeId);
  if (!nodeToMove) return;

  if (position === 'inside') {
    const result = targetNode.addChildLast(nodeToMove);
    if (result.ok) {
      targetNode.expand();
    } else {
      showTrackMoveErrorModal(result.error);
    }
    return;
  }

  const parentNode = targetNode.parent;
  if (!parentNode) return;

  const result =
    position === 'before'
      ? parentNode.addChildBefore(nodeToMove, targetNode)
      : parentNode.addChildAfter(nodeToMove, targetNode);
  if (!result.ok) {
    showTrackMoveErrorModal(result.error);
  }
}

// Render the track's WebGL rectangles and Canvas 2D content. Expects the
// renderer/ctx to already be clipped and translated to the track's top-left.
export function renderTrackCanvas(
  trace: TraceImpl,
  node: TrackNode,
  trackRenderer: TrackWrapper | undefined,
  ctx: CanvasRenderingContext2D,
  size: Size2D,
  visibleWindow: HighPrecisionTimeSpan,
  perfStatsEnabled: boolean,
  trackPerfStats: WeakMap<TrackNode, PerfStats>,
  colors: CanvasColors,
  renderer: Renderer,
): void {
  const timescale = new TimeScale(visibleWindow, {
    left: 0,
    right: size.width,
  });

  const maybeNewResolution = calculateResolution(visibleWindow, size.width);
  if (!maybeNewResolution.ok) {
    return;
  }

  const start = performance.now();
  if (node.uri) {
    trackRenderer?.render({
      trackUri: node.uri,
      trackNode: node,
      visibleWindow,
      size,
      resolution: maybeNewResolution.value,
      ctx,
      timescale,
      colors,
      renderer,
    });
  }

  highlightIfTrackInAreaSelection(trace, node, ctx, timescale, size);

  if (!perfStatsEnabled) return;
  const renderTime = performance.now() - start;
  updateAndRenderTrackPerfStats(node, ctx, size, renderTime, trackPerfStats);
}

function showTrackMoveErrorModal(msg: string) {
  showModal({
    title: 'Error',
    content: msg,
    buttons: [{text: 'OK'}],
  });
}

function renderCloseButton(node: TrackNode) {
  return m(Button, {
    onclick: () => {
      node.remove();
    },
    className: 'pf-visible-on-hover',
    icon: Icons.Close,
    title: 'Remove track',
    compact: true,
  });
}

function renderPinButton(node: TrackNode): m.Children {
  const isPinned = node.isPinned;
  return m(Button, {
    className: classNames(!isPinned && 'pf-visible-on-hover'),
    onclick: () => {
      isPinned ? node.unpin() : node.pin();
    },
    icon: Icons.Pin,
    iconFilled: isPinned,
    title: isPinned ? 'Unpin' : 'Pin to top',
    compact: true,
  });
}

function renderHelpButton(helpText: m.Children | string): m.Children {
  return m(
    Popup,
    {
      trigger: m(Button, {
        className: classNames('pf-visible-on-hover'),
        icon: Icons.Help,
        compact: true,
      }),
    },
    helpText,
  );
}

function renderTrackMenuButton(
  trace: TraceImpl,
  node: TrackNode,
  descriptor?: Track,
): m.Children {
  return m(
    PopupMenu,
    {
      trigger: m(Button, {
        className: 'pf-visible-on-hover',
        icon: 'more_vert',
        compact: true,
        title: 'Track options',
      }),
    },
    // Putting these menu items inside a component means that view is only
    // called when the popup is actually open, which can improve DOM
    // render performance when we have thousands of tracks on screen.
    m(TrackPopupMenu, {
      trace,
      node,
      descriptor,
    }),
  );
}

function renderAreaSelectionCheckbox(
  trace: TraceImpl,
  node: TrackNode,
): m.Children {
  const selectionManager = trace.selection;
  const selection = selectionManager.selection;
  if (selection.kind === 'area') {
    if (node.isSummary) {
      const tracksWithUris = node.flatTracks.filter(
        (t) => t.uri !== undefined,
      ) as ReadonlyArray<RequiredField<TrackNode, 'uri'>>;

      const childTracksInSelection = tracksWithUris.map((t) =>
        selection.trackUris.includes(t.uri),
      );

      function renderButton(icon: string, title: string) {
        return m(Button, {
          onclick: () => {
            const uris = tracksWithUris.map((t) => t.uri);
            selectionManager.toggleGroupAreaSelection(uris);
          },
          compact: true,
          icon,
          title,
        });
      }

      if (childTracksInSelection.every((b) => b)) {
        return renderButton(
          Icons.Checkbox,
          'Remove child tracks from selection',
        );
      } else if (childTracksInSelection.some((b) => b)) {
        return renderButton(
          Icons.IndeterminateCheckbox,
          'Add remaining child tracks to selection',
        );
      } else {
        return renderButton(
          Icons.BlankCheckbox,
          'Add child tracks to selection',
        );
      }
    } else {
      const nodeUri = node.uri;
      if (nodeUri) {
        return m(Button, {
          onclick: () => {
            selectionManager.toggleTrackAreaSelection(nodeUri);
          },
          compact: true,
          ...(selection.trackUris.includes(nodeUri)
            ? {icon: Icons.Checkbox, title: 'Remove track'}
            : {icon: Icons.BlankCheckbox, title: 'Add track to selection'}),
        });
      }
    }
  }
  return undefined;
}

function highlightIfTrackInAreaSelection(
  trace: TraceImpl,
  node: TrackNode,
  ctx: CanvasRenderingContext2D,
  timescale: TimeScale,
  size: Size2D,
) {
  const selection = trace.selection.selection;

  if (selection.kind !== 'area') {
    return;
  }

  let selected = false;
  if (node.isSummary) {
    // Summary tracks cannot themselves be area-selected. So, as a visual aid,
    // if this track is a summary track and some of its children are in the
    // area selection, highlight this track as if it were in the area
    // selection too.
    selected = selection.trackUris.some((uri) => node.getTrackByUri(uri));
  } else if (node.uri !== undefined) {
    selected = selection.trackUris.includes(node.uri);
  }

  if (selected) {
    const startPx = timescale.timeToPx(selection.start);
    const endPx = timescale.timeToPx(selection.end);

    const clampedStartPx = Math.max(0, startPx);
    const clampedEndPx = Math.min(size.width, endPx);
    const clampedWidth = clampedEndPx - clampedStartPx;

    if (clampedWidth > 0) {
      ctx.globalAlpha = 0.3;
      ctx.fillStyle = COLOR_ACCENT;
      ctx.fillRect(clampedStartPx, 0, clampedWidth, size.height);
      ctx.globalAlpha = 1.0;
    }
  }
}

function updateAndRenderTrackPerfStats(
  node: TrackNode,
  ctx: CanvasRenderingContext2D,
  size: Size2D,
  renderTime: number,
  trackPerfStats: WeakMap<TrackNode, PerfStats>,
) {
  let renderStats = trackPerfStats.get(node);
  if (renderStats === undefined) {
    renderStats = new PerfStats();
    trackPerfStats.set(node, renderStats);
  }
  renderStats.addValue(renderTime);

  ctx.strokeStyle = 'rgba(69, 187, 73, 0.5)';
  const lineWidth = 1;
  ctx.lineWidth = lineWidth;
  ctx.strokeRect(
    lineWidth / 2,
    lineWidth / 2,
    size.width - lineWidth,
    size.height - lineWidth,
  );

  const statW = 300;
  ctx.font = '10px sans-serif';
  ctx.textAlign = 'start';
  ctx.textBaseline = 'alphabetic';
  ctx.direction = 'inherit';
  ctx.fillStyle = 'hsl(97, 100%, 96%)';
  ctx.fillRect(size.width - statW, size.height - 20, statW, 20);
  ctx.fillStyle = 'hsla(122, 77%, 22%)';
  const statStr = `Track ${node.id} | ` + runningStatStr(renderStats);
  ctx.fillText(statStr, size.width - statW, size.height - 10);
}

interface TrackPopupMenuAttrs {
  readonly trace: Trace;
  readonly node: TrackNode;
  readonly descriptor?: Track;
}

// This component contains the track menu items which are displayed inside a
// popup menu on each track. They're in a component to avoid having to render
// them every single mithril cycle.
const TrackPopupMenu = {
  view({attrs}: m.Vnode<TrackPopupMenuAttrs>) {
    return [
      m(MenuItem, {
        label: 'Select track',
        icon: 'select',
        disabled: !attrs.node.uri,
        onclick: () => {
          attrs.trace.selection.selectTrack(attrs.node.uri!);
        },
        title: attrs.node.uri
          ? 'Select track'
          : 'Track has no URI and cannot be selected',
      }),
      m(
        MenuItem,
        {label: 'Track details', icon: 'info'},
        renderTrackDetailsMenu(attrs.node, attrs.descriptor),
      ),
      m(MenuDivider),
      renderExpandCollapseAllButtons(attrs.node),
      m(MenuDivider),
      m(
        MenuItem,
        {label: 'Copy to workspace', icon: 'content_copy'},
        attrs.trace.workspaces.all.map((ws) =>
          m(MenuItem, {
            label: ws.title,
            disabled: !ws.userEditable,
            onclick: () => copyToWorkspace(attrs.trace, attrs.node, ws),
          }),
        ),
        m(MenuDivider),
        m(MenuItem, {
          label: 'New workspace...',
          icon: 'add',
          onclick: () => copyToWorkspace(attrs.trace, attrs.node),
        }),
      ),
      m(
        MenuItem,
        {label: 'Copy & switch to workspace', icon: 'content_copy'},
        attrs.trace.workspaces.all.map((ws) =>
          m(MenuItem, {
            label: ws.title,
            disabled: !ws.userEditable,
            onclick: async () => {
              copyToWorkspace(attrs.trace, attrs.node, ws);
              attrs.trace.workspaces.switchWorkspace(ws);
            },
          }),
        ),
        m(MenuDivider),
        m(MenuItem, {
          label: 'New workspace...',
          icon: 'add',
          onclick: async () => {
            const ws = copyToWorkspace(attrs.trace, attrs.node);
            attrs.trace.workspaces.switchWorkspace(ws);
          },
        }),
      ),
      m(MenuDivider),
      m(MenuItem, {
        label: 'Rename',
        icon: 'edit',
        disabled: !attrs.node.workspace?.userEditable,
        onclick: async () => {
          const newName = await attrs.trace.omnibox.prompt('New name');
          if (newName) {
            attrs.node.name = newName;
          }
        },
      }),
      m(MenuItem, {
        label: 'Remove',
        icon: 'delete',
        disabled: !attrs.node.workspace?.userEditable,
        onclick: () => {
          attrs.node.remove();
        },
      }),
      ...renderTrackSettings(attrs.descriptor),
    ];
  },
};

function renderExpandCollapseAllButtons(node: TrackNode): m.Children[] {
  if (!node.hasChildren) return [];
  return [
    m(MenuItem, {
      label: 'Expand all (Shift+click)',
      icon: 'unfold_more',
      onclick: () => node.expandAll(),
    }),
    m(MenuItem, {
      label: 'Collapse all (Shift+click)',
      icon: 'unfold_less',
      onclick: () => node.collapseAll(),
    }),
  ];
}

function renderTrackSettings(descriptor?: Track): m.Children[] {
  const settings = descriptor?.renderer.settings;
  if (!settings || settings.length === 0) return [];
  return [
    m(MenuDivider),
    m(MenuTitle, {label: 'Settings'}),
    ...settings.map((setting) =>
      renderTrackSettingMenu(setting.descriptor, (v) => setting.update(v), [
        setting.value,
      ]),
    ),
  ];
}

function copyToWorkspace(trace: Trace, node: TrackNode, ws?: Workspace) {
  if (!ws) {
    ws = trace.workspaces.createEmptyWorkspace('Untitled Workspace');
  }
  const newNode = node.clone(true);
  newNode.removable = true;
  ws.addChildLast(newNode);
  return ws;
}

function renderTrackDetailsMenu(node: TrackNode, descriptor?: Track) {
  const fullPath = node.fullPath.join(' \u2023 ');
  const query = descriptor?.renderer.getDataset?.()?.query();

  return m(
    '.pf-track__track-details-popup',
    m(
      Tree,
      m(TreeNode, {left: 'Track Node ID', right: node.id}),
      m(TreeNode, {left: 'Collapsed', right: `${node.collapsed}`}),
      m(TreeNode, {left: 'URI', right: node.uri}),
      m(TreeNode, {
        left: 'Is Summary Track',
        right: `${node.isSummary}`,
      }),
      m(TreeNode, {
        left: 'SortOrder',
        right: node.sortOrder ?? '0 (undefined)',
      }),
      m(TreeNode, {left: 'Path', right: fullPath}),
      m(TreeNode, {left: 'Name', right: node.name}),
      m(TreeNode, {
        left: 'Workspace',
        right: node.workspace?.title ?? '[no workspace]',
      }),
      descriptor &&
        m(TreeNode, {
          left: 'Plugin ID',
          right: descriptor.pluginId,
        }),
      query &&
        m(TreeNode, {
          left: 'Track Query',
          right: m(
            Anchor,
            {
              onclick: () => {
                showModal({
                  title: 'Query for track',
                  content: () => m(CodeSnippet, {text: query, language: 'SQL'}),
                });
              },
            },
            'Show query',
          ),
        }),
      descriptor &&
        m(
          TreeNode,
          {left: 'Tags'},
          descriptor.tags &&
            Object.entries(descriptor.tags).map(([key, value]) => {
              return m(TreeNode, {left: key, right: value?.toString()});
            }),
        ),
    ),
  );
}
