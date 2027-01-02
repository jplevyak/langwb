// langwb explore: pages over a compilation record (docs/STEP13_EXPLORER.md §4 M4).
// Data comes as scripts (data/<name>.js calling lwData), so the pages work
// from the built-in server and from an --export directory opened as files.
'use strict';

const DATA = {};
const waiting = {};
function lwData(name, value) {
  DATA[name] = value;
  (waiting[name] || []).forEach(([res]) => res(value));
  delete waiting[name];
}
function load(name) {
  if (DATA[name]) return Promise.resolve(DATA[name]);
  return new Promise((resolve, reject) => {
    const first = !waiting[name];
    (waiting[name] = waiting[name] || []).push([resolve, reject]);
    if (!first) return;
    const s = document.createElement('script');
    s.src = 'data/' + name + '.js';
    s.onerror = () => {
      const cbs = waiting[name] || [];
      delete waiting[name];
      const err = new Error('cannot load data/' + name + '.js');
      cbs.forEach(([, rej]) => rej(err));
    };
    document.head.appendChild(s);
  });
}

// ---- helpers --------------------------------------------------------------
const esc = s => String(s == null ? '' : s).replace(/[&<>"']/g,
  c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[c]);
const el = (tag, attrs = {}, html = '') => {
  const e = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs)) {
    if (k === 'on') for (const [ev, f] of Object.entries(v)) e.addEventListener(ev, f);
    else e.setAttribute(k, v);
  }
  if (html) e.innerHTML = html;
  return e;
};
const base = p => String(p || '').split('/').pop() || '<input>';
const view = () => document.getElementById('view');
function badge(outcome) {
  const cls = { ok: 'ok', rewrote: 'ok', cloned: 'ok', valid: 'ok', survived: 'ok',
    failed: 'bad', invalid: 'bad', 'pass-cap': 'warn', declined: 'warn', duplicate: 'warn' }[outcome] || '';
  return `<span class="badge ${cls}">${esc(outcome)}</span>`;
}
function scopeKind(id) {
  const s = (DATA.meta.scopes || []).find(x => x.id === id);
  return s ? s.kind : '?';
}
function chip(id, intro) {
  const hue = (id * 137) % 360;
  return `<span class="chip${intro ? ' intro' : ''}" style="background:hsl(${hue} 55% 42%)" ` +
    `title="scope ${id}: ${esc(scopeKind(id))}">${id}</span>`;
}
const chips = (sc, intro) => (sc || []).map(id => chip(id, id === intro)).join('');
function moduleName(id) {
  const m = DATA.meta.modules.find(x => x.id === id);
  return m ? base(m.path) : (id == null ? '—' : '#' + id);
}
const runLink = id => id == null ? '—'
  : `<a href="#runs/${id}">run ${id}</a>`;
const stepLink = id => `<a href="#steps/${id}">step ${id}</a>`;
// Where an interface name is defined: a `.lang` (linked to its source when
// the record has it), minilang's library, or the workbench.
function originHtml(o) {
  if (o == null) return '<span class="badge wb">workbench</span>';
  if (o === 'minilang') return '<span class="badge">minilang</span>';
  const mod = DATA.meta.modules.find(x => x.path === o);
  const name = esc(base(o).replace(/\.lang$/, ''));
  return mod && !mod.cached ? `<a href="#source/${mod.id}">${name}</a>` : name;
}
const PHASES = { 'run time': 'run time', syntax: 'compile time: syntax', analysis: 'compile time: analysis',
  transfer: 'compile time: transfer' };
const phaseText = p => p ? PHASES[p] || p : '';
// "workbench primitive, compile time: syntax": what a name is, for titles.
const describeName = r => `${r.origin == null ? 'workbench ' : ''}${r.kind}${r.phase ? ', ' + phaseText(r.phase) : ''}`;
function walk(n, f, depth = 0) { if (!n) return; f(n, depth); (n.ch || []).forEach(c => walk(c, f, depth + 1)); }

