#include "postfx/postfx_runtime.h"

#include <GL/glew.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <unordered_map>

#include "core/console.h"
#include "effect_codegen.hpp"
#include "effect_parser.hpp"
#include "effect_preprocessor.hpp"
#include "stb_image.h"

namespace fs = std::filesystem;

namespace PostFx {

namespace {

// The scene's projection (renderer.h RendererConfig); used to re-encode depth
// the way ReShade's linearisation expects (near plane of one unit).
constexpr float kSceneNear = 0.1f;
constexpr float kSceneFar = 1000.0f;

void log(LogLevel level, const std::string& text) { Console::instance().printf(level, "postfx: %s", text.c_str()); }

std::string readFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

struct GlFormat { GLenum internal, format, type; };

GlFormat mapFormat(reshadefx::texture_format f) {
    using F = reshadefx::texture_format;
    switch (f) {
        case F::r8: return {GL_R8, GL_RED, GL_UNSIGNED_BYTE};
        case F::r16f: return {GL_R16F, GL_RED, GL_HALF_FLOAT};
        case F::r16: return {GL_R16, GL_RED, GL_UNSIGNED_SHORT};
        case F::r32f: return {GL_R32F, GL_RED, GL_FLOAT};
        case F::r32u: return {GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT};
        case F::r32i: return {GL_R32I, GL_RED_INTEGER, GL_INT};
        case F::rg8: return {GL_RG8, GL_RG, GL_UNSIGNED_BYTE};
        case F::rg16f: return {GL_RG16F, GL_RG, GL_HALF_FLOAT};
        case F::rg16: return {GL_RG16, GL_RG, GL_UNSIGNED_SHORT};
        case F::rg32f: return {GL_RG32F, GL_RG, GL_FLOAT};
        case F::rgba16f: return {GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT};
        case F::rgba16: return {GL_RGBA16, GL_RGBA, GL_UNSIGNED_SHORT};
        case F::rgba32f: return {GL_RGBA32F, GL_RGBA, GL_FLOAT};
        case F::rgba32u: return {GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT};
        case F::rgba32i: return {GL_RGBA32I, GL_RGBA_INTEGER, GL_INT};
        case F::rgb10a2: return {GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV};
        case F::rg11b10f: return {GL_R11F_G11F_B10F, GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV};
        default: return {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE};
    }
}

GLenum blendFactor(reshadefx::blend_factor f) {
    using B = reshadefx::blend_factor;
    switch (f) {
        case B::zero: return GL_ZERO;
        case B::one: return GL_ONE;
        case B::source_color: return GL_SRC_COLOR;
        case B::one_minus_source_color: return GL_ONE_MINUS_SRC_COLOR;
        case B::dest_color: return GL_DST_COLOR;
        case B::one_minus_dest_color: return GL_ONE_MINUS_DST_COLOR;
        case B::source_alpha: return GL_SRC_ALPHA;
        case B::one_minus_source_alpha: return GL_ONE_MINUS_SRC_ALPHA;
        case B::dest_alpha: return GL_DST_ALPHA;
        case B::one_minus_dest_alpha: return GL_ONE_MINUS_DST_ALPHA;
    }
    return GL_ONE;
}

GLenum blendOp(reshadefx::blend_op o) {
    using B = reshadefx::blend_op;
    switch (o) {
        case B::add: return GL_FUNC_ADD;
        case B::subtract: return GL_FUNC_SUBTRACT;
        case B::reverse_subtract: return GL_FUNC_REVERSE_SUBTRACT;
        case B::min: return GL_MIN;
        case B::max: return GL_MAX;
    }
    return GL_FUNC_ADD;
}

GLenum stencilFunc(reshadefx::stencil_func f) {
    using S = reshadefx::stencil_func;
    switch (f) {
        case S::never: return GL_NEVER;
        case S::less: return GL_LESS;
        case S::equal: return GL_EQUAL;
        case S::less_equal: return GL_LEQUAL;
        case S::greater: return GL_GREATER;
        case S::not_equal: return GL_NOTEQUAL;
        case S::greater_equal: return GL_GEQUAL;
        case S::always: return GL_ALWAYS;
    }
    return GL_ALWAYS;
}

GLenum stencilOp(reshadefx::stencil_op o) {
    using S = reshadefx::stencil_op;
    switch (o) {
        case S::zero: return GL_ZERO;
        case S::keep: return GL_KEEP;
        case S::replace: return GL_REPLACE;
        case S::increment_saturate: return GL_INCR;
        case S::decrement_saturate: return GL_DECR;
        case S::invert: return GL_INVERT;
        case S::increment: return GL_INCR_WRAP;
        case S::decrement: return GL_DECR_WRAP;
    }
    return GL_KEEP;
}

GLenum topology(reshadefx::primitive_topology t) {
    using T = reshadefx::primitive_topology;
    switch (t) {
        case T::point_list: return GL_POINTS;
        case T::line_list: return GL_LINES;
        case T::line_strip: return GL_LINE_STRIP;
        case T::triangle_strip: return GL_TRIANGLE_STRIP;
        default: return GL_TRIANGLES;
    }
}

GLuint compileProgram(const std::string& vs, const std::string& fs, std::string& error) {
    auto stage = [&](GLenum type, const std::string& src) -> GLuint {
        GLuint sh = glCreateShader(type);
        const char* text = src.c_str();
        glShaderSource(sh, 1, &text, nullptr);
        glCompileShader(sh);
        GLint ok = 0;
        glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char buf[2048];
            glGetShaderInfoLog(sh, sizeof(buf), nullptr, buf);
            error += buf;
            glDeleteShader(sh);
            return 0;
        }
        return sh;
    };
    const GLuint v = stage(GL_VERTEX_SHADER, vs), f = stage(GL_FRAGMENT_SHADER, fs);
    if (!v || !f) {
        if (v) glDeleteShader(v);
        if (f) glDeleteShader(f);
        return 0;
    }
    GLuint program = glCreateProgram();
    glAttachShader(program, v);
    glAttachShader(program, f);
    glLinkProgram(program);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        char buf[2048];
        glGetProgramInfoLog(program, sizeof(buf), nullptr, buf);
        error += buf;
        glDeleteProgram(program);
        return 0;
    }
    return program;
}

GLuint compileComputeProgram(const std::string& src, std::string& error) {
    GLuint sh = glCreateShader(GL_COMPUTE_SHADER);
    const char* text = src.c_str();
    glShaderSource(sh, 1, &text, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char buf[2048];
        glGetShaderInfoLog(sh, sizeof(buf), nullptr, buf);
        error += buf;
        glDeleteShader(sh);
        return 0;
    }
    GLuint program = glCreateProgram();
    glAttachShader(program, sh);
    glLinkProgram(program);
    glDeleteShader(sh);
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        char buf[2048];
        glGetProgramInfoLog(program, sizeof(buf), nullptr, buf);
        error += buf;
        glDeleteProgram(program);
        return 0;
    }
    return program;
}

