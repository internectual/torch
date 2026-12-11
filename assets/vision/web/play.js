// Torch web player: replays the game's OpenGL canvas stream on WebGL2 and sends keyboard
// and mouse input back. The stream format is src/vision/gl_proto.h (ops in gl_ops.js).
import { GL_OPS } from './gl_ops.js';

const $ = (id) => document.getElementById(id);
const canvas = $('c'), hud = $('hud'), msg = $('msg'), hint = $('hint');
const gl = canvas.getContext('webgl2', { antialias: false, alpha: false, depth: true, stencil: true, preserveDrawingBuffer: true, powerPreference: 'high-performance' });
if (!gl) { hud.textContent = 'WebGL2 is not available in this browser'; throw new Error('no WebGL2'); }

const DEBUG = new URLSearchParams(location.search).has('debug');
let debugBudget = 60;
const OPS = new Map(GL_OPS.map(([id, name, sig, res]) => [id, { name, sig, res }]));
const GL = (n) => gl[n];
const anisotropy = gl.getExtension('EXT_texture_filter_anisotropic');
gl.getExtension('EXT_color_buffer_float');
gl.getExtension('EXT_color_buffer_half_float');
gl.getExtension('OES_texture_float_linear');
gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
const SCRATCH_UNIT = Math.min(31, gl.getParameter(gl.MAX_COMBINED_TEXTURE_IMAGE_UNITS) - 1);

// ---- the mirror's objects, by the native ids torch uses ---------------------------------
const texInfo = new Map();
const snapshotTextureData = new Map();
let snapshotTextureBytes = 0;
const snapshotTextureBudget = 32 * 1024 * 1024;
function clearSnapshotTextures() {
    snapshotTextureData.clear();
    snapshotTextureBytes = 0;
}
const tex = new Map(), buf = new Map(), vao = new Map(), fbo = new Map(), rbo = new Map(), smp = new Map(), shd = new Map(), prg = new Map();
const cur = { unit: 0, elem0: null, vao: null, array: null, drawFbo: null, readFbo: null, program: null, rbo: null };
let suppress = false;
const warned = new Set();
const warn = (key, text) => { if (!warned.has(key)) { warned.add(key); console.warn('torch player:', text); } };
const stats = { frames: 0, ops: 0, bytes: 0, glErrors: 0, textureReferences: 0, textureEvictions: 0 };

const T2D = 0x0DE1, TCUBE = 0x8513;
const obj = (map, id) => (id ? map.get(id) || null : null);

// Torch's internal formats / data types that WebGL2 spells differently.
function fixFormat(internal, format, type) {
    switch (internal) {
        case 0x1903: internal = 0x8229; break;                                   // RED -> R8
        case 0x8227: internal = 0x822B; break;                                   // RG -> RG8
        case 0x81A7: internal = 0x8CAC; format = 0x1902; type = 0x1406; break;   // DEPTH_COMPONENT32 -> 32F
        case 0x81A6: format = 0x1902; type = 0x1405; break;                      // DEPTH_COMPONENT24 takes uint
        case 0x81A5: format = 0x1902; type = 0x1403; break;                      // DEPTH_COMPONENT16 takes ushort
        case 0x8CAC: format = 0x1902; type = 0x1406; break;
        case 0x88F0: format = 0x84F9; type = 0x84FA; break;                      // DEPTH24_STENCIL8
    }
    return { internal, format, type };
}
function pixelArray(bytes, type, srcType, internal) {
    if (!bytes || !bytes.length) return null;
    const ab = bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength);
    // a depth image read back as float but stored as 24/16-bit unsigned
    if (srcType === 0x1406 && (type === 0x1405 || type === 0x1403)) {
        const f = new Float32Array(ab), max = type === 0x1405 ? 4294967295 : 65535;
        const out = type === 0x1405 ? new Uint32Array(f.length) : new Uint16Array(f.length);
        for (let i = 0; i < f.length; i++) out[i] = Math.max(0, Math.min(1, f[i])) * max;
        return out;
    }
    switch (type) {
        case 0x1401: return new Uint8Array(ab);
        case 0x1400: return new Int8Array(ab);
        case 0x1403: case 0x8363: case 0x8033: case 0x8034: return new Uint16Array(ab);
        case 0x140B: return new Uint16Array(ab);
        case 0x1402: return new Int16Array(ab);
        case 0x1405: case 0x84FA: case 0x8368: return new Uint32Array(ab);
        case 0x1404: return new Int32Array(ab);
        case 0x1406: return new Float32Array(ab);
        default: return new Uint8Array(ab);
    }
}