// A collapsible tree of recorded nodes. opts: {intro, open, select(node), selected}
function renderTree(node, opts = {}) {
  const ul = el('ul', { class: 'tree' });
  if (node) ul.appendChild(treeItem(node, opts, 0));
  return ul;
}
function nodeLabel(n, opts) {
  const kind = n.k && n.k !== 'terminal' && n.k !== 'none' && n.k !== 'passthrough' ? ` <span class="kind">${esc(n.k)}</span>` : '';
  const txt = n.t != null ? ` <span class="txt">${esc(n.t)}</span>` : '';
  const from = n.d != null ? ' <span class="muted" title="introduced by the macro step whose call is node ' + n.d + '">↖</span>' : '';
  const loc = n.l ? ` <span class="muted">${n.l}:${n.c}</span>` : '';
  return `<span class="sym">${esc(n.y)}</span>${kind}${txt}${from}${loc} ${chips(n.sc, opts.intro)}`;
}
function treeItem(n, opts, depth) {
  const li = el('li');
  const intro = opts.intro && (n.sc || []).includes(opts.intro);
  const classes = [];
  if (intro) classes.push('intro-node');
  if (n.k === 'amb') classes.push('amb');
  if (opts.selected && opts.selected === n.o) classes.push('sel');
  const title = `occ ${n.o} · syntax ${n.s}${n.m ? ' · from ' + n.m : ''}`;
  if (!n.ch || n.ch.length === 0) {
    li.className = ['leaf', ...classes].join(' ');
    li.innerHTML = nodeLabel(n, opts);
    li.title = title;
  } else {
    const det = el('details');
    det.className = classes.join(' ');
    const sum = el('summary', { title }, nodeLabel(n, opts));
    det.appendChild(sum);
    let filled = false;
    const fill = () => {
      if (filled) return;
      filled = true;
      const ul = el('ul');
      n.ch.forEach(c => ul.appendChild(treeItem(c, opts, depth + 1)));
      det.appendChild(ul);
    };
    det.addEventListener('toggle', () => { if (det.open) fill(); });
    if (depth < (opts.open == null ? 3 : opts.open)) { det.open = true; fill(); }
    li.appendChild(det);
  }
  if (opts.select) li.addEventListener('click', e => { e.stopPropagation(); opts.select(n); });
  return li;
}

// ---- views ------------------------------------------------------------------
function overview() {
  const m = DATA.meta;
  const meta = Object.fromEntries(m.meta.map(r => [r.key, r.value]));
  const v = view();
  const diags = m.diagnostics.map(d => `<tr><td>${badge(d.severity)}</td><td class="mono">${esc(base(d.file))}:${d.line}:${d.col}</td><td>${esc(d.message)}</td></tr>`).join('');
  v.innerHTML = `
    <h2>Compilation</h2>
    <table class="kv"><tr><td>command</td><td class="mono">${esc(meta.argv)}</td></tr>
      <tr><td>result</td><td>${badge(meta.result || '?')}</td></tr>
      <tr><td>recorded</td><td>${esc(meta.started)}</td></tr>
      <tr><td>contents</td><td>${m.modules.length} modules · ${m.steps.length} macro steps ·
        ${m.runs.length} analysis runs · ${m.clones.length} clone decisions · ${m.ambs.length} ambiguity rows</td></tr></table>
    <h2>Modules</h2>
    <table><tr><th>#</th><th>file</th><th>language</th><th>forms</th><th>imports</th></tr>
      ${m.modules.map(x => `<tr><td>${x.id}</td><td><a href="#source/${x.id}">${esc(base(x.path))}</a>
        <span class="muted mono">${esc(x.path)}</span>${x.cached ? ' <span class="badge">cached</span>' : ''}</td>
        <td>${esc(x.lang || '')}</td><td class="num">${x.forms}</td>
        <td>${m.imports.filter(i => i.importer_id === x.id).map(i => esc(moduleName(i.imported_id))).join(', ')}</td></tr>`).join('')}</table>
    <h2>Diagnostics</h2>
    ${diags ? `<table>${diags}</table>` : '<p class="muted">None.</p>'}`;
}