const reshadefx::annotation* findAnnotation(const std::vector<reshadefx::annotation>& list, const char* name) {
    for (const auto& a : list)
        if (a.name == name) return &a;
    return nullptr;
}

std::string annotationString(const std::vector<reshadefx::annotation>& list, const char* name) {
    const auto* a = findAnnotation(list, name);
    return a ? a->value.string_data : std::string();
}

float annotationFloat(const std::vector<reshadefx::annotation>& list, const char* name, float fallback) {
    const auto* a = findAnnotation(list, name);
    if (!a) return fallback;
    return a->type.is_floating_point() ? a->value.as_float[0] : (float)a->value.as_int[0];
}

}  // namespace

struct TexRes {
    GLuint tex = 0;
    int width = 0, height = 0, levels = 1;
    bool backBuffer = false, depth = false;
    bool rgba8 = false;  // an sRGB view can be made of it
    GLenum internalFormat = GL_RGBA8;
};

struct PassRes {
    GLuint program = 0;
    const reshadefx::pass* info = nullptr;
    std::vector<TexRes*> targets;  // empty: the default (back buffer) target
    std::vector<GLuint> samplers;  // per sampler binding
    // A default-target pass that may leave pixels untouched (discard, blending,
    // write mask, stencil) needs the previous image copied into its target first.
    bool preserve = false;
};

struct TechRes {
    std::string name;
    bool enabled = false;
    std::vector<PassRes> passes;
};

struct UniformRes {
    const reshadefx::uniform* info = nullptr;
    std::string source;
    float minimum = 0, maximum = 1, step = 0;
    std::string uiType, label;
    int randomMin = 0, randomMax = 0;
    int mouseButton = 0;
};

struct Effect {
    std::string file;
    std::unique_ptr<reshadefx::codegen> codegen;
    reshadefx::effect_module module;
    GLuint ubo = 0;
    std::vector<unsigned char> uboData;
    std::vector<UniformRes> uniforms;
    std::vector<GLuint> samplerObjects;  // per module.samplers
    std::vector<TechRes> techniques;
    bool ok = false;
};

struct Runtime::Impl {
    bool ready = false;
    GLuint vao = 0;
    GLuint fbo[2] = {0, 0}, color[2] = {0, 0};
    GLuint passFbo = 0, copyFbo = 0;
    GLuint rawDepth = 0, depthFbo = 0;
    TexRes depthTex;     // R32F ReShade-encoded depth
    GLuint depthFbo2 = 0;
    GLuint depthProgram = 0;
    int width = 0, height = 0;
    int current = 0;     // index of the colour buffer that holds the latest image
    std::vector<std::string> shaderDirs = {"reshade-shaders/Shaders"};  // search paths, like ReShade's
    std::string textureDir = "reshade-shaders/Textures",
                presetDir = "reshade-shaders/Presets";
    std::string presetPath;
    Preset preset;
    std::vector<std::unique_ptr<Effect>> effects;
    std::map<std::string, std::unique_ptr<TexRes>> textures;  // by unique name, shared across effects
    std::string error;
    unsigned long frameCount = 0;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    float frameSeconds = 0;
    bool glFailed = false;
    std::vector<std::string> addedFiles;    // effects added by hand, kept across rebuilds
    std::vector<std::string> pendingAdds;   // compiled on the next frame
    std::vector<std::string> scanned;       // cached shader scan
    std::chrono::steady_clock::time_point scanTime{};
    GLuint stencilRb = 0;       // shared effect stencil, back buffer sized
    bool stencilCleared = false;
    std::map<GLuint, GLuint> srgbViews;  // texture -> sRGB view of it

    // ---- GL resources -------------------------------------------------
    void freeTexture(TexRes& t) {
        if (t.tex && !t.backBuffer && !t.depth) glDeleteTextures(1, &t.tex);
        t.tex = 0;
    }

    // An sRGB view of an RGBA8 texture: sampling decodes to linear and, when
    // attached as a render target with GL_FRAMEBUFFER_SRGB, writing encodes.
    GLuint srgbView(GLuint tex, int levels) {
        auto found = srgbViews.find(tex);
        if (found != srgbViews.end()) return found->second;
        GLuint view = 0;
        glGenTextures(1, &view);
        glTextureView(view, GL_TEXTURE_2D, tex, GL_SRGB8_ALPHA8, 0, std::max(levels, 1), 0, 1);
        srgbViews[tex] = view;
        return view;
    }

    void freeSrgbViews() {
        for (auto& [tex, view] : srgbViews) glDeleteTextures(1, &view);
        srgbViews.clear();
    }

