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

// One Java heap dump, with every live object charged to the app class that
// keeps it alive: its nearest ancestor in the dominator tree that is one of the
// app's classes. Charging each object once is what makes the biggest entry the
// place to look, where the usual "retained size" counts the same bytes again
// for every class on the way down.

import type {time} from '../../base/time';
import type {Engine} from '../../trace_processor/engine';
import {NUM, STR} from '../../trace_processor/query_result';

// The live objects of a dump, as parallel columns sorted by id. `parent` is the
// row of the immediate dominator, or -1.
export interface HeapColumns {
  readonly id: Int32Array;
  readonly parent: Int32Array;
  readonly cls: Int32Array;
  readonly bytes: Float64Array;
  readonly retained: Float64Array;
  readonly classNames: readonly string[];
}

export interface ClassStat {
  readonly instances: number;
  // What the instances of the class keep alive, themselves included. Objects
  // nested in another instance of the same class are not counted twice.
  readonly retained: number;
}

export interface Holding {
  readonly name: string;
  readonly bytes: number;
  readonly count: number;
}

// Totals by class name. Small enough to keep for every dump of the trace.
export interface HeapSummary {
  readonly classes: ReadonlyMap<string, ClassStat>;
  // Bytes charged to each app class.
  readonly owners: ReadonlyMap<string, number>;
  // Bytes with no app class above them.
  readonly unowned: number;
}

const NONE = -1;

export class JavaHeap implements HeapSummary {
  readonly classes: ReadonlyMap<string, ClassStat>;
  readonly owners: ReadonlyMap<string, number>;
  readonly unowned: number;
  // The class each object is charged to (an index in classNames), or -1.
  private readonly ownerClass: Int32Array;

  constructor(
    private readonly cols: HeapColumns,
    isAppClass: (className: string) => boolean,
  ) {
    const {parent, cls, bytes, retained, classNames} = cols;
    const n = parent.length;
    const isApp = classNames.map(isAppClass);
    const instances = new Int32Array(classNames.length);
    const classRetained = new Float64Array(classNames.length);
    const ownerBytes = new Float64Array(classNames.length);
    this.ownerClass = new Int32Array(n).fill(NONE);
    let unowned = 0;

    // Walk the tree depth first, keeping track of how many instances of each
    // class are open above the current object.
    const open = new Int32Array(classNames.length);
    const {firstChild, nextSibling, firstRoot} = childLists(parent);
    const enter = (i: number) => {
      const c = cls[i]!;
      const above = parent[i]! === NONE ? NONE : this.ownerClass[parent[i]!]!;
      const owner = isApp[c] === true ? c : above;
      this.ownerClass[i] = owner;
      if (owner === NONE) {
        unowned += bytes[i]!;
      } else {
        ownerBytes[owner]! += bytes[i]!;
      }
      instances[c]!++;
      if (open[c]! === 0) classRetained[c]! += retained[i]!;
      open[c]!++;
    };
    for (let cur = firstRoot; cur !== NONE;) {
      enter(cur);
      if (firstChild[cur]! !== NONE) {
        cur = firstChild[cur]!;
        continue;
      }
      while (cur !== NONE) {
        open[cls[cur]!]!--;
        if (nextSibling[cur]! !== NONE) {
          cur = nextSibling[cur]!;
          break;
        }
        cur = parent[cur]!;
      }
    }

    this.unowned = unowned;
    this.classes = new Map(
      classNames.map((name, c) => [
        name,
        {instances: instances[c]!, retained: classRetained[c]!},
      ]),
    );
    this.owners = new Map(
      classNames
        .map((name, c) => [name, ownerBytes[c]!] as const)
        .filter(([, b]) => b > 0),
    );
  }

  // What is charged to app class `owner`, by class of object.
  holdings(owner: string): Holding[] {
    const ownerIdx = this.cols.classNames.indexOf(owner);
    if (ownerIdx === NONE) return [];
    return this.tally(
      (i) => this.ownerClass[i] === ownerIdx,
      (i) => this.cols.cls[i]!,
    );
  }

  // The app classes that instances of `className` are charged to.
  holdersOf(className: string): Holding[] {
    const classIdx = this.cols.classNames.indexOf(className);
    if (classIdx === NONE) return [];
    return this.tally(
      (i) => this.cols.cls[i] === classIdx && this.ownerClass[i] !== NONE,
      (i) => this.ownerClass[i]!,
    );
  }

  // The instances of `className` that keep the most memory alive.
  largest(
    className: string,
    limit: number,
  ): {readonly id: number; readonly bytes: number}[] {
    const {cls, id, retained, classNames} = this.cols;
    const classIdx = classNames.indexOf(className);
    const out: {id: number; bytes: number}[] = [];
    for (let i = 0; i < cls.length; i++) {
      if (cls[i] === classIdx) out.push({id: id[i]!, bytes: retained[i]!});
    }
    return out.sort((a, b) => b.bytes - a.bytes).slice(0, limit);
  }