async function source(moduleId) {
  const m = DATA.meta;
  const withSource = m.modules.filter(x => !x.cached);
  if (moduleId == null || !m.modules.find(x => x.id === moduleId)) moduleId = withSource.length ? withSource[0].id : 0;
  const mod = await load('module-' + moduleId);
  const v = view();
  v.innerHTML = '';
  const bar = el('div', { class: 'toolbar' });
  const sel = el('select');
  m.modules.forEach(x => sel.appendChild(el('option', { value: x.id }, esc(base(x.path)) + (x.cached ? ' (cached)' : ''))));
  sel.value = moduleId;
  sel.addEventListener('change', () => { location.hash = '#source/' + sel.value; });
  bar.append('Module ', sel, el('span', { class: 'muted' }, ' Click in the source to see a node’s history.'));
  {
    const mi = m.modules.find(x => x.id === moduleId);
    const fi = (m.interfaces || []).find(i => i.id === mi.interface_id);
    if (fi) bar.append(el('span', {}, `· sees <a href="#interface/${fi.id}">${esc(fi.language || 'the workbench')}’s interface</a>`));
    if (/\.lang$/.test(mi.path) && (m.interfaces || []).length) {
      bar.append(el('span', { class: 'muted' }, '· <span class="wbname">underlined</span>: a workbench name (unless the code binds it locally)'));
    }
  }
  v.appendChild(bar);
  if (m.modules.find(x => x.id === moduleId).cached) {
    v.appendChild(el('p', { class: 'muted' }, 'This language was loaded by an earlier evaluation in the same process, so the record has no source for it.'));
    return;
  }
  const cols = el('div', { class: 'cols' });
  const left = el('div', { class: 'panel' });
  const right = el('div', { class: 'panel' });
  cols.append(left, right);
  v.appendChild(cols);

  const lines = mod.source.split('\n');
  const code = el('div', { class: 'code' });
  const file = m.modules.find(x => x.id === moduleId).path;
  // A program module's interface, for its nodes; any interface's workbench
  // names, to mark them in a `.lang`'s code (Step 15 §5.2).
  const ifaceId = m.modules.find(x => x.id === moduleId).interface_id;
  const isLang = /\.lang$/.test(file);
  const iface = ifaceId != null ? await load('interface-' + ifaceId)
    : isLang && (m.interfaces || []).length ? await load('interface-' + m.interfaces[0].id) : null;
  const wbNames = new Map();
  // Only the workbench's own: minilang's `c_call` is also declaration syntax.
  if (isLang && iface) iface.names.forEach(r => { if (r.origin == null) wbNames.set(r.name, r); });
  // A diagnostic's file is the module's path as shown (relative under the
  // working directory); match by path, not by name, so two `util.ml`s differ.
  const sameFile = f => !!f && (f === file || file.endsWith('/' + f) || f.endsWith('/' + file));
  const diagLines = new Set(m.diagnostics.filter(d => (moduleId === 0 ? !d.file : sameFile(d.file))).map(d => d.line));
  lines.forEach((text, i) => {
    const row = el('div', { class: 'row' + (diagLines.has(i + 1) ? ' diag' : ''), 'data-line': i + 1 });
    row.innerHTML = `<span class="ln">${i + 1}</span><span class="t">${wbNames.size ? markWorkbenchNames(text, wbNames) : esc(text)}</span>`;
    code.appendChild(row);
  });
  left.appendChild(code);

  // Every parsed node of the module, for lookups by position.
  const nodes = [];
  Object.values(mod.trees).forEach(t => walk(t, n => { if (n.l > 0) nodes.push(n); }));
  const size = n => ((n.el || n.l) - n.l) * 10000 + ((n.ec || n.c) - n.c);
  const covers = (n, line, col) => {
    const el2 = n.el || n.l, ec = n.el ? n.ec : n.c + String(n.t || '').length;
    return (line > n.l || (line === n.l && col >= n.c)) && (line < el2 || (line === el2 && col <= ec));
  };
  // The binder a reference resolves to: its text and position when it is
  // one of this module's parsed nodes.
  const binderOf = sid => {
    if (sid == null) return '';
    const b = nodes.find(x => x.s === sid);
    return b ? `<span class="mono">${esc(b.t != null ? b.t : b.y)}</span> at ${b.l}:${b.c}` : `<span class="mono muted">syntax ${sid}</span>`;
  };
  const showNode = n => {
    code.querySelectorAll('.row.span, .row.hl').forEach(r => r.classList.remove('span', 'hl'));
    for (let l = n.l; l <= (n.el || n.l); l++) {
      const r = code.querySelector(`.row[data-line="${l}"]`);
      if (r) r.classList.add(l === n.l ? 'hl' : 'span');
    }
    const hist = mod.history[n.s] || [];
    const attrs = mod.attrs.filter(a => a.syntax_id === n.s);
    // The language's names this identifier may be, unless a binding of the
    // program's own shadows it (IFA's binder says so).
    const bound = attrs.some(a => a.binder != null);
    let leaf = n;
    while (leaf.t == null && leaf.ch && leaf.ch.length === 1) leaf = leaf.ch[0];
    const word = leaf.t;
    const named = iface && word != null && !bound ? iface.names.filter(r => r.visible === word || (r.visible == null && r.name === word)) : [];
    const ifaceHtml = named.length ? `<h3>In the language’s interface</h3><table>${named.map(r =>
      `<tr><td class="mono">${esc(r.visible || r.name)}</td><td>${r.visible == null ? '<span class="badge bad">hidden from programs</span> ' : ''}${esc(describeName(r))}
        ${r.name !== (r.visible || r.name) ? ' <span class="mono">' + esc(r.name) + '</span>' : ''}${r.canonical ? ' → <span class="mono">' + esc(r.canonical) + '</span>' : ''}</td>
        <td>from ${originHtml(r.origin)}</td></tr>`).join('')}</table>
      <p class="muted">${attrs.length ? 'No program binding of its own.' : 'Unless the program binds this name itself (no analysis attributes were recorded for it).'}
        ${iface ? `<a href="#interface/${iface.id}">The whole interface</a>` : ''}</p>` : '';
    right.innerHTML = `
      <h3><span class="mono">${esc(n.y)}</span> ${n.k && n.k !== 'none' ? '<span class="badge">' + esc(n.k) + '</span>' : ''}
        ${n.t != null ? '<span class="mono">' + esc(n.t) + '</span>' : ''}</h3>
      <table class="kv"><tr><td>at</td><td>${n.l}:${n.c}–${n.el}:${n.ec}</td></tr>
        <tr><td>scopes</td><td>${chips(n.sc) || '—'}</td></tr>
        <tr><td>ids</td><td class="mono">syntax ${n.s} · parsed occurrence ${n.o}</td></tr></table>
      <h3>Where it went</h3>
      ${hist.length ? `<table><tr><th>stage</th><th>in</th><th>occurrence</th></tr>${hist.map(([stage, step, occ]) =>
        `<tr><td>${esc(stage)}</td><td>${step != null ? stepLink(step) + ' ' + esc((m.steps.find(s => s.id === step) || {}).macro || '') : ''}</td><td class="mono">${occ}</td></tr>`).join('')}</table>`
        : '<p class="muted">Only in the parse: the syntax stage rewrote it away.</p>'}
      <h3>What IFA found</h3>
      ${attrs.length ? `<table><tr><th>run</th><th>types</th><th>constant</th><th>fields</th><th>contours</th><th>binder</th><th>used</th><th>calls</th></tr>${attrs.map(a =>
        `<tr><td>${runLink(a.run_id)} ${esc((m.runs.find(r => r.id === a.run_id) || {}).purpose || '')}</td>
          <td class="mono">${esc((JSON.parse(a.types || '[]')).join(' | '))}${a.monomorphic ? '' : (JSON.parse(a.types || '[]').length ? ' <span class="muted">(not monomorphic)</span>' : '')}</td>
          <td class="mono">${a.constant == null ? '' : esc(Number.isInteger(a.constant) && JSON.parse(a.types || '[]').includes('float64') ? a.constant.toFixed(1) : a.constant)}</td><td class="mono">${esc(JSON.parse(a.fields || '[]').join(', '))}</td>
          <td class="num">${a.contours}</td><td>${binderOf(a.binder)}</td>
          <td>${a.live == null ? '' : a.live ? 'yes' : '<b>no</b>'}</td><td class="mono">${esc(JSON.parse(a.targets || '[]').join(' | '))}</td></tr>`).join('')}</table>`
        : '<p class="muted">No attributes recorded for this node.</p>'}
      ${paramModesHtml(mod.param_modes || [], r => r.syntax_id === n.s, true)}
      ${effectsHtml(mod.effects || [], r => r.syntax_id === n.s)}
      ${ifaceHtml}`;
  };
  code.addEventListener('click', e => {
    const row = e.target.closest('.row');
    if (!row) return;
    const line = +row.dataset.line;
    let col = 0;
    const sel2 = window.getSelection();
    const tEl = row.querySelector('.t');
    if (sel2 && sel2.anchorNode && tEl && tEl.contains(sel2.anchorNode)) {
      const r = document.createRange();
      r.selectNodeContents(tEl);
      r.setEnd(sel2.anchorNode, sel2.anchorOffset);
      col = r.toString().length;
    }
    const hits = nodes.filter(n => covers(n, line, col));
    if (hits.length) showNode(hits.reduce((a, b) => size(b) < size(a) ? b : a));
  });
  right.innerHTML = `<h3>Forms</h3><table><tr><th>#</th><th>kind</th><th>at</th><th>text</th></tr>${mod.forms.map(f =>
    `<tr><td>${f.form_index}</td><td>${esc(f.kind)}${f.imported_id != null ? ' → <a href="#source/' + f.imported_id + '">' + esc(moduleName(f.imported_id)) + '</a>' : ''}</td>
     <td class="mono">${f.line}:${f.col}</td><td class="mono">${esc(String(f.text).split('\n')[0].slice(0, 70))}</td></tr>`).join('')}</table>
    ${paramModesHtml(mod.param_modes || [], () => true, false)}
    ${mod.grammar.length ? `<h3>Grammar rules declared here</h3><table><tr><th>form</th><th>op</th><th>production</th><th>rule</th></tr>${mod.grammar.map(g =>
      `<tr><td>${g.form_index}</td><td>${esc(g.op)}</td><td class="mono">${esc(g.production)}</td><td class="mono">${esc(g.rhs)}</td></tr>`).join('')}</table>` : ''}`;
}

