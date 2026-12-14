import { TEST, S, loadStore, saveStore } from './config.js';
import { D2R, planetR, vsub, vmul, vadd, vdot, vcross, vnorm, geoUpV, geoNorthV, smoothSpine,
  makeSpine, spineAt, rawAt, spineLatLon, spineHeading, nearestS } from './math.js';
import { dbOpen, idbGet, idbPutChecked, idbDel, takeInbox } from './tiles.js';
import { view, canvas, posed } from './engine.js';
import { keys, mode, ortho, holdPose, defineMode, setMode } from './view.js';
import { updateHint, percent, bindRange, bindCheck } from './hud.js';
import { map } from './map.js';

export { path, parseGpx, pushPath, savePath, setPath, loadGpxFile, spine, buildSpine, debugSmooth,
  setDebugSmooth, setFollow, toggleFollow, followStep, flyPending, flyToPathAt, initPath };

// --- dropped track (gpx) --------------------------------------------------
let path = null;   // { name, segs: [[{lat, lon, ele}, ...], ...], pts, km }
const pathStyle = { color: '#ff7f0e', opacity: 0.9, width: 3, drape: true };
const pathEls = {};
for (const k of ['name', 'color', 'opacity', 'width', 'drape',
  'close', 'fit', 'go', 'follow'])
  pathEls[k] = document.getElementById('path' + k);

// plain type selectors match despite gpx's default namespace
const parseGpx = (text) => {
  const doc = new DOMParser().parseFromString(text, 'application/xml');
  if (doc.querySelector('parsererror')) return null;
  const readPts = (nodes) => [...nodes].map((pt) => {
    const ele = pt.querySelector('ele');
    // not +getAttribute: +null is 0, which lands a malformed point at 0,0
    const num = (a) => (pt.hasAttribute(a) ? parseFloat(pt.getAttribute(a)) : NaN);
    return {
      lat: num('lat'), lon: num('lon'),
      ele: ele ? parseFloat(ele.textContent) : NaN,
    };
  }).filter((p) => Number.isFinite(p.lat) && Number.isFinite(p.lon));
  const segs = [];
  for (const seg of doc.querySelectorAll('trkseg')) {
    const pts = readPts(seg.querySelectorAll('trkpt'));
    if (pts.length) segs.push(pts);
  }
  for (const rte of doc.querySelectorAll('rte')) {
    const pts = readPts(rte.querySelectorAll('rtept'));
    if (pts.length) segs.push(pts);
  }
  if (!segs.length) return null;
  const nameEl = doc.querySelector('trk > name') || doc.querySelector('metadata > name')
    || doc.querySelector('rte > name');
  return { name: (nameEl && nameEl.textContent.trim()) || '', segs };
};

const pathLengthKm = (segs) => {
  let m = 0;
  for (const seg of segs) {
    for (let i = 1; i < seg.length; i++) {
      const a = seg[i - 1], b = seg[i];
      const dlat = (b.lat - a.lat) * Math.PI / 180;
      const dlon = (b.lon - a.lon) * Math.PI / 180 * Math.cos((a.lat + b.lat) / 2 * Math.PI / 180);
      m += Math.hypot(dlat, dlon) * 6371010;
    }
  }
  return m / 1000;
};