    void ensureTargets(int w, int h) {
        if (w == width && h == height && color[0]) return;
        freeSrgbViews();
        for (int i = 0; i < 2; ++i) {
            if (color[i]) glDeleteTextures(1, &color[i]);
            if (fbo[i]) glDeleteFramebuffers(1, &fbo[i]);
            glGenTextures(1, &color[i]);
            glBindTexture(GL_TEXTURE_2D, color[i]);
            glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
            glGenFramebuffers(1, &fbo[i]);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo[i]);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color[i], 0);
        }
        if (rawDepth) glDeleteTextures(1, &rawDepth);
        glGenTextures(1, &rawDepth);
        glBindTexture(GL_TEXTURE_2D, rawDepth);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH24_STENCIL8, w, h);
        if (!depthFbo) glGenFramebuffers(1, &depthFbo);
        glBindFramebuffer(GL_FRAMEBUFFER, depthFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, rawDepth, 0);
        if (depthTex.tex) glDeleteTextures(1, &depthTex.tex);
        glGenTextures(1, &depthTex.tex);
        glBindTexture(GL_TEXTURE_2D, depthTex.tex);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_R32F, w, h);
        if (!depthFbo2) glGenFramebuffers(1, &depthFbo2);
        glBindFramebuffer(GL_FRAMEBUFFER, depthFbo2);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, depthTex.tex, 0);
        depthTex.width = w; depthTex.height = h; depthTex.depth = true;
        if (stencilRb) glDeleteRenderbuffers(1, &stencilRb);
        glGenRenderbuffers(1, &stencilRb);
        glBindRenderbuffer(GL_RENDERBUFFER, stencilRb);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
        width = w; height = h;
    }

    bool buildDepthProgram() {
        const char* vs = "#version 430\nout vec2 uv;\nvoid main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);"
                         "uv=p;gl_Position=vec4(p*2.0-1.0,0.0,1.0);}";
        std::ostringstream fs;
        fs << "#version 430\nin vec2 uv;out float o;layout(binding=0) uniform sampler2D t;\n"
              "void main(){float d=texture(t,uv).r;float n=" << kSceneNear << ",f=" << kSceneFar << ";\n"
              "float z=n*f/(f-d*(f-n));float F=" << kSceneFar << ";o=z*F/(F+z*(F-1.0));}";
        std::string err;
        depthProgram = compileProgram(vs, fs.str(), err);
        if (!depthProgram) log(LogLevel::Warn, "depth program failed: " + err);
        return depthProgram != 0;
    }

    // Copy the bound scene framebuffer's colour and depth, flipped so row 0 is
    // the top of the image.
    void captureScene(GLuint sceneFbo, int w, int h) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, sceneFbo);
        if (!sceneFbo) glReadBuffer(GL_BACK);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo[0]);
        glBlitFramebuffer(0, 0, w, h, 0, h, w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, depthFbo);
        glBlitFramebuffer(0, 0, w, h, 0, h, w, 0, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
        current = 0;
        // Re-encode depth for ReShade's linearisation.
        glBindFramebuffer(GL_FRAMEBUFFER, depthFbo2);
        glViewport(0, 0, w, h);
        glUseProgram(depthProgram);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, rawDepth);
        glTexParameteri(GL_TEXTURE_2D, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_DEPTH_COMPONENT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }

    // ---- effect loading -----------------------------------------------
    TexRes* textureFor(const reshadefx::texture& t, Effect& effect) {
        auto found = textures.find(t.unique_name);
        if (found != textures.end()) return found->second.get();
        auto res = std::make_unique<TexRes>();
        if (t.semantic == "COLOR") {
            res->backBuffer = true;
            res->rgba8 = true;
        } else if (t.semantic == "DEPTH") {
            res->depth = true;
        } else {
            const std::string source = annotationString(t.annotations, "source");
            int w = (int)t.width, h = (int)t.height;
            GlFormat fmt = mapFormat(t.format);
            std::vector<unsigned char> pixels;
            if (!source.empty()) {
                int iw = 0, ih = 0, ch = 0;
                unsigned char* data = stbi_load((fs::path(textureDir) / source).string().c_str(), &iw, &ih, &ch, 4);
                if (data) {
                    pixels.assign(data, data + (size_t)iw * ih * 4);
                    stbi_image_free(data);
                    w = iw; h = ih; fmt = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE};
                } else {
                    log(LogLevel::Warn, effect.file + ": cannot load texture '" + source + "'");
                }
            }
            res->width = std::max(1, w); res->height = std::max(1, h);
            res->levels = std::max<int>(1, t.levels);
            glGenTextures(1, &res->tex);
            glBindTexture(GL_TEXTURE_2D, res->tex);
            res->rgba8 = fmt.internal == GL_RGBA8;
            res->internalFormat = fmt.internal;
            glTexStorage2D(GL_TEXTURE_2D, res->levels, fmt.internal, res->width, res->height);
            if (!pixels.empty()) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, res->width, res->height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
                if (res->levels > 1) glGenerateMipmap(GL_TEXTURE_2D);
            }
        }
        TexRes* raw = res.get();
        textures[t.unique_name] = std::move(res);
        return raw;
    }

    GLuint makeSampler(const reshadefx::sampler& s) {
        GLuint id = 0;
        glGenSamplers(1, &id);
        const unsigned f = (unsigned)s.filter;
        const bool minLinear = (f & 0x10) != 0, magLinear = (f & 0x04) != 0, mipLinear = (f & 0x01) != 0;
        GLenum minFilter = minLinear ? (mipLinear ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST)
                                     : (mipLinear ? GL_NEAREST_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST);
        glSamplerParameteri(id, GL_TEXTURE_MIN_FILTER, minFilter);
        glSamplerParameteri(id, GL_TEXTURE_MAG_FILTER, magLinear ? GL_LINEAR : GL_NEAREST);
        auto wrap = [](reshadefx::texture_address_mode m) -> GLint {
            switch (m) {
                case reshadefx::texture_address_mode::wrap: return GL_REPEAT;
                case reshadefx::texture_address_mode::mirror: return GL_MIRRORED_REPEAT;
                case reshadefx::texture_address_mode::border: return GL_CLAMP_TO_BORDER;
                default: return GL_CLAMP_TO_EDGE;
            }
        };
        glSamplerParameteri(id, GL_TEXTURE_WRAP_S, wrap(s.address_u));
        glSamplerParameteri(id, GL_TEXTURE_WRAP_T, wrap(s.address_v));
        glSamplerParameteri(id, GL_TEXTURE_WRAP_R, wrap(s.address_w));
        glSamplerParameterf(id, GL_TEXTURE_MIN_LOD, std::max(s.min_lod, -1000.0f));
        glSamplerParameterf(id, GL_TEXTURE_MAX_LOD, std::min(s.max_lod, 1000.0f));
        glSamplerParameterf(id, GL_TEXTURE_LOD_BIAS, s.lod_bias);
        return id;
    }

    static void writeConstant(unsigned char* dst, const reshadefx::uniform& u, const float* values, int count) {
        const int total = std::min<int>(count, (int)(u.type.rows * u.type.cols));
        for (int i = 0; i < total; ++i) {
            const size_t offset = (size_t)u.offset + (size_t)i * 4;
            if (offset + 4 > (size_t)u.offset + u.size) break;
            if (u.type.is_floating_point()) {
                std::memcpy(dst + offset, &values[i], 4);
            } else if (u.type.base == reshadefx::type::t_uint) {
                const uint32_t v = (uint32_t)values[i];
                std::memcpy(dst + offset, &v, 4);
            } else {
                const int32_t v = (int32_t)std::lround(values[i]);
                std::memcpy(dst + offset, &v, 4);
            }
        }
    }

    // Matrices are laid out column by column in std140; only vectors/scalars
    // are driven from the preset, which is what effects expose to the user.
    static std::vector<float> readConstant(const reshadefx::constant& c, const reshadefx::type& t) {
        std::vector<float> out;
        const int n = (int)(t.rows * t.cols);
        for (int i = 0; i < n && i < 16; ++i) {
            if (t.is_floating_point()) out.push_back(c.as_float[i]);
            else if (t.base == reshadefx::type::t_uint) out.push_back((float)c.as_uint[i]);
            else out.push_back((float)c.as_int[i]);
        }
        return out;
    }

    void applyPresetUniforms(Effect& effect) {
        for (auto& u : effect.uniforms) {
            if (!u.source.empty() || !u.info) continue;
            std::vector<float> values;
            if (u.info->has_initializer_value) values = readConstant(u.info->initializer_value, u.info->type);
            else values.assign(u.info->type.rows * u.info->type.cols, 0.0f);
            const std::string text = preset.get(effect.file, u.info->name);
            if (!text.empty()) {
                const auto parsed = Preset::parseFloats(text);
                for (size_t i = 0; i < parsed.size() && i < values.size(); ++i) values[i] = parsed[i];
            }
            writeConstant(effect.uboData.data(), *u.info, values.data(), (int)values.size());
        }
    }

    bool loadEffect(const std::string& file, Effect& effect) {
        fs::path path;
        for (const auto& dir : shaderDirs)
            if (fs::exists(fs::path(dir) / file)) { path = fs::path(dir) / file; break; }
        if (path.empty()) { effect.module = {}; error = "effect not found: " + file; return false; }

        reshadefx::preprocessor pp;
        pp.add_macro_definition("__RESHADE__", "60703");
        pp.add_macro_definition("__RESHADE_PERMUTATION__", "0");
        pp.add_macro_definition("__RESHADE_PERFORMANCE_MODE__", "0");
        pp.add_macro_definition("__VENDOR__", "0");
        pp.add_macro_definition("__DEVICE__", "0");
        pp.add_macro_definition("__RENDERER__", "0x14300");
        pp.add_macro_definition("__APPLICATION__", "0x54324c43");
        pp.add_macro_definition("BUFFER_WIDTH", std::to_string(width));
        pp.add_macro_definition("BUFFER_HEIGHT", std::to_string(height));
        pp.add_macro_definition("BUFFER_RCP_WIDTH", "(1.0 / BUFFER_WIDTH)");
        pp.add_macro_definition("BUFFER_RCP_HEIGHT", "(1.0 / BUFFER_HEIGHT)");
        pp.add_macro_definition("BUFFER_COLOR_SPACE", "1");
        pp.add_macro_definition("BUFFER_COLOR_FORMAT", "1");
        pp.add_macro_definition("BUFFER_COLOR_BIT_DEPTH", "8");
        for (const auto& [name, value] : preset.definitions())
            pp.add_macro_definition(name, value.empty() ? "1" : value);
        for (const auto& dir : shaderDirs) pp.add_include_path(dir);
        // Older effects (SweetFX, SMAA, FXAA, CAS) use texture intrinsics that
        // the current compiler spells differently; map the old names across.
        pp.append_string(
            "#define tex2Doffset(s, c, o) tex2D(s, c, o)\n"
            "#define tex2Dlodoffset(s, c, o) tex2Dlod(s, c, o)\n"
            "#define tex2Dgather(s, c, comp) ((comp) == 0 ? tex2DgatherR(s, c) : (comp) == 1 ? tex2DgatherG(s, c) : "
            "(comp) == 2 ? tex2DgatherB(s, c) : tex2DgatherA(s, c))\n"
            "#define tex2Dgatheroffset(s, c, o, comp) ((comp) == 0 ? tex2DgatherR(s, c, o) : (comp) == 1 ? "
            "tex2DgatherG(s, c, o) : (comp) == 2 ? tex2DgatherB(s, c, o) : tex2DgatherA(s, c, o))\n"
            "#line 1\n");
        if (!pp.append_file(path)) { error = file + ": " + pp.errors(); return false; }

        effect.codegen.reset(reshadefx::create_codegen_glsl(false, false, false, false, true));
        reshadefx::parser parser;
        if (!parser.parse(pp.output(), effect.codegen.get())) { error = file + ": " + parser.errors(); return false; }
        effect.module = effect.codegen->module();

        // Uniform buffer.
        effect.uboData.assign(std::max<uint32_t>(effect.module.total_uniform_size, 16), 0);
        glGenBuffers(1, &effect.ubo);
        for (const auto& u : effect.module.uniforms) {
            UniformRes res;
            res.info = &u;
            res.source = annotationString(u.annotations, "source");
            res.uiType = annotationString(u.annotations, "ui_type");
            res.label = annotationString(u.annotations, "ui_label");
            if (res.label.empty()) res.label = u.name;
            res.minimum = annotationFloat(u.annotations, "ui_min", 0.0f);
            res.maximum = annotationFloat(u.annotations, "ui_max", 1.0f);
            res.step = annotationFloat(u.annotations, "ui_step", 0.0f);
            res.randomMin = (int)annotationFloat(u.annotations, "min", 0.0f);
            res.randomMax = (int)annotationFloat(u.annotations, "max", 0.0f);
            res.mouseButton = (int)annotationFloat(u.annotations, "keycode", 0.0f);
            effect.uniforms.push_back(res);
        }
        applyPresetUniforms(effect);

        for (const auto& s : effect.module.samplers) effect.samplerObjects.push_back(makeSampler(s));
        for (const auto& t : effect.module.textures) textureFor(t, effect);

        const auto enabledList = preset.techniques();
        for (const auto& tech : effect.module.techniques) {
            TechRes tr;
            tr.name = tech.name;
            const std::string tag = tech.name + "@" + file;
            tr.enabled = std::find(enabledList.begin(), enabledList.end(), tag) != enabledList.end();
            for (const auto& pass : tech.passes) {
                PassRes pr;
                pr.info = &pass;
                std::string vsCode, psCode, err;
                if (!pass.cs_entry_point.empty()) {
                    std::string csCode;
                    if (!effect.codegen->assemble_code_for_entry_point(pass.cs_entry_point, csCode, err, err)) {
                        error = file + ": cannot assemble compute pass '" + pass.name + "' of '" + tech.name + "'";
                        return false;
                    }
                    pr.program = compileComputeProgram(csCode, err);
                    if (!pr.program) { error = file + ": technique '" + tech.name + "': " + err; return false; }
                    tr.passes.push_back(std::move(pr));
                    continue;
                }
                if (!effect.codegen->assemble_code_for_entry_point(pass.vs_entry_point, vsCode, err, err) ||
                    !effect.codegen->assemble_code_for_entry_point(pass.ps_entry_point, psCode, err, err)) {
                    error = file + ": cannot assemble pass '" + pass.name + "' of '" + tech.name + "'";
                    return false;
                }
                pr.preserve = pass.stencil_enable || pass.blend_enable[0] || pass.render_target_write_mask[0] != 0xF ||
                              psCode.find("discard") != std::string::npos;
                pr.program = compileProgram(vsCode, psCode, err);
                if (!pr.program) { error = file + ": technique '" + tech.name + "': " + err; return false; }
                for (const auto& name : pass.render_target_names) {
                    if (name.empty()) continue;
                    for (const auto& t : effect.module.textures)
                        if (t.unique_name == name) { pr.targets.push_back(textureFor(t, effect)); break; }
                }
                tr.passes.push_back(std::move(pr));
            }
            effect.techniques.push_back(std::move(tr));
        }
        effect.ok = true;
        return true;
    }

    void clearEffects() {
        for (auto& e : effects) {
            for (auto& t : e->techniques)
                for (auto& p : t.passes)
                    if (p.program) glDeleteProgram(p.program);
            for (GLuint s : e->samplerObjects) glDeleteSamplers(1, &s);
            if (e->ubo) glDeleteBuffers(1, &e->ubo);
        }
        effects.clear();
        freeSrgbViews();
        for (auto& [name, t] : textures) freeTexture(*t);
        textures.clear();
    }

    void buildEffects() {
        clearEffects();
        error.clear();
        std::vector<std::string> files;
        for (const auto& tag : preset.techniques()) {
            const size_t at = tag.find('@');
            if (at == std::string::npos) continue;
            const std::string file = tag.substr(at + 1);
            if (std::find(files.begin(), files.end(), file) == files.end()) files.push_back(file);
        }
        for (const auto& file : addedFiles)
            if (std::find(files.begin(), files.end(), file) == files.end()) files.push_back(file);
        for (const auto& file : files) {
            auto effect = std::make_unique<Effect>();
            effect->file = file;
            if (!loadEffect(file, *effect)) {
                log(LogLevel::Warn, error);
                if (effect->ubo) glDeleteBuffers(1, &effect->ubo);
                continue;
            }
            effects.push_back(std::move(effect));
        }
    }

    // ---- per frame ------------------------------------------------------
    void updateSourceUniforms(Effect& effect, float mx, float my, bool mouseDown) {
        const float elapsedMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
        std::time_t now = std::time(nullptr);
        std::tm tm{};
        localtime_r(&now, &tm);
        for (auto& u : effect.uniforms) {
            if (u.source.empty() || !u.info) continue;
            float v[4] = {0, 0, 0, 0};
            int count = 1;
            const std::string& s = u.source;
            if (s == "frametime") v[0] = frameSeconds * 1000.0f;
            else if (s == "framecount") v[0] = (float)frameCount;
            else if (s == "timer") v[0] = elapsedMs;
            else if (s == "pingpong") {
                const float period = std::max(u.maximum - u.minimum, 1.0f);
                v[0] = std::fabs(std::fmod(elapsedMs * 0.001f, 2.0f) - 1.0f);
                v[1] = 1.0f; count = 2; (void)period;
            } else if (s == "random") {
                const int lo = u.randomMin, hi = std::max(u.randomMax, lo + 1);
                v[0] = (float)(lo + (int)(frameCount * 2654435761u % (unsigned)(hi - lo)));
            } else if (s == "date") {
                v[0] = (float)(tm.tm_year + 1900); v[1] = (float)(tm.tm_mon + 1); v[2] = (float)tm.tm_mday;
                v[3] = (float)(tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec); count = 4;
            } else if (s == "mousepoint") { v[0] = mx; v[1] = my; count = 2; }
            else if (s == "mousebutton") v[0] = mouseDown ? 1.0f : 0.0f;
            else if (s == "bufferwidth") v[0] = (float)width;
            else if (s == "bufferheight") v[0] = (float)height;
            Impl::writeConstant(effect.uboData.data(), *u.info, v, count);
        }
    }

    void bindPass(Effect& effect, PassRes& pass, int w, int h, int defaultTarget) {
        const reshadefx::pass& info = *pass.info;
        // Render targets.
        glBindFramebuffer(GL_FRAMEBUFFER, passFbo);
        int vw = w, vh = h;
        const bool srgbWrite = info.srgb_write_enable;
        if (pass.targets.empty()) {
            const GLuint attach = srgbWrite ? srgbView(color[defaultTarget], 1) : color[defaultTarget];
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, attach, 0);
            for (int i = 1; i < 8; ++i) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, 0, 0);
            const GLenum one = GL_COLOR_ATTACHMENT0;
            glDrawBuffers(1, &one);
        } else {
            GLenum bufs[8];
            for (int i = 0; i < 8; ++i) {
                const bool used = i < (int)pass.targets.size();
                GLuint attach = used ? pass.targets[i]->tex : 0;
                if (used && srgbWrite && pass.targets[i]->rgba8) attach = srgbView(attach, pass.targets[i]->levels);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, attach, 0);
                bufs[i] = GL_COLOR_ATTACHMENT0 + i;
            }
            glDrawBuffers((GLsizei)pass.targets.size(), bufs);
            vw = pass.targets[0]->width; vh = pass.targets[0]->height;
        }
        if (info.viewport_width) vw = (int)info.viewport_width;
        if (info.viewport_height) vh = (int)info.viewport_height;
        glViewport(0, 0, vw, vh);
        if (srgbWrite) glEnable(GL_FRAMEBUFFER_SRGB); else glDisable(GL_FRAMEBUFFER_SRGB);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glColorMask(info.render_target_write_mask[0] & 1, info.render_target_write_mask[0] & 2,
                    info.render_target_write_mask[0] & 4, info.render_target_write_mask[0] & 8);
        // Stencil: one buffer shared by every effect, only for passes that cover
        // the whole back buffer; the first pass to use it each frame clears it.
        if (info.stencil_enable && vw == width && vh == height) {
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, stencilRb);
            glEnable(GL_STENCIL_TEST);
            if (!stencilCleared) {
                glStencilMask(0xFF);
                glClearStencil(0);
                glClear(GL_STENCIL_BUFFER_BIT);
                stencilCleared = true;
            }
            glStencilFunc(stencilFunc(info.stencil_comparison_func), info.stencil_reference_value, info.stencil_read_mask);
            glStencilOp(stencilOp(info.stencil_fail_op), stencilOp(info.stencil_depth_fail_op), stencilOp(info.stencil_pass_op));
            glStencilMask(info.stencil_write_mask);
        } else {
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
            glDisable(GL_STENCIL_TEST);
        }
        if (info.clear_render_targets) {
            glClearColor(0, 0, 0, 0);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        if (info.blend_enable[0]) {
            glEnable(GL_BLEND);
            glBlendFuncSeparate(blendFactor(info.source_color_blend_factor[0]), blendFactor(info.dest_color_blend_factor[0]),
                                blendFactor(info.source_alpha_blend_factor[0]), blendFactor(info.dest_alpha_blend_factor[0]));
            glBlendEquationSeparate(blendOp(info.color_blend_op[0]), blendOp(info.alpha_blend_op[0]));
        } else {
            glDisable(GL_BLEND);
        }
        bindSamplers(effect, info, 1 - defaultTarget);
        glUseProgram(pass.program);
        glBindBufferBase(GL_UNIFORM_BUFFER, 0, effect.ubo);
    }

    // Samplers and textures; `source` is the buffer holding the latest image.
    void bindSamplers(Effect& effect, const reshadefx::pass& info, int source) {
        for (size_t i = 0; i < info.sampler_bindings.size(); ++i) {
            const auto& binding = info.sampler_bindings[i];
            const reshadefx::sampler& s = effect.module.samplers[binding.index];
            GLuint tex = 0;
            for (const auto& t : effect.module.textures) {
                if (t.unique_name != s.texture_name) continue;
                TexRes* r = textureFor(t, effect);
                tex = r->backBuffer ? color[source] : r->depth ? depthTex.tex : r->tex;
                if (s.srgb && r->rgba8 && tex) tex = srgbView(tex, r->backBuffer ? 1 : r->levels);
                break;
            }
            glActiveTexture(GL_TEXTURE0 + binding.entry_point_binding);
            glBindTexture(GL_TEXTURE_2D, tex);
            glBindSampler(binding.entry_point_binding, effect.samplerObjects[binding.index]);
        }
    }

    // Compute pass: storage images, then dispatch the given group counts.
    void runCompute(Effect& effect, PassRes& pass, int source) {
        const reshadefx::pass& info = *pass.info;
        bindSamplers(effect, info, source);
        glUseProgram(pass.program);
        glBindBufferBase(GL_UNIFORM_BUFFER, 0, effect.ubo);
        std::vector<TexRes*> written;
        for (const auto& binding : info.storage_bindings) {
            const reshadefx::storage& st = effect.module.storages[binding.index];
            for (const auto& t : effect.module.textures) {
                if (t.unique_name != st.texture_name) continue;
                TexRes* r = textureFor(t, effect);
                glBindImageTexture(binding.entry_point_binding, r->tex, st.level, GL_FALSE, 0, GL_READ_WRITE,
                                   r->internalFormat);
                written.push_back(r);
                break;
            }
        }
        glDispatchCompute(info.viewport_width, std::max<uint32_t>(info.viewport_height, 1),
                          std::max<uint32_t>(info.viewport_dispatch_z, 1));
        glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT |
                        GL_FRAMEBUFFER_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
        for (const auto& binding : info.storage_bindings) glBindImageTexture(binding.entry_point_binding, 0, 0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA8);
        if (info.generate_mipmaps)
            for (TexRes* r : written)
                if (r->levels > 1) { glBindTexture(GL_TEXTURE_2D, r->tex); glGenerateMipmap(GL_TEXTURE_2D); }
    }

    void run(GLuint sceneFbo, int w, int h, float mx, float my, bool mouseDown) {
        // The uniform values changed this frame; upload per effect as we go.
        for (auto& effect : effects) {
            if (!effect->ok) continue;
            bool any = false;
            for (auto& t : effect->techniques) any = any || t.enabled;
            if (!any) continue;
            updateSourceUniforms(*effect, mx, my, mouseDown);
            glBindBuffer(GL_UNIFORM_BUFFER, effect->ubo);
            glBufferData(GL_UNIFORM_BUFFER, (GLsizeiptr)effect->uboData.size(), effect->uboData.data(), GL_DYNAMIC_DRAW);
        }
        // Order: TechniqueSorting first, then load order.
        std::vector<std::pair<Effect*, TechRes*>> chain;
        for (const auto& tag : preset.techniqueSorting()) {
            const size_t at = tag.find('@');
            if (at == std::string::npos) continue;
            for (auto& effect : effects)
                if (effect->ok && effect->file == tag.substr(at + 1))
                    for (auto& t : effect->techniques)
                        if (t.name == tag.substr(0, at) && t.enabled) chain.emplace_back(effect.get(), &t);
        }
        for (auto& effect : effects)
            if (effect->ok)
                for (auto& t : effect->techniques)
                    if (t.enabled && std::none_of(chain.begin(), chain.end(), [&](const auto& c) { return c.second == &t; }))
                        chain.emplace_back(effect.get(), &t);
        if (chain.empty()) return;

        stencilCleared = false;
        captureScene(sceneFbo, w, h);
        for (auto& [effect, tech] : chain) {
            for (auto& pass : tech->passes) {
                const int target = 1 - current;
                if (!pass.info->cs_entry_point.empty()) {
                    runCompute(*effect, pass, current);  // compute passes never write the back buffer
                    continue;
                }
                if (pass.targets.empty() && pass.preserve) {
                    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo[current]);
                    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo[target]);
                    glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                }
                bindPass(*effect, pass, w, h, target);
                glDrawArrays(topology(pass.info->topology), 0, (GLsizei)pass.info->num_vertices);
                if (pass.targets.empty()) current = target;
                else if (pass.info->generate_mipmaps)
                    for (TexRes* t : pass.targets)
                        if (t->levels > 1) { glBindTexture(GL_TEXTURE_2D, t->tex); glGenerateMipmap(GL_TEXTURE_2D); }
            }
        }
        // Back to the scene framebuffer, flipped to its native orientation.
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDisable(GL_BLEND);
        glDisable(GL_FRAMEBUFFER_SRGB);
        glDisable(GL_STENCIL_TEST);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo[current]);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, sceneFbo);
        glBlitFramebuffer(0, h, w, 0, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        for (int unit = 0; unit < 16; ++unit) glBindSampler(unit, 0);
    }
};

