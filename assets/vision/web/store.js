// Shared state: everything the layers draw comes from here. Messages arrive from the aggregator as Server-Sent Events.
export const ACTION_NAMES = ['moveX','moveY','moveZ','pitch','yaw','roll','freeLook','fire','altFire','jump/ski','jet','trig4','trig5',
  'weapon1','weapon2','weapon3','weapon4','weapon5','weapon6','nextWeapon','prevWeapon','backpack','repairKit','laser',
  ...Array.from({ length: 12 }, (_, i) => 'quickPack' + (i + 1)), 'dropWeapon', 'dropPack', 'dropFlag'];
export const OBS_SIZE = 95, ACT_SIZE = 39;
const SOURCE_IDLE_MS = 10000;

export const store = {
  hello: new Map(),      // "src/id" -> hello message
  sources: new Map(),    // "src/id" -> {msg, seen, trail:[], display:{pos,yaw}}
  map: null,             // mission name currently shown
  gametype: '',
  selected: null,        // "src/id" of the source the HUD describes
  brain: { obs: new Float32Array(OBS_SIZE), prev: new Float32Array(OBS_SIZE), action: new Float32Array(ACT_SIZE), value: 0, entropy: 0, logp: 0,
           live: false, lastAt: 0, history: [] },
  server: null,          // latest server state (viewers, flags, scores)
  area: null,            // the playable block as the joined server declares it: {x, y, w, h, ceiling, ceiling_range} (live, from its MissionArea ghost)
  sensors: [],           // detection radii of the world's objects from the joined server's own datablocks: [{pos, radius, color, team, shape}]
  replayFeedKey: null, replayFeedChat: -1, replayFeedEvent: -1,
  events: [],            // newest first
  chat: [],              // oldest first (the aggregator replays the last 200 lines to a new page)
  train: [],
  fidelity: [],          // server movement-model checks against a real client's reported position (one entry per second of play)
  fitruns: new Map(),    // recorded fidelity checks of the server movement model (one per session log and model version)
  rounds: new Map(),     // PPO round number -> metrics row (history file + live)
  listeners: new Set(),
  boot: null,            // the server process we are showing (a new value = it restarted)
  focus: null,           // id of the server whose world/events/server panel the page shows: it follows the selected tab and never changes on its own
  cache: new Map(),      // "src/id/kind" -> latest server hello/state, kept for servers not in focus so a tab switch can show them at once
  ping: new Map(),       // server id -> recent round-trip times (ms), newest last
  serverSeen: new Map(), // server id -> last hello/state received
  clientSeen: new Map(), // src/id -> last hello/state received
  frameServer: null,     // the server the Server frame shows when the arrows moved it off the focus (null: follow the focus)
  activeServerIds() { return [...this.serverSeen.keys()].sort(); },
  expireServers(now = performance.now()) {
    this.forgetServers([...this.serverSeen].filter(([, at]) => now - at >= SOURCE_IDLE_MS).map(([id]) => id));
  },
  expireSources(now = performance.now()) {
    this.forgetClients([...this.clientSeen].filter(([, at]) => now - at >= SOURCE_IDLE_MS).map(([key]) => key));
    this.expireServers(now);
  },
  forgetClients(keys) {
    if (!keys.length) return;
    for (const key of keys) {
      this.clientSeen.delete(key);
      this.sources.delete(key);
      this.hello.delete(key);
      if (this.selected === key) this.selected = null;
    }
    this.emit('sources');
  },
  forgetServers(ids) {
    if (!ids.length) return;
    const gone = new Set(ids);
    const selectionExpired = gone.has(this.serverOf(this.selected));
    for (const id of gone) {
      this.serverSeen.delete(id);
      this.hello.delete(`server/${id}`);
      this.cache.delete(`server/${id}/hello`);
      this.cache.delete(`server/${id}/state`);
      this.ping.delete(id);
    }
    if (gone.has(this.frameServer)) this.frameServer = null;
    if (selectionExpired) this.selected = null;
    if (gone.has(this.focus)) {
      const next = this.serverOf(this.selected) || this.activeServerIds()[0] || null;
      this.switchFocus(next);
    } else this.emit('sources');
  },
  on(fn) { this.listeners.add(fn); },
  // True when a message belongs to what the page shows: bots and servers of other servers are tracked (tabs) but do not draw or reset anything.
  inFocus(msg) { return !this.focus || !msg.server || msg.server === this.focus; },
  serverOf(key) {
    if (!key) return null;
    if (key.startsWith('server/')) return key.slice(7);
    if (key.startsWith('viewer/')) return this.focus;
    return (this.sources.get(key)?.msg || this.hello.get(key))?.server || null;
  },
  // Choose a tab. A tab on another server moves the whole view there (once); messages from the other servers keep arriving but are held.
  select(key) {
    this.selected = key; this.frameServer = null;
    const f = this.serverOf(key);
    if (f && f !== this.focus) this.switchFocus(f);
    this.emit('sources');
  },
  switchFocus(id) {
    const keep = { sources: new Map(this.sources), hello: new Map(this.hello), selected: this.selected };
    this.reset('switch server');
    this.focus = id; this.sources = keep.sources; this.hello = keep.hello; this.selected = keep.selected;
    const h = this.cache.get(`server/${id}/hello`) || this.hello.get(`server/${id}`), st = this.cache.get(`server/${id}/state`);
    this.boot = (st?.boot || h?.boot) ?? null; this.server = st || null;
    const map = st?.map || h?.map; if (map) { this.map = map; this.emit('map', map); }
    this.gametype = st?.gametype || h?.gametype || '';
    if (st) { syncReplayFeed(st); this.emit('server', st); }
    this.emit('sources');
  },
  emit(type, payload) { for (const fn of this.listeners) fn(type, payload); },
  // Forget what belonged to the previous match/map/server so nothing stale is drawn or listed. Listeners (world, hud) clear their own state.
  reset(reason, keepMap = false) {
    this.sources.clear(); this.hello.clear(); this.server = null; this.sensors = []; this.area = null; this.selected = null; this.events.length = 0; this.chat.length = 0; this.train.length = 0;
    this.replayFeedKey = null; this.replayFeedChat = this.replayFeedEvent = -1;
    this.viewerSignature = ''; if (!keepMap) { this.map = null; this.gametype = ''; }
    this.brain.live = false; this.brain.history.length = 0; this.brain.action.fill(0); this.brain.obs.fill(0);
    this.emit('reset', reason);
  },
};

