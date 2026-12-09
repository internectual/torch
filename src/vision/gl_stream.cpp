#include "vision/gl_stream.h"

#include "core/console.h"
#include "render/gl_wrap.h"
#include "vision/gl_proto.h"
#include "vision/snapshot_texture_cache.h"

#include <zlib.h>

#include <atomic>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <map>
#include <memory>
#include <set>
#include <mutex>
#include <thread>
#include <vector>

// This file is compiled with the GL wrappers (gl_wrap.h) like the rest of the
// engine. Everything it calls on the driver is either a query or runs with
// GLS::on cleared, so nothing here records itself.

namespace GLS {

bool on = false;

namespace {

constexpr size_t kChunk = 4u << 20;          // flush a packet mid-frame past this many bytes
constexpr size_t kSnapChunk = 6u << 20;
constexpr size_t kBacklogFull = 2u << 20;    // a client with more queued than this gets resource ops only
constexpr size_t kBacklogDrop = 96u << 20;
constexpr uint64_t kInFlight = 3;
constexpr size_t kPendingResources = 24u << 20;
constexpr size_t kBootstrapResources = 96u << 20; // headroom while a large snapshot is being applied
constexpr GLuint kMaxId = 16384;             // ids probed when enumerating driver objects

std::thread::id gGlThread;
bool gThreadSet = false;
Sink gSink;
Writer gAll, gRes, gDump;
bool gHasDump = false;
using UniformKey = std::pair<GLuint, GLint>;
struct UniformWrite { UniformKey key; size_t begin, end; };
std::vector<UniformWrite> gUniformWrites;
bool gUniformBarrier = false;
unsigned gPresentFbo = 0;
int gW = 0, gH = 0;

struct Client {
    uint64_t id = 0;
    bool needSnapshot = true;
    uint8_t snapshotTextureMode = 0;
    bool stale = true;   // its GL state does not match the start of the next full packet
    bool flow = false;
    uint64_t sent = 0, applied = 0;
    bool bootstrapping = true;
    std::shared_ptr<const std::vector<std::string>> snapshot;
    size_t snapshotCursor = 0;
    uint64_t firstFramePacket = 0;
    std::string resources;
    std::map<UniformKey, std::string> uniforms;
    size_t uniformBytes = 0;
};
std::mutex gMutex;
std::vector<Client> gClients;
std::vector<std::pair<uint64_t, uint8_t>> gAdd;
std::vector<uint64_t> gRemove;
std::set<uint64_t> gRequestedFlow;
std::atomic<size_t> gClientCount{0};
Stats gStats;
std::mutex gStatsMutex;
std::chrono::steady_clock::time_point gWindowStart = std::chrono::steady_clock::now();
uint64_t gWindowBytes = 0, gWindowFrames = 0;

// What the wrappers need to name objects explicitly: the bindings.
struct Tracker {
    GLuint fboDraw = 0, fboRead = 0, rbo = 0, prog = 0, vao = 0;
    std::map<GLenum, GLuint> buf;             // buffer targets other than the element array
    GLuint elem0 = 0;                          // element array binding of the default VAO
    std::map<GLuint, GLuint> vaoElem;
    unsigned unit = 0;
    GLuint tex2d[32] = {}, texCube[32] = {}, sampler[32] = {};
    int unpackAlign = 4, unpackRow = 0, unpackSkipRows = 0, unpackSkipPix = 0;
} T;

bool ok() { return gThreadSet && std::this_thread::get_id() == gGlThread; }

// One op written to both streams (the resource stream only for resource ops).
struct E {
    bool res;
    explicit E(Op o, bool drawOnly = false) {
        const OpInfo* i = opInfo(o);
        res = !drawOnly && i && i->resource;
        gAll.op(o);
        if (res) gRes.op(o);
    }
    E& i(int64_t v) { gAll.i32((int32_t)v); if (res) gRes.i32((int32_t)v); return *this; }
    E& u(uint64_t v) { return i((int32_t)(uint32_t)v); }
    E& f(float v) { gAll.f32(v); if (res) gRes.f32(v); return *this; }
    E& d(double v) { gAll.f64(v); if (res) gRes.f64(v); return *this; }
    E& b(const void* p, size_t n) { gAll.blob(p, n); if (res) gRes.blob(p, n); return *this; }
    E& s(const std::string& v) { return b(v.data(), v.size()); }
    E& ids(const uint32_t* p, size_t n) { gAll.ids(p, n); if (res) gRes.ids(p, n); return *this; }
};

void maybeFlush();

std::string pack(const std::string& payload) {
    std::string out;
    if (payload.size() < 256) {
        out.push_back(0);
        out += payload;
        return out;
    }
    uLongf cap = compressBound((uLong)payload.size());
    out.resize(1 + cap);
    uLongf len = cap;
    if (compress2((Bytef*)&out[1], &len, (const Bytef*)payload.data(), (uLong)payload.size(), 1) != Z_OK) {
        out.assign(1, '\0');
        out += payload;
        return out;
    }
    out[0] = 1;
    out.resize(1 + len);
    return out;
}

GLuint boundTex(GLenum target) {
    const unsigned u = T.unit < 32 ? T.unit : 0;
    if (target == GL_TEXTURE_2D) return T.tex2d[u];
    if (target == GL_TEXTURE_CUBE_MAP || (target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z))
        return T.texCube[u];
    return 0;
}
GLenum texBindTarget(GLenum target) {
    return target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z ? GL_TEXTURE_CUBE_MAP : target;
}
GLuint boundBuffer(GLenum target) {
    if (target == GL_ELEMENT_ARRAY_BUFFER) {
        if (!T.vao) return T.elem0;
        auto it = T.vaoElem.find(T.vao);
        return it == T.vaoElem.end() ? 0 : it->second;
    }
    auto it = T.buf.find(target);
    return it == T.buf.end() ? 0 : it->second;
}

// ---- reading the driver's state back (no recording) ---------------------------

GLint geti(GLenum p) { GLint v = 0; glGetIntegerv(p, &v); return v; }

// internal format -> the format/type to read it back with
bool readFormat(GLint internal, GLenum& fmt, GLenum& type) {
    switch (internal) {
        case GL_RGBA8: case GL_RGBA: case GL_SRGB8_ALPHA8: fmt = GL_RGBA; type = GL_UNSIGNED_BYTE; return true;
        case GL_RGB8: case GL_RGB: case GL_SRGB8: fmt = GL_RGB; type = GL_UNSIGNED_BYTE; return true;
        case GL_RG8: fmt = GL_RG; type = GL_UNSIGNED_BYTE; return true;
        case GL_R8: fmt = GL_RED; type = GL_UNSIGNED_BYTE; return true;
        case GL_RGBA16F: case GL_RGBA32F: fmt = GL_RGBA; type = GL_FLOAT; return true;
        case GL_RGB16F: case GL_RGB32F: fmt = GL_RGB; type = GL_FLOAT; return true;
        case GL_R16F: case GL_R32F: fmt = GL_RED; type = GL_FLOAT; return true;
        case GL_DEPTH_COMPONENT16: case GL_DEPTH_COMPONENT24: case GL_DEPTH_COMPONENT32: case GL_DEPTH_COMPONENT32F:
        case GL_DEPTH_COMPONENT:
            fmt = GL_DEPTH_COMPONENT; type = GL_FLOAT; return true;
        case GL_DEPTH24_STENCIL8: fmt = GL_DEPTH_STENCIL; type = GL_UNSIGNED_INT_24_8; return true;
    }
    return false;
}

struct SnapOut {
    // Capture one immutable resource snapshot for viewers joining this
    // frame. Sending it is paced separately from the GL readback.
    std::vector<std::string> chunks;
    size_t bytes = 0, reusedBytes = 0, reusedLevels = 0;
    explicit SnapOut(uint8_t mode) : textureRefs(mode > 0),
        textures(32u << 20, mode >= 2 ? SnapshotTextureCache::Policy::EvictOldest
                                     : SnapshotTextureCache::Policy::Clear) {}
    bool textureRefs;
    SnapshotTextureCache textures;
    void uploadTexture(GLuint id, GLenum target, GLint level, GLint internal, GLint w, GLint h,
                       GLenum fmt, GLenum type, const std::string& data) {
        SnapshotTextureCache::Result cached;
        if (textureRefs && target == GL_TEXTURE_2D && type == GL_UNSIGNED_BYTE &&
            data.size() >= 4096 && data.size() <= (8u << 20))
            cached = textures.findOrStore(static_cast<uint32_t>(
                crc32(0, reinterpret_cast<const Bytef*>(data.data()), static_cast<uInt>(data.size()))), data);
        if (cached.clear) E{OpSnapshotTexClear};
        if (!cached.evicted.empty()) E(OpSnapshotTexDrop).ids(cached.evicted.data(), cached.evicted.size());
        if (cached.stored) E(OpSnapshotTexData).u(cached.key).b(data.data(), data.size());
        else if (cached.key) { reusedBytes += data.size(); ++reusedLevels; }
        E upload(cached.key ? OpSnapshotTexImage2D : OpTexImage2D);
        upload.u(id).i(target).i(level).i(internal).i(w).i(h).i(0).i(fmt).i(type);
        if (cached.key) upload.u(cached.key);
        else upload.b(data.data(), data.size());
    }
    void flush() {
        if (gRes.size() == 0) return;
        chunks.push_back(pack(gRes.buf));
        bytes += chunks.back().size();
        gRes.buf.clear();
        gAll.buf.clear();
    }
    void check() { if (gRes.size() > kSnapChunk) flush(); }
};

void emitStateDump(Writer& dst);

void emitProgramUniforms(GLuint id) {
    GLint active = 0, maxLen = 0;
    glGetProgramiv(id, GL_ACTIVE_UNIFORMS, &active);
    glGetProgramiv(id, GL_ACTIVE_UNIFORM_MAX_LENGTH, &maxLen);
    std::string name((size_t)std::max(maxLen, 2), '\0');
    for (GLint k = 0; k < active; ++k) {
        GLsizei nameLen = 0;
        GLint size = 0;
        GLenum utype = 0;
        glGetActiveUniform(id, (GLuint)k, (GLsizei)name.size(), &nameLen, &size, &utype, &name[0]);
        const std::string base(name.c_str(), (size_t)nameLen);
        if (base.rfind("gl_", 0) == 0) continue;
        std::string stem = base;
        if (stem.size() > 3 && stem.compare(stem.size() - 3, 3, "[0]") == 0) stem.resize(stem.size() - 3);
        for (GLint el = 0; el < size; ++el) {
            const std::string full = size > 1 || base != stem ? stem + "[" + std::to_string(el) + "]" : base;
            const GLint loc = glGetUniformLocation(id, full.c_str());
            if (loc < 0) continue;
            E(OpUniformLoc).u(id).i(loc).s(full);
            float f[16] = {};
            GLint iv[4] = {};
            switch (utype) {
                case GL_FLOAT: glGetUniformfv(id, loc, f); E(OpUniform).u(id).i(loc).i(UniformF1).b(f, 4); break;
                case GL_FLOAT_VEC2: glGetUniformfv(id, loc, f); E(OpUniform).u(id).i(loc).i(UniformF2).b(f, 8); break;
                case GL_FLOAT_VEC3: glGetUniformfv(id, loc, f); E(OpUniform).u(id).i(loc).i(UniformF3).b(f, 12); break;
                case GL_FLOAT_VEC4: glGetUniformfv(id, loc, f); E(OpUniform).u(id).i(loc).i(UniformF4).b(f, 16); break;
                case GL_FLOAT_MAT4: glGetUniformfv(id, loc, f); E(OpUniform).u(id).i(loc).i(UniformMat4).b(f, 64); break;
                case GL_INT: case GL_SAMPLER_2D: case GL_SAMPLER_CUBE: case GL_SAMPLER_2D_SHADOW: case GL_BOOL:
                    glGetUniformiv(id, loc, iv); E(OpUniform).u(id).i(loc).i(UniformI1).b(iv, 4); break;
                default: break;
            }
        }
    }
}

// GLSL 4.xx sources (the ReShade effects) have no ES 3.00 form.
bool esCompatible(const std::string& src) { return src.find("#version 4") == std::string::npos; }
bool supportedShader(GLenum type) { return type == GL_VERTEX_SHADER || type == GL_FRAGMENT_SHADER; }
std::set<GLuint> gSkippedShaders;   // compute shaders and the like: WebGL2 has none

void snapshot(SnapOut& out) {
    // Enumerate what the driver holds and describe it as resource ops.
    const GLint savedTexUnit = geti(GL_ACTIVE_TEXTURE);
    const GLuint savedArray = (GLuint)geti(GL_ARRAY_BUFFER_BINDING);
    const GLuint savedVao = (GLuint)geti(GL_VERTEX_ARRAY_BINDING);
    const GLuint savedDraw = (GLuint)geti(GL_DRAW_FRAMEBUFFER_BINDING), savedRead = (GLuint)geti(GL_READ_FRAMEBUFFER_BINDING);
    const GLuint savedRbo = (GLuint)geti(GL_RENDERBUFFER_BINDING);
    const GLuint savedCopyRead = (GLuint)geti(GL_COPY_READ_BUFFER_BINDING);
    // Texture work happens on unit 31 so the units torch uses are untouched.
    const unsigned unit = 31;
    glActiveTexture(GL_TEXTURE0 + unit);
    const GLuint saved2d = (GLuint)geti(GL_TEXTURE_BINDING_2D), savedCube = (GLuint)geti(GL_TEXTURE_BINDING_CUBE_MAP);
    GLint packAlign = geti(GL_PACK_ALIGNMENT), packRow = geti(GL_PACK_ROW_LENGTH);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    while (glGetError() != GL_NO_ERROR) {}
    // Pixel store state for the ops below: tight rows.
    gRes.buf.clear();
    gAll.buf.clear();

    // Samplers
    for (GLuint id = 1; id < kMaxId; ++id) {
        if (!glIsSampler(id)) continue;
        E(OpGenSamplers).ids(&id, 1);
        static const GLenum names[] = {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T, GL_TEXTURE_WRAP_R, GL_TEXTURE_MIN_FILTER,
                                       GL_TEXTURE_MAG_FILTER, GL_TEXTURE_COMPARE_MODE, GL_TEXTURE_COMPARE_FUNC};
        for (GLenum n : names) {
            GLint v = 0;
            glGetSamplerParameteriv(id, n, &v);
            E(OpSamplerParameteri).u(id).i(n).i(v);
        }
        GLfloat an = 0;
        while (glGetError() != GL_NO_ERROR) {}
        glGetSamplerParameterfv(id, 0x84FE, &an);
        if (glGetError() == GL_NO_ERROR && an > 1.0f) E(OpSamplerParameterf).u(id).i(0x84FE).f(an);
        out.check();
    }
    // WebGL2 keeps a buffer that is ever bound as an element array apart from every other
    // target, so the upload below must use the right class: find the index buffers first.
    std::set<GLuint> elementBuffers;
    for (GLuint id = 1; id < kMaxId; ++id) {
        if (!glIsVertexArray(id)) continue;
        glBindVertexArray(id);
        if (const GLint e = geti(GL_ELEMENT_ARRAY_BUFFER_BINDING)) elementBuffers.insert((GLuint)e);
    }
    glBindVertexArray(0);
    if (const GLint e = geti(GL_ELEMENT_ARRAY_BUFFER_BINDING)) elementBuffers.insert((GLuint)e);
    glBindVertexArray(savedVao);
    // Buffers (with contents)
    for (GLuint id = 1; id < kMaxId; ++id) {
        if (!glIsBuffer(id)) continue;
        E(OpGenBuffers).ids(&id, 1);
        glBindBuffer(GL_COPY_READ_BUFFER, id);
        GLint size = 0, usage = GL_STATIC_DRAW;
        glGetBufferParameteriv(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &size);
        glGetBufferParameteriv(GL_COPY_READ_BUFFER, GL_BUFFER_USAGE, &usage);
        std::string data;
        if (size > 0 && size < (1 << 28)) {
            data.resize((size_t)size);
            glGetBufferSubData(GL_COPY_READ_BUFFER, 0, size, &data[0]);
        }
        E(OpBufferData).u(id).i(elementBuffers.count(id) ? GL_ELEMENT_ARRAY_BUFFER : GL_ARRAY_BUFFER).i(size).i(usage).b(data.data(), data.size());
        out.check();
    }
    glBindBuffer(GL_COPY_READ_BUFFER, savedCopyRead);
    // Renderbuffers
    for (GLuint id = 1; id < kMaxId; ++id) {
        if (!glIsRenderbuffer(id)) continue;
        glBindRenderbuffer(GL_RENDERBUFFER, id);
        GLint w = 0, h = 0, f = 0;
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &w);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &h);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_INTERNAL_FORMAT, &f);
        E(OpGenRenderbuffers).ids(&id, 1);
        if (w > 0 && h > 0) E(OpRenderbufferStorage).u(id).i(f).i(w).i(h);
    }
    glBindRenderbuffer(GL_RENDERBUFFER, savedRbo);
    // Textures (contents of every level)
    for (GLuint id = 1; id < kMaxId; ++id) {
        if (!glIsTexture(id)) continue;
        GLenum target = 0;
        glBindTexture(GL_TEXTURE_2D, id);
        if (glGetError() == GL_NO_ERROR) target = GL_TEXTURE_2D;
        else { glBindTexture(GL_TEXTURE_CUBE_MAP, id); if (glGetError() == GL_NO_ERROR) target = GL_TEXTURE_CUBE_MAP; }
        if (!target) continue;
        E(OpGenTextures).ids(&id, 1);
        const int faces = target == GL_TEXTURE_CUBE_MAP ? 6 : 1;
        for (int face = 0; face < faces; ++face) {
            const GLenum faceTarget = target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : GL_TEXTURE_2D;
            for (GLint level = 0; level < 16; ++level) {
                GLint w = 0, h = 0, internal = 0;
                glGetTexLevelParameteriv(faceTarget, level, GL_TEXTURE_WIDTH, &w);
                glGetTexLevelParameteriv(faceTarget, level, GL_TEXTURE_HEIGHT, &h);
                if (w <= 0 || h <= 0) break;
                glGetTexLevelParameteriv(faceTarget, level, GL_TEXTURE_INTERNAL_FORMAT, &internal);
                GLenum fmt = GL_RGBA, type = GL_UNSIGNED_BYTE;
                std::string data;
                if (readFormat(internal, fmt, type)) {
                    const size_t px = pixelSize(fmt, type);
                    data.resize((size_t)w * (size_t)h * (fmt == GL_DEPTH_STENCIL ? 4 : px));
                    glGetTexImage(faceTarget, level, fmt, type, &data[0]);
                    if (glGetError() != GL_NO_ERROR) data.clear();
                }
                out.uploadTexture(id, faceTarget, level, internal, w, h, fmt, type, data);
                out.check();
            }
        }
        static const GLenum pn[] = {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T, GL_TEXTURE_WRAP_R, GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER,
                                    GL_TEXTURE_BASE_LEVEL, GL_TEXTURE_MAX_LEVEL, GL_TEXTURE_COMPARE_MODE, GL_TEXTURE_COMPARE_FUNC};
        for (GLenum n : pn) {
            GLint v = 0;
            glGetTexParameteriv(target, n, &v);
            E(OpTexParameteri).u(id).i(target).i(n).i(v);
        }
        GLfloat an = 0;
        while (glGetError() != GL_NO_ERROR) {}   // a stale error would hide the answer below
        glGetTexParameterfv(target, 0x84FE, &an);
        if (glGetError() == GL_NO_ERROR && an > 1.0f) E(OpTexParameterf).u(id).i(target).i(0x84FE).f(an);
        while (glGetError() != GL_NO_ERROR) {}
    }
    glBindTexture(GL_TEXTURE_2D, saved2d);
    glBindTexture(GL_TEXTURE_CUBE_MAP, savedCube);
    glActiveTexture((GLenum)savedTexUnit);
    glPixelStorei(GL_PACK_ALIGNMENT, packAlign);
    glPixelStorei(GL_PACK_ROW_LENGTH, packRow);
    out.check();

    if (out.textureRefs) E{OpSnapshotTexClear};

    // Shaders and programs
    for (GLuint id = 1; id < kMaxId; ++id) {
        if (!glIsShader(id)) continue;
        GLint type = 0, len = 0;
        glGetShaderiv(id, GL_SHADER_TYPE, &type);
        if (!supportedShader((GLenum)type)) { gSkippedShaders.insert(id); continue; }
        gSkippedShaders.erase(id);
        glGetShaderiv(id, GL_SHADER_SOURCE_LENGTH, &len);
        std::string src((size_t)std::max(len, 1), '\0');
        GLsizei got = 0;
        glGetShaderSource(id, (GLsizei)src.size(), &got, &src[0]);
        src.resize((size_t)got);
        if (!esCompatible(src)) { gSkippedShaders.insert(id); continue; }
        E(OpCreateShader).u(id).i(type);
        E(OpShaderSource).u(id).s(toEs300(src, type == GL_FRAGMENT_SHADER));
        E(OpCompileShader).u(id);
    }
    for (GLuint id = 1; id < kMaxId; ++id) {
        if (!glIsProgram(id)) continue;
        GLint linked = 0;
        glGetProgramiv(id, GL_LINK_STATUS, &linked);
        E(OpCreateProgram).u(id);
        GLuint shaders[16];
        GLsizei count = 0;
        glGetAttachedShaders(id, 16, &count, shaders);
        bool usable = true;
        for (GLsizei k = 0; k < count; ++k) if (gSkippedShaders.count(shaders[k])) usable = false;
        if (!usable) { E(OpDeleteProgram).u(id); continue; }
        for (GLsizei k = 0; k < count; ++k) E(OpAttachShader).u(id).u(shaders[k]);
        if (!linked) continue;
        E(OpLinkProgram).u(id);
        emitProgramUniforms(id);
        out.check();
    }
    // Vertex array objects
    for (GLuint id = 1; id < kMaxId; ++id) {
        if (!glIsVertexArray(id)) continue;
        glBindVertexArray(id);
        E(OpGenVertexArrays).ids(&id, 1);
        for (GLuint a = 0; a < 16; ++a) {
            GLint enabled = 0, size = 0, type = 0, norm = 0, stride = 0, buf = 0;
            glGetVertexAttribiv(a, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled);
            glGetVertexAttribiv(a, GL_VERTEX_ATTRIB_ARRAY_SIZE, &size);
            glGetVertexAttribiv(a, GL_VERTEX_ATTRIB_ARRAY_TYPE, &type);
            glGetVertexAttribiv(a, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &norm);
            glGetVertexAttribiv(a, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &stride);
            glGetVertexAttribiv(a, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &buf);
            void* ptr = nullptr;
            glGetVertexAttribPointerv(a, GL_VERTEX_ATTRIB_ARRAY_POINTER, &ptr);
            if (buf) E(OpVertexAttribPointer).u(id).u(a).i(size).i(type).i(norm).i(stride).i((int64_t)(intptr_t)ptr).i(buf);
            if (enabled) E(OpEnableVertexAttrib).u(id).u(a);
            GLint divisor = 0;
            glGetVertexAttribiv(a, GL_VERTEX_ATTRIB_ARRAY_DIVISOR, &divisor);
            if (divisor) E(OpVertexAttribDivisor).u(id).u(a).i(divisor);
        }
        const GLint elem = geti(GL_ELEMENT_ARRAY_BUFFER_BINDING);
        T.vaoElem[id] = (GLuint)elem;
        if (elem) E(OpVaoElementBuffer).u(id).i(elem);
    }
    glBindVertexArray(savedVao);
    glBindBuffer(GL_ARRAY_BUFFER, savedArray);
    // Framebuffers
    for (GLuint id = 1; id < kMaxId; ++id) {
        if (!glIsFramebuffer(id)) continue;
        glBindFramebuffer(GL_FRAMEBUFFER, id);
        E(OpGenFramebuffers).ids(&id, 1);
        static const GLenum atts[] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT0 + 1, GL_COLOR_ATTACHMENT0 + 2, GL_COLOR_ATTACHMENT0 + 3,
                                      GL_DEPTH_ATTACHMENT, GL_STENCIL_ATTACHMENT, GL_DEPTH_STENCIL_ATTACHMENT};
        for (GLenum a : atts) {
            GLint kind = 0;
            glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, a, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &kind);
            if (glGetError() != GL_NO_ERROR) continue;
            GLint name = 0, level = 0, face = 0;
            if (kind == GL_TEXTURE) {
                glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, a, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name);
                glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, a, GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL, &level);
                glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, a, GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE, &face);
                E(OpFramebufferTexture2D).u(id).i(a).i(face ? face : GL_TEXTURE_2D).i(name).i(level);
            } else if (kind == GL_RENDERBUFFER) {
                glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, a, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name);
                E(OpFramebufferRenderbuffer).u(id).i(a).i(GL_RENDERBUFFER).i(name);
            }
        }
        uint32_t bufs[4];
        for (int k = 0; k < 4; ++k) bufs[k] = (uint32_t)geti(GL_DRAW_BUFFER0 + k);
        E(OpDrawBuffers).u(id).ids(bufs, 4);
        E(OpReadBufferFbo).u(id).i(geti(GL_READ_BUFFER));
        while (glGetError() != GL_NO_ERROR) {}
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, savedDraw);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, savedRead);
    // The stream continues from the driver's state as it is now.
    Writer dump;
    emitStateDump(dump);
    gRes.raw(dump.buf.data(), dump.buf.size());
    out.flush();
    gRes.buf.clear();
    gAll.buf.clear();
}