Runtime::Runtime() : impl_(new Impl) {}
Runtime::~Runtime() = default;

Runtime& Runtime::instance() {
    static Runtime runtime;
    return runtime;
}

bool Runtime::init(int glMajor, int glMinor) {
    if (impl_->ready) return available_;
    impl_->ready = true;
    if (glMajor < 4 || (glMajor == 4 && glMinor < 3)) {
        log(LogLevel::Info, "disabled: needs OpenGL 4.3 (context is " + std::to_string(glMajor) + "." + std::to_string(glMinor) + ")");
        return false;
    }
    glGenVertexArrays(1, &impl_->vao);
    glGenFramebuffers(1, &impl_->passFbo);
    glGenFramebuffers(1, &impl_->copyFbo);
    if (!impl_->buildDepthProgram()) return false;
    available_ = true;
    return true;
}

void Runtime::setPaths(const std::string& shaders, const std::string& textures, const std::string& presets) {
    if (!shaders.empty()) {
        // Several folders may be given separated by ';' (packs often share one
        // set of ReShade.fxh headers).
        impl_->shaderDirs.clear();
        size_t start = 0;
        while (start <= shaders.size()) {
            const size_t at = shaders.find(';', start);
            const std::string dir = shaders.substr(start, at == std::string::npos ? std::string::npos : at - start);
            if (!dir.empty()) impl_->shaderDirs.push_back(dir);
            if (at == std::string::npos) break;
            start = at + 1;
        }
    }
    if (!textures.empty()) impl_->textureDir = textures;
    if (!presets.empty()) impl_->presetDir = presets;
}