// Unit SCRATCH_UNIT is where explicit-id texture work binds, so the game's units are untouched.
function withTexture(id, target, fn) {
    const t = obj(tex, id);
    if (!t) return;
    gl.activeTexture(gl.TEXTURE0 + SCRATCH_UNIT);
    gl.bindTexture(target === TCUBE || (target >= 0x8515 && target <= 0x851A) ? TCUBE : T2D, t);
    fn(t);
    gl.activeTexture(gl.TEXTURE0 + cur.unit);
}
function withFramebuffer(id, fn) {
    const f = obj(fbo, id);
    if (!f) return;
    gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, f);
    fn(f);
    gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, cur.drawFbo);
}
function withBufferTarget(target, b, fn) {
    if (target === gl.ELEMENT_ARRAY_BUFFER) {
        gl.bindVertexArray(null);
        gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, b);
        fn(gl.ELEMENT_ARRAY_BUFFER);
        gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, cur.elem0);
        gl.bindVertexArray(cur.vao);
    } else {
        gl.bindBuffer(gl.COPY_WRITE_BUFFER, b);
        fn(gl.COPY_WRITE_BUFFER);
        gl.bindBuffer(gl.COPY_WRITE_BUFFER, null);
    }
}
function withVao(id, fn) {
    gl.bindVertexArray(obj(vao, id));
    fn();
    gl.bindVertexArray(cur.vao);
    gl.bindBuffer(gl.ARRAY_BUFFER, cur.array);
}
const SUPPORTED_CAPS = new Set([0x0BE2, 0x0B44, 0x0B71, 0x0BD0, 0x8037, 0x809E, 0x80A0, 0x0C11, 0x0B90, 0x8C89]);

// Wrap modes WebGL2 lacks: CLAMP_TO_BORDER -> CLAMP_TO_EDGE (the border colour is not available).
function fixParam(pname, v) {
    if (v === 0x812D) return 0x812F;
    if (pname === 0x2801 || pname === 0x2800) return v;
    return v;
}