// The message describing the selected agent: a bot source, or a player the server reports ("viewer/NAME").
export const viewerKey = (v) => v.key || v.name;
// Replay identities remain in Targets/scoreboards but are not live tabs.
export const liveViewers = (viewers = store.server?.viewers || []) =>
  viewers.filter((v) => viewerKey(v) && !v.recorded_identity && !v.snapshot);
export function selectedMsg() {
  const key = store.selected;
  if (key?.startsWith('viewer/')) return store.server?.viewers?.find((v) => viewerKey(v) === key.slice(7));
  let bot = key && store.sources.get(key)?.msg;
  if (key?.startsWith('server/')) {
    const id = key.slice(7);
    const candidates = [...store.sources.entries()].filter(([source, { msg, seen }]) =>
      source.startsWith('bot/') && msg.server === id && msg.pos?.length === 3 && msg.pos.every(Number.isFinite)
      && performance.now() - seen < SOURCE_IDLE_MS);
    // A server tab is an overview or a view of its own Shazbot, never another player.
    bot = (candidates.find(([, { msg }]) => /^shazbot(?:\b|_)/i.test(msg.name || '')) || candidates[0])?.[1].msg;
  }
  if (!bot) return undefined;
  const v = store.server?.viewers?.find((x) => x.name === bot.name);
  return v ? { ...v, ...bot, sensor_group: v.sensor_group, armor: v.armor, health: v.health, dead: v.dead, talking: v.talking, score: v.score } : bot;
}

