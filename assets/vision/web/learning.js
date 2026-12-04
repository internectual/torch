import { initBenchmarkHistory, refreshBenchmarkHistory } from './benchmark-history.js';
import { store, selectedMsg } from './store.js';

// The Learning panel: metrics of the PPO run that say whether the policy is improving, each with its curve over the rounds and a trend arrow,
// and below them the diagnostics (numbers that are not "better when higher"). Rounds come from the history file the trainer appends to.
const $ = (id) => document.getElementById(id);
const IMPROVING = [
  ['return_mean', 'training reward', 'up', 2], ['forward_speed', 'speed toward target m/s', 'up', 2],
  ['closing_frames', 'closing on enemy', 'up', 2, true],
  ['enemy_min_m', 'closest to enemy m', null, 0], ['speed_mean', 'mean speed m/s', null, 1],
  ['path_m', 'distance traveled m', null, 0],
];
const DIAGNOSTICS = [
  ['explained_variance_after', 'reward prediction fit', null, 2],
  ['policy_loss', 'policy loss', null, 3], ['value_loss', 'value loss', null, 2],
  ['entropy', 'entropy', null, 2], ['approx_kl', 'approx KL', null, 4],
  ['clip_fraction', 'clip fraction', null, 2, true], ['grad_norm', 'grad norm', null, 2],
];
const FIDELITY = [['within_1m', 'windows within 1 m', 'up', 2, true], ['p50_m', 'median error m', 'down', 2], ['p90_m', 'p90 error m', 'down', 2], ['moving_within_1m', 'moving, within 1 m', 'up', 2, true]];
export const LEARNING_HELP = {
  return_mean: 'Average reward from the trainer, not scoreboard points. Higher is better only when the reward rules and evaluation scenario stay the same.',
  forward_speed: 'Average speed along the direction to the target. Higher means faster progress toward it, not necessarily better aim or safer play.',
  closing_frames: 'Share of tracked frames getting closer to the enemy. Higher means better pursuit in a chase drill; evading or holding range can correctly lower this.',
  enemy_min_m: 'The closest Shazbot got to an enemy in that run. One lucky pass can set it, and closer is not always safer.',
  speed_mean: 'Average movement speed in any direction. More speed can help transit, but it can also mean overshooting the target.',
  path_m: 'Total distance traveled. Longer runs, circling, or getting lost can raise it. More is not automatically better.',
  explained_variance_after: 'How well the trainer predicted the variation in future reward after updating. Near 1 is a good fit, 0 is about as good as a constant, below 0 is worse. This is not game skill.',
  policy_loss: 'A number the trainer uses to update the behavior. It can rise or fall during a healthy run. Do not use it as a game score.',
  value_loss: 'Error in the trainer’s reward prediction. Lower on comparable data means a better prediction, not necessarily a better player.',
  entropy: 'How varied the trainer’s action choices are. Too little can mean it stopped exploring; more isn’t automatically better.',
  approx_kl: 'How much the policy changed in one update. A sudden jump can mean the update was too aggressive. Not a score.',
  clip_fraction: 'Share of samples that hit PPO’s update limit. Persistent high values can indicate oversized updates; a low value alone doesn’t prove learning.',
  grad_norm: 'Size of the training update signal before applying it. Watch for spikes or collapse, not a preferred up/down direction.',
  within_1m: 'Share of movement-prediction windows within 1 metre of the real client. Higher is better for the simulator, not proof that Shazbot plays better.',
  p50_m: 'Typical movement-prediction error: half the windows have at most this error. Lower is better.',
  p90_m: 'Error at the 90th percentile: nine in ten windows have at most this error. Lower means fewer large misses.',
  moving_within_1m: 'The within-1-metre check using only moving windows. Higher is better; standing still can otherwise make prediction look easier.',
};
const fidSeries = (key) => store.fidelity.map((f) => f[key]).filter((v) => Number.isFinite(v) && v >= 0);
const RUNS = [['within_1m', 'sessions: within 1 m', 'up', 2, true], ['p90_m', 'sessions: p90 error m', 'down', 2]];
const runSeries = (key) => [...store.fitruns.values()].sort((a, b) => a.wall_time - b.wall_time).map((r) => r[key]).filter((v) => Number.isFinite(v));

