// The in-game voice menu in Vision: V opens it, the same keys as in the game walk the same tree (scripts/voiceBinds.cs), and the
// choice is said by the selected Shazbot bot. As in the game, Escape or any key that is not on the open menu closes it.
const MAX_AGE_NOTE_MS = 2500;

export function initVoiceMenu(store) {
  let tree = null, path = [], noteTimer = 0;
  const box = document.createElement('div');
  box.id = 'vmenu';
  box.setAttribute('role', 'menu');
  document.body.appendChild(box);
  const note = document.createElement('div');
  note.id = 'vnote';
  document.body.appendChild(note);

  const load = () => fetch('/voicemenu').then((r) => (r.ok ? r.json() : null)).then((t) => { tree = t; }).catch(() => {});
  load();

  const esc = (v) => String(v ?? '').replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
  const open = () => box.style.display === 'block';
  const current = () => path.reduce((node, key) => node.items.find((i) => i.key === key), tree);
  const target = () => {
    if (store.selected?.startsWith('bot/')) return store.selected;
    const chosen = document.getElementById('speakas')?.value || '';
    return chosen.startsWith('bot/') ? chosen : '';
  };
  const say = (text) => {
    note.textContent = text;
    note.style.display = 'block';
    clearTimeout(noteTimer);
    noteTimer = setTimeout(() => { note.style.display = 'none'; }, MAX_AGE_NOTE_MS);
  };
  const render = () => {
    const node = current();
    const who = target();
    box.innerHTML = `<div class="vtitle">${esc(path.length ? node.label : 'Root')} Menu:</div>` +
      node.items.map((i) => `<div class="vline ${i.items ? 'vsub' : 'vsay'}" data-key="${esc(i.key)}">${esc(i.key)}: ${esc(i.label)}</div>`).join('') +
      `<div class="vwho">${who ? `V${esc(path.join(''))}… as ${esc(who.slice(4))}` : 'select a Shazbot bot to speak'}</div>`;
  };
  const close = () => { box.style.display = 'none'; path = []; };

  async function choose(item) {
    const code = 'V' + [...path, item.key].join(''), who = target();
    close();
    if (!who) return say('no Shazbot bot to speak');
    try {
      const r = await fetch(`/voicecmd?target=${encodeURIComponent(who)}`, { method: 'POST', body: JSON.stringify({ code }) });
      say(r.ok ? `[${code}] ${item.label}` : r.status === 429 ? 'one message every 1.5 s' : (await r.text()) || 'not sent');
    } catch (e) { say('not sent'); }
  }

  function press(key) {
    const item = current().items.find((i) => i.key === key);
    if (!item) return close();
    if (item.items) { path.push(item.key); return render(); }
    return choose(item);
  }

  box.addEventListener('click', (e) => { const line = e.target.closest('.vline'); if (line) press(line.dataset.key); });

  // capture phase: while the menu is open its keys must not reach the page's own shortcuts (H, L, C ...)
  window.addEventListener('keydown', (e) => {
    const field = document.activeElement?.tagName;
    if (field === 'INPUT' && document.activeElement.type !== 'checkbox' && document.activeElement.type !== 'range') return;
    if (field === 'TEXTAREA' || e.ctrlKey || e.metaKey || e.altKey) return;
    const letter = /^Key[A-Z]$/.test(e.code) ? e.code.slice(3) : /^Digit\d$/.test(e.code) ? e.code.slice(5) : '';
    if (!open()) {
      if (e.code !== 'KeyV' || e.repeat || field === 'SELECT') return;
      e.preventDefault(); e.stopImmediatePropagation();
      if (!tree) { load(); return say('voice menu not available'); }
      path = []; box.style.display = 'block'; render();
      return;
    }
    if (['Shift', 'Control', 'Alt', 'Meta', 'F12'].includes(e.key)) return;
    e.preventDefault(); e.stopImmediatePropagation();
    if (e.repeat) return;
    if (e.key === 'Escape' || !letter) return close();
    press(letter);
  }, true);
}
