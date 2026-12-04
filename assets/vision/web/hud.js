import { store, ACTION_NAMES, selectedMsg, viewerKey, liveViewers } from './store.js';

const $ = (id) => document.getElementById(id);
const fmt = (v, d = 0) => (Number.isFinite(v) ? v.toFixed(d) : '—');
const TEAM_NAME = { 1: 'Starwolf', 2: 'Blood Eagle' };
const TEAM_CSS = { 1: '#ffb02e', 2: '#ff3d6a' };
const shown = new Float32Array(ACTION_NAMES.length);
const esc = (v) => String(v ?? '').replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
const teamOf = (name) => store.server?.viewers?.find((v) => v.name === name)?.team;
const nameHtml = (name, team) => `<span style="color:${TEAM_CSS[team ?? teamOf(name)] || 'inherit'}">${esc(name)}</span>`;

export function initHud(onSelect) {
  const actlist = $('actlist');
  for (let i = 0; i < 9; i++) actlist.insertAdjacentHTML('beforeend', `<div class="act"><span class="n"></span><div class="bar"><i></i></div></div>`);
  document.querySelectorAll('#evtabs .pane').forEach((el) => el.addEventListener('click', () => {
    document.querySelectorAll('#evtabs .pane').forEach((x) => x.classList.toggle('on', x === el));
    const chat = el.dataset.pane === 'chat';
    $('events').style.display = chat ? 'none' : ''; $('chatbox').style.display = chat ? '' : 'none'; $('chatsend').style.display = chat ? 'flex' : 'none';
    if (chat) { const box = $('chatbox'); box.scrollTop = box.scrollHeight; }
  }));
  const send = async () => {
    const input = $('chattext'), text = input.value.trim(), key = store.selected;
    if (!text || !key?.startsWith('bot/')) return;
    $('chatgo').disabled = true;
    try {
      const r = await fetch(`/chat?target=${encodeURIComponent(key)}`, { method: 'POST', body: JSON.stringify({ text, channel: $('chatchan').value }) });
      if (r.ok) input.value = ''; else input.placeholder = r.status === 429 ? 'one message every 1.5 s' : (await r.text()) || 'not sent';
    } catch (e) { input.placeholder = 'not sent'; }
    updateChatSend();
  };
  $('chatgo').addEventListener('click', send);
  $('chattext').addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); send(); } e.stopPropagation(); }); // typing here must not trigger the page's key shortcuts
  setInterval(updateChatSend, 2000);
  $('tabs').addEventListener('click', (e) => { const t = e.target.closest('.tab'); if (t) onSelect(t.dataset.key); });
  store.on((type, p) => {
    if (type === 'sources') { renderTabs(); renderServerInfo(); updateChatSend(); }
    if (type === 'server' || type === 'map') renderServerInfo();
    if (type === 'ping') { const id = store.frameServer || store.focus; if (id) drawPing(id); }
    if (type === 'chat') pushChat(p);
    if (type === 'reset' || type === 'replay-feed-reset') { $('chatlog').innerHTML = ''; }
    if (type === 'replay-feed-reset') clearEvents();
    if (type === 'event') pushEvent(p);
  });
}

