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

import './virtual_combobox.scss';
import m from 'mithril';
import {classNames} from '../base/classnames';
import {fuzzySearch, type FuzzySegment} from '../base/fuzzy';
import type {ComboboxSuggestion} from './combobox';
import {HotkeyGlyphs, Keycap} from './hotkey_glyphs';
import {LinearProgress} from './linear_progress';
import {MenuItem} from './menu';
import {Popup, PopupPosition} from './popup';
import {TextInput} from './text_input';
import {VirtualScrollHelper} from './virtual_scroll_helper';

const DEFAULT_ITEM_HEIGHT_PX = 26;
const RENDER_OVERDRAW_PX = 130;
const RENDER_TOLERANCE_PX = 65;
const LOAD_OVERDRAW_PX = 650;
const LOAD_TOLERANCE_PX = 325;
const PAGE_KEY_STEP = 8;

export interface VirtualComboboxData {
  // Total number of items matching the current input, or undefined while the
  // initial count is still loading.
  readonly total: number | undefined;
  // Starting index of `items` within [0, total).
  readonly offset: number;
  // Currently loaded slice of items starting at `offset`.
  readonly items: ReadonlyArray<ComboboxSuggestion | string>;
  // Whether a count or page fetch is currently in flight.
  readonly isLoading?: boolean;
  // Called when the virtual scroll data window requires items in
  // [offset, offset + limit).
  readonly onLoadData: (offset: number, limit: number) => void;
}

export interface VirtualComboboxAttrs {
  readonly value: string;
  readonly onChange?: (value: string) => void;
  readonly onOpenChange?: (isOpen: boolean) => void;
  readonly data: VirtualComboboxData;
  readonly placeholder?: string;
  readonly className?: string;
  readonly icon?: string;
  readonly itemHeightPx?: number;
  readonly emptyMessage?: string;
}

function normalizeSuggestion(
  item: ComboboxSuggestion | string,
): ComboboxSuggestion {
  return typeof item === 'string' ? {value: item} : item;
}

function formatSegments(segments: readonly FuzzySegment[]): m.Children {
  return segments.map(({matching, value}) =>
    matching ? m('b', value) : value,
  );
}

function renderHighlightedLabel(text: string, query: string): m.Children {
  const trimmed = query.trim();
  if (trimmed === '') return text;
  const result = fuzzySearch([text], (s) => s, trimmed)[0];
  if (result !== undefined) {
    return formatSegments(result.segments);
  }
  return text;
}

interface VirtualComboboxListAttrs {
  readonly data: VirtualComboboxData;
  readonly searchQuery: string;
  readonly itemHeightPx: number;
  readonly highlightIdx: number;
  readonly emptyMessage: string;
  readonly scrollResetSeq: number;
  readonly scrollToIdx?: number;
  readonly onSelect: (value: string) => void;
  readonly onKeyDown: (e: KeyboardEvent) => void;
}

class VirtualComboboxList implements m.ClassComponent<VirtualComboboxListAttrs> {
  private scrollHelper?: VirtualScrollHelper;
  private scrollContainer?: HTMLElement;
  private renderStart = 0;
  private renderEnd = 20;
  private lastScrollResetSeq = -1;
  private lastScrollToIdx?: number;
  private latestItemHeightPx = DEFAULT_ITEM_HEIGHT_PX;
  private latestOnLoadData: (offset: number, limit: number) => void = () => {};

  oncreate({attrs, dom}: m.VnodeDOM<VirtualComboboxListAttrs, this>) {
    const scrollContainer = dom as HTMLElement;
    const slider = scrollContainer.querySelector<HTMLElement>('[ref="slider"]');
    this.scrollContainer = scrollContainer;
    this.latestItemHeightPx = attrs.itemHeightPx;
    this.latestOnLoadData = attrs.data.onLoadData;
    this.lastScrollResetSeq = attrs.scrollResetSeq;

    if (slider !== null) {
      this.scrollHelper = new VirtualScrollHelper(slider, scrollContainer, [
        {
          overdrawPx: RENDER_OVERDRAW_PX,
          tolerancePx: RENDER_TOLERANCE_PX,
          callback: (rect) => {
            const h = this.latestItemHeightPx;
            const start = Math.max(0, Math.floor(rect.top / h));
            const count = Math.ceil(rect.height / h);
            this.renderStart = start;
            this.renderEnd = start + Math.max(count, 1);
            m.redraw();
          },
        },
        {
          overdrawPx: LOAD_OVERDRAW_PX,
          tolerancePx: LOAD_TOLERANCE_PX,
          callback: (rect) => {
            const h = this.latestItemHeightPx;
            const start = Math.max(0, Math.floor(rect.top / h));
            const end = Math.ceil(rect.bottom / h);
            const limit = Math.max(end - start, 1);
            this.latestOnLoadData(start, limit);
            m.redraw();
          },
        },
      ]);
    }
  }