function effectsHtml(rows, pick) {
  rows = rows.filter(pick);
  if (!rows.length) return '';
  const run = Math.max(...rows.map(r => r.run_id));
  rows = rows.filter(r => r.run_id === run);
  const loc = (l, c) => l > 0 ? `${l}:${c}` : '';
  return `<h3>Effects</h3><table><tr><th>kind</th><th>type</th><th>group</th><th>site</th><th>made</th><th>via</th></tr>${rows.map(r =>
    `<tr><td><span class="badge">${esc(r.kind)}</span></td><td class="mono">${esc(r.type)}</td><td class="num">${esc(r.grp)}</td>
      <td class="mono">${esc(loc(r.site_line, r.site_col))}</td><td class="mono">${esc(loc(r.made_line, r.made_col))}</td>
      <td class="mono">${esc(loc(r.via_line, r.via_col))}</td></tr>`).join('')}</table>`;
}

// Step 17 M2 (W6): what each function does with each parameter (read,
// write or keep), per contour, from the last analysis run that has them:
// `push(s: write, x: keep)`, and with `detail` each mode's reason and where.
function paramModesHtml(rows, pick, detail) {
  rows = rows.filter(pick);
  if (!rows.length) return '';
  const run = Math.max(...rows.map(r => r.run_id));
  rows = rows.filter(r => r.run_id === run);
  const groups = new Map();
  rows.forEach(r => {
    const k = r.syntax_id + '/' + r.contour;
    if (!groups.has(k)) groups.set(k, []);
    groups.get(k).push(r);
  });
  const seen = new Set();
  const lines = [];
  groups.forEach(ps => {
    const sig = `${ps[0].function}(${ps.map(p => p.mode == null ? p.name : `${p.name}: ${p.mode}`).join(', ')})`;
    if (seen.has(sig)) return;
    seen.add(sig);
    lines.push({ sig, ps });
  });
  const modeBadge = m => m === 'read' ? esc(m) : `<b>${esc(m)}</b>`;
  return `<h3>Parameter modes</h3><p class="muted">What each function does with each parameter, per contour (run ${runLink(run)}).</p>
    <table><tr><th>function</th>${detail ? '<th>parameter</th><th>mode</th><th>why</th><th>at</th>' : ''}</tr>${lines.map(({ sig, ps }) =>
      detail ? ps.map((p, i) => `<tr><td class="mono">${i === 0 ? esc(sig) : ''}</td><td class="mono">${esc(p.name)}</td><td>${p.mode == null ? '<span class="muted">(not a record)</span>' : modeBadge(p.mode)}${p.returns ? ' <span class="muted">(returned)</span>' : ''}</td>
        <td>${p.reason ? esc(p.function + ' ' + p.reason) : ''}</td><td class="mono">${p.site_line != null ? p.site_line + ':' + p.site_col : ''}</td></tr>`).join('')
      : `<tr><td class="mono">${esc(sig)}</td></tr>`).join('')}</table>`;
}

