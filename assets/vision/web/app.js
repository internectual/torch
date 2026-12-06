import { matrixView } from "./matrix.js";
import { initVoiceMenu } from './voicemenu.js';
import { store, connect, selectedMsg, viewerKey } from './store.js';
import { createWorld } from './world.js';
import { sceneObjects } from './world_objects.js';
import { createRain } from './rain.js';
import { createVoice } from './audio.js';
import { createMic } from './mic.js';
import { initLearning, updateLearning } from './learning.js';
import { createCommand } from './command.js';
import { initScoreboard } from './scoreboard.js';
import { initHud, updateHud, renderTabs, renderTargets, setConn, clearEvents, clearTargets } from './hud.js';

const world = createWorld(document.getElementById('scene'), store);
const rain = createRain(document.getElementById('rain'));
const command = createCommand(world, document.getElementById('cmd'));
const $ = (id) => document.getElementById(id);

let serverCamera = null;
function setCamera(mode, home = false) {
  const select = $('cam'); select.value = mode;
  select.dispatchEvent(new Event('change'));
  if (home && mode === 'orbit') world.openView();
}
function selectTarget(key) {
  store.select(key);
  if (key.startsWith('server/')) {
    const mode = selectedMsg() ? 'chase' : store.server?.matrix_environment ? 'observer' : 'orbit';
    serverCamera = { key, mode };
    setCamera(mode, true);
  } else {
    serverCamera = null;
    setCamera('chase');
  }
  renderTabs();
}

initHud(selectTarget);
initLearning();
initScoreboard(store, (player) => {
  selectTarget(`viewer/${viewerKey(player)}`);
  return true;
});
let playStatusRequest = 0;
connect(async (live) => {
  setConn(live);
  const request = ++playStatusRequest;
  const link = $('game-web-link');
  if (!live) { link.hidden = true; return; }
  try {
    const response = await fetch('play-status', { cache: 'no-store' });
    const status = response.ok ? await response.json() : null;
    if (request === playStatusRequest) link.hidden = status?.enabled !== true;
  } catch {
    if (request === playStatusRequest) link.hidden = true;
  }
});

let lastGaze = 0;
let shownMap = null, matrixAuto = false;
store.on((type, p) => {
  if (type === 'reset') { world.reset(); clearEvents(); clearTargets(); renderTabs(); shownMap = null; matrixAuto = false; }
  if (type === 'map') { if (shownMap && shownMap !== p) { world.reset(); clearEvents(); clearTargets(); } shownMap = p; if (p !== "MATRIX") world.loadMap(p); }
  if (type === 'area') world.setArea(p);
  if (type === 'state') {
    const { msg } = p;
    if (!msg.pos) return;
    const e = world.setEntity(msg.name || p.key, msg.team, msg.pos, msg.yaw, null, msg.pitch);
    const now = performance.now();
    world.heat.add(0, msg.pos[0], msg.pos[1], msg.pos[2], 1);
    world.heat.add(1, msg.pos[0], msg.pos[1], msg.pos[2], (msg.speed || 0) * 0.05);
    if (now - lastGaze > 150 && msg.yaw !== undefined) {
      lastGaze = now;
      const cp = Math.cos(msg.pitch || 0), dx = Math.sin(msg.yaw) * cp, dy = Math.cos(msg.yaw) * cp, dz = -Math.sin(msg.pitch || 0);
      for (let d = 24; d <= 160; d += 24) world.heat.add(3, msg.pos[0] + dx * d, msg.pos[1] + dy * d, msg.pos[2] + dz * d, 1.2);
    }
  }
  if (type === 'server') {
    world.retainReplayCameras(new Set((p.viewers || []).filter((v) => v.observer && v.pos?.every(Number.isFinite)).map(viewerKey)));
    world.retainSnapshotMarkers(new Set((p.viewers || []).filter((v) => v.snapshot && v.pos).map(viewerKey)));
    for (const v of p.viewers || []) {
      const botKey = [...store.sources.keys()].find((k) => store.sources.get(k).msg.name === v.name);
      if (v.observer && v.pos?.every(Number.isFinite)) world.setEntity(viewerKey(v), 0, v.pos, v.yaw, v);
      else if (v.snapshot && v.pos) world.setSnapshotMarker(viewerKey(v), v.pos, p.snapshot?.cycle ?? p.replay?.cycle, v.yaw, v.pitch, v.recorded_player ? v : null);
      else if (!v.observer && !botKey && v.pos) world.setEntity(v.name, v.team, v.pos, v.yaw, null, v.pitch);
    }
    world.setWorldObjects?.(p.matrix_environment ? [] : sceneObjects(p));
    if (p.matrix_environment && !matrixAuto) {
      matrixAuto = true;
      if (world.state.cam === 'orbit') {
        const select = $('cam');
        select.value = 'observer'; select.dispatchEvent(new Event('change'));
      }
    } else if (!p.matrix_environment && world.state.cam === 'observer') {
      const select = $('cam'); select.value = 'orbit'; select.dispatchEvent(new Event('change'));
    }
  }
  if (type === 'event' && p.pos && (p.event === 'kill' || p.event === 'death' || p.event === 'capture')) {
    for (let i = 0; i < 6; i++) world.heat.add(2, p.pos[0] + (Math.random() - 0.5) * 24, p.pos[1] + (Math.random() - 0.5) * 24, p.pos[2], 12);
  }
});

