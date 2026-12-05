const KEY = 'shazbot.vision.rightPanes.v1';

export function rememberPanes(root, storage) {
  function read() {
    try {
      const value = JSON.parse(storage?.getItem(KEY));
      return value && typeof value === 'object' && !Array.isArray(value) ? value : {};
    } catch {
      return {};
    }
  }

  const settings = read();
  for (const pane of root.querySelectorAll('#colR details[data-vision-pane]')) {
    if (typeof settings[pane.id] === 'boolean') pane.open = settings[pane.id];
    pane.addEventListener('toggle', () => {
      const next = read();
      if (next[pane.id] === pane.open) return;
      next[pane.id] = pane.open;
      try { storage?.setItem(KEY, JSON.stringify(next)); } catch { /* Still collapsible for this session. */ }
    });
  }
}

if (typeof document !== 'undefined') {
  let storage;
  try { storage = window.localStorage; } catch { /* Storage can be denied. */ }
  rememberPanes(document, storage);
}
