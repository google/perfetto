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

import './timeline_page.scss';
import m from 'mithril';
import {assertUnreachable} from '../../base/assert';
import {classNames} from '../../base/classnames';
import {DisposableStack} from '../../base/disposable_stack';
import {toHTMLElement} from '../../base/dom_utils';
import type {Rect2D} from '../../base/geom';
import {Icons} from '../../base/semantic_icons';
import {Time, type time, TimeSpan, formatDate} from '../../base/time';
import {TimeScale} from '../../base/time_scale';
import {getOrCreate} from '../../base/utils';
import {randomColor} from '../../components/colorizer';
import {formatDuration} from '../../components/time_utils';
import {AppImpl} from '../../core/app_impl';
import {featureFlags} from '../../core/feature_flags';
import {CORE_OWNER} from '../../core/ownership';
import {PerfStats, runningStatStr} from '../../core/perf_stats';
import {raf} from '../../core/raf_scheduler';
import type {TraceImpl} from '../../core/trace_impl';
import {trackMatchesFilter} from '../../core/track_manager';
import {
  COLOR_ACCENT,
  COLOR_BACKGROUND,
  COLOR_BACKGROUND_SECONDARY,
  COLOR_BORDER,
  COLOR_BORDER_SECONDARY,
  COLOR_NEUTRAL,
  COLOR_TEXT,
  COLOR_TEXT_MUTED,
  COLOR_TIMELINE_OVERLAY,
  FONT_COMPACT,
  setTrackShellWidth,
  TRACK_SHELL_WIDTH,
} from '../../frontend/css_constants';
import type {CanvasColors} from '../../public/canvas_colors';
import {TimestampFormat} from '../../public/timeline';
import type {TrackBounds} from '../../public/track';
import type {TrackNode} from '../../public/workspace';
import {Anchor} from '../../widgets/anchor';
import {Button, ButtonVariant} from '../../widgets/button';
import {Callout} from '../../widgets/callout';
import {Chip} from '../../widgets/chip';
import {Intent} from '../../widgets/common';
import {EmptyState} from '../../widgets/empty_state';
import {HotkeyGlyphs} from '../../widgets/hotkey_glyphs';
import {Stack} from '../../widgets/stack';
import {Minimap} from './minimap';
import {SearchOverviewTrack} from './search_overview_track';
import {TabPanel} from './tab_panel';
import {TimelineToolbar} from './timeline_toolbar';
import {
  getTrackMinHeightPx,
  isTrackHighlighted,
  isTrackSelected,
  mapTrackNodes,
  moveTrackNode,
  renderTrackButtons,
  renderTrackCanvas,
  type TrackEntry,
} from './track_view';
import {Timeline} from './views/timeline';
import {
  TimelineController,
  type TimelinePane,
} from './views/timeline_controller';
import {
  createNotesStrip,
  createTickmarkStrip,
  createTimeAxisStrip,
  createTimeSelectionStrip,
  TimelineHeader,
  type TimelineHeaderHighlight,
  type TimelineNote,
  type TimelineTheme,
} from './views/timeline_header';
import {TrackCrashButton} from './views/track_crash_button';
import {TrackSearchController} from './views/track_search_box';
import {TrackShell} from './views/track_shell';
import {
  TrackTree,
  type TrackTreeItem,
  type TrackTreeRowProps,
  type TrackTreeRowState,
} from './views/track_tree';
import {KeyboardNavigationHandler} from './wasd_navigation_handler';

const MIN_TRACK_SHELL_WIDTH = 100;
const MAX_TRACK_SHELL_WIDTH = 1000;

export const VIRTUAL_TRACK_SCROLLING_SETTING = 'virtualTrackScrolling';
export const DEFAULT_VIRTUAL_SCROLL_TRACK_THRESHOLD = 2000;

export type VirtualTrackScrollingMode = 'never' | 'auto' | 'always';

const WEBGL_RENDERING = featureFlags.register({
  id: 'webglRendering',
  name: 'WebGL rendering',
  description: `Use WebGL for rendering track rectangles. Falls back to
    Canvas 2D when disabled or unavailable.`,
  defaultValue: true,
});