let tabSig = '';
export function renderTabs() {
  const live = [...store.sources.keys()];
  // Players stay in Targets and F2 until the user picks one. A small roster
  // is not a selection, and switching server must never spawn a player tab.
  const playerTab = liveViewers().find(v => `viewer/${viewerKey(v)}` === store.selected);
  const keys = [...new Set([...store.activeServerIds().map(id => `server/${id}`),
    ...live, ...(playerTab ? [store.selected] : [])])].sort();
  // An explicitly selected replay target can still be inspected from Targets, without creating a live tab.
  const selectedViewer = store.selected?.startsWith('viewer/') &&
    store.server?.viewers?.some(v => viewerKey(v) === store.selected.slice(7));
  if (store.selected && !keys.includes(store.selected) && !selectedViewer)
    store.select(keys.includes(`server/${store.focus}`) ? `server/${store.focus}` : keys.find(k => k.startsWith('server/')) || null);
  const html = keys.map((k) => {
    const viewer = k.startsWith('viewer/') ? store.server?.viewers?.find((v) => viewerKey(v) === k.slice(7)) : null;
    const h = viewer ? { role: viewer.observer ? 'camera' : 'player', name: viewer.name, team: viewer.team }
      : store.hello.get(k) || store.sources.get(k)?.msg || {};
    const on = k === store.selected ? ' on' : '';
    const col = TEAM_CSS[h.team] || '#19f5c6';
    return `<span class="tab${on}" data-key="${esc(k)}"><span class="dot" style="background:${col}"></span>${esc(h.role || k.split('/')[0])} · ${esc(h.name || k.split('/')[1])}</span>`;
  }).join('');
  const sig = html;
  if (sig === tabSig) return; // unchanged: leave the DOM (and the tab strip's scroll position) alone
  tabSig = sig;
  $('tabs').innerHTML = html;
}

