// Mock trace data for the agentic Memscope prototype.
//
// One app (com.example.app) recorded for 2m10s with 6 smaps snapshots,
// 6 ART heap dumps and heapprofd native profiling. The story has three real
// bugs baked in:
//   1. ImageCache uses LruCache(2000): bounded by entry count, not bytes.
//   2. TileRenderer::render() never frees its 1 MiB tile buffer.
//   3. MainActivity registers an ImageCache listener and never removes it.
// All numbers are MB unless noted.

(() => {
'use strict';

const MB = 1;
const KB = 1 / 1024;

const TRACE = {
  file: 'memscope_com.example.app_2026-12-07.pftrace',
  process: 'com.example.app',
  pid: 4812,
  device: 'Pixel 9 · Android 17',
  duration: '2m 10s',
  sources: ['smaps ×6', 'ART heap dumps ×6', 'heapprofd (native)'],
};

const DUMPS = [
  {idx: 1, t: 0, label: '#1 · 0:00'},
  {idx: 2, t: 22, label: '#2 · 0:22'},
  {idx: 3, t: 48, label: '#3 · 0:48'},
  {idx: 4, t: 74, label: '#4 · 1:14'},
  {idx: 5, t: 102, label: '#5 · 1:42'},
  {idx: 6, t: 130, label: '#6 · 2:10'},
];

// Categories in stacking order (bottom to top). Colours are Memscope's
// category hues, re-stepped to pass the CVD validator.
const CATEGORIES = [
  {key: 'native', label: 'Native', color: '#4285f4'},
  {key: 'java', label: 'Java heap', color: '#f4b400'},
  {key: 'graphics', label: 'Graphics', color: '#a142f4'},
  {key: 'code', label: 'Code (file)', color: '#34a853'},
  {key: 'stack', label: 'Stacks', color: '#26c6da'},
  {key: 'other', label: 'Other', color: '#9aa0a6'},
];

const COMPOSITION = {
  native: [120, 205, 295, 385, 485, 580],
  java: [150, 162, 175, 186, 198, 210],
  graphics: [140, 144, 148, 150, 152, 154],
  code: [148, 149, 150, 150, 150, 150],
  stack: [10, 11, 11, 12, 12, 12],
  other: [50, 51, 52, 52, 53, 54],
};

function totalAt(i) {
  return CATEGORIES.reduce((s, c) => s + COMPOSITION[c.key][i], 0);
}

// ---------------------------------------------------------------------------
// Java heap: per class, linear interpolation between first and last dump
// unless an explicit per-dump array is given.
// [name, count[first,last], shallowMB[first,last], retainedMB[first,last],
//  retainedNativeMB[first,last]]
const JAVA_CLASSES_RAW = [
  ['android.graphics.Bitmap', [160, 1214], [0.015, 0.11], [0.02, 0.15], [40, 300]],
  ['com.example.app.cache.ImageCache', [1, 1], [0, 0], [0.05, 0.4], [40, 296]],
  ['byte[]', [36800, 41200], [55, 64], [55, 64], [0, 0]],
  ['java.lang.String', [201000, 212000], [29, 31], [33, 35], [0, 0]],
  ['java.util.HashMap$Node', [148000, 170000], [15, 18], [21, 24], [0, 0]],
  ['int[]', [9100, 9800], [13, 14], [13, 14], [0, 0]],
  ['com.example.app.feed.FeedItem', [3300, 3400], [0.4, 0.4], [11.5, 12], [0, 0]],
  ['java.lang.Object[]', [22000, 26000], [9, 11], [9, 11], [0, 0]],
  ['com.google.gson.internal.LinkedTreeMap', [41000, 43000], [2, 2.1], [8.6, 9], [0, 0]],
  ['com.example.app.MainActivity', null, null, null, [0, 0]],
  ['java.util.LinkedHashMap$LinkedHashMapEntry', [180, 1240], [0.006, 0.04], [0.02, 0.16], [40, 300]],
  ['long[]', [3000, 3200], [3.8, 4], [3.8, 4], [0, 0]],
  ['okhttp3.internal.cache.DiskLruCache$Entry', [820, 860], [0.05, 0.05], [1.9, 2.0], [0, 0]],
  ['kotlinx.coroutines.internal.LockFreeTaskQueueCore', [40, 44], [0.01, 0.01], [0.9, 1.0], [0, 0]],
];

const MAIN_ACTIVITY_COUNT = [1, 1, 2, 3, 3, 4];

function lerp(a, b, f) {
  return a + (b - a) * f;
}

function javaClassesAt(dump) {
  const i = dump - 1;
  const f = i / 5;
  return JAVA_CLASSES_RAW.map(([name, cnt, sh, ret, nat]) => {
    if (name === 'com.example.app.MainActivity') {
      const c = MAIN_ACTIVITY_COUNT[i];
      return {cls: name, count: c, shallow: c * 0.0004, retained: c * 6.4,
        retained_native: 0};
    }
    return {
      cls: name,
      count: Math.round(lerp(cnt[0], cnt[1], f)),
      shallow: lerp(sh[0], sh[1], f),
      retained: lerp(ret[0], ret[1], f),
      retained_native: lerp(nat[0], nat[1], f),
    };
  });
}

function javaClassSeries(cls, metric) {
  return DUMPS.map((d) => {
    const row = javaClassesAt(d.idx).find((r) => r.cls === cls);
    return row ? row[metric] : 0;
  });
}

// ---------------------------------------------------------------------------
// Java objects.

function hex(n) {
  return '0x' + n.toString(16);
}

const BITMAP_DIMS = [
  {dims: '256×256', count: 1020, each: 256 * KB, src: 'feed thumbnail'},
  {dims: '1080×540', count: 18, each: 2.22, src: 'hero banner'},
  {dims: '96×96', count: 176, each: 36 * KB, src: 'avatar'},
];

function javaObjects(cls, dump) {
  const rows = [];
  if (cls === 'android.graphics.Bitmap') {
    const scale = javaClassesAt(dump).find((r) => r.cls === cls).count / 1214;
    let id = 0x12c4a040;
    for (const b of BITMAP_DIMS) {
      const n = Math.round(b.count * scale);
      for (let k = 0; k < Math.min(n, 40); k++) {
        rows.push({id: hex(id), cls, shallow: 96 / 1024 / 1024,
          retained: 0.00012, native_size: b.each, detail: `${b.dims} · ${b.src}`,
          held_by: 'ImageCache.mCache'});
        id += 0x58;
      }
    }
    rows.total = Math.round(1214 * scale);
    return rows;
  }
  if (cls === 'com.example.app.MainActivity') {
    const n = MAIN_ACTIVITY_COUNT[dump - 1];
    for (let k = 0; k < n; k++) {
      const live = k === n - 1;
      rows.push({id: hex(0x13a00e10 + k * 0x2f40), cls, shallow: 0.0004,
        retained: 6.4, native_size: 0,
        detail: live ? 'mDestroyed=false · current' : `mDestroyed=true · rotation ${k + 1}`,
        held_by: live ? 'ActivityThread.mActivities' : 'ImageCache.mListeners'});
    }
    rows.total = n;
    return rows;
  }
  if (cls === 'byte[]') {
    const sizes = [[0.5, 'okhttp Segment'], [0.016, 'parcel'], [0.25, 'image stream buffer'], [0.004, 'proto']];
    for (let k = 0; k < 30; k++) {
      const s = sizes[k % sizes.length];
      rows.push({id: hex(0x14000000 + k * 0x1220), cls, shallow: s[0], retained: s[0],
        native_size: 0, detail: s[1], held_by: '—'});
    }
    rows.total = javaClassesAt(dump).find((r) => r.cls === cls).count;
    return rows;
  }
  const row = javaClassesAt(dump).find((r) => r.cls === cls);
  const n = row ? Math.min(row.count, 25) : 0;
  for (let k = 0; k < n; k++) {
    rows.push({id: hex(0x15000000 + k * 0x340), cls,
      shallow: row.shallow / row.count, retained: row.retained / row.count,
      native_size: row.retained_native / row.count, detail: '', held_by: '—'});
  }
  rows.total = row ? row.count : 0;
  return rows;
}

// ---------------------------------------------------------------------------
// Paths to GC root.

const GC_PATHS = {
  bitmap: {
    target: 'android.graphics.Bitmap 0x12c4a040',
    root: 'static field',
    chain: [
      {cls: 'ImageCache.class', field: 'sInstance', note: 'GC root · static'},
      {cls: 'com.example.app.cache.ImageCache', field: 'mCache'},
      {cls: 'android.util.LruCache', field: 'map'},
      {cls: 'java.util.LinkedHashMap', field: 'table[417]'},
      {cls: 'LinkedHashMap$LinkedHashMapEntry', field: 'value'},
      {cls: 'android.graphics.Bitmap', field: '', note: '× 1,214 share this path', target: true},
    ],
  },
  activity: {
    target: 'com.example.app.MainActivity 0x13a00e10',
    root: 'static field',
    chain: [
      {cls: 'ImageCache.class', field: 'sInstance', note: 'GC root · static'},
      {cls: 'com.example.app.cache.ImageCache', field: 'mListeners'},
      {cls: 'java.util.ArrayList', field: 'elementData[0]'},
      {cls: 'com.example.app.MainActivity$1', field: 'this$0', note: 'anonymous Listener'},
      {cls: 'com.example.app.MainActivity', field: '', note: 'mDestroyed = true', target: true},
    ],
  },
};

// ---------------------------------------------------------------------------
// Native (heapprofd): unreleased bytes since profiling started, per dump.

const NATIVE_CALLSITES = [
  {fn: 'android::Bitmap::allocateHeapBitmap', caller: 'BitmapFactory.nativeDecodeStream',
    lib: 'libhwui.so', thread: 'ImageDecoder-pool', series: [0, 58, 112, 165, 214, 260],
    allocs: 1054, key: 'bitmap'},
  {fn: 'mandel::TileRenderer::allocBuffer', caller: 'mandel::TileRenderer::render',
    lib: 'libmandel.so', thread: 'TileWorker-*', series: [0, 31, 67, 104, 143, 182],
    allocs: 182, key: 'tile'},
  {fn: 'sqlite3MemMalloc', caller: 'sqlite3VdbeExec', lib: 'libsqlite.so',
    thread: 'main', series: [0, 3, 5, 6, 7, 8], allocs: 6120, key: 'sqlite'},
  {fn: 'SkPictureRecorder::beginRecording', caller: 'RenderNode::prepareTree',
    lib: 'libhwui.so', thread: 'RenderThread', series: [0, 2, 4, 5, 6, 6], allocs: 980,
    key: 'skia'},
  {fn: 'std::__1::vector<Glyph>::__append', caller: 'minikin::Layout::doLayout',
    lib: 'libminikin.so', thread: 'main', series: [0, 1, 2, 3, 3, 4], allocs: 2210,
    key: 'other'},
];

function nativeCallsitesAt(dump) {
  return NATIVE_CALLSITES.map((c) => ({...c, unreleased: c.series[dump - 1],
    delta: c.series[dump - 1] - c.series[0]}));
}

// Flamegraph tree for the last dump (MB unreleased). Scaled by dump.
const NATIVE_TREE = {
  name: 'all', size: 460, children: [
    {name: 'ImageDecoder-pool', size: 260, children: [
      {name: 'ThreadPoolExecutor.runWorker', size: 260, children: [
        {name: 'ImageLoader$DecodeTask.run', size: 260, children: [
          {name: 'ImageLoader.decode', size: 260, children: [
            {name: 'BitmapFactory.nativeDecodeStream', size: 260, children: [
              {name: 'android::Bitmap::allocateHeapBitmap', size: 260, key: 'bitmap', children: [
                {name: 'calloc', size: 260},
              ]},
            ]},
          ]},
        ]},
      ]},
    ]},
    {name: 'TileWorker-*', size: 182, children: [
      {name: 'Thread.run', size: 182, children: [
        {name: 'TileRenderer.renderTile', size: 182, children: [
          {name: 'TileRenderer.nativeRenderTile', size: 182, children: [
            {name: 'mandel::TileRenderer::render', size: 182, children: [
              {name: 'mandel::TileRenderer::allocBuffer', size: 182, key: 'tile', children: [
                {name: 'malloc', size: 182},
              ]},
            ]},
          ]},
        ]},
      ]},
    ]},
    {name: 'main', size: 12, children: [
      {name: 'Looper.loop', size: 12, children: [
        {name: 'SQLiteDatabase.query', size: 8, children: [
          {name: 'sqlite3VdbeExec', size: 8, children: [{name: 'sqlite3MemMalloc', size: 8}]},
        ]},
        {name: 'minikin::Layout::doLayout', size: 4, children: [{name: 'vector::__append', size: 4}]},
      ]},
    ]},
    {name: 'RenderThread', size: 6, children: [
      {name: 'RenderNode::prepareTree', size: 6, children: [
        {name: 'SkPictureRecorder::beginRecording', size: 6, children: [{name: 'operator new', size: 6}]},
      ]},
    ]},
  ],
};

// ---------------------------------------------------------------------------
// smaps (last dump; scaled per category for other dumps).

const SMAPS = [
  {cat: 'native', name: '[anon:scudo:secondary]', pss: 452, rss: 452, swap: 0, note: 'allocations ≥ 256 KiB'},
  {cat: 'native', name: '[anon:scudo:primary]', pss: 122, rss: 124, swap: 6},
  {cat: 'native', name: '[anon:.bss]', pss: 6, rss: 6, swap: 0},
  {cat: 'java', name: '[anon:dalvik-main space (region space)]', pss: 168, rss: 170, swap: 4},
  {cat: 'java', name: '[anon:dalvik-large object space]', pss: 18, rss: 18, swap: 0},
  {cat: 'java', name: '[anon:dalvik-zygote space]', pss: 14, rss: 22, swap: 0},
  {cat: 'java', name: '[anon:dalvik-non moving space]', pss: 6, rss: 7, swap: 0},
  {cat: 'java', name: '[anon:dalvik-card table]', pss: 4, rss: 4, swap: 0},
  {cat: 'graphics', name: '/dev/kgsl-3d0', pss: 96, rss: 96, swap: 0},
  {cat: 'graphics', name: '/dmabuf: gralloc', pss: 52, rss: 52, swap: 0},
  {cat: 'graphics', name: '[anon:hwui gpu]', pss: 6, rss: 6, swap: 0},
  {cat: 'code', name: '/data/app/…/base.apk', pss: 38, rss: 61, swap: 0},
  {cat: 'code', name: '/data/app/…/oat/arm64/base.odex', pss: 34, rss: 44, swap: 0},
  {cat: 'code', name: '/system/framework/boot.art', pss: 32, rss: 58, swap: 0},
  {cat: 'code', name: '/system/lib64/libhwui.so', pss: 18, rss: 31, swap: 0},
  {cat: 'code', name: '/data/app/…/oat/arm64/base.vdex', pss: 12, rss: 12, swap: 0},
  {cat: 'code', name: '/apex/com.android.art/lib64/libart.so', pss: 12, rss: 22, swap: 0},
  {cat: 'code', name: '/data/app/…/lib/arm64/libmandel.so', pss: 4, rss: 4, swap: 0},
  {cat: 'stack', name: '[anon:stack_and_tls:*] (64 threads)', pss: 12, rss: 12, swap: 0},
  {cat: 'other', name: '/dev/ashmem/…', pss: 22, rss: 22, swap: 0},
  {cat: 'other', name: '[anon:dalvik-jit-code-cache]', pss: 14, rss: 14, swap: 0},
  {cat: 'other', name: 'other mappings (212)', pss: 18, rss: 24, swap: 2},
];

function smapsAt(dump) {
  const i = dump - 1;
  return SMAPS.map((m) => {
    const f = COMPOSITION[m.cat][i] / COMPOSITION[m.cat][5];
    return {...m, pss: m.pss * f, rss: m.rss * f};
  });
}

// ---------------------------------------------------------------------------
// GC events (for the "is it garbage?" dead end).

const GC_EVENTS = [
  ['0:04', 'Background concurrent copying', 'Alloc', 12.1, 3.2],
  ['0:15', 'Young concurrent copying', 'Alloc', 18.4, 2.1],
  ['0:29', 'Background concurrent copying', 'Alloc', 21.0, 2.8],
  ['0:41', 'Young concurrent copying', 'Alloc', 16.7, 1.9],
  ['0:55', 'Background concurrent copying', 'Alloc', 19.8, 3.0],
  ['1:08', 'Young concurrent copying', 'Alloc', 17.3, 2.2],
  ['1:20', 'Explicit concurrent copying', 'Explicit', 24.6, 6.4],
  ['1:33', 'Young concurrent copying', 'Alloc', 15.9, 2.0],
  ['1:47', 'Background concurrent copying', 'Alloc', 20.2, 3.1],
  ['2:02', 'Young concurrent copying', 'Alloc', 16.1, 1.8],
];

window.MOCK = {
  TRACE, DUMPS, CATEGORIES, COMPOSITION, totalAt, javaClassesAt, javaClassSeries,
  javaObjects, BITMAP_DIMS, GC_PATHS, NATIVE_CALLSITES, nativeCallsitesAt,
  NATIVE_TREE, smapsAt, GC_EVENTS, MB, KB,
};
})();