export function connect(onStatus) {
  let es, lostAt = 0;
  const open = () => {
    es = new EventSource('/events');
    es.onopen = () => {
      onStatus(true);
      if (lostAt && performance.now() - lostAt > 5000) {
        store.forgetClients([...store.clientSeen.keys()]);
        store.forgetServers(store.activeServerIds());
        store.reset('reconnect');
        store.emit('sources');
      }
      lostAt = 0;
    };
    es.onerror = () => { if (!lostAt) lostAt = performance.now(); onStatus(false); es.close(); setTimeout(open, 1500); };
    es.onmessage = (e) => { try { handle(JSON.parse(e.data)); } catch (err) { console.warn('bad message', err); } };
  };
  open();
}

function syncReplayFeed(m) {
  if (!m.replay) return;
  const feed = m.replay_feed || {};
  const key = JSON.stringify([m.id, m.boot, m.replay.recording, m.replay.cycle]);
  if (store.replayFeedKey !== key) {
    if (store.replayFeedKey !== null) {
      store.events.length = store.chat.length = 0;
      store.emit('replay-feed-reset');
    }
    store.replayFeedKey = key;
    store.replayFeedChat = store.replayFeedEvent = -1;
  }
  for (const row of feed.events || []) {
    if (!Number.isInteger(row.sequence) || row.sequence <= store.replayFeedEvent) continue;
    store.replayFeedEvent = row.sequence;
    store.events.unshift(row); if (store.events.length > 60) store.events.pop();
    store.emit('event', row);
  }
  for (const row of feed.chat || []) {
    if (!Number.isInteger(row.sequence) || row.sequence <= store.replayFeedChat) continue;
    store.replayFeedChat = row.sequence;
    store.chat.push(row); if (store.chat.length > 200) store.chat.shift();
    store.emit('chat', row);
  }
}