const EVENT_ROWS = 6;
function eventHtml(m) {
  if (m.event === 'kill' && (m.victim || m.killer)) {
    const text = m.text || '';
    const body = m.killer ? `${nameHtml(m.killer)} <span class="arrow">—</span> <span class="kw">${esc(m.weapon || '?')}</span> <span class="arrow">→</span> ${nameHtml(m.victim)}`
                          : `${nameHtml(m.victim)} <span class="arrow">—</span> <span class="kw">${esc(m.weapon || 'died')}</span>`;
    return { body, title: text };
  }
  return { body: m.text ? esc(m.text) : esc(m.event || ''), title: m.text || '' };
}
function pushEvent(m) {
  const host = $('events');
  const t = Number.isFinite(m.replay_s) ? replayTime(m.replay_s) : new Date(m.t * 1000).toLocaleTimeString([], { hour12: false });
  const { body, title } = eventHtml(m);
  host.insertAdjacentHTML('afterbegin', `<div class="ev new" title="${esc(title)}"><b>${t}</b> ${body}</div>`);
  while (host.children.length > EVENT_ROWS) host.lastChild.remove();
  setTimeout(() => host.firstChild && host.firstChild.classList.remove('new'), 1500);
}
function pushChat(m) {
  const log = $('chatlog'), box = $('chatbox');
  const atEnd = box.scrollTop + box.clientHeight >= box.scrollHeight - 20;
  const t = Number.isFinite(m.replay_s) ? replayTime(m.replay_s) : new Date(m.t * 1000).toLocaleTimeString([], { hour12: false });
  log.insertAdjacentHTML('beforeend', `<div class="cl ${m.channel === 'team' ? 'team' : ''}" title="${esc(m.text)}"><span class="tm">${t}</span> <span class="ch">${m.channel === 'team' ? 'team' : m.channel === 'server' ? 'srv' : m.channel === 'recorded' ? 'rec' : 'all'}</span> ${m.channel === 'server' ? '' : nameHtml(m.from, m.team) + ': '}${esc(m.text)}</div>`);
  while (log.children.length > 80) log.firstChild.remove();
  if (atEnd) box.scrollTop = box.scrollHeight;
}
function updateChatSend() {
  const key = store.selected, hello = key ? store.hello.get(key) : null;
  const ok = !!(key?.startsWith('bot/') && hello?.control_port);
  $('chattext').disabled = !ok; $('chatgo').disabled = !ok;
  if (ok) $('chattext').placeholder = `say as ${hello.name}`; else if (!$('chattext').value) $('chattext').placeholder = 'select a Shazbot bot to talk';
}
const serverIds = () => store.activeServerIds();
const replayTime = (n) => Number.isFinite(n) ? `${Math.floor(n / 60)}:${String(Math.floor(n % 60)).padStart(2, '0')}` : '—';
const legacyTime = (s) => `${(s.elapsed_ms / 1000).toFixed(1)} / ${(s.duration_ms / 1000).toFixed(1)} s`;
const liveUrl = (name) => 'https://play.tribes2.online/?mode=live&name=' + encodeURIComponent(name || '').replace(/%20/g, '+');
let tipEl = null;
function initServerFrame() {
  tipEl = document.createElement('div'); tipEl.id = 'tip'; document.body.appendChild(tipEl);
  const host = $('serverp');
  host.addEventListener('mouseover', (e) => { const t = e.target.closest('[data-tip]'); if (!t) return; tipEl.textContent = t.dataset.tip; tipEl.style.display = 'block'; });
  host.addEventListener('mousemove', (e) => { if (tipEl.style.display === 'block') { tipEl.style.left = Math.min(e.clientX + 14, innerWidth - 380) + 'px'; tipEl.style.top = Math.min(e.clientY + 16, innerHeight - 120) + 'px'; } });
  host.addEventListener('mouseout', (e) => { if (e.target.closest('[data-tip]')) tipEl.style.display = 'none'; });
  host.addEventListener('click', (e) => {
    const dir = e.target.closest('[data-nav]')?.dataset.nav; if (!dir) return;
    const ids = serverIds(); if (ids.length < 2) return;
    const cur = ids.indexOf(store.frameServer || store.focus), at = (cur < 0 ? 0 : cur) + (dir === 'next' ? 1 : -1);
    store.frameServer = ids[(at + ids.length) % ids.length]; renderServerInfo();
  });
}
export function renderServerInfo() {
  const panel = $('serverp'), ids = serverIds();
  if (!ids.length) { panel.style.display = 'none'; delete panel.dataset.sig; return; }
  if (!tipEl) initServerFrame();
  if (store.frameServer && !ids.includes(store.frameServer)) store.frameServer = null;
  const id = store.frameServer || (ids.includes(store.focus) ? store.focus : ids[0]);
  const h = store.hello.get('server/' + id) || store.cache.get(`server/${id}/hello`) || {};
  const st = id === store.focus ? (store.server && store.server.role === 'server' ? store.server : null) : store.cache.get(`server/${id}/state`) || null;
  const players = Number.isFinite(h.players) ? `${st?.clients ?? h.players} / ${h.max_players ?? '?'}${h.bots ? ` (${h.bots} bots)` : ''}` : (st?.clients != null ? String(st.clients) : '');
  const flags = [h.dedicated && 'dedicated', h.password && 'password', h.tournament && 'tournament', h.no_smurfs && 'no smurfs', h.linux && 'linux', h.cpu_mhz && `${h.cpu_mhz} MHz`].filter(Boolean).join(' · ');
  const bots = [...store.hello.values()].filter((x) => x.src === 'bot' && x.server === id && Date.now() / 1000 - x.t < 30).map((x) => x.name);
  const rows = [['name', h.name, liveUrl(h.name)], ['address', h.address], ['shazbot', id === 'game' || (!bots.length && h.role === 'server' && !h.ip) ? 'hosted server' : bots.join(', ')], ['mod', h.mod], ['game', h.gametype],
                ['map', h.map_display && h.map_display !== h.map ? `${h.map_display} (${h.map})` : h.map], ['players', players],
                ['version', [h.version, h.build && `build ${h.build}`, h.protocol && `proto ${h.protocol}`].filter(Boolean).join(' · ')], ['flags', flags], ['about', h.host_info]];
  if (st?.snapshot) {
    const motion = Number.isFinite(st.snapshot.duration_ms);
    rows.splice(0, rows.length,
      ['name', h.name || 'Tribes 2 build 24834 snapshot'], ['recording', st.snapshot.recording],
      ['view', motion ? 'Partial playback (opening loop)' : 'Static snapshot, not playback'],
      ['elapsed', motion ? legacyTime(st.snapshot) : null], ['map', st.map], ['tracked players', String((st.viewers || []).filter((v) => v.pos).length)],
      ['about', motion ? 'Recovered positions only.' : st.snapshot.complete ? 'Only the opening positions are shown.' : 'Partial set of opening positions.']);
  } else if (st?.replay) {
    rows.splice(0, rows.length,
      ['name', h.name || 'Shazbot Demo Playback'], ['recording', st.replay.recording],
      ['playback', `${st.replay.status} · ${replayTime(st.replay.elapsed_s)} / ${replayTime(st.replay.duration_s)}`],
      ['map', st.map], ['spectators', players], ['address', h.address], ['about', h.host_info]);
  }
  const rowHtml = rows.map(([k, v, href]) => {
    const val = v ? (href ? `<a href="${esc(href)}" target="_blank" rel="noopener" data-tip="MapGenius live view of ${esc(v)}">${esc(v)}</a>` : esc(v)) : '';
    return `<div class="row"><span class="k">${k}</span><span${v && String(v).length > 28 ? ` data-tip="${esc(v)}"` : ''}>${val}</span></div>`;
  }).join('');
  const nav = ids.length > 1 ? `<span class="nav"><button data-nav="prev" title="previous server">‹</button><span>${ids.indexOf(id) + 1}/${ids.length}</span><button data-nav="next" title="next server">›</button></span>` : '';
  const html = `<h3>Server<span id="netg"><span id="pavg">avg —</span><canvas id="pingc" width="128" height="32"></canvas><span id="pnow">— ms</span></span>${nav}</h3><div id="serverinfo">${rowHtml}</div>`;
  if (panel.dataset.sig !== html) { panel.innerHTML = html; panel.dataset.sig = html; }
  drawPing(id);
  panel.style.display = '';
}
function drawPing(id) {
  const c = $('pingc'); if (!c) return;
  const series = store.ping.get(id) || [];
  sparkline(c, series, '#19f5c6', 0);
  const avg = series.length ? series.reduce((a, b) => a + b, 0) / series.length : NaN, now = series.length ? series[series.length - 1] : NaN;
  $('pavg').textContent = `avg ${fmt(avg)}`; $('pnow').textContent = `${fmt(now)} ms`;
}
export function clearEvents() { $('events').innerHTML = ''; }

