import { store, viewerKey } from './store.js';
import { commandObjects } from './world_objects.js';

// The Command Circuit: a north-up tactical map over the 3D scene's orthographic view. Everything here is drawn on one 2D canvas from the
// store (units) and the mission's object list (/map/<name>/objects.json); clicking selects, and a selected Shazbot bot can be given orders.
const $ = (id) => document.getElementById(id);
const TEAM = { 1: '#ffb02e', 2: '#ff3d6a', 0: '#19f5c6' };
const SG_NAME = { 1: 'Starwolf', 2: 'Blood Eagle' };

export function createCommand(world, canvas) {
  const g = canvas.getContext('2d');
  const cmd = world.command;
  let authoredObjects = [], objects = [], objectsFor = null, knowledge = null;
  const setObjects = () => { objects = commandObjects(authoredObjects, store.server); };
  let armed = null;            // the order waiting for a map click: 'goto' | 'attack' | 'defend' | 'follow'
  let follow = null;           // {bot, target}: Vision re-sends "goto" to a followed unit's position once a second
  let hover = null, down = null, status = '';
  let statusAt = 0;

  async function loadObjects(map) {
    objectsFor = map;
    authoredObjects = [];
    setObjects();
    try {
      const j = await (await fetch(`/map/${encodeURIComponent(map)}/objects.json`)).json();
      if (objectsFor === map) { authoredObjects = j.objects || []; setObjects(); }
    } catch (e) { if (objectsFor === map) { authoredObjects = []; setObjects(); } }
    try { const k = await (await fetch(`/map/${encodeURIComponent(map)}/knowledge.json`)).json(); if (objectsFor === map) knowledge = k; } catch (e) { knowledge = null; }
  }
  store.on((type, p) => {
    if (type === 'map') loadObjects(p);
    if (type === 'server') setObjects();
    if (type === 'reset') { authoredObjects = []; objects = []; objectsFor = null; follow = null; }
  });
  if (store.map) loadObjects(store.map);

  // ---- who is on the map ----
  function units() {
    const out = new Map();
    for (const v of store.server?.viewers || []) if (v.pos) out.set(viewerKey(v), { name: v.name, team: v.team, pos: v.pos, yaw: v.yaw || 0, aimKnown: Number.isFinite(v.yaw), health: v.health ?? 100, energy: v.energy ?? 0, dead: v.dead, carrying: false, key: 'viewer/' + viewerKey(v), kind: v.snapshot ? 'snapshot' : v.observer ? 'camera' : 'player' });
    for (const [key, s] of store.sources) {
      const m = s.msg;
      if (!m.pos || performance.now() - s.seen > 6000 || !store.inFocus(m)) continue;
      const known = out.get(m.name) || {};
      out.set(m.name, { ...known, name: m.name, team: known.team ?? m.team ?? 0, pos: m.pos, yaw: m.yaw ?? known.yaw ?? 0, aimKnown: Number.isFinite(m.yaw) || known.aimKnown, health: known.health ?? m.health ?? 100, energy: m.energy ?? known.energy ?? 0,
        dead: known.dead || m.mode === 'dead', carrying: !!m.carrying, key, kind: key.startsWith('bot/') ? 'bot' : key.split('/')[0], order: m.order, mode: m.mode });
    }
    for (const f of store.server?.flags || []) if (f.carrier && out.has(f.carrier)) out.get(f.carrier).carrying = true;
    return [...out.values()];
  }
  const selectedUnit = () => { const k = store.selected; return units().find((u) => u.key === k); };

  // ---- drawing ----
  function frame() {
    const W = window.innerWidth, H = window.innerHeight;
    if (canvas.width !== W || canvas.height !== H) { canvas.width = W; canvas.height = H; }
    g.clearRect(0, 0, W, H);
    if (!cmd.isOn()) return;
    const ppm = cmd.metersToPixels(), ex = cmd.extent();
    drawGrid(W, H, ppm, ex);
    drawFrame(ex);
    if ($('l-knowledge')?.checked) drawKnowledge(ppm);
    if ($('l-sensors')?.checked) for (const o of store.sensors || []) drawSensor(o, ppm);
    if (world.state.worldOn) for (const o of objects) drawObject(o, ppm);
    const list = units();
    const sel = list.find((u) => u.key === store.selected);
    if (sel) drawRanges(sel, ppm);
    for (const u of list) drawOrderLine(u, ppm);
    for (const u of list) drawUnit(u, u === sel, u.name === hover);
    drawArmed();
    if (performance.now() - statusAt < 4000 && status) { g.fillStyle = '#ffc24a'; g.font = '12px ui-monospace, monospace'; g.textAlign = 'center'; g.fillText(status, W / 2, H - 175); }
    followTick();
  }

  function drawGrid(W, H, ppm, ex) {
    const step = ppm * 100 > 36 ? 100 : 500; // 100 m squares while they are big enough to read, else 500 m
    g.lineWidth = 1; g.font = '10px ui-monospace, monospace'; g.fillStyle = 'rgba(120,255,235,.45)'; g.textAlign = 'left';
    const [wx0, wy1] = cmd.screenToMap(0, 0), [wx1, wy0] = cmd.screenToMap(W, H);
    for (let x = Math.ceil(wx0 / step) * step; x <= wx1; x += step) {
      const [px] = cmd.mapToScreen(x, 0);
      g.strokeStyle = x % 500 === 0 ? 'rgba(25,245,198,.28)' : 'rgba(25,245,198,.12)';
      g.beginPath(); g.moveTo(px, 0); g.lineTo(px, H); g.stroke();
      if (x % 500 === 0) g.fillText(String(x), px + 3, H - 4);
    }
    for (let y = Math.ceil(wy0 / step) * step; y <= wy1; y += step) {
      const [, py] = cmd.mapToScreen(0, y);
      g.strokeStyle = y % 500 === 0 ? 'rgba(25,245,198,.28)' : 'rgba(25,245,198,.12)';
      g.beginPath(); g.moveTo(0, py); g.lineTo(W, py); g.stroke();
      if (y % 500 === 0) g.fillText(String(y), 4, py - 3);
    }
  }
  function drawFrame(ex) {
    const [ax, ay] = cmd.mapToScreen(ex.x0, ex.y1), [bx, by] = cmd.mapToScreen(ex.x1, ex.y0);
    g.strokeStyle = 'rgba(255,194,74,.7)'; g.lineWidth = 2; g.strokeRect(ax, ay, bx - ax, by - ay);
    g.fillStyle = 'rgba(255,194,74,.9)'; g.font = '700 14px ui-monospace, monospace'; g.textAlign = 'center'; g.textBaseline = 'middle';
    const cx = (ax + bx) / 2, cy = (ay + by) / 2;
    for (const [t, x, y] of [['N', cx, ay - 12], ['S', cx, by + 12], ['W', ax - 12, cy], ['E', bx + 12, cy]]) g.fillText(t, x, y);
    g.textBaseline = 'alphabetic';
  }
  // Where real clients stood (teal) and where the server's floor disagrees with them (red, with the height difference): candidates for missing collision.
  function drawKnowledge(ppm) {
    if (!knowledge?.cells) return;
    const size = Math.max(3, 4 * ppm);
    for (const c of Object.values(knowledge.cells)) {
      const [px, py] = cmd.mapToScreen(c.x, c.y), diff = c.z - c.model_z, bad = Math.abs(diff) > 1;
      g.fillStyle = bad ? `rgba(255,61,106,${Math.min(0.85, 0.35 + c.n / 200)})` : `rgba(25,245,198,${Math.min(0.5, 0.12 + c.n / 400)})`;
      g.fillRect(px - size / 2, py - size / 2, size, size);
      if (bad) { g.fillStyle = '#ff9db4'; g.font = '10px ui-monospace, monospace'; g.textAlign = 'center'; g.fillText(`${diff > 0 ? '+' : ''}${diff.toFixed(0)} m`, px, py - size / 2 - 3); }
    }
  }
  // The detection radius of a sensor, turret or other object, as its own datablock declares it (ShapeBaseData sensorRadius / sensorColor, sent by the joined server, so any mod's
  // values): a dashed ring and a faint disc in the datablock's colour, the radius written on the ring.
  function drawSensor(o, ppm) {
    const [px, py] = cmd.mapToScreen(o.pos[0], o.pos[1]), r = o.radius * ppm;
    if (r < 4) return;
    const rgb = (o.color || '25 245 198').trim().split(/\s+/).slice(0, 3).join(',');
    g.save();
    g.fillStyle = `rgba(${rgb},.05)`; g.strokeStyle = `rgba(${rgb},.45)`; g.lineWidth = 1; g.setLineDash([6, 5]);
    g.beginPath(); g.arc(px, py, r, 0, Math.PI * 2); g.fill(); g.stroke();
    g.setLineDash([]); g.fillStyle = `rgba(${rgb},.75)`; g.font = '10px ui-monospace, monospace'; g.textAlign = 'center';
    g.fillText(`${Math.round(o.radius)} m`, px, py - r - 3);
    g.restore();
  }
  function drawRanges(u, ppm) {
    const [px, py] = cmd.mapToScreen(u.pos[0], u.pos[1]);
    g.strokeStyle = 'rgba(255,255,255,.18)'; g.lineWidth = 1; g.fillStyle = 'rgba(255,255,255,.4)'; g.font = '10px ui-monospace, monospace'; g.textAlign = 'left';
    for (const r of [100, 250, 500]) { g.beginPath(); g.arc(px, py, r * ppm, 0, Math.PI * 2); g.stroke(); g.fillText(`${r} m`, px + r * ppm * 0.707 + 3, py - r * ppm * 0.707); }
  }
  function drawObject(o, ppm) {
    const [px, py] = cmd.mapToScreen(o.pos[0], o.pos[1]);
    const colors = { flag: '#f5f2b8', turret: '#e18a61', beacon: '#fbd964', sensor: '#77c7ff', mine: '#f596b7' };
    const col = o.team === 1 || o.team === 2 ? TEAM[o.team] : colors[o.kind] || '#8ff';
    g.save(); g.translate(px, py); g.strokeStyle = col; g.fillStyle = col; g.lineWidth = 1.5;
    if (o.destroyed) g.globalAlpha = 0.35;
    const r = 5;
    switch (o.kind) {
      case 'station': g.strokeRect(-r, -r, 2 * r, 2 * r); break;
      case 'generator': g.beginPath(); g.moveTo(0, -r - 1); g.lineTo(r + 1, 0); g.lineTo(0, r + 1); g.lineTo(-r - 1, 0); g.closePath(); g.stroke(); break;
      case 'turret': g.beginPath(); g.arc(0, 0, r, 0, 7); g.stroke(); g.beginPath(); g.moveTo(-r - 2, 0); g.lineTo(r + 2, 0); g.moveTo(0, -r - 2); g.lineTo(0, r + 2); g.stroke(); break;
      case 'sensor': g.beginPath(); g.arc(0, 0, r, 0, 7); g.stroke(); g.beginPath(); g.arc(0, 0, 2, 0, 7); g.fill(); break;
      case 'beacon': g.beginPath(); g.moveTo(0, -r - 1); g.lineTo(r + 1, 0); g.lineTo(0, r + 1); g.lineTo(-r - 1, 0); g.closePath(); g.fill(); break;
      case 'mine': g.beginPath(); g.moveTo(0, -r); g.lineTo(r, r); g.lineTo(-r, r); g.closePath(); g.fill(); break;
      case 'vehiclepad': case 'vehiclestation': g.beginPath(); for (let i = 0; i < 6; i++) g.lineTo(Math.cos(i * 1.047) * (r + 1), Math.sin(i * 1.047) * (r + 1)); g.closePath(); g.stroke(); break;
      case 'flag': case 'flagstand': g.beginPath(); g.moveTo(0, r + 2); g.lineTo(0, -r - 3); g.lineTo(r + 3, -r + 1); g.lineTo(0, -r + 3); g.stroke(); if (o.kind === 'flag') g.fill(); break;
      case 'spawn': g.globalAlpha = 0.45; g.beginPath(); g.arc(0, 0, 3, 0, 7); g.stroke(); break;
      case 'forcefield': g.globalAlpha = 0.6; g.strokeRect(-r, -2, 2 * r, 4); break;
      default: g.globalAlpha = 0.4; g.beginPath(); g.arc(0, 0, 2, 0, 7); g.fill();
    }
    g.restore();
    if (hoverObject === o || (o.key && hoverObject?.key === o.key)) {
      g.fillStyle = '#fff'; g.font = '11px ui-monospace, monospace'; g.textAlign = 'left';
      g.fillText(o.carrier ? `Flag · ${o.carrier}` : (o.name || o.kind), px + 9, py + 4);
    }
  }
  function drawUnit(u, selected, hovered) {
    const [px, py] = cmd.mapToScreen(u.pos[0], u.pos[1]);
    const col = TEAM[u.team] || TEAM[0];
    g.save(); g.translate(px, py);
    if (selected) { g.strokeStyle = '#fff'; g.lineWidth = 1.5; g.beginPath(); g.arc(0, 0, 13, 0, 7); g.stroke(); }
    g.beginPath();
    if (u.kind === 'camera') {
      g.rotate(u.yaw); // Torque yaw 0 faces +Y (screen up), positive toward +X
      g.moveTo(0, -9); g.lineTo(6, 7); g.lineTo(0, 3); g.lineTo(-6, 7); g.closePath();
    } else g.arc(0, 0, 2.75, 0, 2 * Math.PI);
    if (u.dead) { g.strokeStyle = col; g.lineWidth = 1.25; g.stroke(); } else { g.fillStyle = col; g.shadowColor = col; g.shadowBlur = 2; g.fill(); }
    if (u.aimKnown && u.kind !== 'camera' && !u.dead) {
      g.rotate(u.yaw);
      g.beginPath(); g.moveTo(0, -3); g.lineTo(0, -15);
      g.strokeStyle = '#e4ffff'; g.lineWidth = 1; g.stroke();
    }
    g.restore();
    g.font = '11px ui-monospace, monospace'; g.textAlign = 'center';
    g.fillStyle = selected || hovered ? '#fff' : 'rgba(255,255,255,.8)';
    g.fillText(`${u.name}${u.carrying ? ' ⚑' : ''}`, px, py - 15);
    if (!u.dead && u.kind !== 'snapshot') {
      g.fillStyle = 'rgba(0,0,0,.6)'; g.fillRect(px - 15, py + 11, 30, 3); g.fillRect(px - 15, py + 15, 30, 2);
      g.fillStyle = '#3f9'; g.fillRect(px - 15, py + 11, 30 * Math.max(0, Math.min(1, u.health / 100)), 3);
      g.fillStyle = '#7cf'; g.fillRect(px - 15, py + 15, 30 * Math.max(0, Math.min(1, u.energy / 100)), 2);
    }
    if (u.kind === 'bot' && u.order) { g.fillStyle = '#ffc24a'; g.font = '10px ui-monospace, monospace'; g.fillText(u.order, px, py + 28); }
  }
  function drawOrderLine(u, ppm) {
    const m = /^goto (-?[\d.]+) (-?[\d.]+)/.exec(u.order || '');
    if (!m) return;
    const [ax, ay] = cmd.mapToScreen(u.pos[0], u.pos[1]), [bx, by] = cmd.mapToScreen(+m[1], +m[2]);
    g.strokeStyle = 'rgba(255,194,74,.8)'; g.lineWidth = 1.5; g.setLineDash([6, 5]); g.beginPath(); g.moveTo(ax, ay); g.lineTo(bx, by); g.stroke(); g.setLineDash([]);
    g.beginPath(); g.arc(bx, by, 6, 0, 7); g.stroke(); g.beginPath(); g.moveTo(bx - 9, by); g.lineTo(bx + 9, by); g.moveTo(bx, by - 9); g.lineTo(bx, by + 9); g.stroke();
  }
  function drawArmed() {
    if (!armed) return;
    g.fillStyle = '#ffc24a'; g.font = '12px ui-monospace, monospace'; g.textAlign = 'center';
    const text = { goto: 'click the map: send the bot there', attack: 'click an enemy objective to attack', defend: 'click one of your objectives to defend', follow: 'click a unit to follow' }[armed];
    g.fillText(`${text}  (Esc cancels)`, window.innerWidth / 2, 28);
  }

  // ---- picking ----
  let hoverObject = null;
  function pick(px, py) {
    let best = null, bd = 18;
    for (const u of units()) { const [x, y] = cmd.mapToScreen(u.pos[0], u.pos[1]); const d = Math.hypot(x - px, y - py); if (d < bd) { bd = d; best = u; } }
    return best;
  }
  function pickObject(px, py) {
    if (!world.state.worldOn) return null;
    let best = null, bd = 16;
    for (const o of objects) { if (o.kind === 'spawn' || o.kind === 'waypoint' || o.kind === 'banner') continue; const [x, y] = cmd.mapToScreen(o.pos[0], o.pos[1]); const d = Math.hypot(x - px, y - py); if (d < bd) { bd = d; best = o; } }
    return best;
  }
  const scene = $('scene');
  scene.addEventListener('pointerdown', (e) => { down = { x: e.clientX, y: e.clientY, t: performance.now(), b: e.button }; });
  scene.addEventListener('pointermove', (e) => { if (!cmd.isOn()) return; const u = pick(e.clientX, e.clientY); hover = u ? u.name : null; hoverObject = u ? null : pickObject(e.clientX, e.clientY); scene.style.cursor = armed ? 'crosshair' : (u || hoverObject) ? 'pointer' : ''; });
  scene.addEventListener('pointerup', (e) => {
    if (!cmd.isOn() || !down) return;
    const moved = Math.hypot(e.clientX - down.x, e.clientY - down.y); const button = down.b; down = null;
    if (moved > 5) return; // a pan, not a click
    onClick(e.clientX, e.clientY, button);
  });
  scene.addEventListener('contextmenu', (e) => { if (cmd.isOn()) e.preventDefault(); });

  function onClick(px, py, button) {
    const unit = pick(px, py), object = unit ? null : pickObject(px, py);
    const bot = selectedUnit();
    if (armed) {
      const what = armed; armed = null;
      if (!bot || bot.kind !== 'bot') return say('select a Shazbot bot first');
      follow = null;
      if (what === 'goto') { const [x, y] = cmd.screenToMap(px, py); return order(bot, { cmd: 'goto', x, y }); }
      if ((what === 'attack' || what === 'defend') && object) return order(bot, { cmd: 'goto', x: object.pos[0], y: object.pos[1], then: what === 'attack' ? 'hunt' : 'idle' }, `${what} ${object.name || object.kind}`);
      if (what === 'follow' && unit && unit !== bot) { follow = { bot: bot.key, target: unit.name, last: 0 }; return say(`${bot.name} follows ${unit.name}`); }
      return say('nothing there');
    }
    if (button === 2 && bot && bot.kind === 'bot') { const [x, y] = cmd.screenToMap(px, py); follow = null; return order(bot, { cmd: 'goto', x, y }); } // right click = go here
    if (unit) { store.selected = unit.key; store.emit('sources'); }
  }

  // ---- orders ----
  async function order(unit, body, label) {
    try {
      const r = await fetch(`/order?target=${encodeURIComponent(unit.key)}`, { method: 'POST', body: JSON.stringify(body) });
      say(r.ok ? `${unit.name}: ${label || (await r.text())}` : `order refused (${r.status})`);
    } catch (e) { say('order failed'); }
  }
  function say(text) { status = text; statusAt = performance.now(); }
  function followTick() {
    if (!follow || performance.now() - follow.last < 1000) return;
    follow.last = performance.now();
    const bot = units().find((u) => u.key === follow.bot), target = units().find((u) => u.name === follow.target);
    if (!bot || !target) { follow = null; return; }
    fetch(`/order?target=${encodeURIComponent(bot.key)}`, { method: 'POST', body: JSON.stringify({ cmd: 'goto', x: target.pos[0], y: target.pos[1] }) }).catch(() => {});
  }

  // order buttons
  const arm = (what) => { armed = armed === what ? null : what; };
  const simple = (c) => { const bot = selectedUnit(); if (!bot || bot.kind !== 'bot') return say('select a Shazbot bot first'); follow = null; order(bot, { cmd: c }); };
  $('ord-goto')?.addEventListener('click', () => arm('goto'));
  $('ord-attack')?.addEventListener('click', () => arm('attack'));
  $('ord-defend')?.addEventListener('click', () => arm('defend'));
  $('ord-follow')?.addEventListener('click', () => arm('follow'));
  $('ord-hunt')?.addEventListener('click', () => simple('hunt'));
  $('ord-ctf')?.addEventListener('click', () => simple('ctf'));
  $('ord-idle')?.addEventListener('click', () => simple('idle'));
  window.addEventListener('keydown', (e) => { if (e.key === 'Escape') armed = null; });

  function updatePanel() {
    const u = selectedUnit();
    const el = $('ord-who');
    if (el) el.textContent = u ? `${u.name}${u.kind === 'bot' ? '' : ' (cannot take orders)'}${u.order ? ' · ' + u.order : ''}` : 'select a unit on the map';
    for (const id of ['goto', 'attack', 'defend', 'follow', 'hunt', 'ctf', 'idle']) { const b = $('ord-' + id); if (b) { b.disabled = !(u && u.kind === 'bot'); b.classList.toggle('on', armed === id); } }
  }
  return { frame, updatePanel };
}
