// One complete, scoped snapshot per server state. Legacy/unsupported sources
// that supply no object telemetry never inherit the previous source's world.
const KINDS = new Set(['flag', 'turret', 'beacon', 'sensor', 'mine', 'station', 'generator', 'forcefield']);
const LABELS = {flag: 'Flag', turret: 'Turret', beacon: 'Beacon', sensor: 'Sensor', mine: 'Mine', station: 'Station', generator: 'Generator', forcefield: 'Force field'};
const validPos = (pos) => Array.isArray(pos) && pos.length === 3 && pos.every(Number.isFinite);
const teamOf = (team) => Number.isInteger(team) && team >= 0 && team < 32 ? team : 0;
const distance = (a, b) => Math.hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);

export function sceneObjects(state) {
  if (!state) return [];
  const result = new Map();
  for (const o of Array.isArray(state.objects) ? state.objects.slice(0, 192) : []) {
    if (!o || !KINDS.has(o.kind) || !validPos(o.pos) ||
        !Number.isInteger(o.id) || o.id < 0 || o.id > 1023) continue;
    const key = 'ghost:' + o.id;
    result.set(key, { key, kind: o.kind, name: LABELS[o.kind], pos: o.pos,
                      team: teamOf(o.team), destroyed: o.destroyed === true });
  }
  // Authored live CTF knows its exact flags (including their carrier). The
  // replay object feed can only claim the flag item it actually decoded.
  for (const f of Array.isArray(state.flags) ? state.flags.slice(0, 32) : []) {
    if (!f || !validPos(f.pos) || typeof f.team !== 'number') continue;
    const team = teamOf(f.team);
    if (!team) continue;
    for (const [key, o] of result)
      if (o.kind === 'flag' && o.team === team) result.delete(key);
    const key = 'liveflag:' + team;
    result.set(key, { key, kind: 'flag', name: 'Flag', pos: f.pos, team,
                      destroyed: false, carrier: typeof f.carrier === 'string' ? f.carrier : null });
  }
  return [...result.values()];
}

// Configured flag stands are useful landmarks, but a map file's flag home
// never stands in for a recording's current flag. Other authored markers are
// still valid as landmarks unless the source already supplied that object.
export function commandObjects(authored, state) {
  const tracked = sceneObjects(state);
  const landmarks = authored.filter(o => validPos(o.pos) && o.kind !== 'flag' &&
    !tracked.some(t => t.kind === o.kind && distance(t.pos, o.pos) < 6));
  return [...landmarks, ...tracked];
}