const handlers = {
    // ---- commands ----
    Enable(c) { if (SUPPORTED_CAPS.has(c)) gl.enable(c); else warn('cap' + c, 'GL capability 0x' + c.toString(16) + ' has no WebGL2 equivalent (ignored)'); },
    Disable(c) { if (SUPPORTED_CAPS.has(c)) gl.disable(c); },
    BlendFunc(s, d) { gl.blendFunc(s, d); },
    BlendFuncSeparate(a, b, c, d) { gl.blendFuncSeparate(a, b, c, d); },
    BlendEquationSeparate(a, b) { gl.blendEquationSeparate(a, b); },
    DepthFunc(f) { gl.depthFunc(f); },
    DepthMask(m) { gl.depthMask(!!m); },
    ColorMask(r, g, b, a) { gl.colorMask(!!r, !!g, !!b, !!a); },
    CullFace(m) { gl.cullFace(m); },
    FrontFace(m) { gl.frontFace(m); },
    Viewport(x, y, w, h) { gl.viewport(x, y, w, h); },
    Scissor(x, y, w, h) { gl.scissor(x, y, w, h); },
    ClearColor(r, g, b, a) { gl.clearColor(r, g, b, a); },
    ClearDepth(d) { gl.clearDepth(d); },
    ClearStencil(s) { gl.clearStencil(s); },
    Clear(m) { if (!suppress) gl.clear(m >>> 0); },
    StencilFunc(f, r, m) { gl.stencilFunc(f, r, m >>> 0); },
    StencilOp(a, b, c) { gl.stencilOp(a, b, c); },
    StencilMask(m) { gl.stencilMask(m >>> 0); },
    PolygonOffset(f, u) { gl.polygonOffset(f, u); },
    LineWidth(w) { gl.lineWidth(1); },   // WebGL2 only guarantees width 1
    PolygonMode(face, mode) { if (mode !== 0x1B02) warn('pm', 'glPolygonMode wireframe/point is not available in WebGL2 (drawn filled)'); },
    BindFramebuffer(t, id) {
        const f = obj(fbo, id);
        if (t === 0x8D40 || t === 0x8CA9) { gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, f); cur.drawFbo = f; }
        if (t === 0x8D40 || t === 0x8CA8) { gl.bindFramebuffer(gl.READ_FRAMEBUFFER, f); cur.readFbo = f; }
    },
    BindRenderbuffer(t, id) { cur.rbo = obj(rbo, id); gl.bindRenderbuffer(gl.RENDERBUFFER, cur.rbo); },
    UseProgram(id) { const p = obj(prg, id); cur.program = p; gl.useProgram(p ? p.prog : null); },
    BindVertexArray(id) { cur.vao = obj(vao, id); gl.bindVertexArray(cur.vao); },
    BindBuffer(t, id) {
        const b = obj(buf, id);
        if (t === 0x8892) cur.array = b;
        if (t === 0x8893 && !cur.vao) cur.elem0 = b;
        gl.bindBuffer(t, b);
    },
    ActiveTexture(u) { cur.unit = u - 0x84C0; gl.activeTexture(u); },
    BindTexture(t, id) { gl.bindTexture(t, obj(tex, id)); },
    BindSampler(unit, id) { gl.bindSampler(unit, obj(smp, id)); },
    BindBufferBase(t, i, id) { gl.bindBufferBase(t, i, obj(buf, id)); },
    DrawArrays(m, first, n) { if (!suppress && cur.program) gl.drawArrays(m, first, n); },
    DrawArraysInstanced(m, first, n, instances) {
        if (!suppress && cur.program) gl.drawArraysInstanced(m, first, n, instances);
    },
    DrawElements(m, n, t, off) { if (!suppress && cur.program) gl.drawElements(m, n, t, off); },
    BlitFramebuffer(a, b, c, d, e, f, g, h, mask, filter) { if (!suppress) gl.blitFramebuffer(a, b, c, d, e, f, g, h, mask >>> 0, filter); },
    CopyTexSubImage2D(t, l, xo, yo, x, y, w, h) { if (!suppress) gl.copyTexSubImage2D(t, l, xo, yo, x, y, w, h); },

    // ---- resources ----
    GenTextures(ids) { for (const id of ids) tex.set(id, gl.createTexture()); },
    DeleteTextures(ids) { for (const id of ids) { gl.deleteTexture(tex.get(id)); tex.delete(id); } },
    GenBuffers(ids) { for (const id of ids) buf.set(id, gl.createBuffer()); },
    DeleteBuffers(ids) { for (const id of ids) { gl.deleteBuffer(buf.get(id)); buf.delete(id); } },
    GenVertexArrays(ids) { for (const id of ids) vao.set(id, gl.createVertexArray()); },
    DeleteVertexArrays(ids) { for (const id of ids) { gl.deleteVertexArray(vao.get(id)); vao.delete(id); } },
    GenFramebuffers(ids) { for (const id of ids) fbo.set(id, gl.createFramebuffer()); },
    DeleteFramebuffers(ids) { for (const id of ids) { gl.deleteFramebuffer(fbo.get(id)); fbo.delete(id); } },
    GenRenderbuffers(ids) { for (const id of ids) rbo.set(id, gl.createRenderbuffer()); },
    DeleteRenderbuffers(ids) { for (const id of ids) { gl.deleteRenderbuffer(rbo.get(id)); rbo.delete(id); } },
    GenSamplers(ids) { for (const id of ids) smp.set(id, gl.createSampler()); },
    DeleteSamplers(ids) { for (const id of ids) { gl.deleteSampler(smp.get(id)); smp.delete(id); } },
    CreateShader(id, type) { shd.set(id, { sh: gl.createShader(type), type, src: '' }); },
    ShaderSource(id, src) { const s = shd.get(id); if (s) { s.src = src; gl.shaderSource(s.sh, src); } },
    CompileShader(id) {
        const s = shd.get(id);
        if (!s) return;
        gl.compileShader(s.sh);
        if (!gl.getShaderParameter(s.sh, gl.COMPILE_STATUS))
            console.error('torch player: shader ' + id + ' failed to compile:\n' + gl.getShaderInfoLog(s.sh) + '\n' + s.src.split('\n').map((l, i) => (i + 1) + ': ' + l).join('\n'));
    },
    DeleteShader(id) { const s = shd.get(id); if (s) { gl.deleteShader(s.sh); shd.delete(id); } },
    CreateProgram(id) { prg.set(id, { prog: gl.createProgram(), locs: new Map() }); },
    AttachShader(p, s) { const P = prg.get(p), S = shd.get(s); if (P && S) gl.attachShader(P.prog, S.sh); },
    LinkProgram(p) {
        const P = prg.get(p);
        if (!P) return;
        gl.linkProgram(P.prog);
        if (!gl.getProgramParameter(P.prog, gl.LINK_STATUS)) console.error('torch player: program ' + p + ' failed to link: ' + gl.getProgramInfoLog(P.prog));
    },
    DeleteProgram(id) { const p = prg.get(id); if (p) { gl.deleteProgram(p.prog); prg.delete(id); } },
    UniformLoc(p, loc, name) { const P = prg.get(p); if (P) P.locs.set(loc, gl.getUniformLocation(P.prog, name)); },
    TexImage2D(id, target, level, internal, w, h, border, format, type, data) {
        const f = fixFormat(internal, format, type);
        { let ti = texInfo.get(id); if (!ti) texInfo.set(id, ti = { levels: {} }); ti.levels[target + ':' + level] = [w, h, internal, data.length]; }
        withTexture(id, target, () => gl.texImage2D(target, level, f.internal, w, h, 0, f.format, f.type, pixelArray(data, f.type, type, internal)));
    },
    SnapshotTexData(key, data) {
        if (snapshotTextureData.has(key) || data.length > snapshotTextureBudget - snapshotTextureBytes) {
            stats.glErrors++;
            console.error('Torch Vision: invalid snapshot texture cache entry', key);
            return;
        }
        // Own just the bytes we need, not the rest of the decoded packet.
        snapshotTextureData.set(key, data.slice());
        snapshotTextureBytes += data.length;
    },
    SnapshotTexImage2D(id, target, level, internal, w, h, border, format, type, key) {
        const data = snapshotTextureData.get(key);
        if (!data) {
            stats.glErrors++;
            console.error('Torch Vision: missing snapshot texture data', key);
            return;
        }
        handlers.TexImage2D(id, target, level, internal, w, h, border, format, type, data);
        stats.textureReferences++;
    },
    SnapshotTexClear() { clearSnapshotTextures(); },
    SnapshotTexDrop(keys) {
        for (const key of keys) {
            const data = snapshotTextureData.get(key);
            if (!data) continue;
            snapshotTextureBytes -= data.length;
            snapshotTextureData.delete(key);
            stats.textureEvictions++;
        }
    },
    TexSubImage2D(id, target, level, x, y, w, h, format, type, data) {
        const f = fixFormat(0, format, type);
        withTexture(id, target, () => gl.texSubImage2D(target, level, x, y, w, h, f.format, f.type, pixelArray(data, f.type, type)));
    },
    TexStorage2D(id, target, levels, internal, w, h) {
        const f = fixFormat(internal, 0, 0);
        withTexture(id, target, () => gl.texStorage2D(target, levels, f.internal, w, h));
    },
    TexParameteri(id, target, pname, v) {
        if (pname === 0x1000 || pname === 0x8501 || pname === 0x8190 || pname === 0x1004) return;   // lod bias, border colour: not in WebGL2
        withTexture(id, target, () => gl.texParameteri(target, pname, fixParam(pname, v)));
    },
    TexParameterf(id, target, pname, v) {
        if (pname === 0x84FE) { if (anisotropy) withTexture(id, target, () => gl.texParameterf(target, anisotropy.TEXTURE_MAX_ANISOTROPY_EXT, Math.min(v, gl.getParameter(anisotropy.MAX_TEXTURE_MAX_ANISOTROPY_EXT)))); return; }
        withTexture(id, target, () => gl.texParameterf(target, pname, v));
    },
    SamplerParameteri(id, pname, v) { const s = smp.get(id); if (s && pname !== 0x8501 && pname !== 0x1004) gl.samplerParameteri(s, pname, fixParam(pname, v)); },
    SamplerParameterf(id, pname, v) {
        const s = smp.get(id);
        if (!s) return;
        if (pname === 0x84FE) { if (anisotropy) gl.samplerParameterf(s, anisotropy.TEXTURE_MAX_ANISOTROPY_EXT, Math.min(v, gl.getParameter(anisotropy.MAX_TEXTURE_MAX_ANISOTROPY_EXT))); return; }
        gl.samplerParameterf(s, pname, v);
    },
    GenerateMipmap(id, target) { withTexture(id, target, () => gl.generateMipmap(target)); },
    RenderbufferStorage(id, internal, w, h) {
        const r = obj(rbo, id);
        if (!r) return;
        gl.bindRenderbuffer(gl.RENDERBUFFER, r);
        gl.renderbufferStorage(gl.RENDERBUFFER, fixFormat(internal, 0, 0).internal, w, h);
        gl.bindRenderbuffer(gl.RENDERBUFFER, cur.rbo);
    },
    FramebufferTexture2D(id, att, textarget, t, level) {
        withFramebuffer(id, () => gl.framebufferTexture2D(gl.DRAW_FRAMEBUFFER, att, textarget, obj(tex, t), level));
    },
    FramebufferRenderbuffer(id, att, rbt, r) {
        withFramebuffer(id, () => gl.framebufferRenderbuffer(gl.DRAW_FRAMEBUFFER, att, gl.RENDERBUFFER, obj(rbo, r)));
    },
    DrawBuffers(id, list) { withFramebuffer(id, () => gl.drawBuffers(Array.from(list))); },
    ReadBufferFbo(id, mode) {
        const f = obj(fbo, id);
        if (!f) return;
        gl.bindFramebuffer(gl.READ_FRAMEBUFFER, f);
        gl.readBuffer(mode);
        gl.bindFramebuffer(gl.READ_FRAMEBUFFER, cur.readFbo);
    },
    // WebGL2 keeps a buffer that has been bound as an ELEMENT_ARRAY_BUFFER apart from all other
    // targets, so an upload uses the class the game used (a copy target for vertex data; the
    // element target, with no vertex array attached, for index data).
    BufferData(id, target, size, usage, data) {
        const b = obj(buf, id);
        if (!b) return;
        withBufferTarget(target, b, (t) => { if (data.length) gl.bufferData(t, data, usage); else gl.bufferData(t, size, usage); });
    },
    BufferSubData(id, target, offset, data) {
        const b = obj(buf, id);
        if (b) withBufferTarget(target, b, (t) => gl.bufferSubData(t, offset, data));
    },
    VertexAttribPointer(v, idx, size, type, norm, stride, offset, b) {
        withVao(v, () => { gl.bindBuffer(gl.ARRAY_BUFFER, obj(buf, b)); gl.vertexAttribPointer(idx, size, type, !!norm, stride, offset); });
    },
    EnableVertexAttrib(v, idx) { withVao(v, () => gl.enableVertexAttribArray(idx)); },
    VertexAttribDivisor(v, idx, divisor) { withVao(v, () => gl.vertexAttribDivisor(idx, divisor)); },
    DisableVertexAttrib(v, idx) { withVao(v, () => gl.disableVertexAttribArray(idx)); },
    VaoElementBuffer(v, b) { withVao(v, () => gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, obj(buf, b))); },
    Uniform(p, loc, kind, data) {
        const P = prg.get(p);
        const l = P && P.locs.get(loc);
        if (!l) return;
        // a uniform is set on its own program, whichever one is current
        const prev = cur.program;
        if (prev !== P) gl.useProgram(P.prog);
        const ab = data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength);
        switch (kind) {
            case 1: gl.uniform1fv(l, new Float32Array(ab)); break;
            case 2: gl.uniform2fv(l, new Float32Array(ab)); break;
            case 3: gl.uniform3fv(l, new Float32Array(ab)); break;
            case 4: gl.uniform4fv(l, new Float32Array(ab)); break;
            case 5: gl.uniform1iv(l, new Int32Array(ab)); break;
            case 6: gl.uniformMatrix4fv(l, false, new Float32Array(ab)); break;
        }
        if (prev !== P) gl.useProgram(prev ? prev.prog : null);
    },

    // ---- frame ----
    Canvas(w, h) { if (w > 0 && h > 0 && (canvas.width !== w || canvas.height !== h)) { canvas.width = w; canvas.height = h; } },
    Present(fboId, w, h) {
        if (gl.isContextLost() || suppress || w < 1 || h < 1 || (fboId && !obj(fbo, fboId))) return;
        if (fboId) {
            const f = obj(fbo, fboId);
            if (f) {
                gl.disable(gl.SCISSOR_TEST);
                gl.bindFramebuffer(gl.READ_FRAMEBUFFER, f);
                gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, null);
                gl.blitFramebuffer(0, 0, w, h, 0, 0, canvas.width, canvas.height, gl.COLOR_BUFFER_BIT, gl.NEAREST);
                gl.bindFramebuffer(gl.READ_FRAMEBUFFER, cur.readFbo);
                gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, cur.drawFbo);
            }
        }
        stats.frames++;
    },
    Suppress(on) { suppress = !!on; },
};

