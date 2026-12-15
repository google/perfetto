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
import {assertUnreachable} from '../../base/assert';
import {DisposableStack} from '../../base/disposable_stack';
import {toHTMLElement} from '../../base/dom_utils';
import type {Rect2D} from '../../base/geom';
import {OWNER_ATTRIBUTE} from '../../base/owner_attribute';
import {Icons} from '../../base/semantic_icons';
import {TimeScale} from '../../base/time_scale';
import {AppImpl} from '../../core/app_impl';
import {CORE_OWNER} from '../../core/ownership';
import {raf} from '../../core/raf_scheduler';
import type {TraceImpl} from '../../core/trace_impl';
import {trackMatchesFilter} from '../../core/track_manager';
import {
  setTrackShellWidth,
  TRACK_SHELL_WIDTH,
} from '../../frontend/css_constants';
import type {TrackNode} from '../../public/workspace';
import {Anchor} from '../../widgets/anchor';
import {Callout} from '../../widgets/callout';
import {HotkeyGlyphs} from '../../widgets/hotkey_glyphs';
import {ResizeHandle} from '../../widgets/resize_handle';
import {Minimap} from './minimap';
import {TabPanel} from './tab_panel';
import {TimelineHeader} from './timeline_header';
import './timeline_page.scss';
import {SHOW_HEADLESS_TRACKS, TrackTreeView} from './track_tree_view';
import {KeyboardNavigationHandler} from './wasd_navigation_handler';

const MIN_TRACK_SHELL_WIDTH = 100;
const MAX_TRACK_SHELL_WIDTH = 1000;

export const VIRTUAL_TRACK_SCROLLING_SETTING = 'virtualTrackScrolling';
export const DEFAULT_VIRTUAL_SCROLL_TRACK_THRESHOLD = 2000;

export type VirtualTrackScrollingMode = 'never' | 'auto' | 'always';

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
  private timelineBounds?: Rect2D;
  private pinnedTracksHeight: number | 'auto' = 'auto';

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

  private renderTimeline(
    trace: TraceImpl,
    virtualScrollingEnabled: boolean,
  ): m.Children {
    return m(
      '.pf-timeline-page__timeline',
      this.renderHeader(trace),
      this.renderTracks(trace, virtualScrollingEnabled),
      this.renderTrackShellResizeHandle(),
    );
  }

  private renderTrackShellResizeHandle(): m.Children {
    return m(ResizeHandle, {
      direction: 'horizontal',
      // The handle is drawn over the track rows. Label it so it isn't counted
      // as part of the track below it.
      [OWNER_ATTRIBUTE]: CORE_OWNER,
      style: {
        position: 'absolute',
        left: `${TRACK_SHELL_WIDTH}px`,
        top: '0',
        bottom: '0',
      },
      onResizeAbsolute: (positionPx: number) => {
        const clamped = Math.max(
          MIN_TRACK_SHELL_WIDTH,
          Math.min(MAX_TRACK_SHELL_WIDTH, positionPx),
        );
        setTrackShellWidth(clamped);
        raf.scheduleFullRedraw();
      },
    });
  }

  private renderMinimap(trace: TraceImpl): m.Children {
    return m(Minimap, {
      trace,
      className: 'pf-timeline-page__overview',
    });
  }

  private renderHeader(trace: TraceImpl): m.Children {
    return m(TimelineHeader, {
      trace,
      className: 'pf-timeline-page__header',
      // There are three independent canvases on this page which we could
      // use keep track of the timeline width, but we use the header one
      // because it's always rendered.
      onTimelineBoundsChange: (rect) => (this.timelineBounds = rect),
    });
  }

  private renderTracks(
    trace: TraceImpl,
    virtualScrollingEnabled: boolean,
  ): m.Children {
    // Hide tracks while the trace is loading to prevent thrashing.
    if (AppImpl.instance.isLoadingTrace) return null;

    return [
      this.renderPinnedTracks(trace, virtualScrollingEnabled),
      this.renderMainTracks(trace, virtualScrollingEnabled),
    ];
  }

  private renderPinnedTracks(
    trace: TraceImpl,
    virtualScrollingEnabled: boolean,
  ): m.Children {
    if (trace.currentWorkspace.pinnedTracks.length === 0) return null;

    return [
      m(
        '.pf-timeline-page__pinned-track-tree',
        {
          style:
            this.pinnedTracksHeight === 'auto'
              ? {maxHeight: '40%'}
              : {height: `${this.pinnedTracksHeight}px`},
        },
        m(TrackTreeView, {
          trace,
          rootNode: trace.currentWorkspace.pinnedTracksNode,
          canReorderNodes: true,
          scrollToNewTracks: true,
          virtualScrollingEnabled,
        }),
      ),
      m(ResizeHandle, {
        onResize: (deltaPx: number) => {
          if (this.pinnedTracksHeight === 'auto') {
            this.pinnedTracksHeight = toHTMLElement(
              document.querySelector('.pf-timeline-page__pinned-track-tree')!,
            ).getBoundingClientRect().height;
          }
          this.pinnedTracksHeight = this.pinnedTracksHeight + deltaPx;
          m.redraw();
        },
        ondblclick: () => {
          this.pinnedTracksHeight = 'auto';
        },
      }),
    ];
  }

  private renderMainTracks(
    trace: TraceImpl,
    virtualScrollingEnabled: boolean,
  ): m.Children {
    return m(TrackTreeView, {
      trace,
      className: 'pf-timeline-page__scrolling-track-tree',
      rootNode: trace.currentWorkspace.tracks,
      canReorderNodes: trace.currentWorkspace.userEditable,
      canRemoveNodes: trace.currentWorkspace.userEditable,
      trackFilter: (track) => trackMatchesFilter(trace, track),
      virtualScrollingEnabled,
    });
  }

  oncreate(vnode: m.VnodeDOM<TimelinePageAttrs>) {
    const {attrs, dom} = vnode;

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
        const tDelta = timescale.pxToDuration(pannedPx);
        timeline.pan(tDelta);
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

  onremove() {
    this.trash.dispose();
  }
}