const pathFC = () => {
  if (!path) return { type: 'FeatureCollection', features: [] };
  const feats = path.segs.map((seg) => ({ type: 'Feature', properties: {},
    geometry: { type: 'LineString', coordinates: seg.map((p) => [p.lon, p.lat]) } }));
  const first = path.segs[0][0];
  const lastSeg = path.segs[path.segs.length - 1];
  const last = lastSeg[lastSeg.length - 1];
  for (const [end, p] of [['start', first], ['end', last]])
    feats.push({ type: 'Feature', properties: { end },
      geometry: { type: 'Point', coordinates: [p.lon, p.lat] } });
  return { type: 'FeatureCollection', features: feats };
};
const setPathData = () => {
  const src = map.getSource('gpx');
  if (src) src.setData(pathFC());
  const dbg = map.getSource('gpx-smooth');
  if (dbg) dbg.setData({ type: 'FeatureCollection', features: [] });
};
const applyPathStyle = () => {
  const rgb = parseInt(pathStyle.color.slice(1), 16);
  cursorEl.style.borderColor = pathStyle.color;
  chartEl.style.color = pathStyle.color;
  if (view.ready())
    view.setPathStyle(rgb, pathStyle.opacity, pathStyle.width, pathStyle.drape);
  if (map.getLayer('gpx-line')) {
    map.setPaintProperty('gpx-line', 'line-color', pathStyle.color);
    map.setPaintProperty('gpx-line', 'line-width', pathStyle.width);
    map.setPaintProperty('gpx-line', 'line-opacity', pathStyle.opacity);
    map.setPaintProperty('gpx-ends', 'circle-color',
      ['case', ['==', ['get', 'end'], 'start'], '#fff', pathStyle.color]);
    map.setPaintProperty('gpx-ends', 'circle-stroke-color', pathStyle.color);
    map.setPaintProperty('gpx-ends', 'circle-opacity', pathStyle.opacity);
    map.setPaintProperty('gpx-ends', 'circle-stroke-opacity', pathStyle.opacity);
  }
};
// engine format: flat [lat, lon, ele] triples, a nan triple between polylines
const pushPath = () => {
  if (!view.ready()) return;
  if (!path) { view.clearPath(); return; }
  const flat = new Float64Array(path.pts * 3 + (path.segs.length - 1) * 3);
  let i = 0;
  path.segs.forEach((seg, si) => {
    if (si) { flat[i++] = NaN; flat[i++] = NaN; flat[i++] = NaN; }
    for (const p of seg) { flat[i++] = p.lat; flat[i++] = p.lon; flat[i++] = p.ele; }
  });
  view.setPath(flat);
  applyPathStyle();
};

const cursorEl = document.createElement('div');
cursorEl.style.cssText = 'width:13px;height:13px;border-radius:50%;background:#fff;'
  + 'border:3px solid #ff7f0e;box-sizing:border-box;pointer-events:none;'
  + 'box-shadow:0 0 0 1px rgba(0,0,0,.45);';
const cursorMarker = new maplibregl.Marker({ element: cursorEl });
let cursorOn = false;
const setCursor = (ll) => {
  if (!ll) {
    if (cursorOn) { cursorMarker.remove(); cursorOn = false; }
    if (view.ready()) view.clearPathCursor();
    return;
  }
  cursorMarker.setLngLat([ll.lon, ll.lat]);
  if (!cursorOn) { cursorMarker.addTo(map); cursorOn = true; }
};

const savePath = () => saveStore('earth-path', {
  style: pathStyle, name: path ? path.name : null,
  // not the mode (a reload shouldn't land on rails), and not s: entering
  // follow re-derives it from the camera
  follow: { az: fol.az, el: fol.el, dist: fol.dist },
});
const pathBounds = () => {
  if (!path) return null;
  const b = new maplibregl.LngLatBounds();
  for (const seg of path.segs) for (const p of seg) b.extend([p.lon, p.lat]);
  return b;
};
const fitPath = () => {
  const b = pathBounds();
  if (!b) return;
  S.following = false; // the map is showing the track now, not the camera
  map.fitBounds(b, { padding: 40, animate: false, maxZoom: 16 });
};
// asked for before the engine has restored the saved pose (inbox.html's track,
// taken on load), which would undo it: the engine flies once it has
let flyPending = null; // the call's options
// the view follow mode opens on at s metres along, riding it or not
const flyToPathAt = (s, { follow = false } = {}) => {
  if (!path || !spine) return;
  if (!posed) { console.log('path: flying to the track once the view is posed'); flyPending = { s, follow }; return; }
  flyPending = null;
  fol.s = s;
  fol.heading = fol.alt = null;
  // already on the rails, the next frame poses it; refused (the tube), it flies free
  if (follow || mode === 'follow') setFollow(true, { s });
  if (mode === 'follow') { S.following = true; canvas.focus(); return; }
  const t = followTarget(s);
  holdPose(() => {
    if (!spine) return null;
    const t = followTarget(s);
    return t.alt === null ? null : followPose(t.aim, t.heading || 0, t.alt);
  }, { ...t.aim, heading: t.heading || 0 });
};
const flyToPathStart = (opts) => flyToPathAt(0, opts);

