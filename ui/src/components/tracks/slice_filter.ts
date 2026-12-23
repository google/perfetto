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

import './slice_filter.scss';
import m from 'mithril';
import {Icons} from '../../base/semantic_icons';
import {sqliteString} from '../../base/string_utils';
import type {Track} from '../../public/track';
import type {Trace} from '../../public/trace';
import {TrackNode} from '../../public/workspace';
import {SourceDataset} from '../../trace_processor/dataset';
import {NUM, STR_NULL} from '../../trace_processor/query_result';
import {parseUserFilterRegex} from '../../widgets/flamegraph_regex';
import {Form, FormGrid, FormLabel} from '../../widgets/form';
import {TextInput} from '../../widgets/text_input';
import {type RowSchema, SliceTrack} from './slice_track';

export interface SliceFilter {
  // Bare text matches a case-insensitive substring; `/re/` or `/re/i` is a
  // regex. Same syntax as the flamegraph filters.
  readonly name?: string;
  readonly minDepth?: number;
  readonly maxDepth?: number;
}

// 'slice': the name filter matches the slice name and depth applies.
// 'thread': the name filter matches the thread or process name, e.g. CPU
// scheduling tracks.
export type FilterKind = 'slice' | 'thread';

export function isValidNameFilter(name: string): boolean {
  const {pattern, flags} = parseUserFilterRegex(name);
  try {
    new RegExp(pattern, flags);
    return true;
  } catch {
    return false;
  }
}

// Returns a SQL predicate over the track's dataset, or undefined if the
// filter keeps everything.
export function filterToSqlPredicate(
  f: SliceFilter,
  kind: FilterKind,
): string | undefined {
  const conds: string[] = [];
  if (kind === 'slice') {
    if (f.minDepth !== undefined) conds.push(`depth >= ${f.minDepth}`);
    if (f.maxDepth !== undefined) conds.push(`depth <= ${f.maxDepth}`);
  }
  if (f.name !== undefined && f.name !== '') {
    const {pattern, flags} = parseUserFilterRegex(f.name);
    const re = (col: string) =>
      `regexp(${sqliteString(pattern)}, ${col}, ${sqliteString(flags || 'c')})`;
    conds.push(
      kind === 'slice'
        ? re('name')
        : `utid IN (SELECT utid FROM thread LEFT JOIN process USING (upid) ` +
            `WHERE ${re('thread.name')} OR ${re('process.name')})`,
    );
  }
  return conds.length === 0 ? undefined : conds.join(' AND ');
}

export function describeFilter(f: SliceFilter): string {
  const parts: string[] = [];
  if (f.name !== undefined && f.name !== '') parts.push(`name ~ ${f.name}`);
  if (f.minDepth !== undefined || f.maxDepth !== undefined) {
    parts.push(`depth ${f.minDepth ?? 0}..${f.maxDepth ?? '∞'}`);
  }
  return parts.join(', ');
}

export function parseDepth(s: string): number | undefined {
  const t = s.trim();
  if (t === '') return undefined;
  const n = Number(t);
  return Number.isInteger(n) && n >= 0 ? n : undefined;
}

// Copies have no depth column left to filter on, so only originals qualify.
const filteredCopyUris = new Set<string>();

export function filterKindOf(track: Track | undefined): FilterKind | undefined {
  const renderer = track?.renderer;
  if (!(renderer instanceof SliceTrack)) return undefined;
  if (filteredCopyUris.has(track!.uri)) return undefined;
  const ds: SourceDataset = renderer.getDataset();
  if (ds.implements({name: STR_NULL})) return 'slice';
  if (ds.implements({utid: NUM})) return 'thread';
  return undefined;
}

interface FilterableTrack {
  readonly node: TrackNode;
  readonly track: Track;
  readonly kind: FilterKind;
}

// The tracks a filter on `node` applies to: the node itself, or every
// filterable track below it if it's a group.
export function filterableTracks(
  trace: Trace,
  node: TrackNode,
): FilterableTrack[] {
  const nodes = node.hasChildren ? node.flatTracks : [node];
  const out: FilterableTrack[] = [];
  for (const n of nodes) {
    const track =
      n.uri === undefined ? undefined : trace.tracks.getTrack(n.uri);
    const kind = filterKindOf(track);
    if (track !== undefined && kind !== undefined) {
      out.push({node: n, track, kind});
    }
  }
  return out;
}