function series(key) {
  return [...store.rounds.keys()].sort((a, b) => a - b).map((r) => store.rounds.get(r)[key]).filter((v) => Number.isFinite(v));
}

// Least-squares slope per round over the last `n` points, relative to the series' own scale, so one threshold works for every metric.
export function trend(values, n = 6) {
  const v = values.slice(-n);
  if (v.length < 3) return 0;
  const mean = v.reduce((a, b) => a + b, 0) / v.length;
  let num = 0, den = 0;
  v.forEach((y, i) => { num += (i - (v.length - 1) / 2) * (y - mean); den += (i - (v.length - 1) / 2) ** 2; });
  const slope = num / den;
  const scale = Math.max(1e-9, Math.max(...v.map(Math.abs)), (Math.max(...v) - Math.min(...v)));
  return slope / scale; // fraction of the scale gained per round
}

function spark(canvas, values, color) {
  const g = canvas.getContext('2d'), w = canvas.width, h = canvas.height;
  g.clearRect(0, 0, w, h);
  if (values.length < 2) return;
  const lo = Math.min(...values), hi = Math.max(...values), span = hi - lo || 1;
  g.strokeStyle = color; g.lineWidth = 2; g.shadowColor = color; g.shadowBlur = 6; g.beginPath();
  values.forEach((v, i) => { const x = (i / (values.length - 1)) * (w - 6) + 3, y = h - 4 - ((v - lo) / span) * (h - 8); i ? g.lineTo(x, y) : g.moveTo(x, y); });
  g.stroke();
  g.shadowBlur = 0; g.fillStyle = color; const last = values[values.length - 1];
  g.beginPath(); g.arc(w - 3, h - 4 - ((last - lo) / span) * (h - 8), 3, 0, 7); g.fill();
}

let highlighted = null;
let pinned = false;
function hideHelp() {
  highlighted = null;
  pinned = false;
  const tip = $('learning-tip');
  if (tip) tip.hidden = true;
}
function showHelp(anchor, message) {
  const tip = $('learning-tip');
  if (!tip) return;
  highlighted = anchor;
  tip.textContent = message;
  tip.hidden = false;
  const r = anchor.getBoundingClientRect();
  const x = Math.max(8, Math.min(r.left, window.innerWidth - tip.offsetWidth - 8));
  const y = r.bottom + tip.offsetHeight + 10 < window.innerHeight ? r.bottom + 6 : r.top - tip.offsetHeight - 6;
  tip.style.left = `${x}px`;
  tip.style.top = `${Math.max(8, y)}px`;
}
function linkHelp(card, button, heading, message) {
  button.setAttribute('aria-label', `Explain ${heading}`);
  button.setAttribute('aria-describedby', 'learning-tip');
  card.addEventListener('pointerenter', () => { if (!pinned) showHelp(button, message); });
  card.addEventListener('pointerleave', () => { if (!pinned && document.activeElement !== button && highlighted === button) hideHelp(); });
  button.addEventListener('focus', () => showHelp(button, message));
  button.addEventListener('blur', () => { if (highlighted === button) hideHelp(); });
  button.addEventListener('click', () => {
    if (pinned && highlighted === button) hideHelp();
    else { pinned = true; showHelp(button, message); }
  });
}

function card(host, [key, label, dir, digits, pct], get = series) {
  const id = `lc-${get === series ? '' : get === fidSeries ? 'f-' : 'r-'}${key}`;
  let el = document.getElementById(id);
  if (!el) {
    host.insertAdjacentHTML('beforeend', `<div class="lcard" id="${id}"><div class="lh"><span class="ln"></span><span class="lextras"><span class="lt"></span><button class="lhelp" type="button">?</button></span></div><div class="lv"></div><canvas width="200" height="38"></canvas></div>`);
    el = document.getElementById(id);
    const note = get === runSeries ? 'This compares whole saved sessions. ' : '';
    linkHelp(el, el.querySelector('.lhelp'), label, note + LEARNING_HELP[key]);
  }
  const v = get(key);
  const last = v[v.length - 1];
  el.style.display = v.length ? '' : 'none';
  if (!v.length) return null;
  const t = trend(v);
  const good = dir === 'up' ? t > 0.01 : dir === 'down' ? t < -0.01 : null;
  const bad = dir === 'up' ? t < -0.01 : dir === 'down' ? t > 0.01 : null;
  const color = dir === null ? '#7cf' : good ? '#3f9' : bad ? '#ff3da8' : '#ffc24a';
  el.querySelector('.ln').textContent = label;
  el.querySelector('.lt').innerHTML = `<span style="color:${color}">${t > 0.01 ? '▲' : t < -0.01 ? '▼' : '►'}</span>`;
  el.querySelector('.lv').textContent = pct ? `${(last * 100).toFixed(0)}%` : last.toFixed(digits);
  spark(el.querySelector('canvas'), pct ? v.map((x) => x * 100) : v, color);
  return dir === null ? null : good ? 1 : bad ? -1 : 0;
}

