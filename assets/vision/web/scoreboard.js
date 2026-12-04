// The F2 page describes only the focused source's telemetry. Missing statistics
// are not zeroes, and connected viewing cameras are not recorded players.
const STATS = [['score', 'Score'], ['kills', 'Kills'], ['deaths', 'Deaths']];
const TEAM_NAMES = { 1: 'Starwolf', 2: 'Blood Eagle' };
const number = (value) => Number.isFinite(value) ? value : null;
const text = (value) => typeof value === 'string' ? value.trim() : '';
const escape = (value) => String(value).replace(/[&<>"']/g, c => ({'&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;'}[c]));

export function scoreboardModel(state, hello = {}) {
  const playback = state?.snapshot || state?.replay;
  const partial = Boolean(state?.snapshot);
  const title = partial ? 'Recorded roster' : state?.replay ? 'Replay scoreboard' : 'Match scoreboard';
  const viewers = Array.isArray(state?.viewers) ? state.viewers.filter(v => v && text(v.name)) : [];
  const cameras = viewers.filter(v => v.observer === true);
  const seen = viewers.filter(v => v.observer !== true && (v.recorded_identity !== true || v.recorded_player === true) && !(v.snapshot && v.recorder && !v.pos));
  const columns = STATS.filter(([key]) => !partial && seen.some(v => number(v[key]) !== null));
  const rank = (a, b) => ((number(b.score) ?? -Infinity) - (number(a.score) ?? -Infinity)) ||
    ((number(b.kills) ?? -Infinity) - (number(a.kills) ?? -Infinity)) ||
    ((number(a.deaths) ?? Infinity) - (number(b.deaths) ?? Infinity)) ||
    a.name.localeCompare(b.name);
  const rows = seen.slice().sort(partial ? (a, b) => a.name.localeCompare(b.name) : rank);
  const teams = partial ? [] : [1, 2].filter(id => number(state?.team_scores?.[id - 1]) !== null || rows.some(v => v.team === id));
  const buckets = teams.map(id => ({
    id, name: text(state?.team_names?.[id - 1]) || TEAM_NAMES[id], score: number(state?.team_scores?.[id - 1]), rows: rows.filter(v => v.team === id),
  }));
  const rest = rows.filter(v => !teams.includes(v.team));
  if (rest.length) buckets.push({ id: 0, name: partial ? 'Recovered players' : 'Players', score: null, rows: rest });
  const recorder = viewers.find(v => v.recorder === true && v.observer !== true);
  const metadata = [text(state?.map) || text(hello.map), text(state?.gametype) || text(hello.gametype),
    text(playback?.recording), text(state?.replay?.status)].filter(Boolean);
  return {
    title, metadata, columns, buckets, cameras: cameras.map(v => text(v.name)),
    recorder: recorder && text(recorder.name), recorded: Boolean(playback),
    count: rows.length, statsAvailable: !partial && (columns.length > 0 || buckets.some(b => b.score !== null)),
    matchOver: state?.match?.over === true, limit: number(state?.match?.limit),
    empty: !state ? 'Waiting for match telemetry.' : playback ? 'No recorded player roster in this feed.' : 'No players in scope.',
  };
}

export const chaseablePlayer = (v) => v?.observer !== true &&
  Array.isArray(v?.pos) && v.pos.length >= 3 && v.pos.slice(0, 3).every(Number.isFinite);
export const chaseKey = (v) => String(v.key || v.name);
function viewHTML(model) {
  if (!model.buckets.length) return `<p class="sb-empty">${escape(model.empty)}</p>`;
  const headings = model.columns.map(([, label]) => `<th scope="col">${label}</th>`).join('');
  return model.buckets.map(({ id, name, score, rows }) => `<section class="sb-team sb-team-${id}">
    <h3>${escape(name)} <span class="sb-count">${rows.length} ${rows.length === 1 ? 'player' : 'players'}</span>
      ${score === null ? '' : `<strong aria-label="Team score ${score}">${score}</strong>`}</h3>
    ${rows.length ? `<table aria-label="${escape(name)}"><thead><tr><th scope="col">Player</th>${headings}</tr></thead><tbody>
      ${rows.map(v => {
        const canChase = chaseablePlayer(v);
        const key = escape(chaseKey(v));
        const name = escape(v.name);
        return `<tr${canChase ? ` data-chase="${key}"` : ''}><th scope="row">${canChase
          ? `<button type="button" class="sb-chase" title="Chase ${name}" aria-label="Chase ${name}">${name}</button>`
          : name}${v.recorder ? '<small>RECORDER</small>' : ''}</th>
        ${model.columns.map(([key]) => `<td>${number(v[key]) ?? '—'}</td>`).join('')}</tr>`; }).join('')}
      </tbody></table>` : '<p class="sb-empty">No players in scope.</p>'}
    </section>`).join('');
}

export function initScoreboard(store, onChase) {
  const dialog = document.getElementById('scoreboard');
  const launcher = document.getElementById('scoreboard-toggle');
  const dismiss = document.getElementById('scoreboard-close');
  const title = document.getElementById('scoreboard-title');
  const meta = document.getElementById('scoreboard-meta');
  const content = document.getElementById('scoreboard-roster');
  const status = document.getElementById('scoreboard-status');
  const spectators = document.getElementById('scoreboard-spectators');
  let signature = '';
  const refresh = () => {
    const hello = store.hello.get(`server/${store.focus}`) || store.cache.get(`server/${store.focus}/hello`);
    const model = scoreboardModel(store.server, hello);
    // Only score/roster changes repaint the board, not every XYZ/camera update.
    const html = viewHTML(model);
    const metaText = model.metadata.join(' · ');
    const players = model.count === 1 ? 'player' : 'players';
    const statusText = [store.server ? `${model.count} ${model.recorded ? 'recorded ' : ''}${players} in scope` : '',
      !model.statsAvailable && store.server ? 'Scores not available' : '',
      model.matchOver ? 'Match over' : model.limit !== null ? `Score limit ${model.limit}` : '',
      model.recorder ? `Recorder: ${model.recorder}` : ''].filter(Boolean).join(' · ');
    const spectatorText = model.cameras.length ? `${model.cameras.length} connected ${model.cameras.length === 1 ? 'spectator' : 'spectators'}: ${model.cameras.join(', ')}` : '';
    const next = JSON.stringify([model.title, html, metaText, statusText, spectatorText]);
    if (signature === next) return;
    signature = next;
    title.textContent = model.title;
    meta.textContent = metaText;
    status.textContent = statusText;
    spectators.hidden = !spectatorText;
    spectators.textContent = spectatorText;
    content.innerHTML = html;
  };
  const toggle = () => {
    if (dialog.open) dialog.close();
    else { refresh(); dialog.showModal(); content.scrollTop = 0; launcher.setAttribute('aria-expanded', 'true'); }
  };
  launcher.addEventListener('click', toggle);
  dismiss.addEventListener('click', () => dialog.close());
  content.addEventListener('click', (event) => {
    const row = event.target.closest('tr[data-chase]');
    if (!row) return;
    const matches = (store.server?.viewers || []).filter(v => chaseablePlayer(v) && chaseKey(v) === row.dataset.chase);
    if (matches.length === 1 && onChase?.(matches[0])) dialog.close();
  });
  dialog.addEventListener('close', () => launcher.setAttribute('aria-expanded', 'false'));
  window.addEventListener('keydown', e => {
    if (e.key === 'F2' && !e.altKey && !e.ctrlKey && !e.metaKey && !e.shiftKey) {
      e.preventDefault(); e.stopImmediatePropagation();
      if (!e.repeat) toggle();
    } else if (dialog.open && e.key === 'Escape') {
      e.preventDefault(); e.stopImmediatePropagation(); dialog.close();
    }
  }, true);
  store.on(event => {
    if (dialog.open && ['server', 'sources', 'reset', 'map'].includes(event)) refresh();
  });
}
