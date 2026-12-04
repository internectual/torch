import { store, OBS_SIZE, ACT_SIZE } from './store.js';

// Glyph rain. Every column is bound to one real signal: 95 observation channels, 39 policy outputs, and the value estimate.
// The glyph under a column's head changes with that signal, its fall speed follows how fast the signal moves, and its brightness
// follows its magnitude. Output columns flash when the action fires. To the eye it is noise; each stream is a real number.
const KANA = Array.from({ length: 46 }, (_, i) => String.fromCharCode(0xff71 + i));
const HEX = '0123456789ABCDEF'.split('');
const RUNES = 'ᚠᚢᚦᚨᚱᚲᚷᚹᚺᚾᛁᛃᛇᛈᛉᛊᛏᛒᛖᛗᛚᛜᛞᛟ'.split('');
const SYMS = '◆◇○●◐◑◒◓▲▽⟐⌬⏣⎔'.split('');
const SIGNALS = OBS_SIZE + ACT_SIZE + 1;
const CLASS = (s) => (s < OBS_SIZE ? 0 : s < OBS_SIZE + ACT_SIZE ? 1 : 2);
const GLYPHS = [KANA, [...HEX, ...RUNES], SYMS];
const COLORS = [[25, 245, 198], [255, 61, 168], [255, 194, 74]];

function hash(a, b) { let h = (a * 374761393 + b * 668265263) | 0; h = (h ^ (h >>> 13)) * 1274126177; return (h ^ (h >>> 16)) >>> 0; }

export function createRain(canvas) {
  const ctx = canvas.getContext('2d');
  let W = 0, H = 0, cols = [], cw = 15, ch = 17, rows = 0;
  const perm = Array.from({ length: SIGNALS }, (_, i) => i).sort((a, b) => hash(a, 7) - hash(b, 7));
  let enabled = true;
  const fake = new Float32Array(SIGNALS);

  function resize() {
    const dpr = Math.min(window.devicePixelRatio, 2);
    W = canvas.clientWidth; H = canvas.clientHeight;
    canvas.width = W * dpr; canvas.height = H * dpr; ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    rows = Math.ceil(H / ch);
    const n = Math.floor(W / cw);
    cols = Array.from({ length: n }, (_, i) => ({ signal: perm[i % SIGNALS], head: -Math.random() * rows, last: -1, speed: 8, cells: [], seed: i }));
    ctx.font = `${ch - 3}px "DejaVu Sans Mono", monospace`;
    ctx.textBaseline = 'top';
  }
  window.addEventListener('resize', resize);
  resize();

  function signalOf(s, t) {
    const b = store.brain;
    if (b.live && performance.now() - b.lastAt < 3000) {
      if (s < OBS_SIZE) return { v: b.obs[s], d: Math.abs(b.obs[s] - b.prev[s]), flash: false };
      if (s < OBS_SIZE + ACT_SIZE) { const a = b.action[s - OBS_SIZE]; return { v: a, d: Math.abs(a), flash: a > 0.5 }; }
      return { v: b.value, d: Math.abs(b.value) * 0.2, flash: false };
    }
    // no policy attached: the agent's own state drives a quiet idle stream
    fake[s] = 0.9 * fake[s] + 0.1 * Math.sin(t * (0.3 + (s % 11) * 0.09) + s);
    return { v: fake[s] * 0.5, d: 0.04, flash: false };
  }

  let last = performance.now();
  function frame(now) {
    const dt = Math.min(0.1, (now - last) / 1000); last = now;
    ctx.clearRect(0, 0, W, H);
    if (!enabled) return;
    const t = now / 1000;
    for (const c of cols) {
      const cls = CLASS(c.signal), sig = signalOf(c.signal, t);
      const mag = Math.min(1, Math.abs(sig.v));
      c.speed += ((6 + 70 * Math.min(1, sig.d * 3) + (sig.flash ? 40 : 0)) - c.speed) * Math.min(1, dt * 4);
      c.head += c.speed * dt;
      while (Math.floor(c.head) > c.last) {
        c.last++;
        const set = GLYPHS[cls];
        const idx = (hash(c.seed, c.last) + Math.floor((sig.v + 2) * 9)) % set.length;
        c.cells.push({ row: c.last, ch: set[idx], t: now, flash: sig.flash, mag });
      }
      if (c.last > rows + 30) { c.head = -Math.random() * rows * 0.7; c.last = Math.floor(c.head) - 1; c.cells.length = 0; }
      const life = 700 + 1900 * (0.25 + mag);
      const col = COLORS[cls];
      let drop = 0;
      for (let i = 0; i < c.cells.length; i++) {
        const cell = c.cells[i], age = now - cell.t;
        if (age > life) { drop = i + 1; continue; }
        if (cell.row < 0 || cell.row > rows) continue;
        const a = (1 - age / life) ** 1.4 * (0.25 + 0.75 * cell.mag);
        const head = i === c.cells.length - 1;
        if (head) ctx.fillStyle = cell.flash ? 'rgba(255,255,255,0.95)' : `rgba(${col[0] + 90},${col[1] + 10},${col[2] + 40},${Math.min(1, 0.45 + cell.mag)})`;
        else ctx.fillStyle = cell.flash ? `rgba(255,${120 + col[1] / 3},220,${a})` : `rgba(${col[0]},${col[1]},${col[2]},${a * 0.8})`;
        ctx.fillText(cell.ch, c.seed * cw, cell.row * ch);
      }
      if (drop) c.cells.splice(0, drop);
    }
  }

  return { frame, setEnabled(on) { enabled = on; if (!on) ctx.clearRect(0, 0, W, H); }, legend() {
    return [['observation channel (×95)', KANA.slice(0, 10).join(''), COLORS[0]], ['policy output (×39)', [...HEX.slice(10), ...RUNES.slice(0, 6)].join(''), COLORS[1]], ['value estimate', SYMS.slice(0, 8).join(''), COLORS[2]]];
  }, columnSignal(i) { return cols[i]?.signal; } };
}