async function steps(stepId) {
  const m = DATA.meta;
  const v = view();
  v.innerHTML = '';
  if (!m.steps.length) { v.innerHTML = '<p class="muted">No macro steps were recorded.</p>'; return; }
  if (stepId == null || !m.steps.find(s => s.id === stepId)) stepId = m.steps[0].id;
  const cur = m.steps.find(s => s.id === stepId);
  const idx = m.steps.indexOf(cur);
  const bar = el('div', { class: 'toolbar' });
  const prev = el('button', { on: { click: () => { if (idx > 0) location.hash = '#steps/' + m.steps[idx - 1].id; } } }, '◀ previous');
  const next = el('button', { on: { click: () => { if (idx + 1 < m.steps.length) location.hash = '#steps/' + m.steps[idx + 1].id; } } }, 'next ▶');
  bar.append(prev, next, el('span', {}, ` step ${cur.id} of ${m.steps.length}: <b>${esc(cur.macro)}</b> (${esc(cur.kind)}, phase ${cur.phase}) ${badge(cur.outcome)}
    in ${esc(moduleName(cur.module_id))} at ${cur.line}:${cur.col}
    · intro scope ${cur.intro_scope != null ? chip(cur.intro_scope, true) : '—'} · definition scope ${cur.def_scope != null ? chip(cur.def_scope) : '—'}
    ${cur.parent_step != null ? ' · inside ' + stepLink(cur.parent_step) : ''}`));
  v.appendChild(bar);
  const cols = el('div', { class: 'cols3' });
  const list = el('div', { class: 'panel steplist' });
  const depth = s => { let d = 0; while (s && s.parent_step != null) { d++; s = m.steps.find(x => x.id === s.parent_step); } return d; };
  m.steps.forEach(s => {
    const d = el('div', { class: s.id === stepId ? 'cur' : '', title: `${s.kind} ${s.macro} (${s.outcome})` },
      `${'&nbsp;&nbsp;'.repeat(depth(s))}${s.id}. ${s.phase ? '<span class="muted">[1]</span> ' : ''}${esc(s.macro)} ${s.outcome !== 'rewrote' ? badge(s.outcome) : ''}`);
    d.addEventListener('click', () => { location.hash = '#steps/' + s.id; });
    list.appendChild(d);
  });
  const before = el('div', { class: 'panel' }, '<h3>Before: the call</h3>');
  const after = el('div', { class: 'panel' }, '<h3>After: its rewrite</h3>');
  cols.append(list, before, after);
  v.appendChild(cols);
  const cl = list.querySelector('.cur');
  if (cl) cl.scrollIntoView({ block: 'nearest' });
  const st = await load('step-' + stepId);
  before.appendChild(renderTree(st.before, { open: 4 }));
  if (st.after) {
    after.appendChild(renderTree(st.after, { intro: cur.intro_scope, open: 4 }));
    after.appendChild(el('p', { class: 'muted' }, 'Highlighted: nodes carrying the step’s intro scope (introduced by the macro’s template). ↖: introduced by this step.'));
  } else {
    after.appendChild(el('p', { class: 'muted' }, cur.outcome === 'declined' ? 'The macro declined: it returned its input, and expansion went on into the children.' : 'The macro failed.'));
  }
  if (st.children.length) after.appendChild(el('p', {}, 'Steps run while it expanded: ' + st.children.map(c => stepLink(c.id)).join(', ')));
}

