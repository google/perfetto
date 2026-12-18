// Memscope "zoom canvas" mock (v3).
//
// Model (see VISION.md):
//   Session        one or more traces + a flat list of investigations
//   Investigation  references traces; owns one canvas
//   Canvas         a path of zoom LEVELS, top (whole trace) to bottom (one
//                  object / callstack). It is the record humans read.
//   Level          one SUBJECT (trace, Java heap, class X, object Y,
//                  callstack Z) + the views and notes about it.
//   Conversation   a few lines at the bottom. Scratch: it drives the canvas
//                  but is not part of it.
//
// Two rules organise the canvas, for the human and the agent alike:
//   - picking a thing (row, frame, card) or narrowing (filter, pivot)
//     zooms: it opens the next level;
//   - another view of the same subject widens the current level.
// Zooming from an earlier level into something else replaces the levels
// below it, like browser history; the old path stays as a version (‹ 1/2 ›).
//
// The existing widgets (widgets.js) are reused unchanged through an api
// adapter: their "select" becomes zoom, their "refine" becomes zoom when it
// narrows the subject.

(() => {
'use strict';

const M = window.MOCK;
const W = window.WIDGETS;
const {h, fmtMB, fmtN, shortCls, pkgOf, dumpLabel, swatch} = window.UI;
const $ = (s) => document.querySelector(s);
const LAST_DUMP = 6;

// ---------------------------------------------------------------------------
// Subjects: what a level is about.

const CAT_LABEL = {native: 'Native heap', java: 'Java heap'};
const CALLSTACK_ID = {bitmap: 1187, tile: 1234, sqlite: 1301, skia: 1342, other: 1377};
const KIND_CAPTION = {overview: 'trace', category: 'memory', package: 'package', class: 'class',
  object: 'object', function: 'function', callsite: 'callstack', lib: 'library'};

function catOf(key) {
  return M.CATEGORIES.find((c) => c.key === key);
}
function callsiteOf(key) {
  return M.NATIVE_CALLSITES.find((c) => c.key === key);
}
function subjKey(s) {
  return `${s.kind}:${s.value}`;
}
function subjLabel(s) {
  switch (s.kind) {
    case 'overview': return M.TRACE.process;
    case 'category': return CAT_LABEL[s.value] || catOf(s.value).label;
    case 'package': return s.value + '*';
    case 'class': return shortCls(s.value);
    case 'object': return `${shortCls(s.cls)} ${s.value}`;
    case 'function': return s.value;
    case 'callsite': return `#${CALLSTACK_ID[s.value]} ${callsiteOf(s.value).fn.split('::').pop()}`;
    case 'lib': return s.value;
  }
  return s.value;
}
function subjSub(s) {
  if (s.kind === 'class') return pkgOf(s.value);
  if (s.kind === 'callsite') return callsiteOf(s.value).fn;
  if (s.kind === 'overview') return `pid ${M.TRACE.pid} · ${M.TRACE.device}`;
  return '';
}

// One-line key number, shown when a level is folded and in the sidebar.
function subjMetric(s, dump) {
  const i = dump - 1;
  switch (s.kind) {
    case 'overview': return `PSS ${fmtMB(M.totalAt(i))} · ${fmtMB(M.totalAt(i) - M.totalAt(0), true)} since #1`;
    case 'category': {
      const v = M.COMPOSITION[s.value];
      return `${fmtMB(v[i])} · ${fmtMB(v[i] - v[0], true)} since #1`;
    }
    case 'package': {
      const rows = M.javaClassesAt(dump).filter((r) => r.cls.startsWith(s.value));
      return `${rows.length} classes · retained ${fmtMB(rows.reduce((a, r) => a + r.retained + r.retained_native, 0))}`;
    }
    case 'class': {
      const r = M.javaClassesAt(dump).find((x) => x.cls === s.value);
      return r ? `${fmtN(r.count)} objects · retained ${fmtMB(r.retained + r.retained_native)}` : '';
    }
    case 'object': {
      const o = M.javaObjects(s.cls, dump).find((x) => x.id === s.value);
      return o ? o.detail : 'not present in this dump';
    }
    case 'function': {
      const d = W.native_flamegraph.data({dump, pivot: s.value, callstack: ''}, {scopeDump: dump});
      return `${fmtMB(d.size)} unreleased`;
    }
    case 'callsite': return `${fmtMB(callsiteOf(s.value).series[i])} unreleased · ${fmtN(callsiteOf(s.value).allocs)} allocs`;
    case 'lib': return `${fmtMB(M.nativeCallsitesAt(dump).filter((c) => c.lib === s.value).reduce((a, c) => a + c.unreleased, 0))} unreleased`;
  }
  return '';
}

// The callstack under a function, if exactly one (for its default views).
function callsiteUnder(fn) {
  const keys = new Set();
  const walk = (n, inside) => {
    const now = inside || n.name === fn;
    if (now && n.key) keys.add(n.key);
    (n.children || []).forEach((c) => walk(c, now));
  };
  walk(M.NATIVE_TREE, false);
  return keys.size === 1 ? [...keys][0] : null;
}

const OBJ_PATH = {'android.graphics.Bitmap': 'bitmap', 'com.example.app.MainActivity': 'activity'};

// What a level shows when it is opened: the "default lens" of its subject.
function defaultViews(s) {
  switch (s.kind) {
    case 'overview': return [['where', {}], ['composition', {}]];
    case 'category':
      if (s.value === 'java') return [['java_classes', {dump: 'scope', rootClass: '', sort: 'retained_native'}]];
      if (s.value === 'native') return [['native_flamegraph', {dump: 'scope', pivot: '', callstack: ''}], ['native_callsites', {dump: 'scope', lib: 'all'}]];
      return [['smaps', {dump: 'scope', category: s.value}]];
    case 'package': return [['java_classes', {dump: 'scope', rootClass: s.value, sort: 'retained'}]];
    case 'class': {
      const big = s.value === 'android.graphics.Bitmap';
      const v = [['trend', {target: 'class:' + s.value, metric: big ? 'retained_native' : 'count'}]];
      if (big) v.push(['histogram', {source: 'bitmap_dims'}]);
      v.push(['java_objects', {cls: s.value, dump: 'scope', sort: big ? 'native_size' : 'retained'}]);
      return v;
    }
    case 'object': {
      const v = [['fields', {id: s.value, cls: s.cls}]];
      if (OBJ_PATH[s.cls]) v.push(['path_to_root', {object: OBJ_PATH[s.cls]}]);
      return v;
    }
    case 'function': {
      return [['native_flamegraph', {dump: 'scope', pivot: s.value, callstack: ''}]];
    }
    case 'callsite': {
      const v = [['trend', {target: 'callsite:' + s.value, metric: 'unreleased'}]];
      if (s.value === 'tile' || s.value === 'bitmap') {
        v.push(['histogram', {source: 'alloc_sizes:' + s.value}]);
        v.push(['native_flamegraph', {dump: 'scope', pivot: '', callstack: s.value}]);
      }
      return v;
    }
    case 'lib': return [['native_callsites', {dump: 'scope', lib: s.value}]];
  }
  return [];
}

// What "+ view" offers on a level: other lenses on the same subject.
function catalog(s) {
  const c = (kind, params, label) => ({kind, params, label: label || V[kind].label});
  const common = [c('query', {sql: 'SELECT * FROM heap_graph_object LIMIT 10;'}, 'Query (SQL)')];
  switch (s.kind) {
    case 'overview': return [c('where', {}), c('composition', {}), c('kpis', {set: 'overview', dump: 'scope'}),
      c('breakdown', {mode: 'growth', from: 1, to: 6, dump: 'scope'}, 'Where the growth went (bar)'),
      c('treemap', {dump: 'scope'}, 'Memory maps treemap'), c('smaps', {dump: 'scope', category: 'all'}, 'Memory maps table'),
      c('trend', {target: 'total', metric: 'count'}, 'Trend · total PSS'), ...common];
    case 'category':
      if (s.value === 'java') return [c('java_classes', {dump: 'scope', rootClass: '', sort: 'retained'}),
        c('ranked', {metric: 'class_growth', from: 1, to: 6}, 'Fastest-growing classes'),
        c('breakdown', {mode: 'reachability', dump: 'scope'}, 'Reachable vs unreachable'),
        c('smaps', {dump: 'scope', category: 'java'}, 'Java heap mappings'), ...common];
      if (s.value === 'native') return [c('native_flamegraph', {dump: 'scope', pivot: '', callstack: ''}),
        c('native_callsites', {dump: 'scope', lib: 'all'}), c('ranked', {metric: 'callsite', from: 1, to: 6}, 'Fastest-growing callstacks'),
        c('smaps', {dump: 'scope', category: 'native'}, 'Native mappings'), ...common];
      return [c('smaps', {dump: 'scope', category: s.value}), c('treemap', {dump: 'scope'}), ...common];
    case 'package': return [c('java_classes', {dump: 'scope', rootClass: s.value, sort: 'retained'}), ...common];
    case 'class': {
      const out = [c('java_objects', {cls: s.value, dump: 'scope', sort: 'retained'}),
        c('trend', {target: 'class:' + s.value, metric: 'count'}, 'Trend · object count'),
        c('trend', {target: 'class:' + s.value, metric: 'retained'}, 'Trend · retained'),
        c('trend', {target: 'class:' + s.value, metric: 'retained_native'}, 'Trend · retained native')];
      if (s.value === 'android.graphics.Bitmap') out.push(c('histogram', {source: 'bitmap_dims'}, 'Bitmaps by dimensions'));
      return [...out, ...common];
    }
    case 'object': return [c('fields', {id: s.value, cls: s.cls}),
      ...(OBJ_PATH[s.cls] ? [c('path_to_root', {object: OBJ_PATH[s.cls]})] : []), ...common];
    case 'function': return [c('native_flamegraph', {dump: 'scope', pivot: s.value, callstack: ''}, 'Flamegraph under this function'), ...common];
    case 'callsite': return [c('trend', {target: 'callsite:' + s.value, metric: 'unreleased'}, 'Trend · unreleased'),
      ...(s.value === 'tile' || s.value === 'bitmap' ? [c('histogram', {source: 'alloc_sizes:' + s.value}, 'Allocation sizes'),
        c('native_flamegraph', {dump: 'scope', pivot: '', callstack: s.value}, 'Flamegraph of this callstack')] : []), ...common];
    case 'lib': return [c('native_callsites', {dump: 'scope', lib: s.value}), ...common];
  }
  return common;
}

// The ancestors a subject naturally lives under (used by Jump).
function chainOf(s) {
  const root = {kind: 'overview', value: M.TRACE.process};
  const java = {kind: 'category', value: 'java'};
  const nat = {kind: 'category', value: 'native'};
  switch (s.kind) {
    case 'overview': return [root];
    case 'category': return [root, s];
    case 'package': return [root, java, s];
    case 'class': return pkgOf(s.value).startsWith('com.example.app.') ?
      [root, java, {kind: 'package', value: 'com.example.app.'}, s] : [root, java, s];
    case 'object': return [...chainOf({kind: 'class', value: s.cls}), s];
    case 'function': case 'callsite': case 'lib': return [root, nat, s];
  }
  return [root, s];
}

// Where a view naturally lives: the level whose subject it describes.
function naturalSubject(kind, p) {
  if (kind === 'java_objects') return {kind: 'class', value: p.cls};
  if (kind === 'trend') {
    if (p.target === 'total') return {kind: 'overview', value: M.TRACE.process};
    const [k, v] = p.target.split(':');
    return k === 'class' ? {kind: 'class', value: v} : {kind: 'callsite', value: v};
  }
  if (kind === 'histogram') return p.source === 'bitmap_dims' ? {kind: 'class', value: 'android.graphics.Bitmap'} :
    {kind: 'callsite', value: p.source.split(':')[1]};
  if (kind === 'path_to_root') return p.object === 'bitmap' ?
    {kind: 'object', value: '0x12c4a040', cls: 'android.graphics.Bitmap'} :
    {kind: 'object', value: '0x13a00e10', cls: 'com.example.app.MainActivity'};
  return null;
}

// ---------------------------------------------------------------------------
// Views: the widget registry plus a few views specific to the zoom canvas.

const V = Object.assign({}, W);
const HALF = new Set(['trend', 'histogram', 'path_to_root', 'fields']);

function spark(values, color) {
  const Wd = 120, H = 30, max = Math.max(...values) || 1;
  const pts = values.map((v, i) => `${(i / (values.length - 1)) * Wd},${H - 2 - (v / max) * (H - 4)}`).join(' ');
  return h('svg', {viewBox: `0 0 ${Wd} ${H}`, class: 'spark'},
    h('polyline', {points: pts, fill: 'none', stroke: color, 'stroke-width': 2}));
}

V.where = {
  label: 'Where is the memory', icon: '◧',
  title: (p, env) => `Where is the memory · dump ${dumpLabel(env.scopeDump)}`,
  sql: () => `INCLUDE PERFETTO MODULE android.memory.process;\nSELECT category, pss FROM android_process_smaps_by_category\nWHERE upid = $upid AND ts = $dump;`,
  data: (p, env) => {
    const i = env.scopeDump - 1;
    return M.CATEGORIES.map((c) => ({c, v: M.COMPOSITION[c.key][i], d: M.COMPOSITION[c.key][i] - M.COMPOSITION[c.key][0],
      series: M.COMPOSITION[c.key]})).sort((a, b) => b.d - a.d || b.v - a.v);
  },
  summary: (p, d) => d.map((r) => `${r.c.label} ${fmtMB(r.v)} (${fmtMB(r.d, true)})`).join('; '),
  render: (p, d, api) => h('div.where', null, d.map((r) => h('div.wc', {
    class: api.isSelected('category:' + r.c.key) ? 'sel' : '',
    onclick: () => api.zoom({kind: 'category', value: r.c.key}),
  },
  h('div.wc-h', null, swatch(r.c.color), CAT_LABEL[r.c.key] || r.c.label),
  h('div.wc-v', null, fmtMB(r.v)),
  h('div.wc-d', {class: r.d > 20 ? 'bad' : ''}, `${fmtMB(r.d, true)} since #1`),
  spark(r.series, r.c.color),
  h('div.wc-z', null, api.isSelected('category:' + r.c.key) ? '● zoomed in below' : '⤵ zoom in')))),
};

const FIELDS = {
  'android.graphics.Bitmap': (o) => ({
    fields: [['mWidth', 'int', o.detail.split('×')[0]], ['mHeight', 'int', o.detail.split('×')[1].split(' ')[0]],
      ['mConfig', 'Bitmap$Config', 'ARGB_8888'], ['mRecycled', 'boolean', 'false'],
      ['mNativePtr', 'long', '0x7b2c' + o.id.slice(4)], ['native pixels', '', fmtMB(o.native_size)]],
    refs: [['java.util.LinkedHashMap$LinkedHashMapEntry', 'value', 'LruCache entry'], ['com.example.app.feed.FeedItem', 'thumb', 'weak · not retaining']],
  }),
  'com.example.app.MainActivity': (o) => ({
    fields: [['mDestroyed', 'boolean', o.detail.startsWith('mDestroyed=true') ? 'true' : 'false'], ['mFinished', 'boolean', 'true'],
      ['mWindow', 'PhoneWindow', '0x13b2…'], ['mFragments', 'FragmentController', '0x13b3…']],
    refs: [['com.example.app.MainActivity$1', 'this$0', 'anonymous ImageCache.Listener']],
  }),
};

V.fields = {
  label: 'Fields & references', icon: '⋮',
  title: (p) => `${shortCls(p.cls)} ${p.id} · fields`,
  sql: (p) => `SELECT f.field_name, f.field_type_name, o2.id FROM heap_graph_reference f\nJOIN heap_graph_object o2 ON f.owned_id = o2.id WHERE f.owner_id = ${p.id};`,
  data: (p, env) => {
    const o = M.javaObjects(p.cls, env.scopeDump).find((x) => x.id === p.id) ||
      M.javaObjects(p.cls, LAST_DUMP).find((x) => x.id === p.id);
    const f = FIELDS[p.cls];
    return f && o ? f(o) : {fields: [['(mock)', '', 'no field data for this class']], refs: []};
  },
  summary: (p, d) => d.fields.map((f) => `${f[0]}=${f[2]}`).join(', '),
  render: (p, d, api) => h('div', null,
    h('table.tbl', null, h('tbody', null, d.fields.map(([n, t, v]) =>
      h('tr', null, h('td.mono', null, n), h('td.mono.muted', null, t), h('td.mono', null, v))))),
    d.refs.length ? h('div.refs-h', null, 'Referenced by') : null,
    d.refs.map(([cls, field, note]) => h('div.ref', {onclick: () => api.zoom({kind: 'class', value: cls}),
      onmousemove: (e) => api.tip(e, `<b>${cls}</b>.${field}`), onmouseleave: api.untip},
    h('span.pkg', null, pkgOf(cls)), shortCls(cls), h('span.mono', null, '.' + field), h('span.muted', null, ' · ' + note),
    h('span.wc-z', null, '⤵')))),
};

// ---------------------------------------------------------------------------
// State.

let S;
let MODE = null;          // set while a context-menu item runs (attach / newinv)

function blankState() {
  return {
    session: 'Dec 7 · feed scroll regression',
    traces: [
      {id: 'T1', name: 'com.example.app v1.4.2', meta: `${M.TRACE.duration} · 6 heap dumps · heapprofd`, file: M.TRACE.file},
      {id: 'T2', name: 'com.example.app v1.4.3-rc1', meta: '2m 05s · 6 heap dumps · heapprofd', file: 'memscope_com.example.app_2026-12-09.pftrace'},
    ],
    invs: {}, order: [], active: null, levels: {}, views: {}, chat: {}, nid: 1,
    focus: true, ctx: null, busy: false, showLog: false, undo: [], toast: null, flash: new Set(), suggest: {},
  };
}

function nid(p) {
  return p + (S.nid++);
}

function newInv(title, opts = {}) {
  const inv = {id: nid('I'), title, status: 'open', traces: opts.traces || ['T1'], summary: '', origin: opts.origin || null, root: null};
  S.invs[inv.id] = inv;
  S.order.push(inv.id);
  S.chat[inv.id] = [];
  if (!opts.noRoot) inv.root = newLevel(inv, {kind: 'overview', value: M.TRACE.process}, null, 'you').id;
  return inv;
}

function newLevel(inv, subject, parent, by, via) {
  const l = {id: nid('L'), inv: inv.id, parent: parent ? parent.id : null, subject: {...subject}, views: [],
    children: [], sel: -1, scope: null, collapsed: false, keepOpen: false, by, via: via || null};
  S.levels[l.id] = l;
  for (const [kind, params] of defaultViews(subject)) addView(l, kind, params, by === 'agent' ? 'agent' : 'auto');
  return l;
}

function addView(level, kind, params, by, atTop) {
  const v = {id: nid('v'), kind, params: {...params}, by, ui: {}};
  S.views[v.id] = v;
  if (atTop) level.views.unshift(v.id);
  else level.views.push(v.id);
  return v;
}

function addNote(level, text, by, finding) {
  // Notes go first in a level: they say why the level is here.
  const v = addView(level, 'note', {text, finding: !!finding}, by, false);
  level.views.splice(level.views.indexOf(v.id), 1);
  const firstNonNote = level.views.findIndex((id) => S.views[id].kind !== 'note');
  level.views.splice(firstNonNote < 0 ? level.views.length : firstNonNote, 0, v.id);
  return v;
}

function noteOnce(level, text, by, finding) {
  const dup = level.views.map((id) => S.views[id]).find((v) => v.kind === 'note' && v.by === by && v.params.finding === !!finding);
  return dup || addNote(level, text, by, finding);
}

const inv = () => S.invs[S.active];
const L = (id) => S.levels[id];

function pathOf(invObj) {
  const out = [];
  let l = invObj && invObj.root ? L(invObj.root) : null;
  while (l) {
    out.push(l);
    l = l.sel >= 0 ? L(l.children[l.sel]) : null;
  }
  return out;
}
function depthOf(level) {
  let d = 0;
  for (let l = level; l.parent; l = L(l.parent)) d++;
  return d;
}
function effScope(level) {
  for (let l = level; l; l = l.parent ? L(l.parent) : null) if (l.scope != null) return l.scope;
  return LAST_DUMP;
}
function childOf(level) {
  return level.sel >= 0 ? L(level.children[level.sel]) : null;
}
function subtreeSize(level) {
  let n = 1;
  for (let c = childOf(level); c; c = childOf(c)) n++;
  return n;
}

function snapshot() {
  S.undo.push(JSON.stringify({invs: S.invs, order: S.order, active: S.active, levels: S.levels, views: S.views, nid: S.nid}));
  if (S.undo.length > 40) S.undo.shift();
}
function undo() {
  const s = S.undo.pop();
  if (!s) return;
  Object.assign(S, JSON.parse(s));
  S.toast = null;
  render();
}

// ---------------------------------------------------------------------------
// Canvas operations. The human (clicks), Jump and the assistant all use these.

function zoomFrom(level, subj, opts = {}) {
  if (!subj) return null;
  if (subjKey(level.subject) === subjKey(subj)) {
    flash(level.id);
    return level;
  }
  if (!opts.quiet && !opts.noSnap) snapshot();
  const hadChild = childOf(level);
  const idx = level.children.findIndex((id) => subjKey(L(id).subject) === subjKey(subj));
  let child;
  if (idx >= 0) {
    level.sel = idx;
    child = L(level.children[idx]);
    child.collapsed = false;
  } else {
    child = newLevel(inv(), subj, level, opts.by || 'you', opts.via);
    level.children.push(child.id);
    level.sel = level.children.length - 1;
  }
  if (opts.view) ensureView(child, opts.view.kind, opts.view.params, opts.by || 'you');
  autoCollapse(depthOf(child));
  if (opts.quiet) return child;
  S.toast = null;
  if (hadChild && hadChild !== child) {
    const n = subtreeSize(hadChild);
    S.toast = {kind: 'version', level: level.id, prev: hadChild.id,
      msg: `Zoomed into ${subjLabel(subj)}. Your previous path below L${depthOf(level)} (${subjLabel(hadChild.subject)}${n > 1 ? ` + ${n - 1} more level${n > 2 ? 's' : ''}` : ''}) is kept: ‹ › on the connector switches between the ${level.children.length} versions.`};
  }
  flash(child.id);
  render();
  scrollToLevel(child.id);
  return child;
}

function ensureView(level, kind, params, by) {
  const same = level.views.map((id) => S.views[id]).find((v) => v.kind === kind &&
    JSON.stringify(v.params) === JSON.stringify({...v.params, ...params}));
  if (same) return same;
  return addView(level, kind, params, by);
}

function autoCollapse(newDepth) {
  if (!S.focus) return;
  pathOf(inv()).forEach((l, d) => {
    if (d <= newDepth - 2 && !l.keepOpen) l.collapsed = true;
    if (d >= newDepth - 1) l.collapsed = false;
  });
}

// "Another view of the same subject widens the level; a different subject
// zooms." If the view's subject is already on the path, it goes there.
function placeView(level, kind, params, by, via) {
  const subj = naturalSubject(kind, params);
  if (!subj) return addToLevel(level, kind, params, by);
  const onPath = pathOf(inv()).find((l) => subjKey(l.subject) === subjKey(subj));
  if (onPath) return addToLevel(onPath, kind, params, by);
  return zoomFrom(level, subj, {by, via, view: {kind, params}});
}

function addToLevel(level, kind, params, by, opts = {}) {
  if (!opts.quiet) snapshot();
  const v = ensureView(level, kind, params, by);
  level.collapsed = false;
  if (opts.quiet) return v;
  flash(v.id);
  render();
  scrollToView(v.id);
  return v;
}

function removeView(level, vid) {
  snapshot();
  level.views = level.views.filter((id) => id !== vid);
  S.toast = {kind: 'undo', msg: 'View removed from the canvas.'};
  render();
}

function pruneLevel(level) {
  const parent = L(level.parent);
  if (!parent) return;
  snapshot();
  parent.children.splice(parent.children.indexOf(level.id), 1);
  parent.sel = -1;  // the path now ends here; other versions stay listed under it
  S.toast = {kind: 'undo', msg: `Removed L${depthOf(level)} ${subjLabel(level.subject)} and everything below it.`};
  render();
}

function setScope(level, dump) {
  snapshot();
  const inherited = level.parent ? effScope(L(level.parent)) : LAST_DUMP;
  level.scope = dump === inherited && level.parent ? null : dump;
  if (!level.parent && dump === LAST_DUMP) level.scope = null;
  const below = subtreeSize(level) - 1;
  S.toast = {kind: 'undo', msg: `L${depthOf(level)} ${below ? `and the ${below} level${below > 1 ? 's' : ''} below it now show` : 'now shows'} dump ${dumpLabel(dump)}.`};
  render();
}

function pickVersion(level, idx) {
  level.sel = idx;
  const c = childOf(level);
  if (c) c.collapsed = false;
  S.toast = null;
  render();
  if (c) scrollToLevel(c.id);
}

// Copy the path root..upTo into a new investigation (views copied, not shared).
function forkInv(title, upTo, opts = {}) {
  const src = inv();
  const n = newInv(title, {traces: src.traces, origin: {inv: src.id, level: upTo.id, depth: depthOf(upTo)}, noRoot: true});
  let parent = null;
  for (const l of pathOf(src)) {
    const c = {...l, id: nid('L'), inv: n.id, parent: parent ? parent.id : null, children: [], sel: -1,
      subject: {...l.subject}, views: [], collapsed: l.id !== upTo.id && l.collapsed};
    S.levels[c.id] = c;
    for (const vid of l.views) {
      const v = S.views[vid];
      const cv = {...v, id: nid('v'), params: {...v.params}, ui: {}};
      S.views[cv.id] = cv;
      c.views.push(cv.id);
    }
    if (parent) {
      parent.children.push(c.id);
      parent.sel = 0;
    } else {
      n.root = c.id;
    }
    parent = c;
    if (l.id === upTo.id) break;
  }
  if (opts.moveSubtree) {
    const sub = L(opts.moveSubtree);
    const old = L(sub.parent);
    const cur = old.children[old.sel];
    old.children.splice(old.children.indexOf(sub.id), 1);
    old.sel = old.children.indexOf(cur);
    const reparent = (l) => {
      l.inv = n.id;
      l.children.forEach((id) => reparent(L(id)));
    };
    reparent(sub);
    sub.parent = parent.id;
    parent.children.push(sub.id);
    parent.sel = parent.children.length - 1;
  }
  return {inv: n, tip: parent};
}

function zoomInNewInv(level, subj, via) {
  if (!subj) return;
  snapshot();
  const {inv: n, tip} = forkInv(subjLabel(subj), level);
  S.active = n.id;
  zoomFrom(tip, subj, {by: 'you', via, noSnap: true});
  S.toast = {kind: 'undo', msg: `New investigation “${n.title}”: it starts with a copy of the path down to L${depthOf(tip)}.`};
  render();
}

function switchInv(id) {
  S.active = id;
  S.toast = null;
  S.ctx = null;
  render();
  $('#scroll').scrollTop = 0;
}

// Jump (⌘K): teleport to any subject, but build the levels to get there, so
// the breadcrumb is always meaningful. Existing levels are reused.
function jumpTo(subj, by = 'you') {
  const chain = chainOf(subj);
  let cur = L(inv().root);
  const created = [];
  const before = pathOf(inv());
  snapshot();
  for (let i = 1; i < chain.length; i++) {
    const s = chain[i];
    const last = i === chain.length - 1;
    const exists = cur.children.some((id) => subjKey(L(id).subject) === subjKey(s));
    cur = zoomFrom(cur, s, {quiet: true, by: last ? by : 'auto', via: last ? 'Jump' : 'Jump (filled in)'});
    if (!exists && !last) created.push(cur);
  }
  autoCollapse(depthOf(cur));
  // Levels Jump filled in are folded: they are there for the breadcrumb.
  created.forEach((l) => { l.collapsed = true; });
  // Like a click, leaving the current path keeps it as a version.
  const after = pathOf(inv());
  const k = before.findIndex((l, i) => after[i] !== l);
  S.toast = null;
  if (k > 0) {
    const fork = before[k - 1];
    const n = before.length - k;
    S.toast = {kind: 'version', level: fork.id, prev: before[k].id,
      msg: `Jumped to ${subjLabel(subj)}. Your previous path below L${k - 1} (${subjLabel(before[k].subject)}${n > 1 ? ` + ${n - 1} more level${n > 2 ? 's' : ''}` : ''}) is kept: ‹ › on the connector switches between versions.`};
  }
  flash(cur.id);
  render();
  scrollToLevel(cur.id);
  return cur;
}

function flash(id) {
  S.flash.add(id);
}

// ---------------------------------------------------------------------------
// The api adapter: how a widget talks to the canvas.

function viewTitle(v, level) {
  const def = V[v.kind];
  return def.title ? def.title(v.params, {scopeDump: effScope(level)}) : def.label;
}

function selToSubject(sel) {
  if (!sel) return null;
  if (sel.kind === 'class') return {kind: 'class', value: sel.value};
  if (sel.kind === 'object') return {kind: 'object', value: sel.value, cls: sel.cls};
  if (sel.kind === 'callsite') return {kind: 'callsite', value: sel.value};
  return null;
}

function childSelKey(level) {
  const c = childOf(level);
  if (!c) return null;
  const s = c.subject;
  return {class: 'class:', object: 'obj:', callsite: 'callsite:', category: 'category:'}[s.kind] + s.value;
}

const HINTS = {
  java_classes: 'Click a class to zoom into it',
  java_objects: 'Click an object to zoom into it',
  native_callsites: 'Click a callstack to zoom into it',
  native_flamegraph: 'Click a frame to zoom into that function · right-click for more',
  composition: 'Click to scope this level and every level below it to this dump',
};

function makeApi(v, level) {
  const via = viewTitle(v, level).split(' · ')[0];
  const api = {
    env: {scopeDump: effScope(level)},
    ui: v.ui,
    rerender: () => rerenderView(v.id),
    tip: (e, html) => showTip(e, html.replace(/<div class="tip-hint">[\s\S]*?<\/div>/, '') +
      (HINTS[v.kind] ? `<div class="tip-hint">${HINTS[v.kind]}</div>` : '')),
    untip: hideTip,
    menu: (e, items) => openMenu(e, adaptMenu(items)),
    select: (sel) => {
      if (MODE === 'attach') return attachCtx(sel);
      zoomFrom(level, selToSubject(sel), {by: 'you', via});
    },
    isSelected: (key) => childSelKey(level) === key,
    refine: (patch) => {
      if (patch.rootClass) return zoomFrom(level, {kind: 'package', value: patch.rootClass}, {by: 'you', via});
      if (patch.pivot) return zoomFrom(level, {kind: 'function', value: patch.pivot}, {by: 'you', via});
      if (patch.callstack) return zoomFrom(level, {kind: 'callsite', value: patch.callstack}, {by: 'you', via});
      if (patch.lib) return zoomFrom(level, {kind: 'lib', value: patch.lib}, {by: 'you', via});
      v.params = {...v.params, ...patch};
      rerenderView(v.id);
    },
    addCell: (kind, params) => placeView(level, kind, params, 'you', via),
    setScope: (d) => setScope(level, d),
    newLeadAsk: (sel) => zoomInNewInv(level, selToSubject(sel), via),
    gotoLead: () => {},
    zoom: (subj) => zoomFrom(level, subj, {by: 'you', via}),
    zoomFrame: (name) => {
      if (level.subject.kind === 'function' && level.subject.value === name) return;
      zoomFrom(level, {kind: 'function', value: name}, {by: 'you', via});
    },
  };
  return api;
}

// Widgets were written for the v2 notebook; re-word their menu items for the
// zoom canvas.
function adaptMenu(items) {
  return items.map((it) => {
    if (!it.label) return it;
    if (it.label.startsWith('Use as context')) {
      return {...it, icon: '✦', label: 'Attach to my next message', run: () => withMode('attach', it.run)};
    }
    if (it.label.startsWith('New lead about')) {
      return {...it, icon: '⇢', label: 'Zoom into it in a new investigation', run: it.run};
    }
    if (it.label.startsWith('Pivot on')) return {...it, icon: '⤵', label: it.label.replace('Pivot on', 'Zoom into function')};
    if (it.label.startsWith('Only callstack')) return {...it, icon: '⤵', label: it.label.replace('Only', 'Zoom into')};
    if (it.label.startsWith('Filter to') || it.label.startsWith('Only ')) return {...it, icon: '⤵', label: 'Zoom: ' + it.label.toLowerCase()};
    if (it.label === 'Show objects of this class') return {...it, icon: '⤵', label: 'Zoom into this class'};
    return it;
  });
}
function withMode(m, fn) {
  MODE = m;
  try {
    fn();
  } finally {
    MODE = null;
  }
}

function attachCtx(sel) {
  S.ctx = sel;
  renderConvo();
  $('#convo-input').focus();
}

// ---------------------------------------------------------------------------
// Tooltip & menu.

function showTip(e, html) {
  const t = $('#tip');
  t.innerHTML = html;
  t.style.display = 'block';
  const r = t.getBoundingClientRect();
  t.style.left = Math.min(e.clientX + 14, innerWidth - r.width - 8) + 'px';
  t.style.top = Math.min(e.clientY + 14, innerHeight - r.height - 8) + 'px';
}
function hideTip() {
  $('#tip').style.display = 'none';
}

function openMenu(e, items, title) {
  e.preventDefault();
  e.stopPropagation();
  hideTip();
  const m = $('#menu');
  m.replaceChildren(
    title ? h('div.menu-title', null, title) : null,
    ...items.map((it) => it.sep ? h('div.menu-sep') : it.head ? h('div.menu-title', null, it.head) :
      h('div.menu-item', {onclick: () => { closeMenu(); it.run(); }}, h('span.menu-icon', null, it.icon || ''), it.label)));
  m.style.display = 'block';
  const r = m.getBoundingClientRect();
  m.style.left = Math.min(e.clientX, innerWidth - r.width - 8) + 'px';
  m.style.top = Math.min(e.clientY, innerHeight - r.height - 8) + 'px';
}
function closeMenu() {
  $('#menu').style.display = 'none';
}

// ---------------------------------------------------------------------------
// Rendering.

function byBadge(by) {
  if (by === 'agent') return h('span.zby.agent', {title: 'Added by the assistant'}, '✦ assistant');
  if (by === 'auto') return null;
  return null;
}

function render() {
  renderSide();
  renderHead();
  renderCanvas();
  renderDepthbar();
  renderConvo();
  renderToast();
  setTimeout(() => S.flash.clear(), 1600);
}

function renderSide() {
  $('#sess').replaceChildren(h('div.sess-l', null, 'SESSION'), h('div.sess-n', null, S.session),
    h('div.sess-m', null, `${S.traces.length} traces · ${S.order.length} investigation${S.order.length === 1 ? '' : 's'}`));
  const used = new Set(S.order.flatMap((id) => S.invs[id].traces));
  $('#traces').replaceChildren(...S.traces.map((t) => h('div.ztrace', {class: used.has(t.id) ? '' : 'unused', title: t.file},
    h('span.zt-id', null, t.id), h('div', null, h('div.zt-n', null, t.name), h('div.zt-m', null, t.meta,
      used.has(t.id) ? '' : ' · not used yet')))),
  h('button.side-link', {onclick: () => notice('Adding traces is out of scope for this mock.')}, '+ add trace'));
  $('#invs').replaceChildren(...S.order.map((id) => {
    const iv = S.invs[id];
    const p = pathOf(iv);
    const nf = p.flatMap((l) => l.views.map((vid) => S.views[vid])).filter((v) => v.kind === 'note' && v.params.finding).length;
    return h('div.zinv', {class: id === S.active ? 'on' : '', onclick: () => switchInv(id)},
      h('div.zinv-t', null, h('span.sdot', {class: iv.status}, iv.status === 'confirmed' ? '✓' : iv.status === 'deadend' ? '✕' : '●'), iv.title),
      h('div.zinv-p', null, p.slice(1).map((l) => subjLabel(l.subject)).join(' › ') || 'overview'),
      h('div.zinv-m', null, iv.traces.map((t) => h('span.zt-chip', null, t)), nf ? h('span.zf', null, `★ ${nf}`) : null,
        iv.origin ? h('span.muted', null, `from ${S.invs[iv.origin.inv] ? S.invs[iv.origin.inv].title.slice(0, 18) + '…' : '?'} L${iv.origin.depth}`) : null));
  }));
}

function renderHead() {
  const iv = inv();
  const title = h('input.zi-title', {value: iv.title, title: 'Rename investigation'});
  title.addEventListener('change', () => { iv.title = title.value; renderSide(); });
  const status = h('select.status-sel', {onchange: (e) => { iv.status = e.target.value; renderSide(); }},
    [['open', '● open'], ['confirmed', '✓ confirmed'], ['deadend', '✕ dead end']].map(([v, l]) =>
      h('option', {value: v, selected: iv.status === v}, l)));
  $('#ihead').replaceChildren(h('div.zi-row', null,
    h('span.zi-ic', null, '◇'), title, status,
    h('span.zi-traces', null, iv.traces.map((t) => h('span.zt-chip.big', {title: S.traces.find((x) => x.id === t).name},
      t, ' ', S.traces.find((x) => x.id === t).name.split(' ').pop()))),
    iv.origin && S.invs[iv.origin.inv] ? h('a.zi-origin', {onclick: () => switchInv(iv.origin.inv)},
      `⇠ from “${S.invs[iv.origin.inv].title}” at L${iv.origin.depth}`) : null,
    h('span.grow'),
    h('button.zbtn', {onclick: openJump, title: 'Jump to any class, function, callstack, memory category… (⌘K)'}, '⌕ Jump to…', h('kbd', null, '⌘K'))));
}

function renderDepthbar() {
  const p = pathOf(inv());
  const items = [];
  p.forEach((l, d) => {
    if (d) items.push(h('span.db-sep', null, '›'));
    const alts = l.parent ? L(l.parent).children.length : 1;
    items.push(h('a.db-c', {'data-lid': l.id, onclick: () => { l.collapsed = false; render(); scrollToLevel(l.id); }},
      h('span.db-d', null, 'L' + d), h('span.db-k', null, KIND_CAPTION[l.subject.kind]), h('span.db-n', null, subjLabel(l.subject)),
      alts > 1 ? h('span.db-v', {title: `${alts} versions at this depth`}, '⑂') : null));
  });
  const focus = h('label.db-focus', {title: 'When you zoom in, fold the levels two or more above you to one line'},
    h('input', {type: 'checkbox', checked: S.focus, onchange: (e) => { S.focus = e.target.checked; if (S.focus) autoCollapse(p.length - 1); else p.forEach((l) => { l.collapsed = false; }); render(); }}),
    ' fold ancestors');
  $('#depthbar').replaceChildren(h('div.db-crumbs', null, items), h('span.grow'), focus);
  spy();
}

function renderCanvas() {
  const iv = inv();
  const p = pathOf(iv);
  const c = $('#canvas');
  const out = [renderSummary(iv, p)];
  p.forEach((l, d) => {
    if (d) out.push(renderConnector(L(l.parent), l, d));
    out.push(renderLevel(l, d, d === p.length - 1));
  });
  c.replaceChildren(...out);
}

function findingsOf(p) {
  const out = [];
  p.forEach((l, d) => l.views.forEach((vid) => {
    const v = S.views[vid];
    if (v.kind === 'note' && v.params.finding) out.push({v, l, d});
  }));
  return out;
}

function renderSummary(iv, p) {
  const fs = findingsOf(p);
  const sum = h('div.zs-text', {contenteditable: 'true', 'data-ph': 'What is this investigation about? Write it yourself, or ask the assistant to “tidy up and summarise”.'});
  sum.innerHTML = iv.summary || '';
  sum.addEventListener('blur', () => { iv.summary = sum.innerHTML.trim(); iv.summaryBy = 'you'; });
  return h('div.zsum', null,
    h('div.zs-h', null, h('span.eyebrow', null, 'SUMMARY'), iv.summaryBy === 'agent' ? byBadge('agent') : null,
      h('span.grow'), h('span.muted', null, `${p.length} level${p.length > 1 ? 's' : ''} deep · ${fs.length} finding${fs.length === 1 ? '' : 's'}`)),
    sum,
    fs.length ? h('div.zs-f', null, fs.map(({v, l, d}) => h('div.zs-fi', {onclick: () => scrollToView(v.id)},
      h('span.zs-star', null, '★'), h('span', {html: firstSentence(v.params.text)}),
      h('span.zs-at', null, `L${d} ${subjLabel(l.subject)}`)))) : null);
}

function refreshSummary() {
  const old = document.querySelector('.zsum');
  if (old) old.replaceWith(renderSummary(inv(), pathOf(inv())));
  renderSide();
}

function firstSentence(html) {
  const t = html.replace(/<[^>]+>/g, '');
  const m = t.match(/^(.{0,160}?\.)(\s|$)/);
  return m ? m[1] : t.slice(0, 140);
}

function renderConnector(parent, child, d) {
  const n = parent.children.length;
  const i = parent.sel;
  return h('div.zconn', {style: {'--d': Math.min(d, 5)}},
    h('span.zc-arrow', null, '⤵'),
    h('span', null, 'zoomed into ', h('b', null, subjLabel(child.subject))),
    child.via ? h('span.muted', null, ` · from ${child.via}`) : null,
    byBadge(child.by),
    n > 1 ? h('span.zc-ver', {title: parent.children.map((id, k) => `${k + 1}. ${subjLabel(L(id).subject)}`).join('\n')},
      h('button', {disabled: i === 0, onclick: () => pickVersion(parent, i - 1)}, '‹'),
      `${i + 1}/${n}`,
      h('button', {disabled: i === n - 1, onclick: () => pickVersion(parent, i + 1)}, '›')) : null);
}

function levelMenu(e, l, d) {
  const items = [
    {icon: l.collapsed ? '▾' : '▸', label: l.collapsed ? 'Expand' : 'Fold to one line', run: () => { l.collapsed = !l.collapsed; l.keepOpen = !l.collapsed; render(); }},
    {icon: '⇢', label: 'Copy the path down to here into a new investigation', run: () => {
      snapshot();
      const {inv: n} = forkInv(`${subjLabel(l.subject)} (copy)`, l);
      S.active = n.id;
      render();
    }},
  ];
  if (d) items.push({sep: true}, {icon: '✕', label: 'Remove this level and everything below', run: () => pruneLevel(l)});
  openMenu(e, items, `L${d} · ${subjLabel(l.subject)}`);
}

function addMenu(e, l) {
  const cat = catalog(l.subject);
  const have = new Set(l.views.map((id) => S.views[id]).map((v) => v.kind + JSON.stringify(v.params)));
  openMenu(e, [
    {head: `Another view of ${subjLabel(l.subject)}`},
    ...cat.map((c) => ({icon: V[c.kind].icon, label: c.label + (have.has(c.kind + JSON.stringify(c.params)) ? '  ✓' : ''),
      run: () => addToLevel(l, c.kind, c.params, 'you')})),
    {sep: true},
    {icon: '✎', label: 'Note', run: () => addHumanNote(l, false)},
    {icon: '★', label: 'Finding', run: () => addHumanNote(l, true)},
  ]);
}

function addHumanNote(l, finding) {
  snapshot();
  const v = addView(l, 'note', {text: '', finding}, 'you');
  S.editNote = v.id;
  render();
  scrollToView(v.id);
}

function renderLevel(l, d, isLast) {
  const env = {scopeDump: effScope(l)};
  const inheritedScope = l.parent ? effScope(L(l.parent)) : LAST_DUMP;
  const cls = `zlvl${l.collapsed ? ' folded' : ''}${S.flash.has(l.id) ? ' flash' : ''}`;
  const node = h('div.zl-node', null, 'L' + d);
  if (l.collapsed) {
    const c = childOf(l);
    return h('section', {class: cls, 'data-lid': l.id, style: {'--d': Math.min(d, 5)},
      onclick: () => { l.collapsed = false; l.keepOpen = true; render(); scrollToLevel(l.id); }},
    node,
    h('div.zl-strip', null,
      h('span.zl-kind', null, KIND_CAPTION[l.subject.kind]), h('b', null, subjLabel(l.subject)),
      h('span.muted', null, subjMetric(l.subject, env.scopeDump)),
      l.scope != null ? h('span.zl-scope-mini', null, `dump ${dumpLabel(l.scope)}`) : null,
      h('span.zl-nv', null, `${l.views.length} view${l.views.length === 1 ? '' : 's'}`),
      c ? h('span.zl-next', null, '⤵ ', subjLabel(c.subject)) : null,
      h('span.grow'), h('span.zl-expand', null, '▾ expand')));
  }
  const scopeSel = h('select', {onchange: (e) => setScope(l, +e.target.value)},
    M.DUMPS.map((x) => h('option', {value: x.idx, selected: env.scopeDump === x.idx},
      `${x.label}${l.parent && l.scope == null && x.idx === inheritedScope ? ' (inherited)' : ''}`)));
  const views = l.views.map((vid) => renderView(S.views[vid], l));
  return h('section', {class: cls, 'data-lid': l.id, style: {'--d': Math.min(d, 5)}},
    node,
    h('div.zl-card', null,
      h('div.zl-head', null,
        h('span.zl-kind', null, KIND_CAPTION[l.subject.kind]),
        h('span.zl-title', null, subjLabel(l.subject)),
        subjSub(l.subject) ? h('span.zl-sub', null, subjSub(l.subject)) : null,
        byBadge(l.by),
        h('span.grow'),
        h('span.zl-metric', null, subjMetric(l.subject, env.scopeDump)),
        h('label.scope-chip', {class: l.scope != null ? 'own' : '', title: l.parent ? 'Dump for this level and the levels below it (inherited from above unless set here)' : 'Dump for the whole canvas'}, 'dump ', scopeSel),
        h('button.zbtn.sm', {onclick: (e) => addMenu(e, l), title: 'Add another view of this subject, a note or a finding'}, '+ view'),
        h('button.zbtn.sm.icon', {onclick: (e) => levelMenu(e, l, d), title: 'Level actions'}, '⋯')),
      h('div.zl-views', null, views.length ? views : h('div.zl-empty', null, 'No views. Use “+ view”.')),
      isLast && l.children.length ? h('div.zl-alts', null, 'Earlier paths from here: ',
        l.children.map((id, k) => h('a', {onclick: () => pickVersion(l, k)}, '⤵ ' + subjLabel(L(id).subject)))) : null,
      isLast ? h('div.zl-hint', null, '⤵ Click a row, frame or card to zoom one level deeper · ',
        h('a', {onclick: openJump}, 'jump anywhere'), ' · “+ view” to look at ', h('b', null, subjLabel(l.subject)), ' another way') : null));
}

function renderView(v, l) {
  if (v.kind === 'note') return renderNote(v, l);
  const def = V[v.kind];
  const env = {scopeDump: effScope(l)};
  const api = makeApi(v, l);
  let body;
  try {
    body = def.render(v.params, def.data(v.params, env), api);
  } catch (err) {
    console.error(err);
    body = h('div.muted', null, '(mock) cannot render: ' + err.message);
  }
  const sqlOpen = v.ui.sql;
  return h('div.zv', {class: (HALF.has(v.kind) ? 'half' : 'full') + (S.flash.has(v.id) ? ' flash' : '') + (v.by === 'agent' ? ' agent' : ''), 'data-vid': v.id},
    h('div.zv-head', null,
      h('span.cell-icon', null, def.icon),
      h('span.zv-title', null, viewTitle(v, l)),
      byBadge(v.by),
      h('span.grow'),
      def.sql ? h('button.zv-b', {class: sqlOpen ? 'on' : '', title: 'Where this comes from', onclick: () => { v.ui.sql = !sqlOpen; rerenderView(v.id); }}, 'SQL') : null,
      h('button.zv-b', {title: 'Remove from the canvas', onclick: () => removeView(l, v.id)}, '×')),
    sqlOpen ? h('pre.sql-inline.zv-sql', null, def.sql(v.params, env)) : null,
    h('div.zv-body', null, body));
}

function renderNote(v, l) {
  const t = h('div.zn-text', {contenteditable: 'true', 'data-ph': v.params.finding ? 'What did you establish? Cite the views above it.' : 'Write a note…'});
  t.innerHTML = v.params.text;
  t.addEventListener('blur', () => {
    v.params.text = t.innerHTML.trim();
    if (!v.params.text && v.by === 'you') {
      l.views = l.views.filter((id) => id !== v.id);
      render();
    } else if (v.params.finding) {
      refreshSummary();
    }
  });
  if (S.editNote === v.id) {
    setTimeout(() => t.focus(), 30);
    S.editNote = null;
  }
  return h('div.zv.full.znote', {class: (v.params.finding ? 'zfind' : '') + (v.by === 'agent' ? ' agent' : '') + (S.flash.has(v.id) ? ' flash' : ''), 'data-vid': v.id},
    h('div.zn-head', null, h('span.eyebrow', {class: v.params.finding ? 'ok' : ''}, v.params.finding ? '★ FINDING' : 'NOTE'),
      v.by === 'agent' ? byBadge('agent') : h('span.zby', null, 'you'),
      h('span.grow'),
      h('button.zv-b', {title: v.params.finding ? 'Make it a plain note' : 'Promote to finding', onclick: () => { v.params.text = t.innerHTML; v.params.finding = !v.params.finding; render(); }}, v.params.finding ? '☆' : '★'),
      h('button.zv-b', {title: 'Remove', onclick: () => removeView(l, v.id)}, '×')),
    t);
}

function rerenderView(vid) {
  const el = document.querySelector(`[data-vid="${vid}"]`);
  if (!el) return;
  const l = pathOf(inv()).find((x) => x.views.includes(vid));
  if (l) el.replaceWith(renderView(S.views[vid], l));
}

function renderToast() {
  const t = S.toast;
  const el = $('#toast');
  if (!t) {
    el.classList.remove('on');
    return;
  }
  const btns = [];
  if (t.kind === 'version') {
    const level = L(t.level);
    btns.push(h('button.zbtn.sm', {onclick: () => pickVersion(level, level.children.indexOf(t.prev))}, 'Switch back'));
    btns.push(h('button.zbtn.sm', {onclick: () => {
      snapshot();
      const prev = L(t.prev);
      const {inv: n} = forkInv(subjLabel(prev.subject), level, {moveSubtree: prev.id});
      S.toast = {kind: 'plain', msg: `Moved it to a new investigation, “${n.title}”.`};
      render();
    }}, 'Move it to a new investigation'));
  }
  if (t.kind !== 'plain') btns.push(h('button.zbtn.sm', {onclick: undo}, 'Undo'));
  el.replaceChildren(h('span.zt-ic', null, t.kind === 'version' ? '⑂' : 'ⓘ'), h('span.zt-msg', null, t.msg), ...btns,
    h('button.zv-b', {onclick: () => { S.toast = null; renderToast(); }}, '×'));
  el.classList.add('on');
}

function notice(msg) {
  S.toast = {kind: 'plain', msg};
  renderToast();
}

function scrollToLevel(id) {
  requestAnimationFrame(() => {
    const el = document.querySelector(`[data-lid="${id}"].zlvl`);
    if (el) el.scrollIntoView({behavior: 'smooth', block: 'start'});
  });
}
function scrollToView(id) {
  requestAnimationFrame(() => {
    const el = document.querySelector(`[data-vid="${id}"]`);
    if (el) el.scrollIntoView({behavior: 'smooth', block: 'center'});
  });
}

// Scroll-spy: the breadcrumb shows which level you are looking at.
function spy() {
  const sc = $('#scroll');
  const top = sc.getBoundingClientRect().top + 70;
  let cur = null;
  document.querySelectorAll('section.zlvl').forEach((el) => {
    if (el.getBoundingClientRect().top <= top) cur = el.dataset.lid;
  });
  if (!cur) {
    const first = document.querySelector('section.zlvl');
    cur = first && first.dataset.lid;
  }
  if (sc.scrollTop + sc.clientHeight >= sc.scrollHeight - 4) {
    const all = document.querySelectorAll('section.zlvl');
    if (all.length) cur = all[all.length - 1].dataset.lid;
  }
  document.querySelectorAll('.db-c').forEach((c) => c.classList.toggle('cur', c.dataset.lid === cur));
}

// ---------------------------------------------------------------------------
// Jump palette.

function jumpEntries() {
  const out = [];
  for (const c of M.CATEGORIES) out.push({s: {kind: 'category', value: c.key}, t: 'memory'});
  out.push({s: {kind: 'package', value: 'com.example.app.'}, t: 'package'});
  for (const r of M.javaClassesAt(LAST_DUMP)) out.push({s: {kind: 'class', value: r.cls}, t: 'class', sub: pkgOf(r.cls)});
  for (const c of M.NATIVE_CALLSITES) out.push({s: {kind: 'callsite', value: c.key}, t: 'callstack', sub: c.fn});
  const fns = new Set();
  const walk = (n, d) => {
    if (d > 1 && !n.key && n.children) fns.add(n.name);
    (n.children || []).forEach((c) => walk(c, d + 1));
  };
  walk(M.NATIVE_TREE, 0);
  for (const f of fns) out.push({s: {kind: 'function', value: f}, t: 'function'});
  for (const lib of ['libhwui.so', 'libmandel.so', 'libsqlite.so', 'libminikin.so']) out.push({s: {kind: 'lib', value: lib}, t: 'library'});
  out.push({s: {kind: 'object', value: '0x12c4a040', cls: 'android.graphics.Bitmap'}, t: 'object', sub: '256×256 · feed thumbnail'});
  out.push({s: {kind: 'object', value: '0x13a00e10', cls: 'com.example.app.MainActivity'}, t: 'object', sub: 'mDestroyed=true'});
  return out;
}

let jumpSel = 0;
function openJump() {
  const box = $('#jump');
  const input = h('input.jump-in', {placeholder: 'Jump to a class, function, callstack, library, memory category…'});
  const list = h('div.jump-list');
  const all = jumpEntries();
  const onPath = new Set(pathOf(inv()).map((l) => subjKey(l.subject)));
  const draw = () => {
    const q = input.value.toLowerCase();
    const hits = all.filter((e) => !q || (subjLabel(e.s) + ' ' + (e.sub || '') + ' ' + e.t).toLowerCase().includes(q)).slice(0, 12);
    jumpSel = Math.min(jumpSel, Math.max(0, hits.length - 1));
    list.replaceChildren(...hits.map((e, i) => h('div.jump-it', {class: i === jumpSel ? 'on' : '', onclick: () => { closeJump(); jumpTo(e.s); }},
      h('span.jump-t', null, e.t), h('span.jump-n', null, subjLabel(e.s)), e.sub ? h('span.muted', null, e.sub) : null,
      h('span.grow'),
      h('span.jump-p', null, onPath.has(subjKey(e.s)) ? 'already on the canvas' : chainOf(e.s).map((s, k) => k === 0 ? 'L0' : subjLabel(s)).join(' › ')))));
    list.hits = hits;
  };
  input.addEventListener('input', () => { jumpSel = 0; draw(); });
  input.addEventListener('keydown', (e) => {
    if (e.key === 'ArrowDown') { jumpSel++; draw(); e.preventDefault(); }
    if (e.key === 'ArrowUp') { jumpSel = Math.max(0, jumpSel - 1); draw(); e.preventDefault(); }
    if (e.key === 'Enter' && list.hits[jumpSel]) { const s = list.hits[jumpSel].s; closeJump(); jumpTo(s); }
    if (e.key === 'Escape') closeJump();
  });
  box.replaceChildren(h('div.jump-box', null, input, list,
    h('div.jump-foot', null, 'Jumping still builds the levels in between, so the breadcrumb always says how you got here.')));
  box.classList.add('on');
  box.onclick = (e) => { if (e.target === box) closeJump(); };
  jumpSel = 0;
  draw();
  input.focus();
}
function closeJump() {
  $('#jump').classList.remove('on');
}

// ---------------------------------------------------------------------------
// Conversation: a few lines at the bottom. Scratch, not part of the canvas.

function renderConvo() {
  const msgs = S.chat[S.active] || [];
  const lastA = [...msgs].reverse().find((m) => m.who === 'agent');
  const log = $('#convo-log');
  log.classList.toggle('on', S.showLog);
  if (S.showLog) {
    log.replaceChildren(h('div.cl-h', null, h('span', null, 'Conversation'), h('span.muted', null, ' · scratch: it drives the canvas but is not part of it'),
      h('span.grow'), h('button.zv-b', {onclick: () => { S.showLog = false; renderConvo(); }}, '×')),
    ...(msgs.length ? msgs.map((m) => h('div.cl-m', {class: m.who}, h('span.cl-who', null, m.who === 'agent' ? '✦' : 'you'),
      h('span', {html: richText(m.text)}))) : [h('div.muted', null, 'Nothing yet.')]));
    wireRefs(log);
  }
  const last = $('#convo-last');
  const sug = S.suggest[S.active] || (msgs.length ? [] : ['Where is the memory going?', 'Why are bitmaps growing?']);
  if (S.busy) {
    last.replaceChildren(h('span.cv-busy', null, h('span.spin'), S.busy));
  } else {
    last.replaceChildren(...[
      lastA ? h('span.cv-a', {html: richText(lastA.text)}) : h('span.muted', null, 'The canvas is the record; this conversation is scratch. Build the canvas yourself, or ask the assistant to do it.'),
      sug.length ? h('span.cv-sug', null, sug.map((s) => h('button.chip', {onclick: () => send(s)}, s))) : null].filter(Boolean));
    wireRefs(last);
  }
  $('#convo-ctx').replaceChildren(S.ctx ? h('span.ctx-chip', null, '✦ ', S.ctx.label, h('a', {onclick: () => { S.ctx = null; renderConvo(); }}, ' ×')) : '');
  $('#convo-hist').textContent = S.showLog ? 'hide' : `history${msgs.length ? ' · ' + msgs.length : ''}`;
}

function richText(t) {
  return t.replace(/\[\[(L\d+)\]\]/g, (_, id) => {
    const l = L(id);
    if (!l) return '';
    const on = pathOf(inv()).includes(l);
    return `<a class="lref${on ? '' : ' off'}" data-ref="${id}">L${depthOf(l)} ${subjLabel(l.subject)}</a>`;
  }).replace(/\*\*(.+?)\*\*/g, '<b>$1</b>');
}
function wireRefs(root) {
  root.querySelectorAll('a.lref').forEach((a) => a.addEventListener('click', () => {
    const l = L(a.dataset.ref);
    if (!pathOf(inv()).includes(l)) return notice('That level is in another version of this canvas.');
    l.collapsed = false;
    render();
    scrollToLevel(l.id);
  }));
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

async function send(text) {
  text = text.trim();
  if (!text || S.busy) return;
  const iv = inv();
  const ctx = S.ctx;
  S.ctx = null;
  S.chat[iv.id].push({who: 'you', text: ctx ? `${text} [about ${ctx.label}]` : text});
  S.suggest[iv.id] = [];
  $('#convo-input').value = '';
  const steps = agentPlan(text, ctx);
  for (const st of steps) {
    if (st.busy) {
      S.busy = st.busy;
      renderConvo();
      await sleep(650);
    }
    st.run && st.run();
  }
  S.busy = false;
  renderConvo();
  renderSide();
}

function levelBySubj(kind, value) {
  return pathOf(inv()).find((l) => l.subject.kind === kind && l.subject.value === value);
}
function say(text, sug) {
  S.chat[S.active].push({who: 'agent', text});
  S.suggest[S.active] = sug || [];
}

// The scripted assistant. It only uses the canvas operations above, so its
// work shows up exactly like the human's, marked ✦.
function agentPlan(text, ctx) {
  const q = text.toLowerCase();
  const root = () => L(inv().root);
  if (/tidy|clean|organi[sz]e|summari[sz]e|sort/.test(q)) {
    return [{busy: 'Reading the canvas…'}, {busy: 'Folding, ordering, summarising…', run: () => {
      snapshot();
      const p = pathOf(inv());
      p.forEach((l, d) => { l.collapsed = d < p.length - 1; l.keepOpen = false; });
      const fs = findingsOf(p);
      const iv = inv();
      iv.summary = fs.length ?
        `<b>${fs.length} finding${fs.length > 1 ? 's' : ''}</b> so far. ` + fs.map((f) => firstSentence(f.v.params.text)).join(' ') +
          ` The path below shows how we got there, from the whole trace (L0) down to <b>${subjLabel(p[p.length - 1].subject)}</b>.` :
        `Exploring <b>${subjLabel(p[p.length - 1].subject)}</b>; no finding yet. Path: ${p.map((l) => subjLabel(l.subject)).join(' › ')}.`;
      iv.summaryBy = 'agent';
      say(`Tidied up: folded L0–L${p.length - 2} to one line each, kept **${subjLabel(p[p.length - 1].subject)}** open, and wrote the summary at the top. Undo is in the toast.`, []);
      S.toast = {kind: 'undo', msg: 'The assistant folded levels and wrote the summary.'};
      render();
      $('#scroll').scrollTop = 0;
    }}];
  }
  if (/tile|render|deeper|dig/.test(q)) {
    return [
      {busy: 'Zooming into mandel::TileRenderer::render…', run: () => {
        let nat = levelBySubj('category', 'native') || jumpTo({kind: 'category', value: 'native'}, 'agent');
        const fn = zoomFrom(nat, {kind: 'function', value: 'mandel::TileRenderer::render'}, {by: 'agent', via: 'Native heap flamegraph'});
        S._fn = fn;
      }},
      {busy: 'Zooming into callstack #1234…', run: () => {
        const cs = zoomFrom(S._fn, {kind: 'callsite', value: 'tile'}, {by: 'agent', via: 'TileRenderer::render flamegraph'});
        noteOnce(cs, 'TileRenderer::allocBuffer makes <b>182 allocations of exactly 1 MiB</b> and frees none of them: one per rendered tile, growing <b>1.4 MB/s</b>. <code>render()</code> takes the buffer and never releases it.', 'agent', true);
        flash(cs.id);
        render();
        scrollToLevel(cs.id);
        say(`Two levels deeper: [[${S._fn.id}]] and [[${cs.id}]]. Every allocation there is exactly 1 MiB and none is freed, so I added a finding.`,
          ['Tidy up and summarise', 'Why are bitmaps growing?']);
      }},
    ];
  }
  if (/path|root|retain|one bitmap|who holds/.test(q)) {
    return [{busy: 'Finding the path to the GC root…', run: () => {
      let cls = levelBySubj('class', 'android.graphics.Bitmap') || jumpTo({kind: 'class', value: 'android.graphics.Bitmap'}, 'agent');
      const ob = zoomFrom(cls, {kind: 'object', value: '0x12c4a040', cls: 'android.graphics.Bitmap'}, {by: 'agent', via: 'Bitmap objects'});
      noteOnce(ob, 'All 1,214 bitmaps share this path: <code>ImageCache.sInstance → mCache</code>, an <code>LruCache</code> sized by <b>entry count (2000)</b>, not bytes. The cache never evicts, so 256×256 thumbnails pile up.', 'agent', true);
      render();
      scrollToLevel(ob.id);
      say(`Zoomed into one bitmap: [[${ob.id}]]. Its path to the GC root explains all of them, so it is a finding.`, ['Tidy up and summarise']);
    }}];
  }
  if (/bitmap|java|image/.test(q)) {
    return [{busy: 'Zooming into Java heap › Bitmap…', run: () => {
      const cls = jumpTo({kind: 'class', value: 'android.graphics.Bitmap'}, 'agent');
      noteOnce(cls, 'Bitmap objects are tiny on the Java heap, but they hold <b>300 MB of native pixels</b>, ×7.6 since dump #1. 84% are 256×256 feed thumbnails.', 'agent');
      render();
      scrollToLevel(cls.id);
      say(`Bitmaps are small Java objects holding big native buffers: [[${cls.id}]]. Want me to find who keeps them alive?`, ['Who holds one bitmap alive?', 'Dig into TileRenderer']);
    }}];
  }
  if (/where|grow|memory|why|leak/.test(q)) {
    return [{busy: 'Reading L0…'}, {busy: 'Zooming into Native heap…', run: () => {
      const nat = zoomFrom(root(), {kind: 'category', value: 'native'}, {by: 'agent', via: 'Where is the memory'});
      noteOnce(nat, `Native is <b>${fmtMB(M.COMPOSITION.native[5] - M.COMPOSITION.native[0], true)}</b> of the ${fmtMB(M.totalAt(5) - M.totalAt(0), true)} growth (85%). Two callstacks hold 96% of it: <code>Bitmap::allocateHeapBitmap</code> (bitmap pixels) and <code>TileRenderer::allocBuffer</code>.`, 'agent');
      render();
      scrollToLevel(nat.id);
      say(`Most of the growth is native. I zoomed into [[${nat.id}]] and left a note there. Two leads: the tile renderer, or bitmap pixels.`,
        ['Dig into TileRenderer', 'Why are bitmaps growing?']);
    }}];
  }
  return [{busy: 'Thinking…', run: () => say('(mock) This scripted assistant only knows a few prompts. Try one of these:',
    ['Where is the memory going?', 'Dig into TileRenderer', 'Why are bitmaps growing?', 'Who holds one bitmap alive?', 'Tidy up and summarise'])}];
}

// ---------------------------------------------------------------------------
// Demo state: what a session looks like after ~20 minutes.

function buildDemo() {
  S = blankState();
  // I1: the human looked at the Java heap first, then went back to L0 and
  // zoomed into Native instead (so L1 has two versions). The assistant went
  // deeper from there.
  const a = newInv('Why does PSS grow by 540 MB?');
  S.active = a.id;
  const r = L(a.root);
  addNote(r, 'Scrolling the feed for 2 minutes: PSS goes from 618 MB to 1.16 GB and never comes down. Repro: <code>adb shell am start … --feed-autoscroll</code>.', 'you');
  const java = zoomFrom(r, {kind: 'category', value: 'java'}, {quiet: true, via: 'Where is the memory'});
  addNote(java, 'Java heap only grew +60 MB: not the main story.', 'you');
  const nat = zoomFrom(r, {kind: 'category', value: 'native'}, {quiet: true, via: 'Where is the memory'});
  addNote(nat, `Native is <b>+460 MB</b> of the +542 MB growth (85%). Two callstacks hold 96% of it: <code>Bitmap::allocateHeapBitmap</code> (bitmap pixels) and <code>TileRenderer::allocBuffer</code>.`, 'agent');
  const fn = zoomFrom(nat, {kind: 'function', value: 'mandel::TileRenderer::render'}, {quiet: true, by: 'agent', via: 'Native heap flamegraph'});
  addNote(fn, 'Started after the tile-cache refactor? Check with the rendering team.', 'you');
  const cs = zoomFrom(fn, {kind: 'callsite', value: 'tile'}, {quiet: true, by: 'agent', via: 'TileRenderer::render flamegraph'});
  addNote(cs, 'TileRenderer::allocBuffer makes <b>182 allocations of exactly 1 MiB</b> and frees none of them: one per rendered tile, growing <b>1.4 MB/s</b>. <code>render()</code> takes the buffer and never releases it.', 'agent', true);
  a.summary = '<b>Tile buffers leak in native code</b>: <code>TileRenderer::render</code> never frees its 1 MiB buffer (182 MB by dump #6). Bitmaps are the other half of native growth: split into their own investigation.';
  a.summaryBy = 'you';
  S.chat[a.id] = [
    {who: 'you', text: 'where is the memory going?'},
    {who: 'agent', text: `Most of the growth is native. I zoomed into [[${nat.id}]] and left a note there. Two leads: the tile renderer, or bitmap pixels.`},
    {who: 'you', text: 'dig into the tile renderer'},
    {who: 'agent', text: `Two levels deeper: [[${fn.id}]] and [[${cs.id}]]. Every allocation there is exactly 1 MiB and none is freed, so I added a finding.`},
  ];
  S.suggest[a.id] = ['Tidy up and summarise', 'Why are bitmaps growing?'];

  // I2: bitmaps, built by hand: L0 › Java heap › Bitmap › one object.
  const b = newInv('Bitmaps retained by ImageCache', {origin: {inv: a.id, level: r.id, depth: 0}});
  S.active = b.id;
  b.status = 'confirmed';
  const bj = zoomFrom(L(b.root), {kind: 'category', value: 'java'}, {quiet: true, via: 'Where is the memory'});
  const bc = zoomFrom(bj, {kind: 'class', value: 'android.graphics.Bitmap'}, {quiet: true, via: 'Java heap by class'});
  addNote(bc, 'Tiny on the Java heap, but <b>300 MB of native pixels</b>. 84% are 256×256 thumbnails.', 'you');
  const bo = zoomFrom(bc, {kind: 'object', value: '0x12c4a040', cls: 'android.graphics.Bitmap'}, {quiet: true, via: 'Bitmap objects'});
  addNote(bo, 'All 1,214 bitmaps share this path: <code>ImageCache.sInstance → mCache</code>, an <code>LruCache</code> sized by <b>entry count (2000)</b>, not bytes.', 'you', true);
  b.summary = 'ImageCache’s LruCache is bounded by entries, not bytes: fix by overriding <code>sizeOf()</code>.';
  b.summaryBy = 'you';

  // I3: fresh, only L0.
  const c = newInv('Does v1.4.3-rc1 fix it?', {traces: ['T1', 'T2']});
  addNote(L(c.root), 'Comparing two traces is a future milestone: for now this investigation only has notes.', 'you');

  S.active = a.id;
  S.undo = [];
}

function blankSession() {
  S = blankState();
  const a = newInv('Untitled investigation');
  S.active = a.id;
}

// ---------------------------------------------------------------------------
// Wiring.

function init() {
  if (/[?&]empty\b/.test(location.search)) blankSession();
  else buildDemo();
  render();
  $('#scroll').addEventListener('scroll', spy, {passive: true});
  $('#convo-input').addEventListener('keydown', (e) => { if (e.key === 'Enter') send(e.target.value); });
  $('#convo-hist').addEventListener('click', () => { S.showLog = !S.showLog; renderConvo(); });
  $('#btn-inv').addEventListener('click', () => {
    snapshot();
    const n = newInv('Untitled investigation');
    S.active = n.id;
    render();
  });
  $('#btn-demo').addEventListener('click', () => { buildDemo(); render(); });
  $('#btn-empty').addEventListener('click', () => { blankSession(); render(); });
  document.addEventListener('click', (e) => { if (!e.target.closest('#menu')) closeMenu(); });
  document.addEventListener('keydown', (e) => {
    if ((e.metaKey || e.ctrlKey) && e.key === 'k') { e.preventDefault(); openJump(); }
    if ((e.metaKey || e.ctrlKey) && e.key === 'z' && !e.target.closest('[contenteditable],input')) { e.preventDefault(); undo(); }
    if (e.key === 'Escape') { closeMenu(); closeJump(); }
  });
  window.__S = () => S;
}

init();
})();