static fs::path resolvePreset(const std::string& dir, const std::string& nameOrPath) {
    fs::path p(nameOrPath);
    if (fs::exists(p) && fs::is_regular_file(p)) return p;
    fs::path inDir = fs::path(dir) / nameOrPath;
    if (fs::exists(inDir)) return inDir;
    if (inDir.extension() != ".ini") inDir += ".ini";
    return inDir;
}

bool Runtime::loadPreset(const std::string& nameOrPath) {
    if (!available_) return false;
    const fs::path path = resolvePreset(impl_->presetDir, nameOrPath);
    if (!fs::exists(path)) {
        impl_->error = "preset not found: " + path.string();
        log(LogLevel::Warn, impl_->error);
        return false;
    }
    impl_->preset = Preset::parse(readFile(path));
    impl_->presetPath = path.string();
    impl_->addedFiles.clear();
    impl_->pendingAdds.clear();
    impl_->width = 0;  // force a rebuild with the current size on the next frame
    impl_->clearEffects();
    return true;
}

bool Runtime::savePreset(const std::string& nameOrPath) {
    const fs::path path = resolvePreset(impl_->presetDir, nameOrPath);
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    out << impl_->preset.serialize();
    impl_->presetPath = path.string();
    return true;
}

void Runtime::unload() {
    if (!available_) return;
    impl_->clearEffects();
    impl_->addedFiles.clear();
    impl_->pendingAdds.clear();
    impl_->preset = Preset();
    impl_->presetPath.clear();
}

