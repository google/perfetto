// Scripted agent for the prototype. No LLM: each script is a canned
// investigation that drives the canvas through the same verbs a real agent
// would get as tools (see README.md, "Canvas tools"):
//
//   ctx.show(kind, params, opts)  -> show_view / present: a new step that
//                                    opens a cell (returns the step id)
//   ctx.refine(step, patch, label)-> refine(cell, patch): a new step that
//                                    changes the cell in place (returns its id)
//   ctx.say(markdown)             -> assistant prose, may cite steps as [sN]
//   ctx.plan(steps) / ctx.tick(i) -> plan card
//   ctx.finding({...})            -> finding(claim, evidence, confidence)
//   ctx.leads([...])              -> propose_leads(leads)   (open-lead buttons)
//   ctx.code({...})               -> code pointer card
//   ctx.ask(q, options)           -> ask_user(question, options)
//   ctx.status(s) / ctx.title(t)  -> set_lead_status / set_lead_title
//
// Citations point at steps, i.e. the exact state of a cell the assistant
// read. Each widget call returns the data summary the agent would read;
// scripts here are canned, so they mostly ignore it.

(() => {
'use strict';

const SCRIPTS = {};

SCRIPTS.overview = async (ctx) => {
  await ctx.think('Reading trace contents: 6 smaps snapshots, 6 heap dumps, heapprofd');
  const plan = await ctx.plan(['Composition over time (smaps)', 'Where the growth went',
    'Java heap by class', 'Native heap by callsite', 'Rank the leads']);
  const w1 = await ctx.show('composition', {});
  await ctx.say(`PSS grows from **618 MB** to **1.13 GB** (+542 MB) across the six snapshots [${w1}], ` +
    'and the slope never flattens. This is unbounded growth, not warm-up.');
  ctx.tick(plan, 0);
  const w2 = await ctx.show('breakdown', {mode: 'growth', from: 1, to: 6});
  await ctx.say(`**Native accounts for +460 MB (85%)** of the growth [${w2}]. The Java heap itself only grew 60 MB.`);
  ctx.tick(plan, 1);
  const w3 = await ctx.show('java_classes', {dump: 'scope', rootClass: '', sort: 'retained_native'}, {collapsed: true});
  ctx.tick(plan, 2);
  const w4 = await ctx.show('native_callsites', {dump: 'scope', lib: 'all'}, {collapsed: true});
  ctx.tick(plan, 3);
  await ctx.say('Three things stand out:\n' +
    `- \`android.graphics.Bitmap\` retains **300 MB of native pixel memory**: 1,214 instances, up from 160 [${w3}].\n` +
    `- heapprofd shows \`mandel::TileRenderer::allocBuffer\` holding **182 MB that was never freed** [${w4}].\n` +
    `- There are **4 \`MainActivity\` instances** in the last dump [${w3}]. Only one should be alive.`);
  await ctx.finding({
    claim: 'Native memory drives the growth: +460 MB of +542 MB. Two allocation sites explain 96% of it.',
    evidence: [w1, w2, w4], confidence: 'measured', status: 'confirmed',
  });
  ctx.tick(plan, 4);
  await ctx.leads([
    {title: 'Bitmaps retained by ImageCache', why: '1,214 Bitmaps · 300 MB native · +1,054 since #1', script: 'bitmaps'},
    {title: 'Native tile buffers never freed', why: 'TileRenderer::allocBuffer · 182 MB · linear', script: 'native'},
    {title: 'Destroyed MainActivity instances', why: '3 extra instances · likely a listener leak', script: 'activity'},
    {title: 'Is it just garbage awaiting GC?', why: 'cheap to rule out', script: 'gc'},
  ]);
};

SCRIPTS.bitmaps = async (ctx) => {
  ctx.title('Bitmaps retained by ImageCache');
  await ctx.think('Following lead: Bitmaps');
  const plan = await ctx.plan(['Inspect Bitmap objects', 'Size distribution', 'Growth across dumps',
    'Path to GC root', 'Find the code']);
  const w1 = await ctx.show('java_objects', {cls: 'android.graphics.Bitmap', dump: 'scope', sort: 'native_size'});
  await ctx.say(`1,214 bitmaps, all dominated by \`ImageCache.mCache\` [${w1}]. Most look small; let's look at the sizes.`);
  ctx.tick(plan, 0);
  const w2 = await ctx.show('histogram', {source: 'bitmap_dims'});
  await ctx.say(`**1,020 of them are 256×256 feed thumbnails** (256 KiB each, 255 MB in total) [${w2}]. ` +
    'The feed shows about a dozen thumbnails at a time, so keeping a thousand is not a viewport cache.');
  ctx.tick(plan, 1);
  const w3 = await ctx.show('trend', {target: 'class:android.graphics.Bitmap', metric: 'count'});
  await ctx.say(`The count grows linearly, about 8 per second while scrolling, and never drops [${w3}]. ` +
    'A cache with a byte budget would plateau.');
  ctx.tick(plan, 2);
  const w4 = await ctx.show('path_to_root', {object: 'bitmap'});
  await ctx.say(`They all share one retaining chain: static \`ImageCache.sInstance\` → \`LruCache\` → \`LinkedHashMap\` [${w4}].`);
  ctx.tick(plan, 3);
  await ctx.code({
    file: 'app/src/main/java/com/example/app/cache/ImageCache.java', line: 42, lang: 'java',
    code: ['private static ImageCache sInstance;', 'private final LruCache<String, Bitmap> mCache;', '',
      'private ImageCache() {', '  mCache = new LruCache<>(2000);', '}'],
    hl: 4,
    note: '`LruCache` counts *entries* unless `sizeOf()` is overridden: 2,000 × 256 KiB allows up to 500 MB.',
  });
  ctx.tick(plan, 4);
  await ctx.finding({
    claim: 'ImageCache\'s LruCache is bounded at 2,000 entries, not bytes, so it can grow to ~500 MB of bitmap pixels.',
    evidence: [w1, w2, w3, w4], confidence: 'measured', status: 'confirmed',
    fix: 'Override sizeOf() to return bitmap.getAllocationByteCount() and size the cache in bytes (e.g. maxMemory / 8).',
  });
  ctx.status('confirmed');
};

SCRIPTS.native = async (ctx) => {
  ctx.title('Native tile buffers never freed');
  await ctx.think('Following lead: native heap');
  const plan = await ctx.plan(['Native flamegraph (unreleased)', 'Narrow to the suspicious callstack',
    'Growth of the callstack', 'Allocation sizes', 'Find the code']);
  const w1 = await ctx.show('native_flamegraph', {dump: 'scope'});
  await ctx.say('Unreleased native memory splits into two towers: image decoding on `ImageDecoder-pool` ' +
    `(260 MB; these are the Bitmap pixels, already covered by the Bitmaps lead) and \`TileWorker-*\` (182 MB) [${w1}].`);
  ctx.tick(plan, 0);
  const w1b = await ctx.refine(w1, {pivot: 'mandel::TileRenderer::render'}, 'pivot TileRenderer::render');
  await ctx.say(`Pivoting on \`mandel::TileRenderer::render\` [${w1b}]: every byte under it goes through ` +
    '`allocBuffer` → `malloc`, one callstack.');
  const w1c = await ctx.refine(w1b, {callstack: 'tile'}, 'callstack #1234');
  await ctx.say(`Filtered to that callstack, #1234 [${w1c}]: **182 MB** allocated and never freed.`);
  ctx.tick(plan, 1);
  const w2 = await ctx.show('trend', {target: 'callsite:tile', metric: 'unreleased'});
  await ctx.say(`It grows at a steady **1.4 MB/s** for the whole trace, and none of it is freed [${w2}].`);
  ctx.tick(plan, 2);
  const w3 = await ctx.show('histogram', {source: 'alloc_sizes:tile'});
  await ctx.say(`Every allocation is exactly **1 MiB**: one 512×512 RGBA tile [${w3}]. ` +
    '182 tiles were rendered and all 182 buffers are still live.');
  ctx.tick(plan, 3);
  await ctx.code({
    file: 'app/src/main/cpp/tile_renderer.cc', line: 88, lang: 'cpp',
    code: ['Tile TileRenderer::render(const TileSpec& spec) {', '  uint8_t* buf = allocBuffer(spec.w, spec.h);',
      '  mandelbrot(spec, buf);', '  env_->SetByteArrayRegion(out_, 0, spec.bytes(), buf);',
      '  return Tile{spec.id};   // buf is never freed', '}'],
    hl: 4, note: 'The pixels are copied into a Java array, so the native buffer can be freed immediately.',
  });
  ctx.tick(plan, 4);
  await ctx.finding({
    claim: 'TileRenderer::render leaks its 1 MiB tile buffer on every call (182 MB after 2 minutes).',
    evidence: [w1c, w2, w3], confidence: 'measured', status: 'confirmed',
    fix: 'free(buf) after SetByteArrayRegion, or hold it in a std::unique_ptr<uint8_t[]>.',
  });
  ctx.status('confirmed');
};

SCRIPTS.activity = async (ctx) => {
  ctx.title('Destroyed MainActivity instances');
  await ctx.think('Following lead: MainActivity');
  const w1 = await ctx.show('java_objects', {cls: 'com.example.app.MainActivity', dump: 'scope', sort: 'retained'});
  await ctx.say(`3 of the 4 instances have \`mDestroyed = true\`, one per screen rotation in the trace [${w1}].`);
  const w2 = await ctx.show('path_to_root', {object: 'activity'});
  await ctx.say(`They are held by \`ImageCache.sInstance.mListeners\` through an anonymous \`MainActivity$1\` listener [${w2}]. ` +
    'This is the same static root as the bitmap lead.');
  const w3 = await ctx.show('trend', {target: 'class:com.example.app.MainActivity', metric: 'count'});
  await ctx.say(`The count steps up by one on each rotation and never goes back down [${w3}].`);
  await ctx.code({
    file: 'app/src/main/java/com/example/app/MainActivity.java', line: 57, lang: 'java',
    code: ['@Override protected void onCreate(Bundle b) {', '  super.onCreate(b);',
      '  ImageCache.get().addListener(new ImageCache.Listener() {',
      '    @Override public void onEvicted(String key) { mAdapter.notifyDataSetChanged(); }', '  });', '}'],
    hl: 2, note: 'No matching `removeListener()` in `onDestroy()`.',
  });
  await ctx.finding({
    claim: 'Each rotation leaks a MainActivity (~6.4 MB retained) through ImageCache.mListeners.',
    evidence: [w1, w2, w3], confidence: 'measured', status: 'confirmed',
    fix: 'Remove the listener in onDestroy(), or have ImageCache hold its listeners through WeakReferences.',
  });
  ctx.status('confirmed');
};

SCRIPTS.gc = async (ctx) => {
  ctx.title('Is it just garbage awaiting GC?');
  await ctx.think('Checking reachability and GC activity');
  const w1 = await ctx.show('breakdown', {mode: 'reachability', dump: 'scope'});
  await ctx.say(`Only **3.1 MB** of the Java heap is unreachable in the last dump [${w1}].`);
  const w2 = await ctx.show('query', {sql: 'INCLUDE PERFETTO MODULE android.garbage_collection;\nSELECT ts, gc_type, cause, reclaimed_mb, pause_ms\nFROM android_garbage_collection_events WHERE upid = $upid;'});
  await ctx.say(`10 GCs ran during the trace and each reclaimed 12–25 MB of short-lived garbage [${w2}]. ` +
    'None of them touched the growing classes: those objects are reachable.');
  await ctx.finding({
    claim: 'Ruled out: the growth is not garbage awaiting collection; unreachable objects are under 2% of the heap.',
    evidence: [w1, w2], confidence: 'measured', status: 'refuted',
  });
  ctx.status('deadend');
};

SCRIPTS.summary = async (ctx) => {
  await ctx.think('Reading the findings ledger (shared across branches)');
  await ctx.say('Here is what the branches found, pulled from the findings ledger:');
  const w1 = await ctx.show('kpis', {set: 'verdict', dump: 'scope'});
  const w2 = await ctx.show('ranked', {metric: 'explained', from: 1, to: 6});
  const ev = ctx.ledgerEvidence();
  await ctx.finding({
    claim: 'Three bugs explain 85% of the growth. Fix in this order: ImageCache sizeOf() (~260 MB), ' +
      'free the tile buffer (182 MB), remove the activity listener (19 MB).',
    evidence: [w1, w2, ...ev], confidence: 'measured', status: 'confirmed',
  });
  await ctx.say('The remaining ~80 MB is spread across `byte[]`, `String` and graphics, with no single owner. ' +
    'To go further, I would compare against a trace recorded after these fixes.');
};

SCRIPTS.compare = async (ctx) => {
  const choice = await ctx.ask('What should I compare?', ['First vs last dump in this trace', 'Another trace (baseline build)']);
  if (choice === 1) {
    await ctx.say('Loading a second trace is outside this mock. In the product, it adds a second trace to the ' +
      'canvas scope, and diff widgets take a `baseline` parameter.');
    return;
  }
  const w1 = await ctx.show('ranked', {metric: 'class_growth', from: 1, to: 6});
  await ctx.say(`Ranked by growth in retained + native size [${w1}]: \`Bitmap\`, its \`LinkedHashMap\` entries and ` +
    '`ImageCache` dominate. They are the same ~260 MB, seen from the object, the map entry and the owner. ' +
    '`MainActivity` comes next (+19 MB), and `byte[]` is far behind.');
};

SCRIPTS.smaps = async (ctx) => {
  const w1 = await ctx.show('treemap', {dump: 'scope'});
  const w2 = await ctx.show('smaps', {dump: 'scope', category: 'native'});
  await ctx.say(`\`[anon:scudo:secondary]\` holds **452 MB** [${w1}][${w2}]. Scudo serves allocations of 256 KiB and up ` +
    'from its secondary allocator, and both the thumbnail pixels and the 1 MiB tiles are in that range.');
};

SCRIPTS.java = async (ctx) => {
  const w1 = await ctx.show('java_classes', {dump: 'scope', rootClass: '', sort: 'retained'});
  await ctx.say(`By retained Java size the heap looks ordinary: \`byte[]\`, \`String\` and \`HashMap$Node\` lead [${w1}]. ` +
    'Sorting by **retained native** tells a different story, since Bitmap pixels live outside the Java heap.');
  const w2 = await ctx.show('ranked', {metric: 'class_growth', from: 1, to: 6});
  await ctx.say(`By growth, \`Bitmap\` is the outlier [${w2}].`);
};

SCRIPTS.fallback = async (ctx) => {
  await ctx.think('No scripted answer for this prompt');
  await ctx.say('_This is a scripted mock, so I have no canned answer for that._ A real agent would choose views ' +
    'from the skill. To get you started, here is the snapshot breakdown:');
  await ctx.show('breakdown', {mode: 'snapshot', dump: 'scope'});
  await ctx.say('Try asking about **bitmaps**, **native** memory, **MainActivity**, **GC**, **memory maps**, ' +
    'or say **compare** or **summarize**.');
};

// Reaction to a human refinement of a cell (filter, pivot, class, dump).
SCRIPTS.edit = async (ctx) => {
  const {step, label, summary, forked} = ctx.input.edit;
  await ctx.sleep(300);
  const short = summary.length > 150 ? summary.slice(0, 150).replace(/[;,]?\s+\S*$/, '') + '…' : summary;
  await ctx.say(`You changed ${label} [${step}]. I re-read it: ${short}` +
    (forked ? ' The trail branched here, so my earlier reasoning stays with the other version.' : ''));
};

function route(prompt, selection) {
  const s = (prompt || '').toLowerCase();
  if (/summar|so far|recap|report|wrap/.test(s)) return 'summary';
  if (/compar|diff|baseline|versus|\bvs\b/.test(s)) return 'compare';
  if (selection) {
    const v = String(selection.cls || selection.value);
    if (/Bitmap|ImageCache|bitmap/.test(v)) return 'bitmaps';
    if (/MainActivity/.test(v)) return 'activity';
    if (selection.kind === 'callsite' || /scudo/.test(v)) return v === 'bitmap' ? 'bitmaps' : 'native';
  }
  if (/bitmap|imagecache|lru|thumbnail|image/.test(s)) return 'bitmaps';
  if (/tile|malloc|mandel|callsite|c\+\+|native/.test(s)) return 'native';
  if (/activit|rotation|listener/.test(s)) return 'activity';
  if (/\bgc\b|garbage|collect/.test(s)) return 'gc';
  if (/smaps|mapping|maps|scudo|treemap/.test(s)) return 'smaps';
  if (/java|class|heap dump/.test(s)) return 'java';
  if (/why|much memory|overview|using|grow|leak|where/.test(s)) return 'overview';
  return 'fallback';
}

const SUGGESTIONS = {
  root: ['Why is com.example.app using so much memory?', 'What\'s in the Java heap?', 'Show me the memory maps'],
  later: ['Summarize what we know so far', 'Compare first and last dump', 'Show me the memory maps'],
};

window.AGENT = {SCRIPTS, route, SUGGESTIONS};
})();