  onupdate({attrs}: m.VnodeDOM<VirtualComboboxListAttrs, this>) {
    this.latestItemHeightPx = attrs.itemHeightPx;
    this.latestOnLoadData = attrs.data.onLoadData;
    const el = this.scrollContainer;
    if (el === undefined) return;

    if (attrs.scrollResetSeq !== this.lastScrollResetSeq) {
      this.lastScrollResetSeq = attrs.scrollResetSeq;
      el.scrollTop = 0;
      this.renderStart = 0;
      this.renderEnd = Math.max(
        Math.ceil((el.clientHeight + RENDER_OVERDRAW_PX) / attrs.itemHeightPx),
        20,
      );
    }

    if (
      attrs.scrollToIdx !== undefined &&
      attrs.scrollToIdx !== this.lastScrollToIdx
    ) {
      this.lastScrollToIdx = attrs.scrollToIdx;
      const itemTop = attrs.scrollToIdx * attrs.itemHeightPx;
      const itemBottom = itemTop + attrs.itemHeightPx;
      if (itemTop < el.scrollTop) {
        el.scrollTop = itemTop;
      } else if (itemBottom > el.scrollTop + el.clientHeight) {
        el.scrollTop = itemBottom - el.clientHeight;
      }
    }
  }

  onremove() {
    this.scrollHelper?.[Symbol.dispose]();
    this.scrollHelper = undefined;
    this.scrollContainer = undefined;
  }

  view({attrs}: m.CVnode<VirtualComboboxListAttrs>) {
    const {
      data,
      searchQuery,
      itemHeightPx,
      highlightIdx,
      emptyMessage,
      onSelect,
      onKeyDown,
    } = attrs;
    this.latestItemHeightPx = itemHeightPx;
    this.latestOnLoadData = data.onLoadData;

    const total = data.total ?? 0;
    const clampedStart = Math.min(this.renderStart, total);
    const clampedEnd = Math.min(this.renderEnd, total);

    const rows: m.Children[] = [];
    for (let i = clampedStart; i < clampedEnd; i++) {
      const loadedIdx = i - data.offset;
      const rawItem =
        loadedIdx >= 0 && loadedIdx < data.items.length
          ? data.items[loadedIdx]
          : undefined;
      if (rawItem !== undefined) {
        const s = normalizeSuggestion(rawItem);
        rows.push(
          m(MenuItem, {
            key: i,
            icon: s.icon,
            label: renderHighlightedLabel(s.value, searchQuery),
            title: s.value,
            className: classNames(
              'pf-virtual-combobox__item',
              i === highlightIdx && 'pf-highlight',
            ),
            style: {height: `${itemHeightPx}px`},
            // Keep focus in the text input while allowing the click to fire.
            onmousedown: (e: MouseEvent) => e.preventDefault(),
            onclick: () => onSelect(s.value),
          }),
        );
      } else {
        rows.push(
          m(
            '.pf-virtual-combobox__placeholder',
            {key: i, style: {height: `${itemHeightPx}px`}},
            'Loading…',
          ),
        );
      }
    }

    const showEmpty = data.total === 0 && !data.isLoading;

    return m(
      '.pf-menu.pf-virtual-combobox__menu',
      {
        tabIndex: -1,
        onkeydown: onKeyDown,
      },
      [
        showEmpty && m('.pf-virtual-combobox__empty', emptyMessage),
        m(
          '.pf-virtual-combobox__slider',
          {
            ref: 'slider',
            style: {height: `${total * itemHeightPx}px`},
          },
          rows.length > 0 &&
            m(
              '.pf-virtual-combobox__puck',
              {style: {top: `${clampedStart * itemHeightPx}px`}},
              rows,
            ),
        ),
      ],
    );
  }
}

/**
 * A combobox whose dropdown list is virtualized in the DOM and loads pages on
 * demand via `data.onLoadData(offset, limit)`.
 */
export class VirtualCombobox implements m.ClassComponent<VirtualComboboxAttrs> {
  private isOpen = false;
  private highlightIdx = 0;
  private scrollResetSeq = 0;
  private scrollToIdx?: number;