// the left column is as wide as its content; panels placed over the middle (the Learning overlay) follow it
{ const colL = $('colL'); const follow = () => document.documentElement.style.setProperty('--left-w', `${colL.offsetWidth}px`); follow(); if (window.ResizeObserver) new ResizeObserver(follow).observe(colL); }

// ---- controls ----
const bind = (id, fn, evt = 'change') => $(id).addEventListener(evt, (e) => fn(e.target.type === 'checkbox' ? e.target.checked : e.target.value));
bind('l-world', (on) => world.setWorldVisible(on));
bind('l-heat', (on) => { world.heat.group.visible = on && !document.body.classList.contains('command'); });
bind('l-rain', (on) => rain.setEnabled(on && !document.body.classList.contains('command')));
bind('l-bloom', (on) => world.setBloom(on));
bind('l-trails', (on) => world.setTrails(on));
bind('l-area', (on) => world.setAreaVisible(on));
let glowSaved = null; try { glowSaved = localStorage.getItem('shazbot-glow'); } catch (e) { glowSaved = null; }
if (glowSaved !== null && glowSaved !== '') { $('l-glow').value = glowSaved; }
world.setGlow(Number($('l-glow').value) / 100);
bind('l-glow', (v) => { world.setGlow(Number(v) / 100); try { localStorage.setItem('shazbot-glow', String(v)); } catch (e) { /* no storage: the slider still works */ } }, 'input');
bind('terrain', (v) => world.setTerrain(v));
bind('heatch', (v) => world.heat.setChannel(v));
bind('cam', (v) => {
  world.setCam(v);
  const cmd = v === 'command';
  document.body.classList.toggle('command', cmd);
  rain.setEnabled(!cmd && v !== 'observer' && $('l-rain').checked);
  world.heat.group.visible = !cmd && v !== 'observer' && $('l-heat').checked;
});
window.addEventListener('keydown', (e) => { if ((e.key === 'c' || e.key === 'C') && !e.ctrlKey && !e.metaKey && document.activeElement?.tagName !== 'SELECT') { const sel = $('cam'); sel.value = sel.value === 'command' ? 'orbit' : 'command'; sel.dispatchEvent(new Event('change')); } });
window.addEventListener('keydown', (e) => { if (e.key === 'F1') { e.preventDefault(); const l = $('legend'); l.style.display = l.style.display === 'block' ? 'none' : 'block'; } }); // the glyph legend
$('legendbody').innerHTML = rain.legend().map(([name, glyphs, c]) => `<div style="color:rgb(${c})"><b>${name}</b><br>${glyphs}</div><br>`).join('') +
  '<div class="k">Fall speed = how fast the signal moves. Brightness = its magnitude. A pink flash = that output fired.</div>';
const preset = {
  cinema: { world: true, heat: true, rain: true, bloom: true, glow: 45, terrain: 'wire', cam: 'orbit' },
  analyst: { world: true, heat: true, rain: false, bloom: false, terrain: 'solid', cam: 'orbit' },
  void: { world: true, heat: true, rain: true, bloom: true, glow: 35, terrain: 'off', cam: 'orbit' },
};
document.querySelectorAll('[data-preset]').forEach((b) => b.addEventListener('click', () => {
  const p = preset[b.dataset.preset];
  const set = (id, v) => { const el = $(id); if (el.type === 'checkbox') el.checked = v; else el.value = v; el.dispatchEvent(new Event('change')); };
  set('l-world', p.world); set('l-heat', p.heat); set('l-rain', p.rain); set('l-bloom', p.bloom); set('terrain', p.terrain); set('cam', p.cam);
  if (p.glow !== undefined) { $('l-glow').value = p.glow; $('l-glow').dispatchEvent(new Event('input')); }
}));
window.addEventListener('keydown', (e) => { if (e.key === 'h' || e.key === 'H') document.body.classList.toggle('hidehud'); });

