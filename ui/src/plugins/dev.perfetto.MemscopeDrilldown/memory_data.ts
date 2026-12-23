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

// The trace data behind the cards. Cards share a lot of it, so everything is
// loaded at most once per trace.

import {sqliteString} from '../../base/string_utils';
import {Time, type time} from '../../base/time';
import type {Engine} from '../../trace_processor/engine';
import {
  LONG,
  NUM,
  NUM_NULL,
  STR,
  STR_NULL,
} from '../../trace_processor/query_result';
import {getInstance} from '../dev.perfetto.Memscope/heap_dump_explorer/queries';
import type {
  HeapDump,
  InstanceDetail,
} from '../dev.perfetto.Memscope/heap_dump_explorer/types';
import {
  SMAPS_CATEGORY_CASE_SQL,
  SMAPS_FILE_BUCKET_CASE_SQL,
} from '../dev.perfetto.Memscope/views/landing_page/smaps_categories';
import {
  type HeapSummary,
  type Holding,
  JavaHeap,
  loadHeapColumns,
} from './java_heap';
import {makeIsAppClass} from './names';
import {loadNativeProfile, type NativeProfile} from './native_profile';

// Heaps take tens of megabytes each. Keep the snapshot, its baseline and one
// more; totals are kept for all of them.
const MAX_HEAPS = 3;

// Objects at the far end of a linked list have a path as long as the list.
const MAX_PATH_LENGTH = 1000;

// Resident + swapped bytes by smaps category, for each smaps snapshot.
export type SmapsTimeline = ReadonlyMap<time, ReadonlyMap<string, number>>;

export interface Mapping {
  readonly path: string;
  readonly fileBucket: string;
  readonly bytes: number;
}

export interface DumpStats {
  // Bytes of all the objects, including the ones GC has yet to collect.
  readonly total: number;
  readonly reachable: number;
}

export interface BitmapInfo {
  readonly id: number;
  readonly size?: string; // "width×height"
  readonly bytes: number;
}

// An object on the way from a GC root to another one.
export interface HeapPathNode {
  readonly id: number;
  readonly className: string;
  // The field that holds the next object, with the class that declares it.
  // Empty for array slots and for the last object.
  readonly field: string;
  // Set on GC roots, e.g. "ROOT_JNI_GLOBAL".
  readonly rootType?: string;
  // What it keeps alive, itself included.
  readonly bytes: number;
}

// Goes from a GC root to the object of interest.
export type HeapPath = readonly HeapPathNode[];

export class MemoryData {
  private readonly cache = new Map<string, Promise<unknown>>();
  private readonly heaps = new Map<string, Promise<JavaHeap>>();

  constructor(readonly engine: Engine) {}

  smaps(upid: number): Promise<SmapsTimeline> {
    return this.once(`smaps/${upid}`, async () => {
      const res = await this.engine.query(`
        SELECT
          s.ts AS ts,
          ${SMAPS_CATEGORY_CASE_SQL} AS category,
          CAST(ifnull(SUM(s.rss_kb + s.swap_kb), 0) * 1024 AS INT) AS bytes
        FROM profiler_smaps s
        WHERE s.upid = ${upid}
        GROUP BY s.ts, category
        ORDER BY s.ts
      `);
      const timeline = new Map<time, Map<string, number>>();
      for (
        const it = res.iter({ts: LONG, category: STR, bytes: NUM});
        it.valid();
        it.next()
      ) {
        const ts = Time.fromRaw(it.ts);
        const snapshot = timeline.get(ts) ?? new Map<string, number>();
        snapshot.set(it.category, it.bytes);
        timeline.set(ts, snapshot);
      }
      return timeline;
    });
  }

  mappings(upid: number, ts: time, category: string): Promise<Mapping[]> {
    return this.once(`mappings/${upid}/${ts}/${category}`, async () => {
      const res = await this.engine.query(`
        SELECT path, file_bucket, bytes
        FROM (
          SELECT
            ifnull(s.path, '') AS path,
            ${SMAPS_CATEGORY_CASE_SQL} AS category,
            ${SMAPS_FILE_BUCKET_CASE_SQL} AS file_bucket,
            CAST(ifnull(SUM(s.rss_kb + s.swap_kb), 0) * 1024 AS INT) AS bytes
          FROM profiler_smaps s
          WHERE s.upid = ${upid} AND s.ts = ${ts}
          GROUP BY s.path
        )
        WHERE category = ${sqliteString(category)} AND bytes > 0
      `);
      const mappings: Mapping[] = [];
      for (
        const it = res.iter({path: STR, file_bucket: STR, bytes: NUM});
        it.valid();
        it.next()
      ) {
        mappings.push({
          path: it.path,
          fileBucket: it.file_bucket,
          bytes: it.bytes,
        });
      }
      return mappings;
    });
  }

  native(
    upid: number,
    processName?: string,
  ): Promise<NativeProfile | undefined> {
    return this.once(`native/${upid}`, () =>
      loadNativeProfile(this.engine, upid, processName),
    );
  }

