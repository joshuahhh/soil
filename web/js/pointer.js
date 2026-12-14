import { S } from './config.js';
import { view, canvas } from './engine.js';
import { mode, ortho, setHug } from './view.js';
import { updateHint } from './hud.js';
import { capture } from './photo.js';
import { D2R, vsub, vmul, vadd, vdot, vcross, vnorm, geoUpV, geoNorthV, ecefOf, planetR } from './math.js';

export { initPointer, flyStep, pointerStep };

// --- the pointer's pick ----------------------------------------------------
// what is under the pointer, how far from the eye, bottom left; a double
// click flies toward it
let ptr = null; // the pointer over the canvas, as ndc
const distEl = document.getElementById('pointerdist');
const ndcOf = (e) => {
  const r = canvas.getBoundingClientRect();
  return [((e.clientX - r.left) / r.width) * 2 - 1, 1 - ((e.clientY - r.top) / r.height) * 2];
};
const fmtDist = (m) => m < 1000 ? `${Math.round(m)} m`
  : m < 1e4 ? `${(m / 1000).toFixed(2)} km`
    : m < 1e5 ? `${(m / 1000).toFixed(1)} km` : `${Math.round(m / 1000)} km`;
const pickable = () => mode === 'fly' || mode === 'follow';
// each frame, after it's drawn: the camera moves under a still pointer too
const pointerStep = () => {
  const hit = ptr && pickable() ? view.pickAt(ptr[0], ptr[1]) : null;
  const text = hit ? fmtDist(hit.dist) : '';
  if (distEl.textContent !== text) distEl.textContent = text;
};

// --- flying to it ------------------------------------------------------------
const FLY_MS = 1000;
const CLOSER = 3; // the distance left is a third; in ortho, the zoom
const ease = (u) => u < 0.5 ? 4 * u * u * u : 1 - (-2 * u + 2) ** 3 / 2;
const slerp = (a, b, t) => {
  const w = Math.acos(Math.max(-1, Math.min(1, vdot(a, b))));
  if (w < 1e-6) return b;
  const s = Math.sin(w);
  return vnorm(vadd(vmul(a, Math.sin((1 - t) * w) / s), vmul(b, Math.sin(t * w) / s)));
};
// poseToCamera and cameraToPose (earth_camera.h), in ecef metres
const eyeDir = (p) => {
  const lat = p.lat * D2R, lon = p.lon * D2R, up = geoUpV(lat, lon), north = geoNorthV(lat, lon);
  const h = vadd(vmul(north, Math.cos(p.heading * D2R)), vmul(vcross(north, up), Math.sin(p.heading * D2R)));
  return { eye: ecefOf(p), dir: vnorm(vadd(vmul(h, Math.cos(p.tilt * D2R)), vmul(up, Math.sin(p.tilt * D2R)))) };
};
const setEyeDir = (eye, dir) => {
  const r = Math.hypot(...eye), lat = Math.asin(eye[2] / r), lon = Math.atan2(eye[1], eye[0]);
  const up = geoUpV(lat, lon), north = geoNorthV(lat, lon), east = vcross(north, up);
  const v = vdot(dir, up), hz = vsub(dir, vmul(up, v));
  const heading = Math.hypot(...hz) > 1e-9 ? Math.atan2(vdot(hz, east), vdot(hz, north)) : 0;
  view.setPose(lat / D2R, lon / D2R, r - planetR, heading / D2R, Math.asin(Math.max(-1, Math.min(1, v))) / D2R);
};

let fly = null;
const flyTo = (hit) => {
  const { eye, dir } = eyeDir(view.getPose());
  const H = ecefOf(hit), v = vsub(H, eye);
  if (setHug(false)) updateHint(); // it would hold the old height
  fly = { t0: performance.now(), e: 0, mode, ortho };
  // in ortho, slide the point to the centre while zooming; in perspective,
  // close in down the ray (clear of the mesh, being the pick's) turning to face it
  if (ortho) fly.slide = vsub(v, vmul(dir, vdot(v, dir)));
  else Object.assign(fly, { H, R: vnorm(v), D0: dir, d: hit.dist });
  S.following = true;
};
const flyStep = (now) => {
  if (!fly) return;
  if (mode !== fly.mode || ortho !== fly.ortho) { fly = null; return; }
  const u = Math.min(1, (now - fly.t0) / FLY_MS), e = ease(u);
  if (fly.ortho) {
    // by steps, since zoomOrtho dollies the eye itself
    const { eye, dir } = eyeDir(view.getPose());
    setEyeDir(vadd(eye, vmul(fly.slide, e - fly.e)), dir);
    view.zoomOrtho(CLOSER ** (e - fly.e));
  } else {
    // the distance shrinks geometrically, so a long flight doesn't rush its end
    const r = fly.d * CLOSER ** -e;
    setEyeDir(vsub(fly.H, vmul(fly.R, r)), slerp(fly.D0, fly.R, e));
  }
  fly.e = e;
  if (u >= 1) fly = null;
};

const initPointer = () => {
  canvas.addEventListener('pointermove', (e) => { ptr = ndcOf(e); });
  canvas.addEventListener('pointerleave', () => { ptr = null; });
  canvas.addEventListener('dblclick', (e) => {
    if (capture || mode !== 'fly' || !view.ready()) return;
    const hit = view.pickAt(...ndcOf(e));
    if (hit) flyTo(hit);
  });
  // any other steer takes the camera back
  const stop = () => { fly = null; };
  canvas.addEventListener('pointerdown', stop);
  canvas.addEventListener('wheel', stop);
  addEventListener('keydown', (e) => {
    if (!['Shift', 'Control', 'Alt', 'Meta'].includes(e.key)) stop();
  });
};
