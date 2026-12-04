// Real matches and controlled drills intentionally never share a trend line.
const $ = id => document.getElementById(id);
const ns = 'http://www.w3.org/2000/svg';
const finite = v => typeof v === 'number' && Number.isFinite(v);
const yes = v => v === true ? 'Yes' : v === false ? 'No' : '—';
const duration = v => finite(v) ? `${Math.floor(v / 60)}:${String(Math.round(v % 60)).padStart(2, '0')}` : '—';
const labelFor = row => row.label || row.map || 'Run';
const METRICS = {
  kills: ['Kills', 'Server-confirmed kills credited to Shazbot, whether or not the victim matched a timed engagement.'],
  deaths: ['Deaths (excludes self-respawns)', 'Server-reported deaths. Planned self-respawns are counted separately.'],
  first_contact_coverage_pct: ['Lives reaching first contact (%)', 'Share of lives that reached a visible enemy within 160 m, out of lives that either reached contact or ended in play. Lives still looking when the run stopped are shown separately.'],
  contact_median_s: ['Spawn to first contact (s)', 'Median seconds from spawn to the first visible enemy within 160 m, on lives with a measured contact.'],
  engage_median_s: ['Contact to first fire (s)', 'Median seconds from the first usable sightline to the first accepted fire command against that target. No-shot contacts are reported separately.'],
  kill_median_s: ['First fire to kill (s)', 'Median time to a server-confirmed kill of the same target. Other deaths and untracked splash kills are not matched.'],
  engagement_success_pct: ['Contact win rate (%)', 'Percent of completed visible contacts that ended with Shazbot killing that target. Timeouts at session end are excluded.'],
  points: ['Personal points', 'Server-reported personal score. Live rows can differ in length and opposition; do not read them as a learning curve.'],
  duration_s: ['Run length (s)', 'Elapsed time, not flight time. A longer session can score more without better play.'],
  remaining_waypoints: ['Fewest remaining route nodes', 'Progress on the vehicle-console route. Fewer can show approach progress, but the route can be recalculated. Not metres.'],
  peak_hull_damage_pct: ['Peak hull damage (%)', 'Worst observed Shrike hull damage in a controlled drill. Lower is better when the scenario is kept the same.'],
};

function node(name, attrs = {}, text) {
  const el = document.createElementNS(ns, name);
  for (const [k, v] of Object.entries(attrs)) el.setAttribute(k, v);
  if (text != null) el.textContent = text;
  return el;
}
function renderPlot(rows, field) {
  const host = $('bench-plot');
  host.replaceChildren();
  const measured = rows.map((row, i) => ({ row, i, value: row[field] })).filter(p => finite(p.value));
  if (!measured.length) { host.textContent = 'No measurements for this metric yet.'; return; }
  const lo = Math.min(0, ...measured.map(p => p.value));
  const hi = Math.max(lo + 1, ...measured.map(p => p.value));
  const svg = node('svg', { viewBox: '0 0 510 116', role: 'img', 'aria-label': METRICS[field][0] + ' by run' });
  const x = i => rows.length > 1 ? 50 + i * 438 / (rows.length - 1) : 269;
  const y = v => 91 - (v - lo) / (hi - lo) * 70;
  for (const value of new Set([lo, hi, 0])) {
    if (value < lo || value > hi) continue;
    svg.append(node('line', { x1: 42, x2: 493, y1: y(value), y2: y(value), class: 'bench-grid' }));
    svg.append(node('text', { x: 37, y: y(value) + 4, 'text-anchor': 'end' }, new Intl.NumberFormat(undefined, { maximumFractionDigits: 1 }).format(value)));
  }
  for (const { row, i, value } of measured) {
    const dot = node('circle', { cx: x(i), cy: y(value), r: 5, class: 'bench-dot', tabindex: 0,
      'aria-label': `${labelFor(row)}: ${value}` });
    dot.append(node('title', {}, `${labelFor(row)} · ${METRICS[field][0]}: ${value}`));
    svg.append(dot);
  }
  svg.append(node('text', { x: 46, y: 111 }, 'Earlier'));
  svg.append(node('text', { x: 493, y: 111, 'text-anchor': 'end' }, 'Later'));
  host.append(svg);
}

let history = [], readAt = 0, loading = false, signature = '';
let scoutSnapshot = null, scoutLive = null, scoutReadAt = -Infinity, scoutLoading = false;
const SCOUT_LABELS = {
  playing: 'Playing', waiting: 'Waiting for roster', connecting: 'Connecting and checking roster',
  between: 'Between windows', complete: 'Finished', stopped: 'Stopped',
  blocked: 'Blocked', idle: 'Idle', unknown: 'Status unknown',
};
const SCOUT_REASONS = {
  movement: 'movement check failed', opponents: 'opponent lineup changed', map: 'map changed',
  roster: 'roster could not be verified', storage: 'not enough disk space',
  vision: 'Vision was unavailable', transport: 'game connection or policy stopped',
  stopped: 'stopped by request or time limit', unverified: 'no verified window',
  unclean_stop: 'worker ended without saving a final result',
};
const scoutFresh = (data, now, maxAge) => data && Object.hasOwn(SCOUT_LABELS, data.phase)
  && finite(data.checked_at) && now - data.checked_at * 1000 >= -2000 && now - data.checked_at * 1000 <= maxAge;