export const SHOW_HEADLESS_TRACKS = featureFlags.register({
  id: 'showHeadlessTracks',
  name: 'Show headless tracks',
  description:
    'Show tracks marked as headless, which are normally hidden and used purely for organization. Debugging only.',
  defaultValue: false,
});

// Keep one SearchOverviewTrack per trace across page switches.
const searchOverviewByTrace = new WeakMap<TraceImpl, SearchOverviewTrack>();

interface PanePerfState {
  start: number;
  tracksOnCanvas: number;
  totalTracks: number;
  lastTracksOnCanvas: number;
  readonly renderStats: PerfStats;
}

function createPanePerfState(): PanePerfState {
  return {
    start: 0,
    tracksOnCanvas: 0,
    totalTracks: 0,
    lastTracksOnCanvas: 0,
    renderStats: new PerfStats(10),
  };
}

function readCanvasColors(): CanvasColors {
  return {
    COLOR_BORDER,
    COLOR_BORDER_SECONDARY,
    COLOR_BACKGROUND_SECONDARY,
    COLOR_ACCENT,
    COLOR_BACKGROUND,
    COLOR_NEUTRAL,
    COLOR_TEXT,
    COLOR_TEXT_MUTED,
    COLOR_TIMELINE_OVERLAY,
  };
}

function readTheme(): TimelineTheme {
  return {
    border: COLOR_BORDER,
    borderSecondary: COLOR_BORDER_SECONDARY,
    background: COLOR_BACKGROUND,
    text: COLOR_TEXT,
    textMuted: COLOR_TEXT_MUTED,
    accent: COLOR_ACCENT,
    fontCompact: FONT_COMPACT,
  };
}

function formatTraceStart(trace: TraceImpl): string {
  const {start, tzOffMin, unixOffset} = trace.traceInfo;
  const {timestampFormat: fmt, customTimezoneOffset} = trace.timeline;
  const wallClock = (tzOffsetMins: number) =>
    formatDate(Time.toDate(start, unixOffset), {
      printTimezone: false,
      tzOffsetMins,
    });

  switch (fmt) {
    case TimestampFormat.Timecode:
      return Time.toTimecode(start).toString(' ');
    case TimestampFormat.UTC:
      return wallClock(0);
    case TimestampFormat.CustomTimezone:
      return wallClock(customTimezoneOffset);
    case TimestampFormat.TraceTz:
      return wallClock(tzOffMin);
    case TimestampFormat.Seconds:
      return Time.formatSeconds(start);
    case TimestampFormat.Milliseconds:
      return Time.formatMilliseconds(start);
    case TimestampFormat.Microseconds:
      return Time.formatMicroseconds(start);
    case TimestampFormat.TraceNs:
      return start.toString();
    case TimestampFormat.TraceNsLocale:
      return start.toLocaleString();
    default:
      assertUnreachable(fmt);
  }
}

function formatTraceTick(
  trace: TraceImpl,
  t: time,
): string | readonly [string, string] {
  const domainTime = trace.timeline.toDomainTime(t);
  const fmt = trace.timeline.timestampFormat;
  switch (fmt) {
    case TimestampFormat.UTC:
    case TimestampFormat.CustomTimezone:
    case TimestampFormat.TraceTz:
    case TimestampFormat.Timecode: {
      const tc = Time.toTimecode(domainTime);
      return [tc.dhhmmss, tc.subsec('\u2009')];
    }
    case TimestampFormat.TraceNs:
      return domainTime.toString();
    case TimestampFormat.TraceNsLocale:
      return domainTime.toLocaleString();
    case TimestampFormat.Seconds:
      return Time.formatSeconds(domainTime);
    case TimestampFormat.Milliseconds:
      return Time.formatMilliseconds(domainTime);
    case TimestampFormat.Microseconds:
      return Time.formatMicroseconds(domainTime);
    default:
      assertUnreachable(fmt);
  }
}

