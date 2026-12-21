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

import './track_search_box.scss';
import m from 'mithril';
import {classNames} from '../../../base/classnames';
import {Icons} from '../../../base/semantic_icons';
import {Button} from '../../../widgets/button';
import type {HotkeyConfig} from '../../../widgets/hotkey_context';
import {TextInput} from '../../../widgets/text_input';
import type {TimelinePane} from './timeline_controller';
import type {TrackTreeItem} from './track_tree';

export interface TrackSearchBoxAttrs {
  readonly className?: string;
  readonly query: string;
  readonly placeholder?: string;
  readonly matchCount: number;
  readonly activeIndex: number;
  // Change this value to re-focus and select the input (e.g. when pressing
  // Mod+F while the search box is already open).
  readonly focusNonce?: number;
  readonly onQueryChange: (query: string) => void;
  readonly onPrev: () => void;
  readonly onNext: () => void;
  readonly onClose: () => void;
}

function focusAndSelect(dom: Element): void {
  const input = dom.querySelector('input');
  if (input instanceof HTMLInputElement) {
    input.focus();
    input.select();
  }
}

export class TrackSearchBox implements m.ClassComponent<TrackSearchBoxAttrs> {
  private lastFocusNonce?: number;

  view({attrs}: m.CVnode<TrackSearchBoxAttrs>): m.Children {
    const {
      className,
      query,
      placeholder = 'Find track...',
      matchCount,
      activeIndex,
      onQueryChange,
      onPrev,
      onNext,
      onClose,
    } = attrs;
    const hasQuery = query.trim() !== '';
    const countLabel = !hasQuery
      ? ''
      : matchCount === 0
        ? 'No matches'
        : `${activeIndex + 1} of ${matchCount}`;

    return m(
      '.pf-track-search-box',
      {className: classNames(className)},
      hasQuery && m('.pf-track-search-box__count', countLabel),
      m(TextInput, {
        className: 'pf-track-search-box__input',
        leftIcon: Icons.Search,
        placeholder,
        autofocus: true,
        value: query,
        onInput: onQueryChange,
        onkeydown: (e: KeyboardEvent) => {
          if (e.key === 'Enter') {
            e.preventDefault();
            if (e.shiftKey) {
              onPrev();
            } else {
              onNext();
            }
          } else if (e.key === 'Escape') {
            e.preventDefault();
            e.stopPropagation();
            onClose();
          }
        },
      }),
      m(Button, {
        icon: Icons.ExpandUp,
        disabled: matchCount === 0,
        title: 'Previous match (Shift+Enter)',
        onclick: onPrev,
      }),
      m(Button, {
        icon: Icons.ExpandDown,
        disabled: matchCount === 0,
        title: 'Next match (Enter)',
        onclick: onNext,
      }),
      m(Button, {
        icon: Icons.Close,
        title: 'Close (Escape)',
        onclick: onClose,
      }),
    );
  }

  oncreate({attrs, dom}: m.VnodeDOM<TrackSearchBoxAttrs>): void {
    this.lastFocusNonce = attrs.focusNonce;
    focusAndSelect(dom);
  }

  onupdate({attrs, dom}: m.VnodeDOM<TrackSearchBoxAttrs>): void {
    if (attrs.focusNonce !== this.lastFocusNonce) {
      this.lastFocusNonce = attrs.focusNonce;
      focusAndSelect(dom);
    }
  }
}

export interface TrackSearchPane {
  readonly pane: TimelinePane;
  readonly tracks: ReadonlyArray<TrackTreeItem>;
}

export interface TrackSearchControllerOptions {
  readonly panes: ReadonlyArray<TrackSearchPane>;
  readonly showHeadless?: boolean;
  // Custom lowercase-needle matcher. Defaults to matching `item.liteLabel`.
  readonly matchesQuery?: (
    pane: TimelinePane,
    item: TrackTreeItem,
    needle: string,
  ) => boolean;
  // Called for each collapsed ancestor of a jumped-to match.
  readonly onExpand?: (pane: TimelinePane, item: TrackTreeItem) => void;
  // Returns the root element whose `.pf-hotkey-context` receives focus on close.
  readonly getRootElement?: () => Element | undefined;
}

interface TrackSearchMatch {
  readonly id: string;
  readonly pane: TimelinePane;
  readonly collapsedAncestors: ReadonlyArray<TrackTreeItem>;
}

function defaultMatchesQuery(
  _pane: TimelinePane,
  item: TrackTreeItem,
  needle: string,
): boolean {
  return (item.liteLabel ?? '').toLowerCase().includes(needle);
}