void initTracker() {
    T = Tracker{};
    T.fboDraw = (GLuint)geti(GL_DRAW_FRAMEBUFFER_BINDING);
    T.fboRead = (GLuint)geti(GL_READ_FRAMEBUFFER_BINDING);
    T.rbo = (GLuint)geti(GL_RENDERBUFFER_BINDING);
    T.prog = (GLuint)geti(GL_CURRENT_PROGRAM);
    T.vao = (GLuint)geti(GL_VERTEX_ARRAY_BINDING);
    T.buf[GL_ARRAY_BUFFER] = (GLuint)geti(GL_ARRAY_BUFFER_BINDING);
    T.buf[GL_UNIFORM_BUFFER] = 0;
    const GLuint elem = (GLuint)geti(GL_ELEMENT_ARRAY_BUFFER_BINDING);
    if (T.vao) T.vaoElem[T.vao] = elem; else T.elem0 = elem;
    T.unpackAlign = geti(GL_UNPACK_ALIGNMENT);
    T.unpackRow = geti(GL_UNPACK_ROW_LENGTH);
    T.unpackSkipRows = geti(GL_UNPACK_SKIP_ROWS);
    T.unpackSkipPix = geti(GL_UNPACK_SKIP_PIXELS);
    const GLint active = geti(GL_ACTIVE_TEXTURE);
    T.unit = (unsigned)(active - GL_TEXTURE0);
    for (unsigned u = 0; u < 32; ++u) {
        glActiveTexture(GL_TEXTURE0 + u);
        T.tex2d[u] = (GLuint)geti(GL_TEXTURE_BINDING_2D);
        T.texCube[u] = (GLuint)geti(GL_TEXTURE_BINDING_CUBE_MAP);
        T.sampler[u] = (GLuint)geti(GL_SAMPLER_BINDING);
    }
    glActiveTexture((GLenum)active);
}