function formatTraceHover(trace: TraceImpl, t: time): string {
  const domainTime = trace.timeline.toDomainTime(t);
  const fmt = trace.timeline.timestampFormat;
  switch (fmt) {
    case TimestampFormat.UTC:
    case TimestampFormat.CustomTimezone:
    case TimestampFormat.TraceTz:
    case TimestampFormat.Timecode:
      return Time.toTimecode(domainTime).toString('\u2009');
    case TimestampFormat.TraceNs:
      return domainTime.toString();
    case TimestampFormat.TraceNsLocale:
      return domainTime.toLocaleString();
    case TimestampFormat.Seconds:
      return Time.formatSeconds(domainTime);
    case TimestampFormat.Milliseconds:
      return Time.formatMilliseconds(domainTime);
    case TimestampFormat.Microseconds:
      return Time.formatMicroseconds(domainTime);
    default:
      assertUnreachable(fmt);
  }
}

function getHeaderHighlight(
  trace: TraceImpl,
): TimelineHeaderHighlight | undefined {
  const selection = trace.selection.selection;
  if (selection.kind === 'area') {
    return {kind: 'span', start: selection.start, end: selection.end};
  }
  if (selection.kind === 'track_event' && selection.dur !== undefined) {
    if (selection.dur === 0n) {
      return {kind: 'instant', timestamp: selection.ts};
    }
    return {
      kind: 'span',
      start: selection.ts,
      end: Time.add(selection.ts, selection.dur),
    };
  }
  if (selection.kind === 'note') {
    const note = trace.notes.notes.get(selection.id);
    if (note?.noteType === 'SPAN') {
      return {kind: 'span', start: note.start, end: note.end};
    }
  }
  return undefined;
}

function* iterTraceNotes(trace: TraceImpl): Iterable<TimelineNote> {
  for (const note of trace.notes.notes.values()) {
    if (note.noteType === 'SPAN') {
      yield {
        id: note.id,
        kind: 'span',
        start: note.start,
        end: note.end,
        color: note.color,
        text: note.text,
      };
    } else {
      yield {
        id: note.id,
        kind: 'point',
        timestamp: note.timestamp,
        color: note.color,
        text: note.text,
      };
    }
  }
}

interface TimelinePageAttrs {
  readonly trace: TraceImpl;
  readonly showMinimap: boolean;
  readonly virtualScrollingMode: VirtualTrackScrollingMode;
  readonly virtualScrollingThreshold: number;
  readonly virtualScrollCalloutDismissed: boolean;
  readonly onDismissVirtualScrollCallout: () => void;
}

// Counts the number of tracks currently rendered in a track tree (excluding
// collapsed subtrees and filtered-out tracks), stopping once `limit` is
// reached.
function countVisibleTracksUpTo(
  rootNode: TrackNode,
  limit: number,
  trackFilter: ((track: TrackNode) => boolean) | undefined,
  showHeadless: boolean,
): number {
  let count = 0;

  function filterMatches(node: TrackNode): boolean {
    if (!trackFilter) return true;
    if (trackFilter(node)) return true;
    return node.children.some(filterMatches);
  }

  function visit(node: TrackNode): void {
    if (count >= limit) return;
    if (!filterMatches(node)) return;

    if (node.headless && !showHeadless) {
      for (const child of node.children) {
        visit(child);
        if (count >= limit) return;
      }
      return;
    }

    count++;
    if (count >= limit) return;

    if (node.expanded && node.hasChildren) {
      for (const child of node.children) {
        visit(child);
        if (count >= limit) return;
      }
    }
  }

  for (const child of rootNode.children) {
    visit(child);
    if (count >= limit) break;
  }

  return count;
}

export class TimelinePage implements m.ClassComponent<TimelinePageAttrs> {
  private readonly trash = new DisposableStack();
  private readonly controller = new TimelineController();
  private readonly search = new TrackSearchController();
  private dom?: Element;
  private timelineBounds?: Rect2D;
  private perfStatsEnabled = false;
  private readonly trackPerfStats = new WeakMap<TrackNode, PerfStats>();
  private readonly pinnedPerf = createPanePerfState();
  private readonly mainPerf = createPanePerfState();