function sparkline(canvas, series, color, min = null, max = null) {
  const g = canvas.getContext('2d'), w = canvas.width, h = canvas.height;
  g.clearRect(0, 0, w, h);
  if (series.length < 2) return;
  let lo = min ?? Math.min(...series), hi = max ?? Math.max(...series);
  if (hi - lo < 1e-6) { hi = lo + 1; }
  g.strokeStyle = color; g.lineWidth = 2; g.shadowColor = color; g.shadowBlur = 8; g.beginPath();
  series.forEach((v, i) => { const x = (i / (series.length - 1)) * w, y = h - 6 - ((v - lo) / (hi - lo)) * (h - 12); i ? g.lineTo(x, y) : g.moveTo(x, y); });
  g.stroke();
}


export function updateHud(dt) {
  const m = selectedMsg();
  if (m) {
    const recordedIdentity = m.snapshot || m.recorded_identity;
    $('mode').textContent = recordedIdentity ? (m.recorder ? 'recorder' : 'snapshot') : m.mode || (store.brain.live ? 'driving' : 'idle');
    $('pos').textContent = m.pos ? m.pos.map((v) => fmt(v)).join(', ') : '—';
    $('speed').textContent = Number.isFinite(m.speed) ? `${fmt(m.speed, 1)} m/s` : '—';
    $('target').textContent = m.target ? `${fmt(m.target.range)} m ${m.target.kind || ''}` : '—';
    $('carry').textContent = recordedIdentity ? '—' : m.carrying ? 'FLAG' : 'no';
    $('kd').textContent = recordedIdentity ? '—' : `${m.kills ?? 0} / ${m.deaths ?? 0}`;
    $('sg').textContent = m.sensor_group !== undefined ? `${m.sensor_group} · ${SG_NAME[m.sensor_group] || ''}` : (m.team ? `${m.team} · ${SG_NAME[m.team] || ''}` : '—');
    $('status').textContent = m.sensor_group !== undefined ? statusOf(m)[1] : (m.mode || '—');
    $('armor').textContent = m.armor || m.loadout?.armor || '—';
    renderLoadout(m.loadout);
  }
  renderRolePlan(m);
  const b = store.brain;
  // policy outputs: the nine strongest, smoothed
  const order = ACTION_NAMES.map((n, i) => [i, Math.abs(b.action[i])]).sort((a, c) => c[1] - a[1]).slice(0, 9);
  const rows = $('actlist').children;
  order.forEach(([i], r) => {
    shown[i] += (b.action[i] - shown[i]) * Math.min(1, dt * 12);
    rows[r].firstChild.textContent = ACTION_NAMES[i];
    const bar = rows[r].querySelector('i'); bar.style.width = `${Math.min(100, Math.abs(shown[i]) * 100)}%`;
  });
  $('entropy').textContent = b.live ? `${b.entropy ? fmt(b.entropy, 2) + ' / ' : ''}${fmt(b.value, 2)}` : 'no policy attached';
  sparkline($('valuechart'), b.history, '#7cf');
  const s = store.server, viewers = s?.viewers || [];
  const teamKills = { 1: 0, 2: 0 };
  for (const v of viewers) if (v.team === 1 || v.team === 2) teamKills[v.team] += v.kills ?? 0;
  const head = (n1, n2) => `<span style="color:${TEAM_CSS[1]}">${esc(s?.team_names?.[0] || TEAM_NAME[1])} ${n1}</span> &nbsp; <span style="color:${TEAM_CSS[2]}">${esc(s?.team_names?.[1] || TEAM_NAME[2])} ${n2}</span>`;
  if (s?.snapshot) {
    $('score').textContent = 'Recorded positions';
    $('matchline').textContent = Number.isFinite(s.snapshot.duration_ms) ? 'Opening loop · ' + legacyTime(s.snapshot) : 'No live score or movement';
    renderPlayers([]);
    return;
  }
  if (s?.replay) {
    if (s.team_scores) $('score').innerHTML = head(s.team_scores[0], s.team_scores[1]);
    else $('score').textContent = 'Demo playback';
    $('matchline').textContent = `${s.replay.status} · ${replayTime(s.replay.elapsed_s)} / ${replayTime(s.replay.duration_s)}`;
    renderPlayers([]);
    return;
  }
  if (s?.team_scores) {
    $('score').innerHTML = head(s.team_scores[0], s.team_scores[1]);
    $('matchline').innerHTML = (s.match?.limit ? `limit ${s.match.limit}` : '') + (s.match?.over ? ' · <b>MATCH OVER</b>' : '');
  } else if (viewers.length) {   // the server sent no team score (not every game type does): kill totals, labelled as such
    $('score').innerHTML = head(teamKills[1], teamKills[2]);
    $('matchline').textContent = 'kills · no team score from the server' + (s?.match?.over ? ' · MATCH OVER' : '');
  } else { $('score').textContent = '—'; $('matchline').textContent = ''; }
  renderPlayers(viewers);
}