function handle(m) {
  const key = `${m.src}/${m.id}`;
  const heartbeat = m.kind === 'hello' || m.kind === 'state';
  const isServer = m.src === 'server';
  const newServer = heartbeat && isServer && !store.serverSeen.has(m.id);
  const age = heartbeat && Number.isFinite(m.vision_received_at ?? m.t)
    ? Math.max(0, Date.now() - 1000 * (m.vision_received_at ?? m.t)) : 0;
  // Replayed SSE state on refresh or queued delivery is not a new heartbeat.
  if (age >= SOURCE_IDLE_MS) return;
  const seen = performance.now() - age;
  if (heartbeat) (isServer ? store.serverSeen : store.clientSeen).set(isServer ? m.id : key, seen);
  switch (m.kind) {
    case 'source_expired':
      if (m.src === 'server') store.forgetServers([m.id]);
      else store.forgetClients([key]);
      break;
    case 'hello': {
      if (m.src === 'server') { store.cache.set(`${key}/hello`, m); if (!store.focus) store.focus = m.id; }
      if (m.src === 'server' && m.id !== store.focus) { store.hello.set(key, m); store.emit('sources'); break; } // another server: a tab and a cached hello, nothing drawn
      if (m.src === 'server' && m.boot && store.boot && m.boot !== store.boot) { const f = store.focus; store.reset('server restart', true); store.focus = f; }
      if (m.src === 'server' && m.boot) store.boot = m.boot;
      store.hello.set(key, m);
      if (m.src !== 'server' && !store.inFocus(m)) { store.emit('sources'); break; }
      if (m.src === 'server' && !store.server?.map && m.map && m.map !== store.map) { store.map = m.map; store.emit('map', m.map); }
      else if (m.map && !store.map) { store.map = m.map; store.emit('map', m.map); }
      if (m.gametype) store.gametype = m.gametype;
      store.emit('sources');
      break;
    }
    case 'state': {
      if (m.src === 'server') {
        store.cache.set(`${key}/state`, m);
        if (Number.isFinite(m.ping_ms) && m.ping_ms >= 0) { const a = store.ping.get(m.id) || []; a.push(m.ping_ms); if (a.length > 120) a.shift(); store.ping.set(m.id, a); store.emit('ping'); }
        if (!store.focus) store.focus = m.id;
        if (m.id !== store.focus) { if (newServer) store.emit('sources'); break; } // cached until selected
        if (m.boot && store.boot && m.boot !== store.boot) { const f = store.focus; store.reset('server restart', true); store.hello.clear(); store.focus = f; }
        if (m.boot) store.boot = m.boot;
        store.server = m;
        if (m.area && JSON.stringify(m.area) !== JSON.stringify(store.area)) { store.area = m.area; store.emit('area', m.area); }
        if (m.sensors) store.sensors = m.sensors; // sent every couple of seconds, so kept between states
        if (m.fidelity && m.fidelity.seq !== store.lastFidSeq) { store.lastFidSeq = m.fidelity.seq; store.fidelity.push(m.fidelity); if (store.fidelity.length > 240) store.fidelity.shift(); store.emit('fidelity'); }
        const viewerSignature = JSON.stringify(liveViewers(m.viewers || []).map(v => [viewerKey(v), v.name, v.team, v.observer]));
        if (viewerSignature !== store.viewerSignature) { store.viewerSignature = viewerSignature; store.emit('sources'); }
        if (m.map && m.map !== store.map) { store.map = m.map; store.sensors = []; store.emit('map', m.map); }
        if (m.gametype && m.gametype !== store.gametype) { store.gametype = m.gametype; store.emit('sources'); }
        syncReplayFeed(m);
        store.emit('server', m);
        if (newServer) store.emit('sources');
        break;
      }
      let s = store.sources.get(key);
      if (!s) { s = { msg: m, seen, trail: [], display: { pos: m.pos ? [...m.pos] : [0, 0, 0], yaw: m.yaw || 0 } }; store.sources.set(key, s); if (!store.selected && m.src === 'bot' && store.inFocus(m)) store.select(key); else store.emit('sources'); }
      s.msg = m; s.seen = seen;
      if (!store.inFocus(m)) break;
      // A client's delayed map label must not undo the focused server's live map.
      if (!store.server?.map && m.map && m.map !== store.map) { store.map = m.map; store.emit('map', m.map); }
      store.emit('state', { key, msg: m });
      break;
    }
    case 'brain': {
      const b = store.brain;
      b.prev.set(b.obs);
      if (m.obs) b.obs.set(m.obs.slice(0, OBS_SIZE));
      if (m.action) b.action.set(m.action.slice(0, ACT_SIZE));
      b.value = m.value ?? b.value; b.entropy = m.entropy ?? b.entropy; b.logp = m.logp ?? b.logp;
      b.live = true; b.lastAt = performance.now();
      b.history.push(b.value); if (b.history.length > 280) b.history.shift();
      store.emit('brain', m);
      break;
    }
    case 'event':
      if (m.src === 'server' && store.focus && m.id !== store.focus) break;
      store.events.unshift(m); if (store.events.length > 60) store.events.pop();
      store.emit('event', m);
      break;
    case 'chat':
      if (m.src === 'server' && store.focus && m.id !== store.focus) break;
      store.chat.push(m); if (store.chat.length > 200) store.chat.shift();
      store.emit('chat', m);
      break;
    case 'audio':
      store.emit('audio', m);
      break;
    case 'fitrun':
      store.fitruns.set(`${m.log}@${m.rev}`, m); store.emit('fidelity');
      break;
    case 'round':
      if (Number.isFinite(m.round)) { store.rounds.set(m.round, m); store.emit('rounds'); }
      break;
    case 'train':
      store.train.push(m); if (store.train.length > 200) store.train.shift();
      store.emit('train', m);
      break;
  }
}
export const ingest = (m) => handle(m); // for tests
