import { view, canvas } from './engine.js';
import { mode, setOrtho, holdPose } from './view.js';
import { setFollow } from './path.js';
import { toast } from './hud.js';

export { parseMapsLink, standAt };

// a google maps street view link -> { lat, lon, heading, tilt, fov } (degrees,
// tilt from the horizon, fov vertical); null for anything else. two shapes:
//   /maps/…/@lat,lon,3a,75y,12.47h,105.83t/data=…!1e1…  y: vertical fov,
//     t: 0 straight down, 90 level
//   /maps/@?api=1&map_action=pano&viewpoint=lat,lon&heading=&pitch=&fov=
//     fov horizontal
const parseMapsLink = (text) => {
  let u;
  try { u = new URL(String(text).trim()); } catch (e) { return null; }
  if (!/(^|\.)google\.[a-z.]+$/.test(u.hostname) || !u.pathname.startsWith('/maps')) return null;
  const num = (s) => (s != null && s !== '' && Number.isFinite(+s) ? +s : null);
  const here = view.ready() ? view.getPose() : { heading: 0 };
  if (u.searchParams.get('map_action') === 'pano') {
    const [lat, lon] = (u.searchParams.get('viewpoint') || '').split(',').map(num);
    if (lat == null || lon == null) return null;
    const hfov = num(u.searchParams.get('fov')) ?? 90;
    const aspect = canvas.clientHeight / canvas.clientWidth || 1;
    return { lat, lon, heading: num(u.searchParams.get('heading')) ?? here.heading,
      tilt: num(u.searchParams.get('pitch')) ?? 0,
      fov: 2 * Math.atan(Math.tan(hfov * Math.PI / 360) * aspect) * 180 / Math.PI };
  }
  const at = u.pathname.match(/\/@(-?[\d.]+),(-?[\d.]+),([^/]*)/);
  if (!at || !/!1e1(?!\d)/.test(u.pathname)) return null;
  const f = {};
  for (const part of at[3].split(',')) {
    const m = part.match(/^(-?[\d.]+)([a-z])$/);
    if (m) f[m[2]] = +m[1];
  }
  return { lat: +at[1], lon: +at[2], heading: f.h ?? here.heading,
    tilt: f.t != null ? f.t - 90 : 0, fov: f.y ?? 75 };
};

// a street view camera rides about this high
const EYE = 2.5;

const standAt = (sv) => {
  if (!view.ready()) return false;
  if (mode === 'follow') setFollow(false); // else the rails put the camera straight back
  setOrtho(false);
  view.setRoll(0);
  view.setFov(sv.fov);
  holdPose(() => {
    const g = view.groundAlt(sv.lat, sv.lon);
    return Number.isFinite(g) ? { ...sv, alt: g + EYE } : null;
  }, sv);
  return true;
};