async function parse(moduleId, formIndex) {
  const m = DATA.meta;
  const withSource = m.modules.filter(x => !x.cached);
  if (moduleId == null || !m.modules.find(x => x.id === moduleId)) moduleId = withSource.length ? withSource[0].id : 0;
  const mod = await load('module-' + moduleId);
  const parsed = mod.forms.filter(f => f.parsed_occ != null);
  const v = view();
  v.innerHTML = '';
  const bar = el('div', { class: 'toolbar' });
  const msel = el('select');
  m.modules.forEach(x => msel.appendChild(el('option', { value: x.id }, esc(base(x.path)))));
  msel.value = moduleId;
  msel.addEventListener('change', () => { location.hash = '#parse/' + msel.value; });
  const fsel = el('select');
  parsed.forEach(f => fsel.appendChild(el('option', { value: f.form_index },
    `${f.form_index}: ${esc(String(f.text).split('\n')[0].slice(0, 50))}${f.amb_count ? ' (' + f.amb_count + ' Amb)' : ''}`)));
  if (formIndex == null || !parsed.find(f => f.form_index === formIndex)) formIndex = parsed.length ? (parsed.find(f => f.amb_count) || parsed[0]).form_index : null;
  if (formIndex != null) fsel.value = formIndex;
  fsel.addEventListener('change', () => { location.hash = `#parse/${moduleId}/${fsel.value}`; });
  bar.append('Module ', msel, ' form ', fsel);
  v.appendChild(bar);
  const cols = el('div', { class: 'cols' });
  const left = el('div', { class: 'panel' });
  const right = el('div', { class: 'panel' });
  cols.append(left, right);
  v.appendChild(cols);
  if (formIndex == null) { left.innerHTML = '<p class="muted">This module has no statements or expressions (only declarations).</p>'; return; }
  const tree = mod.trees[formIndex];
  left.appendChild(renderTree(tree, { open: 6 }));
  const ambIds = [];
  walk(tree, n => { if (n.k === 'amb') ambIds.push(n.s); });
  const choices = (mod.choices || []).filter(c => c.form_index === formIndex);
  const rule = (prod, text) => `<span class="mono">${esc(prod)}: ${esc(text || '?')}</span>`;
  const why = c => {
    const span = `<span class="mono">${esc(c.text)}</span> <span class="muted">${c.line}:${c.col}–${c.end_line}:${c.end_col}</span>`;
    if (c.kind === 'rule-priority') {
      return `Did not build ${rule(c.dropped, c.dropped_rule)} over ${span}: its ${esc(c.child || '')} operand would be
        ${rule(c.kept, c.kept_rule)}, which ${c.kept_priority === c.dropped_priority ? 'has the same priority on the wrong side for its associativity'
        : 'binds ' + (c.kept_priority < c.dropped_priority ? 'more loosely' : 'more tightly') + ` (priority ${c.kept_priority} against ${c.dropped_priority})`}.`;
    }
    if (c.kind === 'operator-priority') {
      return `Did not reduce ${rule(c.dropped, c.dropped_rule)} over ${span}: an operator's priority or associativity forbids it.`;
    }
    if (c.kind === 'stack-priority') {
      return `Dropped a parse with ${esc(c.dropped)} on top for one with ${esc(c.kept)}: operator priority ${c.dropped_priority} is below ${c.kept_priority}.`;
    }
    const reason = { 'deep-priority': 'its rules have higher priorities', greediness: 'it is greedier (longer earlier matches)',
      height: 'its tree is shallower' }[c.kind] || esc(c.kind);
    return `For ${span}, kept ${rule(c.kept, c.kept_rule)} over ${rule(c.dropped, c.dropped_rule)}: ${reason}.`;
  };
  const choicesHtml = choices.length
    ? `<h3>The parser’s own decisions (${choices.length})</h3><p class="muted">Precedence, associativity, greediness:
        settled inside DParser before any Amb node exists (Tier 1).</p><ul>${choices.map(c => `<li>${why(c)}</li>`).join('')}</ul>`
    : '<h3>The parser’s own decisions</h3><p class="muted">None: nothing in this form needed precedence or associativity to parse.</p>';
  right.innerHTML = choicesHtml + (ambIds.length ? '<h3>Ambiguities in this form</h3>' + ambIds.map(id => {
    const rows = m.ambs.filter(a => a.amb_syntax_id === id);
    return `<p class="mono">Amb node (syntax ${id})</p><table><tr><th>tier</th><th>alternative</th><th>outcome</th><th>reason</th><th>probe</th></tr>${rows.map(a =>
      `<tr><td>${a.tier === 2 ? '2 (expansion)' : '3 (IFA)'}</td><td class="num">${a.alt_index + 1}</td><td>${badge(a.outcome)}</td><td>${esc(a.reason || '')}</td><td>${runLink(a.probe_run_id)}</td></tr>`).join('')}</table>`;
  }).join('') : '<h3>Ambiguities</h3><p class="muted">No Amb node in this form.</p>');
}