// The GL state a full packet starts from, as command ops.
void emitStateDump(Writer& w) {
    auto op = [&](Op o) -> Writer& { w.op(o); return w; };
    static const GLenum caps[] = {GL_BLEND, GL_CULL_FACE, GL_DEPTH_TEST, GL_SCISSOR_TEST, GL_STENCIL_TEST, GL_POLYGON_OFFSET_FILL};
    for (GLenum c : caps) { op(glIsEnabled(c) ? OpEnable : OpDisable).i32((int32_t)c); }
    op(OpBlendFuncSeparate).i32(geti(GL_BLEND_SRC_RGB)); w.i32(geti(GL_BLEND_DST_RGB)); w.i32(geti(GL_BLEND_SRC_ALPHA)); w.i32(geti(GL_BLEND_DST_ALPHA));
    op(OpBlendEquationSeparate).i32(geti(GL_BLEND_EQUATION_RGB)); w.i32(geti(GL_BLEND_EQUATION_ALPHA));
    op(OpDepthFunc).i32(geti(GL_DEPTH_FUNC));
    GLboolean b = 1;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &b);
    op(OpDepthMask).i32(b);
    GLboolean cm[4] = {1, 1, 1, 1};
    glGetBooleanv(GL_COLOR_WRITEMASK, cm);
    op(OpColorMask).i32(cm[0]); w.i32(cm[1]); w.i32(cm[2]); w.i32(cm[3]);
    op(OpCullFace).i32(geti(GL_CULL_FACE_MODE));
    op(OpFrontFace).i32(geti(GL_FRONT_FACE));
    GLint vp[4] = {};
    glGetIntegerv(GL_VIEWPORT, vp);
    op(OpViewport).i32(vp[0]); w.i32(vp[1]); w.i32(vp[2]); w.i32(vp[3]);
    glGetIntegerv(GL_SCISSOR_BOX, vp);
    op(OpScissor).i32(vp[0]); w.i32(vp[1]); w.i32(vp[2]); w.i32(vp[3]);
    GLfloat cc[4] = {};
    glGetFloatv(GL_COLOR_CLEAR_VALUE, cc);
    op(OpClearColor).f32(cc[0]); w.f32(cc[1]); w.f32(cc[2]); w.f32(cc[3]);
    GLdouble dc = 1;
    glGetDoublev(GL_DEPTH_CLEAR_VALUE, &dc);
    op(OpClearDepth).f64(dc);
    op(OpStencilFunc).i32(geti(GL_STENCIL_FUNC)); w.i32(geti(GL_STENCIL_REF)); w.i32(geti(GL_STENCIL_VALUE_MASK));
    op(OpStencilOp).i32(geti(GL_STENCIL_FAIL)); w.i32(geti(GL_STENCIL_PASS_DEPTH_FAIL)); w.i32(geti(GL_STENCIL_PASS_DEPTH_PASS));
    op(OpStencilMask).i32(geti(GL_STENCIL_WRITEMASK));
    GLfloat po[2] = {};
    glGetFloatv(GL_POLYGON_OFFSET_FACTOR, &po[0]);
    glGetFloatv(GL_POLYGON_OFFSET_UNITS, &po[1]);
    op(OpPolygonOffset).f32(po[0]); w.f32(po[1]);
    GLfloat lw = 1;
    glGetFloatv(GL_LINE_WIDTH, &lw);
    op(OpLineWidth).f32(lw);
    op(OpBindFramebuffer).i32(GL_DRAW_FRAMEBUFFER); w.i32((int32_t)T.fboDraw);
    op(OpBindFramebuffer).i32(GL_READ_FRAMEBUFFER); w.i32((int32_t)T.fboRead);
    op(OpBindRenderbuffer).i32(GL_RENDERBUFFER); w.i32((int32_t)T.rbo);
    op(OpUseProgram).i32((int32_t)T.prog);
    op(OpBindVertexArray).i32((int32_t)T.vao);
    {
        auto it = T.buf.find(GL_ARRAY_BUFFER);
        op(OpBindBuffer).i32(GL_ARRAY_BUFFER); w.i32(it == T.buf.end() ? 0 : (int32_t)it->second);
    }
    if (!T.vao) { op(OpBindBuffer).i32(GL_ELEMENT_ARRAY_BUFFER); w.i32((int32_t)T.elem0); }
    for (unsigned u = 0; u < 32; ++u) {
        if (!T.tex2d[u] && !T.texCube[u] && !T.sampler[u] && u > 15) continue;
        op(OpActiveTexture).i32(GL_TEXTURE0 + (int32_t)u);
        op(OpBindTexture).i32(GL_TEXTURE_2D); w.i32((int32_t)T.tex2d[u]);
        op(OpBindTexture).i32(GL_TEXTURE_CUBE_MAP); w.i32((int32_t)T.texCube[u]);
        op(OpBindSampler).i32((int32_t)u); w.i32((int32_t)T.sampler[u]);
    }
    op(OpActiveTexture).i32(GL_TEXTURE0 + (int32_t)T.unit);
}