function findMatchingTracks(
  panes: ReadonlyArray<TrackSearchPane>,
  query: string,
  showHeadless: boolean,
  matchesQuery: (
    pane: TimelinePane,
    item: TrackTreeItem,
    needle: string,
  ) => boolean,
): TrackSearchMatch[] {
  const needle = query.trim().toLowerCase();
  if (needle === '') return [];
  const matches: TrackSearchMatch[] = [];
  const collapsedAncestors: TrackTreeItem[] = [];

  const visit = (pane: TimelinePane, track: TrackTreeItem): void => {
    const children = track.children;
    const hasChildren = children !== undefined && children.length > 0;
    if (track.headless && !showHeadless) {
      if (hasChildren) {
        for (const child of children) visit(pane, child);
      }
      return;
    }
    if (matchesQuery(pane, track, needle)) {
      matches.push({
        id: track.id,
        pane,
        collapsedAncestors: collapsedAncestors.slice(),
      });
    }
    if (hasChildren) {
      const isCollapsed = track.collapsed ?? false;
      if (isCollapsed) collapsedAncestors.push(track);
      for (const child of children) visit(pane, child);
      if (isCollapsed) collapsedAncestors.pop();
    }
  };

  for (const {pane, tracks} of panes) {
    for (const track of tracks) visit(pane, track);
  }
  return matches;
}

/**
 * Pure controller encapsulating find-in-timeline search state, ancestor
 * expansion, scroll targeting, and `!Mod+F` / `Escape` hotkey configs for use
 * with `Timeline`'s `hotkeys` and `overlay` slots.
 */
export class TrackSearchController {
  private open = false;
  private query = '';
  private matchIndex = 0;
  private pendingScrollToTrackId?: string;
  private focusNonce = 0;
  private opts?: TrackSearchControllerOptions;
  private matches: TrackSearchMatch[] = [];
  private activeMatchIndex = 0;

  get isOpen(): boolean {
    return this.open;
  }

  get activeMatchId(): string | undefined {
    return this.open && this.matches.length > 0
      ? this.matches[this.activeMatchIndex]!.id
      : undefined;
  }

  get scrollToTrackId(): string | undefined {
    return this.pendingScrollToTrackId;
  }

  update(opts: TrackSearchControllerOptions): void {
    this.opts = opts;
    this.matches = this.open
      ? findMatchingTracks(
          opts.panes,
          this.query,
          opts.showHeadless ?? false,
          opts.matchesQuery ?? defaultMatchesQuery,
        )
      : [];
    this.activeMatchIndex =
      this.matches.length > 0
        ? ((this.matchIndex % this.matches.length) + this.matches.length) %
          this.matches.length
        : 0;
  }

  readonly onScrolledToTrack = (id: string): void => {
    if (this.pendingScrollToTrackId === id) {
      this.pendingScrollToTrackId = undefined;
    }
  };

  hotkeys(): HotkeyConfig[] {
    return [
      {
        hotkey: '!Mod+F',
        callback: () => {
          this.open = true;
          this.focusNonce++;
        },
      },
      ...(this.open
        ? [
            {
              hotkey: 'Escape' as const,
              callback: () => this.close(),
            },
          ]
        : []),
    ];
  }

  renderOverlay(className = 'pf-timeline__search'): m.Children {
    if (!this.open) return null;
    const opts = this.opts;
    return m(TrackSearchBox, {
      className,
      query: this.query,
      matchCount: this.matches.length,
      activeIndex: this.activeMatchIndex,
      focusNonce: this.focusNonce,
      onQueryChange: (value) => {
        this.query = value;
        this.matchIndex = 0;
        const nextMatches = opts
          ? findMatchingTracks(
              opts.panes,
              value,
              opts.showHeadless ?? false,
              opts.matchesQuery ?? defaultMatchesQuery,
            )
          : [];
        this.jumpToMatch(nextMatches[0]);
      },
      onPrev: () => {
        if (this.matches.length === 0) return;
        this.matchIndex =
          (this.activeMatchIndex - 1 + this.matches.length) %
          this.matches.length;
        this.jumpToMatch(this.matches[this.matchIndex]);
      },
      onNext: () => {
        if (this.matches.length === 0) return;
        this.matchIndex = (this.activeMatchIndex + 1) % this.matches.length;
        this.jumpToMatch(this.matches[this.matchIndex]);
      },
      onClose: () => this.close(),
    });
  }

  private close(): void {
    this.open = false;
    this.pendingScrollToTrackId = undefined;
    const ctxEl = this.opts
      ?.getRootElement?.()
      ?.querySelector('.pf-hotkey-context');
    if (ctxEl instanceof HTMLElement) {
      ctxEl.focus();
    }
  }

  private jumpToMatch(match: TrackSearchMatch | undefined): void {
    if (!match) {
      this.pendingScrollToTrackId = undefined;
      return;
    }
    for (const ancestor of match.collapsedAncestors) {
      this.opts?.onExpand?.(match.pane, ancestor);
    }
    this.pendingScrollToTrackId = match.id;
  }
}
