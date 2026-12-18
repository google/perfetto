// Agentic Memscope prototype: leads, trails, canvas, findings, composer.
//
// Model (see VISION.md, "Leads and trails")
//   lead  = a flat tab with a title and a status. There is no nesting: a lead
//           opened from another one only remembers where it came from.
//   step  = one node of a lead's trail: a prompt, opening a view, refining a
//           view (filter, pivot, change of dump), a scope change or a note.
//           The assistant's tool calls are steps too.
//   trail = the steps of a lead, in order. It is normally a list. Going back
//           to an earlier step and doing something else forks it, like
//           browser history, except that the old continuation is kept as a
//           version (‹1/2›). The fork tree is never drawn as a graph.
//   cell  = a view opened by one step and refined in place by later steps.
//           Its state is the last step on the current path that touched it.
//   block = what a step renders: the cell, a prompt, prose, a finding...

(() => {
'use strict';

const {h, fmtMB, shortCls} = window.UI;
const W = window.WIDGETS;
const M = window.MOCK;
const A = window.AGENT;

let S = null;

function freshState(speed) {
  return {
    leads: [], lseq: 0, nodes: {}, nseq: 0, bseq: 0, cseq: 0, cells: {},
    active: null, view: 'lead',
    selection: null, findings: [], fver: 0, sv: 0,
    speed: speed || 1, pendingLead: null, toast: null, railFull: false,
    runs: new Set(), inheritedOpen: {},
  };
}

// ---------------------------------------------------------------------------
// Trail helpers.

const N = (id) => S.nodes[id];
const L = (id) => S.leads.find((l) => l.id === id);
const active = () => L(S.active);

function selChild(n) {
  return n.children.length ? N(n.children[n.sel]) : null;
}

function leafOf(n) {
  let c;
  while ((c = selChild(n))) n = c;
  return n;
}

function forwardOf(id) {
  const out = [];
  let n = N(id), c;
  while ((c = selChild(n))) { out.push(c); n = c; }
  return out;
}

function chainLen(n) {
  let k = 0;
  for (; n; n = selChild(n)) k++;
  return k;
}

// Root first. Crosses into the origin lead for inherited steps.
function pathTo(id) {
  const out = [];
  for (let n = N(id); n; n = n.parent ? N(n.parent) : null) out.unshift(n);
  return out;
}

function scopeOf(path) {
  let d = 6;
  for (const n of path) if (n.op.type === 'scope') d = n.op.dump;
  return d;
}

function cellParamsAt(cell, nodeId) {
  const last = pathTo(nodeId).filter((n) => n.op.cell === cell).pop();
  return last ? {...last.op.params} : {};
}

function runsIn(lead, heavyOnly) {
  for (const c of S.runs) if (c.cur.lead === lead.id && (!heavyOnly || !c.light)) return c;
  return null;
}

function addStep(parentId, op, by, leadId) {
  const p = parentId ? N(parentId) : null;
  const lead = leadId || p.lead;
  const n = {id: 's' + (++S.nseq), lead, parent: parentId, children: [], sel: 0, op, blocks: [], by};
  S.nodes[n.id] = n;
  if (p && p.lead === lead) {
    p.children.push(n.id);
    p.sel = p.children.length - 1;
  }
  struct();
  return n;
}

function newLead(title, originId, op, by) {
  const id = 'L' + (++S.lseq);
  const lead = {id, title, status: 'open', origin: originId || null, root: null, cursor: null, by};
  S.leads.push(lead);
  const root = addStep(originId, op, by, id);
  lead.root = lead.cursor = root.id;
  return {lead, root};
}

function newCell(kind, by) {
  const id = 'w' + (++S.cseq);
  S.cells[id] = {id, kind, by};
  return id;
}

function addBlock(node, b) {
  b.id = 'b' + (++S.bseq);
  b.rev = 0;
  b.ui = b.ui || {};
  node.blocks.push(b);
  touch();
  return b;
}

function bump(b) {
  b.rev++;
  touch();
}

function shortTitle(s, n = 5) {
  const words = s.replace(/[?.!]$/, '').split(/\s+/);
  return words.slice(0, n).join(' ') + (words.length > n ? '…' : '');
}

function selKey(sel) {
  if (!sel) return '';
  return (sel.kind === 'object' ? 'obj' : sel.kind) + ':' + sel.value;
}

function fmtV(v) {
  if (v === 'scope') return 'scope';
  if (typeof v === 'number') return '#' + v;
  if (v === '') return 'any';
  return /^[\w$.]+\.[A-Z][\w$]*$/.test(String(v)) ? shortCls(String(v)) : String(v);
}

function stepInfo(n) {
  const o = n.op;
  switch (o.type) {
    case 'trace': return {icon: '▣', label: 'Trace loaded'};
    case 'prompt': return {icon: '❝', label: shortTitle(o.text, 5)};
    case 'lead': return {icon: '⇢', label: shortTitle(o.text, 5)};
    case 'open': {
      const def = W[S.cells[o.cell].kind];
      return {icon: def.icon, label: def.label};
    }
    case 'refine': return {icon: '↳', label: o.label};
    case 'scope': return {icon: '◷', label: `dump #${o.dump}`};
    case 'note': return {icon: '✎', label: 'Note'};
  }
  return {icon: '·', label: o.type};
}

// ---------------------------------------------------------------------------
// Findings (shared across leads).

function pin(node, b, by) {
  if (b.pinned) return;
  b.pinned = by;
  S.findings.push({node: node.id, block: b.id});
  S.fver++;
  bump(b);
}

function unpin(b) {
  b.pinned = null;
  S.findings = S.findings.filter((e) => e.block !== b.id);
  S.fver++;
  bump(b);
}

function findingEntries() {
  return S.findings.map((e) => {
    const node = N(e.node);
    return {node, block: node.blocks.find((b) => b.id === e.block)};
  }).filter((e) => e.block);
}

// ---------------------------------------------------------------------------
// Script runner. The ctx object is the agent's tool surface. Opening and
// refining views advance the lead's trail; everything else adds blocks to
// the current step.

function makeCtx(node, input, light) {
  const instant = () => S.speed === Infinity;
  const sleep = (ms) => instant() ? Promise.resolve() : new Promise((r) => setTimeout(r, ms / S.speed));
  const ctx = {input, sleep, cur: node, light: !!light};
  const lead = () => L(ctx.cur.lead);
  const advance = (op) => {
    const n = addStep(ctx.cur.id, op, 'agent');
    const l = lead();
    if (l.cursor === ctx.cur.id) l.cursor = n.id;
    ctx.cur = n;
    return n;
  };
  Object.assign(ctx, {
    async think(text) {
      if (instant()) return;
      const n = ctx.cur;
      const b = addBlock(n, {type: 'thinking', text});
      await sleep(1100);
      n.blocks = n.blocks.filter((x) => x !== b);
      struct();
    },
    async say(text) {
      const b = addBlock(ctx.cur, {type: 'prose', text: ''});
      if (instant()) { b.text = text; bump(b); return; }
      const parts = text.split(/(\s+)/);
      for (let i = 0; i < parts.length;) {
        i = Math.min(parts.length, i + 8);
        b.text = parts.slice(0, i).join('');
        bump(b);
        await sleep(40);
      }
      await sleep(300);
    },
    async show(kind, params, opts = {}) {
      const cell = newCell(kind, 'agent');
      const n = advance({type: 'open', cell, params: {...W[kind].defaults, ...params}});
      const b = addBlock(n, {type: 'widget', cell, collapsed: !!opts.collapsed, loading: !instant(),
        tool: W[kind].group === 'Present' ? 'present' : 'show_view'});
      await sleep(700);
      b.loading = false;
      bump(b);
      await sleep(350);
      return n.id;
    },
    async refine(stepId, patch, label) {
      const cell = N(stepId).op.cell;
      const n = advance({type: 'refine', cell, params: {...cellParamsAt(cell, ctx.cur.id), ...patch}, label});
      addBlock(n, {type: 'refine'});
      await sleep(600);
      return n.id;
    },
    async plan(steps) {
      const b = addBlock(ctx.cur, {type: 'plan', steps, done: steps.map(() => false), owner: ctx});
      await sleep(500);
      return b;
    },
    tick(b, i) { b.done[i] = true; bump(b); },
    async finding(f) {
      const b = addBlock(ctx.cur, {type: 'finding', by: 'agent', ...f});
      if (f.status === 'confirmed' || f.status === 'refuted') pin(ctx.cur, b, 'assistant');
      await sleep(600);
      return b;
    },
    async leads(leads) {
      addBlock(ctx.cur, {type: 'leads', leads: leads.map((l) => ({...l}))});
      await sleep(300);
    },
    async code(c) {
      addBlock(ctx.cur, {type: 'code', ...c});
      await sleep(700);
    },
    ask(q, options) {
      return new Promise((resolve) => {
        const b = addBlock(ctx.cur, {type: 'question', q, options, answer: null, resolve});
        if (instant()) { b.answer = 0; resolve(0); }
      });
    },
    status(s) { lead().status = s; S.fver++; struct(); },
    title(t) { lead().title = t; S.fver++; struct(); },
    ledgerEvidence() {
      const here = lead().id;
      return findingEntries().filter((e) => e.node.lead !== here && e.block.status === 'confirmed')
        .map((e) => e.block.evidence[0]).slice(0, 3);
    },
  });
  return ctx;
}

async function runScript(name, node, input = {}, opts = {}) {
  const ctx = makeCtx(node, input, opts.light);
  S.runs.add(ctx);
  struct();
  try {
    await A.SCRIPTS[name](ctx);
  } catch (e) {
    console.error(e);
  }
  S.runs.delete(ctx);
  struct();
}

// ---------------------------------------------------------------------------
// User actions. Every action that changes the data on screen, and every
// prompt, is a step at the active lead's cursor. If the cursor already has a
// continuation (the user went back), the step forks the trail.

function humanStep(op, opts = {}) {
  if (S.pendingLead) {
    const {lead, root} = newLead(opts.title || stepTitle(op), S.pendingLead.from, op, 'you');
    S.pendingLead = null;
    S.active = lead.id;
    S.toast = null;
    return root;
  }
  const lead = active();
  if (runsIn(lead, true)) {
    notice('The assistant is working in this lead. Wait for it, or open a new lead.');
    return null;
  }
  const cur = N(lead.cursor);
  const prev = selChild(cur);
  const fork = prev ? {lead: lead.id, at: cur.id, prevSel: cur.sel, kept: chainLen(prev), prevLeaf: leafOf(prev).id} : null;
  const n = addStep(cur.id, op, 'you');
  lead.cursor = n.id;
  S.toast = fork ? {...fork, node: n.id} : null;
  return n;
}

function stepTitle(op) {
  if (op.type === 'prompt') return shortTitle(op.text);
  if (op.type === 'open') return `Manual: ${W[S.cells[op.cell].kind].label}`;
  return 'Manual exploration';
}

function sendPrompt(text) {
  text = text.trim();
  if (!text) return;
  const sel = S.selection;
  const n = humanStep({type: 'prompt', text}, {title: shortTitle(text)});
  if (!n) return;
  addBlock(n, {type: 'prompt', text, selection: sel});
  S.selection = null;
  pendingScroll = {bottom: true};
  runScript(A.route(text, sel), n, {prompt: text, selection: sel});
}

function openLead(fromNode, leadsBlock, i, navigate) {
  const ld = leadsBlock.leads[i];
  if (ld.leadId) { if (navigate) switchLead(ld.leadId); return Promise.resolve(); }
  const {lead, root} = newLead(ld.title, fromNode.id, {type: 'lead', text: ld.title}, 'you');
  addBlock(root, {type: 'prompt', text: `Follow lead: ${ld.title}`, lead: true});
  ld.leadId = lead.id;
  bump(leadsBlock);
  if (navigate) switchLead(lead.id);
  return runScript(ld.script, root, {lead: ld});
}

function addHumanCell(kind, params, opts = {}) {
  if (kind === 'note') {
    const n = humanStep({type: 'note'}, {title: 'Note'});
    if (n) addBlock(n, {type: 'note', text: ''});
  } else {
    const cell = newCell(kind, 'you');
    const n = humanStep({type: 'open', cell, params: {...W[kind].defaults, ...params}, from: opts.from});
    if (!n) { delete S.cells[cell]; return; }
    addBlock(n, {type: 'widget', cell, tool: 'human', from: opts.from});
  }
  pendingScroll = {bottom: true};
  struct();
}

// Changing what a cell shows (filter, pivot, class, dump). At the tip of the
// trail it is a new step in place. On an earlier cell it goes back to that
// cell's state and forks; the later steps are kept as a version.
function refineCell(cell, patch, label) {
  const lead = active();
  const path = pathTo(lead.cursor);
  const last = path.filter((n) => n.op.cell === cell).pop();
  if (!last) return Promise.resolve();
  if (runsIn(lead, true)) { notice('The assistant is working in this lead. Wait for it, or open a new lead.'); return Promise.resolve(); }
  const params = {...last.op.params, ...patch};
  if (Object.keys(patch).every((k) => String(patch[k]) === String(last.op.params[k]))) return Promise.resolve();
  // An inherited cell can't be rewound (that history belongs to another
  // lead), so refining it appends a step here and carries the cell along.
  if (last.lead === lead.id) lead.cursor = last.id;
  const n = humanStep({type: 'refine', cell, params, label});
  if (!n) return Promise.resolve();
  addBlock(n, {type: 'refine'});
  pendingScroll = {step: n.id};
  const def = W[S.cells[cell].kind];
  const env = {scopeDump: scopeOf(pathTo(n.id))};
  const summary = def.summary(params, def.data(params, env), env);
  return runScript('edit', n, {edit: {step: n.id, cell, label, summary, forked: !!S.toast}}, {light: true});
}

function setScope(d) {
  const lead = active();
  if (!lead || scopeOf(pathTo(lead.cursor)) === d) return;
  const n = humanStep({type: 'scope', dump: d}, {title: `Dump #${d}`});
  if (!n) return;
  addBlock(n, {type: 'scope'});
  pendingScroll = {bottom: true};
}

function newLeadFrom(nodeId, sel) {
  S.pendingLead = {from: nodeId};
  if (sel) S.selection = sel;
  S.toast = null;
  struct();
  $('#prompt').focus();
}

function goto(nodeId, opts = {}) {
  const n = N(nodeId);
  const lead = L(n.lead);
  for (let c = n; c.parent && N(c.parent).lead === lead.id; c = N(c.parent)) {
    const p = N(c.parent);
    p.sel = p.children.indexOf(c.id);
  }
  lead.cursor = n.id;
  S.active = lead.id;
  S.view = 'lead';
  S.toast = null;
  pendingScroll = opts.block ? {block: opts.block} : {step: nodeId};
  struct();
}

function pickVersion(nodeId, idx) {
  const n = N(nodeId);
  n.sel = idx;
  L(n.lead).cursor = leafOf(n).id;
  S.toast = null;
  pendingScroll = {step: nodeId};
  struct();
}

function switchLead(id, scroll) {
  S.active = id;
  S.view = 'lead';
  S.toast = null;
  S.pendingLead = null;
  pendingScroll = scroll || {top: true};
  struct();
}

// "Open as a new lead instead": move the new version out into its own tab.
function toastToLead() {
  const t = S.toast;
  S.toast = null;
  const n = N(t.node), at = N(t.at), old = L(t.lead);
  at.children = at.children.filter((x) => x !== n.id);
  at.sel = t.prevSel;
  old.cursor = t.prevLeaf;
  const id = 'L' + (++S.lseq);
  const title = n.op.type === 'prompt' ? shortTitle(n.op.text) : n.op.type === 'refine' ? `${n.op.cell}: ${n.op.label}` : stepTitle(n.op);
  const walk = (x) => { x.lead = id; x.children.forEach((c) => walk(N(c))); };
  walk(n);
  const lead = {id, title, status: 'open', origin: at.id, root: n.id, cursor: leafOf(n).id, by: 'you'};
  S.leads.push(lead);
  switchLead(id, {bottom: true});
}

function setSelection(sel) {
  S.selection = sel && selKey(sel) === selKey(S.selection) ? null : sel;
  touch();
}

// ---------------------------------------------------------------------------
// Floating UI: tooltip, menu, popovers, modal, notices.

const $ = (q) => document.querySelector(q);

function tip(e, html) {
  const t = $('#tip');
  t.innerHTML = html;
  t.style.display = 'block';
  const r = t.getBoundingClientRect();
  let x = e.clientX + 14, y = e.clientY + 14;
  if (x + r.width > innerWidth - 8) x = e.clientX - r.width - 14;
  if (y + r.height > innerHeight - 8) y = e.clientY - r.height - 14;
  t.style.left = x + 'px';
  t.style.top = y + 'px';
}
function untip() {
  $('#tip').style.display = 'none';
}

function openMenu(e, items, title) {
  e.preventDefault();
  e.stopPropagation();
  untip();
  const m = $('#menu');
  m.replaceChildren(
    ...(title ? [h('div.menu-title', null, title)] : []),
    ...items.map((it) => it.sep ? h('div.menu-sep') : it.el ? it.el :
      h('div.menu-item', {class: it.active ? 'active' : '', onclick: () => { closeMenu(); it.run(); }},
        h('span.menu-icon', null, it.icon || ''), it.label)));
  m.style.display = 'block';
  const r = m.getBoundingClientRect();
  m.style.left = Math.min(e.clientX, innerWidth - r.width - 8) + 'px';
  m.style.top = Math.min(e.clientY, innerHeight - r.height - 8) + 'px';
}
function closeMenu() {
  $('#menu').style.display = 'none';
}

function openParamEditor(e, b, cell, params, key, spec) {
  const cur = params[key];
  const apply = (v) => {
    if (spec.view) {
      b.ui.vparams = {...(b.ui.vparams || {}), [key]: v};
      b.ui.sort = key === 'sort' ? v : b.ui.sort;
      bump(b);
      return;
    }
    refineCell(cell, {[key]: v}, `${key} → ${fmtV(v)}`);
  };
  const hint = h('div.menu-hint', null, spec.view ? 'View-only: this does not add a step.' :
    'Adds a step to this cell\'s trail. If later steps exist, the trail branches and keeps them as a version.');
  if (spec.type === 'text') {
    const input = h('input.menu-input', {value: cur, placeholder: spec.placeholder || ''});
    const ok = () => { closeMenu(); apply(input.value); };
    input.addEventListener('keydown', (ev) => { if (ev.key === 'Enter') ok(); });
    openMenu(e, [{el: h('div.menu-form', null, input, h('button.btn.small', {onclick: ok}, 'Apply'))}, {el: hint}], key);
    setTimeout(() => input.focus(), 0);
    return;
  }
  let opts;
  if (spec.type === 'dump') {
    opts = [['scope', 'Follow lead scope'], ...M.DUMPS.map((d) => [d.idx, `Pin to ${d.label}`])];
  } else if (spec.type === 'dumpnum') {
    opts = M.DUMPS.map((d) => [d.idx, d.label]);
  } else {
    opts = spec.options.map((o) => [o, o === '' ? (spec.placeholder || 'any') : o]);
  }
  openMenu(e, [...opts.map(([v, l]) => ({label: l, active: String(v) === String(cur), icon: String(v) === String(cur) ? '●' : '', run: () => apply(v)})),
    {el: hint}], key);
}

function showModal(title, body) {
  const m = $('#modal');
  m.replaceChildren(h('div.modal-card', null,
    h('div.modal-head', null, h('b', null, title), h('span.grow'), h('button.icon-btn', {onclick: () => { m.style.display = 'none'; }}, '✕')),
    body));
  m.style.display = 'flex';
}

let noticeTimer = 0;
function notice(text) {
  S.toast = {notice: text};
  touch();
  clearTimeout(noticeTimer);
  noticeTimer = setTimeout(() => { if (S.toast && S.toast.notice === text) { S.toast = null; touch(); } }, 4000);
}

// ---------------------------------------------------------------------------
// Markdown-lite with step citations ([s12]).

function esc(s) {
  return s.replace(/[&<>"]/g, (c) => ({'&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;'})[c]);
}

function md(text) {
  let s = esc(text);
  s = s.replace(/`([^`]+)`/g, '<code>$1</code>');
  s = s.replace(/\*\*([^*]+)\*\*/g, '<b>$1</b>');
  s = s.replace(/(^|[^*\w])\*([^*\s][^*]*)\*(?=[^*\w]|$)/g, '$1<i>$2</i>');
  s = s.replace(/(^|\W)_([^_]+)_(?=\W|$)/g, '$1<i>$2</i>');
  s = s.replace(/\[(s\d+)\]/g, '<span class="cite" data-step="$1">$1</span>');
  const lines = s.split('\n');
  let out = '', inList = false;
  for (const l of lines) {
    if (l.startsWith('- ')) {
      if (!inList) { out += '<ul>'; inList = true; }
      out += `<li>${l.slice(2)}</li>`;
    } else {
      if (inList) { out += '</ul>'; inList = false; }
      out += l ? `<p>${l}</p>` : '';
    }
  }
  if (inList) out += '</ul>';
  return out;
}

// A citation points at a step: the exact state of a cell the assistant read.
//   here: that state is what the cell shows now          -> "w5"
//   past: the cell was refined since                     -> "w5@s7", opens a peek
//   far:  the step is in another lead                    -> "w5 ↗ Bitmaps…"
function citeInfo(sid, env) {
  const n = N(sid);
  if (!n || !n.op.cell) return {label: sid, kind: 'here'};
  const cell = n.op.cell;
  if (env && env.pathSet.has(sid)) {
    const latest = env.path.filter((x) => x.op.cell === cell).pop();
    return latest.id === sid ? {label: cell, kind: 'here', cell} : {label: `${cell}@${sid}`, kind: 'past', cell};
  }
  if (!env) return {label: cell, kind: 'here', cell};
  return {label: `${cell} ↗ ${L(n.lead).title}`, kind: 'far', cell};
}

function wireCites(el, env) {
  for (const c of el.querySelectorAll('.cite')) {
    const sid = c.dataset.step;
    const info = citeInfo(sid, env);
    c.textContent = info.label;
    if (info.kind !== 'here') c.classList.add(info.kind);
    c.title = info.kind === 'past' ? `The assistant read ${info.cell} at step ${sid}. It has been refined since: click to see that state.` :
      info.kind === 'far' ? `Step ${sid} in another lead` : `Step ${sid}`;
    c.addEventListener('mouseenter', () => document.querySelectorAll(`.canvas [data-cell="${info.cell}"]`).forEach((x) => x.classList.add('hl')));
    c.addEventListener('mouseleave', () => document.querySelectorAll('.cell.hl, .chip-call.hl').forEach((x) => x.classList.remove('hl')));
    c.addEventListener('click', (e) => { e.stopPropagation(); followCite(sid, info, env); });
  }
}

function followCite(sid, info, env) {
  const n = N(sid);
  if (!n || !info.cell) return;
  if (info.kind === 'past') { peek(sid); return; }
  if (env && env.pathSet.has(sid)) {
    if (n.lead !== S.active && !S.inheritedOpen[S.active]) { S.inheritedOpen[S.active] = true; struct(); }
    requestAnimationFrame(() => scrollToCell(info.cell));
    return;
  }
  const lead = L(n.lead);
  const onPath = pathTo(lead.cursor).some((x) => x.id === sid);
  if (!onPath) { peek(sid); return; }
  switchLead(lead.id, {cell: info.cell});
}

function scrollToCell(cell) {
  const t = document.querySelector(`.canvas [data-cell="${cell}"]`);
  if (t) { t.scrollIntoView({behavior: 'smooth', block: 'center'}); flash(t); }
}

function peek(sid) {
  const n = N(sid);
  const cell = S.cells[n.op.cell];
  const def = W[cell.kind];
  const p = n.op.params;
  const env = {scopeDump: scopeOf(pathTo(sid))};
  const api = {env, ui: {}, tip, untip, rerender() {}, menu() {}, select() {}, isSelected: () => false,
    addCell() {}, refine() {}, setScope() {}, newLeadAsk() {}, gotoLead() {}};
  showModal(`${cell.id} as the assistant read it at ${sid}`, h('div', null,
    h('div.peek-sub', null, def.title(p, env), ' · ', h('span.muted', null, `in “${L(n.lead).title}”`)),
    h('div.cell.peek', null, h('div.cell-body', null, def.render(p, def.data(p, env), api))),
    h('pre.foot-pre', null, def.summary(p, def.data(p, env), env))));
}

function flash(el) {
  el.classList.remove('flash');
  void el.offsetWidth;
  el.classList.add('flash');
}

// ---------------------------------------------------------------------------
// Block renderers.

function paramStr(def, params) {
  return Object.entries(params).filter(([k, v]) => v !== '' && def.params[k])
    .map(([k, v]) => `${k}=${typeof v === 'string' && v !== 'scope' ? JSON.stringify(v) : v}`);
}

function toolSig(cell, n, b) {
  const def = W[cell.kind];
  if (n.op.type === 'refine') {
    const prev = n.parent ? cellParamsAt(cell.id, n.parent) : {};
    const diff = paramStr(def, Object.fromEntries(Object.entries(n.op.params).filter(([k, v]) => String(prev[k]) !== String(v))));
    return `refine(${cell.id}, {${diff.join(', ')}})`;
  }
  const p = paramStr(def, n.op.params);
  if (b.tool === 'human') return `/${cell.kind} ${p.join(' ')}`;
  return `${b.tool || 'show_view'}("${cell.kind}"${p.length ? ', {' + p.join(', ') + '}' : ''})`;
}

function cliOf(cell, n, leadId) {
  const def = W[cell.kind];
  const args = (params) => Object.entries(params).filter(([k, v]) => v !== '' && def.params[k])
    .map(([k, v]) => `--${k}=${typeof v === 'string' && /\s|\[/.test(v) ? JSON.stringify(v) : v}`).join(' ');
  if (n.op.type === 'refine') {
    const prev = n.parent ? cellParamsAt(cell.id, n.parent) : {};
    return `memscope canvas refine ${cell.id} ${args(Object.fromEntries(Object.entries(n.op.params).filter(([k, v]) => String(prev[k]) !== String(v))))} --lead=${leadId}`;
  }
  return `memscope canvas add ${cell.kind} ${args(n.op.params)} --lead=${leadId}`;
}

function paramChips(b, cell, params, env, ro) {
  const def = W[cell.kind];
  return Object.entries(def.params).filter(([, spec]) => !spec.showIf || spec.showIf(params)).map(([k, spec]) => {
    const v = params[k];
    let shown = v;
    if (spec.type === 'dump') shown = v === 'scope' ? `scope (#${env.scopeDump})` : `📌 #${v}`;
    else if (spec.type === 'dumpnum') shown = '#' + v;
    else if (v === '') shown = spec.placeholder || 'any';
    else if (typeof v === 'string' && v.includes('.') && !v.includes(' ') && v.length > 24) shown = shortCls(v);
    if (spec.long) shown = String(shown).split('\n')[0].slice(0, 40) + '…';
    return h('button.pchip', {class: spec.view ? 'view' : '', disabled: ro,
      title: ro ? 'Inherited from another lead (read-only here)' : spec.view ? `Change ${k} (view-only, not a step)` :
        `Change ${k}: a new step in this cell's trail`,
      onclick: (e) => openParamEditor(e, b, cell.id, params, k, spec)}, h('span.pk', null, k), ' ', shown);
  });
}

function makeApi(b, env, ro) {
  const guard = (fn) => ro ? () => notice('This cell is shown read-only here. Change it from its own lead, or open it in this lead with a new cell.') : fn;
  return {
    env, ui: b.ui, tip, untip,
    rerender: () => bump(b),
    menu: (e, items) => openMenu(e, items),
    select: (sel) => setSelection({...sel, cell: b.cell}),
    isSelected: (key) => selKey(S.selection) === key,
    addCell: (kind, params) => addHumanCell(kind, params, {from: b.cell}),
    refine: (patch, label) => guard(() => refineCell(b.cell, patch, label))(),
    setScope: (d) => guard(() => setScope(d))(),
    newLeadAsk: (sel) => newLeadFrom(active().cursor, {...sel, cell: b.cell}),
    gotoLead: (title) => {
      const l = S.leads.find((x) => x.title === title);
      if (l) switchLead(l.id);
    },
  };
}

function renderWidget(n, b, env, ro) {
  const cell = S.cells[b.cell];
  const def = W[cell.kind];
  const trail = env.path.filter((x) => x.op.cell === b.cell);
  const ahead = ro ? [] : env.fwd.filter((x) => x.op.cell === b.cell);
  const state = trail[trail.length - 1];
  const params = {...state.op.params, ...(b.ui.vparams || {})};
  if (b.loading) {
    return h('div.cell.loading', {'data-cell': cell.id},
      h('div.cell-call', null, h('span.spin'), h('span.mono', null, toolSig(cell, n, b))),
      h('div.skel', null, h('div'), h('div'), h('div')));
  }
  const d = def.data(params, env);
  if (b.collapsed) {
    return h('div.chip-call', {'data-cell': cell.id, id: 'blk-' + b.id, onclick: () => { b.collapsed = false; bump(b); },
      title: 'The assistant looked at this. Click to expand.'},
    h('span.caret', null, '▸'), h('span.wid', null, cell.id), h('span.cell-icon', null, def.icon),
    h('span.mono', null, toolSig(cell, state, b)), h('span.chip-sum', null, '→ ' + def.summary(params, d, env)));
  }
  const api = makeApi(b, env, ro);
  let body;
  try {
    body = def.render(params, d, api);
  } catch (e) {
    console.error(e);
    body = h('pre.err', null, String(e));
  }
  const foot = b.ui.foot;
  const footBtn = (k, label) => h('button.foot-btn', {class: foot === k ? 'on' : '',
    onclick: () => { b.ui.foot = foot === k ? null : k; bump(b); }}, label);
  const human = cell.by === 'you';
  const refinedByYou = trail.some((x) => x.op.type === 'refine' && x.by === 'you');
  const crumbs = trail.length > 1 || ahead.length ? h('div.cell-trail', null,
    [...trail, ...ahead].map((x, i) => {
      const isState = x === state, isAhead = ahead.includes(x);
      return [i ? h('span.ct-sep', null, '›') : null,
        h('button.ct', {class: (isState ? 'on ' : '') + (isAhead ? 'ahead ' : '') + (x.by === 'you' ? 'you' : ''),
          disabled: ro || isState || x.lead !== S.active,
          title: isAhead ? `Later step ${x.id}: go forward to it` : isState ? `Current state (${x.id})` : `Go back to ${x.id}. Changing something there branches the trail.`,
          onclick: () => goto(x.id)},
        i === 0 ? def.label : x.op.label, h('span.sid', null, x.id))];
    })) : null;
  return h('div.cell', {'data-cell': cell.id, id: 'blk-' + b.id, class: (human ? 'human ' : '') + (ro ? 'ro' : '')},
    h('div.cell-head', null,
      h('span.wid', null, cell.id),
      h('span.cell-icon', null, def.icon),
      h('span.cell-title', null, def.title(params, env)),
      h('span.grow'),
      n.op.from ? h('span.badge.from', {title: `Opened from ${n.op.from}`}, `from ${n.op.from}`) : null,
      refinedByYou && !human ? h('span.badge.edit', null, '✎ refined by you') : null,
      h('span.badge', {class: human ? 'you' : 'agent'}, human ? 'you' : '✦ assistant'),
      !human ? h('button.icon-btn', {title: 'Collapse to a chip', onclick: () => { b.collapsed = true; bump(b); }}, '–') : null),
    crumbs,
    h('div.cell-params', null, h('span.call', null, b.tool === 'human' ? `/${cell.kind}` : `${b.tool}("${cell.kind}")`),
      paramChips(b, cell, params, env, ro)),
    h('div.cell-body', null, body),
    h('div.cell-foot', null,
      footBtn('sql', 'SQL'), footBtn('read', 'What the assistant read'), footBtn('cli', 'CLI'),
      foot === 'sql' ? h('pre.foot-pre', null, def.sql(params, env)) : null,
      foot === 'read' ? h('pre.foot-pre', null, `${state.id} ← ${toolSig(cell, state, b)}\n${def.summary(params, d, env)}`) : null,
      foot === 'cli' ? h('pre.foot-pre', null, `# the same steps from a terminal agent (Claude Code, Gemini CLI…)\n` +
        trail.map((x) => `$ ${cliOf(cell, x, x.lead)}`).join('\n')) : null));
}

function statusPill(status) {
  const map = {open: ['open', '● open'], confirmed: ['ok', '✓ confirmed'], deadend: ['dead', '⛔ dead end'], refuted: ['dead', 'ruled out']};
  const [cls, label] = map[status] || map.open;
  return h('span.status', {class: cls}, label);
}

function statusDot(st) {
  return h('span.sdot', {class: st, title: st}, st === 'confirmed' ? '✓' : st === 'deadend' ? '⛔' : '●');
}

function renderBlock(n, b, env, ro) {
  switch (b.type) {
    case 'trace': {
      const t = M.TRACE;
      return h('div.trace-card', null,
        h('div.eyebrow', null, 'TRACE LOADED'),
        h('div.trace-title', null, t.process, h('span.muted', null, ` · pid ${t.pid}`)),
        h('div.trace-meta', null, `${t.file} · ${t.device} · ${t.duration}`),
        h('div.trace-src', null, t.sources.map((s) => h('span.pill', null, s))),
        h('div.trace-hint', null, 'Ask a question and the assistant builds the canvas as it investigates. ',
          'Type ', h('kbd', null, '/'), ' to add a widget yourself, and right-click rows to drill down.'));
    }
    case 'prompt':
      return h('div.prompt', null,
        h('div.avatar.you', null, 'you'),
        h('div.prompt-text', null, b.lead ? h('span.fork-ic', null, '⇢ ') : null, b.text,
          b.selection ? h('span.ctx-chip', null, '◎ ', b.selection.label, b.selection.cell ? ` · ${b.selection.cell}` : '') : null));
    case 'thinking':
      return h('div.thinking', null, h('span.spin'), b.text);
    case 'prose': {
      const el = h('div.prose', {html: md(b.text)});
      wireCites(el, env);
      return el;
    }
    case 'widget':
      return renderWidget(n, b, env, ro);
    case 'refine': {
      const cell = S.cells[n.op.cell];
      return h('div.refine-line', {class: n.by === 'you' ? 'you' : '', onclick: () => scrollToCell(cell.id),
        title: `Step ${n.id}: refined ${cell.id} in place`},
      h('span.rl-ic', null, '↳'), h('span.wid', null, cell.id), ' ',
      n.by === 'you' ? 'You' : 'Assistant', ': ', h('b', null, n.op.label), h('span.sid', null, n.id));
    }
    case 'scope':
      return h('div.event', null, `◷ ${n.by === 'you' ? 'You' : 'The assistant'} re-scoped this lead to dump #${n.op.dump}. ` +
        'Cells that follow scope show it now; pinned cells keep their dump.');
    case 'plan':
      return h('div.plan', null, h('div.eyebrow', null, 'PLAN'),
        h('ol', null, b.steps.map((s, i) => {
          const next = !b.done[i] && b.done.slice(0, i).every(Boolean) && b.owner && S.runs.has(b.owner);
          return h('li', {class: b.done[i] ? 'done' : next ? 'next' : ''},
            h('span.tick', null, b.done[i] ? '✓' : next ? '' : '○'), next ? h('span.spin.small') : null, s);
        })),
        h('div.plan-hint', null, 'Steer me: type a message at any time, or go back to any step and try another route.'));
    case 'finding': {
      const ev = b.evidence.map((sid) => h('span.cite', {'data-step': sid}, sid));
      const el = h('div.finding', {id: 'blk-' + b.id, class: b.status + (b.disputed ? ' disputed' : '')},
        h('div.finding-head', null,
          h('span.eyebrow.red', null, b.status === 'refuted' ? 'RULED OUT' : 'FINDING', ' · ', b.confidence.toUpperCase()),
          h('span.grow'),
          b.disputed ? h('span.badge.edit', null, '✗ disputed by you') : null,
          b.pinned ? h('span.badge.pin', null, `★ in Findings · added by ${b.pinned}`) : null),
        h('div.finding-claim', null, b.claim),
        b.fix ? h('div.finding-fix', null, h('b', null, 'Suggested fix: '), b.fix) : null,
        h('div.finding-foot', null, h('span.muted', null, 'Evidence '), ev, h('span.grow'),
          ro ? null : b.pinned ? h('button.btn.ghost.small', {onclick: () => unpin(b)}, 'Remove from Findings') :
            h('button.btn.ghost.small', {onclick: () => pin(n, b, 'you')}, '★ Add to Findings'),
          ro ? null : h('button.btn.ghost.small', {onclick: () => { b.disputed = !b.disputed; bump(b); }},
            b.disputed ? 'Undo dispute' : '✗ This is wrong')));
      wireCites(el, env);
      return el;
    }
    case 'leads': {
      const anyOpen = b.leads.some((l) => !l.leadId);
      return h('div.leads', null,
        h('div.eyebrow', null, `${b.leads.length} LEADS`, h('span.muted.eyebrow-sub', null, ' · each one opens as its own tab, with this lead so far as context')),
        b.leads.map((l, i) => {
          const lead = l.leadId && L(l.leadId);
          return h('div.lead', null,
            h('div.lead-main', null, h('div.lead-title', null, l.title), h('div.lead-why', null, l.why)),
            lead ? h('button.btn.small.ghost', {onclick: () => switchLead(lead.id)},
              runsIn(lead) ? [h('span.spin.small'), ' running…'] : statusPill(lead.status), ' open →') :
              ro ? null : h('button.btn.small', {onclick: () => openLead(n, b, i, true)}, '⇢ Open lead'));
        }),
        anyOpen && !ro ? h('div.leads-foot', null,
          h('button.btn', {onclick: () => b.leads.forEach((l, i) => { if (!l.leadId) openLead(n, b, i, false); })},
            '⇢ Open all & run in parallel'),
          h('span.muted', null, ' A sub-agent works each lead in its own tab while you keep reading.')) : null);
    }
    case 'code':
      return h('div.code', null,
        h('div.code-head', null, h('span.eyebrow', null, 'CODE POINTER'), h('span.mono', null, `${b.file}:${b.line}`)),
        h('pre', null, b.code.map((l, i) => h('div.cl', {class: i === b.hl ? 'hl' : ''},
          h('span.ln', null, b.line - b.hl + i), l))),
        b.note ? h('div.code-note', {html: md(b.note)}) : null);
    case 'question':
      return h('div.question', null, h('div.q', null, '✦ ', b.q),
        h('div.q-opts', null, b.options.map((o, i) => h('button.btn.small', {
          class: b.answer === i ? '' : b.answer !== null ? 'ghost dim' : 'ghost',
          disabled: ro || (b.answer !== null && b.answer !== i),
          onclick: () => { if (b.answer !== null) return; b.answer = i; bump(b); b.resolve && b.resolve(i); },
        }, o))));
    case 'event':
      return h('div.event', null, b.text);
    case 'note': {
      const ta = h('textarea', {placeholder: 'Your note. The assistant reads it as context.', rows: 2, disabled: ro});
      ta.value = b.text;
      ta.addEventListener('input', () => { b.text = ta.value; });
      return h('div.note', null, h('div.eyebrow', null, 'NOTE · you'), ta);
    }
  }
  return h('div', null, `unknown block ${b.type}`);
}

// ---------------------------------------------------------------------------
// Rendering with a small memo + reconcile so streaming doesn't reset scroll
// positions or hover state.

const memo = new Map();
function cached(key, ver, build) {
  const c = memo.get(key);
  if (c && c.ver === ver) return c.el;
  const el = build();
  memo.set(key, {ver, el});
  return el;
}

function reconcile(parent, els) {
  els = els.flat(Infinity).filter(Boolean);
  for (let i = 0; i < els.length; i++) {
    if (parent.children[i] !== els[i]) parent.insertBefore(els[i], parent.children[i] || null);
  }
  while (parent.children.length > els.length) parent.lastChild.remove();
}

let pendingScroll = null;
let raf = 0;
function touch() {
  if (!raf) raf = requestAnimationFrame(() => { raf = 0; render(); });
}
function struct() {
  S.sv++;
  touch();
}

function render() {
  renderLeadList();
  const findings = S.view === 'findings';
  document.body.classList.toggle('findings-view', findings);
  if (findings) {
    renderFindingsHeader();
    renderFindingsView();
  } else {
    const lead = active();
    const path = pathTo(lead.cursor);
    const env = {scopeDump: scopeOf(path), path, pathSet: new Set(path.map((n) => n.id)), fwd: forwardOf(lead.cursor), lead};
    renderLeadHeader(lead, env);
    renderRail(lead, env);
    renderCanvas(lead, env);
    renderComposer(lead, env);
  }
  renderToast();
}

function envKey() {
  return `${S.sv}|${selKey(S.selection)}|${S.fver}|${S.active}|${!!S.inheritedOpen[S.active]}`;
}

// ---- sidebar: the flat list of leads

function renderLeadList() {
  reconcile($('#leads'), [cached('leads', `${S.sv}|${S.fver}|${S.view}|${S.active}`, () => {
    const items = S.leads.map((l) => {
      const running = runsIn(l);
      const steps = chainLen(N(l.root));
      const forks = Object.values(S.nodes).filter((n) => n.lead === l.id && n.children.length > 1).length;
      const origin = l.origin ? L(N(l.origin).lead) : null;
      return h('div.ld', {class: (S.view === 'lead' && l.id === S.active ? 'on ' : '') + l.status, onclick: () => switchLead(l.id)},
        h('div.ld-top', null, running ? h('span.spin.small') : statusDot(l.status), h('span.ld-title', null, l.title)),
        h('div.ld-meta', null, origin ? `from ${origin.title.split(' ')[0]} · ` : '', `${steps} steps`,
          forks ? h('span.ld-fork', {title: 'The trail branched here; earlier versions are kept'}, ` · ⑂ ${forks}`) : ''));
    });
    const nf = S.findings.length;
    return h('div.leads-in', null, items,
      h('div.ld.findings', {class: S.view === 'findings' ? 'on' : '', onclick: () => { S.view = 'findings'; S.toast = null; struct(); }},
        h('div.ld-top', null, h('span.sdot', null, '★'), h('span.ld-title', null, 'Findings'), h('span.ld-n', null, String(nf))),
        h('div.ld-meta', null, 'shared by all leads · the report')));
  })]);
}

// ---- lead header (title, status, origin, scope)

function renderLeadHeader(lead, env) {
  const origin = lead.origin ? N(lead.origin) : null;
  const ver = `${lead.id}|${lead.title}|${lead.status}|${env.scopeDump}|${lead.origin}`;
  reconcile($('#scopebar'), [cached('scopebar', ver, () => {
    const title = h('input.branch-title', {value: lead.title, title: 'Lead title (click to rename)'});
    title.addEventListener('change', () => { lead.title = title.value; S.fver++; struct(); });
    const status = h('select.status-sel', null, [['open', '● open'], ['confirmed', '✓ confirmed'], ['deadend', '⛔ dead end']]
      .map(([v, l]) => h('option', {value: v, selected: lead.status === v}, l)));
    status.addEventListener('change', () => { lead.status = status.value; S.fver++; struct(); });
    const dump = h('select', null, M.DUMPS.map((d) => h('option', {value: d.idx, selected: d.idx === env.scopeDump}, `Dump ${d.label}`)));
    dump.addEventListener('change', () => setScope(Number(dump.value)));
    return h('div.scopebar-in', null,
      h('span.branch-ic', null, 'LEAD'), title, status,
      origin ? h('button.origin', {title: 'This lead started from that step. The assistant has everything up to it as context.',
        onclick: () => switchLead(origin.lead, {step: origin.id})}, `↰ from ${L(origin.lead).title} › ${origin.id}`) : null,
      h('span.grow'),
      h('span.scope-l', null, 'Scope'),
      h('span.scope-chip', null, `${M.TRACE.process} · ${M.TRACE.pid}`),
      h('span.scope-chip', {title: 'Cells set to "scope" follow this. Changing it is a step.'}, dump));
  })]);
}

// ---- the trail rail: the steps of this lead, folded Lat-style when long

function renderRail(lead, env) {
  const own = env.path.filter((n) => n.lead === lead.id);
  const items = [...own.map((n) => ({n, ahead: false})), ...env.fwd.map((n) => ({n, ahead: true}))];
  const curIdx = own.length - 1;
  const ver = `${S.sv}|${lead.id}|${lead.cursor}|${S.railFull}`;
  reconcile($('#rail'), [cached('rail', ver, () => {
    const keep = new Set();
    const foldable = items.length > 9;
    if (!foldable || S.railFull) items.forEach((_, i) => keep.add(i));
    else {
      keep.add(0);
      for (let i = Math.max(0, items.length - 5); i < items.length; i++) keep.add(i);
      for (let i = curIdx - 1; i <= curIdx + 1; i++) if (i >= 0 && i < items.length) keep.add(i);
    }
    const out = [];
    if (lead.origin) {
      const o = N(lead.origin);
      out.push(h('button.rs.origin', {title: 'Inherited context: the steps of the lead this one came from',
        onclick: () => { S.inheritedOpen[lead.id] = true; pendingScroll = {top: true}; struct(); }},
      '↰ ', L(o.lead).title.split(' ').slice(0, 2).join(' '), h('span.sid', null, o.id)));
    }
    let folded = 0;
    items.forEach(({n, ahead}, i) => {
      if (!keep.has(i)) { folded++; return; }
      if (folded) {
        const k = folded;
        out.push(h('span.rs-sep', null, '›'), h('button.rs.fold', {title: 'Show the full path', onclick: () => { S.railFull = true; struct(); }}, `··· ${k} steps`));
        folded = 0;
      }
      if (out.length) out.push(h('span.rs-sep', null, '›'));
      const info = stepInfo(n);
      const forks = n.children.length > 1;
      out.push(h('button.rs', {
        class: (i === curIdx ? 'cur ' : '') + (ahead ? 'ahead ' : '') + (n.by === 'you' ? 'you ' : n.by === 'agent' ? 'agent ' : ''),
        title: `${n.id} · ${info.label}${ahead ? ' (later step: click to go forward)' : i === curIdx ? ' (you are here)' : ' (click to go back here)'}`,
        onclick: () => goto(n.id),
        oncontextmenu: (e) => openMenu(e, [
          {icon: '↶', label: i === curIdx ? 'You are here' : 'Go back to this step', run: () => goto(n.id)},
          {icon: '⇢', label: 'Open a new lead from this step…', run: () => newLeadFrom(n.id)},
        ], n.id),
      }, h('span.rs-ic', null, info.icon), h('span.rs-l', null, info.label), h('span.sid', null, n.id),
      forks ? h('span.rs-fork', {title: `${n.children.length} versions continue from here. Click to switch.`,
        onclick: (e) => { e.stopPropagation(); pickVersion(n.id, (n.sel + 1) % n.children.length); }},
      `⑂ ${n.sel + 1}/${n.children.length}`) : null));
    });
    return h('div.rail-in', null,
      h('span.rail-l', null, 'TRAIL'),
      h('div.rail-steps', null, out),
      foldable ? h('button.btn.ghost.small.rail-full', {class: S.railFull ? 'on' : '', onclick: () => { S.railFull = !S.railFull; struct(); }},
        S.railFull ? 'Fold' : 'Full path') : null);
  })]);
}

// ---- canvas: the path to the cursor, as a notebook

function renderCanvas(lead, env) {
  const canvas = $('#canvas');
  const scroller = $('#canvas-scroll');
  const nearBottom = scroller.scrollHeight - scroller.scrollTop - scroller.clientHeight < 160;
  const inherited = env.path.filter((n) => n.lead !== lead.id);
  const own = env.path.filter((n) => n.lead === lead.id);
  const ek = envKey();
  const run = runsIn(lead);
  const els = [];

  if (inherited.length) {
    const open = !!S.inheritedOpen[lead.id];
    const o = N(lead.origin);
    const card = cached('inh:' + lead.id, 'static', () => h('section.inherited'));
    const head = cached('inh-h:' + lead.id, `${open}|${ek}`, () => h('div.inh-head', null,
      h('span.inh-ic', null, '↰'),
      h('div.inh-text', null, h('b', null, `Started from “${L(o.lead).title}” at ${o.id}`),
        h('div.muted', null, `${inherited.length} earlier steps are this lead's context. The assistant here has read them; they stay read-only in this tab.`)),
      h('button.btn.ghost.small', {onclick: () => { S.inheritedOpen[lead.id] = !open; struct(); }}, open ? 'Hide' : 'Show')));
    const kids = [head];
    if (open) for (const n of inherited) kids.push(renderStep(n, env, ek, true, null));
    reconcile(card, kids);
    els.push(card);
  }
  own.forEach((n, i) => els.push(renderStep(n, env, ek, false, {isCursor: i === own.length - 1, run})));
  if (env.fwd.length) {
    const cur = N(lead.cursor);
    els.push(cached('back:' + lead.id, `${ek}|${lead.cursor}`, () => h('div.back-banner', null,
      h('span.bb-ic', null, '↶'),
      h('div.bb-text', null, h('b', null, `You went back to ${cur.id}.`),
        ` ${env.fwd.length} later step${env.fwd.length > 1 ? 's are' : ' is'} hidden. Your next message, edit or widget branches here, and the later steps are kept as a version.`),
      h('button.btn.small', {onclick: () => goto(leafOf(cur).id)}, 'Return to latest →'))));
  }
  if (S.pendingLead) {
    const from = N(S.pendingLead.from);
    els.push(cached('pending', `${S.pendingLead.from}|${ek}`, () => h('div.fork-banner', null,
      h('b', null, `⇢ New lead from ${from.id}.`), ' Your next message (or widget) opens it as a new tab. Everything up to here becomes its context.',
      h('button.btn.ghost.small', {onclick: () => { S.pendingLead = null; struct(); }}, 'Cancel'))));
  }
  reconcile(canvas, els);

  if (pendingScroll) {
    const ps = pendingScroll;
    pendingScroll = null;
    requestAnimationFrame(() => {
      let el = null;
      if (ps.block) el = document.getElementById('blk-' + ps.block);
      if (ps.step) el = document.getElementById('step-' + ps.step);
      if (ps.cell) { scrollToCell(ps.cell); return; }
      if (ps.top) { scroller.scrollTop = 0; return; }
      if (el) { el.scrollIntoView({behavior: 'smooth', block: ps.block ? 'center' : 'start'}); if (ps.block) flash(el); }
      else scroller.scrollTo({top: scroller.scrollHeight, behavior: 'smooth'});
    });
  } else if (nearBottom && run && run.cur.id === lead.cursor) {
    scroller.scrollTop = scroller.scrollHeight;
  }
}

function renderStep(n, env, ek, ro, opts) {
  const key = (ro ? 'r:' : '') + n.id;
  const sec = cached('step:' + key, 'static', () => h('section.step', {id: ro ? null : 'step-' + n.id, class: ro ? 'ro' : ''}));
  const els = [];
  if (!ro && n.op.type === 'refine') {
    const first = env.path.find((x) => x.op.cell === n.op.cell);
    const firstOwn = env.path.find((x) => x.op.cell === n.op.cell && x.lead === n.lead);
    if (first.lead !== n.lead && firstOwn === n) {
      const wb = first.blocks.find((b) => b.type === 'widget');
      els.push(cached('carry:' + n.id, `${wb.rev}|${ek}`, () => h('div.carried', null,
        h('div.carried-l', null, `↰ ${n.op.cell} comes from “${L(first.lead).title}”. Its later steps are in this lead.`),
        renderWidget(first, wb, env, false))));
    }
  }
  for (const b of n.blocks) els.push(cached('b:' + key + b.id, `${b.rev}|${ek}`, () => renderBlock(n, b, env, ro)));
  if (!ro) {
    const running = opts.run && opts.run.cur.id === n.id;
    const kids = n.children.map(N);
    const footVer = `${ek}|${running}|${opts.isCursor}`;
    els.push(cached('foot:' + n.id, footVer, () => h('div.step-foot', null,
      running ? h('div.working', null, h('span.spin.small'), ' assistant is working…') : null,
      kids.length > 1 ? h('div.vbar', null,
        h('span.vb-l', null, `⑂ ${kids.length} versions continue from ${n.id}:`),
        kids.map((c, i) => h('button.vpill', {class: i === n.sel ? 'on' : '', onclick: () => pickVersion(n.id, i),
          title: i === n.sel ? 'The version you are reading' : 'Switch to this version'},
        i === n.sel ? '● ' : '○ ', `v${i + 1} `, h('b', null, stepInfo(c).label),
        h('span.muted', null, ` · ${c.by === 'you' ? 'you' : 'assistant'} · ${chainLen(c)} step${chainLen(c) > 1 ? 's' : ''}`)))) : null,
      !opts.isCursor ? h('div.step-acts', null,
        h('button.sa', {onclick: () => goto(n.id)}, `↶ go back to ${n.id}`),
        h('button.sa', {onclick: () => newLeadFrom(n.id)}, '⇢ new lead from here')) : null)));
  }
  reconcile(sec, els);
  return sec;
}

// ---- toast (fork notice) and notices

function renderToast() {
  const t = S.toast;
  reconcile($('#toast'), [t ? cached('toast', JSON.stringify(t), () => {
    if (t.notice) return h('div.toast-in', null, h('span.t-msg', null, t.notice), h('button.icon-btn', {onclick: () => { S.toast = null; touch(); }}, '✕'));
    const at = N(t.at);
    return h('div.toast-in', null,
      h('span.t-ic', null, '⑂'),
      h('div.t-msg', null, h('b', null, `Branched at ${at.id}.`),
        ` Your previous ${t.kept} step${t.kept > 1 ? 's are' : ' is'} kept as version ${t.prevSel + 1} of ${at.children.length}.`),
      h('button.btn.ghost.small', {onclick: () => goto(t.prevLeaf)}, `View version ${t.prevSel + 1}`),
      h('button.btn.ghost.small', {onclick: toastToLead}, 'Open as a new lead instead'),
      h('button.icon-btn', {onclick: () => { S.toast = null; touch(); }}, '✕'));
  }) : null]);
}

// ---- Findings tab: the cross-lead overview, and the report

function renderFindingsHeader() {
  reconcile($('#scopebar'), [cached('scopebar-f', 'static', () => h('div.scopebar-in', null,
    h('span.branch-ic', null, '★'), h('span.f-title', null, 'Findings'),
    h('span.muted', null, 'Shared by every lead. Each lead\'s assistant reads them; everything else stays in its lead.')))]);
  reconcile($('#rail'), []);
}

function renderFindingsView() {
  const canvas = $('#canvas');
  reconcile(canvas, [cached('findings', `${S.sv}|${S.fver}`, () => {
    const es = findingEntries();
    const leadCards = h('div.lead-cards', null, S.leads.map((l) => {
      const path = pathTo(leafOf(N(l.root)).id).filter((n) => n.lead === l.id);
      const f = Object.values(S.nodes).filter((n) => n.lead === l.id).flatMap((n) => n.blocks)
        .find((b) => b.type === 'finding' && b.status !== 'open');
      const origin = l.origin ? L(N(l.origin).lead) : null;
      return h('div.lcard', {class: l.status, onclick: () => switchLead(l.id)},
        h('div.lc-head', null, runsIn(l) ? h('span.spin.small') : statusDot(l.status), h('b', null, l.title)),
        h('div.lc-from', null, origin ? `from ${origin.title} · ` : '', `${path.length} steps`),
        h('div.lc-f', {class: f ? '' : 'muted'}, f ? f.claim : runsIn(l) ? 'Investigating…' : 'No finding yet'));
    }));
    const group = (title, filter, cls) => {
      const items = es.filter(filter);
      if (!items.length) return null;
      return h('div.lg-group', null, h('div.lg-title', null, title, h('span.muted', null, ` ${items.length}`)),
        items.map(({node, block}) => {
          const lead = L(node.lead);
          const el = h('div.lg-item', {class: cls, onclick: (e) => { if (!e.target.classList.contains('cite')) goto(node.id, {block: block.id}); }},
            h('div.lg-claim', null, block.claim),
            block.fix ? h('div.lg-fix', null, h('b', null, 'Fix: '), block.fix) : null,
            h('div.lg-meta', null, h('span.lg-branch', null, '▸ ', lead.title), statusDot(lead.status),
              h('span.grow'), h('span.muted', null, 'evidence '), block.evidence.slice(0, 4).map((s) => h('span.cite', {'data-step': s}, s))));
          wireCites(el, null);
          return el;
        }));
    };
    return h('div.findings-page', null,
      h('div.eyebrow', null, 'LEADS'), leadCards,
      h('div.fp-row', null, h('div.eyebrow', null, 'FINDINGS'), h('span.grow'),
        es.length ? h('button.btn.small', {onclick: exportReport}, 'Export report') : null),
      es.length ? null : h('div.lg-empty', null, 'Nothing here yet. Confirmed findings and ruled-out leads land here.'),
      group('Findings', (e) => e.block.status === 'confirmed', 'ok'),
      group('Hypotheses', (e) => e.block.status === 'open', 'open'),
      group('Ruled out', (e) => e.block.status === 'refuted', 'dead'));
  })]);
}

function exportReport() {
  const es = findingEntries();
  const lines = [`# Memory investigation: ${M.TRACE.process}`, '', `Trace: ${M.TRACE.file} (${M.TRACE.duration})`, ''];
  for (const [title, st] of [['Findings', 'confirmed'], ['Hypotheses', 'open'], ['Ruled out', 'refuted']]) {
    const items = es.filter((e) => e.block.status === st);
    if (!items.length) continue;
    lines.push(`## ${title}`, '');
    for (const {node, block} of items) {
      lines.push(`- **${block.claim}**`);
      if (block.fix) lines.push(`  - Fix: ${block.fix}`);
      lines.push(`  - Evidence: ${block.evidence.map((s) => `${N(s).op.cell}@${s}`).join(', ')} (lead "${L(node.lead).title}")`);
    }
    lines.push('');
  }
  lines.push('Each evidence id is a step: the exact state of a cell the assistant read.');
  const text = lines.join('\n');
  showModal('Export report (markdown)', h('div', null,
    h('pre.report', null, text),
    h('button.btn', {onclick: () => navigator.clipboard && navigator.clipboard.writeText(text)}, 'Copy')));
}

// ---- composer

function renderComposer(lead, env) {
  const inh = env.path.filter((n) => n.lead !== lead.id).length;
  const own = env.path.length - inh;
  const ver = `${selKey(S.selection)}|${JSON.stringify(S.pendingLead)}|${own}|${inh}|${S.findings.length}|${env.fwd.length}|${lead.id}`;
  reconcile($('#cmp-ctx'), [cached('cmpctx', ver, () => h('div.cmp-ctx-in', null,
    S.pendingLead ? h('span.ctx-chip.fork', null, `⇢ new lead from ${S.pendingLead.from}`,
      h('a', {onclick: () => { S.pendingLead = null; struct(); }}, ' ✕')) : null,
    !S.pendingLead && env.fwd.length ? h('span.ctx-chip.fork', null, `↶ at ${lead.cursor}: branches here`) : null,
    S.selection ? h('span.ctx-chip', null, '◎ ', S.selection.label, S.selection.cell ? ` · ${S.selection.cell}` : '',
      h('a', {onclick: () => setSelection(null)}, ' ✕')) : null,
    h('span.ctx-sum', {title: 'What the assistant gets: the steps on this path, plus the Findings tab'},
      `Assistant context: ${own} step${own === 1 ? '' : 's'} in this lead` +
      (inh ? ` + ${inh} inherited` : '') + ` · ${S.findings.length} findings`)))]);
  const sugg = env.path.length <= 1 ? A.SUGGESTIONS.root : A.SUGGESTIONS.later;
  reconcile($('#cmp-sugg'), [cached('sugg', sugg.join(), () => h('div.sugg-in', null,
    sugg.map((s) => h('button.sugg', {onclick: () => sendPrompt(s)}, s)),
    h('button.sugg.add', {onclick: () => { const p = $('#prompt'); p.value = '/'; p.focus(); updatePalette(); }}, '+ widget')))]);
  const ph = S.selection ? `Ask about ${S.selection.label}…` : S.pendingLead ? 'Ask something to start the new lead…' :
    `Ask about ${M.TRACE.process}…   ( / to add a widget yourself )`;
  $('#prompt').placeholder = ph;
}

// ---------------------------------------------------------------------------
// Composer + "/" palette.

let palIdx = 0;
function paletteItems(q) {
  const items = Object.entries(W).map(([k, d]) => ({kind: k, label: d.label, desc: d.desc, icon: d.icon, group: d.group}));
  items.push({kind: 'note', label: 'Note', desc: 'free text; the assistant reads it', icon: '✎', group: 'Narrative'});
  q = q.toLowerCase();
  return items.filter((i) => !q || i.kind.includes(q) || i.label.toLowerCase().includes(q));
}

function updatePalette() {
  const v = $('#prompt').value;
  const pal = $('#palette');
  if (!v.startsWith('/')) { pal.style.display = 'none'; return; }
  const items = paletteItems(v.slice(1).trim());
  palIdx = Math.min(palIdx, Math.max(0, items.length - 1));
  pal.style.display = 'block';
  const groups = ['Explore', 'Present', 'Scope', 'Narrative'];
  pal.replaceChildren(
    h('div.pal-head', null, 'Add a widget yourself, with the same specs the assistant uses'),
    ...groups.flatMap((g) => {
      const gi = items.filter((i) => i.group === g);
      if (!gi.length) return [];
      return [h('div.pal-group', null, g), ...gi.map((it) => {
        const i = items.indexOf(it);
        return h('div.pal-item', {class: i === palIdx ? 'on' : '', onmousedown: (e) => { e.preventDefault(); pickPalette(it); }},
          h('span.pal-icon', null, it.icon), h('b', null, it.label), h('span.mono.muted', null, ` /${it.kind}`), h('div.pal-desc', null, it.desc));
      })];
    }));
  pal._items = items;
}

function pickPalette(it) {
  $('#prompt').value = '';
  $('#palette').style.display = 'none';
  addHumanCell(it.kind, {});
}

function initComposer() {
  const p = $('#prompt');
  p.addEventListener('input', () => { palIdx = 0; updatePalette(); autoGrow(p); });
  p.addEventListener('keydown', (e) => {
    const pal = $('#palette');
    if (pal.style.display === 'block') {
      const items = pal._items || [];
      if (e.key === 'ArrowDown') { palIdx = Math.min(items.length - 1, palIdx + 1); updatePalette(); e.preventDefault(); return; }
      if (e.key === 'ArrowUp') { palIdx = Math.max(0, palIdx - 1); updatePalette(); e.preventDefault(); return; }
      if (e.key === 'Enter') { if (items[palIdx]) pickPalette(items[palIdx]); e.preventDefault(); return; }
      if (e.key === 'Escape') { p.value = ''; updatePalette(); return; }
    }
    if (e.key === 'Enter' && !e.shiftKey) {
      e.preventDefault();
      sendPrompt(p.value);
      p.value = '';
      autoGrow(p);
    }
  });
  p.addEventListener('blur', () => setTimeout(() => { $('#palette').style.display = 'none'; }, 150));
  $('#send').addEventListener('click', () => { sendPrompt(p.value); p.value = ''; });
}

function autoGrow(t) {
  t.style.height = 'auto';
  t.style.height = Math.min(160, t.scrollHeight) + 'px';
}

// ---------------------------------------------------------------------------
// Boot: an empty investigation, or a pre-explored one built by running the
// same scripts instantly.

function newInvestigation(speed) {
  memo.clear();
  S = freshState(speed || (S && S.speed));
  const {lead, root} = newLead('Overview', null, {type: 'trace'}, 'system');
  addBlock(root, {type: 'trace'});
  S.active = lead.id;
  struct();
}

async function buildDemo() {
  const keep = S ? S.speed : 1;
  newInvestigation(keep);
  S.speed = Infinity;
  const ov = active();
  const q = 'Why is com.example.app using so much memory?';
  const n1 = humanStep({type: 'prompt', text: q});
  addBlock(n1, {type: 'prompt', text: q});
  await runScript('overview', n1);
  const leadsNode = pathTo(ov.cursor).find((n) => n.blocks.some((b) => b.type === 'leads'));
  const leads = leadsNode.blocks.find((b) => b.type === 'leads');
  for (let i = 0; i < leads.leads.length; i++) await openLead(leadsNode, leads, i, false);
  // In the Bitmaps lead, the user goes back to the objects table and changes
  // the class. The trail forks there; the assistant's version stays as v1.
  const bm = L(leads.leads[0].leadId);
  S.active = bm.id;
  const objs = pathTo(bm.cursor).find((n) => n.op.type === 'open' && S.cells[n.op.cell].kind === 'java_objects');
  await refineCell(objs.op.cell, {cls: 'byte[]'}, 'cls → byte[]');
  goto(S.toast.prevLeaf);
  // Back in Overview, ask for a summary across leads.
  S.active = ov.id;
  const q2 = 'Summarize what we know so far';
  const n2 = humanStep({type: 'prompt', text: q2});
  addBlock(n2, {type: 'prompt', text: q2});
  await runScript('summary', n2);
  S.speed = keep;
  S.toast = null;
  memo.clear();
  pendingScroll = {bottom: true};
  struct();
}

function initSidebar() {
  $('#trace-box').replaceChildren(
    h('div.tb-proc', null, M.TRACE.process), h('div.tb-meta', null, `pid ${M.TRACE.pid} · ${M.TRACE.duration}`),
    h('div.tb-meta', null, M.TRACE.sources.join(' · ')));
  $('#btn-new').addEventListener('click', () => newInvestigation());
  $('#btn-demo').addEventListener('click', () => buildDemo());
  $('#btn-lead').addEventListener('click', () => { if (S.view !== 'lead') S.view = 'lead'; newLeadFrom(active().cursor); });
  for (const b of document.querySelectorAll('[data-speed]')) {
    b.addEventListener('click', () => {
      S.speed = b.dataset.speed === 'inf' ? Infinity : Number(b.dataset.speed);
      document.querySelectorAll('[data-speed]').forEach((x) => x.classList.toggle('on', x === b));
    });
  }
}

document.addEventListener('click', (e) => { if (!e.target.closest('#menu')) closeMenu(); });
document.addEventListener('keydown', (e) => {
  if (e.key === 'Escape') { closeMenu(); $('#modal').style.display = 'none'; }
  if (e.key === '/' && document.activeElement.tagName !== 'TEXTAREA' && document.activeElement.tagName !== 'INPUT') {
    e.preventDefault();
    const p = $('#prompt');
    p.value = '/';
    p.focus();
    updatePalette();
  }
});
$('#canvas-scroll').addEventListener('scroll', untip);

initSidebar();
initComposer();
if (/[?&]empty\b/.test(location.search)) newInvestigation();
else buildDemo();

window.__S = () => S;
})();
