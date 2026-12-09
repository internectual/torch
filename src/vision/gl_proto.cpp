#include "vision/gl_proto.h"

#include <cstdio>

namespace GLS {

namespace {
const OpInfo kOps[] = {
    {OpEnable, "Enable", "i", false}, {OpDisable, "Disable", "i", false},
    {OpBlendFunc, "BlendFunc", "ii", false}, {OpBlendFuncSeparate, "BlendFuncSeparate", "iiii", false},
    {OpBlendEquationSeparate, "BlendEquationSeparate", "ii", false}, {OpDepthFunc, "DepthFunc", "i", false},
    {OpDepthMask, "DepthMask", "i", false}, {OpColorMask, "ColorMask", "iiii", false},
    {OpCullFace, "CullFace", "i", false}, {OpFrontFace, "FrontFace", "i", false},
    {OpViewport, "Viewport", "iiii", false}, {OpScissor, "Scissor", "iiii", false},
    {OpClearColor, "ClearColor", "ffff", false}, {OpClearDepth, "ClearDepth", "d", false},
    {OpClearStencil, "ClearStencil", "i", false}, {OpClear, "Clear", "i", false},
    {OpStencilFunc, "StencilFunc", "iii", false}, {OpStencilOp, "StencilOp", "iii", false},
    {OpStencilMask, "StencilMask", "i", false}, {OpPolygonOffset, "PolygonOffset", "ff", false},
    {OpLineWidth, "LineWidth", "f", false}, {OpPolygonMode, "PolygonMode", "ii", false},
    {OpBindFramebuffer, "BindFramebuffer", "ii", false}, {OpBindRenderbuffer, "BindRenderbuffer", "ii", false},
    {OpUseProgram, "UseProgram", "i", false}, {OpBindVertexArray, "BindVertexArray", "i", false},
    {OpBindBuffer, "BindBuffer", "ii", false}, {OpActiveTexture, "ActiveTexture", "i", false},
    {OpBindTexture, "BindTexture", "ii", false}, {OpBindSampler, "BindSampler", "ii", false},
    {OpBindBufferBase, "BindBufferBase", "iii", false}, {OpDrawArrays, "DrawArrays", "iii", false},
    {OpDrawElements, "DrawElements", "iiii", false},
    {OpDrawArraysInstanced, "DrawArraysInstanced", "iiii", false},
    {OpBlitFramebuffer, "BlitFramebuffer", "iiiiiiiiii", false},
    {OpCopyTexSubImage2D, "CopyTexSubImage2D", "iiiiiiii", false},

    {OpGenTextures, "GenTextures", "I", true}, {OpDeleteTextures, "DeleteTextures", "I", true},
    {OpGenBuffers, "GenBuffers", "I", true}, {OpDeleteBuffers, "DeleteBuffers", "I", true},
    {OpGenVertexArrays, "GenVertexArrays", "I", true}, {OpDeleteVertexArrays, "DeleteVertexArrays", "I", true},
    {OpGenFramebuffers, "GenFramebuffers", "I", true}, {OpDeleteFramebuffers, "DeleteFramebuffers", "I", true},
    {OpGenRenderbuffers, "GenRenderbuffers", "I", true}, {OpDeleteRenderbuffers, "DeleteRenderbuffers", "I", true},
    {OpGenSamplers, "GenSamplers", "I", true}, {OpDeleteSamplers, "DeleteSamplers", "I", true},
    {OpCreateShader, "CreateShader", "ii", true}, {OpShaderSource, "ShaderSource", "is", true},
    {OpCompileShader, "CompileShader", "i", true}, {OpDeleteShader, "DeleteShader", "i", true},
    {OpCreateProgram, "CreateProgram", "i", true}, {OpAttachShader, "AttachShader", "ii", true},
    {OpLinkProgram, "LinkProgram", "i", true}, {OpDeleteProgram, "DeleteProgram", "i", true},
    {OpUniformLoc, "UniformLoc", "iis", true},
    {OpTexImage2D, "TexImage2D", "iiiiiiiiib", true}, {OpTexSubImage2D, "TexSubImage2D", "iiiiiiiiib", true},
    {OpTexStorage2D, "TexStorage2D", "iiiiii", true}, {OpTexParameteri, "TexParameteri", "iiii", true},
    {OpTexParameterf, "TexParameterf", "iiif", true}, {OpSamplerParameteri, "SamplerParameteri", "iii", true},
    {OpSamplerParameterf, "SamplerParameterf", "iif", true}, {OpGenerateMipmap, "GenerateMipmap", "ii", true},
    {OpRenderbufferStorage, "RenderbufferStorage", "iiii", true},
    {OpFramebufferTexture2D, "FramebufferTexture2D", "iiiii", true},
    {OpFramebufferRenderbuffer, "FramebufferRenderbuffer", "iiii", true},
    {OpDrawBuffers, "DrawBuffers", "iI", true}, {OpReadBufferFbo, "ReadBufferFbo", "ii", true},
    {OpBufferData, "BufferData", "iiiib", true}, {OpBufferSubData, "BufferSubData", "iiib", true},
    {OpVertexAttribPointer, "VertexAttribPointer", "iiiiiiii", true},
    {OpEnableVertexAttrib, "EnableVertexAttrib", "ii", true},
    {OpVertexAttribDivisor, "VertexAttribDivisor", "iii", true},
    {OpDisableVertexAttrib, "DisableVertexAttrib", "ii", true},
    {OpVaoElementBuffer, "VaoElementBuffer", "ii", true}, {OpUniform, "Uniform", "iiib", true},

    {OpSnapshotTexData, "SnapshotTexData", "ib", true},
    {OpSnapshotTexImage2D, "SnapshotTexImage2D", "iiiiiiiiii", true},
    {OpSnapshotTexClear, "SnapshotTexClear", "", true},
    {OpSnapshotTexDrop, "SnapshotTexDrop", "I", true},
    {OpCanvas, "Canvas", "ii", false}, {OpPresent, "Present", "iii", false}, {OpSuppress, "Suppress", "i", false},
};
const OpInfo* gIndex[256];
bool gBuilt = false;
void build() {
    for (auto& p : gIndex) p = nullptr;
    for (const OpInfo& o : kOps) gIndex[o.op] = &o;
    gBuilt = true;
}
} // namespace

const OpInfo* opInfo(uint8_t op) {
    if (!gBuilt) build();
    return gIndex[op];
}

bool decodeOp(Reader& r, const OpInfo*& info, std::vector<Value>& args) {
    args.clear();
    if (r.done()) return false;
    uint8_t id = 0;
    r.get(&id, 1);
    info = opInfo(id);
    if (!info) { r.ok = false; return false; }
    for (const char* s = info->sig; *s; ++s) {
        Value v;
        v.kind = *s;
        switch (*s) {
            case 'i': { int32_t x = 0; r.get(&x, 4); v.i = x; break; }
            case 'f': { float x = 0; r.get(&x, 4); v.d = x; break; }
            case 'd': { double x = 0; r.get(&x, 8); v.d = x; break; }
            case 'b': case 's': {
                uint32_t n = 0;
                r.get(&n, 4);
                if (!r.ok || (size_t)n > (size_t)1 << 30) { r.ok = false; return false; }
                const char* at = r.cur();
                if (!r.skip(n)) return false;
                v.blob.assign(at, n);
                break;
            }
            case 'I': {
                uint32_t n = 0;
                r.get(&n, 4);
                if (!r.ok || n > (1u << 24)) { r.ok = false; return false; }
                v.ids.resize(n);
                for (uint32_t k = 0; k < n; ++k) r.get(&v.ids[k], 4);
                break;
            }
        }
        if (!r.ok) return false;
        args.push_back(std::move(v));
    }
    return true;
}

size_t pixelSize(uint32_t format, uint32_t type) {
    switch (type) {
        case 0x8363: case 0x8033: case 0x8034: return 2;                    // packed 16-bit
        case 0x8035: case 0x84FA: case 0x8367: case 0x8368: return 4;       // packed 32-bit
        case 0x8D8F: return 0;
    }
    size_t channels = 0;
    switch (format) {
        case 0x1903: case 0x1902: case 0x1906: case 0x1909: case 0x8D94: channels = 1; break;  // RED DEPTH ALPHA LUMINANCE RED_INTEGER
        case 0x8227: case 0x190A: case 0x8228: channels = 2; break;                            // RG LUMINANCE_ALPHA RG_INTEGER
        case 0x1907: case 0x80E0: channels = 3; break;                                         // RGB BGR
        case 0x1908: case 0x80E1: channels = 4; break;                                         // RGBA BGRA
        case 0x84F9: channels = 1; break;                                                      // DEPTH_STENCIL
        default: return 0;
    }
    size_t each = 0;
    switch (type) {
        case 0x1401: case 0x1400: each = 1; break;
        case 0x1403: case 0x1402: case 0x140B: each = 2; break;
        case 0x1405: case 0x1404: case 0x1406: each = 4; break;
        default: return 0;
    }
    return channels * each;
}

std::string toEs300(const std::string& src, bool isFragment) {
    std::string out;
    size_t pos = 0;
    bool versioned = false;
    // Replace the #version line; drop desktop-only #extension lines.
    while (pos < src.size()) {
        size_t eol = src.find('\n', pos);
        std::string line = src.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        pos = eol == std::string::npos ? src.size() : eol + 1;
        size_t first = line.find_first_not_of(" \t\r");
        if (first != std::string::npos && line.compare(first, 8, "#version") == 0 && !versioned) {
            versioned = true;
            // #version must come first: only blank lines may precede it, and they go.
            if (out.find_first_not_of(" \t\r\n") == std::string::npos) out.clear();
            out += "#version 300 es\nprecision highp float;\nprecision highp int;\nprecision highp sampler2D;\n"
                   "precision highp samplerCube;\nprecision highp sampler2DShadow;\n";
            continue;
        }
        if (first != std::string::npos && line.compare(first, 10, "#extension") == 0) continue;
        out += line;
        out += '\n';
    }
    if (!versioned)
        out = "#version 300 es\nprecision highp float;\nprecision highp int;\nprecision highp sampler2D;\n"
              "precision highp samplerCube;\nprecision highp sampler2DShadow;\n" + out;
    (void)isFragment;
    // ES 3.00 forbids initializers on uniforms (the value torch's shader gives a uniform
    // reaches the page as an ordinary uniform op after link) and layout(binding=N).
    std::string fixed;
    size_t at = 0;
    while (at < out.size()) {
        size_t eol = out.find('\n', at);
        std::string line = out.substr(at, eol == std::string::npos ? std::string::npos : eol - at);
        at = eol == std::string::npos ? out.size() : eol + 1;
        size_t first = line.find_first_not_of(" \t");
        if (first != std::string::npos) {
            // layout(binding = N) goes; layout(binding = N, other) keeps the rest
            const size_t lay = line.find("layout");
            if (lay != std::string::npos) {
                const size_t open = line.find('(', lay), close = line.find(')', lay);
                const size_t bind = line.find("binding", lay);
                if (open != std::string::npos && close != std::string::npos && bind != std::string::npos && bind > open && bind < close) {
                    std::string inner = line.substr(open + 1, close - open - 1);
                    std::string kept;
                    size_t p = 0;
                    while (p <= inner.size()) {
                        size_t comma = inner.find(',', p);
                        std::string part = inner.substr(p, comma == std::string::npos ? std::string::npos : comma - p);
                        while (!part.empty() && part.front() == ' ') part.erase(part.begin());
                        while (!part.empty() && part.back() == ' ') part.pop_back();
                        if (part.find("binding") == std::string::npos && !part.empty()) kept += (kept.empty() ? "" : ", ") + part;
                        if (comma == std::string::npos) break;
                        p = comma + 1;
                    }
                    std::string rest = line.substr(close + 1);
                    while (!rest.empty() && rest.front() == ' ') rest.erase(rest.begin());
                    line = line.substr(0, lay) + (kept.empty() ? "" : "layout(" + kept + ") ") + rest;
                    first = line.find_first_not_of(" \t");
                }
            }
            if (first != std::string::npos && line.compare(first, 8, "uniform ") == 0) {
                const size_t eq = line.find('=', first), semi = line.find(';', first);
                if (eq != std::string::npos && semi != std::string::npos && eq < semi) line = line.substr(0, eq) + line.substr(semi);
                while (!line.empty() && line.size() > 1 && line[line.size() - 2] == ' ' && line.back() == ';') line.erase(line.size() - 2, 1);
            }
        }
        fixed += line;
        fixed += '\n';
    }
    return fixed;
}

} // namespace GLS