function runs(runId) {
  const m = DATA.meta;
  const v = view();
  v.innerHTML = `<h2>Analysis runs</h2>
    <p class="muted">Every IFA run of the evaluation, labelled by what asked for it. Each opens IFA’s own explorer.</p>
    <table><tr><th>#</th><th>purpose</th><th>outcome</th><th>FA passes</th><th>ms</th><th>module</th><th>explorer</th><th>IR</th></tr>
    ${m.runs.map(r => `<tr id="run-${r.id}"${r.id === runId ? ' style="background:var(--hl)"' : ''}><td>${r.id}</td><td class="mono">${esc(r.purpose)}</td>
      <td>${badge(r.outcome)}${r.liveness_computed === 0 ? ' <span class="muted" title="failed before liveness: everything recorded is shown">(all shown)</span>' : ''}</td>
      <td class="num">${r.passes}</td><td class="num">${r.ms == null ? '' : r.ms.toFixed(1)}</td><td>${esc(moduleName(r.module_id))}</td>
      <td>${r.has_page ? `<a href="ifa/run-${r.id}.html" target="_blank">open</a>` : '—'}</td>
      <td class="num">${r.codegen_bytes ? Math.round(r.codegen_bytes / 1024) + ' KB' : ''}</td></tr>`).join('')}</table>`;
  const row = document.getElementById('run-' + runId);
  if (row) row.scrollIntoView({ block: 'center' });
}

function analysisStage() {
  const m = DATA.meta;
  const p1 = m.steps.filter(s => s.phase === 1);
  view().innerHTML = `<h2>Contour-cloning decisions</h2>
    ${m.clones.length ? `<table><tr><th>function</th><th>strategy</th><th>outcome</th><th>call sites</th><th>groups</th><th>redirected</th><th>tuples / clones</th><th>from</th></tr>
    ${m.clones.map(c => `<tr><td class="mono">${esc(c.function)}</td><td>${esc(c.strategy)}</td><td>${badge(c.outcome)} ${esc(c.reason || '')}</td>
      <td class="num">${c.call_sites}</td><td class="num">${c.groups}</td><td class="num">${c.redirected}</td>
      <td class="mono">${esc(JSON.parse(c.keys || '[]').join(' '))} ${esc(JSON.parse(c.clone_names || '[]').join(', '))}</td><td>${runLink(c.probe_run_id)}</td></tr>`).join('')}</table>`
      : '<p class="muted">The analysis stage considered no function for cloning.</p>'}
    <h2>Analysis-stage rewrites</h2>
    ${p1.length ? `<table><tr><th>step</th><th>macro</th><th>outcome</th><th>at</th></tr>${p1.map(s =>
      `<tr><td>${stepLink(s.id)}</td><td class="mono">${esc(s.macro)}</td><td>${badge(s.outcome)}</td><td class="mono">${esc(moduleName(s.module_id))} ${s.line}:${s.col}</td></tr>`).join('')}</table>`
      : '<p class="muted">No analysis macro ran.</p>'}
    <h2>The program as analyzed</h2><div id="final" class="panel"><p class="muted">Loading…</p></div>`;
  load('stage-final').then(d => {
    const box = document.getElementById('final');
    if (!box) return;
    box.innerHTML = '';
    box.appendChild(d.tree ? renderTree(d.tree, { open: 2 }) : el('p', { class: 'muted' }, 'The evaluation stopped before the analysis stage.'));
  });
}

// `text` (one line of a `.lang`) escaped, with each identifier outside
// comments and quotes that `names` has wrapped and titled.
function markWorkbenchNames(text, names) {
  let out = '', i = 0, quote = '';
  while (i < text.length) {
    const c = text[i];
    if (quote) {
      let j = i;
      while (j < text.length) {
        if (text[j] === '\\' && j + 1 < text.length) { j += 2; continue; }
        if (text[j] === quote) { j++; break; }
        j++;
      }
      out += esc(text.slice(i, j));
      i = j;
      quote = '';
    } else if (c === '#') {
      out += esc(text.slice(i));
      break;
    } else if (c === '"' || c === "'") {
      quote = c;
      out += esc(c);
      i++;
    } else if (/[A-Za-z_]/.test(c) && (i === 0 || !/[A-Za-z0-9_$]/.test(text[i - 1]))) {
      const w = /^[A-Za-z_][A-Za-z0-9_]*/.exec(text.slice(i))[0];
      const r = names.get(w);
      out += r ? `<span class="wbname" title="${esc(describeName(r))}">${esc(w)}</span>` : esc(w);
      i += w.length;
    } else {
      out += esc(c);
      i++;
    }
  }
  return out;
}