let copyCounter = 0;

function filteredCopy(
  trace: Trace,
  {node, track, kind}: FilterableTrack,
  filter: SliceFilter,
): TrackNode {
  const renderer = track.renderer as SliceTrack<RowSchema>;
  const ds = renderer.getDataset();
  const predicate = filterToSqlPredicate(filter, kind) ?? '1';
  // Without a depth column the copy lays out the remaining slices again, so
  // they pack into as few rows as their nesting needs.
  const {depth: _, ...schema} = ds.schema;
  const uri = `${track.uri}#filtered_${copyCounter++}`;
  filteredCopyUris.add(uri);
  trace.tracks.registerTrack({
    ...track,
    uri,
    renderer: renderer.withDataset(
      uri,
      new SourceDataset({
        src: `SELECT * FROM (${ds.query()}) WHERE ${predicate}`,
        schema,
      }),
    ),
  });
  return new TrackNode({uri, name: node.name, removable: true});
}

// Adds filtered copies of `node`'s tracks: a single track is pinned, several
// become a new group at the top of the workspace. Returns the number of
// tracks added.
export function addFilteredTracks(
  trace: Trace,
  node: TrackNode,
  filter: SliceFilter,
  title?: string,
): number {
  const tracks = filterableTracks(trace, node);
  if (tracks.length === 0) return 0;
  const name = title ?? `${node.name} (${describeFilter(filter) || 'all'})`;
  if (tracks.length === 1) {
    const copy = filteredCopy(trace, tracks[0]!, filter);
    copy.name = name;
    trace.currentWorkspace.pinnedTracksNode.addChildLast(copy);
    return 1;
  }
  const group = new TrackNode({name, removable: true, collapsed: false});
  for (const t of tracks) group.addChildLast(filteredCopy(trace, t, filter));
  trace.currentWorkspace.addChildFirst(group);
  return tracks.length;
}

interface SliceFilterFormAttrs {
  readonly trace: Trace;
  readonly node: TrackNode;
  readonly kinds: ReadonlySet<FilterKind>;
}

// Form for a track's popup menu that adds filtered copies of its tracks.
export class SliceFilterForm implements m.ClassComponent<SliceFilterFormAttrs> {
  private name = '';
  private minDepth = '';
  private maxDepth = '';

  view({attrs}: m.CVnode<SliceFilterFormAttrs>) {
    const withDepth = attrs.kinds.has('slice');
    const nameValid = this.name === '' || isValidNameFilter(this.name);
    const depthValid = (s: string) =>
      s.trim() === '' || parseDepth(s) !== undefined;
    return m(
      Form,
      {
        className: 'pf-slice-filter-form',
        submitLabel: 'Add',
        submitIcon: Icons.Filter,
        validation: () =>
          nameValid && depthValid(this.minDepth) && depthValid(this.maxDepth),
        onSubmit: () =>
          addFilteredTracks(attrs.trace, attrs.node, {
            name: this.name === '' ? undefined : this.name,
            minDepth: withDepth ? parseDepth(this.minDepth) : undefined,
            maxDepth: withDepth ? parseDepth(this.maxDepth) : undefined,
          }),
      },
      m(
        FormGrid,
        m(FormLabel, withDepth ? 'Name' : 'Thread or process'),
        m(TextInput, {
          placeholder: 'substring or /regex/',
          value: this.name,
          autofocus: true,
          onInput: (v) => (this.name = v),
        }),
        withDepth && [
          m(FormLabel, 'Min depth'),
          m(TextInput, {
            type: 'number',
            min: 0,
            placeholder: '0',
            value: this.minDepth,
            onInput: (v) => (this.minDepth = v),
          }),
          m(FormLabel, 'Max depth'),
          m(TextInput, {
            type: 'number',
            min: 0,
            placeholder: 'unlimited',
            value: this.maxDepth,
            onInput: (v) => (this.maxDepth = v),
          }),
        ],
      ),
    );
  }
}
