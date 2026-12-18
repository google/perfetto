// Memscope mock v4: sessions, snapshots and step paths.
//
//   Session        opened traces + a flat list of investigations. Auto-named
//                  from the files; the assistant keeps its description current.
//   Snapshot       the unit of data: (trace, process, timestamp). A scope is
//                  snapshot A, optionally compared with snapshot B, from the
//                  same trace or another one: same experience either way.
//   Investigation  a scope + a path of STEPS, from Overview down to one
//                  object or callstack. The canvas shows the path; the
//                  sidebar shows the path, where you can go deeper from the
//                  step in focus, and its alternatives (siblings).
//   Grand view     every investigation and every step visited, on one screen.
//
// Navigation is browser-like: going somewhere else from an earlier step
// replaces the steps below it, and the old ones are kept (‹ 1/2 ›).

(() => {
'use strict';

const M = window.MOCK;
const {h, fmtMB, fmtN, shortCls, pkgOf, swatch} = window.UI;
const $ = (s) => document.querySelector(s);

// ---------------------------------------------------------------------------
// Traces, processes, snapshots.

const APP = 'com.example.app';
const MEDIA = 'com.example.app:media';
const TRACES = [
  {id: 'T1', label: 'v1.4.2', file: 'memscope_com.example.app_2026-12-07.pftrace', when: 'Dec 7, 14:02', dur: '2m 10s', device: 'Pixel 9 · Android 17'},
  {id: 'T2', label: 'v1.4.3-rc1', file: 'memscope_com.example.app_2026-12-09.pftrace', when: 'Dec 9, 11:15', dur: '2m 05s', device: 'Pixel 9 · Android 17'},
];
const PROCS = [APP, MEDIA];
const TIMES = {T1: [0, 22, 48, 74, 102, 130], T2: [0, 21, 47, 73, 100, 125]};
const fmtT = (s) => `${Math.floor(s / 60)}:${String(s % 60).padStart(2, '0')}`;

const SNAPS = [];
for (const tr of TRACES) {
  for (const proc of PROCS) {
    const idx = proc === APP ? [0, 1, 2, 3, 4, 5] : [0, 5];
    idx.forEach((i, k) => SNAPS.push({id: `${tr.id}.${proc === APP ? 'a' : 'm'}${k + 1}`, trace: tr.id, proc, i, n: k + 1,
      t: TIMES[tr.id][i], label: `${tr.id} #${k + 1} · ${fmtT(TIMES[tr.id][i])}`}));
  }
}
const SN = Object.fromEntries(SNAPS.map((s) => [s.id, s]));
const snapsOf = (trace, proc) => SNAPS.filter((s) => s.trace === trace && s.proc === proc);
const traceOf = (id) => TRACES.find((t) => t.id === id);
const procShort = (p) => p === APP ? 'app' : 'media';

// ---------------------------------------------------------------------------
// Data per snapshot (in the product: trace processor queries).

const CATS = M.CATEGORIES;
const CAT_LABEL = {native: 'Native memory', java: 'Java memory', graphics: 'Graphics', code: 'Code', stack: 'Stacks', other: 'Other'};
const CS = Object.fromEntries(M.NATIVE_CALLSITES.map((c) => [c.key, c]));
const CALLSTACK_ID = {bitmap: 1187, tile: 1234, sqlite: 1301, skia: 1342, other: 1377};

function comp(s) {
  if (s.proc === MEDIA) return {native: 18 + s.i * 0.3, java: 14 + s.i * 0.1, graphics: 3, code: 34, stack: 2, other: 5};
  const o = {};
  for (const c of CATS) o[c.key] = M.COMPOSITION[c.key][s.i];
  if (s.trace === 'T2') o.native -= CS.tile.series[s.i] - (s.i ? 1 : 0);
  return o;
}
const total = (s) => Object.values(comp(s)).reduce((a, b) => a + b, 0);

function callsites(s) {
  return M.NATIVE_CALLSITES.map((c) => {
    let v = c.series[s.i];
    let allocs = Math.round(c.allocs * (s.i / 5));
    if (s.trace === 'T2' && c.key === 'tile') {
      v = s.i ? 1 : 0;
      allocs = s.i ? 1 : 0;
    }
    if (s.proc === MEDIA) {
      v = 0.3 + v * 0.01;
      allocs = Math.round(allocs * 0.02) + 3;
    }
    return {...c, v, allocs};
  });
}

function classes(s) {
  const rows = M.javaClassesAt(s.i + 1).map((r) => ({...r, ret: r.retained + r.retained_native}));
  if (s.proc !== MEDIA) return rows;
  return M.javaClassesAt(1).map((r) => ({...r, count: Math.round(r.count * 0.04) + 1, shallow: r.shallow * 0.04,
    retained: r.retained * 0.04, retained_native: r.retained_native * 0.01, ret: r.retained * 0.04 + r.retained_native * 0.01}));
}
const classRow = (s, cls) => classes(s).find((r) => r.cls === cls) || {cls, count: 0, ret: 0, shallow: 0};

function objects(cls, s) {
  const rows = M.javaObjects(cls, s.proc === MEDIA ? 1 : s.i + 1);
  const out = s.proc === MEDIA ? rows.slice(0, 4) : [...rows];
  out.total = s.proc === MEDIA ? out.length : rows.total;
  return out;
}

function scaleTree(n, f) {
  return {...n, size: n.size * f, children: n.children && n.children.map((c) => scaleTree(c, f))};
}
function tree(s) {
  const v = Object.fromEntries(callsites(s).map((c) => [c.key, c.v]));
  const ratio = {'ImageDecoder-pool': v.bitmap / 260, 'TileWorker-*': v.tile / 182, main: (v.sqlite + v.other) / 12, RenderThread: v.skia / 6};
  const kids = M.NATIVE_TREE.children.map((c) => scaleTree(c, ratio[c.name]));
  return {name: 'all', size: kids.reduce((a, c) => a + c.size, 0), children: kids};
}
function pivotOn(root, name) {
  const hits = [];
  const walk = (n) => {
    if (n !== root && n.name === name) {
      hits.push(n);
      return;
    }
    (n.children || []).forEach(walk);
  };
  walk(root);
  if (!hits.length) return {name, size: 0, children: []};
  return {name, size: hits.reduce((a, x) => a + x.size, 0), key: hits[0].key, children: hits.flatMap((x) => x.children || [])};
}
function keysUnder(node) {
  const out = new Set();
  const walk = (n) => {
    if (n.key) out.add(n.key);
    (n.children || []).forEach(walk);
  };
  walk(node);
  return [...out];
}
function stackOf(key) {
  const path = [];
  const walk = (n, acc) => {
    if (n.key === key) {
      path.push(...acc, n.name);
      return true;
    }
    return (n.children || []).some((c) => walk(c, [...acc, n.name]));
  };
  M.NATIVE_TREE.children.some((c) => walk(c, []));
  return path;
}
function smaps(s, cat) {
  const c = comp(s);
  return M.smapsAt(6).filter((m) => !cat || m.cat === cat).map((m) => {
    const f = c[m.cat] / M.COMPOSITION[m.cat][5];
    return {...m, pss: m.pss * f, rss: m.rss * f};
  });
}

// ---------------------------------------------------------------------------
// Step kinds: what a step shows, and where you can go from it.

const shortFn = (f) => f.includes('::') ? f.split('::').slice(-2).join('::') : f;

const KINDS = {
  overview: {label: () => 'Overview', cap: 'session', cards: ['timeline', 'trace_kpis', 'breakdown', 'composition']},
  java: {label: () => 'Java memory', cap: 'memory', cards: ['java_kpis', 'java_reach', 'top_retained', 'top_count', 'top_shallow', 'top_objects', 'next']},
  native: {label: () => 'Native memory', cap: 'memory', cards: ['native_kpis', 'threads', 'next']},
  maps: {label: (a) => a ? CAT_LABEL[a] : 'Memory maps', cap: 'memory', cards: ['maps_table']},
  classes: {label: () => 'Classes', cap: 'java', cards: ['classes_table']},
  dominators: {label: () => 'Dominators', cap: 'java', cards: ['dominators']},
  bitmaps: {label: () => 'Bitmaps', cap: 'java', cards: ['bitmap_hist', 'next']},
  class: {label: (a) => 'Class ' + shortCls(a), cap: 'class', cards: ['class_trend', 'instances']},
  instance: {label: (a) => `${shortCls(a.split('|')[0])} ${a.split('|')[1]}`, cap: 'object', cards: ['fields', 'gc_path']},
  retainers: {label: (a) => 'Who retains ' + shortCls(a), cap: 'class', cards: ['retainers']},
  flamegraph: {label: () => 'Flamegraph', cap: 'native', cards: ['flame']},
  callsites: {label: () => 'Allocation sites', cap: 'native', cards: ['callsites_table']},
  libraries: {label: () => 'Libraries', cap: 'native', cards: ['libs_table']},
  lib: {label: (a) => a, cap: 'library', cards: ['callsites_table']},
  function: {label: (a) => shortFn(a), cap: 'function', cards: ['flame', 'callstacks_under']},
  callstack: {label: (a) => `#${CALLSTACK_ID[a]} ${shortFn(CS[a].fn).split('::').pop()}`, cap: 'callstack', cards: ['cs_trend', 'cs_sizes', 'cs_stack']},
};
const labelOf = (st) => KINDS[st.kind].label(st.arg);

// Options from a step: these are both the sidebar's "go deeper" list and the
// clickable things on the canvas. Siblings = options of the parent.
function optionsOf(st, sc) {
  const A = SN[sc.a];
  const B = sc.b ? SN[sc.b] : null;
  const dl = (va, vb) => vb === null || vb === undefined ? null : va - vb;
  const o = (kind, arg, metric, d, extra) => ({kind, arg, metric, d, ...extra});
  switch (st.kind) {
    case 'overview': {
      const ca = comp(A), cb = B ? comp(B) : null;
      const out = ['native', 'java'].map((k) => o(k, '', fmtMB(ca[k]), dl(ca[k], cb && cb[k])));
      for (const k of ['graphics', 'code', 'stack', 'other']) out.push(o('maps', k, fmtMB(ca[k]), dl(ca[k], cb && cb[k])));
      out.push(o('maps', '', fmtMB(total(A)), dl(total(A), B && total(B)), {note: 'all mappings'}));
      return out;
    }
    case 'java': return [
      o('classes', '', `${classes(A).length} classes`, null),
      o('dominators', '', 'biggest retainers', null),
      o('bitmaps', '', `${fmtN(classRow(A, 'android.graphics.Bitmap').count)} bitmaps`, null)];
    case 'native': return [
      o('flamegraph', '', fmtMB(tree(A).size) + ' unreleased', null),
      o('callsites', '', `${M.NATIVE_CALLSITES.length} sites`, null),
      o('libraries', '', '4 libraries', null)];
    case 'classes': case 'dominators': {
      let rows = classes(A).map((r) => ({...r, d: B ? r.ret - classRow(B, r.cls).ret : null}));
      if (st.kind === 'dominators') rows = rows.filter((r) => /ImageCache|MainActivity|FeedItem|LinkedTreeMap|DiskLruCache/.test(r.cls));
      rows.sort((a, b) => (b.d ?? b.ret) - (a.d ?? a.ret));
      return rows.map((r) => o('class', r.cls, `${fmtN(r.count)} · ${fmtMB(r.ret)}`, r.d));
    }
    case 'bitmaps': return [o('class', 'android.graphics.Bitmap', fmtN(classRow(A, 'android.graphics.Bitmap').count) + ' objects', null)];
    case 'class': {
      const objs = objects(st.arg, A).slice().sort((a, b) => (b.native_size + b.retained) - (a.native_size + a.retained));
      const out = [o('retainers', st.arg, 'all paths', null)];
      for (const r of objs.slice(0, 6)) out.push(o('instance', `${st.arg}|${r.id}`, r.detail, null));
      return out;
    }
    case 'instance': {
      const cls = st.arg.split('|')[0];
      return (FIELDS[cls] ? FIELDS[cls]({detail: '1×1 ', native_size: 0, id: '0x00000000'}).refs : []).map(([c]) => o('class', c, 'referrer', null));
    }
    case 'flamegraph': case 'function': {
      const root = st.kind === 'function' ? pivotOn(tree(A), st.arg) : tree(A);
      const out = [];
      const walk = (n, d) => {
        if (d > 0 && n.size > 0.5 && !out.some((x) => x.arg === n.name)) out.push(o('function', n.name, fmtMB(n.size), null));
        (n.children || []).forEach((c) => walk(c, d + 1));
      };
      walk(root, 0);
      out.sort((a, b) => parseFloat(b.metric) - parseFloat(a.metric));
      if (st.kind === 'function') {
        return [...keysUnder(root).map((k) => o('callstack', k, fmtMB(callsites(A).find((c) => c.key === k).v), null)), ...out.slice(0, 4)];
      }
      return out;
    }
    case 'callsites': case 'lib': return callsites(A).filter((c) => st.kind !== 'lib' || c.lib === st.arg)
      .sort((a, b) => b.v - a.v).map((c) => o('callstack', c.key, fmtMB(c.v), B ? c.v - callsites(B).find((x) => x.key === c.key).v : null));
    case 'libraries': {
      const libs = {};
      for (const c of callsites(A)) libs[c.lib] = (libs[c.lib] || 0) + c.v;
      return Object.entries(libs).sort((a, b) => b[1] - a[1]).map(([l, v]) => o('lib', l, fmtMB(v), null));
    }
  }
  return [];
}

// ---------------------------------------------------------------------------
// State.

let S;
const ST = (id) => S.steps[id];
const inv = () => S.invs[S.active];
const keyOf = (st) => `${st.kind}:${st.arg}`;

function blank() {
  return {screen: 'landing', session: null, invs: {}, order: [], active: null, steps: {}, nid: 1, chat: {},
    suggest: {}, toast: null, flash: new Set(), undo: [], busy: false, showLog: false, ctx: null, grand: false, userScrollUntil: 0};
}
const nid = (p) => p + (S.nid++);

function newSession(traceIds) {
  const trs = traceIds.map(traceOf);
  const now = new Date(2026, 11, 18, 10, 42);
  S.session = {
    title: `${APP} · ${trs.map((t) => t.label).join(' vs ')}`,
    when: now.toLocaleString('en-US', {month: 'short', day: 'numeric', hour: '2-digit', minute: '2-digit', hour12: false}),
    traces: traceIds,
    desc: `${trs.length} trace${trs.length > 1 ? 's' : ''} of ${APP} (${trs.map((t) => t.label).join(', ')}) on a ${trs[0].device}. Nothing investigated yet.`,
    descBy: 'agent', descAt: 0,
  };
}

function newInv(title, scope, opts = {}) {
  const iv = {id: nid('I'), title, auto: !!opts.auto, status: 'open', scope: {...scope}, root: null, focus: null,
    summary: '', summaryBy: null, origin: opts.origin || null};
  S.invs[iv.id] = iv;
  S.order.push(iv.id);
  S.chat[iv.id] = [];
  if (!opts.noRoot) {
    const r = newStep(iv, 'overview', '', null, 'you');
    iv.root = r.id;
    iv.focus = r.id;
  }
  return iv;
}

function newStep(iv, kind, arg, parent, by) {
  const st = {id: nid('s'), inv: iv.id, parent: parent ? parent.id : null, kind, arg, children: [], sel: -1,
    notes: [], hidden: [], by, collapsed: false, keepOpen: false, ui: {}, via: null};
  S.steps[st.id] = st;
  return st;
}

function pathOf(iv) {
  const out = [];
  for (let st = iv && iv.root ? ST(iv.root) : null; st; st = st.sel >= 0 ? ST(st.children[st.sel]) : null) out.push(st);
  return out;
}
const childOf = (st) => st.sel >= 0 ? ST(st.children[st.sel]) : null;
function depthOf(st) {
  let d = 0;
  for (let x = st; x.parent; x = ST(x.parent)) d++;
  return d;
}
function chainLen(st) {
  let n = 0;
  for (let c = st; c; c = childOf(c)) n++;
  return n;
}

function snapshot() {
  S.undo.push(JSON.stringify({invs: S.invs, order: S.order, active: S.active, steps: S.steps, nid: S.nid, session: S.session}));
  if (S.undo.length > 50) S.undo.shift();
}
function undo() {
  const u = S.undo.pop();
  if (!u) return;
  Object.assign(S, JSON.parse(u));
  S.toast = null;
  render();
}

// ---------------------------------------------------------------------------
// Navigation. Canvas clicks, the sidebar and the assistant all use go().

function go(from, kind, arg, opts = {}) {
  const iv = S.invs[from.inv];
  const key = `${kind}:${arg}`;
  if (keyOf(from) === key) return from;
  if (!opts.quiet && !opts.noSnap) snapshot();
  const prev = childOf(from);
  const idx = from.children.findIndex((id) => keyOf(ST(id)) === key);
  let c;
  if (idx >= 0) {
    from.sel = idx;
    c = ST(from.children[idx]);
  } else {
    c = newStep(iv, kind, arg, from, opts.by || 'you');
    c.via = opts.via || null;
    from.children.push(c.id);
    from.sel = from.children.length - 1;
  }
  c.collapsed = false;
  if (opts.why && !c.why) c.why = opts.why;
  iv.focus = c.id;
  foldAncestors(iv);
  autoTitle(iv);
  if (opts.quiet) return c;
  S.toast = null;
  if (prev && prev !== c) {
    const n = chainLen(prev);
    S.toast = {kind: 'version', step: from.id, prev: prev.id,
      msg: `Went to ${labelOf(c)} instead. Your previous path after ${labelOf(from)} (${labelOf(prev)}${n > 1 ? ` + ${n - 1} more` : ''}) is kept as a version.`};
  }
  S.flash.add(c.id);
  render();
  scrollToStep(c.id, 'auto');
  bgDescribe();
  return c;
}

// Earlier steps stay expanded: only the user folds a step (the fold button on
// its header, or its ⋯ menu), or the assistant when asked to tidy up. Going to
// a step makes sure it and its parent are open.
function foldAncestors(iv) {
  const p = pathOf(iv);
  const fd = p.findIndex((x) => x.id === iv.focus);
  p.forEach((x, d) => {
    if (d >= fd - 1) x.collapsed = false;
  });
}

function autoTitle(iv) {
  if (!iv.auto) return;
  const p = pathOf(iv);
  iv.title = p.length > 1 ? p.slice(1).slice(-2).map(labelOf).join(' › ') : 'New investigation';
}

function focusStep(st, scroll = true) {
  const iv = S.invs[st.inv];
  iv.focus = st.id;
  if (st.collapsed) {
    st.collapsed = false;
    st.keepOpen = true;
    renderCanvas();
  }
  renderSide();
  renderDepthbar();
  if (scroll) scrollToStep(st.id);
}

// Make a step (maybe in another version) the current path.
function selectPathTo(st) {
  for (let x = st; x.parent; x = ST(x.parent)) {
    const p = ST(x.parent);
    p.sel = p.children.indexOf(x.id);
  }
  S.invs[st.inv].focus = st.id;
  foldAncestors(S.invs[st.inv]);
  autoTitle(S.invs[st.inv]);
  S.toast = null;
}

function pickVersion(st, idx) {
  st.sel = idx;
  const c = childOf(st);
  S.toast = null;
  if (c) {
    S.invs[st.inv].focus = c.id;
    foldAncestors(S.invs[st.inv]);
  }
  autoTitle(S.invs[st.inv]);
  render();
  if (c) scrollToStep(c.id, 'auto');
}

function setScope(patch) {
  snapshot();
  const iv = inv();
  const sc = iv.scope;
  if (patch.proc && patch.proc !== sc.proc) {
    const near = (id) => {
      if (!id) return null;
      const s = SN[id];
      const cands = snapsOf(s.trace, patch.proc);
      return cands.reduce((best, x) => Math.abs(x.t - s.t) < Math.abs(best.t - s.t) ? x : best).id;
    };
    sc.a = near(sc.a);
    sc.b = near(sc.b);
    sc.proc = patch.proc;
  }
  if ('a' in patch) sc.a = patch.a;
  if ('b' in patch) sc.b = patch.b;
  if (sc.b === sc.a) sc.b = null;
  S.toast = {kind: 'undo', msg: `Every step of this investigation now shows ${scopeText(sc)}.`};
  render();
}
function scopeShort(sc) {
  const t = (id) => `${SN[id].trace} #${SN[id].n}`;
  return `${t(sc.a)}${sc.b ? ' vs ' + t(sc.b) : ''}${sc.proc === MEDIA ? ' · media' : ''}`;
}
function scopeText(sc) {
  return `${SN[sc.a].label}${sc.b ? ' vs ' + SN[sc.b].label : ''}${sc.proc === MEDIA ? ' (media)' : ''}`;
}

// Copy the path down to `upTo` into a new investigation.
function forkInv(upTo, title) {
  const src = S.invs[upTo.inv];
  const n = newInv(title, src.scope, {noRoot: true, auto: !title, origin: {inv: src.id, step: upTo.id, label: labelOf(upTo)}});
  let parent = null;
  for (const st of pathOf(src)) {
    const c = {...st, id: nid('s'), inv: n.id, parent: parent ? parent.id : null, children: [], sel: -1,
      notes: st.notes.map((x) => ({...x, id: nid('n')})), hidden: [...st.hidden], ui: {}};
    S.steps[c.id] = c;
    if (parent) {
      parent.children.push(c.id);
      parent.sel = 0;
    } else {
      n.root = c.id;
    }
    parent = c;
    if (st.id === upTo.id) break;
  }
  n.focus = parent.id;
  return {inv: n, tip: parent};
}

function goInNewInv(from, kind, arg) {
  snapshot();
  const {inv: n, tip} = forkInv(from);
  S.active = n.id;
  go(tip, kind, arg, {noSnap: true, via: labelOf(tip)});
  S.toast = {kind: 'undo', msg: `New investigation: it starts with a copy of the steps down to ${labelOf(from)}.`};
  render();
}

function addNote(st, text, by, finding) {
  const n = {id: nid('n'), text, by, finding: !!finding};
  st.notes.push(n);
  return n;
}
function noteOnce(st, text, by, finding) {
  return st.notes.find((n) => n.by === by && n.finding === !!finding) || addNote(st, text, by, finding);
}

// The assistant keeps the session description current, in the background.
let descTimer = null;
function bgDescribe() {
  clearTimeout(descTimer);
  S.session.updating = true;
  renderSessionBox();
  descTimer = setTimeout(() => {
    const fs = [];
    for (const id of S.order) {
      for (const st of Object.values(S.steps)) {
        if (st.inv === id) st.notes.filter((n) => n.finding).forEach((n) => fs.push(firstSentence(n.text)));
      }
    }
    const open = S.order.filter((id) => S.invs[id].status === 'open').length;
    const trs = S.session.traces.map(traceOf);
    S.session.desc = fs.length ?
      `${fs.length} finding${fs.length > 1 ? 's' : ''} across ${S.order.length} investigation${S.order.length > 1 ? 's' : ''}: ` +
        fs.map((f) => f.replace(/\.$/, '')).join('; ') + `. ${open} still open.` :
      `${trs.length} trace${trs.length > 1 ? 's' : ''} of ${APP} (${trs.map((t) => t.label).join(', ')}). Exploring: ` +
        S.order.map((id) => S.invs[id].title).join(', ') + '. No finding yet.';
    S.session.updating = false;
    S.session.descAt = Date.now();
    renderSessionBox();
  }, 1400);
}

function firstSentence(html) {
  const t = html.replace(/<[^>]+>/g, '');
  const m = t.match(/^(.{0,150}?\.)(\s|$)/);
  return m ? m[1] : t.slice(0, 150);
}

// ---------------------------------------------------------------------------
// Small renderers.

const sign = (d, fmt = fmtMB) => d === null || d === undefined ? null :
  h('span.delta', {class: d > 0.05 ? 'bad' : d < -0.05 ? 'good' : ''}, Math.abs(d) < 0.05 ? '±0' : fmt(d, true));

function tip(e, html) {
  const t = $('#tip');
  t.innerHTML = html;
  t.style.display = 'block';
  const r = t.getBoundingClientRect();
  t.style.left = Math.min(e.clientX + 14, innerWidth - r.width - 8) + 'px';
  t.style.top = Math.min(e.clientY + 14, innerHeight - r.height - 8) + 'px';
}
const untip = () => { $('#tip').style.display = 'none'; };

function openMenu(e, items, title) {
  e.preventDefault();
  e.stopPropagation();
  untip();
  const m = $('#menu');
  m.replaceChildren(...[title ? h('div.menu-title', null, title) : null,
    ...items.map((it) => it.sep ? h('div.menu-sep') : h('div.menu-item', {onclick: () => { closeMenu(); it.run(); }},
      h('span.menu-icon', null, it.icon || ''), it.label))].filter(Boolean));
  m.style.display = 'block';
  const r = m.getBoundingClientRect();
  m.style.left = Math.min(e.clientX, innerWidth - r.width - 8) + 'px';
  m.style.top = Math.min(e.clientY, innerHeight - r.height - 8) + 'px';
}
const closeMenu = () => { $('#menu').style.display = 'none'; };

// Every clickable thing on the canvas: click goes deeper, right-click offers
// the alternatives.
function act(st, kind, arg) {
  const label = KINDS[kind].label(arg);
  return {
    onclick: (e) => { e.stopPropagation(); go(st, kind, arg, {via: labelOf(st)}); },
    oncontextmenu: (e) => openMenu(e, [
      {icon: '⤵', label: `Go to ${label}`, run: () => go(st, kind, arg, {via: labelOf(st)})},
      {icon: '⇢', label: 'Open it in a new investigation', run: () => goInNewInv(st, kind, arg)},
      {icon: '✦', label: 'Attach to my next message', run: () => { S.ctx = {label}; renderConvo(); $('#convo-input').focus(); }},
    ], label),
  };
}
const isNext = (st, kind, arg) => {
  const c = childOf(st);
  return c && c.kind === kind && c.arg === arg;
};

function tbl(st, cardId, cols, rows, opts = {}) {
  const ui = st.ui[cardId] || (st.ui[cardId] = {});
  const limit = ui.all ? rows.length : (opts.limit || 8);
  const shown = rows.slice(0, limit);
  return h('div.tbl-wrap', null,
    h('table.tbl', null,
      h('thead', null, h('tr', null, cols.map((c) => h('th', {class: c.num ? 'num' : ''}, c.title)))),
      h('tbody', null, shown.map((r) => {
        const to = opts.to ? opts.to(r) : null;
        const ch = opts.chain ? opts.chain(r) : null;
        const ev = ch ? actChain(st, ch) : to ? act(st, to[0], to[1]) : {};
        const sel = ch ? isNext(st, ch[0][0], ch[0][1]) && ch.length === 1 : to && isNext(st, to[0], to[1]);
        return h('tr', {class: (sel ? 'sel ' : '') + (to || ch ? 'go' : ''), ...ev},
          cols.map((c) => h('td', {class: (c.num ? 'num ' : '') + (c.cls || '')}, c.render ? c.render(r) : r[c.key])));
      }))),
    rows.length > shown.length || ui.all ? h('div.tbl-more', null,
      ui.all ? h('a', {onclick: () => { ui.all = false; rerenderStep(st); }}, 'Show less') :
        h('a', {onclick: () => { ui.all = true; rerenderStep(st); }}, `Show ${rows.length - shown.length} more`),
      opts.total ? ` · ${fmtN(opts.total)} total` : '') : null);
}

function spark(values, color) {
  const W = 120, H = 28, max = Math.max(...values) || 1;
  return h('svg', {viewBox: `0 0 ${W} ${H}`, class: 'spark'}, h('polyline', {
    points: values.map((v, i) => `${(i / Math.max(1, values.length - 1)) * W},${H - 2 - (v / max) * (H - 4)}`).join(' '),
    fill: 'none', stroke: color, 'stroke-width': 2}));
}

// Lines over time; one per trace (A solid, B dashed when it is another trace).
function lines(series, fmt) {
  const W = 640, H = 170, L = 56, R = 70, T = 12, B = 24;
  const maxT = 130, maxV = Math.max(...series.flatMap((s) => s.pts.map((p) => p.v)), 0.001) * 1.1;
  const x = (t) => L + t / maxT * (W - L - R);
  const y = (v) => T + (1 - v / maxV) * (H - T - B);
  const svg = h('svg', {viewBox: `0 0 ${W} ${H}`, class: 'chart'});
  for (const f of [0, 0.5, 1]) {
    svg.append(h('line', {x1: L, x2: W - R, y1: y(maxV * f / 1.1), y2: y(maxV * f / 1.1), class: 'grid'}));
    svg.append(h('text', {x: L - 8, y: y(maxV * f / 1.1) + 4, class: 'axis', 'text-anchor': 'end'}, fmt(maxV * f / 1.1)));
  }
  for (const t of [0, 30, 60, 90, 120]) svg.append(h('text', {x: x(t), y: H - 6, class: 'axis', 'text-anchor': 'middle'}, fmtT(t)));
  for (const s of series) {
    const pts = s.pts.map((p) => `${x(p.t)},${y(p.v)}`).join(' ');
    svg.append(h('polyline', {points: pts, fill: 'none', stroke: s.color, 'stroke-width': 2, 'stroke-dasharray': s.dash ? '5 4' : null}));
    s.pts.forEach((p) => svg.append(h('circle', {cx: x(p.t), cy: y(p.v), r: p.mark ? 5.5 : 3.5, fill: p.mark ? s.color : '#fff', stroke: s.color, 'stroke-width': 2,
      onmousemove: (e) => tip(e, `<b>${p.label}</b><br>${fmt(p.v)}`), onmouseleave: untip})));
    const last = s.pts[s.pts.length - 1];
    svg.append(h('text', {x: x(last.t) + 8, y: y(last.v) + 4 + (s.dash ? 13 : 0), class: 'lbl'}, s.name));
  }
  return svg;
}
// Series of a metric for the traces of A (and B if it is another trace).
function seriesFor(sc, fn) {
  const A = SN[sc.a], B = sc.b ? SN[sc.b] : null;
  const traces = [A.trace];
  if (B && B.trace !== A.trace) traces.push(B.trace);
  return traces.map((tr, k) => ({name: `${tr} ${traceOf(tr).label}`, color: k ? '#b06000' : '#0e7c86', dash: k > 0,
    pts: snapsOf(tr, A.proc).map((s) => ({t: s.t, v: fn(s), label: s.label, mark: s.id === sc.a || s.id === sc.b}))}));
}

function flame(st, root, pivoted) {
  const rows = [];
  const walk = (n, depth, x0) => {
    rows.push({n, depth, x0});
    let x = x0;
    for (const c of n.children || []) {
      walk(c, depth + 1, x);
      x += c.size;
    }
  };
  walk(root, 0, 0);
  const dmax = Math.max(...rows.map((r) => r.depth));
  const tot = root.size || 1;
  return h('div.flame', {style: {height: `${(dmax + 1) * 22}px`}}, rows.filter((r) => r.n.size / tot > 0.002).map(({n, depth, x0}) => {
    const native = n.name.includes('::') || /^(malloc|calloc|operator new|sqlite|vector)/.test(n.name);
    const clickable = depth > 0 || pivoted;
    const target = n.key && !(pivoted && depth === 0) ? ['callstack', n.key] : ['function', n.name];
    const a = clickable && !(pivoted && depth === 0) ? act(st, target[0], target[1]) : {};
    return h('div.fl', {
      class: (depth === 0 ? (pivoted ? 'native pivot' : 'root') : depth === 1 && !pivoted ? 'thread' : native ? 'native' : 'java') +
        (isNext(st, target[0], target[1]) ? ' sel' : ''),
      style: {left: `${x0 / tot * 100}%`, width: `calc(${n.size / tot * 100}% - 1px)`, top: `${depth * 22}px`},
      onmousemove: (e) => tip(e, `<b>${n.name}</b><br>${fmtMB(n.size)} unreleased · ${Math.round(n.size / tot * 100)}%` +
        (a.onclick ? `<div class="tip-hint">Click: go to ${n.key ? 'callstack #' + CALLSTACK_ID[n.key] : 'function ' + shortFn(n.name)}</div>` : '')),
      onmouseleave: untip, ...a,
    }, n.size / tot > 0.08 ? `${n.name} · ${fmtMB(n.size)}` : '');
  }));
}

const FIELDS = {
  'android.graphics.Bitmap': (o) => ({
    fields: [['mWidth', 'int', o.detail.split('×')[0]], ['mHeight', 'int', (o.detail.split('×')[1] || '').split(' ')[0]],
      ['mConfig', 'Bitmap$Config', 'ARGB_8888'], ['mRecycled', 'boolean', 'false'], ['mNativePtr', 'long', '0x7b2c' + o.id.slice(4)],
      ['native pixels', '', fmtMB(o.native_size)]],
    refs: [['java.util.LinkedHashMap$LinkedHashMapEntry', 'value', 'LruCache entry'], ['com.example.app.feed.FeedItem', 'thumb', 'weak · not retaining']],
  }),
  'com.example.app.MainActivity': (o) => ({
    fields: [['mDestroyed', 'boolean', String(o.detail).startsWith('mDestroyed=true')], ['mFinished', 'boolean', 'true'],
      ['mWindow', 'PhoneWindow', '0x13b2…'], ['mFragments', 'FragmentController', '0x13b3…']],
    refs: [['com.example.app.MainActivity$1', 'this$0', 'anonymous ImageCache.Listener']],
  }),
};
const GC = {'android.graphics.Bitmap': 'bitmap', 'com.example.app.MainActivity': 'activity'};

function gcPath(cls, agg) {
  const p = M.GC_PATHS[GC[cls]];
  if (!p) return h('div.muted', null, '(mock) no retaining-path data for this class.');
  return h('div.path', null, p.chain.map((n, i) => [
    h('div.path-node', {class: (i === 0 ? 'root ' : '') + (n.target ? 'target' : '')},
      h('div.path-cls', null, h('span.pkg', null, pkgOf(n.cls)), shortCls(n.cls)),
      n.note && (agg || !n.target) ? h('div.path-note', null, n.note) : null),
    n.field ? h('div.path-edge', null, h('span', null, '.' + n.field), '↓') : null]));
}

// ---------------------------------------------------------------------------
// Overview pieces modelled on the Memscope plugin's overview page: a compact
// snapshot timeline, the billboard, the Memory Breakdown treemap and
// Composition over time.

// Plugin colours (smaps_categories.ts).
const PCOL = {native: '#4285f4', java: '#f4b400', code: '#34a853', graphics: '#a142f4', stack: '#26c6da', other: '#9aa0a6'};
const PLABEL = {native: 'Native', java: 'Java', code: 'File-backed', graphics: 'Graphics', stack: 'Thread stacks', other: 'Other'};
const PORDER = ['native', 'java', 'code', 'graphics', 'stack', 'other'];
const hexRgb = (c) => [1, 3, 5].map((i) => parseInt(c.slice(i, i + 2), 16));
const mixW = (c, f) => '#' + hexRgb(c).map((v) => Math.round(v + (255 - v) * f).toString(16).padStart(2, '0')).join('');
const darkOn = (c) => { const [r, g, b] = hexRgb(c); return 0.299 * r + 0.587 * g + 0.114 * b > 165; };
const cw = (pad = 120) => Math.max(560, (($('#canvas') && $('#canvas').clientWidth) || 1000) - pad);

// Walks a chain of steps from `from` as one user action (one undo, one toast).
function goChain(from, chain) {
  if (chain.length === 1) return go(from, chain[0][0], chain[0][1], {via: labelOf(from)});
  snapshot();
  const prev = childOf(from);
  let st = from;
  for (const [k, a] of chain) st = go(st, k, a, {quiet: true, via: labelOf(st)});
  S.toast = null;
  const first = childOf(from);
  if (prev && prev !== first) {
    S.toast = {kind: 'version', step: from.id, prev: prev.id,
      msg: `Went to ${labelOf(first)} instead. Your previous path after ${labelOf(from)} (${labelOf(prev)}) is kept as a version.`};
  }
  S.flash.add(st.id);
  render();
  scrollToStep(st.id, 'auto');
  bgDescribe();
  return st;
}
function actChain(st, chain) {
  const [k, a] = chain[chain.length - 1];
  const label = KINDS[k].label(a);
  return {
    onclick: (e) => { e.stopPropagation(); goChain(st, chain); },
    oncontextmenu: (e) => openMenu(e, [
      {icon: '⤵', label: `Go to ${label}`, run: () => goChain(st, chain)},
      {icon: '⇢', label: 'Open it in a new investigation', run: () => goInNewInv(st, chain[0][0], chain[0][1])},
      {icon: '✦', label: 'Attach to my next message', run: () => { S.ctx = {label}; renderConvo(); $('#convo-input').focus(); }},
    ], label),
  };
}
const nearestSnap = (snaps, t) => snaps.reduce((b, s) => Math.abs(s.t - t) < Math.abs(b.t - t) ? s : b);

// RSS + swap as a counter between snapshots (in the product: rss_stat).
function rssCurve(tr, proc) {
  const snaps = snapsOf(tr, proc);
  const end = TIMES[tr][TIMES[tr].length - 1];
  const pts = [];
  for (let t = 0; t <= end; t += 2) {
    const k = snaps.findIndex((s) => s.t >= t);
    const s1 = snaps[Math.max(0, k)], s0 = snaps[Math.max(0, k - 1)];
    const f = s1.t === s0.t ? 0 : (t - s0.t) / (s1.t - s0.t);
    const base = total(s0) + (total(s1) - total(s0)) * f;
    const wob = Math.sin(t * 1.7 + (tr === 'T2' ? 2 : 0)) * 6 + Math.sin(t * 0.37) * 4 + (t % 26 < 3 ? 14 : 0);
    pts.push({t, v: Math.max(0, base + wob)});
  }
  return pts;
}

// Compact snapshot selector: one row per trace, RSS + swap curve above the
// snapshot markers. Click = A, Shift-click = B, drag across = compare B → A.
function snapTimeline(st, sc) {
  const A = SN[sc.a], B = sc.b ? SN[sc.b] : null;
  const traces = S.session.traces;
  const W = cw(300), H = 46, PX = 8, maxT = 130;
  const maxV = Math.max(...traces.flatMap((tr) => rssCurve(tr, sc.proc).map((p) => p.v))) * 1.08;
  const x = (t) => PX + t / maxT * (W - 2 * PX);
  const tOf = (px) => Math.max(0, Math.min(maxT, (px - PX) / (W - 2 * PX) * maxT));
  const rows = traces.map((tr) => {
    const snaps = snapsOf(tr, sc.proc);
    const curve = rssCurve(tr, sc.proc);
    const yv = (v) => 2 + (1 - v / maxV) * 26;
    const svg = h('svg', {class: 'tl-svg', width: W, height: H, viewBox: `0 0 ${W} ${H}`});
    svg.append(h('rect', {x: 0.5, y: 0.5, width: W - 1, height: H - 1, rx: 6, class: 'tl-bg'}));
    for (const t of [0, 30, 60, 90, 120]) svg.append(h('line', {x1: x(t), x2: x(t), y1: 2, y2: H - 2, class: 'tl-vgrid'}));
    const inT = (s) => s && s.trace === tr;
    if (inT(A) && inT(B)) {
      const lo = Math.min(A.t, B.t), hi = Math.max(A.t, B.t);
      svg.append(h('rect', {x: x(lo), y: 2, width: x(hi) - x(lo), height: H - 4, class: 'tl-range'}));
    }
    let d = '';
    curve.forEach((p, i) => { d += `${i ? 'L' : 'M'}${x(p.t).toFixed(1)},${yv(p.v).toFixed(1)}`; });
    svg.append(h('path', {d: `${d}L${x(curve[curve.length - 1].t)},30L${x(0)},30Z`, class: 'tl-area'}));
    svg.append(h('path', {d, class: 'tl-line'}));
    svg.append(h('line', {x1: PX, x2: W - PX, y1: 37, y2: 37, class: 'tl-rail'}));
    for (const s of snaps) {
      const tag = s.id === sc.a ? 'A' : s.id === sc.b ? 'B' : '';
      const g = h('g', {class: 'tl-mk' + (tag ? ' tag' + tag : '')});
      g.append(h('line', {x1: x(s.t), x2: x(s.t), y1: yv(total(s)), y2: 31, class: 'tl-stem'}));
      g.append(h('circle', {cx: x(s.t), cy: yv(total(s)), r: tag ? 3.2 : 2.2, class: 'tl-dot'}));
      g.append(h('circle', {cx: x(s.t), cy: 37, r: tag ? 7 : 4.5, class: 'tl-snap'}));
      if (tag) g.append(h('text', {x: x(s.t), y: 40.2, class: 'tl-tag', 'text-anchor': 'middle'}, tag));
      svg.append(g);
    }
    const hov = h('line', {x1: -10, x2: -10, y1: 2, y2: H - 2, class: 'tl-hover'});
    svg.append(hov);
    let down = null;
    const lx = (e) => e.clientX - svg.getBoundingClientRect().left;
    svg.addEventListener('pointerdown', (e) => { if (e.button === 0) { down = lx(e); svg.setPointerCapture(e.pointerId); } });
    svg.addEventListener('pointermove', (e) => {
      const px = lx(e), t = tOf(px), s = nearestSnap(snaps, t);
      const r = curve.reduce((b, p) => Math.abs(p.t - t) < Math.abs(b.t - t) ? p : b);
      hov.setAttribute('x1', px);
      hov.setAttribute('x2', px);
      tip(e, `<b>${fmtT(Math.round(t))}</b> · RSS + swap ${fmtMB(r.v)}<br>Nearest snapshot <b>${s.label}</b> · ${fmtMB(total(s))}` +
        `<div class="muted">smaps · Java heap dump · heapprofd</div>` +
        `<div class="tip-hint">Click: look at it (A) · Shift-click: compare (B) · Drag: compare a range</div>`);
    });
    svg.addEventListener('pointerleave', () => { hov.setAttribute('x1', -10); hov.setAttribute('x2', -10); untip(); });
    svg.addEventListener('pointerup', (e) => {
      if (down === null) return;
      const px = lx(e), start = down;
      down = null;
      untip();
      if (Math.abs(px - start) > 8) {
        const s0 = nearestSnap(snaps, tOf(Math.min(px, start))), s1 = nearestSnap(snaps, tOf(Math.max(px, start)));
        if (s0.id !== s1.id) return setScope({a: s1.id, b: s0.id});
      }
      const s = nearestSnap(snaps, tOf(px));
      if (e.shiftKey || e.altKey) setScope({b: s.id === sc.b ? null : s.id});
      else setScope({a: s.id});
    });
    const t = traceOf(tr);
    return h('div.tl-row', {class: inT(A) || inT(B) ? 'cur' : ''},
      h('div.tl-l', null, h('span.zt-id', null, tr), h('b', null, t.label), h('div.muted', null, `${snaps.length} snapshots · ${t.dur}`)),
      svg);
  });
  const dA = total(A), dB = B ? total(B) : null;
  return h('div.tl', null,
    h('div.tl-top', null,
      h('select.tl-proc', {onchange: (e) => setScope({proc: e.target.value})},
        PROCS.map((p) => h('option', {value: p, selected: p === sc.proc ? '' : null}, p))),
      h('span.tl-sel', null, h('span.tl-chip.a', null, 'A'), A.label, ' · ', fmtMB(dA)),
      B ? h('span.tl-sel', null, h('span.tl-chip.b', null, 'B'), B.label, ' · ', fmtMB(dB),
        h('a.tl-x', {onclick: () => setScope({b: null}), title: 'Stop comparing'}, '×')) :
        h('span.muted', null, 'Shift-click or drag to compare'),
      h('span.grow'),
      B ? h('span.tl-delta', {class: dA - dB > 0 ? 'bad' : 'good'}, 'Δ ', fmtMB(dA - dB, true), h('span.muted', null, ' B → A')) : null),
    rows,
    h('div.tl-axis', null, [0, 30, 60, 90, 120].map((t) => h('span', {style: {left: `calc(158px + ${x(t)}px)`}}, fmtT(t)))));
}

// Billboard (summary/trace_overview.ts): Peak RSS, Memory Δ, Trend.
function billboard(sc) {
  const A = SN[sc.a], B = sc.b ? SN[sc.b] : null;
  const same = B && B.trace === A.trace;
  const snaps = snapsOf(A.trace, A.proc);
  const inR = same ? snaps.filter((s) => s.t >= Math.min(A.t, B.t) && s.t <= Math.max(A.t, B.t)) : snaps;
  const peak = Math.max(...inR.map(total));
  const first = B || snaps[0], last = B ? A : snaps[snaps.length - 1];
  const d = total(last) - total(first);
  const span = Math.abs(last.t - first.t);
  const cell = (l, v, sub, cls) => h('div.bb-c', null, h('div.bb-l', null, l), h('div.bb-v', {class: cls || ''}, v), h('div.bb-s', null, sub));
  const dcls = d > 0.5 ? 'bad' : d < -0.5 ? 'good' : '';
  return h('div.bb', null,
    h('div.bb-card', null, cell('Peak RSS', fmtMB(peak), same ? 'rss anon + swap in range' : 'rss anon + swap')),
    h('div.bb-card', null,
      cell('Memory Δ', fmtMB(d, true), B ? (same ? 'B → A' : `${B.trace} → ${A.trace}, same moment`) : 'first → last', dcls),
      cell('Trend', span ? `${fmtMB(d / span * 3600, true)}/h` : '—', span ? 'linearised' : 'snapshots at the same time', span ? dcls : '')),
    h('div.bb-card', null,
      cell('Snapshots', String(snaps.length), `smaps · hprof · heapprofd`),
      cell('Uptime', fmtT(A.t + 41), 'at A')),
    h('div.bb-card', null, cell('OOM score', A.proc === APP ? '0' : '200', h('span.bb-pill', null, A.proc === APP ? 'Foreground' : 'Visible'))));
}

// Memory Breakdown: resident + swap from smaps, enriched with the native and
// Java profilers (summary/memory_map.ts).
function breakdownTree(s) {
  const c = comp(s);
  const node = (key, name, value, color, children, go, extra) => ({key, name, value, color, children: children || [], go, ...extra});
  const cs = callsites(s).slice().sort((a, b) => b.v - a.v);
  const csSum = cs.reduce((a, x) => a + x.v, 0);
  const native = node('native', 'Native', c.native, PCOL.native, [
    ...cs.map((x, i) => node('cs:' + x.key, shortFn(x.fn).split('(')[0], x.v * Math.min(1, c.native / Math.max(csSum, 1)), mixW(PCOL.native, i * 0.1), null,
      [['native', ''], ['callsites', ''], ['callstack', x.key]], {sub: `#${CALLSTACK_ID[x.key]} · ${x.lib}`})),
    node('native:un', 'Unattributed', Math.max(0, c.native - csSum), '#a6c8fa', null, [['native', '']], {sub: 'not seen by heapprofd'}),
  ], [['native', '']]);
  const cls = classes(s).filter((r) => r.shallow > 0.5).sort((a, b) => b.shallow - a.shallow).slice(0, 6);
  const clsSum = cls.reduce((a, r) => a + r.shallow, 0);
  const f = Math.min(1, c.java * 0.92 / clsSum);
  const java = node('java', 'Java', c.java, PCOL.java, [
    ...cls.map((r, i) => node('cls:' + r.cls, shortCls(r.cls), r.shallow * f, mixW('#e0a200', i * 0.1), null,
      [['java', ''], ['classes', ''], ['class', r.cls]], {sub: `${fmtN(r.count)} objects`})),
    node('java:un', 'Unreachable / other', Math.max(0, c.java - clsSum * f), '#fad470', null, [['java', '']]),
  ], [['java', '']]);
  const anon = node('anon', 'Anonymous', c.native + c.java + c.stack + c.other * 0.6, '#5f6b7a', [
    native, java,
    node('stack', 'Thread stacks', c.stack, PCOL.stack, null, [['maps', 'stack']]),
    node('anon:other', 'Other anon', c.other * 0.6, '#b0b6bd', null, [['maps', 'other']]),
  ]);
  const fb = [['so', 'Native libs (.so)', '#34a853', 0.38], ['java_code', 'Java code (.jar/.oat)', '#2e7d46', 0.34],
    ['res', 'Resources / APK', '#46b966', 0.18], ['of', 'Other files', '#7cc596', 0.10]];
  const file = node('file', 'File-backed', c.code, PCOL.code, fb.map(([k, n, col, p]) => node('file:' + k, n, c.code * p, col, null, [['maps', 'code']])), [['maps', 'code']]);
  return node('root', 'Resident + swap', total(s), '#5f6b7a', [anon, file,
    node('graphics', 'Graphics', c.graphics, PCOL.graphics, null, [['maps', 'graphics']], {sub: 'GPU / dmabuf'}),
    node('other', 'Other', c.other * 0.4, PCOL.other, null, [['maps', 'other']])]);
}
function indexTree(n, out = {}) {
  out[n.key] = n;
  n.children.forEach((c) => indexTree(c, out));
  return out;
}

// Bruls–Huizing–van Wijk squarified layout.
function squarify(items, x, y, w, hh) {
  const out = [];
  const list = items.filter((i) => i.value > 0).sort((a, b) => b.value - a.value);
  const tot = list.reduce((a, i) => a + i.value, 0);
  if (!tot || w <= 0 || hh <= 0) return out;
  const sc = w * hh / tot;
  const rest = list.map((i) => ({item: i, area: i.value * sc}));
  let rx = x, ry = y, rw = w, rh = hh, row = [];
  const worst = (r, side) => {
    const s = r.reduce((a, q) => a + q.area, 0);
    const mx = Math.max(...r.map((q) => q.area)), mn = Math.min(...r.map((q) => q.area));
    return Math.max(side * side * mx / (s * s), s * s / (side * side * mn));
  };
  const lay = (r) => {
    const s = r.reduce((a, q) => a + q.area, 0);
    if (rw >= rh) {
      const cww = s / rh;
      let cy = ry;
      for (const q of r) { const ch = q.area / cww; out.push({n: q.item, x: rx, y: cy, w: cww, h: ch}); cy += ch; }
      rx += cww; rw -= cww;
    } else {
      const ch = s / rw;
      let cx = rx;
      for (const q of r) { const cww = q.area / ch; out.push({n: q.item, x: cx, y: ry, w: cww, h: ch}); cx += cww; }
      ry += ch; rh -= ch;
    }
  };
  while (rest.length) {
    const side = Math.min(rw, rh);
    if (!row.length || worst([...row, rest[0]], side) <= worst(row, side)) row.push(rest.shift());
    else { lay(row); row = []; }
  }
  if (row.length) lay(row);
  return out;
}

function treemapCard(st, sc) {
  const A = SN[sc.a], B = sc.b ? SN[sc.b] : null;
  const ui = st.ui.tm || (st.ui.tm = {path: ['root']});
  const tree = breakdownTree(A), idx = indexTree(tree);
  const bidx = B ? indexTree(breakdownTree(B)) : null;
  const path = ui.path.filter((k) => idx[k]);
  const cur = idx[path[path.length - 1]];
  const delta = (n) => bidx ? n.value - ((bidx[n.key] || {value: 0}).value) : null;
  const W = Math.round(cw(160) * 0.66), H = 380;
  const box = h('div.tm', {style: {width: W + 'px', height: H + 'px'}});
  const zoom = (n) => { ui.path = [...path, ...pathTo(cur, n)]; rerenderStep(st); };
  const pathTo = (from, n) => {
    const res = [];
    const walk = (x, acc) => {
      if (x === n) { res.push(...acc); return true; }
      return x.children.some((c) => walk(c, [...acc, c.key]));
    };
    walk(from, []);
    return res;
  };
  const tipOf = (n) => {
    const d = delta(n);
    return `<b>${n.name}</b><br>${fmtMB(n.value)} · ${Math.round(n.value / cur.value * 100)}% of ${cur.name}` +
      (d !== null ? ` · <span class="${d > 0.5 ? 'bad' : d < -0.5 ? 'good' : ''}">${fmtMB(d, true)} vs B</span>` : '') +
      (n.sub ? `<div class="muted">${n.sub}</div>` : '') +
      `<div class="tip-hint">${n.children.length ? 'Click: zoom in' : n.go ? 'Click: go to ' + KINDS[n.go[n.go.length - 1][0]].label(n.go[n.go.length - 1][1]) : ''}</div>`;
  };
  const draw = (n, r, depth) => {
    const hdr = depth === 1 ? 19 : 15, pad = depth === 1 ? 3 : 2;
    const container = n.children.length && depth <= 2 && r.w >= 56 && r.h >= 42;
    const style = {left: r.x + 'px', top: r.y + 'px', width: Math.max(0, r.w - 2) + 'px', height: Math.max(0, r.h - 2) + 'px'};
    if (container) {
      const el = h('div.tm-g', {class: 'd' + depth, style: {...style, background: mixW(n.color, 0.82), borderColor: mixW(n.color, 0.45)},
        onclick: (e) => { e.stopPropagation(); zoom(n); }, onmousemove: (e) => { e.stopPropagation(); tip(e, tipOf(n)); }, onmouseleave: untip},
      h('div.tm-gh', {style: {height: hdr + 'px', color: darkOn(mixW(n.color, 0.82)) ? '#1f2937' : '#fff'}}, h('b', null, n.name), ' ', fmtMB(n.value)));
      box.append(el);
      for (const q of squarify(n.children, r.x + pad, r.y + hdr, r.w - 2 * pad - 2, r.h - hdr - pad - 2)) draw(q.n, q, depth + 1);
      return;
    }
    const big = r.w > 64 && r.h > 30;
    box.append(h('div.tm-t', {class: (darkOn(n.color) ? 'dk' : '') + (n.children.length ? ' has' : ''), style: {...style, background: n.color},
      onclick: (e) => { e.stopPropagation(); untip(); if (n.children.length) zoom(n); else if (n.go) goChain(st, n.go); },
      onmousemove: (e) => { e.stopPropagation(); tip(e, tipOf(n)); }, onmouseleave: untip},
    big ? [h('div.tm-n', null, n.name), h('div.tm-v', null, fmtMB(n.value), delta(n) !== null && Math.abs(delta(n)) > 0.5 ? ` · ${fmtMB(delta(n), true)}` : '')] :
      r.w > 34 && r.h > 16 ? h('div.tm-n', null, n.name) : null));
  };
  for (const q of squarify(cur.children.length ? cur.children : [cur], 0, 0, W, H)) draw(q.n, q, 1);
  const crumbs = h('div.tm-crumbs', null,
    path.map((k, i) => [i ? h('span.tm-sep', null, '›') : null,
      h('button.tm-crumb', {class: i === path.length - 1 ? 'cur' : '', onclick: () => { ui.path = path.slice(0, i + 1); rerenderStep(st); }}, idx[k].name)]),
    h('span.grow'),
    cur.go ? h('button.tm-act', actChain(st, cur.go), '⤵ Open ', KINDS[cur.go[cur.go.length - 1][0]].label(cur.go[cur.go.length - 1][1])) : null,
    path.length > 1 ? h('button.tm-reset', {onclick: () => { ui.path = ['root']; rerenderStep(st); }}, 'Reset') : null);
  const leg = h('div.tm-leg', null,
    h('div.tm-lh', null, h('b', null, cur.name), ' ', fmtMB(cur.value), B ? [' ', sign(delta(cur))] : null),
    cur.children.slice().sort((a, b) => b.value - a.value).map((n) => h('div.tm-lr', {
      onclick: () => n.children.length ? zoom(n) : n.go && goChain(st, n.go),
      onmousemove: (e) => tip(e, tipOf(n)), onmouseleave: untip},
    swatch(n.color), h('span.tm-ln', null, n.name), h('span.tm-lp', null, Math.round(n.value / cur.value * 100) + '%'),
    h('span.tm-lv', null, fmtMB(n.value)), B ? h('span.tm-ld', null, sign(delta(n))) : null,
    h('span.tm-lgo', null, n.children.length ? '⊕' : n.go ? '⤵' : ''))));
  const nativePct = Math.round(comp(A).native / total(A) * 100);
  return h('div', null,
    h('div.tm-insight', null, '💡 ', h('b', null, 'Native memory'), ` is ${nativePct}% of the footprint`,
      B ? [' and the fastest-growing slice (', sign(comp(A).native - comp(B).native), ' vs B).'] : '.'),
    crumbs, h('div.tm-wrap', null, box, leg));
}

// Composition over time: stacked areas per trace, one point per snapshot.
function compositionCard(st, sc) {
  const A = SN[sc.a], B = sc.b ? SN[sc.b] : null;
  const traces = [A.trace];
  if (B && B.trace !== A.trace) traces.push(B.trace);
  const maxT = 130;
  const allSnaps = traces.flatMap((tr) => snapsOf(tr, A.proc));
  const top = Math.max(...allSnaps.map(total));
  const step = top > 768 ? 256 : top > 384 ? 128 : top > 96 ? 32 : 8;
  const maxV = Math.ceil(top * 1.05 / step) * step;
  const Wt = traces.length > 1 ? Math.floor((cw(150) - 16) / 2) : cw(150), H = 210, L = 64, R = 14, T = 10, Bm = 26;
  const charts = traces.map((tr) => {
    const snaps = snapsOf(tr, A.proc);
    const x = (t) => L + t / maxT * (Wt - L - R);
    const y = (v) => T + (1 - v / maxV) * (H - T - Bm);
    const svg = h('svg', {class: 'co-svg', width: Wt, height: H, viewBox: `0 0 ${Wt} ${H}`});
    for (let v = 0; v <= maxV + 0.1; v += maxV / 4) {
      svg.append(h('line', {x1: L, x2: Wt - R, y1: y(v), y2: y(v), class: 'grid'}));
      svg.append(h('text', {x: L - 8, y: y(v) + 4, class: 'axis', 'text-anchor': 'end'}, fmtMB(v)));
    }
    for (const t of [0, 30, 60, 90, 120]) svg.append(h('text', {x: x(t), y: H - 8, class: 'axis', 'text-anchor': 'middle'}, fmtT(t)));
    let base = snaps.map(() => 0);
    for (const k of PORDER) {
      const topv = snaps.map((s, i) => base[i] + comp(s)[k]);
      const up = snaps.map((s, i) => `${x(s.t)},${y(topv[i])}`).join(' L');
      const dn = snaps.map((s, i) => `${x(s.t)},${y(base[i])}`).reverse().join(' L');
      svg.append(h('path', {d: `M${up} L${dn}Z`, fill: PCOL[k], 'fill-opacity': 0.78}));
      svg.append(h('path', {d: `M${up}`, fill: 'none', stroke: PCOL[k], 'stroke-width': 2}));
      base = topv;
    }
    for (const s of snaps) {
      const tag = s.id === sc.a ? 'A' : s.id === sc.b ? 'B' : '';
      if (tag) {
        svg.append(h('line', {x1: x(s.t), x2: x(s.t), y1: T, y2: H - Bm, class: 'co-mark ' + tag}));
        svg.append(h('text', {x: x(s.t), y: T + 10, class: 'co-tag ' + tag, 'text-anchor': 'middle'}, tag));
      }
      svg.append(h('circle', {cx: x(s.t), cy: y(total(s)), r: tag ? 4.5 : 3.5, class: 'co-dot' + (tag ? ' ' + tag : '')}));
    }
    const hov = h('line', {x1: -10, x2: -10, y1: T, y2: H - Bm, class: 'tl-hover'});
    svg.append(hov);
    const near = (e) => {
      const px = e.clientX - svg.getBoundingClientRect().left;
      return nearestSnap(snaps, (px - L) / (Wt - L - R) * maxT);
    };
    svg.addEventListener('mousemove', (e) => {
      const s = near(e);
      hov.setAttribute('x1', x(s.t));
      hov.setAttribute('x2', x(s.t));
      tip(e, `<b>${s.label}</b> · ${fmtMB(total(s))}<br>` + [...PORDER].reverse().map((k) => `${swatchHtml(PCOL[k])}${PLABEL[k]} ${fmtMB(comp(s)[k])}`).join('<br>') +
        '<div class="tip-hint">Click: A · Shift-click: B</div>');
    });
    svg.addEventListener('mouseleave', () => { hov.setAttribute('x1', -10); hov.setAttribute('x2', -10); untip(); });
    svg.addEventListener('click', (e) => { const s = near(e); untip(); e.shiftKey ? setScope({b: s.id === sc.b ? null : s.id}) : setScope({a: s.id}); });
    return h('div.co-chart', null, traces.length > 1 ? h('div.co-t', null, h('span.zt-id', null, tr), traceOf(tr).label) : null, svg);
  });
  const legend = h('div.co-leg', null, PORDER.map((k) => h('span', null, swatch(PCOL[k]), PLABEL[k], ' ', h('b', null, fmtMB(comp(A)[k])))));
  // Where the growth went: B → A, or first → last snapshot of A's trace.
  const snapsA = snapsOf(A.trace, A.proc);
  const from = B || snapsA[0], to = B ? A : snapsA[snapsA.length - 1];
  const d = Object.fromEntries(PORDER.map((k) => [k, comp(to)[k] - comp(from)[k]]));
  const dt = total(to) - total(from);
  const pos = PORDER.filter((k) => d[k] > 0.05);
  const span = Math.abs(to.t - from.t);
  const growth = h('div.co-growth', null,
    h('div.co-gl', null, 'Where the growth went'),
    h('div.co-gh', null, h('span.co-gbig', {class: dt > 0 ? 'bad' : 'good'}, fmtMB(dt, true)),
      h('span.muted', null, B ? ` ${B.label} → ${A.label}` : ' added over the trace'), span ? h('span.muted', null, ` · ${fmtMB(dt / span * 3600, true)}/hour`) : null),
    h('div.co-bar', null, pos.map((k) => h('span', {style: {flex: `${d[k]} 0 0`, background: PCOL[k]},
      onmousemove: (e) => tip(e, `<b>${PLABEL[k]}</b> ${fmtMB(d[k], true)} · ${Math.round(d[k] / pos.reduce((a, q) => a + d[q], 0) * 100)}% of the growth`), onmouseleave: untip}))),
    h('div.co-leg', null, PORDER.map((k) => h('span', null, swatch(PCOL[k]), PLABEL[k], ' ', sign(d[k])))));
  return h('div', null, h('div.co-charts', null, charts), legend, growth);
}
const swatchHtml = (c) => `<span class="sw" style="background:${c}"></span>`;

// Java memory (summary/java_section.ts).
function javaStats(s) {
  const rows = classes(s);
  const heap = comp(s).java;
  const objs = rows.reduce((a, r) => a + r.count, 0);
  const unreach = heap * (0.05 + 0.012 * s.i);
  return {heap, objs, unreachObjs: Math.round(objs * 0.024), classes: 4812 + s.i * 37 - (s.proc === MEDIA ? 3100 : 0),
    native: classRow(s, 'android.graphics.Bitmap').retained_native, art: s.proc === MEDIA ? 21.4 : 38.2 + s.i * 0.3, unreach};
}
function javaBillboard(sc) {
  const A = SN[sc.a], B = sc.b ? SN[sc.b] : null;
  const a = javaStats(A), b = B ? javaStats(B) : null;
  const cell = (l, v, sub) => h('div.bb-c', null, h('div.bb-l', null, l), h('div.bb-v', null, v), h('div.bb-s', null, sub));
  const vs = (k, fmt, dflt) => b ? [sign(a[k] - b[k], fmt), ' vs B'] : dflt;
  return h('div.bb', null,
    h('div.bb-card', null, cell('Heap', fmtMB(a.heap), vs('heap', fmtMB, 'reachable + unreachable'))),
    h('div.bb-card', null, cell('Live objects', fmtN(a.objs), vs('objs', (v, s) => (s && v > 0 ? '+' : v < 0 ? '−' : '') + fmtN(Math.abs(v)), `${fmtN(a.objs - a.unreachObjs)} reach · ${fmtN(a.unreachObjs)} unreach`)),
      cell('Classes', fmtN(a.classes), vs('classes', (v, s) => (s && v > 0 ? '+' : v < 0 ? '−' : '') + fmtN(Math.abs(v)), 'distinct loaded types'))),
    h('div.bb-card', null, cell('Registered native', fmtMB(a.native), vs('native', fmtMB, 'owned by Java (bitmaps, NIO)'))),
    h('div.bb-card', null, cell('ART overhead', fmtMB(a.art), vs('art', fmtMB, '.art images + JIT cache'))));
}
function javaReach(sc) {
  const a = javaStats(SN[sc.a]);
  const pct = Math.round((a.heap - a.unreach) / a.heap * 100);
  return h('div.reach', null,
    h('div.reach-h', null, h('span.reach-big', null, pct + '%'), h('span.muted', null, ' of the Java heap is reachable')),
    h('div.reach-bar', null, h('span.r', {style: {flex: `${a.heap - a.unreach} 0 0`}}), h('span.u', {style: {flex: `${a.unreach} 0 0`}})),
    h('div.co-leg', null, h('span', null, swatch('#f4b400'), 'Reachable ', h('b', null, fmtMB(a.heap - a.unreach))),
      h('span', null, swatch('#c4c7cc'), 'Unreachable ', h('b', null, fmtMB(a.unreach)), h('span.muted', null, ' · awaiting GC'))));
}
function topClasses(st, sc, id, key) {
  const A = SN[sc.a], B = sc.b ? SN[sc.b] : null;
  const a = javaStats(A);
  const denom = a.heap + a.native;
  const rows = classes(A).map((r) => ({...r, d: B ? r[key] - classRow(B, r.cls)[key] : null})).sort((x, y) => y[key] - x[key]);
  const nf = (v, s) => (s && v > 0 ? '+' : v < 0 ? '−' : '') + fmtN(Math.abs(v));
  return tbl(st, id, [
    {title: 'Class', cls: 'cls', render: (r) => [h('span.pkg', null, pkgOf(r.cls)), shortCls(r.cls)]},
    {title: 'Instances', num: true, render: (r) => fmtN(r.count)},
    {title: 'Shallow', num: true, render: (r) => fmtMB(r.shallow)},
    {title: 'Native', num: true, render: (r) => r.retained_native ? fmtMB(r.retained_native) : h('span.muted', null, '—')},
    {title: 'Retained', num: true, render: (r) => fmtMB(r.ret)},
    {title: 'Share', num: true, render: (r) => h('span.share', null, h('span.share-b', null, h('span', {style: {width: `${Math.min(100, r.ret / denom * 100)}%`}})), `${(r.ret / denom * 100).toFixed(1)}%`)},
    ...(B ? [{title: 'Δ', num: true, render: (r) => sign(r.d, key === 'count' ? nf : fmtMB)}] : [])],
  rows, {chain: (r) => [['classes', ''], ['class', r.cls]], limit: 6});
}
function topObjects(st, sc) {
  const A = SN[sc.a];
  const a = javaStats(A);
  const pick = (cls, n) => objects(cls, A).slice().sort((x, y) => (y.retained + y.native_size) - (x.retained + x.native_size)).slice(0, n);
  const ret = (cls) => classRow(A, cls).ret;
  const rows = [
    ...pick('com.example.app.cache.ImageCache', 1).map((o) => ({...o, r: ret(o.cls), detail: 'singleton · LruCache(maxSize=∞)', held_by: 'ImageCache.sInstance (static)'})),
    ...pick('java.util.LinkedHashMap$LinkedHashMapEntry', 1).map((o) => ({...o, r: ret(o.cls) * 0.98, detail: 'ImageCache.mCache table', held_by: 'ImageCache.mCache'})),
    ...pick('com.example.app.feed.FeedItem', 1).map((o) => ({...o, r: ret(o.cls) * 0.6, detail: 'ArrayList of FeedItem', held_by: 'FeedViewModel.items'})),
    ...pick('com.example.app.MainActivity', 4).map((o) => ({...o, r: o.retained})),
    ...pick('android.graphics.Bitmap', 3).map((o) => ({...o, r: o.retained + o.native_size})),
    ...pick('byte[]', 2).map((o) => ({...o, r: o.retained})),
  ].filter((o) => o.r > 0).sort((x, y) => y.r - x.r);
  return tbl(st, 'top_objects', [
    {title: 'Object', cls: 'cls', render: (r) => [shortCls(r.cls), h('span.mono.muted', null, ' ' + r.id)]},
    {title: 'Detail', render: (r) => r.detail || h('span.muted', null, '—')},
    {title: 'Retained', num: true, render: (r) => fmtMB(r.r)},
    {title: 'Share', num: true, render: (r) => `${(r.r / (a.heap + a.native) * 100).toFixed(1)}%`},
    {title: 'Held by', cls: 'mono', render: (r) => r.held_by}],
  rows, {chain: (r) => [['classes', ''], ['class', r.cls], ['instance', `${r.cls}|${r.id}`]], limit: 6});
}

// ---------------------------------------------------------------------------
// Cards: the views of each step kind.

const CARDS = {
  timeline: {title: (st, sc) => `Snapshots · ${sc.proc}`, wide: true, bare: true, render: (st, sc) => snapTimeline(st, sc)},
  trace_kpis: {title: () => 'At a glance', wide: true, bare: true, render: (st, sc) => billboard(sc)},
  breakdown: {title: (st, sc) => `Memory Breakdown · ${SN[sc.a].label}${sc.b ? ' vs ' + SN[sc.b].label : ''}`, wide: true,
    sub: 'Resident + swap from smaps, enriched with the Java and native profilers. Click a block to zoom in.', render: (st, sc) => treemapCard(st, sc)},
  composition: {title: () => 'Composition over time', wide: true,
    sub: 'Resident memory by region, one point per smaps snapshot. Click a snapshot to look at it, Shift-click to compare.', render: (st, sc) => compositionCard(st, sc)},
  java_reach: {title: () => 'Heap reachability', wide: true, render: (st, sc) => javaReach(sc)},
  top_retained: {title: (st, sc) => `Top classes by retained size · ${SN[sc.a].label}`, wide: true, render: (st, sc) => topClasses(st, sc, 'top_retained', 'ret')},
  top_count: {title: (st, sc) => `Top classes by instance count · ${SN[sc.a].label}`, wide: true, render: (st, sc) => topClasses(st, sc, 'top_count', 'count')},
  top_shallow: {title: (st, sc) => `Top classes by shallow size · ${SN[sc.a].label}`, wide: true, render: (st, sc) => topClasses(st, sc, 'top_shallow', 'shallow')},
  top_objects: {title: (st, sc) => `Largest objects by retained size · ${SN[sc.a].label}`, wide: true, render: (st, sc) => topObjects(st, sc)},
  next: {title: (st) => `From ${labelOf(st)}`, wide: true, render: (st, sc) => h('div.tiles', null, optionsOf(st, sc).map((o) =>
    h('div.tile', {class: isNext(st, o.kind, o.arg) ? 'sel' : '', ...act(st, o.kind, o.arg)},
      h('div.tile-t', null, KINDS[o.kind].label(o.arg)), h('div.tile-m', null, o.metric, o.d !== null ? [' ', sign(o.d)] : null),
      h('div.wc-z', null, isNext(st, o.kind, o.arg) ? '● next step below' : '⤵ go deeper'))))},
  java_kpis: {title: (st, sc) => `Java heap · ${SN[sc.a].label}`, wide: true, bare: true, render: (st, sc) => javaBillboard(sc)},
  native_kpis: {title: () => 'Native heap', wide: true, render: (st, sc) => kpis(sc, [
    ['Native (smaps)', (s) => comp(s).native, fmtMB], ['Unreleased (heapprofd)', (s) => tree(s).size, fmtMB],
    ['Unreleased allocations', (s) => callsites(s).reduce((a, c) => a + c.allocs, 0), fmtN], ['Allocation sites', () => 5, fmtN]])},
  threads: {title: () => 'Unreleased by thread', wide: true, render: (st, sc) => {
    const A = SN[sc.a], B = sc.b ? SN[sc.b] : null;
    const kids = tree(A).children.sort((a, b) => b.size - a.size);
    const max = Math.max(...kids.map((k) => k.size));
    return h('div', null, kids.map((k) => h('div.rk-row.go.wide-v', {...act(st, 'function', k.name)},
      h('span.rk-i', null, ''), h('span.rk-l.mono', null, k.name),
      h('span.rk-bar', null, h('span', {style: {width: `${k.size / max * 100}%`}})),
      h('span.rk-v', null, fmtMB(k.size), B ? [' ', sign(k.size - tree(B).children.find((x) => x.name === k.name).size)] : null))));
  }},
  maps_table: {title: (st, sc) => `Mappings${st.arg ? ' · ' + CAT_LABEL[st.arg] : ''} · ${SN[sc.a].label}`, wide: true, render: (st, sc) => {
    const A = SN[sc.a], B = sc.b ? SN[sc.b] : null;
    const rows = smaps(A, st.arg).map((m) => ({...m, d: B ? m.pss - (smaps(B, st.arg).find((x) => x.name === m.name) || {pss: 0}).pss : null}))
      .sort((a, b) => b.pss - a.pss);
    return tbl(st, 'maps_table', [
      {title: 'Mapping', cls: 'mono', render: (r) => [swatch(CATS.find((c) => c.key === r.cat).color), r.name, r.note ? h('span.muted', null, '  ' + r.note) : null]},
      {title: 'PSS', num: true, render: (r) => fmtMB(r.pss)}, ...(B ? [{title: 'Δ vs B', num: true, render: (r) => sign(r.d)}] : []),
      {title: 'RSS', num: true, render: (r) => fmtMB(r.rss)}], rows, {limit: 10});
  }},
  classes_table: {title: (st, sc) => `Classes · ${SN[sc.a].label}${sc.b ? ' vs ' + SN[sc.b].label : ''}`, wide: true, render: (st, sc) => {
    const A = SN[sc.a], B = sc.b ? SN[sc.b] : null;
    const rows = classes(A).map((r) => ({...r, dc: B ? r.count - classRow(B, r.cls).count : null, dr: B ? r.ret - classRow(B, r.cls).ret : null}))
      .sort((a, b) => (b.dr ?? b.ret) - (a.dr ?? a.ret));
    return tbl(st, 'classes_table', [
      {title: 'Class', cls: 'cls', render: (r) => [h('span.pkg', null, pkgOf(r.cls)), shortCls(r.cls)]},
      {title: 'Count', num: true, render: (r) => fmtN(r.count)}, ...(B ? [{title: 'Δ', num: true, render: (r) => sign(r.dc, fmtN)}] : []),
      {title: 'Retained (incl. native)', num: true, render: (r) => fmtMB(r.ret)}, ...(B ? [{title: 'Δ', num: true, render: (r) => sign(r.dr)}] : [])],
    rows, {to: (r) => ['class', r.cls]});
  }},
  dominators: {title: () => 'Biggest retainers (dominator tree roots)', wide: true, render: (st, sc) => {
    const rows = optionsOf(st, sc).map((o) => ({...o, row: classRow(SN[sc.a], o.arg)}));
    return tbl(st, 'dominators', [
      {title: 'Retainer', cls: 'cls', render: (r) => [h('span.pkg', null, pkgOf(r.arg)), shortCls(r.arg)]},
      {title: 'Instances', num: true, render: (r) => fmtN(r.row.count)},
      {title: 'Retained (incl. native)', num: true, render: (r) => fmtMB(r.row.ret)}, ...(sc.b ? [{title: 'Δ', num: true, render: (r) => sign(r.d)}] : [])],
    rows, {to: (r) => ['class', r.arg]});
  }},
  bitmap_hist: {title: (st, sc) => `Bitmaps by dimensions · ${SN[sc.a].label}`, wide: true, render: (st, sc) => {
    const f = classRow(SN[sc.a], 'android.graphics.Bitmap').count / 1214;
    const d = M.BITMAP_DIMS.map((b) => ({label: b.dims, n: Math.round(b.count * f), bytes: b.count * f * b.each, note: b.src}));
    return hist(d);
  }},
  class_trend: {title: (st) => `${shortCls(st.arg)} · retained (incl. native) over time`, render: (st, sc) => {
    const A = SN[sc.a], B = sc.b ? SN[sc.b] : null;
    const a = classRow(A, st.arg);
    return h('div.trend', null,
      h('div.trend-head', null, h('span.trend-big', null, fmtMB(a.ret)), B ? sign(a.ret - classRow(B, st.arg).ret) : null,
        h('span.muted', null, ` · ${fmtN(a.count)} objects`)),
      lines(seriesFor(sc, (s) => classRow(s, st.arg).ret), fmtMB));
  }},
  instances: {title: (st, sc) => `${shortCls(st.arg)} objects · ${SN[sc.a].label}`, render: (st, sc) => {
    const rows = objects(st.arg, SN[sc.a]).slice().sort((a, b) => (b.native_size + b.retained) - (a.native_size + a.retained));
    return tbl(st, 'instances', [
      {title: 'Object', cls: 'mono', render: (r) => r.id}, {title: 'Detail', render: (r) => r.detail},
      {title: 'Retained', num: true, render: (r) => fmtMB(r.retained + r.native_size)}, {title: 'Held by', cls: 'mono', render: (r) => r.held_by}],
    rows, {to: (r) => ['instance', `${st.arg}|${r.id}`], total: rows.total, limit: 7});
  }},
  fields: {title: (st) => `${labelOf(st)} · fields`, render: (st, sc) => {
    const [cls, id] = st.arg.split('|');
    const o = objects(cls, SN[sc.a]).find((x) => x.id === id) || objects(cls, SN[SNAPS[5].id]).find((x) => x.id === id);
    const f = FIELDS[cls] && o ? FIELDS[cls](o) : null;
    if (!f) return h('div.muted', null, o ? '(mock) no field data for this class.' : 'This object is not in snapshot A.');
    return h('div', null,
      h('table.tbl', null, h('tbody', null, f.fields.map(([n, t, v]) => h('tr', null, h('td.mono', null, n), h('td.mono.muted', null, t), h('td.mono', null, String(v)))))),
      h('div.refs-h', null, 'Referenced by'),
      f.refs.map(([c, field, note]) => h('div.ref', {...act(st, 'class', c)}, h('span.pkg', null, pkgOf(c)), shortCls(c),
        h('span.mono', null, '.' + field), h('span.muted', null, ' · ' + note), h('span.wc-z', null, '⤵'))));
  }},
  gc_path: {title: () => 'Path to GC root', render: (st) => gcPath(st.arg.split('|')[0], false)},
  retainers: {title: (st) => `Who retains ${shortCls(st.arg)} · aggregated over all instances`, wide: true, render: (st) => gcPath(st.arg, true)},
  flame: {title: (st, sc) => `${st.kind === 'function' ? 'Under ' + shortFn(st.arg) : 'Native heap'} · unreleased · ${SN[sc.a].label}`, wide: true,
    render: (st, sc) => {
      const A = SN[sc.a];
      return st.kind === 'function' ? flame(st, pivotOn(tree(A), st.arg), true) : flame(st, tree(A), false);
    }},
  callstacks_under: {title: (st) => `Callstacks under ${shortFn(st.arg)}`, wide: true, render: (st, sc) => {
    const rows = optionsOf(st, sc).filter((o) => o.kind === 'callstack');
    if (!rows.length) return h('div.muted', null, 'No allocation site under this function.');
    return tbl(st, 'callstacks_under', [{title: 'Callstack', cls: 'mono', render: (r) => `#${CALLSTACK_ID[r.arg]} ${CS[r.arg].fn}`},
      {title: 'Unreleased', num: true, render: (r) => r.metric}], rows, {to: (r) => ['callstack', r.arg]});
  }},
  callsites_table: {title: (st, sc) => `Allocation sites${st.kind === 'lib' ? ' · ' + st.arg : ''} · ${SN[sc.a].label}${sc.b ? ' vs ' + SN[sc.b].label : ''}`, wide: true,
    render: (st, sc) => {
      const A = SN[sc.a], B = sc.b ? SN[sc.b] : null;
      const rows = callsites(A).filter((c) => st.kind !== 'lib' || c.lib === st.arg)
        .map((c) => ({...c, d: B ? c.v - callsites(B).find((x) => x.key === c.key).v : null})).sort((a, b) => b.v - a.v);
      return tbl(st, 'callsites_table', [
        {title: 'Allocation site', cls: 'mono', render: (r) => [`#${CALLSTACK_ID[r.key]} ${r.fn}`, h('div.sub', null, '← ' + r.caller)]},
        {title: 'Library', cls: 'mono', render: (r) => r.lib}, {title: 'Thread', cls: 'mono', render: (r) => r.thread},
        {title: 'Allocs', num: true, render: (r) => fmtN(r.allocs)}, {title: 'Unreleased', num: true, render: (r) => fmtMB(r.v)},
        ...(B ? [{title: 'Δ vs B', num: true, render: (r) => sign(r.d)}] : [])], rows, {to: (r) => ['callstack', r.key]});
    }},
  libs_table: {title: () => 'Unreleased by library', wide: true, render: (st, sc) => tbl(st, 'libs_table', [
    {title: 'Library', cls: 'mono', render: (r) => r.arg}, {title: 'Unreleased', num: true, render: (r) => r.metric}],
  optionsOf(st, sc), {to: (r) => ['lib', r.arg]})},
  cs_trend: {title: (st) => `#${CALLSTACK_ID[st.arg]} · unreleased over time`, render: (st, sc) => {
    const A = SN[sc.a], B = sc.b ? SN[sc.b] : null;
    const v = (s) => callsites(s).find((c) => c.key === st.arg).v;
    return h('div.trend', null, h('div.trend-head', null, h('span.trend-big', null, fmtMB(v(A))), B ? sign(v(A) - v(B)) : null),
      lines(seriesFor(sc, v), fmtMB));
  }},
  cs_sizes: {title: () => 'Allocation sizes (unreleased)', render: (st, sc) => {
    const A = SN[sc.a];
    const n = callsites(A).find((c) => c.key === st.arg);
    const sz = {tile: [['≤ 64 KiB', 0, 0], ['64 KiB–1 MiB', 0, 0], ['1 MiB', n.allocs, n.v], ['> 1 MiB', 0, 0]],
      bitmap: [['≤ 64 KiB', Math.round(n.allocs * 0.14), n.v * 0.02], ['64 KiB–1 MiB', Math.round(n.allocs * 0.84), n.v * 0.85], ['1 MiB', 0, 0], ['> 1 MiB', Math.round(n.allocs * 0.02), n.v * 0.13]]}[st.arg];
    if (!sz) return h('div.muted', null, '(mock) only tile and bitmap callstacks have size data.');
    return hist(sz.map(([label, c, bytes]) => ({label, n: c, bytes})));
  }},
  cs_stack: {title: () => 'Callstack', wide: true, render: (st) => h('div.stack', null, stackOf(st.arg).map((f, i) =>
    h('div.stk', {style: {paddingLeft: `${i * 14}px`}, ...(i ? act(st, 'function', f) : {})}, i ? '└ ' : '', f)))},
};

function kpis(sc, defs) {
  const A = SN[sc.a], B = sc.b ? SN[sc.b] : null;
  return h('div.kpis', null, defs.map(([l, fn, fmt]) => h('div.kpi', null, h('div.kpi-l', null, l), h('div.kpi-v', null, fmt(fn(A))),
    h('div.kpi-s', null, B ? [sign(fn(A) - fn(B), fmt), ' vs B'] : h('span.muted', null, 'set B to compare')))));
}
function hist(d) {
  const max = Math.max(...d.map((r) => r.n), 1);
  return h('div.hist', null, d.map((r) => h('div.hist-col', {onmousemove: (e) => tip(e, `<b>${r.label}</b>${r.note ? ' · ' + r.note : ''}<br>${fmtN(r.n)} · ${fmtMB(r.bytes)}`), onmouseleave: untip},
    h('div.hist-n', null, r.n ? fmtN(r.n) : ''), h('div.hist-bar', null, h('span', {style: {height: `${r.n / max * 100}%`}})),
    h('div.hist-l', null, r.label), h('div.hist-b', null, r.n ? fmtMB(r.bytes) : '—'))));
}

// ---------------------------------------------------------------------------
// Rendering: landing.

function renderLanding() {
  const recent = h('div.l-recent', null, h('div.l-rh', null, 'Recent sessions'),
    h('div.l-ri', {onclick: () => { buildDemo(); render(); scrollToStep(inv().focus, 'auto'); }},
      h('b', null, `${APP} · v1.4.2 vs v1.4.3-rc1`), h('span.muted', null, ' · Dec 18 · 2 traces · 3 investigations · 3 findings')));
  $('#landing').replaceChildren(h('div.l-in', null,
    h('div.l-brand', null, h('div.logo', null, h('span'), h('span'), h('span'), h('span')), h('span.l-name', null, 'Perfetto'), h('span.badge-gold', null, 'MEMSCOPE')),
    h('h1', null, 'Why is my app using so much memory?'),
    h('div.l-cards', null,
      h('div.l-card.off', {title: 'Live recording is a separate experience (out of scope for this mock)'},
        h('div.l-ic', null, '⦿'), h('div.l-t', null, 'Connect to a live device'),
        h('div.l-d', null, 'Record one or more traces of your app: heap dumps, native allocations, memory maps.'), h('div.l-soon', null, 'coming later')),
      h('div.l-card', {onclick: () => openTraces(['T1', 'T2'])},
        h('div.l-ic', null, '⇪'), h('div.l-t', null, 'Open one or more traces'),
        h('div.l-d', null, 'Drop .pftrace files here, or pick them. Several traces open as one session.'),
        h('div.l-files', null, h('span.muted', null, 'mock picks: '), TRACES.map((t) => h('code', null, t.file))),
        h('div.l-alt', null, h('a', {onclick: (e) => { e.stopPropagation(); openTraces(['T1']); }}, 'or open only the first one')))),
    recent));
}

function openTraces(ids) {
  S = blank();
  S.screen = 'loading';
  const box = h('div.l-load', null, h('div.l-lt', null, `Opening ${ids.length} trace${ids.length > 1 ? 's' : ''}…`),
    ids.map(traceOf).map((t) => h('div.l-lf', null, h('span.spin'), h('code', null, t.file),
      h('span.muted', null, ` · ${t.device} · heap graph, smaps, heapprofd`))));
  $('#landing').replaceChildren(h('div.l-in', null, box));
  setTimeout(() => {
    newSession(ids);
    S.screen = 'session';
    const a = snapsOf(ids[0], APP);
    const iv = newInv('New investigation', {proc: APP, a: a[5].id, b: a[0].id}, {auto: true});
    S.active = iv.id;
    S.suggest[iv.id] = ['Where is the memory going?', ...(ids.length > 1 ? ['Did v1.4.3-rc1 fix it?'] : [])];
    render();
  }, 1100);
}

// ---------------------------------------------------------------------------
// Rendering: session.

function render() {
  $('#landing').hidden = S.screen !== 'landing' && S.screen !== 'loading';
  $('#app').hidden = S.screen !== 'session';
  if (S.screen === 'landing') return renderLanding();
  if (S.screen !== 'session') return;
  renderSide();
  renderHead();
  renderCanvas();
  renderDepthbar();
  renderConvo();
  renderToast();
  renderGrand();
  setTimeout(() => S.flash.clear(), 1600);
}

function sessionCounts() {
  const procs = new Set(SNAPS.filter((s) => S.session.traces.includes(s.trace)).map((s) => s.proc));
  const snaps = SNAPS.filter((s) => S.session.traces.includes(s.trace)).length;
  const n = S.order.length;
  return `${S.session.traces.length} trace${S.session.traces.length > 1 ? 's' : ''} · ${procs.size} processes · ${snaps} snapshots · ${n} investigation${n === 1 ? '' : 's'}`;
}

// The session summary lives in the grand view; the sidebar only keeps a small
// button to open it.
function renderSessionBox() {
  if (S.grand) renderGrand();
}

// Sidebar: one collapsible entry per investigation. The selected one, when
// expanded, shows its steps, where you can go from the step in focus, and the
// alternatives to it.
const MAX_INVS = 5;
function renderSide() {
  $('#s-session').replaceChildren();
  const openGrand = () => { S.grand = true; renderGrand(); };
  // At most five investigations; the current one is always among them.
  let shown = S.order.slice(0, MAX_INVS);
  if (S.order.length > MAX_INVS && !shown.includes(S.active)) shown = [...shown.slice(0, MAX_INVS - 1), S.active];
  const more = S.order.length - shown.length;
  $('#s-invs').replaceChildren(
    h('div.side-h', null, h('span', null, 'INVESTIGATIONS'), h('span.grow'),
      h('button.side-btn.sm', {title: S.session ? `Grand view of the session: ${S.session.title}` : 'Grand view', onclick: openGrand}, '⊞ Grand view'),
      h('button.side-btn.sm', {onclick: () => {
        snapshot();
        const iv = newInv('New investigation', inv().scope, {auto: true});
        S.active = iv.id;
        render();
        bgDescribe();
      }, title: 'New investigation'}, '+')),
    h('div.inv-list4', null, shown.map((id) => {
      const iv = S.invs[id];
      const nf = Object.values(S.steps).filter((st) => st.inv === id).reduce((a, st) => a + st.notes.filter((n) => n.finding).length, 0);
      return h('div.zinv', {class: id === S.active ? 'on' : ''},
        h('div.zinv-t', {onclick: () => id === S.active ? null : switchInv(id)},
          h('span.sdot', {class: iv.status}, iv.status === 'confirmed' ? '✓' : iv.status === 'deadend' ? '✕' : '●'),
          h('span.zinv-n', {title: iv.title}, iv.title),
          nf ? h('span.zf', null, `★${nf}`) : null,
          h('span.zinv-k', {title: 'Steps'}, pathOf(iv).length)));
    }),
    more > 0 ? h('a.inv-more', {onclick: openGrand, title: 'See all of them in the grand view'}, `… ${more} more investigation${more > 1 ? 's' : ''}`) : null));
  $('#s-current').replaceChildren(...invBody(inv()));
}

function invBody(iv) {
  const p = pathOf(iv);
  const focus = ST(iv.focus) || p[p.length - 1];
  const fd = p.indexOf(focus);
  const sc = iv.scope;
  const steps = h('div.steps', null, p.map((st, d) => h('div.sstep', {class: (st === focus ? 'focus ' : '') + (d > fd ? 'after' : ''),
    onclick: () => focusStep(st)},
  h('span.ss-n', null, d), h('span.ss-l', null, labelOf(st)),
  st.notes.some((n) => n.finding) ? h('span.zf', null, '★') : null,
  st.by === 'agent' ? h('span.ss-a', null, '✦') : null,
  st.parent && ST(st.parent).children.length > 1 ? h('span.ss-v', {title: 'This step has alternatives you visited'}, '⑂') : null)));
  const parent = focus.parent ? ST(focus.parent) : null;
  const visited = (st, o) => st.children.some((id) => ST(id).kind === o.kind && ST(id).arg === o.arg);
  const optList = (st, opts, mode) => {
    const ui = st.ui['side_' + mode] || (st.ui['side_' + mode] = {});
    const shown = ui.all ? opts : opts.slice(0, 6);
    return [shown.map((o) => {
      const nx = isNext(st, o.kind, o.arg);
      return h('div.sopt', {class: (nx ? 'on ' : '') + (visited(st, o) ? 'visited' : ''),
        onclick: () => go(st, o.kind, o.arg, {via: 'sidebar'}),
        oncontextmenu: (e) => openMenu(e, [{icon: '⇢', label: 'Open it in a new investigation', run: () => goInNewInv(st, o.kind, o.arg)}], KINDS[o.kind].label(o.arg))},
      h('span.so-ic', null, mode === 'deeper' ? '⤵' : '⇄'),
      h('span.so-l', null, KINDS[o.kind].label(o.arg)),
      nx ? h('span.so-tag', null, 'next') : visited(st, o) ? h('span.so-tag.v', {title: 'Visited: its steps are kept as a version'}, '⑂') : null,
      h('span.grow'),
      o.d !== null && o.d !== undefined ? h('span.so-d', {class: o.d > 0.05 ? 'bad' : o.d < -0.05 ? 'good' : ''}, Math.abs(o.d) < 0.05 ? '±0' : fmtMB(o.d, true)) :
        h('span.so-m', null, o.metric));
    }), opts.length > 6 ? h('a.so-more', {onclick: () => { ui.all = !ui.all; renderSide(); }}, ui.all ? 'show fewer' : `+ ${opts.length - 6} more`) : null];
  };
  const deeper = optionsOf(focus, sc);
  const alts = parent ? optionsOf(parent, sc).filter((o) => !(o.kind === focus.kind && o.arg === focus.arg)) : [];
  return [
    h('div.side-sec', null, h('div.side-h', null, h('span', null, 'CURRENT INVESTIGATION')), steps),
    deeper.length || alts.length ? h('div.side-sec.gap', null,
      ...[deeper.length ? [h('div.side-h', null, h('span', null, 'GO DEEPER FROM ', h('b.side-hb', null, labelOf(focus)))), h('div.sopts', null, optList(focus, deeper, 'deeper'))] : null,
        alts.length ? [h('div.side-h.sub', null, h('span', null, 'ALTERNATIVES TO ', h('b.side-hb', null, labelOf(focus)))), h('div.sopts', null, optList(parent, alts, 'alts'))] : null,
      ].flat(Infinity).filter(Boolean)) : null,
  ].filter(Boolean);
}
const renderCurrent = () => renderSide();

function switchInv(id) {
  S.active = id;
  S.toast = null;
  S.ctx = null;
  render();
  const f = ST(S.invs[id].focus);
  if (f) scrollToStep(f.id, 'auto');
}

function renderHead() {
  const iv = inv();
  const title = h('input.zi-title', {value: iv.title, title: 'Rename investigation'});
  title.addEventListener('change', () => { iv.title = title.value; iv.auto = false; renderSide(); });
  const status = h('select.status-sel', {onchange: (e) => { iv.status = e.target.value; renderSide(); bgDescribe(); }},
    [['open', '● open'], ['confirmed', '✓ confirmed'], ['deadend', '✕ dead end']].map(([v, l]) => h('option', {value: v, selected: iv.status === v}, l)));
  const sc = iv.scope;
  const snapSel = (key, allowNone) => h('select.snap-sel', {class: key, onchange: (e) => setScope({[key]: e.target.value || null})},
    allowNone ? h('option', {value: '', selected: !sc[key]}, '— nothing —') : null,
    S.session.traces.map((tr) => h('optgroup', {label: `${tr} ${traceOf(tr).label}`},
      snapsOf(tr, sc.proc).map((s) => h('option', {value: s.id, selected: sc[key] === s.id}, s.label)))));
  $('#ihead').replaceChildren(h('div.zi-row', null,
    h('span.zi-ic', null, '◇'), title, status,
    iv.origin && S.invs[iv.origin.inv] ? h('a.zi-origin', {onclick: () => switchInv(iv.origin.inv)}, `⇠ from “${S.invs[iv.origin.inv].title}” at ${iv.origin.label}`) : null,
    h('span.grow'),
    h('div.scopebar4', {title: 'Applies to every step of this investigation'},
      h('select.proc-sel', {onchange: (e) => setScope({proc: e.target.value})}, PROCS.map((p) => h('option', {value: p, selected: sc.proc === p}, p))),
      h('span.sb-l', null, 'A'), snapSel('a', false), h('span.sb-l.b', null, 'vs B'), snapSel('b', true))));
}

function renderDepthbar() {
  const iv = inv();
  const p = pathOf(iv);
  const items = [];
  p.forEach((st, d) => {
    if (d) items.push(h('span.db-sep', null, '›'));
    items.push(h('a.db-c', {class: st.id === iv.focus ? 'cur' : '', 'data-sid': st.id, onclick: () => focusStep(st)},
      h('span.db-d', null, String(d)), h('span.db-n', null, labelOf(st)),
      st.parent && ST(st.parent).children.length > 1 ? h('span.db-v', null, '⑂') : null));
  });
  $('#depthbar').replaceChildren(h('div.db-crumbs', null, items));
}

// Every step is a "page": the last one is at least as tall as the viewport,
// so any step can be scrolled to the top, like turning to a new PDF page.
function setPageHeight() {
  $('#canvas').style.setProperty('--pageh', $('#scroll').clientHeight + 'px');
}

function renderCanvas() {
  setPageHeight();
  const iv = inv();
  const p = pathOf(iv);
  const out = [renderSummary(iv, p)];
  p.forEach((st, d) => {
    if (d) out.push(renderConnector(ST(st.parent), st, d));
    out.push(renderStep(st, d, d === p.length - 1));
  });
  $('#canvas').replaceChildren(...out);
}

function findingsOf(p) {
  return p.flatMap((st) => st.notes.filter((n) => n.finding).map((n) => ({n, st})));
}

function renderSummary(iv, p) {
  const fs = findingsOf(p);
  const t = h('div.zs-text', {contenteditable: 'true', 'data-ph': 'What is this investigation about? Write it, or ask the assistant to “tidy up and summarise”.'});
  t.innerHTML = iv.summary || '';
  t.addEventListener('blur', () => { iv.summary = t.innerHTML.trim(); iv.summaryBy = 'you'; });
  return h('div.zsum', null,
    h('div.zs-h', null, h('span.eyebrow', null, 'INVESTIGATION SUMMARY'), iv.summaryBy === 'agent' ? h('span.zby.agent', null, '✦ assistant') : null,
      h('span.grow'), h('span.muted', null, `${scopeText(iv.scope)} · ${p.length} steps · ${fs.length} finding${fs.length === 1 ? '' : 's'}`)),
    t,
    fs.length ? h('div.zs-f', null, fs.map(({n, st}) => h('div.zs-fi', {onclick: () => focusStep(st)},
      h('span.zs-star', null, '★'), h('span', null, firstSentence(n.text)), h('span.zs-at', null, labelOf(st))))) : null);
}

function renderConnector(parent, st, d) {
  const n = parent.children.length, i = parent.sel;
  return h('div.zconn', {style: {'--d': Math.min(d, 5)}},
    h('span.zc-arrow', null, '⤵'), h('span', null, h('b', null, labelOf(st))),
    st.via ? h('span.muted', null, ` · from ${st.via}`) : null,
    st.by === 'agent' ? h('span.zby.agent', null, '✦ assistant') : null,
    n > 1 ? h('span.zc-ver', {title: parent.children.map((id, k) => `${k + 1}. ${labelOf(ST(id))}`).join('\n')},
      h('button', {disabled: i === 0, onclick: () => pickVersion(parent, i - 1)}, '‹'), `${i + 1}/${n}`,
      h('button', {disabled: i === n - 1, onclick: () => pickVersion(parent, i + 1)}, '›')) : null);
}

function stepMenu(e, st, d) {
  openMenu(e, [
    {icon: st.collapsed ? '▾' : '▸', label: st.collapsed ? 'Expand' : 'Fold to one line', run: () => { st.collapsed = !st.collapsed; st.keepOpen = !st.collapsed; renderCanvas(); }},
    {icon: '✎', label: 'Add a note', run: () => humanNote(st, false)},
    {icon: '★', label: 'Add a finding', run: () => humanNote(st, true)},
    ...st.hidden.map((c) => ({icon: '↺', label: `Show “${CARDS[c].title(st, inv().scope)}” again`, run: () => { st.hidden = st.hidden.filter((x) => x !== c); renderCanvas(); }})),
    {sep: true},
    {icon: '⇢', label: 'Copy the steps down to here into a new investigation', run: () => {
      snapshot();
      const {inv: n} = forkInv(st);
      S.active = n.id;
      render();
    }},
    ...(d ? [{icon: '✕', label: 'Remove this step and the ones after it', run: () => {
      snapshot();
      const p = ST(st.parent);
      p.children.splice(p.children.indexOf(st.id), 1);
      p.sel = -1;
      inv().focus = p.id;
      S.toast = {kind: 'undo', msg: `Removed ${labelOf(st)} and the steps after it.`};
      render();
    }}] : []),
  ], `${d} · ${labelOf(st)}`);
}

function humanNote(st, finding) {
  snapshot();
  const n = addNote(st, '', 'you', finding);
  S.editNote = n.id;
  st.collapsed = false;
  renderCanvas();
}

function stepMetric(st, sc) {
  const A = SN[sc.a];
  switch (st.kind) {
    case 'overview': return `PSS ${fmtMB(total(A))}`;
    case 'java': return fmtMB(comp(A).java);
    case 'native': return fmtMB(comp(A).native);
    case 'maps': return st.arg ? fmtMB(comp(A)[st.arg]) : '';
    case 'class': return `${fmtN(classRow(A, st.arg).count)} objects · ${fmtMB(classRow(A, st.arg).ret)}`;
    case 'callstack': return fmtMB(callsites(A).find((c) => c.key === st.arg).v) + ' unreleased';
    case 'function': return fmtMB(pivotOn(tree(A), st.arg).size) + ' unreleased';
  }
  return '';
}

function renderStep(st, d, isLast) {
  const iv = S.invs[st.inv];
  const sc = iv.scope;
  const cls = `zlvl${st.collapsed ? ' folded' : ''}${S.flash.has(st.id) ? ' flash' : ''}${st.id === iv.focus ? ' focus' : ''}${isLast ? ' last' : ''}`;
  const node = h('div.zl-node', null, String(d));
  if (st.collapsed) {
    const c = childOf(st);
    return h('section', {class: cls, 'data-sid': st.id, style: {'--d': Math.min(d, 5)}, onclick: () => focusStep(st)}, node,
      h('div.zl-strip', null, h('span.zl-kind', null, KINDS[st.kind].cap), h('b', null, labelOf(st)),
        st.why ? h('span.zw-ai', {title: 'Opened by the assistant: ' + st.why.replace(/<[^>]+>/g, '')}, '✦') : null, h('span.muted', null, stepMetric(st, sc)),
        st.notes.length ? h('span.zl-nv', null, `${st.notes.length} note${st.notes.length > 1 ? 's' : ''}`) : null,
        c ? h('span.zl-next', null, '⤵ ', labelOf(c)) : null, h('span.grow'), h('span.zl-expand', null, '▾ expand')));
  }
  const cards = KINDS[st.kind].cards.filter((c) => !st.hidden.includes(c));
  return h('section', {class: cls, 'data-sid': st.id, style: {'--d': Math.min(d, 5)}}, node,
    h('div.zl-card', null,
      st.why ? h('div.zl-why', {class: st.whyClosed ? 'closed' : '',
        onclick: () => { st.whyClosed = !st.whyClosed; rerenderStep(st); },
        title: st.whyClosed ? 'Show why the assistant opened this step' : 'Collapse'},
      h('div.zw-h', null, h('span.zw-ai', null, '✦'), h('span.zw-t', null, 'Why I opened this step'),
        st.whyClosed ? h('span.zw-peek', {html: st.why.replace(/<[^>]+>/g, '')}) : h('span.grow'),
        h('span.zw-c', null, st.whyClosed ? '▾' : '▴')),
      st.whyClosed ? null : h('div.zw-b', {html: st.why})) : null,
      h('div.zl-head', {onclick: () => focusStep(st, false)},
        h('span.zl-kind', null, KINDS[st.kind].cap), h('span.zl-title', null, labelOf(st)),
        st.by === 'agent' ? h('span.zby.agent', null, '✦ assistant') : null,
        h('span.grow'), h('span.zl-metric', null, stepMetric(st, sc)),
        h('button.zbtn.sm', {onclick: (e) => { e.stopPropagation(); humanNote(st, false); }, title: 'Add a note to this step'}, '✎ note'),
        h('button.zbtn.sm.icon', {onclick: (e) => { e.stopPropagation(); st.collapsed = true; st.keepOpen = false; renderCanvas(); }, title: 'Fold to one line'}, '▴'),
        h('button.zbtn.sm.icon', {onclick: (e) => stepMenu(e, st, d), title: 'Step actions'}, '⋯')),
      h('div.zl-views', null,
        st.notes.map((n) => renderNote(n, st)),
        cards.map((c) => renderCard(c, st, sc))),
      isLast && st.children.length && st.sel < 0 ? h('div.zl-alts', null, 'Earlier paths from here: ',
        st.children.map((id, k) => h('a', {onclick: () => pickVersion(st, k)}, '⤵ ' + labelOf(ST(id))))) : null,
      isLast && optionsOf(st, sc).length ? h('div.zl-hint', null, '⤵ Click a row, frame or card to go deeper, or pick from the sidebar.') : null));
}

function renderCard(id, st, sc) {
  const c = CARDS[id];
  let body;
  try {
    body = c.render(st, sc);
  } catch (err) {
    console.error(err);
    body = h('div.muted', null, '(mock) cannot render: ' + err.message);
  }
  if (c.bare) return h('div.zv.bare', {class: (c.wide ? 'full' : 'half'), 'data-card': id}, body);
  return h('div.zv', {class: (c.wide ? 'full' : 'half'), 'data-card': id},
    h('div.zv-head', null, h('span.zv-title', null, c.title(st, sc)), c.sub ? h('span.zv-sub', null, c.sub) : null, h('span.grow'),
      h('button.zv-b', {title: 'Hide this view (⋯ to show it again)', onclick: () => { st.hidden.push(id); renderCanvas(); }}, '×')),
    h('div.zv-body', null, body));
}

function renderNote(n, st) {
  const t = h('div.zn-text', {contenteditable: 'true', 'data-ph': n.finding ? 'What did you establish here?' : 'Write a note…'});
  t.innerHTML = n.text;
  t.addEventListener('blur', () => {
    n.text = t.innerHTML.trim();
    if (!n.text) {
      st.notes = st.notes.filter((x) => x !== n);
      renderCanvas();
    }
    renderSide();
    bgDescribe();
  });
  if (S.editNote === n.id) {
    setTimeout(() => t.focus(), 30);
    S.editNote = null;
  }
  return h('div.zv.full.znote', {class: (n.finding ? 'zfind' : '') + (n.by === 'agent' ? ' agent' : '')},
    h('div.zn-head', null, h('span.eyebrow', {class: n.finding ? 'ok' : ''}, n.finding ? '★ FINDING' : 'NOTE'),
      n.by === 'agent' ? h('span.zby.agent', null, '✦ assistant') : h('span.zby', null, 'you'), h('span.grow'),
      h('button.zv-b', {title: n.finding ? 'Make it a plain note' : 'Promote to finding', onclick: () => { n.text = t.innerHTML; n.finding = !n.finding; render(); bgDescribe(); }}, n.finding ? '☆' : '★'),
      h('button.zv-b', {title: 'Remove', onclick: () => { st.notes = st.notes.filter((x) => x !== n); render(); }}, '×')),
    t);
}

function rerenderStep(st) {
  const el = document.querySelector(`section[data-sid="${st.id}"]`);
  if (!el) return;
  const p = pathOf(inv());
  el.replaceWith(renderStep(st, p.indexOf(st), p.indexOf(st) === p.length - 1));
}

function renderToast() {
  const t = S.toast;
  const el = $('#toast');
  if (!t) return el.classList.remove('on');
  const btns = [];
  if (t.kind === 'version') {
    const st = ST(t.step);
    btns.push(h('button.zbtn.sm', {onclick: () => pickVersion(st, st.children.indexOf(t.prev))}, 'Switch back'));
  }
  if (t.kind !== 'plain') btns.push(h('button.zbtn.sm', {onclick: undo}, 'Undo'));
  el.replaceChildren(h('span.zt-ic', null, t.kind === 'version' ? '⑂' : 'ⓘ'), h('span.zt-msg', null, t.msg), ...btns,
    h('button.zv-b', {onclick: () => { S.toast = null; renderToast(); }}, '×'));
  el.classList.add('on');
}

function scrollToStep(id, behavior = 'smooth') {
  S.spyLockUntil = Date.now() + 900;
  requestAnimationFrame(() => {
    const el = document.querySelector(`section[data-sid="${id}"]`);
    if (el) el.scrollIntoView({behavior, block: 'start'});
  });
}

// Scrolling by hand moves the focus: the sidebar then shows where you can go
// from the step you are reading.
function spy() {
  if (Date.now() < S.spyLockUntil || Date.now() > S.userScrollUntil) return;
  const sc = $('#scroll');
  const top = sc.getBoundingClientRect().top + 90;
  let cur = null;
  document.querySelectorAll('section.zlvl').forEach((el) => {
    if (el.getBoundingClientRect().top <= top) cur = el.dataset.sid;
  });
  if (sc.scrollTop + sc.clientHeight >= sc.scrollHeight - 4) {
    const all = document.querySelectorAll('section.zlvl');
    if (all.length) cur = all[all.length - 1].dataset.sid;
  }
  if (!cur) cur = inv().root;
  if (cur !== inv().focus) {
    inv().focus = cur;
    renderSide();
    renderDepthbar();
    document.querySelectorAll('section.zlvl').forEach((el) => el.classList.toggle('focus', el.dataset.sid === cur));
  }
}

// ---------------------------------------------------------------------------
// Grand view: every investigation, every step visited, on one screen.

// One or two lines on what an investigation has established (in the product,
// written by the assistant in the background, like the session description).
function invSummary(iv) {
  if (iv.summary) return iv.summary;
  const p = pathOf(iv);
  const fs = findingsOf(p);
  if (fs.length) return fs.map((f) => firstSentence(f.n.text)).join(' ');
  const alts = Object.values(S.steps).filter((st) => st.inv === iv.id && !p.includes(st)).length;
  return `Exploring ${p.map(labelOf).join(' › ')}${alts ? `, ${alts} other step${alts > 1 ? 's' : ''} kept as versions` : ''}. No finding yet.`;
}

// Grand view: every investigation as a full-width section, its steps laid out
// left to right as a tree of cards joined by wires. The current path runs
// along the top row; versions you left branch off below it.
function renderGrand() {
  const g = $('#grand');
  g.classList.toggle('on', !!S.grand);
  if (!S.grand) return;
  const CW = 196, CH = 78, GX = 46, GY = 14;
  const open = (iv, st) => { S.active = iv.id; selectPathTo(st); S.grand = false; render(); scrollToStep(st.id, 'auto'); };
  const flow = (iv) => {
    const cells = [];
    let row = 0;
    const place = (st, depth, onPath) => {
      const kids = st.children.map((id, k) => ({st: ST(id), on: onPath && k === st.sel}));
      kids.sort((a, b) => b.on - a.on);
      const me = {st, depth, row, onPath, kids: []};
      cells.push(me);
      if (!kids.length) row++;
      kids.forEach((k) => me.kids.push(place(k.st, depth + 1, k.on)));
      return me;
    };
    place(ST(iv.root), 0, true);
    const cols = Math.max(...cells.map((c) => c.depth)) + 1;
    const W = cols * CW + (cols - 1) * GX + 8, H = row * CH + (row - 1) * GY + 8;
    const X = (c) => 4 + c.depth * (CW + GX), Y = (c) => 4 + c.row * (CH + GY);
    const svg = h('svg', {class: 'gf-wires', width: W, height: H, viewBox: `0 0 ${W} ${H}`});
    for (const c of cells) {
      for (const k of c.kids) {
        const x1 = X(c) + CW, y1 = Y(c) + 24, x2 = X(k) - 6, y2 = Y(k) + 24, mx = x1 + GX / 2;
        const cls = 'gf-w' + (k.onPath ? ' on' : '');
        svg.append(h('path', {class: cls, d: y1 === y2 ? `M${x1},${y1} L${x2},${y2}` : `M${x1},${y1} C${mx},${y1} ${mx},${y2} ${x2},${y2}`}));
        svg.append(h('path', {class: cls + ' head', d: `M${x2},${y2 - 4.5} L${x2 + 6},${y2} L${x2},${y2 + 4.5}Z`}));
      }
    }
    const box = h('div.gf-in', {style: {width: W + 'px', height: H + 'px'}}, svg, cells.map((c) => {
      const st = c.st;
      const fs = st.notes.filter((n) => n.finding);
      const nn = st.notes.filter((n) => !n.finding).length;
      const forks = st.children.length > 1;
      return h('div.gf-c', {class: (c.onPath ? 'on ' : 'alt ') + (st.id === iv.focus ? 'focus ' : '') + (st.by === 'agent' ? 'agent' : ''),
        style: {left: X(c) + 'px', top: Y(c) + 'px', width: CW + 'px', height: CH + 'px'},
        onclick: () => open(iv, st),
        onmousemove: (e) => tip(e, (st.why ? `<div class="tip-why"><b>✦ Why the assistant opened it</b><br>${st.why}</div>` : '') +
          `<div class="tip-hint">${c.onPath ? 'Click: open this step' : 'Click: open this step (switches to this version)'}</div>`),
        onmouseleave: untip},
      h('div.gf-k', null, h('span', null, KINDS[st.kind].cap), h('span.grow'),
        st.by === 'agent' ? h('span.ss-a', {title: 'Taken by the assistant'}, '✦') : null,
        nn ? h('span.gf-nn', {title: `${nn} note${nn > 1 ? 's' : ''}`}, '✎' + (nn > 1 ? nn : '')) : null,
        forks ? h('span.gf-fork', {title: `${st.children.length} ways continue from here`}, `⑂ ${st.children.length}`) : null,
        st.id === iv.focus ? h('span.gf-here', null, 'here') : null),
      h('div.gf-l', null, labelOf(st)),
      fs.length ? h('div.gf-f', {title: fs[0].text.replace(/<[^>]+>/g, '')}, '★ ', firstSentence(fs[0].text).replace(/<[^>]+>/g, '')) :
        h('div.gf-m', null, stepMetric(st, iv.scope)));
    }));
    return h('div.gf', null, box);
  };
  g.replaceChildren(h('div.g-in', null,
    h('div.g-head', null,
      h('div', null, h('div.sess-l', null, 'GRAND VIEW · ' + S.session.when), h('div.g-title', null, S.session.title),
        h('div.g-sub', null, sessionCounts())),
      h('span.grow'),
      h('button.zbtn', {onclick: () => {
        S.grand = false;
        snapshot();
        const iv = newInv('New investigation', inv().scope, {auto: true});
        S.active = iv.id;
        render();
      }}, '+ New investigation'),
      h('button.zbtn', {onclick: () => { S.grand = false; renderGrand(); }}, '× Close')),
    h('div.g-traces', null, S.session.traces.map(traceOf).map((t) => h('div.g-tr', null, h('span.zt-id', null, t.id), h('b', null, t.label),
      h('span.muted', null, ` ${t.when} · ${t.dur} · ${snapsOf(t.id, APP).length + snapsOf(t.id, MEDIA).length} snapshots`)))),
    S.order.map((id) => {
      const iv = S.invs[id];
      const fs = findingsOf(pathOf(iv));
      return h('section.g-inv', {class: id === S.active ? 'on' : ''},
        h('div.g-ih', null,
          h('span.sdot', {class: iv.status}, iv.status === 'confirmed' ? '✓' : iv.status === 'deadend' ? '✕' : '●'),
          h('b.g-it', null, iv.title),
          h('span.zt-chip', null, scopeShort(iv.scope)),
          fs.length ? h('span.zf', null, `★ ${fs.length} finding${fs.length > 1 ? 's' : ''}`) : null,
          iv.origin ? h('span.muted', null, `from “${S.invs[iv.origin.inv].title}”`) : null,
          h('span.grow'),
          id === S.active ? h('span.g-cur', null, 'open in the canvas') : null),
        h('div.g-sum', {html: '<span class="g-ai">✦</span> ' + invSummary(iv)}),
        flow(iv));
    }),
    h('div.g-legend', null, h('span.gf-c.on.mini', null, 'current path'), h('span.gf-c.alt.mini', null, 'version you left'),
      ' · ★ finding · ✎ note · ✦ assistant · ⑂ branches · click any card to open that step')));
}

// ---------------------------------------------------------------------------
// Conversation strip (scratch) + scripted assistant.

function renderConvo() {
  const msgs = S.chat[S.active] || [];
  const lastA = [...msgs].reverse().find((m) => m.who === 'agent');
  const log = $('#convo-log');
  log.classList.toggle('on', S.showLog);
  if (S.showLog) {
    log.replaceChildren(h('div.cl-h', null, h('span', null, 'Conversation'), h('span.muted', null, ' · scratch: it drives the canvas but is not part of it'),
      h('span.grow'), h('button.zv-b', {onclick: () => { S.showLog = false; renderConvo(); }}, '×')),
    ...(msgs.length ? msgs.map((m) => h('div.cl-m', {class: m.who}, h('span.cl-who', null, m.who === 'agent' ? '✦' : 'you'), h('span', {html: rich(m.text)}))) :
      [h('div.muted', null, 'Nothing yet.')]));
    wireRefs(log);
  }
  const sug = S.suggest[S.active] || [];
  const last = $('#convo-last');
  if (S.busy) {
    last.replaceChildren(h('span.cv-busy', null, h('span.spin'), S.busy));
  } else {
    last.replaceChildren(...[lastA ? h('span.cv-a', {html: rich(lastA.text)}) :
      h('span.muted', null, 'Build the canvas by clicking, or ask the assistant. The conversation is scratch; the canvas is what stays.'),
    sug.length ? h('span.cv-sug', null, sug.map((s) => h('button.chip', {onclick: () => send(s)}, s))) : null].filter(Boolean));
    wireRefs(last);
  }
  $('#convo-ctx').replaceChildren(S.ctx ? h('span.ctx-chip', null, '✦ ', S.ctx.label, h('a', {onclick: () => { S.ctx = null; renderConvo(); }}, ' ×')) : '');
  $('#convo-hist').textContent = S.showLog ? 'hide' : `history${msgs.length ? ' · ' + msgs.length : ''}`;
}
function rich(t) {
  return t.replace(/\[\[(s\d+)\]\]/g, (_, id) => ST(id) ? `<a class="lref" data-ref="${id}">${labelOf(ST(id))}</a>` : '')
    .replace(/\*\*(.+?)\*\*/g, '<b>$1</b>');
}
function wireRefs(root) {
  root.querySelectorAll('a.lref').forEach((a) => a.addEventListener('click', () => {
    const st = ST(a.dataset.ref);
    selectPathTo(st);
    render();
    scrollToStep(st.id);
  }));
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
function say(text, sug) {
  S.chat[S.active].push({who: 'agent', text});
  S.suggest[S.active] = sug || [];
}

async function send(text) {
  text = text.trim();
  if (!text || S.busy) return;
  const iv = inv();
  S.chat[iv.id].push({who: 'you', text: S.ctx ? `${text} [about ${S.ctx.label}]` : text});
  S.ctx = null;
  S.suggest[iv.id] = [];
  $('#convo-input').value = '';
  for (const st of plan(text)) {
    S.busy = st.busy;
    renderConvo();
    await sleep(650);
    if (st.run) st.run();
  }
  S.busy = false;
  renderConvo();
  renderSide();
  bgDescribe();
}

// Why the assistant opens a step: the prelude at the top of the step's card.
const WHY = {
  'native:': 'The overview shows native at <b>580 MB, +460 MB</b> since #1: 85% of the growth. I start where the growth is.',
  'flamegraph:': 'heapprofd saw <b>460 MB unreleased</b>. The flamegraph shows which code paths hold it, so I can tell framework from app code.',
  'function:mandel::TileRenderer::render': 'After bitmap decoding, the biggest subtree is <code>TileRenderer::render</code> (182 MB), and it is app code, not the framework. Pivoting on it shows everything it allocates.',
  'callstack:tile': 'There is a single allocation site under <code>TileRenderer::render</code>. Its trend and size histogram tell a leak (steady growth, fixed size) from a cache (plateau).',
  'java:': 'Bitmap pixels are native memory owned by Java objects, so the way in is the Java heap, not the native flamegraph.',
  'classes:': 'Classes ranks types by retained size <i>including registered native</i>, which is where bitmap pixels count.',
  'class:android.graphics.Bitmap': '<code>android.graphics.Bitmap</code> retains <b>300 MB</b>, ×7.6 since #1: the fastest-growing class.',
  'retainers:android.graphics.Bitmap': '1,214 bitmaps alive at once is far more than one screen needs. Aggregating their paths to the GC root shows who keeps them.',
  'native:@fix': 'To check the fix I compare like with like: <b>T2 #6 against T1 #6</b>, the same moment of the same scenario. The tile leak was native.',
  'callsites:@fix': 'Allocation sites list every callsite with its Δ, so I can see whether <code>TileRenderer::allocBuffer</code> dropped and whether anything else grew.',
};
const whyOf = (k, a, tag) => WHY[`${k}:${a}${tag ? '@' + tag : ''}`] || WHY[`${k}:${a}`] || null;

// Walk (or reuse) a chain of steps from the root, as the assistant.
function walk(chain, tag) {
  let st = ST(inv().root);
  for (const [k, a] of chain) st = go(st, k, a, {quiet: true, by: 'agent', via: labelOf(st), why: whyOf(k, a, tag)});
  S.toast = null;
  S.flash.add(st.id);
  render();
  scrollToStep(st.id, 'auto');
  return st;
}

function plan(text) {
  const q = text.toLowerCase();
  if (/tidy|summar|clean|organi/.test(q)) {
    return [{busy: 'Reading the canvas…'}, {busy: 'Folding and summarising…', run: () => {
      snapshot();
      const iv = inv();
      const p = pathOf(iv);
      p.forEach((st, d) => { st.collapsed = d < p.length - 1; st.keepOpen = false; });
      iv.focus = p[p.length - 1].id;
      const fs = findingsOf(p);
      iv.summary = fs.length ? `<b>${fs.length} finding${fs.length > 1 ? 's' : ''}.</b> ` + fs.map((f) => firstSentence(f.n.text)).join(' ') :
        `Exploring ${p.map(labelOf).join(' › ')}; no finding yet.`;
      iv.summaryBy = 'agent';
      S.toast = {kind: 'undo', msg: 'The assistant folded the earlier steps and wrote the summary.'};
      render();
      $('#scroll').scrollTop = 0;
      say(`Folded the first ${p.length - 1} steps and wrote the summary at the top. Undo is in the toast.`);
    }}];
  }
  if (/fix|rc1|1\.4\.3|compare|regress/.test(q)) {
    if (!S.session.traces.includes('T2')) return [{busy: 'Thinking…', run: () => say('This session has only one trace. Open v1.4.3-rc1 too to compare.')}];
    return [{busy: 'Comparing T2 #6 with T1 #6…', run: () => {
      snapshot();
      // A new question gets its own investigation (unless this one is empty).
      let iv = inv();
      if (pathOf(iv).length > 1) {
        const msgs = S.chat[iv.id];
        iv = newInv('Does v1.4.3-rc1 fix it?', iv.scope, {origin: {inv: iv.id, step: iv.root, label: 'Overview'}});
        S.chat[iv.id] = [msgs[msgs.length - 1]];
        msgs.push({who: 'agent', text: 'That is a different question: I opened a new investigation for it, “Does v1.4.3-rc1 fix it?”.'});
        S.active = iv.id;
      }
      iv.scope = {proc: APP, a: 'T2.a6', b: 'T1.a6'};
      iv.auto = false;
      iv.title = 'Does v1.4.3-rc1 fix it?';
      render();
    }}, {busy: 'Going to Native memory › Allocation sites…', run: () => {
      const st = walk([['native', ''], ['callsites', '']], 'fix');
      noteOnce(st, '<b>The tile leak is gone</b>: <code>TileRenderer::allocBuffer</code> drops by 181 MB (182 → 1 MB). Bitmap pixels are unchanged (+0): that leak is still there.', 'agent', true);
      render();
      scrollToStep(st.id, 'auto');
      say(`Set the scope to **T2 #6 vs T1 #6** and went to [[${st.id}]]: the tile leak is fixed, the bitmap one is not.`, ['Why are bitmaps growing?', 'Tidy up and summarise']);
    }}];
  }
  if (/bitmap|java|image|retain/.test(q)) {
    return [{busy: 'Going to Java memory › Classes › Bitmap…', run: () => {
      const st = walk([['java', ''], ['classes', ''], ['class', 'android.graphics.Bitmap']]);
      noteOnce(st, 'Tiny on the Java heap, but they hold <b>300 MB of native pixels</b>, ×7.6 since #1.', 'agent');
      render();
      scrollToStep(st.id, 'auto');
    }}, {busy: 'Finding who retains them…', run: () => {
      const st = walk([['java', ''], ['classes', ''], ['class', 'android.graphics.Bitmap'], ['retainers', 'android.graphics.Bitmap']]);
      noteOnce(st, 'All 1,214 bitmaps share one path: <code>ImageCache.sInstance → mCache</code>, an <code>LruCache</code> sized by <b>entry count (2000)</b>, not bytes.', 'agent', true);
      render();
      scrollToStep(st.id, 'auto');
      say(`Went down to [[${st.id}]]: every bitmap is held by ImageCache's LruCache, which counts entries, not bytes.`, ['Tidy up and summarise']);
    }}];
  }
  if (/where|grow|memory|why|leak|native|tile/.test(q)) {
    return [{busy: 'Reading the overview…'}, {busy: 'Going to Native memory › Flamegraph…', run: () => {
      const st = walk([['native', ''], ['flamegraph', '']]);
      noteOnce(ST(st.parent), 'Native is <b>+460 MB</b> of the +542 MB growth (85%).', 'agent');
      render();
    }}, {busy: 'Following TileRenderer::render…', run: () => {
      const st = walk([['native', ''], ['flamegraph', ''], ['function', 'mandel::TileRenderer::render'], ['callstack', 'tile']]);
      noteOnce(st, 'TileRenderer::allocBuffer makes <b>182 allocations of exactly 1 MiB</b> and frees none: one per rendered tile.', 'agent', true);
      render();
      scrollToStep(st.id, 'auto');
      say(`Most of the growth is native. I went down the flamegraph to [[${st.id}]]: 182 × 1 MiB, never freed.`,
        ['Why are bitmaps growing?', ...(S.session.traces.includes('T2') ? ['Did v1.4.3-rc1 fix it?'] : []), 'Tidy up and summarise']);
    }}];
  }
  return [{busy: 'Thinking…', run: () => say('(mock) This scripted assistant knows only a few prompts:',
    ['Where is the memory going?', 'Why are bitmaps growing?', 'Did v1.4.3-rc1 fix it?', 'Tidy up and summarise'])}];
}

// ---------------------------------------------------------------------------
// The explored session.

function buildDemo() {
  S = blank();
  S.screen = 'session';
  newSession(['T1', 'T2']);
  const growth = {proc: APP, a: 'T1.a6', b: 'T1.a1'};

  const a = newInv('Why does PSS grow by 540 MB?', growth);
  S.active = a.id;
  const r = ST(a.root);
  addNote(r, 'Scrolling the feed for 2 minutes: PSS goes from 618 MB to 1.16 GB and never comes down.', 'you');
  const j = go(r, 'java', '', {quiet: true, via: 'Where is the memory'});
  addNote(j, 'Java only +60 MB: not the main story.', 'you');
  const n = go(r, 'native', '', {quiet: true, via: 'Where is the memory'});
  n.why = null;
  addNote(n, 'Native is <b>+460 MB</b> of the +542 MB growth (85%).', 'agent');
  const f = go(n, 'flamegraph', '', {quiet: true, by: 'agent', via: 'Native memory', why: whyOf('flamegraph', '')});
  const fn = go(f, 'function', 'mandel::TileRenderer::render', {quiet: true, by: 'agent', via: 'Flamegraph', why: whyOf('function', 'mandel::TileRenderer::render')});
  const cs = go(fn, 'callstack', 'tile', {quiet: true, by: 'agent', via: 'TileRenderer::render', why: whyOf('callstack', 'tile')});
  addNote(cs, 'TileRenderer::allocBuffer makes <b>182 allocations of exactly 1 MiB</b> and frees none: one per rendered tile.', 'agent', true);
  a.summary = '<b>Native tile buffers leak</b>: <code>TileRenderer::render</code> never frees its 1 MiB buffer (182 MB by #6). Bitmaps are the other half of native growth: see “Bitmaps retained by ImageCache”.';
  a.summaryBy = 'you';
  S.chat[a.id] = [{who: 'you', text: 'where is the memory going?'},
    {who: 'agent', text: `Most of the growth is native. I went down the flamegraph to [[${cs.id}]]: 182 × 1 MiB, never freed.`}];
  S.suggest[a.id] = ['Why are bitmaps growing?', 'Did v1.4.3-rc1 fix it?', 'Tidy up and summarise'];

  const b = newInv('Bitmaps retained by ImageCache', growth, {origin: {inv: a.id, step: r.id, label: 'Overview'}});
  S.active = b.id;
  b.status = 'confirmed';
  const bj = go(ST(b.root), 'java', '', {quiet: true});
  const bc = go(bj, 'classes', '', {quiet: true});
  go(bc, 'class', 'byte[]', {quiet: true});
  const bb = go(bc, 'class', 'android.graphics.Bitmap', {quiet: true});
  addNote(bb, 'byte[] grew too, but only +9 MB: Bitmap is the one.', 'you');
  const bo = go(bb, 'instance', 'android.graphics.Bitmap|0x12c4a040', {quiet: true});
  addNote(bo, 'All 1,214 bitmaps share this path: <code>ImageCache.sInstance → mCache</code>, an <code>LruCache</code> sized by <b>entry count</b>, not bytes.', 'you', true);
  b.summary = 'ImageCache’s LruCache is bounded by entries, not bytes. Fix: override <code>sizeOf()</code>.';
  b.summaryBy = 'you';

  const c = newInv('Does v1.4.3-rc1 fix it?', {proc: APP, a: 'T2.a6', b: 'T1.a6'});
  S.active = c.id;
  const cn = go(ST(c.root), 'native', '', {quiet: true, by: 'agent', why: whyOf('native', '', 'fix')});
  const cc = go(cn, 'callsites', '', {quiet: true, by: 'agent', why: whyOf('callsites', '', 'fix')});
  addNote(cc, '<b>The tile leak is gone</b>: <code>TileRenderer::allocBuffer</code> drops by 181 MB. Bitmap pixels are unchanged: that leak is still there.', 'agent', true);

  S.session.desc = '3 findings across 3 investigations: TileRenderer::allocBuffer leaks 1 MiB per tile (fixed in v1.4.3-rc1); ImageCache retains all 1,214 bitmaps (LruCache sized by entries); the bitmap leak is still in v1.4.3-rc1. 2 still open.';
  S.session.descAt = Date.now();
  S.active = a.id;
  S.undo = [];
}

// ---------------------------------------------------------------------------
// Wiring.

function init() {
  S = blank();
  if (/[?&]demo\b/.test(location.search)) {
    buildDemo();
    render();
    scrollToStep(inv().focus, 'auto');
    return wire();
  }
  if (/[?&]fresh\b/.test(location.search)) {
    openTraces(['T1', 'T2']);
    return wire();
  }
  render();
  wire();
}
function wire() {
  const sc = $('#scroll');
  sc.addEventListener('scroll', () => requestAnimationFrame(spy), {passive: true});
  const userScroll = () => { S.userScrollUntil = Date.now() + 400; };
  sc.addEventListener('wheel', userScroll, {passive: true});
  sc.addEventListener('touchmove', userScroll, {passive: true});
  sc.addEventListener('keydown', userScroll);
  $('#convo-input').addEventListener('keydown', (e) => { if (e.key === 'Enter') send(e.target.value); });
  $('#convo-hist').addEventListener('click', () => { S.showLog = !S.showLog; renderConvo(); });
  $('#btn-home').addEventListener('click', () => { S = blank(); render(); });
  document.addEventListener('click', (e) => { if (!e.target.closest('#menu')) closeMenu(); });
  document.addEventListener('keydown', (e) => {
    if ((e.metaKey || e.ctrlKey) && e.key === 'z' && !e.target.closest('[contenteditable],input')) { e.preventDefault(); undo(); }
    if (e.key === 'Escape') { closeMenu(); if (S.grand) { S.grand = false; renderGrand(); } }
  });
  window.addEventListener('resize', setPageHeight);
  window.__S = () => S;
}

init();
})();
