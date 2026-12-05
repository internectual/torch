import * as THREE from 'three';

// A sparse 3D heat volume: 16 m cells, four channels. Only cells with heat are drawn, as additive glow sprites.
const CELL = 16, CAP = 70000;
const RAMP = [[0, 0.0, 0.25, 0.55], [0.35, 0.1, 0.9, 0.95], [0.65, 1.0, 0.2, 0.75], [0.85, 1.0, 0.8, 0.2], [1, 1, 1, 1]];

function ramp(t, out) {
  for (let i = 1; i < RAMP.length; i++) {
    if (t <= RAMP[i][0]) {
      const a = RAMP[i - 1], b = RAMP[i], u = (t - a[0]) / (b[0] - a[0]);
      out[0] = a[1] + (b[1] - a[1]) * u; out[1] = a[2] + (b[2] - a[2]) * u; out[2] = a[3] + (b[3] - a[3]) * u;
      return;
    }
  }
  out[0] = out[1] = out[2] = 1;
}

export class Heat {
  constructor() {
    this.cells = new Map(); // key -> Float32Array(4): occupancy, speed, deaths, gaze
    this.channel = 0;
    this.group = new THREE.Group();
    const geo = new THREE.BufferGeometry();
    this.pos = new Float32Array(CAP * 3);
    this.col = new Float32Array(CAP * 3);
    this.size = new Float32Array(CAP);
    geo.setAttribute('position', new THREE.BufferAttribute(this.pos, 3));
    geo.setAttribute('color', new THREE.BufferAttribute(this.col, 3));
    geo.setAttribute('size', new THREE.BufferAttribute(this.size, 1));
    geo.setDrawRange(0, 0);
    const mat = new THREE.ShaderMaterial({
      transparent: true, depthWrite: false, blending: THREE.AdditiveBlending,
      uniforms: { scale: { value: 700 } },
      vertexShader: `attribute float size; attribute vec3 color; varying vec3 vC; uniform float scale;
        void main(){ vC=color; vec4 mv=modelViewMatrix*vec4(position,1.); gl_PointSize=size*scale/-mv.z; gl_Position=projectionMatrix*mv; }`,
      fragmentShader: `varying vec3 vC; void main(){ vec2 p=gl_PointCoord-.5; float d=length(p); if(d>.5) discard; float a=pow(1.-d*2.,1.6); gl_FragColor=vec4(vC*a,a); }`,
    });
    this.points = new THREE.Points(geo, mat);
    this.points.frustumCulled = false;
    this.group.add(this.points);
    this.geo = geo; this.mat = mat;
    this.max = 1;
  }
  clear() { this.cells.clear(); this.max = 1; this.update(); }
  setChannel(name) { this.channel = { occupancy: 0, speed: 1, deaths: 2, gaze: 3 }[name] ?? 0; }
  add(channel, x, y, z, amount = 1) {
    const key = ((Math.floor(x / CELL) + 512) * 1024 + (Math.floor(y / CELL) + 512)) * 256 + (Math.floor(z / CELL) + 32);
    let cell = this.cells.get(key);
    if (!cell) { cell = new Float32Array(4); this.cells.set(key, cell); }
    cell[channel] += amount;
  }
  static keyToWorld(key) {
    const zi = key % 256, rest = (key - zi) / 256, yi = rest % 1024, xi = (rest - yi) / 1024;
    return [(xi - 512 + 0.5) * CELL, (yi - 512 + 0.5) * CELL, (zi - 32 + 0.5) * CELL];
  }
  update(decay = 0.985) {
    const ch = this.channel;
    let max = 1e-6;
    for (const cell of this.cells.values()) { cell[0] *= decay; cell[1] *= decay; cell[3] *= decay; if (cell[2] > 0) cell[2] *= 0.999; if (cell[ch] > max) max = cell[ch]; }
    this.max += (max - this.max) * 0.3;
    const c = [0, 0, 0];
    let n = 0;
    const entries = [];
    for (const [key, cell] of this.cells) {
      const v = cell[ch];
      if (v < this.max * 0.02) { if (cell[0] + cell[1] + cell[2] + cell[3] < 1e-3) this.cells.delete(key); continue; }
      entries.push([key, v]);
    }
    if (entries.length > CAP) { entries.sort((a, b) => b[1] - a[1]); entries.length = CAP; }
    for (const [key, v] of entries) {
      const [x, y, z] = Heat.keyToWorld(key);
      const t = Math.min(1, Math.log1p(v) / Math.log1p(this.max));
      ramp(t, c);
      this.pos[n * 3] = x; this.pos[n * 3 + 1] = y; this.pos[n * 3 + 2] = z;
      const lum = 0.12 + 0.42 * t; this.col[n * 3] = c[0] * lum; this.col[n * 3 + 1] = c[1] * lum; this.col[n * 3 + 2] = c[2] * lum;
      this.size[n] = CELL * (0.35 + 0.8 * t);
      n++;
    }
    this.geo.setDrawRange(0, n);
    for (const a of ['position', 'color', 'size']) this.geo.attributes[a].needsUpdate = true;
  }
}