  view({attrs}: m.CVnode<VirtualComboboxAttrs>) {
    const {
      value,
      onChange = () => {},
      onOpenChange,
      data,
      placeholder,
      className,
      icon,
      itemHeightPx = DEFAULT_ITEM_HEIGHT_PX,
      emptyMessage = 'No matching options',
    } = attrs;

    const total = data.total ?? 0;

    const setOpen = (next: boolean) => {
      if (this.isOpen === next) return;
      this.isOpen = next;
      if (!next) {
        this.highlightIdx = 0;
        this.scrollToIdx = undefined;
      }
      onOpenChange?.(next);
    };

    const selectItem = (nextValue: string) => {
      setOpen(false);
      onChange(nextValue);
    };

    const moveHighlight = (nextIdx: number) => {
      if (total <= 0) {
        this.highlightIdx = 0;
        return;
      }
      const clamped = Math.max(0, Math.min(nextIdx, total - 1));
      this.highlightIdx = clamped;
      this.scrollToIdx = clamped;
    };

    const onKeyDown = (e: KeyboardEvent) => {
      if (e.key === 'ArrowDown') {
        e.preventDefault();
        if (!this.isOpen) {
          setOpen(true);
        } else {
          moveHighlight(this.highlightIdx + 1);
        }
      } else if (e.key === 'ArrowUp') {
        e.preventDefault();
        if (this.isOpen) {
          moveHighlight(this.highlightIdx - 1);
        }
      } else if (e.key === 'PageDown') {
        e.preventDefault();
        if (this.isOpen) {
          moveHighlight(this.highlightIdx + PAGE_KEY_STEP);
        }
      } else if (e.key === 'PageUp') {
        e.preventDefault();
        if (this.isOpen) {
          moveHighlight(this.highlightIdx - PAGE_KEY_STEP);
        }
      } else if (e.key === 'Enter') {
        e.preventDefault();
        if (this.isOpen) {
          const loadedIdx = this.highlightIdx - data.offset;
          const rawItem =
            loadedIdx >= 0 && loadedIdx < data.items.length
              ? data.items[loadedIdx]
              : undefined;
          if (rawItem !== undefined) {
            selectItem(normalizeSuggestion(rawItem).value);
          } else {
            setOpen(false);
          }
        } else {
          setOpen(true);
        }
      } else if (e.key === 'Escape' || e.key === 'Tab') {
        setOpen(false);
      } else if (!this.isOpen) {
        setOpen(true);
      }
    };

    const trigger = m(TextInput, {
      value,
      placeholder,
      className,
      leftIcon: icon,
      onInput: (nextValue: string) => {
        onChange(nextValue);
        setOpen(true);
        this.highlightIdx = 0;
        this.scrollToIdx = undefined;
        this.scrollResetSeq++;
      },
      onfocus: () => {
        setOpen(true);
      },
      onpointerdown: () => {
        setOpen(true);
      },
      onkeydown: onKeyDown,
    });

    const popupContent = this.isOpen
      ? [
          m(LinearProgress, {
            className: 'pf-virtual-combobox__progress',
            state: data.isLoading ? 'indeterminate' : 'none',
          }),
          m(VirtualComboboxList, {
            data,
            searchQuery: value,
            itemHeightPx,
            highlightIdx: this.highlightIdx,
            emptyMessage,
            scrollResetSeq: this.scrollResetSeq,
            scrollToIdx: this.scrollToIdx,
            onSelect: selectItem,
            onKeyDown,
          }),
          this.renderFooter(data.total),
        ]
      : undefined;

    return m(
      Popup,
      {
        trigger: m('.pf-virtual-combobox__trigger', trigger),
        isOpen: this.isOpen,
        onChange: (shouldOpen: boolean) => {
          if (!shouldOpen) {
            setOpen(false);
          }
        },
        position: PopupPosition.BottomStart,
        showArrow: false,
        matchWidth: true,
        offset: 4,
        closeOnEscape: true,
        closeOnOutsideClick: true,
        className: 'pf-virtual-combobox__popup',
      },
      popupContent,
    );
  }

  private renderFooter(total: number | undefined) {
    return m('.pf-virtual-combobox__footer', [
      m('.pf-virtual-combobox__footer-hints', [
        m(Keycap, '↑↓'),
        ' navigate ',
        m(HotkeyGlyphs, {hotkey: 'Enter'}),
        ' select ',
        m(HotkeyGlyphs, {hotkey: 'Escape'}),
        ' dismiss',
      ]),
      total !== undefined &&
        m(
          'span.pf-virtual-combobox__footer-count',
          `${total.toLocaleString()} ${total === 1 ? 'item' : 'items'}`,
        ),
    ]);
  }
}