let styleControls = []; // bound in initPath
const refreshPathPanel = () => {
  document.body.classList.toggle('path', !!path);
  pathEls.color.value = pathStyle.color;
  chartEl.style.color = pathStyle.color;
  for (const refresh of styleControls) refresh();
  pathEls.drape.disabled = !!path && !path.hasEle;
  pathEls.drape.parentElement.title = pathEls.drape.disabled
    ? 'this file records no elevations, so the track has to be laid on the mesh'
    : 'lay the track on the mesh instead of at the elevations the file records';
  pathEls.follow.classList.toggle('primary', mode === 'follow');
  if (!path) return;
  pathEls.name.textContent = path.name || 'path';
  pathEls.name.title = path.name || '';
};

// fresh: just dropped, so re-pick the drape default; a restore keeps the saved one
const setPath = (parsed, fresh) => {
  path = parsed;
  if (path) {
    path.pts = path.segs.reduce((n, seg) => n + seg.length, 0);
    path.km = pathLengthKm(path.segs);
    // a few points missing <ele> is common and the drape fills them in
    const withEle = path.segs.reduce((n, seg) =>
      n + seg.filter((p) => Number.isFinite(p.ele)).length, 0);
    path.hasEle = withEle >= path.pts * 0.9;
    if (fresh || !path.hasEle) pathStyle.drape = !path.hasEle;
  }
  buildSpine();
  fol.s = 0;
  fol.heading = fol.alt = null;
  if (!spine) setFollow(false); // nothing left to ride
  setPathData(); // clears the debug line, so redraw it after
  if (debugSmooth && spine) setDebugSmooth(true);
  pushPath();
  buildProfile(); // after the push: the drape's heights are the new track's
  refreshPathPanel();
  savePath();
  updateHint(); // V comes and goes with the track
};
const clearPath = () => {
  setFollow(false);
  setPath(null);
  idbDel('gpx-file', 'app');
  canvas.focus();
};

const loadGpxFile = async (file) => {
  const parsed = parseGpx(await file.text());
  if (!parsed) { alert('could not read a track out of ' + file.name); return; }
  if (!parsed.name) parsed.name = file.name.replace(/\.gpx$/i, '');
  setPath(parsed, true);
  fitPath();
  flyToPathStart({ follow: true });
  const stored = await idbPutChecked('gpx-file', file);
  // a later drop may own the store by now
  if (path === parsed) { path.saved = stored; refreshPathPanel(); }
  canvas.focus(); // the drop shouldn't cost you the flight keys
};

// --- elevation profile ----------------------------------------------------
// over distance along the raw track (spine.cum), gaps between segments
// included, so it lines up with fol.s
const CHART_W = 220, CHART_H = 60, CHART_X0 = 30; // left of x0: the scale
const CLIMB_STEP = 5; // m: gps noise under this isn't counted as climbing
const chartEl = document.getElementById('pathchart');
const statsEl = document.getElementById('pathstats');
const svgEl = (tag, attrs) => {
  const el = document.createElementNS('http://www.w3.org/2000/svg', tag);
  for (const k in attrs) el.setAttribute(k, attrs[k]);
  return chartEl.appendChild(el);
};
const chart = {};
// ele: per raw point, gaps filled. known: how many were measured, not filled
let profile = null;