let dirty = true;
export function initLearning() {
  initBenchmarkHistory();
  store.on((type) => { if (type === 'rounds' || type === 'fidelity') dirty = true; });
  window.addEventListener('keydown', (e) => { if ((e.key === 'l' || e.key === 'L') && document.activeElement?.tagName !== 'SELECT') toggleLearning(); });
  $('l-learning')?.addEventListener('change', (e) => setLearning(e.target.checked));
  $('learning-close')?.addEventListener('click', () => setLearning(false));
  $('learning')?.addEventListener('scroll', hideHelp, { passive: true });
  window.addEventListener('resize', hideHelp);
  window.addEventListener('keydown', (e) => { if (e.key === 'Escape') hideHelp(); });
}
export function setLearning(on) { $('learning').style.display = on ? 'flex' : 'none'; const c = $('l-learning'); if (c) c.checked = on; if (on) dirty = true; else hideHelp(); }
export function toggleLearning() { setLearning($('learning').style.display !== 'flex'); }

export function updateLearning() {
  if ($('learning').style.display === 'flex') {
    void refreshBenchmarkHistory();
    const m = selectedMsg();
    const aim = $('live-aim-calibration');
    if (aim) {
      const samples = Number.isFinite(m?.aim_calibration_samples) ? m.aim_calibration_samples : 0;
      const parts = [
        Number.isFinite(m?.aim_delay_ms) ? `registration lead ${Math.round(m.aim_delay_ms)} ms` : '',
        Number.isFinite(m?.aim_flight_ms) && m.aim_flight_ms > 0 ? `flight ${Math.round(m.aim_flight_ms)} ms` : '',
        Number.isFinite(m?.aim_inherit)
          ? `inherits ${Math.round(m.aim_inherit * 100)}% of shooter velocity (${samples ? samples + ' matching launch samples' : 'prior'})` : '',
        Number.isFinite(m?.confirmed_hits) ? `${m.confirmed_hits} server-confirmed hits` : '',
      ].filter(Boolean);
      const message = parts.length ? parts.join(' · ') : 'Selected client has not reported calibration data.';
      if (aim.textContent !== message) aim.textContent = message;
    }
  }
  const rounds = [...store.rounds.keys()].sort((a, b) => a - b);
  const last = store.rounds.get(rounds[rounds.length - 1]);
  // the one-line summary in the Training panel: how many of the "should rise" metrics are rising
  const verdicts = IMPROVING.filter((m) => m[2]).map((m) => { const v = series(m[0]); if (v.length < 3) return null; const t = trend(v); return m[2] === 'up' ? (t > 0.01 ? 1 : t < -0.01 ? -1 : 0) : (t < -0.01 ? 1 : t > 0.01 ? -1 : 0); }).filter((x) => x !== null);
  const better = verdicts.filter((x) => x > 0).length, worse = verdicts.filter((x) => x < 0).length;
  const summary = last ? `${rounds.length} rounds · latest ${last.round}` + (verdicts.length ? ` · ${better}▲ ${worse}▼ of ${verdicts.length} training signals` : '') : 'no rounds yet';
  if ($('learnsummary')) $('learnsummary').textContent = summary;
  if (!dirty || $('learning').style.display !== 'flex') return summary;
  dirty = false;
  $('lsum').textContent = summary;
  for (const [hostId, list, get] of [['limp', IMPROVING, series], ['ldiag', DIAGNOSTICS, series], ['lfid', FIDELITY, fidSeries], ['lfid', RUNS, runSeries]]) { const host = $(hostId); for (const m of list) card(host, m, get); }
  $('lfidbox').style.display = store.fidelity.length || store.fitruns.size ? '' : 'none';
  return summary;
}