async function interfaceView(ifaceId) {
  const m = DATA.meta;
  const all = m.interfaces || [];
  const v = view();
  if (!all.length) {
    v.innerHTML = '<p class="muted">No program module started, so no interface was recorded.</p>';
    return;
  }
  if (ifaceId == null || !all.find(i => i.id === ifaceId)) {
    const entry = m.modules.find(x => x.id === 0);
    ifaceId = entry && entry.interface_id != null ? entry.interface_id : all[0].id;
  }
  const cur = all.find(i => i.id === ifaceId);
  const users = m.modules.filter(x => x.interface_id === ifaceId);
  const data = await load('interface-' + ifaceId);
  const langName = cur.language || 'the workbench';
  v.innerHTML = '';
  const bar = el('div', { class: 'toolbar' });
  if (all.length > 1) {
    const sel = el('select');
    all.forEach(i => sel.appendChild(el('option', { value: i.id },
      `${esc(i.language || 'the workbench')} (${m.modules.filter(x => x.interface_id === i.id).map(x => esc(base(x.path))).join(', ')})`)));
    sel.value = ifaceId;
    sel.addEventListener('change', () => { location.hash = '#interface/' + sel.value; });
    bar.append('Interface ', sel);
  }
  const filter = el('input', { type: 'search', placeholder: 'Filter names', 'aria-label': 'Filter names' });
  bar.append(filter);
  v.appendChild(bar);
  const allowed = JSON.parse(cur.allowed_decls || '[]');
  const head = el('div');
  head.innerHTML = `
    <h2>What programs in ${esc(langName)} see</h2>
    <table class="kv">
      <tr><td>names</td><td>${cur.explicit_names
        ? `an explicit interface (<span class="mono">provide</span>): ${cur.visible} names, plus the program’s own; ${cur.hidden} hidden`
        : `no explicit interface: every name of the language and the workbench${cur.hidden ? `, except ${cur.hidden} withheld` : ''}`}</td></tr>
      <tr><td>declarations</td><td>${cur.explicit_decls
        ? (allowed.length ? allowed.map(d => `<span class="mono">${esc(d)}</span>`).join(', ') : 'none')
          + ' <span class="muted">(<span class="mono">allow declarations</span>)</span>'
        : 'every declaration'}</td></tr>
      <tr><td>modules</td><td>${users.map(x => `<a href="#source/${x.id}">${esc(base(x.path))}</a>`).join(', ')}</td></tr></table>`;
  v.appendChild(head);
  const shown = el('div');
  v.appendChild(shown);
  const row = (r, hidden) => `<tr><td class="mono">${esc(hidden ? r.name : r.visible)}</td>
    <td>${esc(r.kind)}${!hidden && r.name !== r.visible ? ' <span class="mono">' + esc(r.name) + '</span>' : ''}${r.canonical ? ' → <span class="mono">' + esc(r.canonical) + '</span>' : ''}</td>
    <td>${esc(phaseText(r.phase))}</td><td>${originHtml(r.origin)}</td></tr>`;
  const header = first => `<tr><th>${first}</th><th>what it is</th><th>phase</th><th>from</th></tr>`;
  const render = () => {
    const q = filter.value.trim().toLowerCase();
    const hit = r => !q || [r.name, r.visible, r.canonical, r.kind].some(x => x && x.toLowerCase().includes(q));
    const vis = data.names.filter(r => r.visible != null && hit(r));
    const hid = data.names.filter(r => r.visible == null && hit(r));
    const open = shown.querySelector('details');
    const wasOpen = open ? open.open : !!q;
    shown.innerHTML = `
      <h2>Visible names <span class="muted">(${vis.length})</span></h2>
      ${vis.length ? `<table>${header('program writes')}${vis.map(r => row(r, false)).join('')}</table>` : '<p class="muted">None match.</p>'}
      <details${wasOpen || q ? ' open' : ''}><summary><b>Hidden from programs</b> <span class="muted">(${hid.length}): defined by the language or the workbench;
        the language’s own code still uses them</span></summary>
      ${hid.length ? `<table>${header('name')}${hid.map(r => row(r, true)).join('')}</table>` : '<p class="muted">None.</p>'}</details>`;
  };
  filter.addEventListener('input', render);
  render();
}

// ---- routing ---------------------------------------------------------------
async function route() {
  const [tab, a, b] = (location.hash.replace(/^#/, '') || 'overview').split('/');
  const num = x => (x === undefined || x === '' ? null : +x);
  document.querySelectorAll('#tabs a').forEach(x => x.classList.toggle('active', x.dataset.tab === tab));
  try {
    if (tab === 'source') await source(num(a));
    else if (tab === 'steps') await steps(num(a));
    else if (tab === 'parse') await parse(num(a), num(b));
    else if (tab === 'runs') runs(num(a));
    else if (tab === 'analysis_stage') analysisStage();
    else if (tab === 'interface') await interfaceView(num(a));
    else overview();
  } catch (e) {
    view().innerHTML = `<p class="bad">${esc(e.message)}</p>`;
  }
}

load('meta').then(() => {
  const entry = DATA.meta.modules.find(x => x.id === 0);
  document.getElementById('program').textContent = entry && entry.path ? entry.path : '<input>';
  window.addEventListener('hashchange', route);
  route();
}).catch(e => { view().innerHTML = `<p class="bad">${esc(e.message)}</p>`; });