void beginPacket() {
    // Clients that came or went.
    std::vector<uint64_t> fresh;
    uint8_t snapshotTextureMode = 0;
    {
        std::lock_guard<std::mutex> lock(gMutex);
        for (uint64_t id : gRemove)
            gClients.erase(std::remove_if(gClients.begin(), gClients.end(), [&](const Client& c) { return c.id == id; }), gClients.end());
        gRemove.clear();
        for (const auto& [id, mode] : gAdd) {
            Client c;
            c.id = id;
            c.snapshotTextureMode = mode;
            c.flow = gRequestedFlow.erase(id) != 0;
            gClients.push_back(std::move(c));
        }
        gAdd.clear();
        gClientCount = gClients.size();
        // Mixed-capability viewers can join the same frame. Capture one
        // wire format per frame; the other viewers start on the next one.
        for (const Client& c : gClients) {
            if (!c.needSnapshot) continue;
            if (fresh.empty()) snapshotTextureMode = c.snapshotTextureMode;
            if (c.snapshotTextureMode == snapshotTextureMode) fresh.push_back(c.id);
        }
    }
    gAll.buf.clear();
    gRes.buf.clear();
    gDump.buf.clear();
    gUniformWrites.clear();
    gUniformBarrier = false;
    gHasDump = false;
    if (gClientCount == 0) { on = false; return; }
    if (!fresh.empty()) {
        on = false;
        initTracker();
        const auto snapStart = std::chrono::steady_clock::now();
        SnapOut out(snapshotTextureMode);
        // The canvas size first, so the page can size its drawing buffer.
        gRes.op(OpCanvas);
        gRes.i32(gW);
        gRes.i32(gH);
        snapshot(out);
        Console::instance().printf(LogLevel::Info, "Vision: web player snapshot for %zu client(s): %.1f MB prepared in %.0f ms",
                                   fresh.size(), (double)out.bytes / (1024.0 * 1024.0),
                                   std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - snapStart).count());
        if (out.textureRefs)
            Console::instance().printf(LogLevel::Info, "Vision: reused %zu texture levels (%.1f MiB of raw pixels)",
                out.reusedLevels, double(out.reusedBytes) / (1024.0 * 1024.0));
        {
            std::lock_guard<std::mutex> lock(gMutex);
            auto chunks = std::make_shared<const std::vector<std::string>>(std::move(out.chunks));
            for (Client& c : gClients) {
                if (std::find(fresh.begin(), fresh.end(), c.id) == fresh.end()) continue;
                c.needSnapshot = false;
                c.snapshot = chunks;
            }
        }
        std::lock_guard<std::mutex> sl(gStatsMutex);
        gStats.snapshots++;
    } else if (!on) {
        initTracker();
    }
    gAll.buf.clear();
    gRes.buf.clear();
    // Canvas size + the state this packet starts from.
    gAll.op(OpCanvas);
    gAll.i32(gW);
    gAll.i32(gH);
    // A slow viewer may have missed the previous frame's Suppress(0).
    gAll.op(OpSuppress);
    gAll.i32(0);
    emitStateDump(gDump);
    gHasDump = true;
    on = true;
}