// ---- decoding -------------------------------------------------------------------------------
function replay(u8) {
    const dv = new DataView(u8.buffer, u8.byteOffset, u8.byteLength);
    let p = 0;
    const end = u8.byteLength;
    while (p < end) {
        const id = u8[p++];
        const info = OPS.get(id);
        if (!info) { console.error('torch player: unknown op ' + id + ' at ' + p); return false; }
        const args = [];
        for (const c of info.sig) {
            switch (c) {
                case 'i': args.push(dv.getInt32(p, true)); p += 4; break;
                case 'f': args.push(dv.getFloat32(p, true)); p += 4; break;
                case 'd': args.push(dv.getFloat64(p, true)); p += 8; break;
                case 'b': { const n = dv.getUint32(p, true); p += 4; args.push(new Uint8Array(u8.buffer, u8.byteOffset + p, n)); p += n; break; }
                case 's': { const n = dv.getUint32(p, true); p += 4; args.push(new TextDecoder().decode(new Uint8Array(u8.buffer, u8.byteOffset + p, n))); p += n; break; }
                case 'I': { const n = dv.getUint32(p, true); p += 4; const a = new Uint32Array(n); for (let k = 0; k < n; k++) a[k] = dv.getUint32(p + k * 4, true); p += n * 4; args.push(a); break; }
            }
        }
        const h = handlers[info.name];
        if (!h) { warn('op' + id, 'no handler for ' + info.name); continue; }
        try { h(...args); } catch (e) { warn('ex' + info.name, info.name + ' failed: ' + e); }
        stats.ops++;
        if (DEBUG) {
            const e = gl.getError();
            if (e !== gl.NO_ERROR && debugBudget-- > 0) {
                const element = gl.getParameter(gl.ELEMENT_ARRAY_BUFFER_BINDING);
                const elementBytes = element ? gl.getBufferParameter(gl.ELEMENT_ARRAY_BUFFER, gl.BUFFER_SIZE) : 0;
                let maximumIndex = 0;
                if (info.name === 'DrawElements' && element && args[2] === gl.UNSIGNED_INT) {
                    const indices = new Uint32Array(args[1]);
                    gl.getBufferSubData(gl.ELEMENT_ARRAY_BUFFER, args[3], indices);
                    for (const index of indices) maximumIndex = Math.max(maximumIndex, index);
                }
                const enabledAttribs = [];
                for (let i = 0; i < 12; i++) {
                    if (!gl.getVertexAttrib(i, gl.VERTEX_ATTRIB_ARRAY_ENABLED)) continue;
                    const buffer = gl.getVertexAttrib(i, gl.VERTEX_ATTRIB_ARRAY_BUFFER_BINDING);
                    const size = gl.getVertexAttrib(i, gl.VERTEX_ATTRIB_ARRAY_SIZE);
                    const stride = gl.getVertexAttrib(i, gl.VERTEX_ATTRIB_ARRAY_STRIDE);
                    const offset = gl.getVertexAttribOffset(i, gl.VERTEX_ATTRIB_ARRAY_POINTER);
                    const type = gl.getVertexAttrib(i, gl.VERTEX_ATTRIB_ARRAY_TYPE);
                    const divisor = gl.getVertexAttrib(i, gl.VERTEX_ATTRIB_ARRAY_DIVISOR);
                    const integer = gl.getVertexAttrib(i, gl.VERTEX_ATTRIB_ARRAY_INTEGER);
                    const bytes = type === gl.FLOAT || type === gl.INT || type === gl.UNSIGNED_INT ? 4 :
                        type === gl.SHORT || type === gl.UNSIGNED_SHORT || type === gl.HALF_FLOAT ? 2 : 1;
                    const oldArray = gl.getParameter(gl.ARRAY_BUFFER_BINDING);
                    gl.bindBuffer(gl.ARRAY_BUFFER, buffer);
                    const bufferBytes = buffer ? gl.getBufferParameter(gl.ARRAY_BUFFER, gl.BUFFER_SIZE) : 0;
                    gl.bindBuffer(gl.ARRAY_BUFFER, oldArray);
                    const end = offset + maximumIndex * (stride || size * bytes) + size * bytes;
                    enabledAttribs.push(i + ':' + [...buf.entries()].find(([, v]) => v === buffer)?.[0] +
                        '/' + end + '/' + bufferBytes + '/' + type.toString(16) + '/' + size + '/' + stride + '/' + divisor + '/' + integer);
                }
                const indexEnd = info.name === 'DrawElements'
                    ? args[3] + args[1] * (args[2] === gl.UNSIGNED_INT ? 4 : args[2] === gl.UNSIGNED_SHORT ? 2 : 1)
                    : null;
                const currentProgram = gl.getParameter(gl.CURRENT_PROGRAM);
                const activeAttributes = [];
                const activeSamplers = [];
                const samplerTypes = new Set([
                    gl.SAMPLER_2D, gl.SAMPLER_3D, gl.SAMPLER_CUBE, gl.SAMPLER_2D_SHADOW,
                    gl.SAMPLER_2D_ARRAY, gl.SAMPLER_2D_ARRAY_SHADOW,
                    gl.INT_SAMPLER_2D, gl.INT_SAMPLER_3D, gl.INT_SAMPLER_CUBE, gl.INT_SAMPLER_2D_ARRAY,
                    gl.UNSIGNED_INT_SAMPLER_2D, gl.UNSIGNED_INT_SAMPLER_3D,
                    gl.UNSIGNED_INT_SAMPLER_CUBE, gl.UNSIGNED_INT_SAMPLER_2D_ARRAY,
                ]);
                if (currentProgram) {
                    const count = gl.getProgramParameter(currentProgram, gl.ACTIVE_ATTRIBUTES);
                    for (let i = 0; i < count; i++) {
                        const a = gl.getActiveAttrib(currentProgram, i);
                        const location = gl.getAttribLocation(currentProgram, a.name);
                        activeAttributes.push(a.name + ':' + location + '/' + a.type.toString(16) + '/' + a.size);
                    }
                    const uniforms = gl.getProgramParameter(currentProgram, gl.ACTIVE_UNIFORMS);
                    for (let i = 0; i < uniforms; i++) {
                        const u = gl.getActiveUniform(currentProgram, i);
                        if (samplerTypes.has(u.type)) {
                            const location = gl.getUniformLocation(currentProgram, u.name);
                            activeSamplers.push(u.name + ':' + u.type.toString(16) + '=' + gl.getUniform(currentProgram, location));
                        }
                    }
                }
                console.log('GLERR 0x' + e.toString(16) + ' after ' + info.name + '(' +
                    args.map((a) => (a && a.length !== undefined && typeof a !== 'string' ? '[' + a.length + ']' : a)).join(', ') +
                    ') vao=' + (cur.vao ? [...vao.entries()].find(([, v]) => v === cur.vao)?.[0] : 0) +
                    ' ebo=' + (element ? [...buf.entries()].find(([, v]) => v === element)?.[0] : 0) +
                    ' eboBytes=' + elementBytes + ' indexEnd=' + indexEnd + ' maxIndex=' + maximumIndex +
                    ' attribs=' + enabledAttribs.join('/') +
                    ' active=' + activeAttributes.join('/') +
                    ' samplers=' + activeSamplers.join('/') +
                    ' tf=' + (gl.getParameter(gl.TRANSFORM_FEEDBACK_ACTIVE) ? 'active' : 'idle') +
                    ' discard=' + gl.getParameter(gl.RASTERIZER_DISCARD) +
                    ' program=' + (cur.program ? [...prg.entries()].find(([, v]) => v === cur.program)?.[0] : null) +
                    ' current=' + !!currentProgram + ' linked=' + (currentProgram ? gl.getProgramParameter(currentProgram, gl.LINK_STATUS) : false) +
                    ' blocks=' + (currentProgram ? gl.getProgramParameter(currentProgram, gl.ACTIVE_UNIFORM_BLOCKS) : 0));
            }
        }
    }
    const err = gl.getError();
    if (err !== gl.NO_ERROR) { stats.glErrors++; warn('glerr' + err, 'WebGL error 0x' + err.toString(16) + ' after a packet'); while (gl.getError() !== gl.NO_ERROR) {} }
    return true;
}