const smallCount = n => Number.isInteger(n) && n >= 0 && n <= 100;

function renderScoutStatus(now = Date.now()) {
  const host = $('scout-training-status');
  if (!host) return;
  const status = scoutFresh(scoutLive, now, 16000) ? scoutLive
    : scoutFresh(scoutSnapshot, now, 65000) && (!scoutLive || scoutSnapshot.checked_at > scoutLive.checked_at) ? scoutSnapshot : null;
  let label = SCOUT_LABELS[status?.phase ?? 'unknown'];
  const {window: win, max_windows: max, completed_windows: completed, last, reason} = status ?? {};
  if (['playing', 'waiting', 'connecting'].includes(status?.phase)
       && smallCount(win) && win > 0 && smallCount(max) && win <= max) {
    label += ` window ${win} of ${max}`;
  }
  if (['between', 'complete', 'stopped', 'blocked'].includes(status?.phase) && smallCount(completed)) {
    label += ` · ${completed} verified ${completed === 1 ? 'window' : 'windows'}`;
  }
  if (Object.hasOwn(SCOUT_REASONS, reason)) label += ' · ' + SCOUT_REASONS[reason];
  if (status?.phase !== 'unknown' && finite(last?.points)) {
    label += ` · Last: ${last.points} pts`;
    if (finite(last.kills) && finite(last.deaths)) label += ` · ${last.kills}:${last.deaths} K:D`;
  }
  const text = 'Scout training: ' + label;
  if (host.textContent !== text) host.textContent = text;
  const revision = status ? `${status.checked_at}:${status.phase}` : 'unknown';
  if (host.dataset.statusRevision !== revision) {
    const ended = finite(status?.finished_at) ? ` Batch ended ${new Date(status.finished_at * 1000).toLocaleString()}.` : '';
    host.title = status
      ? `Checked ${new Date(status.checked_at * 1000).toLocaleTimeString()}.${ended} The score is from the last verified window, not the current match.`
      : 'No recent status check. Vision will not infer a live game from old training files.';
    host.dataset.statusRevision = revision;
  }
}

async function refreshScoutStatus(now) {
  if (scoutLoading || now - scoutReadAt < 4000) return;
  scoutLoading = true;
  scoutReadAt = now;
  try {
    const response = await fetch('./scout-training-status.json', { cache: 'no-store', signal: AbortSignal.timeout(3000) });
    if (!response.ok) {
      if ([403, 404].includes(response.status)) scoutReadAt += 26000; // old aggregators use the publisher snapshot
      return;
    }
    const data = await response.json();
    if (data?.version === 1 && scoutFresh(data.scout_training, Date.now(), 16000)) scoutLive = data.scout_training;
  } catch (_) { /* Short interruptions retain only still-fresh status. */ }
  finally {
    scoutLoading = false;
    renderScoutStatus();
  }
}