// the file's elevations, or with none the drape's, which land with the tiles.
// not a mix: gps and mesh heights disagree by metres, which would read as steps
const buildProfile = () => {
  profile = null;
  if (spine) {
    const n = spine.raw.length, cum = spine.cum, ele = new Float64Array(n);
    let known = 0;
    for (let i = 0; i < n; i++) {
      ele[i] = path.hasEle ? spine.raw[i].ele : view.ready() ? view.getPathGroundAlt(i) : NaN;
      if (Number.isFinite(ele[i])) known++;
    }
    if (known >= 2) {
      // fill gaps along the distance, holding the ends
      let prev = -1;
      for (let i = 0; i <= n; i++) {
        if (i < n && !Number.isFinite(ele[i])) continue;
        for (let j = prev + 1; j < i; j++)
          ele[j] = prev < 0 ? ele[i] : i === n ? ele[prev]
            : ele[prev] + (ele[i] - ele[prev]) * (cum[j] - cum[prev]) / (cum[i] - cum[prev] || 1);
        prev = i;
      }
      let lo = Infinity, hi = -Infinity, gain = 0, loss = 0, ref = ele[0];
      for (let i = 0; i < n; i++) {
        lo = Math.min(lo, ele[i]); hi = Math.max(hi, ele[i]);
        const d = ele[i] - ref;
        if (d >= CLIMB_STEP) { gain += d; ref = ele[i]; } else if (d <= -CLIMB_STEP) { loss -= d; ref = ele[i]; }
      }
      profile = { ele, known, lo, hi, gain, loss };
    }
  }
  drawProfile();
};

const eleAt = (s) => {
  const { idx } = rawAt(spine, s), i = Math.floor(idx), f = idx - i;
  const e = profile.ele;
  return e[i] + ((e[Math.min(i + 1, e.length - 1)] - e[i]) * f || 0);
};
const fmtKm = (m) => (m < 10000 ? (m / 1000).toFixed(2) : (m / 1000).toFixed(1)) + ' km';
const fmtM = (m) => Math.round(m).toLocaleString() + ' m';
// the point under the pointer, else where follow is, else the whole track
const statsText = () => {
  if (!profile) return '';
  const s = chart.hover.s ?? chart.at.s;
  if (s == null) return `${fmtKm(spine.rawLen)} · ↑ ${fmtM(profile.gain)} · ↓ ${fmtM(profile.loss)}`;
  const of = chart.hover.s == null ? ` of ${fmtKm(spine.rawLen)}` : '';
  return `${fmtKm(s)}${of} · ${fmtM(eleAt(s))}`;
};
const refreshStats = () => {
  const t = statsText();
  if (statsEl.textContent !== t) statsEl.textContent = t; // per frame while following
};

// a flat track still spans 20 m, or the noise fills the chart
const chartY = (e) => {
  const mid = (profile.lo + profile.hi) / 2, half = Math.max(10, (profile.hi - profile.lo) / 2);
  return 3 + (CHART_H - 6) * (1 - (e - (mid - half)) / (2 * half));
};
const chartX = (s) => CHART_X0 + (CHART_W - CHART_X0) * s / spine.rawLen;
const chartS = (x) => Math.min(1, Math.max(0, (x - CHART_X0) / (CHART_W - CHART_X0))) * spine.rawLen;

const drawProfile = () => {
  chartEl.toggleAttribute('hidden', !profile); // svg has no .hidden
  if (!profile) { refreshStats(); return; }
  // a mean per half pixel, or a sample where no point falls
  const B = 2 * (CHART_W - CHART_X0), sum = new Float64Array(B + 1), cnt = new Uint32Array(B + 1);
  for (let i = 0; i < profile.ele.length; i++) {
    const b = Math.round(spine.cum[i] / spine.rawLen * B);
    sum[b] += profile.ele[i]; cnt[b]++;
  }
  const pts = [];
  for (let b = 0; b <= B; b++) {
    const s = b / B * spine.rawLen;
    pts.push(`${chartX(s).toFixed(1)},${chartY(cnt[b] ? sum[b] / cnt[b] : eleAt(s)).toFixed(1)}`);
  }
  const line = 'M' + pts.join('L');
  chart.area.setAttribute('d', `${line}L${CHART_W},${CHART_H}L${CHART_X0},${CHART_H}Z`);
  chart.line.setAttribute('d', line);
  chart.hi.textContent = Math.round(profile.hi);
  chart.lo.textContent = Math.round(profile.lo);
  chart.hi.setAttribute('y', chartY(profile.hi) + 4);
  chart.lo.setAttribute('y', chartY(profile.lo));
  for (const k of ['at', 'hover']) markProfile(k, chart[k].s);
};