async function inflate(u8) {
    const ds = new DecompressionStream('deflate');
    const w = ds.writable.getWriter();
    w.write(u8); w.close();
    return new Uint8Array(await new Response(ds.readable).arrayBuffer());
}

// ---- connection ----------------------------------------------------------------------------
const query = new URLSearchParams(location.search);
const tokenForm = $('token-form'), tokenInput = $('access-token');
let accessToken = query.get('token') || '';
let ws = null, mode = 'view', control = false, relative = false, backoff = 500, lastStatsAt = performance.now(), lastFrames = 0, lastBytes = 0, fps = 0, kbps = 0;
function resetStreamObjects() {
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    gl.bindVertexArray(null);
    gl.useProgram(null);
    for (const [objects, remove] of [
        [vao, gl.deleteVertexArray], [fbo, gl.deleteFramebuffer], [rbo, gl.deleteRenderbuffer],
        [buf, gl.deleteBuffer], [tex, gl.deleteTexture], [smp, gl.deleteSampler],
    ]) {
        for (const object of objects.values()) remove.call(gl, object);
        objects.clear();
    }
    for (const { prog } of prg.values()) gl.deleteProgram(prog);
    for (const { sh } of shd.values()) gl.deleteShader(sh);
    prg.clear();
    shd.clear();
    texInfo.clear();
    clearSnapshotTextures();
    gl.activeTexture(gl.TEXTURE0);
    Object.assign(cur, { unit: 0, elem0: null, vao: null, array: null, drawFbo: null, readFbo: null, program: null, rbo: null });
    suppress = false;
}

