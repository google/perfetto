// Widget registry for the agentic Memscope prototype.
//
// Every widget is a typed spec: {kind, params}. The same definition serves
// three roles:
//   - the agent's tool schema   (show_view / present)
//   - the human's insert form   (the "/" palette, param chips)
//   - the persisted cell        (what gets forked, shared and replayed)
//
// A definition provides:
//   label, group, icon, desc       palette metadata
//   params / defaults              schema of the spec
//   title(p)                       cell title
//   sql(p, env)                    provenance shown under the cell
//   data(p, env)                   mock data (in the product: a TP query)
//   summary(p, d, env)             compact text the agent gets back from the
//                                  tool call ("show and read" in one step)
//   render(p, d, api)              DOM

(() => {
'use strict';

const M = window.MOCK;

// ---------------------------------------------------------------------------
// Tiny DOM + formatting helpers (shared with app.js through window.UI).

function h(tag, attrs, ...kids) {
  const [name, ...classes] = tag.split('.');
  const el = name === 'svg' || SVG_TAGS.has(name) ?
    document.createElementNS('http://www.w3.org/2000/svg', name) :
    document.createElement(name || 'div');
  if (classes.length) el.setAttribute('class', classes.join(' '));
  if (attrs) {
    for (const [k, v] of Object.entries(attrs)) {
      if (v === undefined || v === null || v === false) continue;
      if (k.startsWith('on')) el.addEventListener(k.slice(2), v);
      else if (k === 'style' && typeof v === 'object') Object.assign(el.style, v);
      else if (k === 'html') el.innerHTML = v;
      else if (k === 'class') el.setAttribute('class', (el.getAttribute('class') || '') + ' ' + v);
      else el.setAttribute(k, v === true ? '' : v);
    }
  }
  for (const k of kids.flat(Infinity)) {
    if (k === null || k === undefined || k === false) continue;
    el.append(k instanceof Node ? k : document.createTextNode(String(k)));
  }
  return el;
}
const SVG_TAGS = new Set(['path', 'rect', 'line', 'circle', 'text', 'g', 'polyline', 'tspan', 'title', 'defs', 'pattern', 'clipPath']);

function fmtMB(v, signed) {
  const sign = signed && v > 0 ? '+' : (v < 0 ? '−' : '');
  const a = Math.abs(v);
  let s;
  if (a >= 1024) s = (a / 1024).toFixed(2) + ' GB';
  else if (a >= 10) s = Math.round(a) + ' MB';
  else if (a >= 1) s = a.toFixed(1) + ' MB';
  else if (a * 1024 >= 1) s = Math.round(a * 1024) + ' KB';
  else if (a === 0) s = '0';
  else s = Math.round(a * 1024 * 1024) + ' B';
  return sign + s;
}
function fmtN(v, signed) {
  const sign = signed && v > 0 ? '+' : (v < 0 ? '−' : '');
  return sign + Math.abs(Math.round(v)).toLocaleString('en-US');
}
function shortCls(c) {
  if (c.endsWith('[]')) return c;
  const parts = c.split('.');
  return parts[parts.length - 1];
}
function pkgOf(c) {
  const i = c.lastIndexOf('.');
  return i > 0 && !c.endsWith('[]') ? c.slice(0, i + 1) : '';
}
function catOf(key) {
  return M.CATEGORIES.find((c) => c.key === key);
}
function dumpOf(p, env) {
  return p.dump === 'scope' || p.dump === undefined ? env.scopeDump : p.dump;
}
function dumpLabel(d) {
  return M.DUMPS[d - 1].label;
}

// ---------------------------------------------------------------------------
// Shared chart bits.

function niceTicks(max) {
  const raw = (max || 1) / 3;
  const mag = 10 ** Math.floor(Math.log10(raw));
  const step = [1, 2, 5, 10].map((s) => s * mag).find((s) => s >= raw);
  const top = Math.ceil((max || 1) / step) * step;
  const ticks = [];
  for (let v = 0; v <= top + step / 1000; v += step) ticks.push(v);
  return {ticks, top};
}

function lineChart({values, labels, fmt, color, height = 150, annotate}, api) {
  const W = 640, H = height, L = 56, R = 34, T = 14, B = 26;
  const {ticks, top: max} = niceTicks(Math.max(...values));
  const x = (i) => L + (i / (values.length - 1)) * (W - L - R);
  const y = (v) => T + (1 - v / max) * (H - T - B);
  const svg = h('svg', {viewBox: `0 0 ${W} ${H}`, class: 'chart'});
  for (const v of ticks) {
    svg.append(h('line', {x1: L, x2: W - R, y1: y(v), y2: y(v), class: 'grid'}));
    svg.append(h('text', {x: L - 8, y: y(v) + 4, class: 'axis', 'text-anchor': 'end'}, fmt(v)));
  }
  labels.forEach((l, i) => svg.append(h('text', {x: x(i), y: H - 6, class: 'axis', 'text-anchor': 'middle'}, l)));
  const pts = values.map((v, i) => `${x(i)},${y(v)}`).join(' ');
  svg.append(h('path', {d: `M${x(0)},${y(0)} L${pts.replace(/ /g, ' L')} L${x(values.length - 1)},${y(0)} Z`, fill: color, opacity: 0.12}));
  svg.append(h('polyline', {points: pts, fill: 'none', stroke: color, 'stroke-width': 2}));
  values.forEach((v, i) => {
    svg.append(h('circle', {cx: x(i), cy: y(v), r: 4, fill: color, stroke: '#fff', 'stroke-width': 2}));
    svg.append(h('rect', {x: x(i) - 24, y: T, width: 48, height: H - T - B, fill: 'transparent',
      onmousemove: (e) => api.tip(e, `<b>${labels[i]}</b><br>${fmt(v)}`), onmouseleave: api.untip}));
  });
  if (annotate) {
    svg.append(h('text', {x: W - R, y: T + 4, class: 'annot', 'text-anchor': 'end'}, annotate));
  }
  return svg;
}

function table(cols, rows, api, opts = {}) {
  const sortKey = api.ui.sort || opts.sort;
  if (sortKey) {
    const c = cols.find((c) => c.key === sortKey);
    if (c && c.num) rows = [...rows].sort((a, b) => b[sortKey] - a[sortKey]);
  }
  const limit = api.ui.expanded ? rows.length : (opts.limit || 10);
  const shown = rows.slice(0, limit);
  const t = h('table.tbl',
    null,
    h('thead', null, h('tr', null, cols.map((c) => h('th', {
      class: (c.num ? 'num' : '') + (c.key === sortKey ? ' sorted' : ''),
      title: c.num ? 'Sort (view-only: does not change the cell spec)' : null,
      onclick: c.num ? () => { api.ui.sort = c.key; api.rerender(); } : null,
    }, c.title, c.key === sortKey ? ' ▾' : '')))),
    h('tbody', null, shown.map((r) => {
      const key = opts.rowKey ? opts.rowKey(r) : null;
      return h('tr', {
        class: key && api.isSelected(key) ? 'sel' : '',
        onclick: key ? () => api.select(opts.selection(r)) : null,
        oncontextmenu: opts.menu ? (e) => api.menu(e, opts.menu(r)) : null,
      }, cols.map((c) => h('td', {class: (c.num ? 'num ' : '') + (c.cls || '')},
        c.render ? c.render(r) : r[c.key])));
    })),
  );
  const more = (opts.total ?? rows.length) - shown.length;
  return h('div.tbl-wrap', null, t,
    more > 0 || api.ui.expanded ? h('div.tbl-more', null,
      more > 0 ? h('a', {onclick: () => { api.ui.expanded = true; api.rerender(); }},
        rows.length > shown.length ? `Show ${rows.length - shown.length} more` : '') : null,
      more > 0 ? ` · ${fmtN(opts.total ?? rows.length)} rows total` : '',
      api.ui.expanded ? h('a', {onclick: () => { api.ui.expanded = false; api.rerender(); }}, 'Show less') : null,
    ) : null);
}

function swatch(color) {
  return h('span.sw', {style: {background: color}});
}

const CLASS_OPTIONS = ['android.graphics.Bitmap', 'com.example.app.MainActivity', 'byte[]',
  'java.lang.String', 'com.example.app.feed.FeedItem', 'java.util.HashMap$Node'];

// Common actions on a Java class (used by several widgets' context menus).
function classMenu(cls, api) {
  const items = [
    {icon: '▤', label: 'Show objects of this class', run: () => api.addCell('java_objects', {cls, dump: 'scope'})},
    {icon: '↗', label: 'Trend across dumps', run: () => api.addCell('trend', {target: 'class:' + cls, metric: cls === 'android.graphics.Bitmap' ? 'retained_native' : 'count'})},
  ];
  if (cls === 'android.graphics.Bitmap' || cls === 'com.example.app.MainActivity') {
    items.push({icon: '⛓', label: 'Path to GC root', run: () => api.addCell('path_to_root', {object: cls === 'android.graphics.Bitmap' ? 'bitmap' : 'activity'})});
  }
  items.push({sep: true});
  items.push({icon: '◎', label: 'Use as context for my next question', run: () => api.select({kind: 'class', value: cls, label: shortCls(cls)})});
  items.push({icon: '⇢', label: 'New lead about this…', run: () => api.newLeadAsk({kind: 'class', value: cls, label: shortCls(cls)})});
  return items;
}

function callsiteMenu(key, label, api) {
  return [
    {icon: '↗', label: 'Trend of this callstack', run: () => api.addCell('trend', {target: 'callsite:' + key, metric: 'unreleased'})},
    {icon: '▥', label: 'Allocation sizes', run: () => api.addCell('histogram', {source: 'alloc_sizes:' + key})},
    {sep: true},
    {icon: '◎', label: 'Use as context for my next question', run: () => api.select({kind: 'callsite', value: key, label})},
    {icon: '⇢', label: 'New lead about this…', run: () => api.newLeadAsk({kind: 'callsite', value: key, label})},
  ];
}

// ---------------------------------------------------------------------------
// The registry.

const W = {};

W.composition = {
  label: 'Composition over time', group: 'Scope', icon: '◭',
  desc: 'smaps categories across snapshots; click a dump to re-scope the lead',
  params: {},
  defaults: {},
  title: () => 'Memory composition over time · PSS',
  sql: () => `INCLUDE PERFETTO MODULE android.memory.process;
SELECT ts, category, SUM(pss) AS pss
FROM android_process_smaps_by_category   -- 6 snapshots
WHERE upid = $upid GROUP BY ts, category ORDER BY ts;`,
  data: () => M.DUMPS.map((d, i) => ({dump: d, total: M.totalAt(i),
    cats: Object.fromEntries(M.CATEGORIES.map((c) => [c.key, M.COMPOSITION[c.key][i]]))})),
  summary: (p, d) => {
    const a = d[0].total, b = d[d.length - 1].total;
    return `PSS ${fmtMB(a)} → ${fmtMB(b)} (${fmtMB(b - a, true)}) over 6 snapshots; ` +
      M.CATEGORIES.map((c) => `${c.label} ${fmtMB(d[0].cats[c.key])}→${fmtMB(d[5].cats[c.key])}`).join(', ');
  },
  render: (p, d, api) => {
    const Wd = 760, H = 230, L = 56, R = 120, T = 12, B = 28;
    const max = 1200;
    const x = (t) => L + (t / 130) * (Wd - L - R);
    const y = (v) => T + (1 - v / max) * (H - T - B);
    const svg = h('svg', {viewBox: `0 0 ${Wd} ${H}`, class: 'chart'});
    for (const v of [0, 256, 512, 768, 1024]) {
      svg.append(h('line', {x1: L, x2: Wd - R, y1: y(v), y2: y(v), class: 'grid'}));
      svg.append(h('text', {x: L - 8, y: y(v) + 4, class: 'axis', 'text-anchor': 'end'}, v === 1024 ? '1 GB' : v ? v + ' MB' : '0'));
    }
    const base = d.map(() => 0);
    for (const c of M.CATEGORIES) {
      const top = d.map((r, i) => base[i] + r.cats[c.key]);
      const up = d.map((r, i) => `${x(r.dump.t)},${y(top[i])}`).join(' L');
      const down = d.map((r, i) => `${x(r.dump.t)},${y(base[i])}`).reverse().join(' L');
      svg.append(h('path', {d: `M${up} L${down} Z`, fill: c.color, opacity: 0.85, stroke: '#fff', 'stroke-width': 1.5}));
      // Direct label at the right end.
      const mid = (top[5] + base[5]) / 2;
      if (top[5] - base[5] > 30) {
        svg.append(h('text', {x: Wd - R + 8, y: y(mid) + 4, class: 'lbl'}, `${c.label} ${fmtMB(d[5].cats[c.key])}`));
      }
      base.splice(0, base.length, ...top);
    }
    const sel = api.env.scopeDump;
    d.forEach((r, i) => {
      const cx = x(r.dump.t);
      const isSel = r.dump.idx === sel;
      svg.append(h('line', {x1: cx, x2: cx, y1: T, y2: H - B, class: isSel ? 'cursor sel' : 'cursor'}));
      svg.append(h('text', {x: cx, y: H - 8, class: 'axis' + (isSel ? ' strong' : ''), 'text-anchor': 'middle'}, r.dump.label));
      svg.append(h('rect', {x: cx - 30, y: T, width: 60, height: H - T - B, fill: 'transparent', style: 'cursor:pointer',
        onclick: () => api.setScope(r.dump.idx),
        onmousemove: (e) => api.tip(e, `<b>Dump ${r.dump.label}</b> · PSS ${fmtMB(r.total)}<br>` +
          [...M.CATEGORIES].reverse().map((c) => `<span class="sw" style="background:${c.color}"></span>${c.label} ${fmtMB(r.cats[c.key])}`).join('<br>') +
          '<div class="tip-hint">Click to re-scope this lead to this dump (a new step)</div>'),
        onmouseleave: api.untip}));
    });
    return h('div', null,
      h('div.legend', null, M.CATEGORIES.map((c) => h('span', null, swatch(c.color), c.label))),
      svg);
  },
};

W.breakdown = {
  label: 'Breakdown bar', group: 'Present', icon: '▭',
  desc: 'one horizontal bar split into parts (growth, snapshot, reachability)',
  params: {
    mode: {type: 'enum', options: ['growth', 'snapshot', 'reachability']},
    from: {type: 'dumpnum', showIf: (p) => p.mode === 'growth'},
    to: {type: 'dumpnum', showIf: (p) => p.mode === 'growth'},
    dump: {type: 'dump', showIf: (p) => p.mode !== 'growth'},
  },
  defaults: {mode: 'growth', from: 1, to: 6, dump: 'scope'},
  title: (p) => p.mode === 'growth' ? `Where the growth went · ${dumpLabel(p.from)} → ${dumpLabel(p.to)}` :
    p.mode === 'reachability' ? 'Java heap reachability' : 'Where did the memory go?',
  sql: (p) => p.mode === 'reachability' ?
    `SELECT reachable, SUM(self_size) FROM heap_graph_object\nWHERE upid = $upid AND graph_sample_ts = $dump GROUP BY reachable;` :
    `SELECT category, SUM(pss) FROM android_process_smaps_by_category\nWHERE upid = $upid AND ts IN ($from, $to) GROUP BY category;`,
  data: (p, env) => {
    if (p.mode === 'reachability') {
      return [
        {label: 'Reachable', color: '#4285f4', v: 206.9},
        {label: 'Unreachable (awaiting GC)', color: '#9aa0a6', v: 3.1},
      ];
    }
    if (p.mode === 'growth') {
      return M.CATEGORIES.map((c) => ({label: c.label, color: c.color,
        v: M.COMPOSITION[c.key][p.to - 1] - M.COMPOSITION[c.key][p.from - 1]})).filter((r) => r.v > 0)
        .sort((a, b) => b.v - a.v);
    }
    const i = dumpOf(p, env) - 1;
    return M.CATEGORIES.map((c) => ({label: c.label, color: c.color, v: M.COMPOSITION[c.key][i]}));
  },
  summary: (p, d) => {
    const tot = d.reduce((s, r) => s + r.v, 0);
    return `total ${fmtMB(tot, p.mode === 'growth')}: ` + d.map((r) => `${r.label} ${fmtMB(r.v)} (${Math.round(r.v / tot * 100)}%)`).join(', ');
  },
  render: (p, d, api) => {
    const tot = d.reduce((s, r) => s + r.v, 0);
    return h('div.breakdown', null,
      h('div.bd-head', null, h('span.bd-total', null, fmtMB(tot, p.mode === 'growth')),
        h('span.muted', null, p.mode === 'growth' ? ' total growth' : p.mode === 'reachability' ? ' Java heap' : ' PSS')),
      h('div.bd-bar', null, d.map((r) => h('div.bd-seg', {
        style: {flex: `${r.v} 0 0`, background: r.color},
        onmousemove: (e) => api.tip(e, `<b>${r.label}</b><br>${fmtMB(r.v, p.mode === 'growth')} · ${Math.round(r.v / tot * 100)}%`),
        onmouseleave: api.untip,
      }, r.v / tot > 0.12 ? h('span', null, `${r.label} ${Math.round(r.v / tot * 100)}%`) : null))),
      h('div.bd-legend', null, d.map((r) => h('div', null, swatch(r.color), h('span', null, r.label),
        h('b', null, fmtMB(r.v, p.mode === 'growth')), h('span.muted', null, `${Math.round(r.v / tot * 100)}%`)))));
  },
};

W.kpis = {
  label: 'Stat tiles', group: 'Present', icon: '▦',
  desc: 'headline numbers with deltas',
  params: {set: {type: 'enum', options: ['overview', 'verdict']}, dump: {type: 'dump', showIf: (p) => p.set !== 'verdict'}},
  defaults: {set: 'overview', dump: 'scope'},
  title: (p) => p.set === 'verdict' ? 'Explained growth' : 'Headline',
  sql: () => `SELECT category, pss FROM android_process_smaps_by_category WHERE ts IN ($first, $dump);`,
  data: (p, env) => {
    const i = dumpOf(p, env) - 1;
    if (p.set === 'verdict') {
      return [
        {label: 'PSS growth', v: fmtMB(M.totalAt(5) - M.totalAt(0), true), sub: '#1 → #6 · 2m 10s'},
        {label: 'Explained by findings', v: '461 MB', sub: '85% of growth', good: true},
        {label: 'Bugs found', v: '3', sub: 'in 3 leads'},
        {label: 'Ruled out', v: '1', sub: 'GC backlog'},
      ];
    }
    return [
      {label: 'PSS', v: fmtMB(M.totalAt(i)), sub: `${fmtMB(M.totalAt(i) - M.totalAt(0), true)} vs #1`, bad: i > 0},
      {label: 'Native', v: fmtMB(M.COMPOSITION.native[i]), sub: `${fmtMB(M.COMPOSITION.native[i] - M.COMPOSITION.native[0], true)} vs #1`, bad: i > 0},
      {label: 'Java heap', v: fmtMB(M.COMPOSITION.java[i]), sub: `${fmtMB(M.COMPOSITION.java[i] - M.COMPOSITION.java[0], true)} vs #1`},
      {label: 'Graphics', v: fmtMB(M.COMPOSITION.graphics[i]), sub: `${fmtMB(M.COMPOSITION.graphics[i] - M.COMPOSITION.graphics[0], true)} vs #1`},
    ];
  },
  summary: (p, d) => d.map((k) => `${k.label} ${k.v} (${k.sub})`).join('; '),
  render: (p, d) => h('div.kpis', null, d.map((k) => h('div.kpi', null,
    h('div.kpi-l', null, k.label), h('div.kpi-v', null, k.v),
    h('div.kpi-s', {class: k.bad ? 'bad' : k.good ? 'good' : ''}, k.sub)))),
};

W.ranked = {
  label: 'Stack-ranked list', group: 'Present', icon: '☰',
  desc: 'ranked items with inline bars and deltas',
  params: {metric: {type: 'enum', options: ['class_growth', 'callsite', 'explained']},
    from: {type: 'dumpnum', showIf: (p) => p.metric === 'class_growth'}, to: {type: 'dumpnum', showIf: (p) => p.metric !== 'explained'}},
  defaults: {metric: 'class_growth', from: 1, to: 6},
  title: (p) => ({class_growth: `Java classes by growth (retained + native) · ${dumpLabel(p.from)} → ${dumpLabel(p.to)}`,
    callsite: 'Native callsites by unreleased bytes', explained: 'Growth explained, by root cause'})[p.metric],
  sql: (p) => p.metric === 'class_growth' ?
    `-- diff of heap_graph_class_aggregation between two dumps\nSELECT cls, b.retained + b.retained_native - a.retained - a.retained_native AS delta ...` :
    p.metric === 'explained' ? '-- built from findings ledger (no SQL)' :
    `SELECT frame, SUM(size) FROM experimental_flamegraph(...) WHERE unreleased GROUP BY frame;`,
  data: (p) => {
    if (p.metric === 'explained') {
      return [
        {label: 'ImageCache: LruCache bounded by entries, not bytes', v: 260, lead: 'Bitmaps retained by ImageCache'},
        {label: 'TileRenderer::render leaks its tile buffer', v: 182, lead: 'Native tile buffers never freed'},
        {label: 'MainActivity leaked via ImageCache.mListeners (×3)', v: 19, lead: 'Destroyed MainActivity instances'},
        {label: 'Unexplained', v: 81, muted: true},
      ];
    }
    if (p.metric === 'callsite') {
      return M.nativeCallsitesAt(p.to).map((c) => ({label: c.fn, v: c.unreleased, key: c.key}));
    }
    const a = M.javaClassesAt(p.from), b = M.javaClassesAt(p.to);
    return b.map((r) => {
      const o = a.find((x) => x.cls === r.cls);
      return {label: r.cls, v: r.retained + r.retained_native - o.retained - o.retained_native,
        sub: `${fmtN(o.count)} → ${fmtN(r.count)} objs`, cls: r.cls};
    }).filter((r) => r.v > 0.5).sort((x, y) => y.v - x.v).slice(0, 8);
  },
  summary: (p, d) => d.map((r) => `${r.label} ${fmtMB(r.v, true)}`).join('; '),
  render: (p, d, api) => {
    const max = Math.max(...d.map((r) => r.v));
    return h('div.ranked', null, d.map((r, i) => h('div.rk-row', {
      class: r.muted ? 'muted' : '',
      oncontextmenu: r.cls ? (e) => api.menu(e, classMenu(r.cls, api)) : r.key ? (e) => api.menu(e, callsiteMenu(r.key, r.label, api)) : null,
    },
    h('span.rk-i', null, i + 1),
    h('span.rk-l', {title: r.label}, r.cls ? [h('span.pkg', null, pkgOf(r.cls)), shortCls(r.cls)] : r.label,
      r.sub ? h('span.rk-sub', null, r.sub) : null,
      r.lead ? h('a.rk-branch', {onclick: () => api.gotoLead(r.lead)}, '▸ ' + r.lead) : null),
    h('span.rk-bar', null, h('span', {style: {width: `${r.v / max * 100}%`}})),
    h('span.rk-v', null, fmtMB(r.v, true)))));
  },
};

W.trend = {
  label: 'Trend card', group: 'Present', icon: '↗',
  desc: 'one class or callstack across all dumps, with growth rate',
  params: {
    target: {type: 'enum', options: ['class:android.graphics.Bitmap', 'class:com.example.app.MainActivity',
      'class:byte[]', 'callsite:tile', 'callsite:bitmap', 'total']},
    metric: {type: 'enum', options: ['count', 'retained', 'retained_native', 'unreleased']},
  },
  defaults: {target: 'class:android.graphics.Bitmap', metric: 'count'},
  title: (p) => {
    if (p.target === 'total') return 'Total PSS across dumps';
    const [k, v] = p.target.split(':');
    if (k === 'class') return `${shortCls(v)} · ${p.metric.replace('_', ' ')} across dumps`;
    return `${M.NATIVE_CALLSITES.find((c) => c.key === v).fn} · unreleased across dumps`;
  },
  sql: (p) => p.target.startsWith('class:') ?
    `SELECT graph_sample_ts, COUNT(*), SUM(native_size) FROM heap_graph_object o\nJOIN heap_graph_class c ON o.type_id = c.id\nWHERE c.name = '${p.target.slice(6)}' AND o.reachable GROUP BY graph_sample_ts;` :
    `SELECT ts, SUM(unreleased) FROM heap_profile_callsite_series\nWHERE callsite_id = $callsite GROUP BY ts;`,
  data: (p) => {
    let values, fmt = fmtMB;
    if (p.target === 'total') values = M.DUMPS.map((_, i) => M.totalAt(i));
    else {
      const [k, v] = p.target.split(':');
      if (k === 'class') {
        const metric = p.metric === 'unreleased' ? 'retained_native' : p.metric;
        values = M.javaClassSeries(v, metric);
        if (metric === 'count') fmt = fmtN;
      } else {
        values = M.NATIVE_CALLSITES.find((c) => c.key === v).series;
      }
    }
    const rate = (values[5] - values[0]) / 130;
    return {values, fmt, rate};
  },
  summary: (p, d) => `${d.values.map((v) => d.fmt(v)).join(' → ')}; ` +
    `${d.fmt === fmtN ? d.rate.toFixed(1) + ' objs/s' : fmtMB(d.rate) + '/s'}, never decreases: ${d.values.every((v, i) => i === 0 || v >= d.values[i - 1])}`,
  render: (p, d, api) => {
    const monotonic = d.values.every((v, i) => i === 0 || v >= d.values[i - 1]);
    const rateS = d.fmt === fmtN ? `${d.rate.toFixed(1)} objs/s` : `${fmtMB(d.rate)}/s`;
    return h('div.trend', null,
      h('div.trend-head', null,
        h('span.trend-big', null, d.fmt(d.values[5])),
        h('span.delta.bad', null, `${d.fmt(d.values[5] - d.values[0], true)} since #1`),
        h('span.pill', {class: monotonic ? 'warn' : ''}, monotonic ? `▲ ${rateS} · never decreases` : rateS)),
      lineChart({values: d.values, labels: M.DUMPS.map((x) => x.label), fmt: d.fmt, color: '#0e7c86'}, api));
  },
};

W.histogram = {
  label: 'Histogram', group: 'Present', icon: '▥',
  desc: 'size distribution of bitmaps or allocations',
  params: {source: {type: 'enum', options: ['bitmap_dims', 'alloc_sizes:tile', 'alloc_sizes:bitmap']}},
  defaults: {source: 'bitmap_dims'},
  title: (p) => ({bitmap_dims: 'Bitmaps by dimensions', 'alloc_sizes:tile': 'Allocation sizes · TileRenderer::allocBuffer',
    'alloc_sizes:bitmap': 'Allocation sizes · Bitmap::allocateHeapBitmap'})[p.source],
  sql: (p) => p.source === 'bitmap_dims' ?
    `INCLUDE PERFETTO MODULE android.bitmaps;\nSELECT width || '×' || height AS dims, COUNT(*), SUM(native_size)\nFROM android_bitmap_objects WHERE upid = $upid GROUP BY dims;` :
    `SELECT size_bucket(size), COUNT(*), SUM(size) FROM heap_profile_allocation\nWHERE callsite_id IN (descendants of $callsite) AND unreleased GROUP BY 1;`,
  data: (p) => {
    if (p.source === 'bitmap_dims') return M.BITMAP_DIMS.map((b) => ({label: b.dims, n: b.count, bytes: b.count * b.each, note: b.src}));
    if (p.source === 'alloc_sizes:tile') {
      return [['≤ 4 KiB', 0, 0], ['4–64 KiB', 0, 0], ['64–256 KiB', 0, 0], ['256 KiB–1 MiB', 0, 0], ['1 MiB', 182, 182], ['> 1 MiB', 0, 0]]
        .map(([label, n, bytes]) => ({label, n, bytes}));
    }
    return [['≤ 4 KiB', 0, 0], ['4–64 KiB', 152, 5.3], ['64–256 KiB', 0, 0], ['256 KiB–1 MiB', 880, 220], ['1 MiB', 0, 0], ['> 1 MiB', 22, 34.7]]
      .map(([label, n, bytes]) => ({label, n, bytes}));
  },
  summary: (p, d) => d.filter((r) => r.n).map((r) => `${r.label}: ${fmtN(r.n)} (${fmtMB(r.bytes)})`).join('; '),
  render: (p, d, api) => {
    const max = Math.max(...d.map((r) => r.n));
    return h('div.hist', null, d.map((r) => h('div.hist-col', {
      onmousemove: (e) => api.tip(e, `<b>${r.label}</b>${r.note ? ' · ' + r.note : ''}<br>${fmtN(r.n)} · ${fmtMB(r.bytes)}`),
      onmouseleave: api.untip,
    },
    h('div.hist-n', null, r.n ? fmtN(r.n) : ''),
    h('div.hist-bar', null, h('span', {style: {height: `${r.n / max * 100}%`}})),
    h('div.hist-l', null, r.label), h('div.hist-b', null, r.n ? fmtMB(r.bytes) : '—'))));
  },
};

W.treemap = {
  label: 'Treemap', group: 'Present', icon: '▚',
  desc: 'memory maps by category › mapping',
  params: {dump: {type: 'dump'}},
  defaults: {dump: 'scope'},
  title: (p, env) => `Memory maps treemap · dump ${dumpLabel(dumpOf(p, env))}`,
  sql: () => `SELECT category, path, pss FROM android_process_smaps WHERE upid = $upid AND ts = $dump;`,
  data: (p, env) => M.smapsAt(dumpOf(p, env)),
  summary: (p, d) => [...d].sort((a, b) => b.pss - a.pss).slice(0, 4).map((m) => `${m.name} ${fmtMB(m.pss)}`).join('; '),
  render: (p, d, api) => {
    const tot = d.reduce((s, m) => s + m.pss, 0);
    return h('div.treemap', null, M.CATEGORIES.map((c) => {
      const ms = d.filter((m) => m.cat === c.key).sort((a, b) => b.pss - a.pss);
      const ct = ms.reduce((s, m) => s + m.pss, 0);
      return h('div.tm-col', {style: {flex: `${ct} 0 0`}},
        h('div.tm-h', null, swatch(c.color), ct / tot > 0.06 ? `${c.label} ${fmtMB(ct)}` : ''),
        ms.map((m) => h('div.tm-cell', {
          style: {flex: `${m.pss} 0 0`, background: c.color},
          onmousemove: (e) => api.tip(e, `<b>${m.name}</b><br>PSS ${fmtMB(m.pss)} · RSS ${fmtMB(m.rss)}${m.note ? '<br>' + m.note : ''}`),
          onmouseleave: api.untip,
        }, m.pss / tot > 0.05 ? h('span', null, m.name, h('b', null, fmtMB(m.pss))) : null)));
    }));
  },
};

W.java_classes = {
  label: 'Java classes', group: 'Explore', icon: '☕',
  desc: 'heap dump aggregated by class (Memscope "Classes")',
  params: {
    dump: {type: 'dump'}, rootClass: {type: 'text', placeholder: 'any'},
    sort: {type: 'enum', view: true, options: ['retained_native', 'retained', 'count', 'shallow']},
  },
  defaults: {dump: 'scope', rootClass: '', sort: 'retained'},
  title: (p, env) => `Java heap by class · dump ${dumpLabel(dumpOf(p, env))}`,
  sql: (p) => `SELECT ifnull(c.deobfuscated_name, c.name) AS cls, COUNT(*) AS count,
  SUM(self_size) AS shallow, SUM(d.dominated_size_bytes) AS retained,
  SUM(d.dominated_native_size_bytes) AS retained_native
FROM heap_graph_object o JOIN heap_graph_class c ON o.type_id = c.id
LEFT JOIN heap_graph_dominator_tree d USING (id)
WHERE o.reachable AND o.upid = $upid AND o.graph_sample_ts = $dump${p.rootClass ? `\n  AND cls GLOB '*${p.rootClass}*'` : ''}
GROUP BY cls ORDER BY ${p.sort} DESC;`,
  data: (p, env) => {
    const d = dumpOf(p, env);
    const first = M.javaClassesAt(1);
    let rows = M.javaClassesAt(d).map((r) => ({...r, dcount: r.count - first.find((x) => x.cls === r.cls).count}));
    if (p.rootClass) rows = rows.filter((r) => r.cls.toLowerCase().includes(p.rootClass.toLowerCase()));
    return rows.sort((a, b) => b[p.sort] - a[p.sort]);
  },
  summary: (p, d) => `${d.length} classes; top by ${p.sort}: ` + d.slice(0, 4).map((r) =>
    `${shortCls(r.cls)} ×${fmtN(r.count)} retained ${fmtMB(r.retained)} native ${fmtMB(r.retained_native)}`).join('; '),
  render: (p, d, api) => table([
    {key: 'cls', title: 'Class', cls: 'cls', render: (r) => [h('span.pkg', null, pkgOf(r.cls)), shortCls(r.cls)]},
    {key: 'count', title: 'Count', num: true, render: (r) => fmtN(r.count)},
    {key: 'dcount', title: 'Δ vs #1', num: true, render: (r) => r.dcount ? h('span.delta', {class: r.dcount > 0 ? 'bad' : ''}, fmtN(r.dcount, true)) : ''},
    {key: 'shallow', title: 'Shallow', num: true, render: (r) => fmtMB(r.shallow)},
    {key: 'retained', title: 'Retained', num: true, render: (r) => fmtMB(r.retained)},
    {key: 'retained_native', title: 'Retained native', num: true, render: (r) => r.retained_native ? fmtMB(r.retained_native) : '—'},
  ], d, api, {
    sort: p.sort, limit: 8,
    rowKey: (r) => 'class:' + r.cls,
    selection: (r) => ({kind: 'class', value: r.cls, label: shortCls(r.cls)}),
    menu: (r) => [
      ...(pkgOf(r.cls) && !p.rootClass ? [{icon: '⏷', label: `Filter to ${pkgOf(r.cls)}*`, refine: true,
        run: () => api.refine({rootClass: pkgOf(r.cls)}, `filter ${pkgOf(r.cls)}*`)}] : []),
      ...classMenu(r.cls, api)],
  }),
};

W.java_objects = {
  label: 'Java objects', group: 'Explore', icon: '▤',
  desc: 'instances of one class (Memscope "Objects")',
  params: {cls: {type: 'enum', options: CLASS_OPTIONS}, dump: {type: 'dump'},
    sort: {type: 'enum', view: true, options: ['native_size', 'retained', 'shallow']}},
  defaults: {cls: 'android.graphics.Bitmap', dump: 'scope', sort: 'native_size'},
  title: (p, env) => `${shortCls(p.cls)} objects · dump ${dumpLabel(dumpOf(p, env))}`,
  sql: (p) => `SELECT o.id, o.self_size, o.native_size, d.dominated_size_bytes AS retained
FROM heap_graph_object o JOIN heap_graph_class c ON o.type_id = c.id
LEFT JOIN heap_graph_dominator_tree d USING (id)
WHERE c.name = '${p.cls}' AND o.reachable AND o.graph_sample_ts = $dump
ORDER BY ${p.sort} DESC;`,
  data: (p, env) => {
    const rows = M.javaObjects(p.cls, dumpOf(p, env));
    const total = rows.total;
    const out = [...rows].sort((a, b) => b[p.sort] - a[p.sort]);
    out.total = total;
    return out;
  },
  summary: (p, d) => `${fmtN(d.total)} objects; sample: ` + d.slice(0, 3).map((r) => `${r.id} ${r.detail} native ${fmtMB(r.native_size)} held by ${r.held_by}`).join('; '),
  render: (p, d, api) => table([
    {key: 'id', title: 'Object', cls: 'mono', render: (r) => [shortCls(r.cls) + ' ', h('span.muted', null, r.id)]},
    {key: 'detail', title: 'Detail'},
    {key: 'shallow', title: 'Shallow', num: true, render: (r) => fmtMB(r.shallow)},
    {key: 'retained', title: 'Retained', num: true, render: (r) => fmtMB(r.retained)},
    {key: 'native_size', title: 'Native', num: true, render: (r) => r.native_size ? fmtMB(r.native_size) : '—'},
    {key: 'held_by', title: 'Dominated by', cls: 'mono'},
  ], d, api, {
    sort: p.sort, limit: 8, total: d.total,
    rowKey: (r) => 'obj:' + r.id,
    selection: (r) => ({kind: 'object', value: r.id, cls: r.cls, label: `${shortCls(r.cls)} ${r.id}`}),
    menu: (r) => [
      ...(r.cls === 'android.graphics.Bitmap' || r.cls === 'com.example.app.MainActivity' ?
        [{icon: '⛓', label: 'Path to GC root', run: () => api.addCell('path_to_root', {object: r.cls === 'android.graphics.Bitmap' ? 'bitmap' : 'activity'})}] : []),
      {icon: '◎', label: 'Use as context for my next question', run: () => api.select({kind: 'object', value: r.id, cls: r.cls, label: `${shortCls(r.cls)} ${r.id}`})},
      {icon: '⇢', label: 'New lead about this…', run: () => api.newLeadAsk({kind: 'object', value: r.id, cls: r.cls, label: `${shortCls(r.cls)} ${r.id}`})},
    ],
  }),
};

W.path_to_root = {
  label: 'Path to GC root', group: 'Explore', icon: '⛓',
  desc: 'shortest retaining path from a GC root to an object',
  params: {object: {type: 'enum', options: ['bitmap', 'activity']}},
  defaults: {object: 'bitmap'},
  title: (p) => `Path to GC root · ${M.GC_PATHS[p.object].target}`,
  sql: (p) => `SELECT * FROM heap_graph_shortest_path_to_root(${p.object === 'bitmap' ? '0x12c4a040' : '0x13a00e10'});`,
  data: (p) => M.GC_PATHS[p.object],
  summary: (p, d) => d.chain.map((n) => n.cls + (n.field ? '.' + n.field : '')).join(' → '),
  render: (p, d, api) => h('div.path', null, d.chain.map((n, i) => [
    h('div.path-node', {class: (i === 0 ? 'root ' : '') + (n.target ? 'target' : ''),
      oncontextmenu: (e) => api.menu(e, classMenu(n.cls.replace('.class', ''), api))},
    h('div.path-cls', null, h('span.pkg', null, pkgOf(n.cls)), shortCls(n.cls)),
    n.note ? h('div.path-note', null, n.note) : null),
    n.field ? h('div.path-edge', null, h('span', null, '.' + n.field), '↓') : null,
  ])),
};

function scaleTree(node, f) {
  return {...node, size: node.size * f, children: node.children && node.children.map((c) => scaleTree(c, f))};
}

// Callstack ids as heapprofd would number them.
const CALLSTACK_ID = {bitmap: 1187, tile: 1234};

function pruneTo(node, key) {
  if (node.key === key) return node;
  const kids = (node.children || []).map((c) => pruneTo(c, key)).filter(Boolean);
  if (!kids.length) return null;
  return {...node, size: kids.reduce((s, c) => s + c.size, 0), children: kids};
}

function pivotOn(root, name) {
  const hits = [];
  const walk = (n) => {
    if (n !== root && n.name === name) { hits.push(n); return; }
    (n.children || []).forEach(walk);
  };
  walk(root);
  if (!hits.length) return root;
  return {name, size: hits.reduce((s, x) => s + x.size, 0), key: hits[0].key,
    children: hits.flatMap((x) => x.children || [])};
}

W.native_flamegraph = {
  label: 'Native flamegraph', group: 'Explore', icon: '🔥',
  desc: 'heapprofd callstacks (unreleased since profiling started)',
  params: {dump: {type: 'dump'}, pivot: {type: 'text', placeholder: 'none'},
    callstack: {type: 'enum', options: ['', 'bitmap', 'tile'], placeholder: 'all'}},
  defaults: {dump: 'scope', pivot: '', callstack: ''},
  title: (p, env) => `Native heap · unreleased · dump ${dumpLabel(dumpOf(p, env))}` +
    (p.callstack ? ` · callstack #${CALLSTACK_ID[p.callstack]}` : '') + (p.pivot ? ` · pivot ${p.pivot}` : ''),
  sql: (p) => `SELECT * FROM experimental_flamegraph(
  'native', $upid, $dump_ts, NULL, NULL, NULL)  -- unreleased only${p.callstack ? `\nWHERE callsite_id IN (SELECT id FROM descendants(${CALLSTACK_ID[p.callstack]}))` : ''}${p.pivot ? `\n-- pivot: re-rooted at frames named '${p.pivot}'` : ''};`,
  data: (p, env) => {
    const i = dumpOf(p, env) - 1;
    const ratio = {'ImageDecoder-pool': M.NATIVE_CALLSITES[0].series[i] / 260,
      'TileWorker-*': M.NATIVE_CALLSITES[1].series[i] / 182,
      main: (M.NATIVE_CALLSITES[2].series[i] + M.NATIVE_CALLSITES[4].series[i]) / 12,
      RenderThread: M.NATIVE_CALLSITES[3].series[i] / 6};
    const kids = M.NATIVE_TREE.children.map((c) => scaleTree(c, ratio[c.name]));
    let root = {name: 'all', size: kids.reduce((s, c) => s + c.size, 0), children: kids};
    if (p.callstack) root = pruneTo(root, p.callstack) || root;
    if (p.pivot) root = pivotOn(root, p.pivot);
    return root;
  },
  summary: (p, d) => `${fmtMB(d.size)} unreleased${p.pivot ? ' under ' + p.pivot : ''}; ` + (d.children || []).map((c) => {
    let n = c;
    while (n.children && n.children.length === 1 && !n.key) n = n.children[0];
    return `${c.name} ${fmtMB(c.size)}${n !== c ? ` (→ ${n.name})` : ''}`;
  }).join('; '),
  render: (p, d, api) => {
    const rows = [];
    const walk = (n, depth, x0) => {
      rows.push({n, depth, x0});
      let x = x0;
      for (const c of n.children || []) { walk(c, depth + 1, x); x += c.size; }
    };
    walk(d, 0, 0);
    const depthMax = Math.max(...rows.map((r) => r.depth));
    const pivoted = d.name !== 'all';
    return h('div.flame', {style: {height: `${(depthMax + 1) * 22}px`}}, rows.map(({n, depth, x0}) => {
      const native = n.name.includes('::') || /^(malloc|calloc|operator new|sqlite|vector)/.test(n.name);
      const thread = depth === 1 && !pivoted;
      const menu = [
        ...(depth > 0 ? [{icon: '⤓', label: `Pivot on ${n.name}`, run: () => api.refine({pivot: n.name}, `pivot ${n.name}`)}] : []),
        ...(n.key && !p.callstack ? [{icon: '⏷', label: `Only callstack #${CALLSTACK_ID[n.key]}`,
          run: () => api.refine({callstack: n.key}, `callstack #${CALLSTACK_ID[n.key]}`)}] : []),
        ...(n.key ? [{sep: true}, ...callsiteMenu(n.key, n.name, api)] : []),
      ];
      return h('div.fl', {
        class: (depth === 0 ? (pivoted ? 'native pivot' : 'root') : thread ? 'thread' : native ? 'native' : 'java') +
          (n.key && api.isSelected('callsite:' + n.key) ? ' sel' : ''),
        style: {left: `${x0 / d.size * 100}%`, width: `calc(${n.size / d.size * 100}% - 1px)`, top: `${depth * 22}px`},
        onmousemove: (e) => api.tip(e, `<b>${n.name}</b><br>${fmtMB(n.size)} unreleased · ${Math.round(n.size / d.size * 100)}%` +
          (menu.length ? '<div class="tip-hint">Right-click to pivot or filter (a new step in this cell)</div>' : '')),
        onmouseleave: api.untip,
        onclick: n.key ? () => api.select({kind: 'callsite', value: n.key, label: n.name}) :
          (depth > 0 && api.zoomFrame ? () => api.zoomFrame(n.name) : null),
        oncontextmenu: menu.length ? (e) => api.menu(e, menu) : null,
      }, n.size / d.size > 0.08 ? `${n.name} · ${fmtMB(n.size)}` : '');
    }));
  },
};

W.native_callsites = {
  label: 'Native callsites', group: 'Explore', icon: '⌥',
  desc: 'allocation sites with unreleased bytes (Memscope "Native")',
  params: {dump: {type: 'dump'}, lib: {type: 'enum', options: ['all', 'libhwui.so', 'libmandel.so', 'libsqlite.so', 'libminikin.so']}},
  defaults: {dump: 'scope', lib: 'all'},
  title: (p, env) => `Native allocation sites · dump ${dumpLabel(dumpOf(p, env))}${p.lib !== 'all' ? ' · ' + p.lib : ''}`,
  sql: (p) => `SELECT frame, caller, mapping, thread, SUM(unreleased) AS unreleased, SUM(count) AS allocs
FROM memscope_native_callsites   -- skill view: views/native_callsites.sql
WHERE upid = $upid AND ts <= $dump${p.lib !== 'all' ? ` AND mapping GLOB '*${p.lib}'` : ''}
GROUP BY frame ORDER BY unreleased DESC;`,
  data: (p, env) => M.nativeCallsitesAt(dumpOf(p, env)).filter((c) => p.lib === 'all' || c.lib === p.lib),
  summary: (p, d) => {
    const tot = d.reduce((s, c) => s + c.unreleased, 0);
    return `${fmtMB(tot)} unreleased; ` + d.slice(0, 3).map((c) => `${c.fn} ← ${c.caller} ${fmtMB(c.unreleased)} (${c.allocs} allocs)`).join('; ');
  },
  render: (p, d, api) => table([
    {key: 'fn', title: 'Allocation site', cls: 'mono', render: (r) => [r.fn, h('div.sub', null, '← ' + r.caller)]},
    {key: 'lib', title: 'Library', cls: 'mono'},
    {key: 'thread', title: 'Thread', cls: 'mono'},
    {key: 'allocs', title: 'Allocs', num: true, render: (r) => fmtN(r.allocs)},
    {key: 'unreleased', title: 'Unreleased', num: true, render: (r) => fmtMB(r.unreleased)},
  ], d, api, {
    sort: 'unreleased',
    rowKey: (r) => 'callsite:' + r.key,
    selection: (r) => ({kind: 'callsite', value: r.key, label: r.fn}),
    menu: (r) => [
      ...(p.lib === 'all' ? [{icon: '⏷', label: `Only ${r.lib}`, refine: true, run: () => api.refine({lib: r.lib}, `only ${r.lib}`)}] : []),
      ...callsiteMenu(r.key, r.fn, api)],
  }),
};

W.smaps = {
  label: 'Memory maps', group: 'Explore', icon: '▦',
  desc: 'smaps mappings grouped by category (Memscope "Smaps detail")',
  params: {dump: {type: 'dump'}, category: {type: 'enum', options: ['all', ...M.CATEGORIES.map((c) => c.key)]}},
  defaults: {dump: 'scope', category: 'all'},
  title: (p, env) => `Memory maps · dump ${dumpLabel(dumpOf(p, env))}${p.category !== 'all' ? ' · ' + catOf(p.category).label : ''}`,
  sql: (p) => `SELECT path, SUM(pss), SUM(rss), SUM(swap) FROM android_process_smaps
WHERE upid = $upid AND ts = $dump${p.category !== 'all' ? ` AND category = '${p.category}'` : ''} GROUP BY path ORDER BY 2 DESC;`,
  data: (p, env) => M.smapsAt(dumpOf(p, env)).filter((m) => p.category === 'all' || m.cat === p.category),
  summary: (p, d) => [...d].sort((a, b) => b.pss - a.pss).slice(0, 4).map((m) => `${m.name} PSS ${fmtMB(m.pss)}`).join('; '),
  render: (p, d, api) => {
    const groups = M.CATEGORIES.filter((c) => d.some((m) => m.cat === c.key));
    return h('div.tbl-wrap', null, h('table.tbl', null,
      h('thead', null, h('tr', null, h('th', null, 'Mapping'), h('th.num', null, 'PSS'), h('th.num', null, 'RSS'), h('th.num', null, 'Swap'))),
      h('tbody', null, groups.map((c) => {
        const ms = d.filter((m) => m.cat === c.key).sort((a, b) => b.pss - a.pss);
        const sum = (k) => ms.reduce((s, m) => s + m[k], 0);
        const open = api.ui['open_' + c.key] ?? (p.category !== 'all' || ['native', 'java'].includes(c.key));
        return [
          h('tr.grp', {onclick: () => { api.ui['open_' + c.key] = !open; api.rerender(); }},
            h('td', null, open ? '▾ ' : '▸ ', swatch(c.color), h('b', null, c.label), h('span.muted', null, ` · ${ms.length} mappings`)),
            h('td.num', null, h('b', null, fmtMB(sum('pss')))), h('td.num', null, fmtMB(sum('rss'))), h('td.num', null, fmtMB(sum('swap')))),
          open ? ms.map((m) => h('tr', {oncontextmenu: (e) => api.menu(e, [
            {icon: '◎', label: 'Use as context for my next question', run: () => api.select({kind: 'mapping', value: m.name, label: m.name})},
            {icon: '⇢', label: 'New lead about this…', run: () => api.newLeadAsk({kind: 'mapping', value: m.name, label: m.name})},
          ])},
          h('td.mono.indent', null, m.name, m.note ? h('span.muted', null, '  ' + m.note) : null),
          h('td.num', null, fmtMB(m.pss)), h('td.num', null, fmtMB(m.rss)), h('td.num', null, m.swap ? fmtMB(m.swap) : '—'))) : null,
        ];
      }))));
  },
};

const CANNED = {
  gc: {cols: ['ts', 'name', 'cause', 'freed', 'pause'],
    rows: M.GC_EVENTS.map(([ts, n, c, f, pz]) => [ts, n, c, fmtMB(f), pz + ' ms'])},
  generic: {cols: ['name', 'value'], rows: [['(mock)', 'This prototype has no trace processor;'], ['', 'canned results only.']]},
};

W.query = {
  label: 'Query (SQL)', group: 'Explore', icon: '⌘',
  desc: 'escape hatch: PerfettoSQL and its result table',
  params: {sql: {type: 'text', placeholder: 'SELECT …', long: true}},
  defaults: {sql: 'SELECT ts, name FROM android_garbage_collection_events;'},
  title: () => 'Query',
  sql: (p) => p.sql,
  data: (p) => /garbage|gc/i.test(p.sql) ? CANNED.gc : CANNED.generic,
  summary: (p, d) => `${d.rows.length} rows: ` + d.rows.slice(0, 3).map((r) => r.join(' | ')).join('; '),
  render: (p, d, api) => h('div', null,
    h('pre.sql-inline', null, p.sql),
    h('div.tbl-wrap', null, h('table.tbl', null,
      h('thead', null, h('tr', null, d.cols.map((c) => h('th', null, c)))),
      h('tbody', null, d.rows.map((r) => h('tr', null, r.map((v) => h('td.mono', null, v)))))))),
};

window.WIDGETS = W;
window.UI = {h, fmtMB, fmtN, shortCls, pkgOf, dumpLabel, dumpOf, swatch};
})();