  view({attrs}: m.CVnode<TimelinePageAttrs>) {
    const {
      trace,
      virtualScrollingMode,
      virtualScrollingThreshold,
      virtualScrollCalloutDismissed,
      onDismissVirtualScrollCallout,
    } = attrs;
    const virtualScrollingEnabled = this.isVirtualScrollingEnabled(
      trace,
      virtualScrollingMode,
      virtualScrollingThreshold,
    );
    const showVirtualScrollCallout =
      virtualScrollingMode === 'auto' &&
      virtualScrollingEnabled &&
      !virtualScrollCalloutDismissed;

    return m(
      '.pf-timeline-page',
      m(
        TabPanel,
        {trace},
        showVirtualScrollCallout &&
          this.renderVirtualScrollCallout(onDismissVirtualScrollCallout),
        attrs.showMinimap && this.renderMinimap(trace),
        this.renderTimeline(trace, virtualScrollingEnabled),
      ),
    );
  }

  private isVirtualScrollingEnabled(
    trace: TraceImpl,
    mode: VirtualTrackScrollingMode,
    threshold: number,
  ): boolean {
    switch (mode) {
      case 'never':
        return false;
      case 'always':
        return true;
      case 'auto': {
        if (AppImpl.instance.isLoadingTrace) return false;
        const showHeadless = SHOW_HEADLESS_TRACKS.get();
        const filtersApplied = trace.tracks.filters.areFiltersSet();
        const trackFilter = filtersApplied
          ? (track: TrackNode) => trackMatchesFilter(trace, track)
          : undefined;
        const limit = threshold + 1;
        let count = countVisibleTracksUpTo(
          trace.currentWorkspace.pinnedTracksNode,
          limit,
          undefined,
          showHeadless,
        );
        if (count > threshold) return true;
        count += countVisibleTracksUpTo(
          trace.currentWorkspace.tracks,
          limit - count,
          trackFilter,
          showHeadless,
        );
        return count > threshold;
      }
      default:
        assertUnreachable(mode);
    }
  }

  private renderVirtualScrollCallout(onDismiss: () => void): m.Children {
    return m(
      Callout,
      {
        className: 'pf-timeline-page__virtual-scroll-callout',
        icon: Icons.Info,
        dismissible: true,
        onDismiss,
      },
      'This page has been optimized for a large number of tracks. ' +
        'Some browser features (like Find on Page) may not work as expected. ' +
        'Use ',
      m(HotkeyGlyphs, {hotkey: 'Mod+P'}),
      ' to search for tracks. ',
      m(
        Anchor,
        {
          href: `#!/settings/${encodeURIComponent(VIRTUAL_TRACK_SCROLLING_SETTING)}`,
        },
        'Configure in settings',
      ),
    );
  }

  private renderMinimap(trace: TraceImpl): m.Children {
    return m(Minimap, {
      trace,
      className: 'pf-timeline-page__overview',
    });
  }

