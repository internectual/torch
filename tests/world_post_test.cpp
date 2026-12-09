#include "render/world_post.h"

#include <GL/glew.h>
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <string_view>
#include <vector>

namespace {
auto pixel(int x, int y) {
    std::array<unsigned char, 4> p{};
    glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p.data());
    return p;
}

bool near(unsigned char value, int expected) {
    return std::abs(int(value) - expected) <= 2;
}

void checkPass(int width, int height, int samples, bool fingerprint) {
    GLuint target = 0, color = 0, ds = 0, unrelated = 0, savedVao = 0, sampler = 0, resolve = 0;
    glGenFramebuffers(1, &target);
    glGenFramebuffers(1, &unrelated);
    glGenRenderbuffers(1, &color);
    glGenRenderbuffers(1, &ds);
    glGenVertexArrays(1, &savedVao);
    glGenSamplers(1, &sampler);
    glBindFramebuffer(GL_FRAMEBUFFER, target);
    const auto attach = [&](GLuint rbo, GLenum format, GLenum attachment) {
        glBindRenderbuffer(GL_RENDERBUFFER, rbo);
        if (samples > 0)
            glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, format, width, height);
        else
            glRenderbufferStorage(GL_RENDERBUFFER, format, width, height);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, attachment, GL_RENDERBUFFER, rbo);
    };
    attach(color, GL_RGBA8, GL_COLOR_ATTACHMENT0);
    attach(ds, GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL_ATTACHMENT);
    assert(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

    glViewport(1, 2, width - 2, height - 4);
    glClearDepth(0.33);
    glClearStencil(7);
    glClearColor(0.2f, 0.2f, 0.2f, 0.6f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
    glScissor(16, 20, 12, 16);
    glClearColor(1, 1, 1, 0.8f);
    glClear(GL_COLOR_BUFFER_BIT);
    // A bright feature smaller than a bloom tile, next to a viewport edge.
    // Check all its taps as well as the large rectangle when comparing output.
    glScissor(1, height - 7, 1, 1);
    glClearColor(1.0f, 0.92f, 0.72f, 0.4f);
    glClear(GL_COLOR_BUFFER_BIT);

    glBindFramebuffer(GL_READ_FRAMEBUFFER, unrelated);
    glColorMask(GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE);
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_STENCIL_TEST);
    glEnable(GL_BLEND);
    glEnable(GL_CULL_FACE);
    glActiveTexture(GL_TEXTURE3);
    glBindSampler(0, sampler);
    glBindVertexArray(savedVao);
    WorldPost::render();
    assert(glGetError() == GL_NO_ERROR);

    GLint value = 0, vp[4]{};
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &value);
    assert(GLuint(value) == target);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &value);
    assert(GLuint(value) == unrelated);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &value);
    assert(GLuint(value) == savedVao);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &value);
    assert(value == GL_TEXTURE3);
    glGetIntegeri_v(GL_SAMPLER_BINDING, 0, &value);
    assert(GLuint(value) == sampler);
    glGetIntegerv(GL_VIEWPORT, vp);
    assert(vp[0] == 1 && vp[1] == 2 && vp[2] == width - 2 && vp[3] == height - 4);
    assert(glIsEnabled(GL_SCISSOR_TEST) && glIsEnabled(GL_DEPTH_TEST) &&
           glIsEnabled(GL_STENCIL_TEST) && glIsEnabled(GL_BLEND) && glIsEnabled(GL_CULL_FACE));
    GLboolean mask[4]{};
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    assert(!mask[0] && mask[1] && !mask[2] && mask[3]);

    glBindFramebuffer(GL_READ_FRAMEBUFFER, target);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    if (samples > 0) {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, unrelated);
        glGenRenderbuffers(1, &resolve);
        glBindRenderbuffer(GL_RENDERBUFFER, resolve);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, width, height);
        glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, resolve);
        glBlitFramebuffer(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, unrelated);
    } else {
        float depth = 0;
        unsigned char stencil = 0;
        glReadPixels(21, 28, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
        glReadPixels(21, 28, 1, 1, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, &stencil);
        assert(std::abs(depth - 0.33f) < 0.0001f && stencil == 7);
    }
    const auto outside = pixel(0, 0), dark = pixel(width - 5, height - 5);
    const auto halo = pixel(31, 28), bright = pixel(21, 28);
    assert(near(outside[0], 51) && near(dark[0], 54));
    assert(halo[0] >= dark[0] + 3 && halo[0] < bright[0]);
    assert(bright[0] < 254 && bright[0] > 230);
    assert(near(dark[3], 153) && near(bright[3], 204));
    assert(near(pixel(1, height - 7)[3], 102));
    if (fingerprint) {
        std::vector<unsigned char> rgba(size_t(width) * height * 4);
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        uint64_t hash = 0xcbf29ce484222325ull;
        for (const auto value : rgba) hash = (hash ^ value) * 0x100000001b3ull;
        std::printf("%dx%d samples=%d rgba=%016llx\n", width, height, samples,
                    static_cast<unsigned long long>(hash));
    }
    assert(glGetError() == GL_NO_ERROR);
    glDeleteSamplers(1, &sampler);
    glDeleteVertexArrays(1, &savedVao);
    glDeleteFramebuffers(1, &target);
    glDeleteFramebuffers(1, &unrelated);
    glDeleteRenderbuffers(1, &color);
    if (resolve) glDeleteRenderbuffers(1, &resolve);
    glDeleteRenderbuffers(1, &ds);
}
void timePass(int width, int height) {
    GLuint fbo = 0, rb = 0, query = 0;
    glGenFramebuffers(1, &fbo);
    glGenRenderbuffers(1, &rb);
    glGenQueries(1, &query);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, width, height);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    assert(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glViewport(0, 0, width, height);
    constexpr int warmup = 30;
    constexpr int samples = 180;
    std::vector<double> times;
    times.reserve(samples);
    for (int i = 0; i < warmup + samples; ++i) {
        // Reset the scene outside the GPU query so the graded image is
        // never fed back into the next sample.
        glClearColor(0.16f, 0.18f, 0.38f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST);
        glScissor(width / 4, height / 3, width / 5, height / 4);
        glClearColor(0.93f, 0.97f, 0.99f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        glBeginQuery(GL_TIME_ELAPSED, query);
        WorldPost::render();
        glEndQuery(GL_TIME_ELAPSED);
        GLuint64 elapsed = 0;
        glGetQueryObjectui64v(query, GL_QUERY_RESULT, &elapsed);
        if (i >= warmup) times.push_back(double(elapsed) / 1e6);
    }
    assert(glGetError() == GL_NO_ERROR);
    std::sort(times.begin(), times.end());
    std::printf("%dx%d GPU p50 %.3f p95 %.3f ms\n", width, height,
                times[times.size() / 2], times[times.size() * 95 / 100]);
    glDeleteQueries(1, &query);
    glDeleteFramebuffers(1, &fbo);
    glDeleteRenderbuffers(1, &rb);
}

}