  // Totals of every Java heap dump of the process, by timestamp.
  dumpStats(upid: number): Promise<ReadonlyMap<time, DumpStats>> {
    return this.once(`dumps/${upid}`, async () => {
      const res = await this.engine.query(`
        SELECT
          graph_sample_ts AS ts,
          SUM(self_size) AS total,
          SUM(IIF(reachable, self_size, 0)) AS reachable
        FROM heap_graph_object
        WHERE upid = ${upid}
        GROUP BY graph_sample_ts
      `);
      const stats = new Map<time, DumpStats>();
      for (
        const it = res.iter({ts: LONG, total: NUM, reachable: NUM});
        it.valid();
        it.next()
      ) {
        stats.set(Time.fromRaw(it.ts), {
          total: it.total,
          reachable: it.reachable,
        });
      }
      return stats;
    });
  }

  heap(dump: HeapDump): Promise<JavaHeap> {
    const key = dumpKey(dump);
    const cached = this.heaps.get(key);
    // Reinsert, so the map stays ordered by last use.
    this.heaps.delete(key);
    const heap = cached ?? this.loadHeap(dump);
    this.heaps.set(key, heap);
    heap.catch(() => this.heaps.delete(key));
    const oldest = this.heaps.keys().next().value;
    if (this.heaps.size > MAX_HEAPS && oldest !== undefined) {
      this.heaps.delete(oldest);
    }
    return heap;
  }

  // Cheaper than heap() when only the totals matter.
  heapSummary(dump: HeapDump): Promise<HeapSummary> {
    const key = dumpKey(dump);
    return this.once(`heap/${key}`, async () => {
      const heap = await (this.heaps.get(key) ?? this.loadHeap(dump));
      const {classes, owners, unowned} = heap;
      return {classes, owners, unowned};
    });
  }

  private async loadHeap(dump: HeapDump): Promise<JavaHeap> {
    return new JavaHeap(
      await loadHeapColumns(this.engine, dump.upid, dump.ts),
      makeIsAppClass(dump.processName ?? undefined),
    );
  }

  // Objects no longer in use that GC has yet to collect, by class.
  garbage(dump: HeapDump): Promise<Holding[]> {
    return this.once(`garbage/${dumpKey(dump)}`, async () => {
      const res = await this.engine.query(`
        SELECT
          coalesce(c.deobfuscated_name, c.name, '[unknown]') AS name,
          COUNT(*) AS count,
          SUM(o.self_size) AS bytes
        FROM heap_graph_object o
        JOIN heap_graph_class c ON c.id = o.type_id
        WHERE o.upid = ${dump.upid}
          AND o.graph_sample_ts = ${dump.ts}
          AND NOT o.reachable
        GROUP BY 1
        ORDER BY bytes DESC
      `);
      return collectHoldings(res.iter({name: STR, count: NUM, bytes: NUM}));
    });
  }

  // Activities that were destroyed but are still reachable, by class. Only
  // HPROF dumps record the field that tells, so this is empty for others.
  leakedActivities(dump: HeapDump): Promise<Holding[]> {
    return this.once(`activities/${dumpKey(dump)}`, async () => {
      const res = await this.engine.query(`
        INCLUDE PERFETTO MODULE android.memory.heap_graph.class_relationship;
        INCLUDE PERFETTO MODULE android.memory.heap_graph.dominator_tree;

        SELECT
          coalesce(c.deobfuscated_name, c.name) AS name,
          COUNT(*) AS count,
          SUM(d.dominated_size_bytes + d.dominated_native_size_bytes) AS bytes
        FROM android_heap_graph_class_find_descendants!((
          SELECT id FROM heap_graph_class WHERE name = 'android.app.Activity'
        )) a
        JOIN heap_graph_class c ON c.id = a.id
        JOIN heap_graph_object o ON o.type_id = a.id
        JOIN heap_graph_dominator_tree d ON d.id = o.id
        JOIN heap_graph_object_data od ON od.id = o.object_data_id
        JOIN heap_graph_primitive p ON p.field_set_id = od.field_set_id
        WHERE o.upid = ${dump.upid}
          AND o.graph_sample_ts = ${dump.ts}
          AND p.field_name GLOB '*mDestroyed'
          AND p.bool_value
        GROUP BY 1
        ORDER BY bytes DESC
      `);
      return collectHoldings(res.iter({name: STR, count: NUM, bytes: NUM}));
    });
  }