// at: where follow is; hover: under the pointer. null hides it
const markProfile = (k, s) => {
  const m = chart[k];
  m.s = s;
  const on = s != null && !!profile;
  m.g.style.display = on ? '' : 'none';
  refreshStats();
  if (!on) return;
  const x = chartX(s);
  m.g.setAttribute('transform', `translate(${x.toFixed(1)},0)`);
  m.dot.setAttribute('cy', chartY(eleAt(s)).toFixed(1));
};

const initProfile = () => {
  chartEl.setAttribute('viewBox', `0 0 ${CHART_W} ${CHART_H}`);
  chart.area = svgEl('path', { class: 'area' });
  chart.line = svgEl('path', { class: 'line' });
  chart.hi = svgEl('text', { x: CHART_X0 - 4, class: 'scale' });
  chart.lo = svgEl('text', { x: CHART_X0 - 4, class: 'scale' });
  for (const k of ['at', 'hover']) {
    const g = svgEl('g', { class: k });
    g.appendChild(document.createElementNS(g.namespaceURI, 'line'));
    g.firstChild.setAttribute('y2', CHART_H);
    const dot = document.createElementNS(g.namespaceURI, 'circle');
    dot.setAttribute('r', 3.5);
    g.appendChild(dot);
    chart[k] = { g, dot, s: null };
    markProfile(k, null);
  }

  const sAt = (e) => {
    const r = chartEl.getBoundingClientRect();
    return chartS((e.clientX - r.left) / r.width * CHART_W);
  };
  let scrubbing = false;
  const hover = (s) => {
    markProfile('hover', s);
    // following, the cursor is follow's
    if (mode === 'follow') return;
    if (s == null) { setCursor(null); return; }
    const ll = rawAt(spine, s);
    setCursor(ll);
    view.setPathCursorIndex(ll.idx);
  };
  chartEl.addEventListener('pointermove', (e) => {
    if (!profile) return;
    const s = sAt(e);
    hover(s);
    if (scrubbing && mode === 'follow') fol.s = s;
  });
  chartEl.addEventListener('pointerleave', () => { if (profile) hover(null); });
  // following, a press jumps the ride there and a drag scrubs it; otherwise a
  // click flies there
  chartEl.addEventListener('pointerdown', (e) => {
    if (!profile || e.button !== 0) return;
    chartEl.setPointerCapture(e.pointerId);
    if (mode === 'follow') {
      scrubbing = true;
      fol.s = sAt(e);
      fol.heading = fol.alt = null;
    }
  });
  chartEl.addEventListener('pointerup', (e) => {
    if (!profile) return;
    if (!scrubbing && e.button === 0) flyToPathAt(sAt(e));
    scrubbing = false;
    canvas.focus();
  });
  // the drape's heights keep landing as the tiles under the track do
  setInterval(() => {
    if (!path || path.hasEle || !spine || !view.ready()) return;
    let known = 0;
    for (let i = 0; i < spine.raw.length; i++)
      if (Number.isFinite(view.getPathGroundAlt(i))) known++;
    if (known !== (profile ? profile.known : 0)) buildProfile();
  }, 1000);
};


// --- following the path ---------------------------------------------------
// smoothing windows are fractions of the view span, not distances: a fixed
// window is only right at one zoom. at the default standoff ≈ 20 m aim, 60 m
// heading, 150 m chord. keep the aim light: heavier smoothing cuts switchback
// corners and leaves the marker off-centre through every bend
const AIM_SMOOTH_FRAC = 0.1;
const HEAD_SMOOTH_FRAC = 0.3;
const CHORD_FRAC = 0.6;
const SMOOTH_MIN = 8, SMOOTH_MAX = 4000; // m, either end of the scaling
const FOLLOW_TURN_TAU = 500; // ms: ease on the heading
const FOLLOW_ALT_TAU = 700;  // ms: on the altitude, which steps as drape measurements land
let spine = null;
// az: target-to-camera bearing relative to the track's heading (0 = chase).
// heading/alt: the eased values, null until the first frame seeds them
const fol = { s: 0, az: 0, el: 22, dist: 250, heading: null, alt: null };