  private renderTimeline(
    trace: TraceImpl,
    virtualScrollingEnabled: boolean,
  ): m.Children {
    const {start, end} = trace.traceInfo;
    const bounds = new TimeSpan(start, end);
    const timeAxisOrigin = trace.timeline.getTimeAxisOrigin();
    const isLoading = AppImpl.instance.isLoadingTrace;
    const showHeadlessTracks = SHOW_HEADLESS_TRACKS.get();
    const minTrackHeightPx = getTrackMinHeightPx();
    const workspace = trace.currentWorkspace;
    const filtersApplied = false;
    const virtualization = virtualScrollingEnabled ? 'full' : 'lite';
    const enableWebGL = WEBGL_RENDERING.get();

    const pinned = isLoading
      ? {tracks: [], entriesById: new Map<string, TrackEntry>()}
      : mapTrackNodes(trace, workspace.pinnedTracksNode, {
          showHeadlessTracks,
          minTrackHeightPx,
          scrollToNewTracks: true,
          filtersApplied: false,
        });

    const main = isLoading
      ? {tracks: [], entriesById: new Map<string, TrackEntry>()}
      : mapTrackNodes(trace, workspace.tracks, {
          showHeadlessTracks,
          minTrackHeightPx,
          scrollToNewTracks: false,
          trackFilter: (track) => trackMatchesFilter(trace, track),
          filtersApplied,
        });

    const getEntry = (pane: TimelinePane, id: string) =>
      (pane === 'pinned' ? pinned.entriesById : main.entriesById).get(id);
    const getPerf = (pane: TimelinePane) =>
      pane === 'pinned' ? this.pinnedPerf : this.mainPerf;

    const getNotes = () => iterTraceNotes(trace);
    const getSelectedNoteId = () => {
      const sel = trace.selection.selection;
      return sel.kind === 'note' ? sel.id : undefined;
    };

    this.controller.update({
      bounds,
      getVisibleWindow: () => trace.timeline.visibleWindow,
      timeAxisOrigin,
      theme: readTheme(),
      disableCanvasRedrawOnMithrilUpdates: true,
      getAreaSelection: () => {
        const sel = trace.selection.selection;
        return sel.kind === 'area'
          ? {start: sel.start, end: sel.end}
          : undefined;
      },
      getSelectedSpan: () => trace.timeline.selectedSpan,
      onSelectedSpanChange: (span) => {
        trace.timeline.selectedSpan = span;
      },
      getHoverCursorTimestamp: () => trace.timeline.hoverCursorTimestamp,
      getHoveredNoteTimestamp: () => trace.timeline.hoveredNoteTimestamp,
      onHoveredNoteTimestampChange: (ts) => {
        trace.timeline.hoveredNoteTimestamp = ts;
      },
      getNotes,
      getSelectedNoteId,
      onPan: (delta) => trace.timeline.pan(delta),
      onZoom: (ratio, center) => trace.timeline.zoom(ratio, center),
      onSelectArea: ({start: s, end: e, pane, trackIds}) => {
        if (pane === 'header') {
          trace.selection.selectArea({start: s, end: e, trackUris: []});
          return;
        }
        const trackUris: string[] = [];
        for (const id of trackIds) {
          const node = getEntry(pane, id)?.node;
          if (!node) continue;
          if (node.isSummary && node.collapsed) {
            for (const child of node.flatTracks) {
              if (child.uri !== undefined) trackUris.push(child.uri);
            }
          } else if (node.uri !== undefined) {
            trackUris.push(node.uri);
          }
        }
        trace.selection.selectArea({start: s, end: e, trackUris});
      },
      onResizeArea: (s, e) => {
        const sel = trace.selection.selection;
        if (sel.kind === 'area') {
          trace.selection.selectArea({...sel, start: s, end: e});
        }
      },
      onClearSelection: () => trace.selection.clearSelection(),
      getSnapPoint: (pane, item, targetTime, thresholdPx, timescale) => {
        const renderer = getEntry(pane, item.id)?.renderer;
        return renderer?.track.getSnapPoint?.(
          targetTime,
          thresholdPx,
          timescale,
        );
      },
      onScheduleCanvasRedraw: () => trace.raf.scheduleCanvasRedraw(),
      onTimelineBoundsChange: (rect) => {
        this.timelineBounds = rect;
      },
    });

    this.search.update({
      panes: [
        {pane: 'pinned', tracks: pinned.tracks},
        {pane: 'main', tracks: main.tracks},
      ],
      showHeadless: showHeadlessTracks,
      matchesQuery: (pane, item, needle) => {
        const node = getEntry(pane, item.id)?.node;
        if (!node) return false;
        if (node.name.toLowerCase().includes(needle)) return true;
        return (
          node.subtitle !== undefined &&
          node.subtitle.toLowerCase().includes(needle)
        );
      },
      onExpand: (pane, item) => {
        getEntry(pane, item.id)?.node.expand();
      },
      getRootElement: () => this.dom,
    });

    const requestedScrollToTrackId = trace.tracks.scrollToTrackNodeId;
    const effectiveScrollToTrackId =
      requestedScrollToTrackId ?? this.search.scrollToTrackId;
    const handleScrolledToTrack = (id: string) => {
      if (trace.tracks.scrollToTrackNodeId === id) {
        trace.tracks.scrollToTrackNodeId = undefined;
      }
      this.search.onScrolledToTrack(id);
    };

    const searchOverview = getOrCreate(
      searchOverviewByTrace,
      trace,
      () => new SearchOverviewTrack(trace),
    );

    const renderPane = (
      pane: TimelinePane,
      tracks: ReadonlyArray<TrackTreeItem>,
      opts: {
        readonly className?: string;
        readonly reorderable: boolean;
        readonly canRemoveNodes: boolean;
        readonly scrollToNewTracks: boolean;
        readonly emptyState?: m.Children;
      },
    ) =>
      m(TrackTree, {
        ...this.controller.paneBindings(pane, {
          onBeforeRenderTracks: () => {
            const perf = getPerf(pane);
            perf.start = performance.now();
            perf.tracksOnCanvas = 0;
          },
          onRenderTrack: ({ctx, renderer, size, visibleWindow, track}) => {
            const entry = getEntry(pane, track.id);
            if (!entry) return;
            if (entry.node.isSummary && entry.node.expanded) return;
            if (entry.renderer?.getError()) return;

            renderTrackCanvas(
              trace,
              entry.node,
              entry.renderer,
              ctx,
              size,
              visibleWindow,
              this.perfStatsEnabled,
              this.trackPerfStats,
              readCanvasColors(),
              renderer,
            );
            getPerf(pane).tracksOnCanvas++;
          },
          onRenderOverlay: ({ctx, timescale, size, tracks: layoutTracks}) => {
            const trackBounds: TrackBounds[] = [];
            for (const item of layoutTracks) {
              const entry = getEntry(pane, item.track.id);
              if (entry) {
                trackBounds.push({
                  node: entry.node,
                  verticalBounds: item.verticalBounds,
                });
              }
            }
            const rootNode =
              pane === 'pinned' ? workspace.pinnedTracksNode : workspace.tracks;
            const colors = readCanvasColors();
            for (const overlay of trace.tracks.overlays) {
              overlay.render(
                ctx,
                timescale,
                size,
                trackBounds,
                colors,
                rootNode,
              );
            }

            if (this.perfStatsEnabled) {
              const perf = getPerf(pane);
              perf.renderStats.addValue(performance.now() - perf.start);
              perf.totalTracks = trackBounds.length;
              perf.lastTracksOnCanvas = perf.tracksOnCanvas;
            }
          },
        }),
        tracks,
        className: opts.className,
        minTrackHeightPx,
        shellWidthPx: TRACK_SHELL_WIDTH,
        reorderable: opts.reorderable,
        scrollToNewTracks: opts.scrollToNewTracks,
        scrollToTrackId: effectiveScrollToTrackId,
        onScrolledToTrack: handleScrolledToTrack,
        highlightedTrackId: this.search.activeMatchId,
        showHeadless: showHeadlessTracks,
        virtualization,
        enableWebGL,
        emptyState: opts.emptyState,
        getRowProps: (item): TrackTreeRowProps | undefined => {
          const entry = getEntry(pane, item.id);
          if (!entry) return undefined;
          const {node, descriptor, renderer} = entry;
          return {
            summary: node.isSummary,
            error: renderer?.getError() !== undefined,
            pluginId: renderer?.desc.pluginId,
            feature: renderer?.desc.feature,
            hasTooltip: descriptor?.renderer.renderTooltip !== undefined,
          };
        },
        renderShell: (item, state: TrackTreeRowState) => {
          const entry = getEntry(pane, item.id);
          if (!entry) return null;
          const {node, descriptor, renderer} = entry;
          const collapsible = !filtersApplied && node.hasChildren;
          const subtitleInContent = node.isSummary && !state.collapsed;
          const error = renderer?.getError();
          return m(
            TrackShell,
            {
              ...state.shellAttrs,
              onclick: collapsible ? state.shellAttrs.onclick : undefined,
              clickable: collapsible,
              highlight: isTrackHighlighted(trace, node),
              selected: isTrackSelected(trace, node),
              leading: collapsible
                ? m(Button, {
                    className: 'pf-track__collapse-button',
                    compact: true,
                    icon: state.collapsed ? Icons.ExpandDown : Icons.ExpandUp,
                  })
                : undefined,
              subtitle: subtitleInContent ? undefined : node.subtitle,
              trailing: [
                renderTrackButtons(
                  trace,
                  node,
                  renderer,
                  descriptor,
                  opts.canRemoveNodes,
                ),
                error &&
                  m(TrackCrashButton, {
                    error,
                    pluginId: renderer?.desc.pluginId,
                  }),
              ],
            },
            m('.pf-track__title', node.name),
            node.chips &&
              node.chips.length > 0 &&
              m(
                Stack,
                {
                  className: 'pf-track__chips',
                  spacing: 'small',
                  orientation: 'horizontal',
                },
                node.chips.map((chip) =>
                  m(Chip, {label: chip, compact: true, rounded: true}),
                ),
              ),
          );
        },
        renderContent: (item, state: TrackTreeRowState) => {
          const entry = getEntry(pane, item.id);
          if (!entry) return null;
          const {node} = entry;
          if (
            node.isSummary &&
            !state.collapsed &&
            node.subtitle !== undefined &&
            node.subtitle !== ''
          ) {
            return m(
              '.pf-track__subtitle',
              {title: node.subtitle},
              node.subtitle,
            );
          }
          return null;
        },
        renderTooltip: (item) =>
          getEntry(pane, item.id)?.descriptor?.renderer.renderTooltip?.(),
        onShellClick: (item, _state, e) => {
          const node = getEntry(pane, item.id)?.node;
          if (!node || !node.hasChildren) return;
          if (e.shiftKey) {
            node.collapsed ? node.expandAll() : node.collapseAll();
          } else {
            node.toggleCollapsed();
          }
        },
        onMove: (draggedId, targetItem, position) => {
          const targetNode = getEntry(pane, targetItem.id)?.node;
          if (targetNode) {
            moveTrackNode(draggedId, targetNode, position);
          }
        },
        onContentMouseMove: (item, pos, contentBounds) => {
          getEntry(pane, item.id)?.renderer?.track.onMouseMove?.({
            ...pos,
            timescale: this.controller.makeTimescale(contentBounds),
          });
          raf.scheduleCanvasRedraw();
        },
        onContentMouseOut: (item) => {
          getEntry(pane, item.id)?.renderer?.track.onMouseOut?.();
          raf.scheduleCanvasRedraw();
        },
        onContentClick: (item, pos, contentBounds) => {
          raf.scheduleCanvasRedraw();
          return (
            getEntry(pane, item.id)?.renderer?.track.onMouseClick?.({
              ...pos,
              timescale: this.controller.makeTimescale(contentBounds),
            }) ?? false
          );
        },
        onContentDoubleClick: (item, pos, contentBounds) => {
          raf.scheduleCanvasRedraw();
          return (
            getEntry(pane, item.id)?.renderer?.track.onMouseDoubleClick?.({
              ...pos,
              timescale: this.controller.makeTimescale(contentBounds),
            }) ?? false
          );
        },
      });

    const header = m(TimelineHeader, {
      ...this.controller.headerBindings(),
      className: 'pf-timeline-page__header',
      shellWidthPx: TRACK_SHELL_WIDTH,
      strips: [
        createTimeAxisStrip({
          timeAxisOrigin,
          startLabel: formatTraceStart(trace),
          durationLabel: formatDuration(trace, Time.diff(end, start)),
          formatTickTimestamp: (t) => formatTraceTick(trace, t),
        }),
        createTimeSelectionStrip({
          timeAxisOrigin,
          getSelectedSpan: this.controller.getSelectedSpan,
          getHeaderHighlight: () => getHeaderHighlight(trace),
          getHoverCursorTimestamp: () => trace.timeline.hoverCursorTimestamp,
          formatHoverTimestamp: (t) => formatTraceHover(trace, t),
          formatDuration: (d) => formatDuration(trace, d),
        }),
        createNotesStrip({
          timeAxisOrigin,
          state: this.controller.notesStripState,
          getNotes,
          getSelectedNoteId,
          toolbar: m(TimelineToolbar, {trace}),
          onScheduleCanvasRedraw: this.controller.scheduleRedraw,
          onHoveredNoteTimestampChange: this.controller.setHoveredNoteTimestamp,
          onSelectNote: (id) => trace.selection.selectNote({id}),
          onAddNote: (timestamp) => {
            const color = randomColor();
            const id = trace.notes.addNote({timestamp, color});
            trace.selection.selectNote({id});
          },
        }),
        createTickmarkStrip({
          timeAxisOrigin,
          onRenderTickmarks: (ctx, size) => searchOverview.render(ctx, size),
        }),
      ],
    });

    const emptyState = isLoading
      ? null
      : this.renderEmptyState(trace, filtersApplied);

    return m(
      Timeline,
      {
        className: 'pf-timeline-page__timeline',
        pinnedClassName: 'pf-timeline-page__pinned-track-tree',
        shellWidthPx: TRACK_SHELL_WIDTH,
        minShellWidthPx: MIN_TRACK_SHELL_WIDTH,
        maxShellWidthPx: MAX_TRACK_SHELL_WIDTH,
        resizeHandleOwner: CORE_OWNER,
        onShellWidthChange: (widthPx) => {
          setTrackShellWidth(widthPx);
          raf.scheduleFullRedraw();
        },
        hotkeys: this.search.hotkeys(),
        header,
        overlay: this.search.renderOverlay(),
        pinned:
          pinned.tracks.length > 0
            ? renderPane('pinned', pinned.tracks, {
                reorderable: true,
                canRemoveNodes: false,
                scrollToNewTracks: true,
              })
            : undefined,
      },
      renderPane('main', main.tracks, {
        className: classNames(
          'pf-timeline__scrolling',
          'pf-timeline-page__scrolling-track-tree',
        ),
        reorderable: workspace.userEditable,
        canRemoveNodes: workspace.userEditable,
        scrollToNewTracks: false,
        emptyState,
      }),
    );
  }