void flushDeferredUniforms(Client& c) {
    for (const auto& [key, op] : c.uniforms) c.resources += op;
    c.uniforms.clear();
    c.uniformBytes = 0;
}

struct DeferredPacket {
    std::string resources;
    std::map<UniformKey, UniformWrite> uniforms;
    bool prepared = false;

    bool append(Client& c, size_t limit) {
        if (gUniformBarrier) {
            // Relinking, deleting, or writing arrays can invalidate or cross
            // locations. Keep all those operations in their original order.
            flushDeferredUniforms(c);
            if (gRes.size() > limit || c.resources.size() > limit - gRes.size()) return false;
            c.resources += gRes.buf;
            return true;
        }
        if (!prepared) {
            size_t end = 0;
            for (const auto& op : gUniformWrites) {
                resources.append(gRes.buf, end, op.begin - end);
                end = op.end;
                uniforms.insert_or_assign(op.key, op);
            }
            resources.append(gRes.buf, end, gRes.size() - end);
            prepared = true;
        }
        // Uniform writes only affect draws; inside skipped frames retain
        // the last value at each location, not every per-draw transform.
        for (const auto& [key, op] : uniforms) {
            auto& value = c.uniforms[key];
            c.uniformBytes -= value.size();
            value.assign(gRes.buf, op.begin, op.end - op.begin);
            c.uniformBytes += value.size();
        }
        if (resources.size() + c.uniformBytes > limit ||
            c.resources.size() > limit - resources.size() - c.uniformBytes) return false;
        c.resources += resources;
        return true;
    }
};

