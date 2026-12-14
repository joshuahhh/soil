import { S } from './config.js';
import { view, canvas } from './engine.js';
import { saveView, miniature, mipmaps, clay, debugLod, mode, inTube, viewName, ortho, hug } from './view.js';
import { alignRefresh, photoShown, overlayBlend } from './photo.js';
import { tubeRect, tunnelClosing } from './tube.js';
import { path, debugSmooth } from './path.js';
import { pickDebug } from './map.js';
import { stl } from './stl.js';
import { poisOn } from './poi.js';

export { logScale, percent, bindRange, bindCheck, gate, updateSpeed, updateHint, toast,
  refreshRoll, initHud, keysOpen, showKeys, toggleKeys, showCut, toggleCutPanel };

// --- panel controls ---------------------------------------------------------
// a panel's refresh puts values set elsewhere (a restore, __demo, the
// solver) back into its controls

// off: the bottom notch is 0 and the scale starts one notch up. dp rounds
// what the slider sets, so what is saved and shown is round
const logScale = (min, max, { steps = 1, off = false, dp = null } = {}) => {
  const k = Math.log(max / min);
  const round = dp === null ? (x) => x : (x) => Math.round(x * 10 ** dp) / 10 ** dp;
  return {
    from: (v) => off && v <= 0 ? 0 : round(min * Math.exp(k * v / steps)),
    to: (x) => off && x <= 0 ? 0 : steps * Math.log(Math.max(min, Math.min(max, x)) / min) / k,
  };
};
// a fraction on a 0..100 track
const percent = { from: (v) => v / 100, to: (x) => Math.round(x * 100) };
const linear = { from: (v) => v, to: (x) => x };

// fmt writes the readout, #<id>amount unless amount names another.
// returns the refresh
const bindRange = (id, obj, key, { scale = linear, fmt, amount = id + 'amount', on = 'input',
  get = () => obj[key], set = (v) => { obj[key] = v; }, apply }) => {
  const el = document.getElementById(id), out = fmt && document.getElementById(amount);
  el.addEventListener(on, () => { set(scale.from(+el.value)); apply(); });
  return () => {
    el.value = scale.to(get());
    if (out) out.textContent = fmt(get());
  };
};
const bindCheck = (id, obj, key, apply) => {
  const el = document.getElementById(id);
  el.addEventListener('change', () => { obj[key] = el.checked; apply(); });
  return () => { el.checked = obj[key]; };
};

// dimmed and locked, value kept
const gate = (on, ...els) => {
  for (const el of els) {
    el.classList.toggle('off', !on);
    for (const input of el.tagName === 'INPUT' ? [el] : el.querySelectorAll('input'))
      input.disabled = !on;
  }
};

// --- the hud ---------------------------------------------------------------
const HINTS = {
  persp: '',
  ortho: 'orthographic',
  follow: 'following the path',
  tube: 'in the tube',
  body: 'on the body',
  tunnel: '', // its panel says so
};
// R/F move the hug height, so the frame loop calls this while hugging
const updateSpeed = () => {
  document.getElementById('speed').textContent =
    `speed ${S.gain >= 1 ? S.gain : '1/' + (1/S.gain)}`;
  const h = hug ? view.getFollowHeight() : NaN;
  const height = Number.isFinite(h) ? ` at ${h < 10 ? h.toFixed(1) : Math.round(h)} m` : '';
  document.getElementById('hug').textContent =
    hug && inTube() ? `hugging the wall${height}`
      : hug && !ortho ? `hugging terrain${height}` : '';
};
const updateHint = () => {
  document.getElementById('hint').textContent = [
    HINTS[viewName()],
    mipmaps ? '' : 'mipmaps off',
    miniature ? 'miniature' : '',
    clay ? 'clay' : '',
    !inTube() && tubeRect && !stl.on ? 'rect drawn (T rolls it into a tube, B wraps it on a body, 3 saves it as an stl)' : '',
  ].filter(Boolean).join(' · ');
  updateSpeed();
  refreshKeys();
  // alignment is perspective-only, so every mode switch re-decides its panel
  alignRefresh();
};

let toastTimer = 0;
const toast = (msg, ms = 2600) => {
  const el = document.getElementById('toast');
  el.textContent = msg;
  el.classList.add('on');
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => el.classList.remove('on'), ms);
};