// ---- voice ----
const voice = createVoice();
$('vlisten').addEventListener('click', () => {
  if (voice.state.listen) { voice.stop(); $('vlisten').classList.remove('on'); } else { voice.start(); $('vlisten').classList.add('on'); }
});
$('vin').addEventListener('change', (e) => { voice.state.in = e.target.checked; });
$('vout').addEventListener('change', (e) => { voice.state.out = e.target.checked; });
// speak as: pick a Shazbot server or client that can take voice (it announced a control port), hold the button (or V) and talk
const mic = createMic();
mic.status.onStatus = (text) => { $('mic').textContent = text; };
function renderSpeakers() {
  const sel = $('speakas'), keep = sel.value;
  const options = [...store.hello.entries()].filter(([, h]) => h.control_port && Date.now() / 1000 - h.t < 20).map(([k, h]) => [k, `${h.speak_as || h.name} (${h.role})`]);
  sel.innerHTML = options.length ? options.map(([k, label]) => `<option value="${k}">${label}</option>`).join('') : '<option value="">nothing can speak yet</option>';
  if (options.some(([k]) => k === keep)) sel.value = keep;
}
store.on((type) => { if (type === 'sources') renderSpeakers(); });
setInterval(renderSpeakers, 3000);
setInterval(() => { store.expireSources(); renderTabs(); }, 1000);
async function talk(on) {
  const target = $('speakas').value;
  if (on) {
    if (!target || mic.active) return;
    voice.muteFrom = ($('speakas').selectedOptions[0]?.textContent || '').split(' (')[0]; // do not play my own voice back
    if (await mic.press(target)) { $('ptt').classList.add('live'); $('mic').textContent = 'on air'; }
  } else if (mic.active) {
    mic.release(); $('ptt').classList.remove('live'); $('mic').textContent = '';
    setTimeout(() => { voice.muteFrom = null; }, 1500);
  }
}
$('ptt').addEventListener('mousedown', () => talk(true));
window.addEventListener('mouseup', () => talk(false));
// F12 is push to talk (V belongs to the voice menu, as in the game)
window.addEventListener('keydown', (e) => { if (e.key === 'F12') { e.preventDefault(); if (!e.repeat) talk(true); } });
window.addEventListener('keyup', (e) => { if (e.key === 'F12') { e.preventDefault(); talk(false); } });
initVoiceMenu(store);

function renderTalkers() {
  const now = performance.now();
  const rows = [...voice.speakers.values()].filter((s) => now - s.lastAt < 20000).sort((a, b) => b.lastAt - a.lastAt).slice(0, 4);
  const host = $('talkers');
  while (host.children.length < rows.length) host.insertAdjacentHTML('beforeend', '<div class="vrow"><span class="dir"></span><span class="nm"></span><div class="mbar"><i></i></div></div>');
  while (host.children.length > rows.length) host.lastChild.remove();
  rows.forEach((s, i) => {
    const el = host.children[i], live = s.talking && now - s.lastAt < 700;
    el.classList.toggle('talk', live);
    el.children[0].textContent = s.dir === 'in' ? '↓' : '↑';
    el.children[1].textContent = s.name;
    s.level *= 0.93;
    el.children[2].firstChild.style.width = `${live ? Math.round(s.level * 100) : 0}%`;
  });
  $('notalk').style.display = rows.length ? 'none' : '';
}

// ---- loop ----
let last = performance.now(), heatTimer = 0, learnTimer = 0;
function loop(now) {
  const dt = Math.min(0.1, (now - last) / 1000); last = now;
  const selection = selectedMsg();
  if (serverCamera && serverCamera.key === store.selected) {
    const mode = selection ? 'chase' : store.server?.matrix_environment ? 'observer' : 'orbit';
    // If Shazbot comes or goes, follow that change only while still in the default mode.
    if (mode !== serverCamera.mode && world.state.cam === serverCamera.mode) setCamera(mode, true);
    serverCamera.mode = mode;
  } else if (!store.selected && world.state.cam === 'chase') setCamera('orbit', true);
  const sel = selection && (selection.observer || selection.snapshot ? viewerKey(selection) : selection.name || viewerKey(selection));
  world.frame(dt, sel, selection);
  const environment = matrixView(store.server, selection);
  const report = $('matrix-environment');
  report.hidden = !store.server?.matrix_environment;
  if (!report.hidden) {
    const label = environment ? [
      environment.terrain, environment.sky, environment.sun, environment.weather,
      (environment.basins || []).map(b => b.kind).join(' + ') || 'dry',
      environment.token, environment.props?.length ? environment.props.length + ' placed' : '',
      selection?.matrix_command_map ? 'client map holding cut' :
        selection?.matrix_pending ? 'waiting for client' : selection?.observer ? 'client scene' : 'server scene'
    ].filter(Boolean).join(' · ') : 'Waiting for the client to receive its first cut';
    if (report.textContent !== label) report.textContent = label;
  }
  rain.frame(now);
  updateHud(dt);
  learnTimer += dt; if (learnTimer > 0.5) { learnTimer = 0; updateLearning(); }
  renderTalkers();
  renderTargets(selectTarget);
  world.updateLabels(document.getElementById('labels'), store.server?.viewers || []);
  world.updateCompass(document.getElementById('labels'));
  command.frame(); command.updatePanel();
  heatTimer += dt;
  if (heatTimer > 0.25) { heatTimer = 0; world.heat.update(); }
  requestAnimationFrame(loop);
}
requestAnimationFrame(loop);
world.heat.update();
setTimeout(() => { if (!store.map) world.loadMap('Katabatic'); }, 1500); // until a source names its map
window.__store = store; window.__world = world; // for debugging in the console and the layout test