void Runtime::reload() {
    if (!impl_->presetPath.empty()) loadPreset(impl_->presetPath);
}

void Runtime::render(int width, int height, float frameSeconds, bool mirroredFrame) {
    if (skipNext_) { skipNext_ = false; return; }
    if (mirroredFrame || !available_ || !enabled_ || width <= 0 || height <= 0) return;
    Impl& d = *impl_;
    if (d.preset.techniques().empty() && d.addedFiles.empty() && d.pendingAdds.empty()) return;

    // Save the GL state the engine relies on.
    GLint prevProgram = 0, prevVao = 0, prevActive = 0, prevDraw = 0, prevRead = 0, viewport[4];
    GLint prevTex[16];
    GLboolean colorMask[4];
    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProgram);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prevVao);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);
    glGetIntegerv(GL_VIEWPORT, viewport);
    glGetBooleanv(GL_COLOR_WRITEMASK, colorMask);
    for (int i = 0; i < 16; ++i) { glActiveTexture(GL_TEXTURE0 + i); glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex[i]); }
    const GLboolean blend = glIsEnabled(GL_BLEND), depth = glIsEnabled(GL_DEPTH_TEST),
                    cull = glIsEnabled(GL_CULL_FACE), scissor = glIsEnabled(GL_SCISSOR_TEST),
                    stencil = glIsEnabled(GL_STENCIL_TEST), framebufferSrgb = glIsEnabled(GL_FRAMEBUFFER_SRGB);
    GLint stFunc, stRef, stMask, stWrite, stFail, stZFail, stZPass;
    glGetIntegerv(GL_STENCIL_FUNC, &stFunc); glGetIntegerv(GL_STENCIL_REF, &stRef);
    glGetIntegerv(GL_STENCIL_VALUE_MASK, &stMask); glGetIntegerv(GL_STENCIL_WRITEMASK, &stWrite);
    glGetIntegerv(GL_STENCIL_FAIL, &stFail); glGetIntegerv(GL_STENCIL_PASS_DEPTH_FAIL, &stZFail);
    glGetIntegerv(GL_STENCIL_PASS_DEPTH_PASS, &stZPass);
    GLint prevBlendSrcRGB, prevBlendDstRGB, prevBlendSrcA, prevBlendDstA, prevEqRGB, prevEqA;
    glGetIntegerv(GL_BLEND_SRC_RGB, &prevBlendSrcRGB);
    glGetIntegerv(GL_BLEND_DST_RGB, &prevBlendDstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &prevBlendSrcA);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &prevBlendDstA);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &prevEqRGB);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &prevEqA);

    d.frameSeconds = frameSeconds;
    const bool resized = width != d.width || height != d.height;
    d.ensureTargets(width, height);
    if (resized || d.effects.empty()) {
        d.buildEffects();
        if (d.effects.empty() && d.addedFiles.empty()) d.preset = Preset();  // nothing usable: stop retrying every frame
    }
    // Effects added from the panel: compile now, inside the saved GL state.
    for (const auto& file : d.pendingAdds) {
        if (std::find(d.addedFiles.begin(), d.addedFiles.end(), file) == d.addedFiles.end())
            d.addedFiles.push_back(file);
        const bool loaded = std::any_of(d.effects.begin(), d.effects.end(),
                                        [&](const auto& e) { return e->file == file; });
        if (loaded) continue;
        auto effect = std::make_unique<Effect>();
        effect->file = file;
        d.error.clear();
        if (d.loadEffect(file, *effect)) {
            d.effects.push_back(std::move(effect));
        } else {
            log(LogLevel::Warn, d.error);
            if (effect->ubo) glDeleteBuffers(1, &effect->ubo);
        }
    }
    d.pendingAdds.clear();
    glBindVertexArray(d.vao);
    d.run((GLuint)prevDraw, width, height, mouseX_, mouseY_, mouseDown_);
    ++d.frameCount;

    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)prevRead);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)prevDraw);
    for (int i = 0; i < 16; ++i) { glActiveTexture(GL_TEXTURE0 + i); glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex[i]); }
    glActiveTexture(prevActive);
    glUseProgram(prevProgram);
    glBindVertexArray(prevVao);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    glColorMask(colorMask[0], colorMask[1], colorMask[2], colorMask[3]);
    glBlendFuncSeparate(prevBlendSrcRGB, prevBlendDstRGB, prevBlendSrcA, prevBlendDstA);
    glBlendEquationSeparate(prevEqRGB, prevEqA);
    (blend ? glEnable : glDisable)(GL_BLEND);
    (depth ? glEnable : glDisable)(GL_DEPTH_TEST);
    (cull ? glEnable : glDisable)(GL_CULL_FACE);
    (scissor ? glEnable : glDisable)(GL_SCISSOR_TEST);
    glStencilFunc(stFunc, stRef, stMask); glStencilMask(stWrite); glStencilOp(stFail, stZFail, stZPass);
    (stencil ? glEnable : glDisable)(GL_STENCIL_TEST);
    (framebufferSrgb ? glEnable : glDisable)(GL_FRAMEBUFFER_SRGB);
}