void sendPacket(bool frameStartPacket) {
    if (gAll.size() == 0 && gRes.size() == 0 && !gHasDump) return;
    std::string full, res;
    DeferredPacket deferred;
    bool haveFull = false, haveRes = false;
    std::vector<uint64_t> dead;
    uint64_t sent = 0;
    {
        std::lock_guard<std::mutex> lock(gMutex);
        for (Client& c : gClients) {
            if (c.needSnapshot) continue;
            size_t backlog = gSink.backlog ? gSink.backlog(c.id) : 0;
            if (c.snapshot) {
                // Bound both the native socket queue (also for older viewers)
                // and, with ACKs, the browser's not-yet-replayed chunks.
                // Do not mix a newer frame's resources into a partial snapshot.
                bool connected = true;
                while (c.snapshotCursor < c.snapshot->size() && backlog <= kBacklogFull &&
                       (!c.flow || c.sent - c.applied < kInFlight)) {
                    const auto& chunk = (*c.snapshot)[c.snapshotCursor];
                    if (!gSink.send || !gSink.send(c.id, chunk)) {
                        connected = false;
                        break;
                    }
                    ++c.snapshotCursor;
                    ++c.sent;
                    sent += chunk.size();
                    backlog += chunk.size();
                }
                if (!connected) { dead.push_back(c.id); continue; }
                if (c.snapshotCursor == c.snapshot->size()) c.snapshot.reset();
            }
            if (!c.bootstrapping && backlog > kBacklogDrop) {
                if (c.flow && gSink.resync) gSink.resync(c.id);
                dead.push_back(c.id);
                continue;
            }
            const bool wantFull = backlog <= kBacklogFull && (!c.stale || gHasDump);
            const bool waitingForSnapshot = c.bootstrapping && !c.firstFramePacket &&
                (c.snapshot || !wantFull || (c.flow && c.sent != c.applied));
            if (waitingForSnapshot || (c.flow && (!wantFull || c.sent - c.applied >= kInFlight))) {
                // Skip obsolete draws, but retain ordered uploads, uniforms
                // and deletes, including updates made during bootstrapping.
                const size_t limit = c.bootstrapping ? kBootstrapResources : kPendingResources;
                if (!deferred.append(c, limit)) {
                    Console::instance().printf(LogLevel::Info, "Vision: viewer reload after exceeding the %zu MiB resource buffer%s",
                                               limit >> 20, c.bootstrapping ? " during startup" : "");
                    if (gSink.resync) gSink.resync(c.id);
                    dead.push_back(c.id);
                    continue;
                }
                c.stale = true;
                if (frameStartPacket) {
                    std::lock_guard<std::mutex> sl(gStatsMutex);
                    gStats.droppedFrames++;
                }
                continue;
            }
            const std::string* msg = nullptr;
            std::string catchUp;
            const bool wasBootstrapping = c.bootstrapping;
            if (wantFull && (!c.resources.empty() || !c.uniforms.empty())) {
                flushDeferredUniforms(c);
                c.resources += gDump.buf;
                c.resources += gAll.buf;
                catchUp = pack(c.resources);
                if (wasBootstrapping) std::string().swap(c.resources);
                else c.resources.clear();
                msg = &catchUp;
                c.stale = false;
            } else if (wantFull) {
                if (!haveFull) {
                    std::string payload = (gHasDump ? gDump.buf : std::string()) + gAll.buf;
                    full = pack(payload);
                    haveFull = true;
                }
                msg = &full;
                c.stale = false;
            } else {
                if (!haveRes) { res = pack(gRes.buf); haveRes = true; }
                msg = &res;
                c.stale = true;
                std::lock_guard<std::mutex> sl(gStatsMutex);
                gStats.resourceOnly++;
                if (frameStartPacket) gStats.droppedFrames++;
            }
            if (gSink.send && gSink.send(c.id, *msg)) {
                sent += msg->size();
                ++c.sent;
                if (wantFull && frameStartPacket && c.bootstrapping && !c.firstFramePacket) {
                    c.firstFramePacket = c.sent;
                    if (!c.flow) c.bootstrapping = false;
                }
            } else dead.push_back(c.id);
        }
        for (uint64_t id : dead)
            gClients.erase(std::remove_if(gClients.begin(), gClients.end(), [&](const Client& c) { return c.id == id; }), gClients.end());
        gClientCount = gClients.size();
    }
    std::lock_guard<std::mutex> sl(gStatsMutex);
    gStats.packets++;
    gStats.bytes += sent;
    gStats.lastFrameBytes = sent;
    gWindowBytes += sent;
    if (frameStartPacket) gWindowFrames++;
    const auto now = std::chrono::steady_clock::now();
    const double dt = std::chrono::duration<double>(now - gWindowStart).count();
    if (dt >= 1.0) {
        gStats.bytesPerSecond = (double)gWindowBytes / dt;
        gStats.framesPerSecond = (double)gWindowFrames / dt;
        gWindowBytes = gWindowFrames = 0;
        gWindowStart = now;
    }
    gHasDump = false;
    gDump.buf.clear();
}

void maybeFlush() {
    if (gAll.size() < kChunk && gRes.size() < kChunk) return;
    sendPacket(false);
    gAll.buf.clear();
    gRes.buf.clear();
    gUniformWrites.clear();
    gUniformBarrier = false;
}

} // namespace

// ---- the Stream API --------------------------------------------------------

Stream& Stream::get() {
    static Stream s;
    return s;
}
void Stream::setSink(Sink sink) { gSink = std::move(sink); }
void Stream::addClient(uint64_t id, uint8_t snapshotTextureMode) {
    std::lock_guard<std::mutex> lock(gMutex);
    gAdd.emplace_back(id, snapshotTextureMode);
    gClientCount = gClients.size() + gAdd.size();
}
void Stream::removeClient(uint64_t id) {
    std::lock_guard<std::mutex> lock(gMutex);
    std::erase_if(gAdd, [id](const auto& pending) { return pending.first == id; });
    gRequestedFlow.erase(id);
    gRemove.push_back(id);
}
void Stream::acknowledge(uint64_t id, uint64_t packets) {
    std::lock_guard<std::mutex> lock(gMutex);
    for (Client& c : gClients) {
        if (c.id != id) continue;
        if (packets == 0) c.flow = true;
        else if (c.flow && packets > c.applied && packets <= c.sent) {
            c.applied = packets;
            if (c.firstFramePacket && packets >= c.firstFramePacket) c.bootstrapping = false;
        }
        return;
    }
    if (packets == 0 && std::any_of(gAdd.begin(), gAdd.end(), [id](const auto& pending) {
            return pending.first == id;
        }))
        gRequestedFlow.insert(id);
}
size_t Stream::clientCount() const { return gClientCount; }
bool Stream::recordingFrame() const { return on; }
Stats Stream::stats() const {
    std::lock_guard<std::mutex> lock(gStatsMutex);
    Stats s = gStats;
    s.clients = gClientCount;
    return s;
}
void Stream::setHello(const std::string&) {}

void Stream::frameEnd(unsigned presentFbo, int width, int height) {
    if (!gThreadSet) { gGlThread = std::this_thread::get_id(); gThreadSet = true; }
    gW = width;
    gH = height;
    gPresentFbo = presentFbo;
    if (!on) return;
    E(OpPresent).u(presentFbo).i(width).i(height);
    E(OpSuppress).i(1);  // the dev panel (and anything after) is not part of the canvas
}

void Stream::frameStart() {
    if (!gThreadSet) { gGlThread = std::this_thread::get_id(); gThreadSet = true; }
    if (on) {
        E(OpSuppress).i(0);
        sendPacket(true);
    }
    beginPacket();
}

// ---- the recorders (called by the wrappers after the native call) -----------

void enable(GLenum cap, bool value) { if (!ok()) return; E(value ? OpEnable : OpDisable).i(cap); }
void blendFunc(GLenum s, GLenum d) { if (!ok()) return; E(OpBlendFunc).i(s).i(d); }
void blendFuncSeparate(GLenum a, GLenum b, GLenum c, GLenum d) { if (!ok()) return; E(OpBlendFuncSeparate).i(a).i(b).i(c).i(d); }
void blendEquationSeparate(GLenum a, GLenum b) { if (!ok()) return; E(OpBlendEquationSeparate).i(a).i(b); }
void depthFunc(GLenum f) { if (!ok()) return; E(OpDepthFunc).i(f); }
void depthMask(GLboolean m) { if (!ok()) return; E(OpDepthMask).i(m); }
void colorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) { if (!ok()) return; E(OpColorMask).i(r).i(g).i(b).i(a); }
void cullFace(GLenum m) { if (!ok()) return; E(OpCullFace).i(m); }
void frontFace(GLenum m) { if (!ok()) return; E(OpFrontFace).i(m); }
void viewport(GLint x, GLint y, GLsizei w, GLsizei h) { if (!ok()) return; E(OpViewport).i(x).i(y).i(w).i(h); }
void scissor(GLint x, GLint y, GLsizei w, GLsizei h) { if (!ok()) return; E(OpScissor).i(x).i(y).i(w).i(h); }
void clearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { if (!ok()) return; E(OpClearColor).f(r).f(g).f(b).f(a); }
void clearDepth(GLdouble d) { if (!ok()) return; E(OpClearDepth).d(d); }
void clearStencil(GLint s) { if (!ok()) return; E(OpClearStencil).i(s); }
void clear(GLbitfield m) { if (!ok()) return; E(OpClear).i((int32_t)m); }
void stencilFunc(GLenum f, GLint r, GLuint m) { if (!ok()) return; E(OpStencilFunc).i(f).i(r).u(m); }
void stencilOp(GLenum a, GLenum b, GLenum c) { if (!ok()) return; E(OpStencilOp).i(a).i(b).i(c); }
void stencilMask(GLuint m) { if (!ok()) return; E(OpStencilMask).u(m); }
void polygonOffset(GLfloat f, GLfloat u) { if (!ok()) return; E(OpPolygonOffset).f(f).f(u); }
void lineWidth(GLfloat w) { if (!ok()) return; E(OpLineWidth).f(w); }
void polygonMode(GLenum f, GLenum m) { if (!ok()) return; E(OpPolygonMode).i(f).i(m); }

