import * as THREE from 'three';
import { OrbitControls } from 'three/addons/controls/OrbitControls.js';
import { EffectComposer } from 'three/addons/postprocessing/EffectComposer.js';
import { RenderPass } from 'three/addons/postprocessing/RenderPass.js';
import { UnrealBloomPass } from 'three/addons/postprocessing/UnrealBloomPass.js';
import { OutputPass } from 'three/addons/postprocessing/OutputPass.js';
import { createMatrixWorld, matrixView } from "./matrix.js";
import { Heat } from './heat.js';

export const TEAM_COLOR = { 1: 0xffb02e, 2: 0xff3d6a, 0: 0x19f5c6 };
const TRAIL = 260;

export function createWorld(canvas, store) {
  const renderer = new THREE.WebGLRenderer({ canvas, antialias: true, powerPreference: 'high-performance' });
  renderer.setPixelRatio(Math.min(window.devicePixelRatio, 2));
  const scene = new THREE.Scene();
  scene.background = new THREE.Color(0x02070a);
  scene.fog = new THREE.FogExp2(0x02070a, 0.00028);
  const camera = new THREE.PerspectiveCamera(55, 1, 1, 9000);
  camera.up.set(0, 0, 1);
  camera.position.set(0, -1500, 950);
  const controls = new OrbitControls(camera, canvas);
  controls.target.set(0, 0, 100);
  controls.enableDamping = true;
  controls.dampingFactor = 0.08;
  controls.maxDistance = 6000;

  // Command Circuit: a north-up orthographic camera looking straight down, pan and zoom only.
  const ortho = new THREE.OrthographicCamera(-1, 1, 1, -1, -5000, 8000);
  ortho.up.set(0, 1, 0);
  ortho.position.set(0, 0, 3000);
  const controlsO = new OrbitControls(ortho, canvas);
  controlsO.enableRotate = false; controlsO.screenSpacePanning = true; controlsO.enableDamping = true; controlsO.dampingFactor = 0.12;
  controlsO.mouseButtons = { LEFT: THREE.MOUSE.PAN, MIDDLE: THREE.MOUSE.DOLLY, RIGHT: THREE.MOUSE.PAN };
  controlsO.enabled = false;
  controlsO.minZoom = 0.5; controlsO.maxZoom = 40;
  const composer = new EffectComposer(renderer);
  const renderPass = new RenderPass(scene, camera);
  composer.addPass(renderPass);
  const bloom = new UnrealBloomPass(new THREE.Vector2(1, 1), 0.25, 0.4, 0.85);
  composer.addPass(bloom);
  composer.addPass(new OutputPass());
  const state = { bloom: true, terrain: 'solid', cam: 'orbit', worldOn: true, trails: true };

  // A faint ground grid so there is a sense of place before terrain arrives.
  const grid = new THREE.GridHelper(2048, 64, 0x0a3a40, 0x062329);
  grid.rotation.x = Math.PI / 2;
  grid.position.z = -2;
  scene.add(grid);

  const worldGroup = new THREE.Group();
  scene.add(worldGroup);
  const matrixWorld = createMatrixWorld(scene);
  const heat = new Heat();
  scene.add(heat.group);

  // ---- terrain & interiors ----
  let terrainMesh = null, terrainWire = null, interiorLines = null;
  let loadToken = 0, loadingMap = null, loadedMap = null;
  let extent = { x0: -1024, x1: 1024, y0: -1024, y1: 1024, z: 100 }; // the playable area (the mission's MissionArea when the aggregator knows it)
  let borderLine = null;       // the playable block (floor, walls, ceiling), see buildBorder
  let areaLive = null, mapCeiling = null, areaOn = true, terrainLo = 0, terrainHi = 100;
  function removeMapObjects(...objects) {
    const geometries = new Set();
    for (const o of objects) if (o) {
      worldGroup.remove(o);
      o.traverse(c => {
        if (c.geometry) geometries.add(c.geometry);
        c.material?.dispose();
      });
    }
    // Solid and wire share one heightfield geometry.
    for (const g of geometries) g.dispose();
  }
  async function loadMap(name) {
    if (name === loadingMap) return;
    loadingMap = name;
    const token = ++loadToken, base = `/map/${encodeURIComponent(name)}`;
    if (name !== loadedMap) {
      removeMapObjects(terrainMesh, terrainWire, interiorLines, borderLine);
      terrainMesh = terrainWire = interiorLines = borderLine = null;
      terrainLo = 0; terrainHi = 100;
      loadedMap = null;
    }
    try {
      const meta = await fetch(`${base}/info.json`);
      if (!meta.ok) throw new Error(`map info: ${meta.status}`);
      const info = await meta.json();
      if (token !== loadToken) return;
      let heights = null;
      if (info.terrain) {
        const response = await fetch(`${base}/terrain.bin`);
        if (!response.ok) throw new Error(`terrain: ${response.status}`);
        const buf = await response.arrayBuffer();
        if (token !== loadToken) return;
        if (buf.byteLength !== info.size * info.size * Uint16Array.BYTES_PER_ELEMENT) throw new Error('invalid terrain size');
        heights = new Uint16Array(buf);
      }
      // On a same-map refresh, keep drawing the old heightfield until its replacement is ready.
      setExtent(info);
      removeMapObjects(terrainMesh, terrainWire);
      terrainMesh = terrainWire = null;
      terrainLo = 0; terrainHi = 100;
      if (heights) buildTerrain(heights, info);
      loadedMap = name;
      buildBorder();
      const interiors = await fetch(`${base}/interiors.bin`);
      if (!interiors.ok) throw new Error(`interiors: ${interiors.status}`);
      const tri = await interiors.arrayBuffer();
      if (token !== loadToken) return;
      removeMapObjects(interiorLines);
      interiorLines = null;
      if (tri.byteLength >= 36) buildInteriors(new Float32Array(tri));
    } catch (e) {
      if (token === loadToken) console.warn('map load failed', e);
    } finally {
      if (token === loadToken) loadingMap = null;
    }
  }
  function setExtent(info) {
    const [ox, oy] = info.origin || [-1024, -1024], span = (info.size || 256) * (info.square || 8);
    mapCeiling = info.ceiling || null; // [flightCeiling, range] from the mission file; the live values from the server replace them (setArea)
    const a = info.area; // [x, y, width, height] of the MissionArea (Torque lists the corner and extent)
    extent = a ? { x0: a[0], x1: a[0] + a[2], y0: a[1], y1: a[1] + a[3], z: 100 } : { x0: ox, x1: ox + span, y0: oy, y1: oy + span, z: 100 };
  }
  // The playable area as a block, like the grid the game shows when you leave it: floor outline, four walls (a faint sheet and a grid), and the flight ceiling as a plane with its
  // range band above it. The numbers come live from the server's MissionArea ghost (areaLive), else from the mission file; with no ceiling declared a dim lid is drawn.
  function buildBorder() {
    if (borderLine) { removeMapObjects(borderLine); borderLine = null; }
    const a = areaLive ? { x0: areaLive.x, x1: areaLive.x + areaLive.w, y0: areaLive.y, y1: areaLive.y + areaLive.h, ceiling: areaLive.ceiling, range: areaLive.ceiling_range }
                       : { x0: extent.x0, x1: extent.x1, y0: extent.y0, y1: extent.y1, ceiling: mapCeiling?.[0] || 0, range: mapCeiling?.[1] || 0 };
    const declared = a.ceiling > 0, z0 = terrainLo, top = declared ? a.ceiling : terrainHi + 250;
    if (!(top > z0)) return;
    const grp = new THREE.Group();
    const lines = (pts, color, opacity) => { const o = new THREE.LineSegments(new THREE.BufferGeometry().setFromPoints(pts), new THREE.LineBasicMaterial({ color, transparent: true, opacity, depthWrite: false })); o.frustumCulled = false; grp.add(o); };
    const V = (x, y, z) => new THREE.Vector3(x, y, z);
    const corners = [[a.x0, a.y0], [a.x1, a.y0], [a.x1, a.y1], [a.x0, a.y1]];
    const wall = [], ring = [];
    const step = 64;
    for (let i = 0; i < 4; i++) {
      const [ax, ay] = corners[i], [bx, by] = corners[(i + 1) % 4], len = Math.hypot(bx - ax, by - ay), n = Math.max(1, Math.round(len / step));
      for (let k = 0; k <= n; k++) { const x = ax + (bx - ax) * k / n, y = ay + (by - ay) * k / n; wall.push(V(x, y, z0), V(x, y, top)); }   // vertical grid lines
      for (let z = z0 + step; z < top; z += step) wall.push(V(ax, ay, z), V(bx, by, z));                                                       // horizontal grid lines
      ring.push(V(ax, ay, z0), V(bx, by, z0));                                                                                                 // floor outline
    }
    lines(wall, 0x19f5c6, declared ? 0.12 : 0.05);
    lines(ring, 0x19f5c6, 0.4);
    const lid = [], lidGrid = [];
    for (let i = 0; i < 4; i++) { const [ax, ay] = corners[i], [bx, by] = corners[(i + 1) % 4]; lid.push(V(ax, ay, top), V(bx, by, top)); }
    for (let x = Math.ceil(a.x0 / 128) * 128; x < a.x1; x += 128) lidGrid.push(V(x, a.y0, top), V(x, a.y1, top));
    for (let y = Math.ceil(a.y0 / 128) * 128; y < a.y1; y += 128) lidGrid.push(V(a.x0, y, top), V(a.x1, y, top));
    lines(lid, 0xffc24a, declared ? 0.7 : 0.18);
    lines(lidGrid, 0xffc24a, declared ? 0.12 : 0.04);
    if (declared && a.range > 0) { // beyond ceiling + range the effect is complete: a second outline, pink
      const far = []; for (let i = 0; i < 4; i++) { const [ax, ay] = corners[i], [bx, by] = corners[(i + 1) % 4]; far.push(V(ax, ay, top + a.range), V(bx, by, top + a.range)); }
      lines(far, 0xff3da8, 0.45);
    }
    // a faint sheet on each wall so the volume reads as a block
    const quad = [], idx = [];
    corners.forEach(([x, y], i) => { const [nx, ny] = corners[(i + 1) % 4]; const o = quad.length / 3; quad.push(x, y, z0, nx, ny, z0, nx, ny, top, x, y, top); idx.push(o, o + 1, o + 2, o, o + 2, o + 3); });
    const sheet = new THREE.BufferGeometry(); sheet.setAttribute('position', new THREE.Float32BufferAttribute(quad, 3)); sheet.setIndex(idx);
    grp.add(new THREE.Mesh(sheet, new THREE.MeshBasicMaterial({ color: 0x19f5c6, transparent: true, opacity: declared ? 0.03 : 0.012, side: THREE.DoubleSide, depthWrite: false })));
    borderLine = grp; borderLine.visible = areaOn;
    worldGroup.add(borderLine);
  }
  function buildTerrain(h, info) {
    const N = info.size, sq = info.square, [ox, oy] = info.origin, hs = info.height_scale;
    const pos = new Float32Array(N * N * 3), col = new Float32Array(N * N * 3);
    let lo = 1e9, hi = -1e9;
    for (let i = 0; i < N * N; i++) { const z = h[i] * hs; if (z < lo) lo = z; if (z > hi) hi = z; }
    for (let r = 0; r < N; r++) for (let c = 0; c < N; c++) {
      const i = r * N + c; pos[i * 3] = ox + c * sq + 1024 * 0; pos[i * 3 + 1] = oy + r * sq; pos[i * 3 + 2] = h[i] * hs;
    }
    // block origin: grid index (col,row) -> x=(col-128)*8, y=(row-128)*8, which is ox + col*sq with ox=-1024
    const idx = new Uint32Array((N - 1) * (N - 1) * 6);
    let k = 0;
    for (let r = 0; r < N - 1; r++) for (let c = 0; c < N - 1; c++) {
      const a = r * N + c, b = a + 1, d = a + N, e = d + 1;
      if (((c ^ r) & 1) === 0) { idx.set([a, b, e, a, e, d], k); } else { idx.set([a, b, d, b, e, d], k); }
      k += 6;
    }
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.BufferAttribute(pos, 3));
    geo.setIndex(new THREE.BufferAttribute(idx, 1));
    geo.computeVertexNormals();
    const nrm = geo.attributes.normal.array;
    const light = new THREE.Vector3(-0.4, -0.5, 0.8).normalize();
    for (let i = 0; i < N * N; i++) {
      const t = (pos[i * 3 + 2] - lo) / Math.max(1, hi - lo);
      const shade = 0.25 + 0.75 * Math.max(0, nrm[i * 3] * light.x + nrm[i * 3 + 1] * light.y + nrm[i * 3 + 2] * light.z);
      col[i * 3] = (0.002 + 0.02 * t) * shade; col[i * 3 + 1] = (0.012 + 0.10 * t) * shade; col[i * 3 + 2] = (0.018 + 0.09 * t) * shade;
    }
    geo.setAttribute('color', new THREE.BufferAttribute(col, 3));
    extent.z = lo + (hi - lo) * 0.35; terrainLo = lo; terrainHi = hi;
    terrainMesh = new THREE.Mesh(geo, new THREE.MeshBasicMaterial({ vertexColors: true, polygonOffset: true, polygonOffsetFactor: 1, polygonOffsetUnits: 1 }));
    terrainWire = new THREE.Mesh(geo, new THREE.MeshBasicMaterial({ color: 0x19f5c6, wireframe: true, transparent: true, opacity: 0.16, blending: THREE.AdditiveBlending, depthWrite: false }));
    // Set visibility before attachment: interiors load asynchronously and may be slow or absent.
    applyTerrainMode();
    worldGroup.add(terrainMesh, terrainWire);
  }
  function buildInteriors(f) {
    const tris = Math.floor(f.length / 9);
    const lines = new Float32Array(tris * 18);
    for (let t = 0; t < tris; t++) {
      const p = t * 9, q = t * 18;
      lines.set([f[p], f[p + 1], f[p + 2], f[p + 3], f[p + 4], f[p + 5], f[p + 3], f[p + 4], f[p + 5], f[p + 6], f[p + 7], f[p + 8], f[p + 6], f[p + 7], f[p + 8], f[p], f[p + 1], f[p + 2]], q);
    }
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.BufferAttribute(lines, 3));
    interiorLines = new THREE.LineSegments(geo, new THREE.LineBasicMaterial({ color: 0xc0287a, transparent: true, opacity: 0.2, blending: THREE.AdditiveBlending, depthWrite: false }));
    worldGroup.add(interiorLines);
  }
  function applyTerrainMode() {
    if (terrainMesh) { terrainMesh.visible = state.terrain === 'solid' || state.cam === 'command'; terrainMesh.material.color.setScalar(state.cam === 'command' ? 7 : 1); }
    if (terrainWire) { terrainWire.visible = state.terrain === 'wire' && state.cam !== 'command'; terrainWire.material.opacity = 0.09; }
  }

  // ---- entities ----
  const entities = new Map(); // name -> {group, core, beam, trail, pos(display), target, yaw}
  const PLAYER_DOT_RADIUS = 1.1, HALO_SIZE = 5.5, HALO_OPACITY = 0.065;
  const glowTex = (() => {
    const c = document.createElement('canvas'); c.width = c.height = 64;
    const g = c.getContext('2d'); const grd = g.createRadialGradient(32, 32, 0, 32, 32, 32);
    grd.addColorStop(0, 'rgba(255,255,255,1)'); grd.addColorStop(0.25, 'rgba(255,255,255,.5)'); grd.addColorStop(1, 'rgba(255,255,255,0)');
    g.fillStyle = grd; g.fillRect(0, 0, 64, 64); return new THREE.CanvasTexture(c);
  })();
  function makeEntity(name, color, cameraMarker = false) {
    const group = new THREE.Group();
    const core = new THREE.Mesh(cameraMarker ? new THREE.BoxGeometry(7, 9, 6) : new THREE.SphereGeometry(PLAYER_DOT_RADIUS, 8, 6), new THREE.MeshBasicMaterial({ color }));
    const halo = new THREE.Sprite(new THREE.SpriteMaterial({ map: glowTex, color, blending: THREE.AdditiveBlending, depthWrite: false, transparent: true, opacity: HALO_OPACITY })); // a faint radiance, not a lamp
    halo.scale.set(HALO_SIZE, HALO_SIZE, 1);
    const beamGeo = new THREE.BufferGeometry().setFromPoints([new THREE.Vector3(0, 0, 0), new THREE.Vector3(0, 0, -400)]);
    const beam = new THREE.Line(beamGeo, new THREE.LineBasicMaterial({ color, transparent: true, opacity: 0.055, blending: THREE.AdditiveBlending }));
    const heading = new THREE.Line(new THREE.BufferGeometry().setFromPoints([new THREE.Vector3(), new THREE.Vector3(0, 56, 0)]),
      new THREE.LineBasicMaterial({ color: 0xe4ffff, transparent: true, opacity: 0.76, blending: THREE.AdditiveBlending }));
    if (!cameraMarker) heading.position.z = 1.6;
    if (cameraMarker) {
      const y = 27, w = 10, h = 6;
      const p = [new THREE.Vector3(-w, y, -h), new THREE.Vector3(w, y, -h),
                 new THREE.Vector3(w, y, h), new THREE.Vector3(-w, y, h)];
      const origin = new THREE.Vector3();
      const verts = p.flatMap((v, i) => [origin, v, v, p[(i + 1) % 4]]);
      heading.geometry.dispose();
      // Put the frustum in the heading's local orientation.
      heading.add(new THREE.LineSegments(new THREE.BufferGeometry().setFromPoints(verts),
        new THREE.LineBasicMaterial({ color, transparent: true, opacity: 0.9 })));
      heading.geometry = new THREE.BufferGeometry();
      beam.visible = false;
    }
    group.add(core, halo, beam, heading);
    const tpos = new Float32Array(TRAIL * 3), tcol = new Float32Array(TRAIL * 3);
    const tgeo = new THREE.BufferGeometry();
    tgeo.setAttribute('position', new THREE.BufferAttribute(tpos, 3));
    tgeo.setAttribute('color', new THREE.BufferAttribute(tcol, 3));
    tgeo.setDrawRange(0, 0);
    const trail = new THREE.Line(tgeo, new THREE.LineBasicMaterial({ vertexColors: true, transparent: true, blending: THREE.AdditiveBlending, depthWrite: false }));
    trail.frustumCulled = false;
    scene.add(group, trail);
    const e = { name, group, core, halo, heading, trail, cameraMarker, pitch: 0, tpitch: 0, tpos, tcol, tn: 0, color: new THREE.Color(color), pos: new THREE.Vector3(NaN, 0, 0), target: new THREE.Vector3(), yaw: 0, tyaw: 0, last: new THREE.Vector3(1e9, 0, 0), seen: 0 };
    entities.set(name, e);
    return e;
  }
  function setEntity(name, team, pos, yaw, spectator, pitch) {
    let e = entities.get(name) || makeEntity(name, spectator ? 0x65aaff : TEAM_COLOR[team] ?? TEAM_COLOR[0], !!spectator);
    if (spectator) pitch = spectator.pitch;
    e.heading.visible = Number.isFinite(yaw);
    e.tpitch = Number.isFinite(pitch) ? pitch : 0;
    e.target.set(pos[0], pos[1], pos[2]); e.tyaw = Number.isFinite(yaw) ? yaw : 0; e.seen = performance.now();
    if (Number.isNaN(e.pos.x)) { e.pos.copy(e.target); e.yaw = e.tyaw; e.pitch = e.tpitch; }
    if (e.target.distanceTo(e.last) > 3) {
      e.last.copy(e.target);
      if (e.tn === TRAIL) { e.tpos.copyWithin(0, 3); e.tn--; }
      e.tpos.set([pos[0], pos[1], pos[2]], e.tn * 3); e.tn++;
    }
    return e;
  }
  function removeEntity(name, e) {
    scene.remove(e.group, e.trail);
    for (const object of [e.group, e.trail]) object.traverse((node) => {
      node.geometry?.dispose();
      node.material?.dispose();
    });
    entities.delete(name);
    labelEls.get(name)?.remove(); labelEls.delete(name);
  }
  function retainReplayCameras(keys) {
    for (const [name, e] of entities) if (e.cameraMarker && !keys.has(name)) removeEntity(name, e);
  }
  function setSnapshotMarker(name, pos, cycle, yaw, pitch, recordedPlayer = null) {
    const e = setEntity(name, recordedPlayer?.team ?? 0, pos, yaw, null, pitch);
    if (recordedPlayer) {
      e.color.setHex(recordedPlayer.recorder ? 0xffd36a : TEAM_COLOR[recordedPlayer.team] ?? TEAM_COLOR[0]);
      e.core.material.color.copy(e.color);
      e.halo.material.color.copy(e.color);
    }
    if (e.snapshotCycle !== cycle) {
      e.snapshotCycle = cycle;
      e.pos.copy(e.target); // rewinding a bounded legacy preview is not a player's motion
      e.yaw = e.tyaw; e.pitch = e.tpitch;
      e.tn = 0;
    }
    e.snapshotMarker = true;
  }
  function retainSnapshotMarkers(keys) {
    for (const [name, e] of entities) if (e.snapshotMarker && !keys.has(name)) removeEntity(name, e);
  }
  function updateTrail(e) {
    for (let i = 0; i < e.tn; i++) { const f = (i / Math.max(1, e.tn - 1)) ** 1.5; e.tcol[i * 3] = e.color.r * f; e.tcol[i * 3 + 1] = e.color.g * f; e.tcol[i * 3 + 2] = e.color.b * f; }
    e.trail.geometry.setDrawRange(0, e.tn);
    e.trail.geometry.attributes.position.needsUpdate = true; e.trail.geometry.attributes.color.needsUpdate = true;
  }

  // ---- scoped game objects, independent of the player/heat layers ----
  const objectMarkers = new Map();
  const objectGroup = new THREE.Group();
  scene.add(objectGroup);
  const objectColors = {
    flag: 0xf5f2b8, turret: 0xe18a61, beacon: 0xfbd964, sensor: 0x77c7ff,
    mine: 0xf596b7, station: 0x81e3ad, generator: 0xc8a6fa, forcefield: 0x8de2e2,
  };
  function createObjectMarker(o) {
    const color = (o.team === 1 || o.team === 2) ? TEAM_COLOR[o.team] : objectColors[o.kind];
    const group = new THREE.Group();
    const material = new THREE.MeshBasicMaterial({
      color, transparent: true, opacity: o.destroyed ? 0.25 : 0.92, side: THREE.DoubleSide,
    });
    const mesh = (geometry, z) => {
      const m = new THREE.Mesh(geometry, material);
      m.position.z = z; group.add(m); return m;
    };
    if (o.kind === 'flag') {
      mesh(new THREE.CylinderGeometry(0.65, 0.65, 24, 8), 12).rotation.x = Math.PI / 2;
      const pennant = new THREE.Shape();
      pennant.moveTo(0, 0); pennant.lineTo(14, -4); pennant.lineTo(0, -8); pennant.closePath();
      mesh(new THREE.ShapeGeometry(pennant), 24).rotation.x = Math.PI / 2;
    } else if (o.kind === 'turret') {
      mesh(new THREE.CylinderGeometry(2.8, 4, 4, 8), 2).rotation.x = Math.PI / 2;
      const barrel = mesh(new THREE.BoxGeometry(2, 8, 2), 5); barrel.position.y = 2;
    } else if (o.kind === 'beacon') {
      mesh(new THREE.OctahedronGeometry(3.5, 0), 4);
    } else if (o.kind === 'sensor') {
      mesh(new THREE.RingGeometry(3.7, 4.5, 16), 2);
      mesh(new THREE.SphereGeometry(1.8, 8, 6), 2.3);
    } else if (o.kind === 'mine') {
      mesh(new THREE.CylinderGeometry(2, 3, 1.2, 8), 1.1).rotation.x = Math.PI / 2;
    } else if (o.kind === 'station') {
      mesh(new THREE.BoxGeometry(6, 4, 4), 2);
    } else if (o.kind === 'generator') {
      mesh(new THREE.BoxGeometry(5, 5, 5), 2.5).rotation.z = Math.PI / 4;
    } else {
      mesh(new THREE.BoxGeometry(8, 1, 5), 2.5);
    }
    objectGroup.add(group);
    return { group, material, kind: o.kind, team: o.team };
  }
  function removeObjectMarker(key, marker) {
    objectGroup.remove(marker.group);
    marker.group.traverse(m => m.geometry?.dispose());
    marker.material.dispose();
    objectMarkers.delete(key);
  }
  function setWorldObjects(objects) {
    const seen = new Set();
    for (const o of objects) {
      seen.add(o.key);
      let marker = objectMarkers.get(o.key);
      if (marker && (marker.kind !== o.kind || marker.team !== o.team)) {
        removeObjectMarker(o.key, marker);
        marker = null;
      }
      if (!marker) { marker = createObjectMarker(o); objectMarkers.set(o.key, marker); }
      marker.group.position.set(...o.pos);
      marker.material.opacity = o.destroyed ? 0.25 : 0.92;
    }
    for (const [key, marker] of objectMarkers)
      if (!seen.has(key)) removeObjectMarker(key, marker);
  }

  // ---- per-frame ----
  let time = 0;
  function frame(dt, selectedName, viewer) {
    const environment = matrixView(store.server, viewer);
    const inMatrix = Boolean(store.server?.matrix_environment);
    worldGroup.visible = state.worldOn && !inMatrix;
    grid.visible = !inMatrix && state.worldOn;
    time += dt;
    const k = 1 - Math.exp(-dt * 9);
    for (const e of entities.values()) {
      const stale = performance.now() - e.seen > 6000;
      e.group.visible = !stale && state.worldOn && state.cam !== 'command' && state.cam !== 'observer'; // in the Command Circuit units are drawn as map icons
      e.trail.visible = !stale && state.worldOn && state.trails && state.cam !== 'observer';
      if (stale) continue;
      e.pos.lerp(e.target, k);
      let dy = e.tyaw - e.yaw; dy = Math.atan2(Math.sin(dy), Math.cos(dy)); e.yaw += dy * k;
      e.group.position.copy(e.pos);
      e.core.rotation.z = e.cameraMarker ? -e.yaw : time * 1.6;
      e.pitch += (e.tpitch - e.pitch) * k;
      e.heading.rotation.set(-e.pitch, 0, -e.yaw, 'ZYX'); // yaw 0 faces +Y; positive yaw toward +X; positive pitch looks down
      const pulse = 1 + 0.12 * Math.sin(time * 5 + e.name.length);
      e.halo.scale.setScalar(HALO_SIZE * pulse * (e.name === selectedName ? 1.25 : 1));
      updateTrail(e);
    }
    objectGroup.visible = state.worldOn && state.cam !== 'command';
    heat.mat.uniforms.scale.value = canvas.clientHeight * 0.9;
    // camera
    const sel = entities.get(selectedName);
    if ((state.cam === 'follow' || state.cam === 'chase') && sel && !Number.isNaN(sel.pos.x)) {
      if (reframe) { reframe = false; camera.position.set(sel.pos.x, sel.pos.y - 260, sel.pos.z + 150); controls.target.copy(sel.pos); }
      if (state.cam === 'follow') {
        const d = controls.target.clone().sub(camera.position);
        controls.target.lerp(sel.pos, 1 - Math.exp(-dt * 3));
        camera.position.lerp(controls.target.clone().sub(d), 1 - Math.exp(-dt * 3));
      } else {
        const want = new THREE.Vector3();
        want.set(sel.pos.x - Math.sin(sel.yaw) * 140, sel.pos.y - Math.cos(sel.yaw) * 140, sel.pos.z + 60);
        camera.position.lerp(want, 1 - Math.exp(-dt * 3));
        controls.target.lerp(sel.pos, 1 - Math.exp(-dt * 6));
      }
    } else if (state.cam === 'observer' && sel && viewer?.observer) {
      camera.position.copy(sel.pos);
      const cp = Math.cos(sel.pitch);
      controls.target.set(sel.pos.x + Math.sin(sel.yaw)*cp*100,
        sel.pos.y + Math.cos(sel.yaw)*cp*100,sel.pos.z-Math.sin(sel.pitch)*100);
      camera.lookAt(controls.target);
    } else if (state.cam === 'observer' && environment?.platform) {
      const [x,y,z] = environment.platform;
      camera.position.set(x,y-38,z+24);
      camera.lookAt(x,y+20,z-12);
    } else if (state.cam === 'freeview') {
      stepFree(dt);
    } else if (state.cam === 'orbit' && !userDragging) {
      // a slow drift so a still scene never looks dead
      const a = dt * 0.03, c = Math.cos(a), s = Math.sin(a);
      const dx = camera.position.x - controls.target.x, dy = camera.position.y - controls.target.y;
      camera.position.x = controls.target.x + dx * c - dy * s; camera.position.y = controls.target.y + dx * s + dy * c;
    }
    const wantedFov = state.cam === 'observer' ? 2 * Math.atan(1 / camera.aspect) * 180 / Math.PI : 55;
    if (camera.fov !== wantedFov) { camera.fov = wantedFov; camera.updateProjectionMatrix(); }
    matrixWorld.update(state.worldOn ? environment : null, viewer, camera, state.cam === 'command', state.terrain);
    if (state.cam === 'command') {
      controlsO.update();
      renderer.render(scene, ortho);
      return;
    }
    if (state.cam !== 'observer') controls.update();
    if (state.bloom && !inMatrix) composer.render(); else renderer.render(scene, camera);
  }
  let userDragging = false, reframe = false;
  controls.addEventListener('start', () => { userDragging = true; });
  controls.addEventListener('end', () => { setTimeout(() => { userDragging = false; }, 4000); });

  // Freeview: a free-fly camera. WASD move along the view, Q/E down/up, Shift 4x, left-drag looks, the wheel sets the speed. Orbit controls are off in this mode.
  const free = { yaw: 0, pitch: 0, speed: 80, keys: new Set(), drag: false, lx: 0, ly: 0 };
  const typing = () => ['INPUT', 'SELECT', 'TEXTAREA'].includes(document.activeElement?.tagName);
  function freeDir() { return new THREE.Vector3(Math.cos(free.pitch) * Math.sin(free.yaw), Math.cos(free.pitch) * Math.cos(free.yaw), Math.sin(free.pitch)); }
  function stepFree(dt) {
    const dir = freeDir(), right = new THREE.Vector3(Math.cos(free.yaw), -Math.sin(free.yaw), 0), v = new THREE.Vector3(), k = free.keys;
    if (k.has('KeyW')) v.add(dir);
    if (k.has('KeyS')) v.sub(dir);
    if (k.has('KeyD')) v.add(right);
    if (k.has('KeyA')) v.sub(right);
    if (k.has('KeyE')) v.z += 1;
    if (k.has('KeyQ')) v.z -= 1;
    if (v.lengthSq() > 0) camera.position.addScaledVector(v.normalize(), free.speed * (k.has('ShiftLeft') || k.has('ShiftRight') ? 4 : 1) * dt);
    controls.target.copy(camera.position).addScaledVector(dir, 100);
  }
  window.addEventListener('keydown', (e) => { if (state.cam === 'freeview' && !typing() && !e.ctrlKey && !e.metaKey && !e.altKey) free.keys.add(e.code); });
  window.addEventListener('keyup', (e) => { free.keys.delete(e.code); });
  window.addEventListener('blur', () => free.keys.clear());
  canvas.addEventListener('pointerdown', (e) => { if (state.cam === 'freeview' && e.button === 0) { free.drag = true; free.lx = e.clientX; free.ly = e.clientY; canvas.setPointerCapture?.(e.pointerId); } });
  canvas.addEventListener('pointermove', (e) => {
    if (!free.drag || state.cam !== 'freeview') return;
    free.yaw += (e.clientX - free.lx) * 0.004; free.pitch = Math.max(-1.5, Math.min(1.5, free.pitch - (e.clientY - free.ly) * 0.004));
    free.lx = e.clientX; free.ly = e.clientY;
  });
  canvas.addEventListener('pointerup', () => { free.drag = false; });
  canvas.addEventListener('wheel', (e) => { if (state.cam === 'freeview') free.speed = Math.max(5, Math.min(3000, free.speed * Math.exp(-e.deltaY * 0.001))); }, { passive: true });

  function resize() {
    const w = window.innerWidth, h = window.innerHeight;
    renderer.setSize(w, h, false); composer.setSize(w, h); camera.aspect = w / h; camera.updateProjectionMatrix();
    sizeOrtho();
  }
  // The orthographic frustum shows the whole playable area (height-fitted) at zoom 1; wheel zoom changes ortho.zoom.
  function sizeOrtho() {
    const w = window.innerWidth, h = window.innerHeight;
    const half = Math.max(extent.y1 - extent.y0, (extent.x1 - extent.x0) * h / w) / 2 * 1.08;
    ortho.left = -half * w / h; ortho.right = half * w / h; ortho.top = half; ortho.bottom = -half;
    ortho.updateProjectionMatrix();
  }
  function commandHome() {
    ortho.zoom = 1; controlsO.target.set((extent.x0 + extent.x1) / 2, (extent.y0 + extent.y1) / 2, 0); ortho.position.set(controlsO.target.x, controlsO.target.y, 3000);
    sizeOrtho(); controlsO.update();
  }
  // screen <-> world for the map overlay (valid in the Command Circuit, whose camera looks straight down)
  function mapToScreen(x, y) { tmp.set(x, y, 0).project(ortho); return [(tmp.x * 0.5 + 0.5) * window.innerWidth, (-tmp.y * 0.5 + 0.5) * window.innerHeight]; }
  function screenToMap(px, py) { tmp.set(px / window.innerWidth * 2 - 1, -(py / window.innerHeight) * 2 + 1, 0).unproject(ortho); return [tmp.x, tmp.y]; }
  function metersToPixels() { return window.innerHeight / ((ortho.top - ortho.bottom) / ortho.zoom); }
  window.addEventListener('resize', resize); resize();

  const labelEls = new Map();
  const tmp = new THREE.Vector3();
  function updateLabels(host, viewers) {
    const seen = new Set();
    for (const v of viewers) {
      const key = v.key || v.name;
      const e = entities.get(key);
      if (!e || Number.isNaN(e.pos.x) || !state.worldOn) continue;
      tmp.copy(e.pos); tmp.z += 14; tmp.project(state.cam === 'command' ? ortho : camera);
      if (tmp.z > 1 || tmp.z < -1 || Math.abs(tmp.x) > 1.1 || Math.abs(tmp.y) > 1.1) continue;
      let el = labelEls.get(key);
      if (!el) { el = document.createElement('div'); el.className = 'label'; el.innerHTML = '<div class="nm"></div><div class="lb"><i></i></div>'; host.appendChild(el); labelEls.set(key, el); }
      el.style.left = `${(tmp.x * 0.5 + 0.5) * window.innerWidth}px`; el.style.top = `${(-tmp.y * 0.5 + 0.5) * window.innerHeight}px`;
      el.firstChild.textContent = `${v.name}${v.observer ? ' · camera' : v.talking ? ' ♪' : ''}`;
      el.querySelector('.lb').hidden = !!(v.observer || v.snapshot);
      el.querySelector('i').style.width = `${Math.max(0, Math.min(100, v.health ?? 100))}%`;
      el.classList.toggle('dead', !!v.dead);
      el.style.display = '';
      seen.add(key);
    }
    for (const [name, el] of labelEls) if (!seen.has(name)) el.style.display = 'none';
  }

  // ---- compass: N/E/S/W on the edges of the playable area (+Y north, +X east), clamped to the screen so they stay readable ----
  const compassEls = [];
  const compassPoints = () => {
    const { x0, x1, y0, y1, z } = extent, mx = (x0 + x1) / 2, my = (y0 + y1) / 2;
    return [['N', mx, y1, z, 'n'], ['E', x1, my, z, 'e'], ['S', mx, y0, z, 's'], ['W', x0, my, z, 'w']];
  };
  function updateCompass(host) {
    if (!compassEls.length) for (const [letter, , , , cls] of compassPoints()) {
      const el = document.createElement('div'); el.className = `compass ${cls}`; el.textContent = letter; host.appendChild(el); compassEls.push(el);
    }
    const W = window.innerWidth, H = window.innerHeight, margin = 36;
    compassPoints().forEach(([, x, y, z], i) => {
      const el = compassEls[i];
      tmp.set(x, y, z).project(state.cam === 'command' ? ortho : camera);
      let sx = tmp.x, sy = tmp.y;
      if (tmp.z > 1) { sx = -sx; sy = -sy; } // behind the camera: it points the other way
      // clamp into the viewport along the line from the centre, so the letter sits on the screen edge nearest the real one
      const px = (sx * 0.5 + 0.5) * W, py = (-sy * 0.5 + 0.5) * H;
      const cx = W / 2, cy = H / 2, dx = px - cx, dy = py - cy;
      const k = Math.min(1, (W / 2 - margin) / Math.max(1e-6, Math.abs(dx)), (H / 2 - margin) / Math.max(1e-6, Math.abs(dy)));
      el.style.left = `${cx + dx * k}px`; el.style.top = `${cy + dy * k}px`;
      el.style.opacity = state.worldOn ? (k < 1 ? '0.55' : '1') : '0';
    });
  }

  // Drop everything that belonged to the previous map/match.
  function reset() {
    areaLive = null;
    for (const [name, e] of entities) removeEntity(name, e);
    setWorldObjects([]);
    for (const el of labelEls.values()) el.remove();
    labelEls.clear();
    heat.clear();
  }

  return {
    reset, updateCompass, updateLabels, heat, entities, loadMap, setEntity, retainReplayCameras, setSnapshotMarker, retainSnapshotMarkers, setWorldObjects, objectMarkers, frame, state, bloom, camera,
    setTerrain(mode) { state.terrain = mode; applyTerrainMode(); },
    openView() {
      const area = store.server?.area;
      const { x0, x1, y0, y1, z } = extent;
      const useArea = area && [area.x, area.y, area.w, area.h].every(Number.isFinite) && area.w > 0 && area.h > 0;
      const x = useArea ? area.x + area.w / 2 : (x0 + x1) / 2;
      const y = useArea ? area.y + area.h / 2 : (y0 + y1) / 2;
      const span = useArea ? Math.max(area.w, area.h) : Math.max(x1 - x0, y1 - y0);
      const distance = Math.max(450, Math.min(3200, span * .73));
      controls.target.set(x, y, z);
      camera.position.set(x, y - distance, z + distance * .58);
      camera.lookAt(controls.target);
      controls.update();
    },
    setCam(mode) {
      const was = state.cam;
      if (mode === 'freeview' && was !== 'freeview') { // start from where the camera is looking now
        const d = controls.target.clone().sub(camera.position).normalize();
        free.yaw = Math.atan2(d.x, d.y); free.pitch = Math.asin(Math.max(-1, Math.min(1, d.z))); free.keys.clear();
      }
      if (was === 'freeview' && mode !== 'freeview') { controls.target.copy(camera.position).addScaledVector(freeDir(), 200); free.keys.clear(); free.drag = false; }
      state.cam = mode; reframe = mode !== 'orbit' && mode !== 'command' && mode !== 'freeview';
      const cmd = mode === 'command';
      controls.enabled = !cmd && mode !== 'freeview' && mode !== 'observer'; controlsO.enabled = cmd;
      grid.visible = state.worldOn && !cmd;
      applyTerrainMode();
      if (cmd && was !== 'command') { sizeOrtho(); commandHome(); }
    },
    command: { ortho, controls: controlsO, mapToScreen, screenToMap, metersToPixels, home: commandHome, extent: () => extent, isOn: () => state.cam === 'command' },
    setBloom(on) { state.bloom = on; },
    setTrails(on) { state.trails = on; },
    setArea(a) { areaLive = a; if (terrainMesh) buildBorder(); },
    setAreaVisible(on) { areaOn = on; if (borderLine) borderLine.visible = on; },
    setGlow(v) { bloom.strength = Math.max(0, Math.min(1.5, v)); },
    setWorldVisible(on) { state.worldOn = on; worldGroup.visible = on; grid.visible = on; objectGroup.visible = on && state.cam !== 'command'; },
  };
}
