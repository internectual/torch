#include "render/world_post.h"

#include "core/console.h"
#include "render/gl_wrap.h"
#include <algorithm>
#include <array>

namespace WorldPost {
namespace {
constexpr char vertex[] = R"(
#version 330 core
out vec2 vUV;
void main() {
    vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    vUV = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

constexpr char fragment[] = R"(
#version 330 core
in vec2 vUV;
out vec4 frag;
uniform sampler2D uInput;
uniform sampler2D uBloom;
uniform vec2 uAxis;
uniform int uStage;

vec3 bright(vec2 uv) {
    vec3 c = texture(uInput, uv).rgb;
    c *= c; // Approximate linear light from the existing display-color render.
    float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));
    return c * smoothstep(0.55, 0.91, luma);
}

void main() {
    if (uStage == 0) {
        // Bright-pass before averaging so a small bright feature is not lost
        // in the four-times downsample.
        vec2 d = 1.0 / vec2(textureSize(uInput, 0));
        vec3 sum = vec3(0);
        for (int y = 0; y < 4; ++y)
            for (int x = 0; x < 4; ++x)
                sum += bright(vUV + (vec2(x, y) - 1.5) * d);
        frag = vec4(sum * (1.0 / 16.0), 1.0);
    } else if (uStage == 1) {
        vec3 b = texture(uInput, vUV).rgb * 0.227027;
        b += (texture(uInput, vUV + 1.384615 * uAxis).rgb +
              texture(uInput, vUV - 1.384615 * uAxis).rgb) * 0.316216;
        b += (texture(uInput, vUV + 3.230769 * uAxis).rgb +
              texture(uInput, vUV - 3.230769 * uAxis).rgb) * 0.070270;
        frag = vec4(b, 1.0);
    } else {
        vec4 src = texture(uInput, vUV);
        vec3 c = src.rgb * src.rgb * 1.13 + texture(uBloom, vUV).rgb * 0.075;
        // A gentle highlight shoulder. Scale all channels together to preserve
        // the hue, and leave the dark range free of lift or color grading.
        float peak = max(c.r, max(c.g, c.b));
        float over = max(peak - 0.66, 0.0);
        float mapped = min(peak, 0.66) + over / (1.0 + 1.25 * over);
        frag = vec4(sqrt(clamp(c * (mapped / max(peak, 1e-5)), 0.0, 1.0)), src.a);
    }
}
)";

constexpr std::array<GLenum, 5> caps = {
    GL_BLEND, GL_DEPTH_TEST, GL_STENCIL_TEST, GL_SCISSOR_TEST, GL_CULL_FACE
};

struct SavedState {
    GLint viewport[4]{}, draw = 0, read = 0, drawBuffer = 0, vao = 0, program = 0, active = 0;
    GLint texture[2]{}, sampler[2]{};
    GLboolean color[4]{}, enabled[caps.size()]{};

    SavedState() {
        glGetIntegerv(GL_VIEWPORT, viewport);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
        glGetIntegerv(GL_DRAW_BUFFER0, &drawBuffer);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        glGetBooleanv(GL_COLOR_WRITEMASK, color);
        for (size_t i = 0; i < caps.size(); ++i) {
            enabled[i] = glIsEnabled(caps[i]);
            if (enabled[i]) glDisable(caps[i]);
        }
        for (GLuint i = 0; i < 2; ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture[i]);
            glGetIntegeri_v(GL_SAMPLER_BINDING, i, &sampler[i]);
            if (sampler[i]) glBindSampler(i, 0);
        }
        glActiveTexture(GL_TEXTURE0);
    }
    ~SavedState() {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        glUseProgram(program);
        glBindVertexArray(vao);
        for (GLuint i = 0; i < 2; ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, texture[i]);
            if (sampler[i]) glBindSampler(i, sampler[i]);
        }
        glActiveTexture(active);
        glColorMask(color[0], color[1], color[2], color[3]);
        for (size_t i = 0; i < caps.size(); ++i)
            if (enabled[i]) glEnable(caps[i]);
    }
};

GLuint compile(GLenum type, const char* source) {
    const GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok) return shader;
    char log[1024]{};
    glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
    Console::instance().printf(LogLevel::Warn, "World post-processing shader: %s", log);
    glDeleteShader(shader);
    return 0;
}

struct Pass {
    GLuint program = 0, vao = 0;
    GLuint tex[3]{}, fbo[3]{}; // Full-size scene copy and two quarter-size bloom buffers.
    GLint input = -1, bloom = -1, stage = -1, axis = -1;
    int w = 0, h = 0, bw = 0, bh = 0;
    bool ready = false, failed = false;