std::vector<TechniqueInfo> Runtime::techniques() const {
    std::vector<TechniqueInfo> out;
    for (const auto& e : impl_->effects)
        for (const auto& t : e->techniques) out.push_back({t.name, e->file, t.enabled});
    return out;
}

bool Runtime::setTechniqueEnabled(const std::string& name, bool on) {
    bool found = false;
    for (auto& e : impl_->effects)
        for (auto& t : e->techniques)
            if (t.name == name) {
                t.enabled = on;
                found = true;
                // Mirror into the preset so it can be saved.
                std::vector<std::string> list = impl_->preset.techniques();
                const std::string tag = name + "@" + e->file;
                list.erase(std::remove(list.begin(), list.end(), tag), list.end());
                if (on) list.push_back(tag);
                std::string joined;
                for (size_t i = 0; i < list.size(); ++i) joined += (i ? "," : "") + list[i];
                impl_->preset.set("", "Techniques", joined);
            }
    return found;
}

std::vector<UniformInfo> Runtime::uniforms() const {
    std::vector<UniformInfo> out;
    for (const auto& e : impl_->effects) {
        for (const auto& u : e->uniforms) {
            if (!u.info || !u.source.empty() || u.uiType.empty()) continue;
            UniformInfo info;
            info.effect = e->file;
            info.name = u.info->name;
            info.label = u.label;
            info.type = u.uiType;
            info.components = std::min<int>(4, (int)(u.info->type.rows * u.info->type.cols));
            info.isBool = u.info->type.is_boolean();
            info.isInt = u.info->type.is_integral() && !info.isBool;
            info.minimum = u.minimum; info.maximum = u.maximum; info.step = u.step;
            for (int i = 0; i < info.components; ++i) {
                const size_t offset = (size_t)u.info->offset + (size_t)i * 4;
                if (offset + 4 > e->uboData.size()) break;
                if (u.info->type.is_floating_point()) std::memcpy(&info.value[i], e->uboData.data() + offset, 4);
                else { int32_t v; std::memcpy(&v, e->uboData.data() + offset, 4); info.value[i] = (float)v; }
            }
            out.push_back(info);
        }
    }
    return out;
}