  private renderEmptyState(
    trace: TraceImpl,
    filtersApplied: boolean,
  ): m.Children {
    const className = 'pf-timeline-page__scrolling-track-tree';
    if (filtersApplied) {
      return m(
        EmptyState,
        {
          className,
          title: 'No tracks match track filter',
        },
        m(Button, {
          intent: Intent.Primary,
          variant: ButtonVariant.Filled,
          label: 'Clear track filter',
          icon: Icons.FilterOff,
          onclick: () => trace.tracks.filters.clearAll(),
        }),
      );
    }
    const {start, end} = trace.traceInfo;
    return m(EmptyState, {
      className,
      icon: 'inbox',
      title: end <= start ? 'Trace has no timeline data' : 'Empty workspace',
    });
  }

  oncreate({attrs, dom}: m.VnodeDOM<TimelinePageAttrs>) {
    this.dom = dom;
    this.controller.syncInteractions(dom);
    this.trash.use(this.controller);
    this.trash.use(
      attrs.trace.raf.addCanvasRedrawCallback(this.controller.redrawCanvas),
    );
    this.trash.use(
      attrs.trace.perfDebugging.addContainer({
        setPerfStatsEnabled: (enable: boolean) => {
          this.perfStatsEnabled = enable;
        },
        renderPerfStats: () => {
          const total = this.pinnedPerf.totalTracks + this.mainPerf.totalTracks;
          const onCanvas =
            this.pinnedPerf.lastTracksOnCanvas +
            this.mainPerf.lastTracksOnCanvas;
          return [
            m('', `${total} tracks, ${onCanvas} on canvas.`),
            m('', runningStatStr(this.mainPerf.renderStats)),
          ];
        },
      }),
    );

    // Handles WASD keybindings to pan & zoom
    const panZoomHandler = new KeyboardNavigationHandler({
      element: toHTMLElement(dom),
      onPanned: (pannedPx: number) => {
        if (!this.timelineBounds || this.timelineBounds.width <= 0) return;
        const timeline = attrs.trace.timeline;
        const timescale = new TimeScale(
          timeline.visibleWindow,
          this.timelineBounds,
        );
        timeline.pan(timescale.pxToDuration(pannedPx));
        raf.scheduleCanvasRedraw();
      },
      onZoomed: (zoomedPositionPx: number, zoomRatio: number) => {
        if (!this.timelineBounds || this.timelineBounds.width <= 0) return;
        const timeline = attrs.trace.timeline;
        const zoomPx = zoomedPositionPx - this.timelineBounds.left;
        const centerPoint = zoomPx / this.timelineBounds.width;
        timeline.zoom(1 - zoomRatio, centerPoint);
        raf.scheduleCanvasRedraw();
      },
    });
    this.trash.use(panZoomHandler);
  }

  onupdate({dom}: m.VnodeDOM<TimelinePageAttrs>) {
    this.dom = dom;
    this.controller.syncInteractions(dom);
  }

  onremove() {
    this.trash.dispose();
  }
}