// Loadout: the weapons we hold with ammo (the selected one marked), the pack, and the counted items, as the server's HUD commands report them. Rebuilt only when it changes.
const ROLE_HELP = {
  'shrike-training': ['Shrike training', 'Head for a friendly vehicle console. Fight or grab useful gear along the way; fly once the server boards Shazbot.'],
  'shrike-pilot': ['Shrike pilot', 'Fly and fight when mounted; fall back to infantry otherwise.'],
  'heavy-on-flag': ['Heavy flag guard', 'Stay close to the home flag and defend it.'],
  'light-defense': ['Light defense', 'Cover the area around the home flag without the heavy loadout.'],
  farmer: ['Base upkeep', 'Repair friendly base equipment.'],
  capper: ['Flag runner', 'Reach the enemy flag and bring it home.'],
  'heavy-offense': ['Heavy offense', 'Apply pressure with a heavy loadout.'],
  bastard: ['Disruptor', 'Harass enemy equipment and infrastructure.'],
  ctf: ['Capture the Flag', 'Pursue the flag objective and fight when needed.'],
  infantry: ['Infantry', 'Fight and move on foot when there is no more specific objective.'],
};

function renderRolePlan(m) {
  const info = ROLE_HELP[m?.match_role];
  const values = typeof m?.planned_loadout === 'string' ? m.planned_loadout.split('\t') : [];
  const order = new Map();
  for (let i = 0; i + 1 < values.length; i += 2) {
    const field = values[i], value = values[i + 1];
    if (!value || !['armor', 'weapon', 'pack', 'grenade', 'mine'].includes(field)) continue;
    order.set(field, [...(order.get(field) || []), value]);
  }
  const fields = [['armor','Armor'],['weapon','Weapons'],['pack','Pack'],['grenade','Grenade'],['mine','Mine']];
  const lines = fields.filter(([k]) => order.has(k)).map(([k,label]) => `${label}: ${order.get(k).join(', ')}`);
  const done = (id, value) => { const el = $(id); if (el.textContent !== value) el.textContent = value; };
  done('ld-role', info?.[0] || m?.match_role || 'Not reported');
  done('ld-role-goal', info?.[1] || 'This player or older client did not report an active role.');
  done('ld-role-phase', m?.role_phase || '');
  done('ld-planned', lines.length ? lines.join(' · ') : 'No planned purchase reported.');
}