int main(int argc, char** argv) {
    const std::string_view mode = argc == 2 ? argv[1] : "";
    const bool fingerprint = mode == "--fingerprint";
    const auto skip = [] {
        std::fprintf(stderr, "OpenGL test context unavailable: %s\n", SDL_GetError());
        SDL_Quit();
        return 77;
    };
    if (!SDL_Init(SDL_INIT_VIDEO)) return skip();
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    auto* window = SDL_CreateWindow("Torch world grade test", 96, 72, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    if (!window) return skip();
    auto context = SDL_GL_CreateContext(window);
    if (!context) return skip();
    glewExperimental = GL_TRUE;
    const auto result = glewInit();
    if ((result != GLEW_OK && result != GLEW_ERROR_NO_GLX_DISPLAY) || !GLEW_VERSION_3_3) return skip();
    while (glGetError() != GL_NO_ERROR) {}
    if (mode == "--benchmark") {
        std::printf("%s\n", reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
        timePass(1920, 1080);
        timePass(1919, 1079); // Fractional tiles after a window resize.
        timePass(3840, 2160);
    }
    checkPass(98, 72, 0, fingerprint);  // Exact 4×4 viewport tiles.
    checkPass(96, 72, 0, fingerprint);  // Fractional tiles on one axis.
    checkPass(101, 77, 0, fingerprint);
    GLint samples = 0;
    glGetIntegerv(GL_MAX_SAMPLES, &samples);
    if (samples >= 4) {
        checkPass(98, 72, 4, fingerprint);
        checkPass(96, 72, 4, fingerprint);
    }
    WorldPost::shutdown();
    SDL_GL_DestroyContext(context);
    SDL_DestroyWindow(window);
    SDL_Quit();
}