// the window moves every frame with the zoom; quantizing costs a sub-metre aim step
const SMOOTH_STALE = 0.08; // refilter once the window has moved this much
const smoothCache = new Map(); // 'aim' | 'head' -> { win, xs, ys }
const smoothed = (key, win) => {
  const c = smoothCache.get(key);
  if (c && Math.abs(win - c.win) < SMOOTH_STALE * c.win) return c;
  const built = smoothSpine(spine, win);
  smoothCache.set(key, built);
  // the debug line is this copy, never a second filtering of it
  if (key === 'aim' && debugSmooth) drawSmoothLayer(built);
  return built;
};

const buildSpine = () => {
  spine = makeSpine(path);
  smoothCache.clear();
};

// metres of ground the view spans at the target: the scale for windows and speed
const followSpan = () => {
  if (ortho) {
    const e = view.getOrthoExtent();
    if (e > 0) return 2 * e;
  }
  const fov = view.ready() ? view.getPose().fov : 45;
  return Math.max(20, 2 * fol.dist * Math.tan(fov * D2R / 2));
};
const winFor = (frac, span) =>
  Math.min(SMOOTH_MAX, Math.max(SMOOTH_MIN, frac * span));
// drape-measured altitudes win outright over the file's: averaging the two
// parks the target inside the hillside. with neither, whatever mesh is drawn
// under the point, however coarse
const spineAlt = (s) => {
  const at = (j) => Math.round(rawAt(spine, s + j * 25).idx);
  let sum = 0, n = 0;
  for (let j = -3; j <= 3; j++) {
    const a = view.getPathGroundAlt(at(j));
    if (Number.isFinite(a)) { sum += a; n++; }
  }
  if (n) return sum / n;
  for (let j = -3; j <= 3; j++) {
    const e = spine.raw[at(j)].ele;
    if (Number.isFinite(e)) { sum += e; n++; }
  }
  if (n) return sum / n;
  const p = rawAt(spine, s);
  const g = view.groundAlt(p.lat, p.lon);
  return Number.isFinite(g) ? g : null;
};
// where the follow camera aims at s, before any easing: the point on the
// smoothed track, the heading there (null where it has none) and the altitude
const followTarget = (s, span = followSpan()) => {
  // the spine runs a hair shorter than the raw track, so s is scaled across
  const sSpine = s * (spine.len / Math.max(1, spine.rawLen));
  const aimSm = smoothed('aim', winFor(AIM_SMOOTH_FRAC, span));
  const headSm = smoothed('head', winFor(HEAD_SMOOTH_FRAC, span));
  return {
    aim: spineLatLon(spine, spineAt(spine, sSpine, aimSm)),
    heading: spineHeading(spine, sSpine, headSm, winFor(CHORD_FRAC, span)),
    alt: spineAlt(s),
  };
};
// the chase camera on a target at aim: fol.dist back, fol.el up and fol.az
// round from heading. null when it can't look at it
const followPose = (aim, heading, alt) => {
  const lat = aim.lat * D2R, lon = aim.lon * D2R;
  const up = geoUpV(lat, lon), north = geoNorthV(lat, lon), east = vcross(north, up);
  const bearing = (heading + fol.az) * D2R;
  const horiz = vadd(vmul(north, Math.cos(bearing)), vmul(east, Math.sin(bearing)));
  const target = vmul(up, planetR + alt);
  const el = fol.el * D2R;
  const eye = vadd(target, vadd(vmul(horiz, -fol.dist * Math.cos(el)),
    vmul(up, fol.dist * Math.sin(el))));
  // the aim is recomputed at the eye: the planet curves between eye and target
  const r = Math.hypot(eye[0], eye[1], eye[2]);
  const eu = vmul(eye, 1 / r);
  const clamp1 = (v) => Math.min(1, Math.max(-1, v));
  const clat = Math.asin(clamp1(eu[2])), clon = Math.atan2(eu[1], eu[0]);
  const v = vnorm(vsub(target, eye));
  if (!v) return null;
  const cnorth = geoNorthV(clat, clon), ceast = vcross(cnorth, eu);
  return { lat: clat / D2R, lon: clon / D2R, alt: r - planetR,
    heading: Math.atan2(vdot(v, ceast), vdot(v, cnorth)) / D2R,
    tilt: Math.asin(clamp1(vdot(v, eu))) / D2R };
};
// --- debug: draw what the camera is actually following ---------------------
let debugSmooth = false;
const drawSmoothLayer = (sm) => {
  const src = map.getSource('gpx-smooth');
  if (!src || !spine) return;
  const coords = [];
  for (let i = 0; i < sm.xs.length; i++) {
    const ll = spineLatLon(spine, [sm.xs[i], sm.ys[i]]);
    coords.push([ll.lon, ll.lat]);
  }
  src.setData({ type: 'Feature', properties: { win: sm.win },
    geometry: { type: 'LineString', coordinates: coords } });
};
const setDebugSmooth = (on) => {
  debugSmooth = on;
  const src = map.getSource('gpx-smooth');
  if (src && !on) src.setData({ type: 'FeatureCollection', features: [] });
  if (on && spine) drawSmoothLayer(smoothed('aim', winFor(AIM_SMOOTH_FRAC, followSpan())));
  canvas.focus();
};