function setMessage(text) { msg.textContent = text || ''; msg.classList.toggle('on', !!text); }

async function readPlayStatus() {
    try {
        const response = await fetch('play-status', { cache: 'no-store' });
        return response.ok ? await response.json() : null;
    } catch {
        return null;
    }
}

function askForToken(message = '') {
    setMessage('');
    $('token-status').textContent = message;
    tokenForm.hidden = false;
    tokenInput.focus();
}

tokenForm.addEventListener('submit', (event) => {
    event.preventDefault();
    accessToken = tokenInput.value;
    tokenInput.value = '';
    tokenForm.hidden = true;
    connect();
});

function connect() {
    const route = query.get("control") === "1" ? "/ws/control" : "/ws/play";
    const encodedToken = encodeURIComponent(accessToken).replace(/[!'()*]/g, (c) => '%' + c.charCodeAt(0).toString(16).toUpperCase());
    // Older hosts ignore the optional snapshot capability; they still
    // send the original inline texture data and op codes.
    const url = (location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + route +
        '?snaptex=1&snaptexevict=1' + (encodedToken ? '&token=' + encodedToken : '');
    ws = new WebSocket(url);
    ws.binaryType = 'arraybuffer';
    const socket = ws;
    let ready = false, opened = false, applied = 0;
    let chain = Promise.resolve();
    socket.onopen = () => {
        opened = true;
        backoff = 500;
        resetStreamObjects();
        setMessage('waiting for the first game frame…');
        // Old servers ignore this. New servers pace draws by the viewer.
        socket.send(JSON.stringify({ t: 'renderAck', n: 0 }));
    };
    socket.onclose = async () => {
        control = false;
        held.clear();
        pendingMove = null;
        if (document.pointerLockElement === canvas) document.exitPointerLock();
        if (gl.isContextLost()) return;
        if (!opened && (await readPlayStatus())?.tokenRequired) {
            askForToken('Connection refused. Check the token and try again.');
            return;
        }
        setMessage(opened ? 'Disconnected. Reconnecting…' : 'Could not open the game stream. Check Torch and its access token.');
        setTimeout(connect, backoff);
        backoff = Math.min(backoff * 2, 8000);
    };
    ws.onerror = () => {};
    ws.onmessage = (e) => {
        if (typeof e.data === 'string') {
            const event = JSON.parse(e.data);
            if (event.t === 'renderResync') socket.close();
            else onText(event);
            return;
        }
        const u8 = new Uint8Array(e.data);
        stats.bytes += u8.byteLength;
        chain = chain.then(async () => {
            const t0 = performance.now();
            const body = u8[0] === 1 ? await inflate(u8.subarray(1)) : u8.subarray(1);
            const t1 = performance.now();
            if (ws !== socket || socket.readyState !== 1 || gl.isContextLost()) return;
            const before = stats.frames;
            const processed = replay(body);
            socket.send(JSON.stringify({ t: 'renderAck', n: ++applied }));
            if (body.byteLength > 1 << 20) console.log('packet ' + (u8.byteLength >> 10) + ' KB -> ' + (body.byteLength >> 10) + ' KB: inflate ' + (t1 - t0).toFixed(0) + ' ms, replay ' + (performance.now() - t1).toFixed(0) + ' ms');
            if (processed && !ready && stats.frames > before) { ready = true; setMessage(''); }
        }).catch((err) => console.error('torch player:', err));
    };
}

function onText(m) {
    if (m.t === 'hello') {
        mode = m.mode;
        if (mode === 'off') setMessage('The web player is turned off in torch (hook.vision.play = off).');
    } else if (m.t === 'state') {
        control = !!m.control;
        relative = !!m.relative;
        if ((!control || !relative) && document.pointerLockElement === canvas) document.exitPointerLock();
        hint.style.display = control && relative && document.pointerLockElement !== canvas ? 'block' : 'none';
        hint.textContent = 'click to capture the mouse';
    }
}

// ---- input ------------------------------------------------------------------------------------
const SC = {};
'abcdefghijklmnopqrstuvwxyz'.split('').forEach((c, i) => { SC['Key' + c.toUpperCase()] = 4 + i; });
'1234567890'.split('').forEach((c, i) => { SC['Digit' + c] = 30 + i; });
Object.assign(SC, { Enter: 40, Escape: 41, Backspace: 42, Tab: 43, Space: 44, Minus: 45, Equal: 46, BracketLeft: 47, BracketRight: 48, Backslash: 49,
    Semicolon: 51, Quote: 52, Backquote: 53, Comma: 54, Period: 55, Slash: 56, CapsLock: 57, PrintScreen: 70, ScrollLock: 71, Insert: 73, Home: 74,
    PageUp: 75, Delete: 76, End: 77, PageDown: 78, ArrowRight: 79, ArrowLeft: 80, ArrowDown: 81, ArrowUp: 82, NumLock: 83, NumpadDivide: 84,
    NumpadMultiply: 85, NumpadSubtract: 86, NumpadAdd: 87, NumpadEnter: 88, NumpadDecimal: 99, ControlLeft: 224, ShiftLeft: 225, AltLeft: 226,
    MetaLeft: 227, ControlRight: 228, ShiftRight: 229, AltRight: 230, MetaRight: 231 });
for (let i = 1; i <= 12; i++) SC['F' + i] = 57 + i;
for (let i = 1; i <= 9; i++) SC['Numpad' + i] = 88 + i;
SC.Numpad0 = 98;
// Pause opens torch's developer panel and Print Screen takes a native screenshot: neither is for the web player.
const NOT_FORWARDED = new Set(['Pause', 'PrintScreen', 'Backquote']);

const held = new Set();
const send = (o) => { if (control && ws && ws.readyState === 1) ws.send(JSON.stringify(o)); };
let pendingMove = null;
function flushMove() {
    if (pendingMove) { send({ t: 'mm', ...pendingMove }); pendingMove = null; }
}
setInterval(flushMove, 8);

canvas.addEventListener('keydown', (e) => {
    const sc = SC[e.code];
    if (!control || sc === undefined || NOT_FORWARDED.has(e.code)) return;
    if ((e.ctrlKey || e.metaKey) && !['ControlLeft', 'ControlRight', 'MetaLeft', 'MetaRight'].includes(e.code) && e.code !== 'KeyC' && e.code !== 'KeyV') return;
    e.preventDefault();
    if (!e.repeat) { held.add(sc); send({ t: 'key', sc, down: 1 }); }
    if (e.key.length === 1 && !e.ctrlKey && !e.metaKey) send({ t: 'text', s: e.key });
});
canvas.addEventListener('keyup', (e) => {
    const sc = SC[e.code];
    if (!control || sc === undefined || NOT_FORWARDED.has(e.code)) return;
    e.preventDefault();
    held.delete(sc);
    send({ t: 'key', sc, down: 0 });
});
canvas.addEventListener('mousedown', (e) => {
    canvas.focus();
    if (!control) return;
    if (relative && document.pointerLockElement !== canvas) { canvas.requestPointerLock(); }
    e.preventDefault();
    if (!relative) queuePointer(e);
    flushMove();
    send({ t: 'mb', b: e.button + 1, down: 1 });
});
window.addEventListener('mouseup', (e) => { if (control) { flushMove(); send({ t: 'mb', b: e.button + 1, down: 0 }); } });
canvas.addEventListener('contextmenu', (e) => e.preventDefault());
function queuePointer(e) {
    if (document.pointerLockElement === canvas) {
        pendingMove = pendingMove && pendingMove.dx !== undefined ? { dx: pendingMove.dx + e.movementX, dy: pendingMove.dy + e.movementY } : { dx: e.movementX, dy: e.movementY };
    } else {
        const r = canvas.getBoundingClientRect();
        // the canvas is letterboxed (object-fit: contain): map into the picture's own rectangle
        const aspect = canvas.width / canvas.height;
        let w = r.width, h = r.height, ox = 0, oy = 0;
        if (w / h > aspect) { w = h * aspect; ox = (r.width - w) / 2; } else { h = w / aspect; oy = (r.height - h) / 2; }
        pendingMove = { fx: (e.clientX - r.left - ox) / w, fy: (e.clientY - r.top - oy) / h, dx: 0, dy: 0 };
    }
}
canvas.addEventListener('mousemove', (e) => { if (control) queuePointer(e); });
canvas.addEventListener('wheel', (e) => {
    if (!control) return;
    e.preventDefault();
    send({ t: 'wheel', dy: -Math.sign(e.deltaY) * Math.max(1, Math.round(Math.abs(e.deltaY) / 100)) });
}, { passive: false });
let canvasHadPointerLock = false;
document.addEventListener('pointerlockchange', () => {
    const locked = document.pointerLockElement === canvas;
    if (canvasHadPointerLock && !locked) releaseControls();
    canvasHadPointerLock = locked;
    hint.style.display = control && relative && !locked ? 'block' : 'none';
});
function releaseControls() {
    send({ t: 'release' });
    held.clear();
    pendingMove = null;
}
window.addEventListener('blur', releaseControls);
document.addEventListener('visibilitychange', () => { if (document.hidden) releaseControls(); });
canvas.addEventListener('webglcontextlost', (e) => {
    e.preventDefault();
    releaseControls();
    control = false;
    ws?.close();
    setMessage('WebGL paused. Waiting for graphics recovery…');
});
// A reconnect gets a full snapshot; reload also replaces handles from the lost context.
canvas.addEventListener('webglcontextrestored', () => location.reload());

// ---- readout -------------------------------------------------------------------------------------
setInterval(() => {
    const now = performance.now(), dt = (now - lastStatsAt) / 1000;
    fps = (stats.frames - lastFrames) / dt;
    kbps = (stats.bytes - lastBytes) / dt / 1024;
    lastFrames = stats.frames; lastBytes = stats.bytes; lastStatsAt = now;
    hud.innerHTML = '<b>torch</b> ' + (ws && ws.readyState === 1 ? 'connected' : 'offline') + ' · ' + canvas.width + 'x' + canvas.height + ' · ' +
        fps.toFixed(0) + ' fps · ' + kbps.toFixed(0) + ' KB/s · ' + (control ? 'controls on' : 'watch only') + (stats.glErrors ? ' · gl errors ' + stats.glErrors : '');
}, 500);

// Test hooks (the e2e script reads these).
window.__torchPlayer = { texInfo, tex, smp, prg, buf, vao, fbo, stats, canvas, gl, state: () => ({ control, relative, mode }) };
if (!accessToken && (await readPlayStatus())?.tokenRequired) askForToken();
else connect();