// read from the camera, since the solver and the tube's bank set roll too.
// in the tube, banking is normal and not shown
const rollAmountEl = document.getElementById('rollamount');
let shownRoll = null;
const refreshRoll = () => {
  const roll = view.ready() ? (view.getPose().roll || 0) : 0;
  const on = !inTube() && mode !== 'tunnel' && Math.abs(roll) > 0.05;
  const shown = on ? Math.round(roll * 10) / 10 : null;
  if (shown === shownRoll) return;
  shownRoll = shown;
  document.body.classList.toggle('rolled', on);
  if (on) rollAmountEl.textContent = `${shown > 0 ? '+' : ''}${shown.toFixed(1)}° from level`;
};
document.getElementById('hint').textContent = HINTS.persp;
document.getElementById('speed').textContent = 'speed 1';
const initPanels = () => {
  for (const panel of document.querySelectorAll('.panel')) {
    const head = panel.querySelector('.head');
    const btn = document.createElement('button');
    btn.className = 'minbtn';
    btn.textContent = '–';
    head.insertBefore(btn, head.querySelector('button'));
    head.title = 'minimize';
    head.addEventListener('click', (e) => {
      const b = e.target.closest('button');
      if (b && b !== btn) return; // ✕ and friends do their own thing
      const min = panel.classList.toggle('min');
      btn.textContent = min ? '+' : '–';
      head.title = min ? 'expand' : 'minimize';
      canvas.focus();
    });
  }
};
const initRoll = () => {
  document.getElementById('rolllevel').addEventListener('click', () => {
    view.setRoll(0);
    refreshRoll();
    saveView();
    canvas.focus();
  });
};

// --- the key table (?) ----------------------------------------------------
// only what works now, each key in one row with one label, lit while its
// toggle is on. what needs a rect or a track sits nested under it; only the
// movement column follows the mode
// a kind of thing a paste or a drop takes
const T = (t) => `<span class="thing">${t}</span>`;
const K = (t, on = false) => t.split(' ').map((k) =>
  `<kbd${on ? ' class="on"' : ''}>${k}</kbd>`).join(' ');