  // The live bitmaps of every dump of the process, by timestamp.
  bitmaps(upid: number): Promise<ReadonlyMap<time, readonly BitmapInfo[]>> {
    return this.once(`bitmaps/${upid}`, async () => {
      // Pixels outside of the malloc heap (ashmem, hardware buffers) are not
      // part of native_size: estimate them, as the Memory Explorer does.
      const res = await this.engine.query(`
        INCLUDE PERFETTO MODULE android.memory.heap_graph.bitmap;

        SELECT
          object_id AS id,
          graph_sample_ts AS ts,
          CAST(width AS INT) AS width,
          CAST(height AS INT) AS height,
          bitmap_storage_type AS storage,
          self_size + native_size AS bytes
        FROM heap_graph_bitmaps
        WHERE upid = ${upid} AND reachable
      `);
      const byDump = new Map<time, BitmapInfo[]>();
      for (
        const it = res.iter({
          id: NUM,
          ts: LONG,
          width: NUM_NULL,
          height: NUM_NULL,
          storage: STR_NULL,
          bytes: NUM,
        });
        it.valid();
        it.next()
      ) {
        const ts = Time.fromRaw(it.ts);
        const pixels = (it.width ?? 0) * (it.height ?? 0);
        const isOffHeap = it.storage !== null && it.storage !== 'heap';
        const bitmap = {
          id: it.id,
          size: pixels > 0 ? `${it.width}×${it.height}` : undefined,
          bytes: it.bytes + (isOffHeap ? pixels * 4 : 0),
        };
        const list = byDump.get(ts);
        if (list === undefined) {
          byDump.set(ts, [bitmap]);
        } else {
          list.push(bitmap);
        }
      }
      return byDump;
    });
  }

  // The shortest way from a GC root to each object.
  pathsTo(ids: readonly number[]): Promise<ReadonlyArray<HeapPath>> {
    if (ids.length === 0) return Promise.resolve([]);
    return this.once(`paths/${ids.join(',')}`, async () => {
      const res = await this.engine.query(`
        INCLUDE PERFETTO MODULE android.memory.heap_graph.dominator_tree;
        INCLUDE PERFETTO MODULE android.memory.heap_graph.shortest_path_tree;

        WITH RECURSIVE up(target, id, child_id, distance) AS (
          SELECT id, id, NULL, 0
          FROM heap_graph_object
          WHERE id IN (${ids.join(',')})
          UNION ALL
          SELECT up.target, t.parent_id, up.id, up.distance + 1
          FROM up
          JOIN heap_graph_shortest_path_tree t ON t.id = up.id
          WHERE t.parent_id IS NOT NULL AND up.distance < ${MAX_PATH_LENGTH}
        )
        SELECT
          up.target AS target,
          up.id AS id,
          coalesce(c.deobfuscated_name, c.name, '[unknown]') AS class_name,
          (
            SELECT coalesce(r.deobfuscated_field_name, r.field_name)
            FROM heap_graph_reference r
            WHERE r.reference_set_id = o.reference_set_id
              AND r.owned_id = up.child_id
            LIMIT 1
          ) AS field,
          IIF(t.parent_id IS NULL, o.root_type, NULL) AS root_type,
          d.dominated_size_bytes + d.dominated_native_size_bytes AS bytes
        FROM up
        JOIN heap_graph_shortest_path_tree t ON t.id = up.id
        JOIN heap_graph_object o ON o.id = up.id
        JOIN heap_graph_class c ON c.id = o.type_id
        JOIN heap_graph_dominator_tree d ON d.id = up.id
        ORDER BY up.target, up.distance DESC
      `);
      const paths = new Map<number, HeapPathNode[]>();
      for (
        const it = res.iter({
          target: NUM,
          id: NUM,
          class_name: STR,
          field: STR_NULL,
          root_type: STR_NULL,
          bytes: NUM,
        });
        it.valid();
        it.next()
      ) {
        const path = paths.get(it.target) ?? [];
        path.push({
          id: it.id,
          className: it.class_name,
          // Some dumps name array slots by their index, "[12]".
          field: it.field?.startsWith('[') ? '' : (it.field ?? ''),
          rootType: it.root_type ?? undefined,
          bytes: it.bytes,
        });
        paths.set(it.target, path);
      }
      return Array.from(paths.values());
    });
  }

  object(dump: HeapDump, id: number): Promise<InstanceDetail | undefined> {
    return this.once(`object/${id}`, () => getInstance(this.engine, dump, id));
  }

  // Runs `load` the first time it is asked for `key`. Failures are not kept, so
  // asking again retries.
  private once<T>(key: string, load: () => Promise<T>): Promise<T> {
    const cached = this.cache.get(key) as Promise<T> | undefined;
    if (cached !== undefined) return cached;
    const promise = load();
    this.cache.set(key, promise);
    promise.catch(() => this.cache.delete(key));
    return promise;
  }
}

function dumpKey(dump: HeapDump): string {
  return `${dump.upid}/${dump.ts}`;
}

function collectHoldings(it: {
  readonly name: string;
  readonly count: number;
  readonly bytes: number;
  valid(): boolean;
  next(): void;
}): Holding[] {
  const out: Holding[] = [];
  for (; it.valid(); it.next()) {
    out.push({name: it.name, count: it.count, bytes: it.bytes});
  }
  return out;
}