  // The app class that keeps an object alive, if any.
  ownerOf(objectId: number): string | undefined {
    const row = binarySearch(this.cols.id, objectId);
    const owner = row === NONE ? NONE : this.ownerClass[row]!;
    return owner === NONE ? undefined : this.cols.classNames[owner];
  }

  private tally(
    include: (row: number) => boolean,
    classOf: (row: number) => number,
  ): Holding[] {
    const {bytes, classNames} = this.cols;
    const totals = new Map<number, {bytes: number; count: number}>();
    for (let i = 0; i < bytes.length; i++) {
      if (!include(i)) continue;
      const c = classOf(i);
      const t = totals.get(c);
      if (t === undefined) {
        totals.set(c, {bytes: bytes[i]!, count: 1});
      } else {
        t.bytes += bytes[i]!;
        t.count++;
      }
    }
    return Array.from(totals, ([c, t]) => ({name: classNames[c]!, ...t})).sort(
      (a, b) => b.bytes - a.bytes,
    );
  }
}

// Turns parent pointers into linked lists of children.
function childLists(parent: Int32Array) {
  const firstChild = new Int32Array(parent.length).fill(NONE);
  const nextSibling = new Int32Array(parent.length).fill(NONE);
  let firstRoot = NONE;
  for (let i = parent.length - 1; i >= 0; i--) {
    const p = parent[i]!;
    if (p === NONE) {
      nextSibling[i] = firstRoot;
      firstRoot = i;
    } else {
      nextSibling[i] = firstChild[p]!;
      firstChild[p] = i;
    }
  }
  return {firstChild, nextSibling, firstRoot};
}

function binarySearch(sorted: Int32Array, value: number): number {
  let lo = 0;
  let hi = sorted.length - 1;
  while (lo <= hi) {
    const mid = (lo + hi) >> 1;
    if (sorted[mid] === value) return mid;
    if (sorted[mid]! < value) lo = mid + 1;
    else hi = mid - 1;
  }
  return NONE;
}

export async function loadHeapColumns(
  engine: Engine,
  upid: number,
  ts: time,
): Promise<HeapColumns> {
  await engine.query(
    'INCLUDE PERFETTO MODULE android.memory.heap_graph.dominator_tree;',
  );
  const objects = await engine.query(`
    SELECT
      d.id AS id,
      ifnull(d.idom_id, -1) AS parent,
      o.type_id AS type_id,
      o.self_size + o.native_size AS bytes,
      d.dominated_size_bytes + d.dominated_native_size_bytes AS retained
    FROM heap_graph_dominator_tree d
    JOIN heap_graph_object o USING (id)
    WHERE o.upid = ${upid} AND o.graph_sample_ts = ${ts}
    ORDER BY d.id
  `);
  const n = objects.numRows();
  const cols = {
    id: new Int32Array(n),
    parent: new Int32Array(n),
    cls: new Int32Array(n),
    bytes: new Float64Array(n),
    retained: new Float64Array(n),
  };
  const it = objects.iter({
    id: NUM,
    parent: NUM,
    type_id: NUM,
    bytes: NUM,
    retained: NUM,
  });
  for (let i = 0; it.valid(); it.next(), i++) {
    cols.id[i] = it.id;
    cols.parent[i] = it.parent;
    cols.cls[i] = it.type_id;
    cols.bytes[i] = it.bytes;
    cols.retained[i] = it.retained;
  }

  // Classes loaded by several class loaders share a name: merge them.
  const names = await engine.query(`
    SELECT id, coalesce(deobfuscated_name, name, '[unknown]') AS name
    FROM heap_graph_class
    WHERE id IN (
      SELECT type_id FROM heap_graph_object
      WHERE upid = ${upid} AND graph_sample_ts = ${ts} AND reachable
    )
  `);
  const classNames: string[] = [];
  const indexOfName = new Map<string, number>();
  const indexOfType = new Map<number, number>();
  for (const c = names.iter({id: NUM, name: STR}); c.valid(); c.next()) {
    let index = indexOfName.get(c.name);
    if (index === undefined) {
      index = classNames.push(c.name) - 1;
      indexOfName.set(c.name, index);
    }
    indexOfType.set(c.id, index);
  }
  for (let i = 0; i < n; i++) {
    cols.cls[i] = indexOfType.get(cols.cls[i]!)!;
    if (cols.parent[i] !== NONE) {
      cols.parent[i] = binarySearch(cols.id, cols.parent[i]!);
    }
  }
  return {...cols, classNames};
}