const followHooks = {
  // s: where to start riding; by default where the camera is
  enter: ({ s } = {}) => {
    fol.heading = fol.alt = null; // don't ease out of a stale value
    fol.s = s ?? nearestS(spine, view.getPose());
    S.following = true; // let the map track the camera along
    canvas.focus();
    refreshPathPanel();
    savePath();
  },
  exit: () => {
    fol.heading = fol.alt = null;
    setCursor(null);
    markProfile('at', null);
    refreshPathPanel();
    savePath();
  },
};
// only from free flight: not inside the tube or the tunnel
const setFollow = (on, opts) => {
  if (on && (!spine || !view.ready() || (mode !== 'fly' && mode !== 'follow'))) on = false;
  if (on === (mode === 'follow')) { refreshPathPanel(); return; }
  setMode(on ? 'follow' : 'fly', opts);
};
const toggleFollow = () => setFollow(mode !== 'follow');

// one frame of the follow camera, in place of the flight controls
const followStep = (dt, slow) => {
  const k = (slow ? 0.15 : 1) * dt / 1000;
  // on the rails S.yaw/pitch carry only the pointer: the tick keeps the arrows out
  if (S.yaw || S.pitch) {
    fol.az += S.yaw / D2R;
    fol.el = Math.min(85, Math.max(-10, fol.el + S.pitch / D2R));
  }
  // scale travel to the span, not the standoff: Z/X move the fov, and in
  // ortho the wheel and Z/X move the extent, neither of which is the standoff
  const span = followSpan();
  const speed = Math.max(15, span * 0.6) * S.gain;
  if (keys.KeyW) fol.s += speed * k;
  if (keys.KeyS) fol.s -= speed * k;
  fol.s = Math.min(spine.rawLen, Math.max(0, fol.s));
  if (keys.ArrowRight) fol.az += 60 * k;
  if (keys.ArrowLeft) fol.az -= 60 * k;
  if (keys.ArrowUp) fol.el = Math.min(85, fol.el + 40 * k);
  if (keys.ArrowDown) fol.el = Math.max(-10, fol.el - 40 * k);
  if (!!keys.KeyR !== !!keys.KeyF) {
    // >1 zooms in, matching zoomOrtho's sense; R backs off, F closes in
    const f = Math.pow(1.8, (keys.KeyR ? -1 : 1) * (slow ? 0.15 : 1) * dt / 1000);
    // ortho ignores the standoff, so R/F move the extent; dist rides along
    // so the framing survives a switch back to perspective
    if (ortho) view.zoomOrtho(f);
    fol.dist = Math.min(50000, Math.max(15, fol.dist / f));
  }

  const t = followTarget(fol.s, span);
  const h = t.heading;
  if (h !== null) {
    if (fol.heading === null) fol.heading = h;
    else {
      // shortest way round, so crossing north doesn't spin the long way
      const d = ((h - fol.heading + 540) % 360) - 180;
      fol.heading += d * (1 - Math.exp(-dt / FOLLOW_TURN_TAU));
    }
  }
  const a = t.alt;
  if (a !== null)
    fol.alt = fol.alt === null ? a
      : fol.alt + (a - fol.alt) * (1 - Math.exp(-dt / FOLLOW_ALT_TAU));

  // the marker goes on the raw track, where the ribbon is drawn; the 3d disc
  // by point index, so the engine puts it on the drawn geometry, drape and all
  const ll = rawAt(spine, fol.s);
  setCursor(ll);
  markProfile('at', fol.s);
  view.setPathCursorIndex(ll.idx);
  // but the camera aims down the smoothed copy, so it doesn't shake
  const p = followPose(t.aim, fol.heading || 0, fol.alt || 0);
  if (p) view.setPose(p.lat, p.lon, p.alt, p.heading, p.tilt);
};