bool Runtime::setUniform(const std::string& effect, const std::string& name, const float* value, int count) {
    for (auto& e : impl_->effects) {
        if (e->file != effect) continue;
        for (auto& u : e->uniforms) {
            if (!u.info || u.info->name != name) continue;
            Impl::writeConstant(e->uboData.data(), *u.info, value, count);
            std::string text;
            for (int i = 0; i < count; ++i) {
                char buf[32];
                snprintf(buf, sizeof(buf), "%g", value[i]);
                text += (i ? "," : "") + std::string(buf);
            }
            impl_->preset.set(effect, name, text);
            return true;
        }
    }
    return false;
}

std::vector<std::pair<std::string, std::string>> Runtime::checkAll() {
    std::vector<std::pair<std::string, std::string>> results;
    if (!available_) return results;
    Impl& d = *impl_;
    const Preset savedPreset = d.preset;
    d.preset = Preset();
    if (d.width <= 0) { d.width = 1920; d.height = 1080; }
    std::vector<std::string> files;
    std::error_code ec;
    for (const auto& dir : d.shaderDirs)
        for (const auto& entry : fs::recursive_directory_iterator(dir, ec))
            if (entry.is_regular_file() && entry.path().extension() == ".fx")
                files.push_back(fs::relative(entry.path(), dir, ec).string());
    std::sort(files.begin(), files.end());
    files.erase(std::unique(files.begin(), files.end()), files.end());
    for (const auto& file : files) {
        Effect effect;
        effect.file = file;
        d.error.clear();
        const bool ok = d.loadEffect(file, effect);
        results.emplace_back(file, ok ? std::string() : d.error);
        for (auto& t : effect.techniques)
            for (auto& p : t.passes)
                if (p.program) glDeleteProgram(p.program);
        for (GLuint sampler : effect.samplerObjects) glDeleteSamplers(1, &sampler);
        if (effect.ubo) glDeleteBuffers(1, &effect.ubo);
    }
    for (auto& [name, t] : d.textures) d.freeTexture(*t);
    d.textures.clear();
    d.preset = savedPreset;
    d.error.clear();
    return results;
}

std::vector<std::pair<std::string, bool>> Runtime::availableEffects() {
    Impl& d = *impl_;
    const auto now = std::chrono::steady_clock::now();
    if (d.scanned.empty() || now - d.scanTime > std::chrono::seconds(2)) {
        d.scanned.clear();
        std::error_code ec;
        for (const auto& dir : d.shaderDirs)
            for (const auto& entry : fs::recursive_directory_iterator(dir, ec))
                if (entry.is_regular_file() && entry.path().extension() == ".fx")
                    d.scanned.push_back(fs::relative(entry.path(), dir, ec).string());
        std::sort(d.scanned.begin(), d.scanned.end());
        d.scanned.erase(std::unique(d.scanned.begin(), d.scanned.end()), d.scanned.end());
        d.scanTime = now;
    }
    std::vector<std::pair<std::string, bool>> out;
    for (const auto& file : d.scanned) {
        const bool loaded = std::any_of(d.effects.begin(), d.effects.end(), [&](const auto& e) { return e->file == file; }) ||
                            std::find(d.pendingAdds.begin(), d.pendingAdds.end(), file) != d.pendingAdds.end();
        out.emplace_back(file, loaded);
    }
    return out;
}

void Runtime::addEffect(const std::string& file) {
    if (available_) impl_->pendingAdds.push_back(file);
}

std::vector<std::string> Runtime::listPresets() const {
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(impl_->presetDir, ec))
        if (entry.is_regular_file() && entry.path().extension() == ".ini")
            out.push_back(fs::relative(entry.path(), impl_->presetDir, ec).string());
    std::sort(out.begin(), out.end());
    return out;
}

std::string Runtime::presetName() const { return impl_->presetPath; }
bool Runtime::installBundled(const std::string& presetName) {
    namespace fs = std::filesystem;
    std::vector<fs::path> roots = {"config"};
    std::error_code ec;
    const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
    if (!ec) roots.push_back(exe.parent_path().parent_path() / "share/torch/config");
    for (const auto& root : roots) {
        if (!fs::is_directory(root / "reshade-presets", ec)) continue;
        auto copyTree = [&](const fs::path& from, const fs::path& to) {
            if (!fs::is_directory(from, ec) || to.empty()) return;
            for (const auto& entry : fs::recursive_directory_iterator(from, ec)) {
                if (!entry.is_regular_file()) continue;
                const fs::path dest = to / fs::relative(entry.path(), from, ec);
                if (fs::exists(dest, ec)) continue;
                fs::create_directories(dest.parent_path(), ec);
                fs::copy_file(entry.path(), dest, ec);
            }
        };
        copyTree(root / "reshade-shaders/Shaders",
                 impl_->shaderDirs.empty() ? fs::path() : fs::path(impl_->shaderDirs.front()));
        copyTree(root / "reshade-presets", impl_->presetDir);
        break;
    }
    return fs::exists(fs::path(impl_->presetDir) / presetName, ec);
}

std::string Runtime::presetDirectory() const { return impl_->presetDir; }
std::string Runtime::lastError() const { return impl_->error; }

}  // namespace PostFx