void bindFramebuffer(GLenum t, GLuint id) {
    if (!ok()) return;
    if (t == GL_FRAMEBUFFER || t == GL_DRAW_FRAMEBUFFER) T.fboDraw = id;
    if (t == GL_FRAMEBUFFER || t == GL_READ_FRAMEBUFFER) T.fboRead = id;
    E(OpBindFramebuffer).i(t).u(id);
}
void bindRenderbuffer(GLenum t, GLuint id) { if (!ok()) return; T.rbo = id; E(OpBindRenderbuffer).i(t).u(id); }
void useProgram(GLuint p) { if (!ok()) return; T.prog = p; E(OpUseProgram).u(p); }
void bindVertexArray(GLuint v) { if (!ok()) return; T.vao = v; E(OpBindVertexArray).u(v); }
void bindBuffer(GLenum t, GLuint b) {
    if (!ok()) return;
    if (t == GL_ELEMENT_ARRAY_BUFFER) {
        if (T.vao) { T.vaoElem[T.vao] = b; E(OpVaoElementBuffer).u(T.vao).u(b); }
        else { T.elem0 = b; E(OpBindBuffer).i(t).u(b); }
        return;
    }
    T.buf[t] = b;
    if (t == GL_ARRAY_BUFFER || t == GL_UNIFORM_BUFFER) E(OpBindBuffer).i(t).u(b);
}
void activeTexture(GLenum u) { if (!ok()) return; T.unit = (unsigned)(u - GL_TEXTURE0); E(OpActiveTexture).i(u); }
void bindTexture(GLenum t, GLuint id) {
    if (!ok()) return;
    const unsigned u = T.unit < 32 ? T.unit : 0;
    if (t == GL_TEXTURE_2D) T.tex2d[u] = id;
    else if (t == GL_TEXTURE_CUBE_MAP) T.texCube[u] = id;
    E(OpBindTexture).i(t).u(id);
}
void bindSampler(GLuint unit, GLuint s) { if (!ok()) return; if (unit < 32) T.sampler[unit] = s; E(OpBindSampler).u(unit).u(s); }
void bindBufferBase(GLenum t, GLuint i, GLuint b) { if (!ok()) return; T.buf[t] = b; E(OpBindBufferBase).i(t).u(i).u(b); }
void drawArrays(GLenum m, GLint first, GLsizei n) { if (!ok()) return; E(OpDrawArrays).i(m).i(first).i(n); }
void drawArraysInstanced(GLenum m, GLint first, GLsizei n, GLsizei count) {
    if (!ok()) return;
    E(OpDrawArraysInstanced).i(m).i(first).i(n).i(count);
}
void drawElements(GLenum m, GLsizei n, GLenum t, const void* offset) {
    if (!ok()) return;
    E(OpDrawElements).i(m).i(n).i(t).i((int64_t)(intptr_t)offset);
}
void multiDrawElements(GLenum m, const GLsizei* counts, GLenum t, const void* const* offsets, GLsizei n) {
    if (!ok()) return;
    for (GLsizei k = 0; k < n; ++k) E(OpDrawElements).i(m).i(counts[k]).i(t).i((int64_t)(intptr_t)offsets[k]);
}
void blitFramebuffer(GLint a, GLint b, GLint c, GLint d, GLint e, GLint f, GLint g, GLint h, GLbitfield mask, GLenum filter) {
    if (!ok()) return;
    E(OpBlitFramebuffer).i(a).i(b).i(c).i(d).i(e).i(f).i(g).i(h).i((int32_t)mask).i(filter);
}
void copyTexSubImage2D(GLenum t, GLint l, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h) {
    if (!ok()) return;
    E(OpCopyTexSubImage2D).i(t).i(l).i(xo).i(yo).i(x).i(y).i(w).i(h);
}

void gen(int kind, GLsizei n, const GLuint* ids) {
    if (!ok() || n <= 0) return;
    static const Op ops[] = {OpGenTextures, OpGenBuffers, OpGenVertexArrays, OpGenFramebuffers, OpGenRenderbuffers, OpGenSamplers};
    E(ops[kind]).ids(ids, (size_t)n);
}
void del(int kind, GLsizei n, const GLuint* ids) {
    if (!ok() || n <= 0) return;
    static const Op ops[] = {OpDeleteTextures, OpDeleteBuffers, OpDeleteVertexArrays, OpDeleteFramebuffers, OpDeleteRenderbuffers, OpDeleteSamplers};
    E(ops[kind]).ids(ids, (size_t)n);
    // A deleted object that was bound falls back to 0 natively.
    for (GLsizei k = 0; k < n; ++k) {
        const GLuint id = ids[k];
        if (kind == 0) for (unsigned u = 0; u < 32; ++u) { if (T.tex2d[u] == id) T.tex2d[u] = 0; if (T.texCube[u] == id) T.texCube[u] = 0; }
        if (kind == 1) for (auto& kv : T.buf) if (kv.second == id) kv.second = 0;
        if (kind == 2 && T.vao == id) T.vao = 0;
        if (kind == 3) { if (T.fboDraw == id) T.fboDraw = 0; if (T.fboRead == id) T.fboRead = 0; }
        if (kind == 4 && T.rbo == id) T.rbo = 0;
    }
}
void createShader(GLuint id, GLenum type) {
    if (!ok()) return;
    if (!supportedShader(type)) { gSkippedShaders.insert(id); return; }
    gSkippedShaders.erase(id);
    E(OpCreateShader).u(id).i(type);
}
void shaderSource(GLuint id, GLsizei count, const GLchar* const* strings, const GLint* lengths) {
    if (!ok() || gSkippedShaders.count(id)) return;
    std::string src;
    for (GLsizei k = 0; k < count; ++k) {
        if (!strings[k]) continue;
        if (lengths && lengths[k] >= 0) src.append(strings[k], (size_t)lengths[k]);
        else src += strings[k];
    }
    if (!esCompatible(src)) {
        gSkippedShaders.insert(id);
        E(OpDeleteShader).u(id);
        return;
    }
    GLint type = 0;
    glGetShaderiv(id, GL_SHADER_TYPE, &type);
    E(OpShaderSource).u(id).s(toEs300(src, type == GL_FRAGMENT_SHADER));
}
void compileShader(GLuint id) { if (!ok() || gSkippedShaders.count(id)) return; E(OpCompileShader).u(id); }
void deleteShader(GLuint id) { if (!ok()) return; if (!gSkippedShaders.erase(id)) E(OpDeleteShader).u(id); }
void createProgram(GLuint id) { if (!ok()) return; gUniformBarrier = true; E(OpCreateProgram).u(id); }
void attachShader(GLuint p, GLuint s) { if (!ok() || gSkippedShaders.count(s)) return; E(OpAttachShader).u(p).u(s); }
void linkProgram(GLuint p) {
    if (!ok()) return;
    gUniformBarrier = true;
    E(OpLinkProgram).u(p);
    // The values torch's shaders give their uniforms (initializers) reach the page here.
    GLint linked = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &linked);
    if (linked) emitProgramUniforms(p);
}
void deleteProgram(GLuint p) { if (!ok()) return; gUniformBarrier = true; E(OpDeleteProgram).u(p); if (T.prog == p) T.prog = 0; }
void uniformLoc(GLuint prog, GLint loc, const GLchar* name) { if (!ok()) return; E(OpUniformLoc).u(prog).i(loc).s(name ? name : ""); }