const initPath = () => {
  defineMode('follow', followHooks);
  initProfile();

  map.on('load', () => {
    map.addSource('gpx', { type: 'geojson', data: pathFC() });
    map.addLayer({ id: 'gpx-line', type: 'line', source: 'gpx',
      filter: ['==', ['geometry-type'], 'LineString'],
      layout: { 'line-cap': 'round', 'line-join': 'round' },
      paint: { 'line-color': pathStyle.color, 'line-width': pathStyle.width,
        'line-opacity': pathStyle.opacity } });
    // start and end, so an end-on track still says which way it runs
    map.addLayer({ id: 'gpx-ends', type: 'circle', source: 'gpx',
      filter: ['==', ['geometry-type'], 'Point'],
      paint: { 'circle-radius': 5,
        'circle-color': ['case', ['==', ['get', 'end'], 'start'], '#fff', pathStyle.color],
        'circle-stroke-width': 2, 'circle-stroke-color': pathStyle.color,
        'circle-opacity': pathStyle.opacity, 'circle-stroke-opacity': pathStyle.opacity } });
    map.addSource('gpx-smooth', { type: 'geojson',
      data: { type: 'FeatureCollection', features: [] } });
    map.addLayer({ id: 'gpx-smooth-line', type: 'line', source: 'gpx-smooth',
      layout: { 'line-cap': 'round', 'line-join': 'round' },
      paint: { 'line-color': '#22d3ee', 'line-width': 2, 'line-dasharray': [2, 2] } });
    setPathData();
  });

  pathEls.close.addEventListener('click', clearPath);
  const restyle = () => { applyPathStyle(); savePath(); };
  // the swatch is a string, not a number: bound by hand
  pathEls.color.addEventListener('input', () => { pathStyle.color = pathEls.color.value; restyle(); });
  styleControls = [
    bindRange('pathopacity', pathStyle, 'opacity', { scale: percent, apply: restyle }),
    bindRange('pathwidth', pathStyle, 'width', { apply: restyle }),
    bindCheck('pathdrape', pathStyle, 'drape', restyle),
  ];
  pathEls.fit.addEventListener('click', fitPath);
  pathEls.go.addEventListener('click', () => flyToPathStart());
  pathEls.follow.addEventListener('click', toggleFollow);

  // not in test mode: a capture mustn't depend on what the last session dropped
  (async () => {
    if (TEST) return;
    const saved = loadStore('earth-path');
    if (saved && saved.style) Object.assign(pathStyle, saved.style);
    if (saved && saved.follow) Object.assign(fol, saved.follow, { heading: null, alt: null });
    refreshPathPanel();
    // a track handed over by another site (inbox.html) replaces this one, as a drop would
    const incoming = await takeInbox('gpx');
    if (incoming) {
      await dbOpen; // loadGpxFile stores it as the dropped file
      loadGpxFile(incoming);
      return;
    }
    const file = await idbGet('gpx-file', 'app');
    if (!file) return;
    const parsed = parseGpx(await file.text());
    if (parsed) {
      if (!parsed.name) parsed.name = (saved && saved.name) || '';
      setPath(parsed); // pushPath is a no-op until the planet is ready; tick retries
    } else {
      idbDel('gpx-file', 'app');
    }
  })();
};
