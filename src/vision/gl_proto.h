#pragma once
// The GL command stream wire format: torch mirrors the OpenGL calls that draw
// its canvas to a WebGL2 player page. One packet is a run of ops; an op is a
// one-byte id followed by arguments encoded per its signature:
//   i  32-bit integer (little endian; signed values travel as their u32 bits)
//   f  32-bit float      d  64-bit float
//   b  blob: u32 length + bytes        s  string: same as a blob
//   I  array of u32: u32 count + items
// Ops are either "resource" ops (create/delete/upload/parameter changes that name
// their object explicitly, so they replay correctly in any order of frames) or
// "command" ops (state, binds, draws, present). A client that falls behind gets
// only the resource ops of a frame; the next full frame starts with a state dump.
// Pure code: no GL, no engine (unit-tested).
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace GLS {

enum Op : uint8_t {
    // ---- commands -------------------------------------------------------
    OpEnable = 1, OpDisable, OpBlendFunc, OpBlendFuncSeparate, OpBlendEquationSeparate, OpDepthFunc,
    OpDepthMask, OpColorMask, OpCullFace, OpFrontFace, OpViewport, OpScissor, OpClearColor,
    OpClearDepth, OpClearStencil, OpClear, OpStencilFunc, OpStencilOp, OpStencilMask,
    OpPolygonOffset, OpLineWidth, OpPolygonMode, OpBindFramebuffer, OpBindRenderbuffer,
    OpUseProgram, OpBindVertexArray, OpBindBuffer, OpActiveTexture, OpBindTexture, OpBindSampler,
    OpBindBufferBase, OpDrawArrays, OpDrawElements, OpBlitFramebuffer, OpCopyTexSubImage2D, OpDrawArraysInstanced = 36,
    // ---- resources ------------------------------------------------------
    OpGenTextures = 40, OpDeleteTextures, OpGenBuffers, OpDeleteBuffers, OpGenVertexArrays,
    OpDeleteVertexArrays, OpGenFramebuffers, OpDeleteFramebuffers, OpGenRenderbuffers,
    OpDeleteRenderbuffers, OpGenSamplers, OpDeleteSamplers, OpCreateShader, OpShaderSource,
    OpCompileShader, OpDeleteShader, OpCreateProgram, OpAttachShader, OpLinkProgram,
    OpDeleteProgram, OpUniformLoc, OpTexImage2D, OpTexSubImage2D, OpTexStorage2D, OpTexParameteri,
    OpTexParameterf, OpSamplerParameteri, OpSamplerParameterf, OpGenerateMipmap,
    OpRenderbufferStorage, OpFramebufferTexture2D, OpFramebufferRenderbuffer, OpDrawBuffers,
    OpReadBufferFbo, OpBufferData, OpBufferSubData, OpVertexAttribPointer, OpEnableVertexAttrib,
    OpDisableVertexAttrib, OpVaoElementBuffer, OpUniform, OpVertexAttribDivisor = 81,
    // Optional snapshot texture payloads, negotiated with snaptex=1.
    OpSnapshotTexData = 82, OpSnapshotTexImage2D, OpSnapshotTexClear, OpSnapshotTexDrop = 85,
    // ---- frame ----------------------------------------------------------
    OpCanvas = 100, OpPresent, OpSuppress,
    OpMax
};

struct OpInfo {
    Op op;
    const char* name;
    const char* sig;
    bool resource;
};

// nullptr for an unknown id.
const OpInfo* opInfo(uint8_t op);
// Uniform kinds of OpUniform's first blob.
enum UniformKind : uint32_t { UniformF1 = 1, UniformF2, UniformF3, UniformF4, UniformI1, UniformMat4 };

class Writer {
public:
    void op(Op o) { buf.push_back((char)o); }
    void u8(uint8_t v) { buf.push_back((char)v); }
    void u32(uint32_t v) { raw(&v, 4); }
    void i32(int32_t v) { raw(&v, 4); }
    void f32(float v) { raw(&v, 4); }
    void f64(double v) { raw(&v, 8); }
    void blob(const void* p, size_t n) { u32((uint32_t)n); if (n) raw(p, n); }
    void str(const std::string& s) { blob(s.data(), s.size()); }
    void ids(const uint32_t* p, size_t n) { u32((uint32_t)n); if (n) raw(p, n * 4); }
    void raw(const void* p, size_t n) { buf.append((const char*)p, n); }
    size_t size() const { return buf.size(); }
    std::string buf;
};

struct Value {
    char kind = 0;                 // i f d b s I
    int64_t i = 0;                 // i (sign extended from 32 bits)
    double d = 0;                  // f, d
    std::string blob;              // b, s
    std::vector<uint32_t> ids;     // I
};

class Reader {
public:
    Reader(const char* p, size_t n) : p(p), end(p + n) {}
    explicit Reader(const std::string& s) : p(s.data()), end(s.data() + s.size()) {}
    bool done() const { return p >= end; }
    bool ok = true;
    bool get(void* out, size_t n) {
        if ((size_t)(end - p) < n) { ok = false; return false; }
        memcpy(out, p, n);
        p += n;
        return true;
    }
    const char* cur() const { return p; }
    bool skip(size_t n) { if ((size_t)(end - p) < n) { ok = false; return false; } p += n; return true; }
private:
    const char* p;
    const char* end;
};

// Decodes the next op generically by its signature. False at the end or on
// malformed data (reader.ok turns false).
bool decodeOp(Reader& r, const OpInfo*& info, std::vector<Value>& args);

// Size in bytes of one row of `w` pixels of (format, type), or 0 if unknown.
size_t pixelSize(uint32_t format, uint32_t type);

// Rewrites a desktop GLSL 3.30 core shader (torch's own) as GLSL ES 3.00 for WebGL2.
// Deterministic. isFragment selects the stage's output handling.
std::string toEs300(const std::string& source, bool isFragment);

} // namespace GLS