namespace {
// Tightly packed copy of an upload (unpack alignment/row length applied), with BGRA turned into RGBA.
bool packPixels(GLsizei w, GLsizei h, GLenum& format, GLenum type, const void* px, std::string& out) {
    out.clear();
    if (!px) return true;
    if (boundBuffer(GL_PIXEL_UNPACK_BUFFER)) return false;
    const size_t bpp = pixelSize(format, type);
    if (!bpp || w <= 0 || h <= 0) return false;
    const size_t rowPixels = T.unpackRow > 0 ? (size_t)T.unpackRow : (size_t)w;
    const size_t align = (size_t)std::max(T.unpackAlign, 1);
    size_t stride = rowPixels * bpp;
    stride = (stride + align - 1) / align * align;
    const char* base = (const char*)px + (size_t)T.unpackSkipRows * stride + (size_t)T.unpackSkipPix * bpp;
    const size_t rowBytes = (size_t)w * bpp;
    out.resize(rowBytes * (size_t)h);
    for (GLsizei y = 0; y < h; ++y) memcpy(&out[(size_t)y * rowBytes], base + (size_t)y * stride, rowBytes);
    if ((format == GL_BGRA || format == GL_BGR) && type == GL_UNSIGNED_BYTE) {
        const size_t ch = format == GL_BGRA ? 4 : 3;
        for (size_t k = 0; k + ch <= out.size(); k += ch) std::swap(out[k], out[k + 2]);
        format = format == GL_BGRA ? GL_RGBA : GL_RGB;
    }
    return true;
}
} // namespace

void texImage2D(GLenum t, GLint level, GLint internal, GLsizei w, GLsizei h, GLint border, GLenum format, GLenum type, const void* px) {
    if (!ok()) return;
    const GLuint tex = boundTex(t);
    if (!tex) return;
    std::string data;
    if (!packPixels(w, h, format, type, px, data)) {
        static bool warned = false;
        if (!warned) { warned = true; Console::instance().printf(LogLevel::Warn, "Vision: a texture upload could not be mirrored (format 0x%x type 0x%x)", format, type); }
        data.clear();
    }
    E(OpTexImage2D).u(tex).i(t).i(level).i(internal).i(w).i(h).i(border).i(format).i(type).b(data.data(), data.size());
    maybeFlush();
}
void texSubImage2D(GLenum t, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, const void* px) {
    if (!ok()) return;
    const GLuint tex = boundTex(t);
    if (!tex) return;
    std::string data;
    if (!px || !packPixels(w, h, format, type, px, data)) return;
    E(OpTexSubImage2D).u(tex).i(t).i(level).i(x).i(y).i(w).i(h).i(format).i(type).b(data.data(), data.size());
    maybeFlush();
}
void texStorage2D(GLenum t, GLsizei levels, GLenum internal, GLsizei w, GLsizei h) {
    if (!ok()) return;
    const GLuint tex = boundTex(t);
    if (tex) E(OpTexStorage2D).u(tex).i(t).i(levels).i(internal).i(w).i(h);
}
void texParameteri(GLenum t, GLenum pname, GLint v) { if (!ok()) return; if (GLuint tex = boundTex(t)) E(OpTexParameteri).u(tex).i(texBindTarget(t)).i(pname).i(v); }
void texParameterf(GLenum t, GLenum pname, GLfloat v) { if (!ok()) return; if (GLuint tex = boundTex(t)) E(OpTexParameterf).u(tex).i(texBindTarget(t)).i(pname).f(v); }
void samplerParameteri(GLuint s, GLenum pname, GLint v) { if (!ok()) return; E(OpSamplerParameteri).u(s).i(pname).i(v); }
void samplerParameterf(GLuint s, GLenum pname, GLfloat v) { if (!ok()) return; E(OpSamplerParameterf).u(s).i(pname).f(v); }
void generateMipmap(GLenum t) { if (!ok()) return; if (GLuint tex = boundTex(t)) E(OpGenerateMipmap).u(tex).i(texBindTarget(t)); }
void renderbufferStorage(GLenum, GLenum internal, GLsizei w, GLsizei h) { if (!ok()) return; if (T.rbo) E(OpRenderbufferStorage).u(T.rbo).i(internal).i(w).i(h); }
void framebufferTexture2D(GLenum target, GLenum att, GLenum textarget, GLuint tex, GLint level) {
    if (!ok()) return;
    const GLuint fbo = target == GL_READ_FRAMEBUFFER ? T.fboRead : T.fboDraw;
    if (fbo) E(OpFramebufferTexture2D).u(fbo).i(att).i(textarget).u(tex).i(level);
}
void framebufferRenderbuffer(GLenum target, GLenum att, GLenum rbtarget, GLuint rb) {
    if (!ok()) return;
    const GLuint fbo = target == GL_READ_FRAMEBUFFER ? T.fboRead : T.fboDraw;
    if (fbo) E(OpFramebufferRenderbuffer).u(fbo).i(att).i(rbtarget).u(rb);
}
void drawBuffer(GLenum mode) {
    if (!ok() || !T.fboDraw) return;
    const uint32_t m = mode;
    E(OpDrawBuffers).u(T.fboDraw).ids(&m, 1);
}
void drawBuffers(GLsizei n, const GLenum* bufs) {
    if (!ok() || !T.fboDraw || n <= 0) return;
    std::vector<uint32_t> v(bufs, bufs + n);
    E(OpDrawBuffers).u(T.fboDraw).ids(v.data(), v.size());
}
void readBuffer(GLenum mode) { if (!ok() || !T.fboRead) return; E(OpReadBufferFbo).u(T.fboRead).i(mode); }
void bufferData(GLenum t, GLsizeiptr size, const void* data, GLenum usage, bool drawOnly) {
    if (!ok()) return;
    const GLuint buf = boundBuffer(t);
    if (!buf) return;
    E(OpBufferData, drawOnly).u(buf).i(t).i((int64_t)size).i(usage).b(data, data ? (size_t)size : 0);
    maybeFlush();
}
void bufferSubData(GLenum t, GLintptr off, GLsizeiptr size, const void* data) {
    if (!ok() || !data) return;
    const GLuint buf = boundBuffer(t);
    if (!buf) return;
    E(OpBufferSubData).u(buf).i(t).i((int64_t)off).b(data, (size_t)size);
    maybeFlush();
}
void vertexAttribPointer(GLuint idx, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void* ptr) {
    if (!ok()) return;
    const GLuint buf = boundBuffer(GL_ARRAY_BUFFER);
    if (!buf) return;  // client-side arrays are not used by torch
    E(OpVertexAttribPointer).u(T.vao).u(idx).i(size).i(type).i(norm).i(stride).i((int64_t)(intptr_t)ptr).u(buf);
}
void vertexAttribDivisor(GLuint idx, GLuint divisor) {
    if (!ok()) return;
    E(OpVertexAttribDivisor).u(T.vao).u(idx).u(divisor);
}
void enableVertexAttrib(GLuint idx, bool value) { if (!ok()) return; E(value ? OpEnableVertexAttrib : OpDisableVertexAttrib).u(T.vao).u(idx); }
void uniform(int kind, GLint loc, GLsizei count, const void* data) {
    if (!ok() || loc < 0 || !T.prog) return;
    static const size_t floats[] = {0, 1, 2, 3, 4, 1, 16, 16};
    const size_t start = gRes.size();
    if (count != 1) gUniformBarrier = true;
    if (kind == 7) {  // transposed matrices: WebGL has no transpose flag
        std::vector<float> m((size_t)count * 16);
        const float* s = (const float*)data;
        for (GLsizei k = 0; k < count; ++k)
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 4; ++c) m[(size_t)k * 16 + (size_t)c * 4 + (size_t)r] = s[(size_t)k * 16 + (size_t)r * 4 + (size_t)c];
        E(OpUniform).u(T.prog).i(loc).i(UniformMat4).b(m.data(), m.size() * 4);
    } else {
        E(OpUniform).u(T.prog).i(loc).i(kind).b(data, floats[kind] * 4 * (size_t)std::max(count, 1));
    }
    if (!gUniformBarrier) gUniformWrites.push_back({{T.prog, loc}, start, gRes.size()});
}
void pixelStorei(GLenum pname, GLint v) {
    if (!ok()) return;
    switch (pname) {
        case GL_UNPACK_ALIGNMENT: T.unpackAlign = v; break;
        case GL_UNPACK_ROW_LENGTH: T.unpackRow = v; break;
        case GL_UNPACK_SKIP_ROWS: T.unpackSkipRows = v; break;
        case GL_UNPACK_SKIP_PIXELS: T.unpackSkipPix = v; break;
        default: break;
    }
}

} // namespace GLS