const movementKeys = () => {
  const mode = viewName();
  const G = (what) => [K('G', hug), what];
  if (mode === 'tunnel') return ['flying the tunnel', [
    [K('W A S D'), 'move'], [K('R F'), 'up / down'],
    [K('space') + ' held', 'W S R F aligned with view, not world'],
    [K('← ↑ ↓ →') + ' drag', 'look around'], [K('Z X') + ' wheel', 'zoom (fov)'],
    [K('- ='), 'speed'], [K('shift') + ' held', 'slow'], G('hug the terrain')]];
  if (mode === 'ortho') return ['moving', [
    [K('W A S D') + ' drag', 'pan'], [K('← ↑ ↓ →'), 'orbit around the center'],
    [K('Z X R F') + ' wheel', 'zoom'], [K('- ='), 'speed'], [K('shift') + ' held', 'slow'],
    [K('0'), 'reset view'], ['double-click', 'zoom in on the point']]];
  if (mode === 'tube' || mode === 'body') return [mode === 'tube' ? 'flying the tube' : 'flying around the body', [
    [K('W S'), 'thrust'], [K('A D'), 'strafe'], [K('R F'), 'up / down'],
    [K('← ↑ ↓ →') + ' drag', 'pitch + yaw'], [K('Q E'), 'roll'], [K('Z X') + ' wheel', 'zoom'],
    [K('- ='), 'speed'], [K('shift') + ' held', 'slow'],
    ...(mode === 'tube' ? [G('hug the wall')] : []), [K('0'), 'reset view']]];
  if (mode === 'follow') return ['following the path', [
    [K('W S'), 'run along the path'], [K('← ↑ ↓ →'), 'swing the view around the path'],
    [K('R F'), ortho ? 'zoom' : 'standoff'], [K('Z X'), 'zoom'], [K('shift') + ' held', 'slow']]];
  return ['flying', [
    [K('W A S D'), 'move'], [K('R F'), 'up / down'],
    [K('space') + ' held', 'W S R F aligned with view, not world'],
    [K('← ↑ ↓ →') + ' drag', 'look around'], [K('Z X') + ' wheel', 'zoom (fov)'],
    [K('- ='), 'speed'], [K('shift') + ' held', 'slow'], G('hug the terrain'), [K('0'), 'reset view'],
    ['double-click', 'fly toward the point']]];
};
const keysFor = () => {
  const mode = viewName();
  const panel = (c) => document.body.classList.contains(c);
  const modes = [];
  if (mode === 'persp' || mode === 'ortho' || mode === 'follow') modes.push([K('O', ortho), 'orthographic']);
  // with a rect drawn, T is the rect's (below)
  if (mode === 'tunnel' || ((mode === 'persp' || mode === 'ortho') && !tubeRect)) modes.push([K('T', mode === 'tunnel' && !tunnelClosing), 'tunnel']);
  if ((mode === 'tunnel' && !tunnelClosing) || mode === 'follow') modes.push([K('esc'), 'back to flying']);
  const viewRows = [
    [K('N', miniature), 'miniature (tilt-shift)'],
    [K('U', clay), 'clay: one colour, lit'],
    [K('J', poisOn), 'wikipedia places'],
    ...(ortho ? [] : [[K('H', cutShown), 'near cut']]),
    [K('Y', panel('skypanel')), 'sky: time of day, haze, shadows'],
    [K('I', panel('glamourpanel')), 'glamour: refine a still frame'],
    [[K('C', pickDebug), K('L', debugLod), K('M', !mipmaps)].join(' '), 'debug: pick · lod · no mipmaps']];
  const mapRows = [['click', 'teleport there'], [K('shift') + ' drag', 'draw a rect']];
  if (tubeRect) {
    if (mode !== 'tunnel') mapRows.push([K('T', mode === 'tube'), 'roll into a tube', 'sub']);
    if (mode !== 'tunnel' && mode !== 'follow') mapRows.push([K('B', mode === 'body'), 'wrap onto a body', 'sub']);
    mapRows.push([K('esc'), 'clear the rect', 'sub']);
  }
  mapRows.push([K('3', stl.on), 'stl export']);
  const right = [];
  if (modes.length) right.push(['modes', modes]);
  right.push(['view', viewRows], ['map', mapRows]);
  if (path) {
    const rows = [];
    if (mode === 'persp' || mode === 'ortho' || mode === 'follow') rows.push([K('V', mode === 'follow'), 'follow the path']);
    rows.push([K('K', debugSmooth), 'debug: the smoothed track']);
    right.push(['path', rows]);
  }
  right.push(['session', [[K('⌘C'), `copy a ${T('session .json')}`],
    [K('⌘V'), `restore a ${T('session .json')} or move to a ${T('street view link')}`],
    [K('⌘S'), `save a ${T('session .json')}`],
    ['drop a file', `load an ${T('image')}, ${T('.gpx')}, ${T('.obj')}, or ${T('session .json')}`]]]);
  if (version) right.push(['version', versionRows(version)]);
  const left = [movementKeys()];
  if (photoShown) {
    const rows = [[K('P', +overlayBlend.value > 0), 'photo'], [K('shift') + ' drag', 'move the photo'],
      [K('shift') + ' wheel', 'size the photo about the pointer']];
    if (mode === 'persp') rows.push(['drag', 'either end of a pair, to adjust it'], [K('esc'), 'cancel adding a pair']);
    left.push(['photo', rows]);
  }
  return [left, right];
};
// version.json: written by ci for pages, served live by serve.py in dev.
// refetched on each open so edits show up; absent elsewhere, so no section
let version = null;
const esc = (t) => t.replace(/[&<>"]/g, (c) => `&#${c.charCodeAt(0)};`);
const versionRows = ({ commit, repo, dirty }) => {
  const short = esc(commit.slice(0, 7));
  const hash = repo ? `<a href="https://github.com/${esc(repo)}/commit/${esc(commit)}" target="_blank">${short}</a>` : short;
  return [[`<code>${hash}</code>${dirty ? ' · uncommitted changes' : ''}`]];
};
const fetchVersion = () => fetch('version.json', { cache: 'no-store' })
  .then((r) => r.ok ? r.json() : null)
  .then((v) => { version = v; refreshKeys(); }, () => {});
let keysOpen = false, keysHtml = '';
const renderKeys = () => {
  // a column is one table, so its descriptions line up across sections
  const html = keysFor().map((col) => `<table>${col.map(([title, rows]) =>
    `<tr><th colspan="2">${title}</th></tr>${rows.map(([k, what, cls]) =>
      `<tr${cls ? ` class="${cls}"` : ''}>${what === undefined ? `<td colspan="2">${k}</td>`
        : `<td>${k}</td><td>${what}</td>`}</tr>`).join('')}`).join('')}</table>`).join('');
  if (html === keysHtml) return;
  keysHtml = html;
  document.getElementById('keys').innerHTML = html;
};
const refreshKeys = () => { if (keysOpen) renderKeys(); };
const showKeys = (on) => {
  keysOpen = on;
  if (on) { renderKeys(); fetchVersion(); }
  document.body.classList.toggle('keys', on);
};
const toggleKeys = () => {
  showKeys(!keysOpen);
  canvas.focus();
};
const initKeyTable = () => {
  document.getElementById('keysbtn').addEventListener('click', toggleKeys);
  // not every toggle goes through updateHint; these come after the handlers
  addEventListener('keyup', refreshKeys);
  addEventListener('click', refreshKeys);
};

// --- near cut (H) ---------------------------------------------------------
// a window is a metre or two away, a courtyard wall fifty: both on one track
const CUT = logScale(0.5, 2000, { steps: 1000, off: true });
let cutShown = false;
let refreshCut = () => {}; // bound in initNearCut
const showCut = () => {
  refreshCut();
  cutShown = true;
  document.body.classList.add('cut');
};
const hideCut = () => {
  cutShown = false;
  document.body.classList.remove('cut');
};
// H hides the panel but keeps the cut; ✕ turns it off
const toggleCutPanel = () => cutShown ? hideCut() : showCut();
const initNearCut = () => {
  refreshCut = bindRange('cutdist', null, null, { scale: CUT, amount: 'cutamount',
    get: () => view.getNearCut(), set: (m) => view.setNearCut(m), apply: showCut,
    fmt: (m) => m <= 0 ? 'off' : m < 10 ? m.toFixed(1) + ' m' : Math.round(m) + ' m' });
  document.getElementById('cutdist').addEventListener('change', saveView);
  document.getElementById('cutoff').addEventListener('click', () => {
    view.setNearCut(0);
    hideCut();
    saveView();
    canvas.focus();
  });
};

const initHud = () => {
  initPanels();
  initKeyTable();
  initNearCut();
  initRoll();
};