function rebuildGroups() {
  const selector = $('bench-cohort');
  const keep = selector.value;
  const groups = new Set(history.filter(r => r.cohort === 'drill').map(r => r.group || 'Controlled'));
  const items = [['live', 'BLP live matches'], ['infantry', 'BLP infantry engagements'], ...[...groups].map(g => [`drill:${g}`, `Drill: ${g}`])];
  selector.replaceChildren(...items.map(([id, name]) => new Option(name, id)));
  if (items.some(([id]) => id === keep)) selector.value = keep;
}
function render() {
  const group = $('bench-cohort').value;
  const infantry = group === 'infantry';
  const live = group === 'live' || infantry;
  const selector = $('bench-metric');
  const fields = infantry ? ['kills', 'deaths', 'points', 'first_contact_coverage_pct', 'contact_median_s', 'engage_median_s', 'kill_median_s', 'engagement_success_pct'] : live ? ['points', 'remaining_waypoints', 'duration_s'] : ['peak_hull_damage_pct', 'points', 'duration_s'];
  if (selector.dataset.mode !== group) {
    selector.replaceChildren(...fields.map(key => new Option(METRICS[key][0], key)));
    selector.dataset.mode = group;
  }
  const field = selector.value;
  $('bench-metric-help').title = METRICS[field][1];
  $('bench-metric-help').textContent = METRICS[field][1];
  const all = history.filter(r => live ? r.cohort === 'live' && (!infantry || r.mode === 'infantry') : r.cohort === 'drill' && group === `drill:${r.group || 'Controlled'}`);
  const rows = all.slice(-12);
  renderPlot(rows, field);
  const knownPilot = all.filter(r => typeof r.pilot === 'boolean');
  const pilot = knownPilot.filter(r => r.pilot).length;
  $('bench-summary').textContent = infantry ? 'Compare infantry runs on the same map with similar opposition. Timing excludes unmatched kills.' : live
    ? (knownPilot.length ? `${pilot} of ${knownPilot.length} tracked runs acquired pilot control. Takeoff and clean sortie rate are not yet measured.` : 'No completed live runs indexed yet.')
    : 'Controlled drill: starts already in the Shrike. Compare within this scenario, not against BLP.';
  const headings = infantry ? ['Run / map', 'Time', 'AI', 'Points', 'K:D', 'Lives with contact', 'Contacts', 'Won'] : live ? ['Run / map', 'Time', 'AI', 'Points', 'HUD', 'Order', 'Pilot'] : ['Run / map', 'Time', 'AI', 'Points', 'Hull dmg'];
  $('bench-head').replaceChildren(...headings.map(text => {
    const th = document.createElement('th'); th.scope = 'col'; th.textContent = text; return th;
  }));
  const th = (text, title = '') => { const td = document.createElement('td'); td.textContent = text; if (title) td.title = title; return td; };
  $('bench-rows').replaceChildren(...rows.slice().reverse().map(row => {
    const tr = document.createElement('tr');
    const clock = finite(row.started) ? new Date(row.started * 1000).toLocaleString() : '';
    tr.append(th(labelFor(row), [clock, row.map, row.end].filter(Boolean).join(' · ')),
      th(duration(row.duration_s)), th(row.opponents ?? '—'), th(row.points ?? '—'));
    const holdLabels = {'no-request': 'No fire request', route: 'Facing travel route', range: 'Outside weapon range', intercept: 'No intercept', structure: 'Structure blocked', terrain: 'Terrain blocked', splash: 'Self-splash risk', vehicle: 'Vehicle target', hazard: 'Dodging a hazard', utility: 'Other action', transport: 'Move not accepted', 'weapon-switch': 'Waiting for mounted weapon'};
    const reasons = Object.entries(row.no_fire_reasons ?? {}).filter(([key, count]) => Object.hasOwn(holdLabels, key) && finite(count));
    reasons.sort((a, b) => b[1] - a[1]);
    const why = reasons.length ? ' Most frequent reason per no-shot contact: ' + reasons.map(([key, count]) => `${holdLabels[key]}: ${count}`).join(', ') + '.' : '';
    const censored = row.censored_contact_lives ?? 0;
    const knownLives = (row.first_contact_lives ?? 0) + (row.no_contact_lives ?? 0);
    const coverage = knownLives ? row.first_contact_lives + '/' + knownLives + (censored ? ' (+' + censored + ' open)' : '')
      : censored ? censored + ' open' : '—';
    if (infantry) tr.append(th(finite(row.kills) && finite(row.deaths) ? row.kills + ':' + row.deaths : '—',
      'Kills : deaths. Self-respawns: ' + (row.self_respawns ?? 'not tracked') + '.'),
      th(coverage, 'Lives reaching a first sightline / lives with a known result. Open: no sightline recorded before the run stopped.'),
      th(row.engagements ?? '—', 'Completed contacts. No first shot: ' + (row.no_fire_contacts ?? 'not tracked') + '.' + why),
      th(row.engagement_wins ?? '—', 'Confirmed kill of the measured target.'));
    else if (live) tr.append(th(yes(row.console_hud), 'Vehicle console HUD observed. A dash means not verified.'),
      th(yes(row.order), 'Vehicle order queued, not necessarily accepted.'), th(yes(row.pilot), 'Server-confirmed pilot control; this does not confirm takeoff.'));
    else tr.append(th(finite(row.peak_hull_damage_pct) ? `${row.peak_hull_damage_pct}%` : '—'));
    return tr;
  }));
  $('bench-count').textContent = all.length > rows.length ? `Latest ${rows.length} of ${all.length}` : '';
}

export function initBenchmarkHistory() {
  const title = $('bench-title');
  if (title && !$('scout-training-status')) {
    const status = document.createElement('div');
    status.id = 'scout-training-status';
    status.className = 'k';
    status.setAttribute('role', 'status');
    status.setAttribute('tabindex', '0');
    title.after(status);
  }
  renderScoutStatus();
  $('bench-cohort')?.addEventListener('change', render);
  $('bench-metric')?.addEventListener('change', render);
  rebuildGroups();
  render();
}

export async function refreshBenchmarkHistory(now = Date.now()) {
  renderScoutStatus(now);
  void refreshScoutStatus(now);
  if (loading || now - readAt < 12000) return;
  loading = true;
  readAt = now;
  try {
    const response = await fetch('./benchmark-history.json', { cache: 'no-store' });
    if (!response.ok) return;
    const data = await response.json();
    if (data?.version !== 1 || !Array.isArray(data.runs)) return;
    scoutSnapshot = data.scout_training ?? null;
    renderScoutStatus();
    const next = JSON.stringify(data.runs);
    if (next === signature) return;
    signature = next;
    history = data.runs.filter(r => r && ['live', 'drill'].includes(r.cohort));
    rebuildGroups();
    render();
  } catch (_) { /* Keep the last good local snapshot. */ }
  finally { loading = false; }
}
