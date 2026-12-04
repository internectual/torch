import { store } from './store.js';

// Voice chat in the page: the aggregator sends decoded 8 kHz PCM for every voice event the server relays ("in": a client talking)
// or speaks ("out": the Announcer / a speaker from this page). Each speaker gets its own play cursor so frames join up.
export function createVoice() {
  let ctx = null, gain = null;
  const state = { listen: false, in: true, out: true, volume: 0.9 };
  const speakers = new Map(); // name -> {dir, next, level, lastAt}

  function start() {
    if (!ctx) { ctx = new (window.AudioContext || window.webkitAudioContext)(); gain = ctx.createGain(); gain.connect(ctx.destination); }
    if (ctx.state === 'suspended') ctx.resume();
    gain.gain.value = state.volume;
    state.listen = true;
  }
  function stop() { state.listen = false; }

  function level(pcm) {
    let sum = 0;
    for (let i = 0; i < pcm.length; i++) sum += pcm[i] * pcm[i];
    return Math.min(1, Math.sqrt(sum / Math.max(1, pcm.length)) / 9000);
  }

  store.on((type, m) => {
    if (type !== 'audio') return;
    const name = m.from || String(m.speaker_id);
    let sp = speakers.get(name);
    if (!sp) { sp = { name, dir: m.dir, next: 0, level: 0, lastAt: 0, talking: false }; speakers.set(name, sp); }
    sp.dir = m.dir; sp.lastAt = performance.now();
    if (m.end) { sp.talking = false; sp.level = 0; return; }
    if (!m.pcm) return;
    sp.talking = true;
    const bin = atob(m.pcm), n = bin.length >> 1, pcm = new Int16Array(n);
    for (let i = 0; i < n; i++) { const v = bin.charCodeAt(2 * i) | (bin.charCodeAt(2 * i + 1) << 8); pcm[i] = v > 32767 ? v - 65536 : v; }
    sp.level = Math.max(sp.level * 0.5, level(pcm));
    if (!state.listen || !ctx || !state[m.dir] || (voice_ref.muteFrom && name === voice_ref.muteFrom)) return;
    const buf = ctx.createBuffer(1, n, m.rate || 8000), ch = buf.getChannelData(0);
    for (let i = 0; i < n; i++) ch[i] = pcm[i] / 32768;
    const src = ctx.createBufferSource();
    src.buffer = buf; src.connect(gain);
    const now = ctx.currentTime;
    if (sp.next < now + 0.02) sp.next = now + 0.14; // a little jitter buffer at the start of every transmission
    src.start(sp.next);
    sp.next += n / (m.rate || 8000);
  });

  const voice_ref = { muteFrom: null };
  return {
    get muteFrom() { return voice_ref.muteFrom; }, set muteFrom(v) { voice_ref.muteFrom = v; },
    state, speakers, start, stop,
    setVolume(v) { state.volume = v; if (gain) gain.gain.value = v; },
    context() { return ctx; },
  };
}