    bool init() {
        const GLuint vs = compile(GL_VERTEX_SHADER, vertex);
        const GLuint fs = compile(GL_FRAGMENT_SHADER, fragment);
        if (vs && fs) {
            program = glCreateProgram();
            glAttachShader(program, vs);
            glAttachShader(program, fs);
            glLinkProgram(program);
        }
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        GLint ok = 0;
        if (program) glGetProgramiv(program, GL_LINK_STATUS, &ok);
        if (!ok) {
            if (program) {
                char log[1024]{};
                glGetProgramInfoLog(program, sizeof(log), nullptr, log);
                Console::instance().printf(LogLevel::Warn, "World post-processing link: %s", log);
                glDeleteProgram(program);
                program = 0;
            }
            failed = true;
            return false;
        }
        input = glGetUniformLocation(program, "uInput");
        bloom = glGetUniformLocation(program, "uBloom");
        stage = glGetUniformLocation(program, "uStage");
        axis = glGetUniformLocation(program, "uAxis");
        glGenVertexArrays(1, &vao);
        glGenTextures(3, tex);
        glGenFramebuffers(3, fbo);
        return true;
    }

    bool resize(int width, int height) {
        if (w == width && h == height) return ready;
        w = width; h = height;
        bw = std::max(1, (w + 3) / 4); bh = std::max(1, (h + 3) / 4);
        ready = false;
        GLint maxTexture = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTexture);
        if (w > maxTexture || h > maxTexture) return false;
        for (int i = 0; i < 3; ++i) {
            glBindTexture(GL_TEXTURE_2D, tex[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, i ? bw : w, i ? bh : h,
                         0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            const GLint filter = i ? GL_LINEAR : GL_NEAREST;
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo[i]);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[i], 0);
            if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                Console::instance().printf(LogLevel::Warn,
                    "World post-processing: could not allocate %dx%d buffers", w, h);
                return false;
            }
        }
        return ready = true;
    }
};
Pass pass;
} // namespace

void render() {
    if (pass.failed) return;
    const SavedState saved;
    const auto& vp = saved.viewport;
    if (vp[2] <= 0 || vp[3] <= 0 || saved.drawBuffer == GL_NONE) return;
    if (!pass.program && !pass.init()) return;
    if (!pass.resize(vp[2], vp[3])) return;

    // Same-size blit also resolves a multisampled desktop frame. This copies
    // only color, and uses the same WebGL2-compatible formats/ops as Vision.
    glBindFramebuffer(GL_READ_FRAMEBUFFER, saved.draw);
    GLint readBuffer = 0;
    glGetIntegerv(GL_READ_BUFFER, &readBuffer);
    if (readBuffer != saved.drawBuffer) glReadBuffer(saved.drawBuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, pass.fbo[0]);
    glBlitFramebuffer(vp[0], vp[1], vp[0] + vp[2], vp[1] + vp[3],
                      0, 0, pass.w, pass.h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    if (readBuffer != saved.drawBuffer) glReadBuffer(readBuffer);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glUseProgram(pass.program);
    glBindVertexArray(pass.vao);
    glUniform1i(pass.input, 0);
    glUniform1i(pass.bloom, 1);
    // Don't leave a bloom target bound as a sampler while writing to it, even
    // for stages that don't sample uBloom (WebGL rejects the feedback loop).
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, pass.tex[0]);
    glActiveTexture(GL_TEXTURE0);
    glViewport(0, 0, pass.bw, pass.bh);
    const auto filter = [](GLuint dest, GLuint src, int stage, float x, float y) {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dest);
        glBindTexture(GL_TEXTURE_2D, src);
        glUniform1i(pass.stage, stage);
        glUniform2f(pass.axis, x, y);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    };
    filter(pass.fbo[1], pass.tex[0], 0, 0, 0);
    filter(pass.fbo[2], pass.tex[1], 1, 1.0f / pass.bw, 0);
    filter(pass.fbo[1], pass.tex[2], 1, 0, 1.0f / pass.bh);

    glViewport(vp[0], vp[1], vp[2], vp[3]);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, pass.tex[1]);
    glActiveTexture(GL_TEXTURE0);
    filter(saved.draw, pass.tex[0], 2, 0, 0);
}

void shutdown() {
    if (pass.program) glDeleteProgram(pass.program);
    if (pass.vao) glDeleteVertexArrays(1, &pass.vao);
    if (pass.tex[0]) glDeleteTextures(3, pass.tex);
    if (pass.fbo[0]) glDeleteFramebuffers(3, pass.fbo);
    pass = {};
}
} // namespace WorldPost
