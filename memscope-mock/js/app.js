// Agentic Memscope prototype: canvas, investigation tree, ledger, composer.
//
// Model
//   node   = one turn of the investigation (a prompt + what it produced, or a
//            batch of cells the human added). Nodes form a tree.
//   branch = a node with `.branch = {title, status}` starts a new lane; other
//            children continue their parent's lane.
//   block  = something rendered in a turn: prompt, prose, widget, finding...
//   widget = immutable {id, kind, params}; blocks reference widgets by id, so
//            forks share them. Editing a param makes a new version (w5.2) in
//            a new sibling node, i.e. an implicit branch.

(() => {
'use strict';

const {h, fmtMB, fmtN, shortCls} = window.UI;
const W = window.WIDGETS;
const M = window.MOCK;
const A = window.AGENT;

let S = null;

function freshState(speed) {
  return {
    nodes: {}, rootId: null, current: null,
    forkFrom: null, forceBranch: false,
    widgets: {}, wseq: 0, nseq: 0, bseq: 0, verSeq: {},
    selection: null, ledger: [], ledgerVer: 0,
    speed: speed || 1, showMap: false, ledgerOpen: true,
  };
}

// ---------------------------------------------------------------------------
// Tree helpers.

const N = (id) => S.nodes[id];

function newNode(parentId, props) {
  const id = 'n' + (++S.nseq);
  const n = {id, parent: parentId, children: [], blocks: [], by: 'you', label: '', running: false, ...props};
  S.nodes[id] = n;
  if (parentId) N(parentId).children.push(id);
  touch();
  return n;
}

function continuation(n) {
  return n.children.map(N).find((c) => !c.branch);
}

function tipOf(id) {
  let n = N(id), c;
  while ((c = continuation(n))) n = c;
  return n.id;
}

function headOf(id) {
  let n = N(id);
  while (!n.branch) n = N(n.parent);
  return n;
}

function pathTo(id) {
  const out = [];
  for (let n = N(id); n; n = n.parent ? N(n.parent) : null) out.unshift(n);
  return out;
}

function viewEnd() {
  return S.forkFrom || S.current;
}

function scopeOf(path) {
  let d = 6;
  for (const n of path) if (n.scope) d = n.scope;
  return d;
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

function newWidget(kind, params, by) {
  const id = 'w' + (++S.wseq);
  S.widgets[id] = {id, kind, params: {...W[kind].defaults, ...params}, by, base: id};
  return id;
}

function shortTitle(s, n = 5) {
  const words = s.replace(/[?.!]$/, '').split(/\s+/);
  return words.slice(0, n).join(' ') + (words.length > n ? '…' : '');
}

function selKey(sel) {
  if (!sel) return '';
  return (sel.kind === 'object' ? 'obj' : sel.kind) + ':' + sel.value;
}

function findWidgetNode(wid) {
  for (const n of Object.values(S.nodes)) {
    const b = n.blocks.find((x) => x.type === 'widget' && x.wid === wid);
    if (b) return {node: n, block: b};
  }
  return null;
}

// ---------------------------------------------------------------------------
// Ledger.

function pin(node, b, by) {
  if (b.pinned) return;
  b.pinned = by;
  S.ledger.push({nodeId: node.id, blockId: b.id});
  S.ledgerVer++;
  bump(b);
}

function unpin(b) {
  b.pinned = null;
  S.ledger = S.ledger.filter((e) => e.blockId !== b.id);
  S.ledgerVer++;
  bump(b);
}

function ledgerEntries() {
  return S.ledger.map((e) => {
    const node = N(e.nodeId);
    return {node, block: node.blocks.find((b) => b.id === e.blockId)};
  }).filter((e) => e.block);
}

// ---------------------------------------------------------------------------
// Script runner: the ctx object is the agent's tool surface.

function makeCtx(node, input) {
  const instant = () => S.speed === Infinity;
  const sleep = (ms) => instant() ? Promise.resolve() : new Promise((r) => setTimeout(r, ms / S.speed));
  return {
    input,
    sleep,
    async think(text) {
      if (instant()) return;
      const b = addBlock(node, {type: 'thinking', text});
      await sleep(1100);
      node.blocks = node.blocks.filter((x) => x !== b);
      touch();
    },
    async say(text) {
      const b = addBlock(node, {type: 'prose', text: ''});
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
      const wid = newWidget(kind, params, 'agent');
      const b = addBlock(node, {type: 'widget', wid, collapsed: !!opts.collapsed, loading: !instant(),
        tool: W[kind].group === 'Present' ? 'present' : 'show_view'});
      await sleep(700);
      b.loading = false;
      bump(b);
      await sleep(350);
      return wid;
    },
    async plan(steps) {
      const b = addBlock(node, {type: 'plan', steps, done: steps.map(() => false)});
      await sleep(500);
      return b;
    },
    tick(b, i) { b.done[i] = true; bump(b); },
    async finding(f) {
      const b = addBlock(node, {type: 'finding', by: 'agent', ...f});
      if (f.status === 'confirmed' || f.status === 'refuted') pin(node, b, 'assistant');
      await sleep(600);
      return b;
    },
    async leads(leads) {
      addBlock(node, {type: 'leads', leads: leads.map((l) => ({...l}))});
      await sleep(300);
    },
    async code(c) {
      addBlock(node, {type: 'code', ...c});
      await sleep(700);
    },
    ask(q, options) {
      return new Promise((resolve) => {
        const b = addBlock(node, {type: 'question', q, options, answer: null, resolve});
        if (instant()) { b.answer = 0; resolve(0); }
      });
    },
    status(s) { headOf(node.id).branch.status = s; S.ledgerVer++; touch(); },
    title(t) { if (node.branch && node.parent) { node.branch.title = t; touch(); } },
    ledgerEvidence() {
      const here = new Set(pathTo(node.id).map((n) => n.id));
      return ledgerEntries().filter((e) => !here.has(e.node.id) && e.block.status === 'confirmed')
        .map((e) => e.block.evidence[0]).slice(0, 3);
    },
  };
}

async function runScript(name, node, input = {}) {
  node.running = true;
  touch();
  try {
    await A.SCRIPTS[name](makeCtx(node, input));
  } catch (e) {
    console.error(e);
  }
  node.running = false;
  touch();
}

// ---------------------------------------------------------------------------
// User actions.

function sendPrompt(text) {
  text = text.trim();
  if (!text) return;
  const parentId = viewEnd();
  const parent = N(parentId);
  const isBranch = S.forceBranch || !!continuation(parent);
  const sel = S.selection;
  const node = newNode(parentId, {by: 'you', label: text,
    branch: isBranch ? {title: shortTitle(text), status: 'open'} : undefined});
  addBlock(node, {type: 'prompt', text, selection: sel});
  S.current = node.id;
  S.forkFrom = null;
  S.forceBranch = false;
  S.selection = null;
  pendingScroll = {bottom: true};
  runScript(A.route(text, sel), node, {prompt: text, selection: sel});
}

function forkLead(node, leadsBlock, i, navigate) {
  const lead = leadsBlock.leads[i];
  if (lead.nodeId) { if (navigate) goto(lead.nodeId); return Promise.resolve(); }
  const child = newNode(node.id, {by: 'you', label: lead.title, branch: {title: lead.title, status: 'open'}});
  addBlock(child, {type: 'prompt', text: `Follow lead: ${lead.title}`, lead: true});
  lead.nodeId = child.id;
  bump(leadsBlock);
  if (navigate) { S.current = child.id; S.forkFrom = null; pendingScroll = {node: child.id}; }
  return runScript(lead.script, child, {lead});
}

function addHumanCell(kind, params, opts = {}) {
  let tip = N(viewEnd());
  let node;
  const forking = S.forkFrom && (S.forceBranch || continuation(tip));
  if (!forking && tip.cells && !tip.running && !continuation(tip)) {
    node = tip;
  } else {
    node = newNode(tip.id, {by: 'you', cells: true, label: 'You added cells',
      branch: forking || continuation(tip) ? {title: 'Manual exploration', status: 'open'} : undefined});
    addBlock(node, {type: 'event', text: 'You added these cells yourself. The assistant sees them on your next message.'});
  }
  if (kind === 'note') {
    addBlock(node, {type: 'note', text: ''});
  } else {
    const wid = newWidget(kind, params || {}, 'you');
    addBlock(node, {type: 'widget', wid, tool: 'human', from: opts.from});
    node.label = `You added ${W[kind].label}`;
  }
  S.current = node.id;
  S.forkFrom = null;
  S.forceBranch = false;
  pendingScroll = {bottom: true};
  touch();
}

// A human edit to a widget param: the new version replaces the cell in place
// on the new path, and the original turn stays as a sibling (implicit branch).
function editParam(node, b, key, value) {
  const w = S.widgets[b.wid];
  if (String(w.params[key]) === String(value) || node.running || !node.parent) return;
  const base = w.base;
  const ver = S.verSeq[base] = (S.verSeq[base] || 1) + 1;
  const id = `${base}.${ver}`;
  S.widgets[id] = {id, kind: w.kind, params: {...w.params, [key]: value}, by: 'you', base};
  const k = node.blocks.indexOf(b);
  const fmtV = (v) => v === 'scope' ? 'scope' : typeof v === 'number' ? '#' + v : (v === '' ? 'any' :
    /^[\w$.]+\.[A-Z][\w$]*$/.test(String(v)) ? shortCls(String(v)) : String(v));
  const label = `Edited ${w.id}: ${key} → ${fmtV(value)}`;
  const origBranch = headOf(node.id).branch.title;
  const nn = newNode(node.parent, {by: 'you', label, edit: true, scope: node.scope,
    branch: {title: `Edit: ${w.id} ${key} → ${shortTitle(fmtV(value), 3)}`, status: 'open'}});
  for (const x of node.blocks.slice(0, k)) {
    if (x.type === 'thinking') continue;
    const copy = {...x, ui: {}};
    delete copy.id;
    addBlock(nn, copy);
  }
  addBlock(nn, {type: 'event', text: `✎ You changed ${w.id} → ${id} · ${key}: ${fmtV(w.params[key])} → ${fmtV(value)}. ` +
    `The original stays in ⑂ ${origBranch}.`});
  addBlock(nn, {type: 'widget', wid: id, tool: 'human', edited: w.id});
  S.current = nn.id;
  S.forkFrom = null;
  pendingScroll = {bottom: true};
  const env = {scopeDump: scopeOf(pathTo(nn.id))};
  const def = W[w.kind];
  const summary = def.summary(S.widgets[id].params, def.data(S.widgets[id].params, env), env);
  runScript('edit', nn, {edit: {wid: id, param: key, from: fmtV(w.params[key]), to: fmtV(value), summary}});
}

function startFork(nodeId, force) {
  S.forkFrom = nodeId;
  S.forceBranch = !!force || !!continuation(N(nodeId));
  pendingScroll = {bottom: true};
  touch();
  $('#prompt').focus();
}

function goto(nodeId, blockId) {
  S.current = tipOf(nodeId);
  S.forkFrom = null;
  S.forceBranch = false;
  S.showMap = false;
  pendingScroll = blockId ? {block: blockId} : {node: nodeId};
  touch();
}

function setScope(d) {
  N(viewEnd()).scope = d;
  touch();
}

function setSelection(sel) {
  S.selection = sel && selKey(sel) === selKey(S.selection) ? null : sel;
  touch();
}

// ---------------------------------------------------------------------------
// Floating UI: tooltip, menu, popovers, modal.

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

function openParamEditor(e, node, b, w, key, spec) {
  const cur = w.params[key];
  const apply = (v) => editParam(node, b, key, v);
  const hint = h('div.menu-hint', null, 'Changing a parameter creates a new version of this cell on a new branch.');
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
    opts = [['scope', 'Follow branch scope'], ...M.DUMPS.map((d) => [d.idx, `Pin to ${d.label}`])];
  } else if (spec.type === 'dumpnum') {
    opts = M.DUMPS.map((d) => [d.idx, d.label]);
  } else {
    opts = spec.options.map((o) => [o, o]);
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

// ---------------------------------------------------------------------------
// Markdown-lite with citations.

function esc(s) {
  return s.replace(/[&<>"]/g, (c) => ({'&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;'})[c]);
}

function md(text) {
  let s = esc(text);
  s = s.replace(/`([^`]+)`/g, '<code>$1</code>');
  s = s.replace(/\*\*([^*]+)\*\*/g, '<b>$1</b>');
  s = s.replace(/(^|[^*\w])\*([^*\s][^*]*)\*(?=[^*\w]|$)/g, '$1<i>$2</i>');
  s = s.replace(/(^|\W)_([^_]+)_(?=\W|$)/g, '$1<i>$2</i>');
  s = s.replace(/\[(w\d+(?:\.\d+)?)\]/g, '<span class="cite" data-cite="$1">$1</span>');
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

function wireCites(el, onPath) {
  for (const c of el.querySelectorAll('.cite')) {
    const wid = c.dataset.cite;
    const here = !onPath || onPath.has(wid);
    if (!here) {
      const where = findWidgetNode(wid);
      if (where) {
        c.classList.add('far');
        c.textContent = `${wid} ↗ ${headOf(where.node.id).branch.title}`;
      }
    }
    c.addEventListener('mouseenter', () => document.querySelectorAll(`[data-wid="${wid}"]`).forEach((x) => x.classList.add('hl')));
    c.addEventListener('mouseleave', () => document.querySelectorAll('.cell.hl').forEach((x) => x.classList.remove('hl')));
    c.addEventListener('click', () => {
      const target = document.querySelector(`.canvas [data-wid="${wid}"]`);
      if (target) { target.scrollIntoView({behavior: 'smooth', block: 'center'}); flash(target); return; }
      const where = findWidgetNode(wid);
      if (where) goto(where.node.id, where.block.id);
    });
  }
}

function flash(el) {
  el.classList.remove('flash');
  void el.offsetWidth;
  el.classList.add('flash');
}

// ---------------------------------------------------------------------------
// Block renderers.

function toolSig(w, b) {
  const def = W[w.kind];
  const p = Object.entries(w.params).filter(([k, v]) => v !== '' && def.params[k])
    .map(([k, v]) => `${k}=${typeof v === 'string' && v !== 'scope' ? JSON.stringify(v) : v}`).join(' ');
  if (b.tool === 'human') return `/${w.kind} ${p}`;
  return `${b.tool || 'show_view'}("${w.kind}"${p ? ', {' + p.replace(/ (?=\w+=)/g, ', ') + '}' : ''})`;
}

function cliOf(w, branchId) {
  const p = Object.entries(w.params).filter(([k, v]) => v !== '')
    .map(([k, v]) => `--${k}=${typeof v === 'string' && /\s|\[/.test(v) ? JSON.stringify(v) : v}`).join(' ');
  return `memscope canvas add ${w.kind} ${p} --branch=${branchId}`;
}

function paramChips(node, b, w, env) {
  const def = W[w.kind];
  return Object.entries(def.params).filter(([, spec]) => !spec.showIf || spec.showIf(w.params)).map(([k, spec]) => {
    const v = w.params[k];
    let shown = v;
    if (spec.type === 'dump') shown = v === 'scope' ? `scope (${M.DUMPS[env.scopeDump - 1].label.split(' ')[0]})` : `📌 #${v}`;
    else if (spec.type === 'dumpnum') shown = '#' + v;
    else if (v === '') shown = spec.placeholder || 'any';
    else if (typeof v === 'string' && v.includes('.') && !v.includes(' ') && v.length > 24) shown = shortCls(v);
    if (spec.long) shown = String(shown).split('\n')[0].slice(0, 40) + '…';
    return h('button.pchip', {title: `Edit ${k} (creates a new version on a new branch)`,
      onclick: (e) => openParamEditor(e, node, b, w, k, spec)}, h('span.pk', null, k), ' ', shown);
  });
}

function makeApi(node, b, env) {
  return {
    env, ui: b.ui, tip, untip,
    rerender: () => bump(b),
    menu: (e, items) => openMenu(e, items),
    select: (sel) => setSelection({...sel, wid: b.wid}),
    isSelected: (key) => selKey(S.selection) === key,
    addCell: (kind, params) => addHumanCell(kind, params, {from: b.wid}),
    setScope,
    forkAsk: (sel) => { S.selection = {...sel, wid: b.wid}; startFork(node.id, true); },
    gotoBranch: (title) => {
      const n = Object.values(S.nodes).find((x) => x.branch && x.branch.title === title);
      if (n) goto(n.id);
    },
  };
}

function renderWidget(node, b, env) {
  const w = S.widgets[b.wid];
  const def = W[w.kind];
  if (b.loading) {
    return h('div.cell.loading', {'data-wid': w.id},
      h('div.cell-call', null, h('span.spin'), h('span.mono', null, toolSig(w, b))),
      h('div.skel', null, h('div'), h('div'), h('div')));
  }
  const d = def.data(w.params, env);
  if (b.collapsed) {
    return h('div.chip-call', {'data-wid': w.id, onclick: () => { b.collapsed = false; bump(b); },
      title: 'The assistant looked at this. Click to expand.'},
    h('span.caret', null, '▸'), h('span.wid', null, w.id), h('span.cell-icon', null, def.icon),
    h('span.mono', null, toolSig(w, b)), h('span.chip-sum', null, '→ ' + def.summary(w.params, d, env)));
  }
  const api = makeApi(node, b, env);
  let body;
  try {
    body = def.render(w.params, d, api);
  } catch (e) {
    console.error(e);
    body = h('pre.err', null, String(e));
  }
  const foot = b.ui.foot;
  const footBtn = (k, label) => h('button.foot-btn', {class: foot === k ? 'on' : '',
    onclick: () => { b.ui.foot = foot === k ? null : k; bump(b); }}, label);
  const human = w.by === 'you';
  return h('div.cell', {'data-wid': w.id, id: 'blk-' + b.id, class: human ? 'human' : ''},
    h('div.cell-head', null,
      h('span.wid', null, w.id),
      h('span.cell-icon', null, def.icon),
      h('span.cell-title', null, def.title(w.params, env)),
      h('span.grow'),
      b.edited ? h('span.badge.edit', null, `✎ edited · was ${b.edited}`) : null,
      h('span.badge', {class: human ? 'you' : 'agent'}, human ? 'you' : '✦ assistant'),
      h('button.icon-btn', {title: 'Fork a new branch after this turn', onclick: () => startFork(node.id, true)}, '⑂'),
      !human ? h('button.icon-btn', {title: 'Collapse to a chip', onclick: () => { b.collapsed = true; bump(b); }}, '–') : null),
    h('div.cell-params', null, h('span.call', null, b.tool === 'human' ? `/${w.kind}` : `${b.tool}("${w.kind}")`),
      paramChips(node, b, w, env)),
    h('div.cell-body', null, body),
    h('div.cell-foot', null,
      footBtn('sql', 'SQL'), footBtn('read', 'What the assistant read'), footBtn('cli', 'CLI'),
      foot === 'sql' ? h('pre.foot-pre', null, def.sql(w.params, env)) : null,
      foot === 'read' ? h('pre.foot-pre', null, `${w.id} ← ${toolSig(w, b)}\n${def.summary(w.params, d, env)}`) : null,
      foot === 'cli' ? h('pre.foot-pre', null, `# same call from a terminal agent (Claude Code, Gemini CLI…)\n$ ${cliOf(w, headOf(node.id).id)}`) : null));
}

function statusPill(status) {
  const map = {open: ['open', '● open'], confirmed: ['ok', '✓ confirmed'], deadend: ['dead', '⛔ dead end'], refuted: ['dead', 'ruled out']};
  const [cls, label] = map[status] || map.open;
  return h('span.status', {class: cls}, label);
}

function renderBlock(node, b, env, onPath) {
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
        h('div.prompt-text', null, b.lead ? h('span.fork-ic', null, '⑂ ') : null, b.text,
          b.selection ? h('span.ctx-chip', null, '◎ ', b.selection.label, b.selection.wid ? ` · ${b.selection.wid}` : '') : null));
    case 'thinking':
      return h('div.thinking', null, h('span.spin'), b.text);
    case 'prose': {
      const el = h('div.prose', {html: md(b.text)});
      wireCites(el, onPath);
      return el;
    }
    case 'widget':
      return renderWidget(node, b, env);
    case 'plan':
      return h('div.plan', null, h('div.eyebrow', null, 'PLAN'),
        h('ol', null, b.steps.map((s, i) => {
          const next = !b.done[i] && b.done.slice(0, i).every(Boolean) && node.running;
          return h('li', {class: b.done[i] ? 'done' : next ? 'next' : ''},
            h('span.tick', null, b.done[i] ? '✓' : next ? '' : '○'), next ? h('span.spin.small') : null, s);
        })),
        h('div.plan-hint', null, 'Steer me: type a message at any time, or fork to try another route.'));
    case 'finding': {
      const ev = b.evidence.map((wid) => h('span.cite', {'data-cite': wid}, wid));
      const el = h('div.finding', {id: 'blk-' + b.id, class: b.status + (b.disputed ? ' disputed' : '')},
        h('div.finding-head', null,
          h('span.eyebrow.red', null, b.status === 'refuted' ? 'RULED OUT' : 'FINDING', ' · ', b.confidence.toUpperCase()),
          h('span.grow'),
          b.disputed ? h('span.badge.edit', null, '✗ disputed by you') : null,
          b.pinned ? h('span.badge.pin', null, `📌 in ledger · pinned by ${b.pinned}`) : null),
        h('div.finding-claim', null, b.claim),
        b.fix ? h('div.finding-fix', null, h('b', null, 'Suggested fix: '), b.fix) : null,
        h('div.finding-foot', null, h('span.muted', null, 'Evidence '), ev, h('span.grow'),
          b.pinned ? h('button.btn.ghost.small', {onclick: () => unpin(b)}, 'Unpin') :
            h('button.btn.ghost.small', {onclick: () => pin(node, b, 'you')}, '📌 Pin to ledger'),
          h('button.btn.ghost.small', {onclick: () => { b.disputed = !b.disputed; bump(b); }},
            b.disputed ? 'Undo dispute' : '✗ This is wrong')));
      wireCites(el, onPath);
      return el;
    }
    case 'leads': {
      const anyOpen = b.leads.some((l) => !l.nodeId);
      return h('div.leads', null,
        h('div.eyebrow', null, `${b.leads.length} LEADS`, h('span.muted.eyebrow-sub', null, ' · each one can run as its own branch')),
        b.leads.map((l, i) => {
          const child = l.nodeId && N(l.nodeId);
          const st = child && headOf(child.id).branch.status;
          return h('div.lead', null,
            h('div.lead-main', null, h('div.lead-title', null, l.title), h('div.lead-why', null, l.why)),
            child ? h('button.btn.small.ghost', {onclick: () => goto(child.id)},
              N(tipOf(child.id)).running || child.running ? [h('span.spin.small'), ' running…'] : statusPill(st), ' open →') :
              h('button.btn.small', {onclick: () => forkLead(node, b, i, true)}, '⑂ Fork'));
        }),
        anyOpen ? h('div.leads-foot', null,
          h('button.btn', {onclick: () => b.leads.forEach((l, i) => { if (!l.nodeId) forkLead(node, b, i, false); })},
            '⑂ Fork all & run in parallel'),
          h('span.muted', null, ' Sub-agents explore each lead in its own branch while you keep reading.')) : null);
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
          disabled: b.answer !== null && b.answer !== i,
          onclick: () => { if (b.answer !== null) return; b.answer = i; bump(b); b.resolve && b.resolve(i); },
        }, o))));
    case 'event':
      return h('div.event', null, b.text);
    case 'note': {
      const ta = h('textarea', {placeholder: 'Your note. The assistant reads it as context.', rows: 2});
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
  els = els.filter(Boolean);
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

function render() {
  const path = pathTo(viewEnd());
  const env = {scopeDump: scopeOf(path)};
  renderScopeBar(path, env);
  renderTree(path);
  renderCanvas(path, env);
  renderLedger();
  renderComposer(path);
  renderMap();
  document.body.classList.toggle('ledger-closed', !S.ledgerOpen);
}

function renderScopeBar(path, env) {
  const head = headOf(viewEnd());
  const ver = `${head.id}|${head.branch.title}|${head.branch.status}|${env.scopeDump}|${S.showMap}|${S.ledgerOpen}`;
  reconcile($('#scopebar'), [cached('scopebar', ver, () => {
    const title = h('input.branch-title', {value: head.branch.title, title: 'Branch title (click to rename)'});
    title.addEventListener('change', () => { head.branch.title = title.value; S.ledgerVer++; touch(); });
    const status = h('select.status-sel', null, [['open', '● open'], ['confirmed', '✓ confirmed'], ['deadend', '⛔ dead end']]
      .map(([v, l]) => h('option', {value: v, selected: head.branch.status === v}, l)));
    status.addEventListener('change', () => { head.branch.status = status.value; S.ledgerVer++; touch(); });
    const dump = h('select', null, M.DUMPS.map((d) => h('option', {value: d.idx, selected: d.idx === env.scopeDump}, `Dump ${d.label}`)));
    dump.addEventListener('change', () => setScope(Number(dump.value)));
    return h('div.scopebar-in', null,
      h('span.branch-ic', null, '⑂'), title, status,
      h('span.sep'),
      h('span.scope-l', null, 'Scope'),
      h('span.scope-chip', null, `${M.TRACE.process} · ${M.TRACE.pid}`),
      h('span.scope-chip', {title: 'Widgets set to "scope" follow this. Forks inherit it.'}, dump),
      h('span.grow'),
      h('button.btn.ghost.small', {class: S.showMap ? 'on' : '', onclick: () => { S.showMap = !S.showMap; touch(); }}, '◫ Map'),
      h('button.btn.ghost.small', {class: S.ledgerOpen ? 'on' : '', onclick: () => { S.ledgerOpen = !S.ledgerOpen; touch(); }}, '📌 Ledger'));
  })]);
}

function laneLayout() {
  const rows = [];
  let lanes = 0;
  const visit = (id, lane, depth) => {
    const n = N(id);
    rows.push({n, lane, depth});
    const kids = n.children.map(N);
    const cont = kids.find((c) => !c.branch);
    const others = kids.filter((c) => c !== cont);
    if (cont) visit(cont.id, lane, depth + 1);
    for (const c of others) visit(c.id, ++lanes, depth + 1);
  };
  visit(S.rootId, 0, 0);
  return {rows, lanes: lanes + 1};
}

function treeVer() {
  return Object.values(S.nodes).map((n) => `${n.id}${n.running ? '*' : ''}${n.branch ? n.branch.status + n.branch.title : ''}${n.label}`).join('|') +
    `|${S.current}|${S.forkFrom}`;
}

function renderTree(path) {
  const onPath = new Set(path.map((n) => n.id));
  reconcile($('#tree'), [cached('tree', treeVer(), () => {
    const {rows, lanes} = laneLayout();
    const RH = 30, LW = 13, X0 = 9;
    const idx = new Map(rows.map((r, i) => [r.n.id, i]));
    const svgW = X0 + lanes * LW;
    const svg = h('svg', {class: 'tree-svg', width: svgW, height: rows.length * RH});
    const laneX = (l) => X0 + l * LW;
    for (const r of rows) {
      if (!r.n.parent) continue;
      const p = rows[idx.get(r.n.parent)];
      const y0 = idx.get(r.n.parent) * RH + RH / 2, y1 = idx.get(r.n.id) * RH + RH / 2;
      const x0 = laneX(p.lane), x1 = laneX(r.lane);
      const d = x0 === x1 ? `M${x0},${y0} L${x1},${y1}` : `M${x0},${y0} C${x0},${y0 + RH * 0.6} ${x1},${y0 + RH * 0.2} ${x1},${y0 + RH * 0.8} L${x1},${y1}`;
      svg.append(h('path', {d, class: 'edge' + (onPath.has(r.n.id) ? ' on' : '')}));
    }
    for (const r of rows) {
      const y = idx.get(r.n.id) * RH + RH / 2;
      const st = headOf(r.n.id).branch.status;
      svg.append(h('circle', {cx: laneX(r.lane), cy: y, r: r.n.branch ? 5 : 3.5,
        class: `dot ${st}` + (onPath.has(r.n.id) ? ' on' : '') + (r.n.by === 'you' && !r.n.branch ? ' you' : '')}));
    }
    const list = h('div.tree-rows', {style: {paddingLeft: svgW + 4 + 'px'}}, rows.map((r) => {
      const n = r.n;
      const isHead = !!n.branch;
      const running = n.running;
      const label = !n.parent ? 'Trace loaded' : n.label;
      return h('div.tree-row', {
        class: (onPath.has(n.id) ? 'on ' : '') + (n.id === viewEnd() ? 'cur ' : '') + (isHead ? 'head' : ''),
        style: {height: RH + 'px'}, title: label,
        onclick: () => goto(n.id),
      },
      isHead && n.parent ? h('span.tr-branch', null, n.edit ? '✎ ' : '', n.branch.title) : null,
      !isHead || !n.parent ? h('span.tr-label', null, n.cells ? '+ ' : '', label) : null,
      running ? h('span.spin.small') : null,
      isHead && n.parent ? statusDot(headOf(n.id).branch.status) : null,
      h('button.tr-fork', {title: 'Fork from here', onclick: (e) => { e.stopPropagation(); S.current = tipOf(n.id); startFork(n.id, true); }}, '⑂'));
    }));
    return h('div.tree-in', null, svg, list);
  })]);
}

function statusDot(st) {
  return h('span.sdot', {class: st, title: st}, st === 'confirmed' ? '✓' : st === 'deadend' ? '⛔' : '');
}

function renderCanvas(path, env) {
  const canvas = $('#canvas');
  const scroller = $('#canvas-scroll');
  const nearBottom = scroller.scrollHeight - scroller.scrollTop - scroller.clientHeight < 160;
  const onPathW = new Set();
  for (const n of path) for (const b of n.blocks) if (b.type === 'widget') onPathW.add(b.wid);
  const ver0 = `${env.scopeDump}|${selKey(S.selection)}|${viewEnd()}|${S.ledgerVer}`;
  const turns = path.map((n, i) => {
    const turn = cached('turn:' + n.id, 'static', () => h('section.turn', {id: 'turn-' + n.id}));
    const next = path[i + 1];
    const els = [];
    if (n.branch && n.parent) {
      els.push(cached('bh:' + n.id, `${n.branch.title}|${n.branch.status}`, () =>
        h('div.branch-banner', null, h('span', null, n.edit ? '✎ ' : '⑂ '), 'Branch ', h('b', null, n.branch.title), statusPill(n.branch.status),
          h('span.muted', null, ` · forked from “${shortTitle(N(n.parent).label || 'Trace loaded', 6)}”`))));
    }
    for (const b of n.blocks) {
      els.push(cached('b:' + b.id, `${b.rev}|${ver0}`, () => renderBlock(n, b, env, onPathW)));
    }
    const others = n.children.map(N).filter((c) => c !== next);
    const footVer = `${others.map((c) => c.id + headOf(c.id).branch.status + (N(tipOf(c.id)).running ? '*' : '')).join()}|${n.running}|${!!next}|${S.forkFrom === n.id}`;
    els.push(cached('foot:' + n.id, footVer, () => h('div.turn-foot', null,
      n.running ? h('div.working', null, h('span.spin.small'), ' assistant is working…') : null,
      others.length ? h('div.forks', null, h('span.muted', null, `⑂ ${others.length} other ${others.length > 1 ? 'branches' : 'branch'} from here:`),
        others.map((c) => {
          const hd = c.branch ? c : headOf(c.id);
          return h('button.fork-pill', {class: hd.branch.status, onclick: () => goto(c.id)},
            N(tipOf(c.id)).running ? h('span.spin.small') : statusDot(hd.branch.status), hd.branch.title);
        })) : null,
      next && S.forkFrom !== n.id ? h('button.fork-here', {onclick: () => startFork(n.id, true)}, '⑂ fork after this turn') : null)));
    reconcile(turn, els);
    return turn;
  });
  if (S.forkFrom) {
    turns.push(cached('forkbanner', S.forkFrom + S.forceBranch, () => h('div.fork-banner', null,
      h('b', null, '⑂ New branch from here.'), ' Your next message or widget starts it. The turns above are shared with the other branches.',
      h('button.btn.ghost.small', {onclick: () => { S.forkFrom = null; S.forceBranch = false; touch(); }}, 'Cancel'))));
  }
  reconcile(canvas, turns);
  if (pendingScroll) {
    const ps = pendingScroll;
    pendingScroll = null;
    requestAnimationFrame(() => {
      let el = null;
      if (ps.block) el = document.getElementById('blk-' + ps.block);
      if (ps.node) el = document.getElementById('turn-' + ps.node);
      if (el) { el.scrollIntoView({behavior: 'smooth', block: ps.block ? 'center' : 'start'}); if (ps.block) flash(el); }
      else scroller.scrollTo({top: scroller.scrollHeight, behavior: 'smooth'});
    });
  } else if (nearBottom && N(viewEnd()).running) {
    scroller.scrollTop = scroller.scrollHeight;
  }
}

function renderLedger() {
  const ver = `${S.ledgerVer}|${S.current}|${treeVer()}`;
  reconcile($('#ledger'), [cached('ledger', ver, () => {
    const es = ledgerEntries();
    const group = (title, filter, cls) => {
      const items = es.filter(filter);
      if (!items.length) return null;
      return h('div.lg-group', null, h('div.lg-title', null, title, h('span.muted', null, ` ${items.length}`)),
        items.map(({node, block}) => {
          const hd = headOf(node.id);
          const el = h('div.lg-item', {class: cls, onclick: (e) => { if (!e.target.classList.contains('cite')) goto(node.id, block.id); }},
            h('div.lg-claim', null, block.claim),
            h('div.lg-meta', null, h('span.lg-branch', null, '⑂ ', hd.branch.title), statusDot(hd.branch.status),
              h('span.grow'), block.evidence.slice(0, 4).map((w) => h('span.cite', {'data-cite': w}, w))));
          wireCites(el, null);
          return el;
        }));
    };
    return h('div.ledger-in', null,
      h('div.lg-head', null, h('div.eyebrow', null, 'FINDINGS LEDGER'),
        h('div.lg-sub', null, 'Shared across all branches. Every branch\'s assistant reads it; everything else stays local to its branch.')),
      es.length ? null : h('div.lg-empty', null, 'Nothing pinned yet. Confirmed findings and ruled-out leads land here.'),
      group('Findings', (e) => e.block.status === 'confirmed', 'ok'),
      group('Hypotheses', (e) => e.block.status === 'open', 'open'),
      group('Ruled out', (e) => e.block.status === 'refuted', 'dead'),
      es.length ? h('button.btn.wide', {onclick: exportReport}, 'Export report') : null);
  })]);
}

function exportReport() {
  const es = ledgerEntries();
  const lines = [`# Memory investigation: ${M.TRACE.process}`, '', `Trace: ${M.TRACE.file} (${M.TRACE.duration})`, ''];
  for (const [title, st] of [['Findings', 'confirmed'], ['Hypotheses', 'open'], ['Ruled out', 'refuted']]) {
    const items = es.filter((e) => e.block.status === st);
    if (!items.length) continue;
    lines.push(`## ${title}`, '');
    for (const {node, block} of items) {
      lines.push(`- **${block.claim}**`);
      if (block.fix) lines.push(`  - Fix: ${block.fix}`);
      lines.push(`  - Evidence: ${block.evidence.join(', ')} (branch "${headOf(node.id).branch.title}")`);
    }
    lines.push('');
  }
  lines.push('Each evidence id links back to a widget on the shared canvas.');
  const text = lines.join('\n');
  showModal('Export report (markdown)', h('div', null,
    h('pre.report', null, text),
    h('button.btn', {onclick: () => navigator.clipboard && navigator.clipboard.writeText(text)}, 'Copy')));
}

function renderComposer(path) {
  const n = N(viewEnd());
  const turns = path.filter((x) => x.blocks.some((b) => b.type === 'prompt')).length;
  const widgets = path.reduce((s, x) => s + x.blocks.filter((b) => b.type === 'widget').length, 0);
  const ver = `${selKey(S.selection)}|${S.forkFrom}|${S.forceBranch}|${turns}|${widgets}|${S.ledger.length}|${path.length}|${!!continuation(n)}`;
  reconcile($('#cmp-ctx'), [cached('cmpctx', ver, () => h('div.cmp-ctx-in', null,
    S.forkFrom ? h('span.ctx-chip.fork', null, '⑂ new branch') : null,
    S.selection ? h('span.ctx-chip', null, '◎ ', S.selection.label, S.selection.wid ? ` · ${S.selection.wid}` : '',
      h('a', {onclick: () => setSelection(null)}, ' ✕')) : null,
    h('span.ctx-sum', {title: 'What the assistant gets: the turns on this path, plus the ledger'},
      `Assistant context: ${turns} turn${turns === 1 ? '' : 's'} · ${widgets} widgets on this path · ${S.ledger.length} ledger entries`))),
  ]);
  const sugg = path.length <= 1 ? A.SUGGESTIONS.root : A.SUGGESTIONS.later;
  reconcile($('#cmp-sugg'), [cached('sugg', sugg.join() + S.forkFrom, () => h('div.sugg-in', null,
    sugg.map((s) => h('button.sugg', {onclick: () => sendPrompt(s)}, s)),
    h('button.sugg.add', {onclick: () => { const p = $('#prompt'); p.value = '/'; p.focus(); updatePalette(); }}, '+ widget')))]);
  const ph = S.selection ? `Ask about ${S.selection.label}…` : S.forkFrom ? 'Ask something to start the new branch…' :
    `Ask about ${M.TRACE.process}…   ( / to add a widget yourself )`;
  $('#prompt').placeholder = ph;
}

// ---------------------------------------------------------------------------
// Map mode: branches laid out as a 2D tree of cards.

function renderMap() {
  const host = $('#map');
  host.style.display = S.showMap ? 'block' : 'none';
  if (!S.showMap) return;
  reconcile(host, [cached('map', treeVer() + S.ledgerVer, () => {
    const heads = Object.values(S.nodes).filter((n) => n.branch);
    const kids = new Map(heads.map((x) => [x.id, []]));
    for (const hd of heads) if (hd.parent) kids.get(headOf(hd.parent).id).push(hd);
    const pos = new Map();
    let row = 0;
    const place = (hd, depth) => {
      const ks = kids.get(hd.id);
      pos.set(hd.id, {x: depth, y: row});
      if (!ks.length) { row++; return; }
      ks.forEach((k) => place(k, depth + 1));
    };
    place(N(S.rootId), 0);
    const CW = 270, CH = 150, GX = 330, GY = 172, PAD = 24;
    const width = PAD * 2 + (Math.max(...[...pos.values()].map((p) => p.x)) + 1) * GX;
    const height = PAD * 2 + row * GY;
    const svg = h('svg', {class: 'map-svg', width, height});
    const curHead = headOf(viewEnd()).id;
    const cards = heads.map((hd) => {
      const p = pos.get(hd.id);
      const x = PAD + p.x * GX, y = PAD + p.y * GY;
      if (hd.parent) {
        const pp = pos.get(headOf(hd.parent).id);
        const px = PAD + pp.x * GX + CW, py = PAD + pp.y * GY + 40;
        svg.append(h('path', {class: 'edge on', d: `M${px},${py} C${px + 30},${py} ${x - 30},${y + 40} ${x},${y + 40}`}));
      }
      const lane = [];
      for (let n = hd; n; n = continuation(n)) lane.push(n);
      const blocks = lane.flatMap((n) => n.blocks);
      const ws = blocks.filter((b) => b.type === 'widget').map((b) => W[S.widgets[b.wid].kind].icon);
      const f = blocks.find((b) => b.type === 'finding');
      const running = lane.some((n) => n.running);
      return h('div.map-card', {class: hd.branch.status + (hd.id === curHead ? ' cur' : ''),
        style: {left: x + 'px', top: y + 'px', width: CW + 'px', height: CH + 'px'},
        onclick: () => goto(hd.id)},
      h('div.mc-head', null, running ? h('span.spin.small') : statusDot(hd.branch.status), h('b', null, hd.branch.title)),
      hd.parent ? h('div.mc-from', null, `from “${shortTitle(N(hd.parent).label || 'Trace loaded', 6)}”`) : h('div.mc-from', null, M.TRACE.file),
      h('div.mc-icons', null, ws.slice(0, 10).map((i) => h('span', null, i)), h('span.muted', null, ` ${lane.length} turn${lane.length === 1 ? '' : 's'} · ${ws.length} widget${ws.length === 1 ? '' : 's'}`)),
      f ? h('div.mc-finding', null, f.claim) : h('div.mc-finding.muted', null, running ? 'Investigating…' : 'No finding yet'));
    });
    return h('div.map-in', {style: {width: width + 'px', height: height + 'px'}},
      svg, cards);
  })]);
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
  const root = newNode(null, {by: 'system', label: 'Trace loaded', branch: {title: 'Main line', status: 'open'}});
  addBlock(root, {type: 'trace'});
  S.rootId = root.id;
  S.current = root.id;
  touch();
}

async function buildDemo() {
  const keep = S ? S.speed : 1;
  newInvestigation(keep);
  S.speed = Infinity;
  const root = N(S.rootId);
  const n1 = newNode(root.id, {by: 'you', label: 'Why is com.example.app using so much memory?'});
  addBlock(n1, {type: 'prompt', text: n1.label});
  await runScript('overview', n1);
  const leads = n1.blocks.find((b) => b.type === 'leads');
  for (let i = 0; i < leads.leads.length; i++) await forkLead(n1, leads, i, false);
  // A human edit inside the Bitmaps branch (implicit branch).
  const bm = N(leads.leads[0].nodeId);
  const objs = bm.blocks.find((b) => b.type === 'widget' && S.widgets[b.wid].kind === 'java_objects');
  editParam(bm, objs, 'cls', 'byte[]');
  await new Promise((r) => setTimeout(r, 0));
  const n2 = newNode(n1.id, {by: 'you', label: 'Summarize what we know so far'});
  addBlock(n2, {type: 'prompt', text: n2.label});
  await runScript('summary', n2);
  S.current = n2.id;
  S.speed = keep;
  memo.clear();
  touch();
}

function initSidebar() {
  $('#trace-box').replaceChildren(
    h('div.tb-proc', null, M.TRACE.process), h('div.tb-meta', null, `pid ${M.TRACE.pid} · ${M.TRACE.duration}`),
    h('div.tb-meta', null, M.TRACE.sources.join(' · ')));
  $('#btn-new').addEventListener('click', () => newInvestigation());
  $('#btn-demo').addEventListener('click', () => buildDemo());
  $('#btn-map').addEventListener('click', () => { S.showMap = !S.showMap; touch(); });
  for (const b of document.querySelectorAll('[data-speed]')) {
    b.addEventListener('click', () => {
      S.speed = b.dataset.speed === 'inf' ? Infinity : Number(b.dataset.speed);
      document.querySelectorAll('[data-speed]').forEach((x) => x.classList.toggle('on', x === b));
    });
  }
}

document.addEventListener('click', (e) => { if (!e.target.closest('#menu')) closeMenu(); });
document.addEventListener('keydown', (e) => {
  if (e.key === 'Escape') { closeMenu(); $('#modal').style.display = 'none'; if (S.showMap) { S.showMap = false; touch(); } }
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