let loadoutSig = '';
function renderLoadout(l) {
  const sig = JSON.stringify(l || null);
  if (sig === loadoutSig) return;
  loadoutSig = sig;
  const esc = (t) => String(t).replace(/[&<>"]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));
  const ws = l?.weapons || [];
  const active = ws.find((w) => w.active);
  $('ld-weapon').textContent = active ? active.name : '—';
  $('ld-weapons').innerHTML = ws.length ? ws.map((w) => `<div class="wrow${w.active ? ' on' : ''}"><span>${w.active ? '▶ ' : ''}${esc(w.name)}</span><span class="wa">${w.ammo >= 0 ? w.ammo : ''}</span></div>`).join('') : '<div class="k">no weapon data</div>';
  $('ld-pack').textContent = l?.pack || '—';
  const have = (l?.items || []).filter((i) => i.amount !== 0); // an item with none left is not shown
  $('ld-items').textContent = have.length ? have.map((i) => `${i.name} ${i.amount >= 0 ? i.amount : ''}`.trim()).join(' · ') : '—';
}

// The score table: every player in scope, most kills first. Rebuilt only when something in it changed, so scrolling and selection survive.
let playersSig = '';
function renderPlayers(viewers) {
  const rows = [...viewers].sort((a, b) => (b.kills ?? 0) - (a.kills ?? 0) || (a.deaths ?? 0) - (b.deaths ?? 0) || String(a.name).localeCompare(String(b.name)));
  const sig = rows.map((v) => `${v.name}|${v.team}|${v.kills ?? 0}|${v.deaths ?? 0}`).join(';');
  if (sig === playersSig) return;
  playersSig = sig;
  const esc = (t) => String(t).replace(/[&<>"]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));
  $('players').innerHTML = rows.map((v) => `<div class="prow"><span class="pn" style="color:${TEAM_CSS[v.team] || 'inherit'}">${esc(v.name)}</span><span class="pk">${v.kills ?? 0} / ${v.deaths ?? 0}</span></div>`).join('');
}

const SG_NAME = { 0: 'observer', 1: 'Starwolf', 2: 'Blood Eagle' };
function statusOf(v) {
  const s = store.server;
  if (v.recorder) return ['recorder', 'Recorder'];
  if (v.recorded_observer) return ['', 'Recorded observer'];
  if (v.out_of_scope) return ['', 'Out of scope'];
  if (v.snapshot) return ['', v.recorded_player ? 'Recorded' : 'snapshot'];
  if (v.observer) return ['', v.camera_status || (v.camera_mode === 'orbit' ? 'Following' : v.pos ? 'Free camera' : 'No camera yet')];
  if (v.dead) return ['dead', 'dead'];
  const flag = (s?.flags || []).find((f) => f.carrier === v.name);
  if (flag) return ['flag', 'FLAG CARRIER'];
  return ['', v.talking ? 'talking' : 'alive'];
}
const targetRows = new Map(); // name -> row element (rows are updated in place so scroll and hover survive)
export function renderTargets(onSelect) {
  const host = $('targetlist');
  const viewers = [...(store.server?.viewers || [])].sort((a, b) => Number(!!b.recorder) - Number(!!a.recorder));
  const names = new Set(viewers.map(viewerKey));
  for (const [name, el] of targetRows) if (!names.has(name)) { el.remove(); targetRows.delete(name); }
  let empty = host.querySelector('.none');
  if (!viewers.length) { if (!empty) host.insertAdjacentHTML('beforeend', `<div class="k none">no ${store.server?.replay ? 'spectators' : 'players'} connected</div>`); }
  else if (empty) empty.remove();
  viewers.forEach((v, i) => {
    const key = viewerKey(v);
    let el = targetRows.get(key);
    if (!el) {
      host.insertAdjacentHTML('beforeend', `<div class="trow"><span class="dot"></span><span><div class="nm"></div><div class="mbar h"><i></i></div><div class="mbar"><i></i></div></span><span class="st sg"></span><span class="st stat"></span></div>`);
      el = host.lastElementChild; targetRows.set(key, el);
      el.onclick = () => onSelect('viewer/' + key);
    }
    if (host.children[i] !== el && !empty) host.insertBefore(el, host.children[i] || null);
    const [cls, text] = statusOf(v);
    el.classList.toggle('on', store.selected === 'viewer/' + key);
    el.querySelector('.dot').style.background = v.recorder ? '#ffd36a' : v.observer ? '#65aaff' : TEAM_CSS[v.team] || '#19f5c6';
    el.querySelector('.nm').innerHTML = `${esc(v.name)}${v.talking ? ' <span class="talk">♪</span>' : ''}`;
    el.querySelectorAll('.mbar').forEach((bar) => { bar.style.display = v.observer || v.snapshot || v.recorded_identity ? 'none' : ''; });
    const bars = el.querySelectorAll('.mbar i');
    bars[0].style.width = `${Math.max(0, Math.min(100, v.health ?? 100))}%`;
    bars[1].style.width = `${Math.max(0, Math.min(100, v.energy ?? 0))}%`;
    el.querySelector('.sg').textContent = (v.out_of_scope || (v.recorder && !v.pos)) ? 'OUT' : v.snapshot || v.recorded_identity ? '' : v.observer ? (v.pos ? 'EST.' : 'CAM') : `SG${v.sensor_group ?? v.team}`;
    el.title = v.recorder ? (v.snapshot && !v.pos ? 'Recording player · out of scope' : 'The player who recorded this demo')
      : v.observer && v.pos ? `Estimated camera XYZ: ${v.pos.map((x) => fmt(x, 1)).join(', ')}${v.camera_target ? ` · following ${v.camera_target}` : ''}${v.move_gap ? ' · movement packets missing' : ''}` : '';
    const st = el.querySelector('.stat'); st.textContent = text; st.className = `st stat ${cls}`;
  });
}
export function clearTargets() { targetRows.clear(); $('targetlist').innerHTML = ''; }

export function setConn(live) { const c = $('conn'); c.textContent = live ? '● live' : '○ reconnecting…'; c.className = live ? 'live' : ''; }
