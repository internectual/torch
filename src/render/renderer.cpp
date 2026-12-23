#include "render/gl_wrap.h"
#include "render/renderer.h"
#include "render/shader.h"
#include "render/world_post.h"
#include "core/engine.h"
#include "core/platform.h"
#include "core/console.h"
#include "fs/file_system.h"
#include "script/torquescript.h"
#include "stb_image.h"
#ifdef TORCH_HAVE_WEBP
#include <webp/decode.h>
#endif
#ifdef TORCH_HAVE_KTX2
#include <ktx.h>
#endif
#include <GL/glew.h>
#include <SDL3/SDL.h>
#include "../stb_image_write.h"
#include <zlib.h>
// Forward-declare stbi_write_png_to_mem (defined in stb_image_write_impl.cpp)
extern "C" unsigned char* stbi_write_png_to_mem(const unsigned char* pixels, int stride_bytes, int x, int y, int n, int* out_len);
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include "render/texture_frames.h"
#include "render/render_order.h"
#include <cctype>
#include <cstdlib>
#include <climits>
#include <cstring>
#include <iterator>
#include <string_view>

bool Renderer::useWebPTextureAssets() {
    auto* script = Engine::instance().scr;
    auto* ts = script ? script->ts() : nullptr;
    if (!ts) return true;
    const auto value = ts->getGlobal("$pref::Torch::LoadWebPTextures");
    const std::string stored = value.toString();
    return stored.empty() || value.toBool();
}

bool Renderer::useKTX2TextureAssets() {
#ifdef TORCH_HAVE_KTX2
    auto* script = Engine::instance().scr;
    auto* ts = script ? script->ts() : nullptr;
    if (!ts) return true;
    const auto value = ts->getGlobal("$pref::Torch::LoadKTX2Textures");
    const std::string stored = value.toString();
    return stored.empty() || value.toBool();
#else
    return false;
#endif
}

bool Renderer::useModernMaterialMaps() {
    auto* script = Engine::instance().scr;
    auto* ts = script ? script->ts() : nullptr;
    if (!ts) return false;
    const auto value = ts->getGlobal("$pref::Torch::ModernLighting");
    return !value.toString().empty() && value.toBool();
}

bool Renderer::useModernTreeAssets() {
    if (!useModernMaterialMaps()) return false;
    auto* script = Engine::instance().scr;
    auto* ts = script ? script->ts() : nullptr;
    if (!ts) return true;
    const auto value = ts->getGlobal("$pref::Torch::ModernTrees");
    return value.toString().empty() || value.toBool();
}

static bool isKTX2Path(std::string_view path);

bool Renderer::loadTextureAsset(FileSystem& fs, const char* path, Texture& texture,
                                std::string* resolvedPath,
                                std::vector<uint8_t>* selectedBytes) {
#ifdef TORCH_DEDICATED
    // Dedicated servers have no GL context and cannot upload textures.
    // Avoid reading and transcoding modern companions during mission loading.
    return false;
#endif
    const bool useWebP = useWebPTextureAssets();
    const bool useKTX2 = useKTX2TextureAssets();
    auto decode = [&](const std::vector<uint8_t>& data, const std::string& resolved) {
        std::string lower = resolved;
        for (char& c : lower) c = (char)std::tolower((unsigned char)c);
        if (lower.ends_with(".bm8")) texture.loadBM8(data.data(), data.size());
        else texture.load(data.data(), data.size());
        if (texture.loaded) {
            texture.resolvedAssetPath = resolved;
            if (resolvedPath) *resolvedPath = resolved;
            if (selectedBytes) *selectedBytes = data;
        }
        return texture.loaded;
    };

    std::vector<uint8_t> data;
    std::string selected;
    if (!fs.readTextureFile(path, data, &selected, useWebP, useKTX2) || data.empty()) return false;
    if (decode(data, selected)) return true;
    if (isKTX2Path(selected))
        Console::instance().printf(LogLevel::Warn, "KTX2 decode failed for '%s' (%zu bytes)", selected.c_str(), data.size());
    if (!useKTX2 || !isKTX2Path(selected)) return false;

    data.clear();
    selected.clear();
    return fs.readTextureFile(path, data, &selected, useWebP, false) && !data.empty() &&
           !isKTX2Path(selected) && decode(data, selected);
}

bool Renderer::loadTextureCompanionAsset(FileSystem& fs, const std::string& sourcePath,
                                         const char* mapKind, Texture& texture) {
    if (!mapKind || !*mapKind) return false;
    for (const unsigned char* p = (const unsigned char*)mapKind; *p; ++p)
        if (!std::isalnum(*p) && *p != '-' && *p != '_') return false;

    std::string source = sourcePath;
    std::string lower = source;
    for (char& c : lower) c = (char)std::tolower((unsigned char)c);
    if (lower.ends_with(".ktx2")) source.resize(source.size() - 5);
    else if (lower.size() > 5 && lower.ends_with(".webp")) {
        const std::string stem = lower.substr(0, lower.size() - 5);
        static constexpr const char* rasterExts[] = {".png", ".jpg", ".jpeg", ".bmp", ".gif", ".tga"};
        if (std::any_of(std::begin(rasterExts), std::end(rasterExts), [&](const char* ext) {
                const size_t n = std::strlen(ext);
                return stem.size() >= n && stem.compare(stem.size() - n, n, ext) == 0;
            })) source.resize(source.size() - 5);
    }

    const size_t slash = source.find_last_of("/\\");
    const std::string directory = slash == std::string::npos ? std::string() : source.substr(0, slash + 1);
    const std::string leaf = slash == std::string::npos ? source : source.substr(slash + 1);
    const size_t dot = leaf.find_last_of('.');
    const std::string stem = dot == std::string::npos ? leaf : leaf.substr(0, dot);
    if (leaf.empty() || stem.empty()) return false;
    const std::string companionBase = directory + "@" + leaf + "/" + stem + "." + mapKind;

    static constexpr const char* extensions[] = {".ktx2", ".webp", ".png", ".jpg", ".jpeg"};
    for (const char* extension : extensions) {
        if ((std::strcmp(extension, ".ktx2") == 0 && !useKTX2TextureAssets()) ||
            (std::strcmp(extension, ".webp") == 0 && !useWebPTextureAssets())) continue;
        const std::string candidate = companionBase + extension;
        if (loadTextureAsset(fs, candidate.c_str(), texture)) return true;
    }
    return false;
}

bool Renderer::readTextureRenderProfile(FileSystem& fs, const std::string& sourcePath,
                                        std::string& jsonText) {
    std::string source = sourcePath;
    std::string lower = source;
    for (char& c : lower) c = (char)std::tolower((unsigned char)c);
    if (lower.ends_with(".ktx2")) source.resize(source.size() - 5);
    else if (lower.size() > 5 && lower.ends_with(".webp")) {
        const std::string stem = lower.substr(0, lower.size() - 5);
        static constexpr const char* rasterExts[] = {".png", ".jpg", ".jpeg", ".bmp", ".gif", ".tga"};
        if (std::any_of(std::begin(rasterExts), std::end(rasterExts), [&](const char* ext) {
                const size_t n = std::strlen(ext);
                return stem.size() >= n && stem.compare(stem.size() - n, n, ext) == 0;
            })) source.resize(source.size() - 5);
    }
    const size_t slash = source.find_last_of("/\\");
    const std::string directory = slash == std::string::npos ? std::string() : source.substr(0, slash + 1);
    const std::string leaf = slash == std::string::npos ? source : source.substr(slash + 1);
    const size_t dot = leaf.find_last_of('.');
    const std::string stem = dot == std::string::npos ? leaf : leaf.substr(0, dot);
    if (leaf.empty() || stem.empty()) return false;
    const std::string path = directory + "@" + leaf + "/" + stem + ".render.json";
    return fs.readTextFile(path.c_str(), jsonText) && jsonText.size() <= 64 * 1024;
}

static bool isKTX2Path(std::string_view path) {
    static constexpr std::string_view suffix = ".ktx2";
    if (path.size() < suffix.size()) return false;
    const auto tail = path.substr(path.size() - suffix.size());
    return std::equal(tail.begin(), tail.end(), suffix.begin(), [](unsigned char a, unsigned char b) {
        return std::tolower(a) == b;
    });
}

struct Renderer::Impl {
    SDL_Window* window{};
    SDL_GLContext glContext{};
    std::unordered_map<std::string, Texture*> textures;
    std::unordered_set<std::string> missingTextures;
    // loadTextureFrames results by requested path; resolving touches the
    // filesystem, and effects ask every frame.
    struct FrameSet { std::vector<uint32_t> frames; std::vector<float> durations; bool found = false; };
    std::unordered_map<std::string, FrameSet> textureFrameCache;
    std::vector<Shader*> shaders;
    bool glewInit = false;

    // Current state
    MatrixF projection;
    MatrixF view;
    MatrixF model;
};

Renderer::Renderer() : impl(new Impl) {}
Renderer::~Renderer() { delete impl; }

bool Renderer::init(void* window) {
    impl->window = (SDL_Window*)window;
    impl->glContext = SDL_GL_GetCurrentContext();

    if (!impl->glContext) {
        Console::instance().printf(LogLevel::Error, "No OpenGL context available");
        return false;
    }

    glewExperimental = GL_TRUE;
    const GLenum err = glewInit();
    // Linux GLEW can finish loading the core GL entry points under SDL's
    // offscreen EGL driver, then fail only its optional GLX initialization.
    const char* videoDriver = SDL_GetCurrentVideoDriver();
    const bool usableOffscreenGL = err == GLEW_ERROR_NO_GLX_DISPLAY && videoDriver &&
        std::strcmp(videoDriver, "offscreen") == 0 && GLEW_VERSION_3_3 &&
        glGetString(GL_VERSION) != nullptr;
    if (err != GLEW_OK && !usableOffscreenGL) {
        Console::instance().printf(LogLevel::Error, "GLEW init failed: %s", glewGetErrorString(err));
        return false;
    }

    impl->glewInit = true;
    initialized = true;

    Console::instance().printf(LogLevel::Info, "Renderer: OpenGL %s, GLEW %s, Renderer: %s",
        glGetString(GL_VERSION), glewGetString(GLEW_VERSION), glGetString(GL_RENDERER));

    // Capture driver info for getVideoDriverInfo() (VENDOR\RENDERER\VERSION\EXTENSIONS).
    // GL_EXTENSIONS (string form) is NULL on core profiles — enumerate via glGetStringi.
    auto safeGL = [](GLenum name, const char* fallback) -> const char* {
        const char* s = (const char*)glGetString(name);
        return s ? s : fallback;
    };
    std::string extList;
    GLint nExt = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &nExt);
    if (nExt > 0) {
        extList.reserve(4096);
        for (GLint i = 0; i < nExt; i++) {
            const char* e = (const char*)glGetStringi(GL_EXTENSIONS, i);
            if (!e) continue;
            if (!extList.empty()) extList += ' ';
            extList += e;
        }
    }
    gpuInfo = std::string(safeGL(GL_VENDOR, "Unknown")) + "\t" +
              safeGL(GL_RENDERER, "Unknown") + "\t" +
              safeGL(GL_VERSION, "Unknown") + "\t" +
              extList;

    glEnable(GL_DEPTH_TEST);
    glEnable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(0.3f, 0.5f, 0.8f, 1.0f);

    ShaderManager::init();
    defaultShader = ShaderManager::getDefaultShader();
    currentShader = defaultShader;

    initShadowMap(cfg.shadowMapSize);

    return true;
}

bool Renderer::initShadowMap(int32_t size) {
    GLint maxTextureSize = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTextureSize);
    if (size < 256 || (maxTextureSize > 0 && size > maxTextureSize)) {
        Console::instance().printf(LogLevel::Warn, "Rejected shadow map size %d (max %d)",
                                   size, maxTextureSize);
        return false;
    }
    if (shadowFbo) {
        glDeleteFramebuffers(1, &shadowFbo);
        glDeleteTextures(1, &shadowDepthTex);
    }
    shadowSize = size;

    glGenTextures(1, &shadowDepthTex);
    glBindTexture(GL_TEXTURE_2D, shadowDepthTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32, size, size, 0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    // Enable depth comparison for shadow sampling (PCF)
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);

    glGenFramebuffers(1, &shadowFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, shadowFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, shadowDepthTex, 0);
    glDrawBuffer(GL_NONE);
    glReadBuffer(GL_NONE);

    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        Console::instance().printf(LogLevel::Error, "Shadow FBO incomplete: %x", status);
        shadowSize = 0;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    // Pre-compute bias matrix for NDC -> UV (0,1) mapping
    float bias[] = {
        0.5f, 0.0f, 0.0f, 0.5f,
        0.0f, 0.5f, 0.0f, 0.5f,
        0.0f, 0.0f, 0.5f, 0.5f,
        0.0f, 0.0f, 0.0f, 1.0f
    };
    memcpy((void*)shadowBiasMatrix.data(), bias, sizeof(bias));
    return shadowSize != 0;
}

void Renderer::beginShadowPass(const Point3F& lightDir, const Point3F& sceneCenter, float sceneRadius) {
    if (!shadowSize) return;

    glBindFramebuffer(GL_FRAMEBUFFER, shadowFbo);
    glViewport(0, 0, shadowSize, shadowSize);
    glClear(GL_DEPTH_BUFFER_BIT);
    glCullFace(GL_FRONT); // Front-face culling for shadow volumes (reduces peter-panning)
    glDisable(GL_BLEND);

    // Orthographic projection from light direction
    Point3F up = {0, 1, 0};
    if (fabsf(lightDir.y) > 0.99f) up = {1, 0, 0};

    float dist = sceneRadius * 1.5f;
    Point3F eye = {sceneCenter.x + lightDir.x * dist, sceneCenter.y + lightDir.y * dist, sceneCenter.z + lightDir.z * dist};
    MatrixF lightView;
    lightView.lookAt(eye, sceneCenter, up);

    MatrixF lightProj;
    lightProj.orthographic(-sceneRadius * 1.5f, sceneRadius * 1.5f,
                           -sceneRadius * 1.5f, sceneRadius * 1.5f,
                           0.1f, sceneRadius * 4.0f);

    shadowVP = lightProj * lightView;
    shadowBiasVP = shadowBiasMatrix * shadowVP;
}

void Renderer::endShadowPass() {
    if (!shadowSize) return;
    glBindFramebuffer(GL_FRAMEBUFFER, g_sceneFramebuffer);
    glViewport(0, 0, cfg.width, cfg.height);
    glCullFace(GL_BACK);
    glEnable(GL_BLEND);
}

void Renderer::shutdown() {
    if (!initialized && !impl->glewInit) return;
    WorldPost::shutdown();
    spriteBatchFlush();
    if (shadowFbo) glDeleteFramebuffers(1, &shadowFbo);
    if (shadowDepthTex) glDeleteTextures(1, &shadowDepthTex);
    shadowFbo = shadowDepthTex = 0;
    shadowSize = 0;
    if (spriteVAO) glDeleteVertexArrays(1, &spriteVAO);
    if (spriteVBO) glDeleteBuffers(1, &spriteVBO);
    if (spriteEBO) glDeleteBuffers(1, &spriteEBO);
    if (lineVAO) glDeleteVertexArrays(1, &lineVAO);
    if (lineVBO) glDeleteBuffers(1, &lineVBO);
    spriteVAO = spriteVBO = spriteEBO = lineVAO = lineVBO = 0;
    for (auto& [key, font] : fontCache) {
        if (font) { font->destroy(); delete font; }
    }
    fontCache.clear();
    defaultFont = nullptr;
    for (auto* shader : impl->shaders) {
        if (shader) { shader->destroy(); delete shader; }
    }
    impl->shaders.clear();
    ShaderManager::destroy();
    for (auto& [k, v] : impl->textures) {
        if (v) { v->destroy(); delete v; }
    }
    impl->textures.clear();
    impl->textureFrameCache.clear();
    impl->missingTextures.clear();
    initialized = false;
    impl->glewInit = false;
}

void Renderer::beginFrame(const ColorF& clearColor) {
    stats.drawCalls = 0;
    stats.triangles = 0;
    // The clear obeys the write masks and scissor; a pass that left them
    // changed would otherwise keep the old depth (every later draw fails)
    // or clear only part of the frame.
    glDepthMask(GL_TRUE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(clearColor.r, clearColor.g, clearColor.b, clearColor.a);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
}

void Renderer::endFrame() {
    glFlush();
}

void Renderer::setViewport(int32_t x, int32_t y, int32_t w, int32_t h) {
    glViewport(x, y, w, h);
}

void Renderer::setProjection(const MatrixF& proj) {
    impl->projection = proj;
    projection = proj;
    if (currentShader) {
        currentShader->bind();
        currentShader->setUniform("uProjection", proj);
    }
}

void Renderer::setView(const MatrixF& view) {
    impl->view = view;
    this->view = view;
    if (currentShader) {
        currentShader->bind();
        currentShader->setUniform("uView", view);
    }
}

void Renderer::setModel(const MatrixF& model) {
    impl->model = model;
    if (currentShader) {
        currentShader->bind();
        currentShader->setUniform("uModel", model);
    }
}

const MatrixF& Renderer::modelMatrix() const {
    return impl->model;
}

void Renderer::setCamera(const Point3F& pos, const Point3F& target, const Point3F& up) {
    cameraPos = pos;
    cameraTarget = target;
    MatrixF v;
    v.lookAt(pos, target, up);
    setView(v);

    auto& cfg = config();
    MatrixF p;
    const float aspect = std::max(1, cfg.width) / (float)std::max(1, cfg.height);
    p.perspective(Math::DEG2RAD(Math::horizontalFovToVertical(cfg.fov, aspect)),
                  aspect, cfg.nearPlane, cfg.farPlane);
    setProjection(p);
    sceneViewProjection = p * v;
    hasSceneCamera = true;
}

void Renderer::setDynamicLights(const std::vector<DynamicPointLight>& lights) {
    dynamicLights.clear();
    for (const auto& input : lights) {
        DynamicPointLight light = input;
        if (!std::isfinite(light.x) || !std::isfinite(light.y) || !std::isfinite(light.z) ||
            !std::isfinite(light.r) || !std::isfinite(light.g) || !std::isfinite(light.b) ||
            !std::isfinite(light.radius) || light.radius <= 0.0f)
            continue;
        light.r = std::clamp(light.r, 0.0f, 16.0f);
        light.g = std::clamp(light.g, 0.0f, 16.0f);
        light.b = std::clamp(light.b, 0.0f, 16.0f);
        light.radius = std::clamp(light.radius, 0.05f, 256.0f);
        dynamicLights.push_back(light);
    }
    // The nearest lights to the camera take the slots.
    const int slots = std::min(MAX_DYNAMIC_LIGHTS, std::max(0, cfg.maxLights));
    auto distance2 = [&](const DynamicPointLight& light) {
        const float dx = light.x - cameraPos.x, dy = light.y - cameraPos.y, dz = light.z - cameraPos.z;
        return dx * dx + dy * dy + dz * dz;
    };
    if ((int)dynamicLights.size() > slots) {
        std::stable_sort(dynamicLights.begin(), dynamicLights.end(),
            [&](const DynamicPointLight& a, const DynamicPointLight& b) { return distance2(a) < distance2(b); });
        dynamicLights.resize(slots);
    }
    // Projected radius in pixels: radius / distance x height / (2 tan(fov/2)).
    const float pixelsPerUnit = (float)cfg.height * 0.5f * projection.m[1][1];
    // Unit 13 holds the DIF probe array and the terrain ORM map. Sharing
    // it with a sampler2D invalidates shape draws even after lights expire.
    constexpr int32_t falloffUnit = 19;
    auto apply = [&](Shader* shader) {
        if (!shader) return;
        shader->bind();
        shader->setUniform("uLightFalloff", falloffUnit);
        shader->setUniform("uPointLightCount", (int32_t)dynamicLights.size());
        for (int i = 0; i < MAX_DYNAMIC_LIGHTS; ++i) {
            const auto* light = i < (int)dynamicLights.size() ? &dynamicLights[i] : nullptr;
            const float screenFade = light
                ? dynamicLightScreenFade(light->radius / std::max(std::sqrt(distance2(*light)), 1e-3f) * pixelsPerUnit)
                : 0.0f;
            shader->setUniform(("uPointLightPos[" + std::to_string(i) + "]").c_str(),
                light ? Point3F{light->x, light->y, light->z} : Point3F{});
            shader->setUniform(("uPointLightColor[" + std::to_string(i) + "]").c_str(),
                light ? Point3F{light->r, light->g, light->b} : Point3F{});
            shader->setUniform(("uPointLightParams[" + std::to_string(i) + "]").c_str(),
                light ? Point3F{light->radius, screenFade, 0.0f} : Point3F{});
        }
    };
    apply(ShaderManager::getDefaultShader());
    apply(ShaderManager::getTerrainShader());
    if (dynamicLights.empty()) return;
    // special/lightFalloffMono: the radial ramp the engine's light pass
    // textures its projected discs with.
    if (!lightFalloffTexture) lightFalloffTexture = loadTexture("textures/special/lightFalloffMono");
    if (lightFalloffTexture) {
        glActiveTexture(GL_TEXTURE0 + falloffUnit);
        glBindTexture(GL_TEXTURE_2D, lightFalloffTexture->id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glActiveTexture(GL_TEXTURE0);
    }
}

void Renderer::clearDynamicLights() { setDynamicLights({}); }

void Renderer::beginTransparentPass() {
    spriteBatchFlush();
    constexpr auto state = transparentPassState();
    if (state.depthTest) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    glDepthMask(state.depthWrite ? GL_TRUE : GL_FALSE);
    if (state.blending) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, state.additive ? GL_ONE : GL_ONE_MINUS_SRC_ALPHA);
}

void Renderer::endTransparentPass() {
    spriteBatchFlush();
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
    glDepthFunc(GL_LESS);
}

void Renderer::drawMesh(MeshData& mesh, const MatrixF& transform) {
    if (!mesh.uploaded) return;

    spriteBatchFlush();
    setModel(transform);
    mesh.render();
    stats.drawCalls++;
    stats.triangles += (int32_t)(mesh.indices.size() / 3);
}

void Renderer::drawLine(const Point3F& a, const Point3F& b, const ColorF& color) {
    spriteBatchFlush();
    auto* ls = ShaderManager::getLineShader();
    if (!ls) return;
    ls->bind();
    ls->setUniform("uProjection", projection);
    ls->setUniform("uView", view);
    ls->setUniform("uColor", color);

    if (!lineVAO) {
        glGenVertexArrays(1, &lineVAO);
        glGenBuffers(1, &lineVBO);
        glBindVertexArray(lineVAO);
        glBindBuffer(GL_ARRAY_BUFFER, lineVBO);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), 0);
        glEnableVertexAttribArray(0);
    }

    float verts[] = {a.x, a.y, a.z, b.x, b.y, b.z};
    glBindVertexArray(lineVAO);
    glBindBuffer(GL_ARRAY_BUFFER, lineVBO);
    glBufferData(GL_ARRAY_BUFFER, 6 * sizeof(float), verts, GL_DYNAMIC_DRAW);
    glDrawArrays(GL_LINES, 0, 2);

    stats.drawCalls++;
}

void Renderer::drawLineStrip(const std::vector<Point3F>& points, const ColorF& color) {
    if (points.size() < 2) return;
    spriteBatchFlush();
    auto* ls = ShaderManager::getLineShader();
    if (!ls) return;
    ls->bind();
    ls->setUniform("uProjection", projection);
    ls->setUniform("uView", view);
    ls->setUniform("uColor", color);

    size_t vertCount = points.size();
    std::vector<float> verts;
    verts.reserve(vertCount * 3);
    for (auto& p : points) { verts.push_back(p.x); verts.push_back(p.y); verts.push_back(p.z); }

    uint32_t vao, vbo;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, verts.size() * sizeof(float), verts.data(), GL_STATIC_DRAW);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), 0);
    glEnableVertexAttribArray(0);
    glDrawArrays(GL_LINE_STRIP, 0, (GLsizei)vertCount);
    glDeleteVertexArrays(1, &vao);
    glDeleteBuffers(1, &vbo);

    stats.drawCalls++;
}

void Renderer::drawBox(const Box3F& box, const ColorF& color) {
    Point3F verts[8] = {
        {box.min.x, box.min.y, box.min.z}, {box.max.x, box.min.y, box.min.z},
        {box.max.x, box.max.y, box.min.z}, {box.min.x, box.max.y, box.min.z},
        {box.min.x, box.min.y, box.max.z}, {box.max.x, box.min.y, box.max.z},
        {box.max.x, box.max.y, box.max.z}, {box.min.x, box.max.y, box.max.z}
    };
    int edges[12][2] = {
        {0,1},{1,2},{2,3},{3,0},{4,5},{5,6},{6,7},{7,4},{0,4},{1,5},{2,6},{3,7}
    };
    for (auto& e : edges)
        drawLine(verts[e[0]], verts[e[1]], color);
}

void Renderer::drawFilledQuad(float width, float depth) {
    spriteBatchFlush();
    static uint32_t vao = 0, vbo = 0;
    if (!vao) {
        float verts[] = {
            0, 0, 0,  0, 0,  width, 0, 0, 1, 0,  width, 0, depth, 1, 1,
            0, 0, 0,  0, 0,  width, 0, depth, 1, 1,  0, 0, depth, 0, 1
        };
        glGenVertexArrays(1, &vao);
        glGenBuffers(1, &vbo);
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void*)(3 * sizeof(float)));
        glEnableVertexAttribArray(1);
    }
    glBindVertexArray(vao);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    stats.drawCalls++;
}

void Renderer::initSpriteVAO() {
    if (spriteVAO) return;
    glGenVertexArrays(1, &spriteVAO);
    glGenBuffers(1, &spriteVBO);
    glBindVertexArray(spriteVAO);
    glBindBuffer(GL_ARRAY_BUFFER, spriteVBO);
    glBufferData(GL_ARRAY_BUFFER, sizeof(float) * 54, nullptr, GL_DYNAMIC_DRAW);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 9 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 9 * sizeof(float), (void*)(3 * sizeof(float)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, 9 * sizeof(float), (void*)(5 * sizeof(float)));
    glEnableVertexAttribArray(2);
}

void Renderer::spriteBatchAdd(float* verts, uint32_t texId, bool additive) {
    const bool depthTest = glIsEnabled(GL_DEPTH_TEST) == GL_TRUE;
    const bool depthWrite = [&]() {
        GLboolean value = GL_TRUE;
        glGetBooleanv(GL_DEPTH_WRITEMASK, &value);
        return value == GL_TRUE;
    }();
    const bool blend = glIsEnabled(GL_BLEND) == GL_TRUE;
    if ((texId != spriteBatchTex || additive != spriteBatchAdditive ||
         depthTest != spriteBatchDepthTest || depthWrite != spriteBatchDepthWrite ||
         blend != spriteBatchBlend) && spriteBatchCount > 0) {
        spriteBatchFlush();
    }
    spriteBatchTex = texId;
    spriteBatchAdditive = additive;
    spriteBatchDepthTest = depthTest;
    spriteBatchDepthWrite = depthWrite;
    spriteBatchBlend = blend;
    spriteBatchBuf.insert(spriteBatchBuf.end(), verts, verts + 54);
    spriteBatchCount++;
    if (spriteBatchCount >= SPRITE_BATCH_MAX) {
        spriteBatchFlush();
    }
}

void Renderer::spriteBatchFlush() {
    if (spriteBatchCount == 0) return;
    initSpriteVAO();

    auto* ss = ShaderManager::getSpriteShader();
    if (!ss) {
        spriteBatchBuf.clear();
        spriteBatchCount = 0;
        spriteBatchTex = UINT32_MAX;
        spriteBatchAdditive = false;
        return;
    }
    ss->bind();
    ss->setUniform("uProjection", projection);
    ss->setUniform("uView", view);
    if (spriteBatchTex == UINT32_MAX) {
        ss->setUniform("uUseTexture", false);
    } else {
        ss->setUniform("uUseTexture", int32_t(1));
        ss->setUniform("uTexture", int32_t(0));
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, spriteBatchTex);
    }

    glBindVertexArray(spriteVAO);
    glBindBuffer(GL_ARRAY_BUFFER, spriteVBO);
    GLS_uploadDrawVertices(spriteBatchBuf.size() * sizeof(float), spriteBatchBuf.data());

    // Quads are wound for front-facing with culling OFF. Preserve every state
    // changed here: effects and GUI use the same accumulator but different GL
    // depth/blend state.
    GLboolean cullWasOn = glIsEnabled(GL_CULL_FACE);
    GLboolean depthWasOn = glIsEnabled(GL_DEPTH_TEST);
    GLboolean blendWasOn = glIsEnabled(GL_BLEND);
    GLboolean depthWriteWasOn = GL_TRUE;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depthWriteWasOn);
    GLint blendSrcRGB = GL_SRC_ALPHA, blendDstRGB = GL_ONE_MINUS_SRC_ALPHA;
    GLint blendSrcAlpha = GL_SRC_ALPHA, blendDstAlpha = GL_ONE_MINUS_SRC_ALPHA;
    glGetIntegerv(GL_BLEND_SRC_RGB, &blendSrcRGB);
    glGetIntegerv(GL_BLEND_DST_RGB, &blendDstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &blendSrcAlpha);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &blendDstAlpha);
    glDisable(GL_CULL_FACE);
    if (spriteBatchDepthTest) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (spriteBatchBlend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    glDepthMask(spriteBatchDepthWrite ? GL_TRUE : GL_FALSE);
    glBlendFunc(GL_SRC_ALPHA, spriteBatchAdditive ? GL_ONE : GL_ONE_MINUS_SRC_ALPHA);
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(spriteBatchBuf.size() / 9));
    if (cullWasOn) glEnable(GL_CULL_FACE);
    else glDisable(GL_CULL_FACE);
    if (depthWasOn) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (blendWasOn) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    glDepthMask(depthWriteWasOn);
    glBlendFuncSeparate((GLenum)blendSrcRGB, (GLenum)blendDstRGB,
                        (GLenum)blendSrcAlpha, (GLenum)blendDstAlpha);

    stats.drawCalls++;
    stats.triangles += (int32_t)(spriteBatchBuf.size() / 27);
    spriteBatchBuf.clear();
    spriteBatchCount = 0;
    spriteBatchTex = UINT32_MAX;
    spriteBatchAdditive = false;
}

void Renderer::flushSpriteBatch() {
    spriteBatchFlush();
}

void Renderer::drawRectFill(const Point3F& a, const Point3F& b, const ColorF& color) {
    float verts[] = {
        a.x, a.y, a.z,  0,0,  color.r, color.g, color.b, color.a,
        b.x, a.y, a.z,  0,0,  color.r, color.g, color.b, color.a,
        a.x, b.y, a.z,  0,0,  color.r, color.g, color.b, color.a,
        b.x, a.y, a.z,  0,0,  color.r, color.g, color.b, color.a,
        b.x, b.y, a.z,  0,0,  color.r, color.g, color.b, color.a,
        a.x, b.y, a.z,  0,0,  color.r, color.g, color.b, color.a,
    };
    spriteBatchAdd(verts, UINT32_MAX);
}
void Renderer::drawTexturedRect(const Point3F& a, const Point3F& b, uint32_t texId) {
    float verts[] = {
        a.x, a.y, a.z,  0,0,  1,1,1,1,
        b.x, a.y, a.z,  1,0,  1,1,1,1,
        a.x, b.y, a.z,  0,1,  1,1,1,1,
        b.x, a.y, a.z,  1,0,  1,1,1,1,
        b.x, b.y, a.z,  1,1,  1,1,1,1,
        a.x, b.y, a.z,  0,1,  1,1,1,1,
    };
    spriteBatchAdd(verts, texId);
}

void Renderer::drawTexturedRectUV(const Point3F& a, const Point3F& b, uint32_t texId, float u0, float v0, float u1, float v1, const ColorF* tint) {
    float cr = tint ? tint->r : 1, cg = tint ? tint->g : 1, cb = tint ? tint->b : 1, ca = tint ? tint->a : 1;
    float verts[] = {
        a.x,a.y,a.z, u0,v0, cr,cg,cb,ca,
        b.x,a.y,a.z, u1,v0, cr,cg,cb,ca,
        a.x,b.y,a.z, u0,v1, cr,cg,cb,ca,
        b.x,a.y,a.z, u1,v0, cr,cg,cb,ca,
        b.x,b.y,a.z, u1,v1, cr,cg,cb,ca,
        a.x,b.y,a.z, u0,v1, cr,cg,cb,ca,
    };
    spriteBatchAdd(verts, texId);
}

void Renderer::drawTexturedQuad(const Point3F& a, const Point3F& b, const Point3F& c,
                                const Point3F& d, uint32_t texture, const ColorF& tint,
                                float u0, float v0, float u1, float v1, bool additive) {
    float verts[] = {
        a.x,a.y,a.z,u0,v0,tint.r,tint.g,tint.b,tint.a,
        b.x,b.y,b.z,u1,v0,tint.r,tint.g,tint.b,tint.a,
        d.x,d.y,d.z,u0,v1,tint.r,tint.g,tint.b,tint.a,
        b.x,b.y,b.z,u1,v0,tint.r,tint.g,tint.b,tint.a,
        c.x,c.y,c.z,u1,v1,tint.r,tint.g,tint.b,tint.a,
        d.x,d.y,d.z,u0,v1,tint.r,tint.g,tint.b,tint.a,
    };
    spriteBatchAdd(const_cast<float*>(verts), texture, additive);
}

void Renderer::drawTexturedTriangle(const Point3F p[3], const float uv[3][2], const ColorF colors[3],
                                    uint32_t texture, bool additive) {
    // The sprite batch takes quads of two triangles; the second is degenerate.
    float verts[54];
    for (int i = 0; i < 6; ++i) {
        const int k = i < 3 ? i : 2;
        float* v = verts + i * 9;
        v[0] = p[k].x; v[1] = p[k].y; v[2] = p[k].z; v[3] = uv[k][0]; v[4] = uv[k][1];
        v[5] = colors[k].r; v[6] = colors[k].g; v[7] = colors[k].b; v[8] = colors[k].a;
    }
    spriteBatchAdd(verts, texture, additive);
}

void Renderer::drawTexturedQuadColors(const Point3F& a, const Point3F& b, const Point3F& c,
                                      const Point3F& d, uint32_t texture, const ColorF colors[4],
                                      float u0, float v0, float u1, float v1, bool additive) {
    const ColorF& ca = colors[0]; const ColorF& cb = colors[1];
    const ColorF& cc = colors[2]; const ColorF& cd = colors[3];
    float verts[] = {
        a.x,a.y,a.z,u0,v0,ca.r,ca.g,ca.b,ca.a,
        b.x,b.y,b.z,u1,v0,cb.r,cb.g,cb.b,cb.a,
        d.x,d.y,d.z,u0,v1,cd.r,cd.g,cd.b,cd.a,
        b.x,b.y,b.z,u1,v0,cb.r,cb.g,cb.b,cb.a,
        c.x,c.y,c.z,u1,v1,cc.r,cc.g,cc.b,cc.a,
        d.x,d.y,d.z,u0,v1,cd.r,cd.g,cd.b,cd.a,
    };
    spriteBatchAdd(verts, texture, additive);
}

void Renderer::drawSprite(const Point3F& pos, float size, const ColorF& color,
                           uint32_t texture, bool additive, float angle) {
    initSpriteVAO();

    // Billboarding: extract right/up from view matrix
    const float* v = view.data();
    Point3F right = {v[0], v[4], v[8]};  // first column (transpose for row-major in memory)
    Point3F up = {v[1], v[5], v[9]};     // second column
    if (angle != 0.0f) {
        // Spin the corners in the view plane.
        const float c = std::cos(angle), sn = std::sin(angle);
        const Point3F r2{right.x * c + up.x * sn, right.y * c + up.y * sn, right.z * c + up.z * sn};
        const Point3F u2{up.x * c - right.x * sn, up.y * c - right.y * sn, up.z * c - right.z * sn};
        right = r2; up = u2;
    }
    float s = size * 0.5f;

    float f[] = {
        pos.x + (-right.x + up.x) * s, pos.y + (-right.y + up.y) * s, pos.z + (-right.z + up.z) * s,  0,0, color.r,color.g,color.b,color.a,
        pos.x + (right.x + up.x) * s,  pos.y + (right.y + up.y) * s,  pos.z + (right.z + up.z) * s,   1,0, color.r,color.g,color.b,color.a,
        pos.x + (right.x - up.x) * s,  pos.y + (right.y - up.y) * s,  pos.z + (right.z - up.z) * s,   1,1, color.r,color.g,color.b,color.a,
        pos.x + (right.x - up.x) * s,  pos.y + (right.y - up.y) * s,  pos.z + (right.z - up.z) * s,   1,1, color.r,color.g,color.b,color.a,
        pos.x + (-right.x - up.x) * s, pos.y + (-right.y - up.y) * s, pos.z + (-right.z - up.z) * s,  0,1, color.r,color.g,color.b,color.a,
        pos.x + (-right.x + up.x) * s, pos.y + (-right.y + up.y) * s, pos.z + (-right.z + up.z) * s,  0,0, color.r,color.g,color.b,color.a,
    };
    GLboolean depthWrite = GL_TRUE;
    const GLboolean blendWasOn = glIsEnabled(GL_BLEND);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depthWrite);
    glEnable(GL_BLEND);
    glDepthMask(GL_FALSE);
    spriteBatchAdd(f, texture, additive);
    glDepthMask(depthWrite);
    if (!blendWasOn) glDisable(GL_BLEND);
}

void Renderer::drawVelocitySprite(const Point3F& pos, float size, const ColorF& color,
                                  const Point3F& direction, uint32_t texture, bool additive) {
    const float dl = std::sqrt(direction.x * direction.x + direction.y * direction.y + direction.z * direction.z);
    if (dl < 0.0001f) return;
    const Point3F dir{direction.x / dl, direction.y / dl, direction.z / dl};
    const Point3F fromCam{pos.x - cameraPos.x, pos.y - cameraPos.y, pos.z - cameraPos.z};
    Point3F across{fromCam.y * dir.z - fromCam.z * dir.y, fromCam.z * dir.x - fromCam.x * dir.z,
                   fromCam.x * dir.y - fromCam.y * dir.x};
    const float al = std::sqrt(across.x * across.x + across.y * across.y + across.z * across.z);
    if (al < 0.0001f) return;
    across = {across.x / al, across.y / al, across.z / al};
    initSpriteVAO();
    const float h = size * 0.5f;
    auto corner = [&](float u, float w) {
        return Point3F{pos.x + (dir.x * u + across.x * w) * h, pos.y + (dir.y * u + across.y * w) * h,
                       pos.z + (dir.z * u + across.z * w) * h};
    };
    const Point3F a = corner(-1, 1), b = corner(1, 1), c = corner(1, -1), d = corner(-1, -1);
    float f[] = {a.x,a.y,a.z,0,0,color.r,color.g,color.b,color.a, b.x,b.y,b.z,1,0,color.r,color.g,color.b,color.a,
                 c.x,c.y,c.z,1,1,color.r,color.g,color.b,color.a, c.x,c.y,c.z,1,1,color.r,color.g,color.b,color.a,
                 d.x,d.y,d.z,0,1,color.r,color.g,color.b,color.a, a.x,a.y,a.z,0,0,color.r,color.g,color.b,color.a};
    GLboolean depthWrite = GL_TRUE;
    const GLboolean blendWasOn = glIsEnabled(GL_BLEND);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depthWrite);
    glEnable(GL_BLEND);
    glDepthMask(GL_FALSE);
    spriteBatchAdd(f, texture, additive);
    glDepthMask(depthWrite);
    if (!blendWasOn) glDisable(GL_BLEND);
}

void Renderer::drawOrientedSprite(const Point3F& pos, float size, const ColorF& color,
                                  const Point3F& direction, float angle,
                                  uint32_t texture, bool additive) {
    drawOrientedSpriteRect(pos, size, size, color, direction, angle, texture, 0, 0, 1, 1, additive);
}

void Renderer::drawOrientedSpriteRect(const Point3F& pos, float width, float height, const ColorF& color,
                                      const Point3F& direction, float angle, uint32_t texture,
                                      float u0, float v0, float u1, float v1, bool additive,
                                      const Point3F* upAxis) {
    initSpriteVAO();
    Point3F normal = direction;
    float length = std::sqrt(normal.x * normal.x + normal.y * normal.y + normal.z * normal.z);
    if (length < 0.0001f) { drawSprite(pos, std::max(width, height), color, texture, additive); return; }
    normal.x /= length; normal.y /= length; normal.z /= length;
    // A world-fixed up axis (decals) or, by default, toward the camera.
    Point3F toCamera = upAxis ? *upAxis : Point3F{cameraPos.x - pos.x, cameraPos.y - pos.y, cameraPos.z - pos.z};
    float projection = toCamera.x * normal.x + toCamera.y * normal.y + toCamera.z * normal.z;
    Point3F up{toCamera.x - normal.x * projection, toCamera.y - normal.y * projection,
               toCamera.z - normal.z * projection};
    length = std::sqrt(up.x * up.x + up.y * up.y + up.z * up.z);
    if (length < 0.0001f) {
        up = std::fabs(normal.y) < 0.9f ? Point3F{0, 1, 0} : Point3F{1, 0, 0};
        length = 1.0f;
    }
    up.x /= length; up.y /= length; up.z /= length;
    Point3F right{normal.y * up.z - normal.z * up.y,
                  normal.z * up.x - normal.x * up.z,
                  normal.x * up.y - normal.y * up.x};
    const float c = std::cos(angle), s = std::sin(angle);
    Point3F rr{right.x * c + up.x * s, right.y * c + up.y * s, right.z * c + up.z * s};
    Point3F uu{up.x * c - right.x * s, up.y * c - right.y * s, up.z * c - right.z * s};
    const float halfWidth = width * 0.5f, halfHeight = height * 0.5f;
    auto corner = [&](float x, float y) { return Point3F{
        pos.x + rr.x * x * halfWidth + uu.x * y * halfHeight,
        pos.y + rr.y * x * halfWidth + uu.y * y * halfHeight,
        pos.z + rr.z * x * halfWidth + uu.z * y * halfHeight}; };
    const Point3F a = corner(-1, 1), b = corner(1, 1), c0 = corner(1, -1), d = corner(-1, -1);
    float f[] = {a.x,a.y,a.z,u0,v0,color.r,color.g,color.b,color.a, b.x,b.y,b.z,u1,v0,color.r,color.g,color.b,color.a,
                 c0.x,c0.y,c0.z,u1,v1,color.r,color.g,color.b,color.a, c0.x,c0.y,c0.z,u1,v1,color.r,color.g,color.b,color.a,
                 d.x,d.y,d.z,u0,v1,color.r,color.g,color.b,color.a, a.x,a.y,a.z,u0,v0,color.r,color.g,color.b,color.a};
    GLboolean depthWrite = GL_TRUE;
    const GLboolean blendWasOn = glIsEnabled(GL_BLEND);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depthWrite);
    glEnable(GL_BLEND);
    glDepthMask(GL_FALSE);
    spriteBatchAdd(f, texture, additive);
    glDepthMask(depthWrite);
    if (!blendWasOn) glDisable(GL_BLEND);
}

void Renderer::drawShockwaveRing(const Point3F& center, float radius, float width,
                                 float height, int segments, uint32_t texture,
                                 const ColorF& color, float texWrap, bool additive,
                                 bool renderBottom, const Point3F& normal) {
    if (segments < 4) segments = 4;
    segments = std::min(segments, 256);
    const float inner = std::max(0.0f, radius - width * 0.5f);
    const float outer = radius + width * 0.5f;
    Point3F n = normal;
    const float nLen = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
    if (nLen > 0.0001f) { n.x /= nLen; n.y /= nLen; n.z /= nLen; }
    const Point3F reference = std::fabs(n.y) < 0.9f ? Point3F{0, 1, 0} : Point3F{1, 0, 0};
    Point3F tangent{n.y * reference.z - n.z * reference.y,
                    n.z * reference.x - n.x * reference.z,
                    n.x * reference.y - n.y * reference.x};
    const float tangentLen = std::sqrt(tangent.x * tangent.x + tangent.y * tangent.y + tangent.z * tangent.z);
    if (tangentLen > 0.0001f) { tangent.x /= tangentLen; tangent.y /= tangentLen; tangent.z /= tangentLen; }
    Point3F bitangent{n.y * tangent.z - n.z * tangent.y,
                      n.z * tangent.x - n.x * tangent.z,
                      n.x * tangent.y - n.y * tangent.x};
    const auto ringPoint = [&](float angle, float distance, float normalOffset) {
        const float c = std::cos(angle), s = std::sin(angle);
        return Point3F{
            center.x + (tangent.x * c + bitangent.x * s) * distance + n.x * normalOffset,
            center.y + (tangent.y * c + bitangent.y * s) * distance + n.y * normalOffset,
            center.z + (tangent.z * c + bitangent.z * s) * distance + n.z * normalOffset};
    };
    const auto drawSurface = [&](float yOffset, float surfaceHeight) {
      for (int i = 0; i < segments; ++i) {
        const float a0 = (float)i / segments * 2.0f * Math::PI;
        const float a1 = (float)(i + 1) / segments * 2.0f * Math::PI;
        const float u0 = (float)i / segments * texWrap;
        const float u1 = (float)(i + 1) / segments * texWrap;
        const Point3F outerA = ringPoint(a0, outer, yOffset + surfaceHeight);
        const Point3F innerA = ringPoint(a0, inner, yOffset);
        const Point3F outerB = ringPoint(a1, outer, yOffset + surfaceHeight);
        const Point3F innerB = ringPoint(a1, inner, yOffset);
        float verts[] = {
            outerA.x, outerA.y, outerA.z, u0, 0.05f, color.r,color.g,color.b,color.a,
            innerA.x, innerA.y, innerA.z, u0, 0.95f, color.r,color.g,color.b,color.a,
            outerB.x, outerB.y, outerB.z, u1, 0.05f, color.r,color.g,color.b,color.a,
            innerA.x, innerA.y, innerA.z, u0, 0.95f, color.r,color.g,color.b,color.a,
            innerB.x, innerB.y, innerB.z, u1, 0.95f, color.r,color.g,color.b,color.a,
            outerB.x, outerB.y, outerB.z, u1, 0.05f, color.r,color.g,color.b,color.a,
        };
        spriteBatchAdd(verts, texture, additive);
      }
    };
    drawSurface(0.0f, height);
    if (renderBottom) drawSurface(height, -height);
}

Texture* Renderer::loadTexture(const char* path, bool clampToEdge) {
    if (!path || !*path) return nullptr;
    if (impl->missingTextures.contains(path)) return nullptr;
    const std::string cacheKey = std::string(path) + '\x1f' + (clampToEdge ? "clamp" : "repeat");
    auto it = impl->textures.find(cacheKey);
    if (it != impl->textures.end()) {
        // Do not retain failed/no-context loads as permanent asset handles.
        if (it->second && it->second->loaded) return it->second;
        if (!it->second) impl->textures.erase(it);
        else {
            delete it->second;
            impl->textures.erase(it);
        }
    }

    std::vector<uint8_t> data;
    std::string resolvedPath;
    if (!Engine::instance().fs().readTextureFile(path, data, &resolvedPath,
                                                  Renderer::useWebPTextureAssets(), Renderer::useKTX2TextureAssets())) {
        impl->missingTextures.insert(path);
        Console::instance().printf(LogLevel::Warn,
            "Texture asset missing: '%s' (requested by renderer)", path);
        return nullptr;
    }
    if (data.empty()) {
        impl->missingTextures.insert(path);
        Console::instance().printf(LogLevel::Warn,
            "Texture asset empty: '%s' (resolved as '%s')", path, resolvedPath.c_str());
        return nullptr;
    }

    auto* tex = new Texture;
    tex->sourcePath = path;
    tex->resolvedAssetPath = resolvedPath;
    {
        // GUI/HUD art is read back for bitmap-array cells and must stay exact.
        std::string lower = path;
        for (char& c : lower) c = (char)std::tolower((unsigned char)c);
        tex->allowCompression = lower.find("gui/") == std::string::npos &&
                                lower.find("hud") == std::string::npos &&
                                lower.find("font") == std::string::npos;
    }
    std::string extension = resolvedPath;
    for (char& c : extension) c = (char)std::tolower((unsigned char)c);
    if (extension.ends_with(".bm8")) tex->loadBM8(data.data(), data.size());
    else tex->load(data.data(), data.size());
    if (!tex->loaded && isKTX2Path(resolvedPath)) {
        std::vector<uint8_t> fallback;
        std::string fallbackPath;
        if (Engine::instance().fs().readTextureFile(path, fallback, &fallbackPath,
                Renderer::useWebPTextureAssets(), false) && !fallback.empty() && !isKTX2Path(fallbackPath)) {
            if (fallbackPath.ends_with(".bm8")) tex->loadBM8(fallback.data(), fallback.size());
            else tex->load(fallback.data(), fallback.size());
            if (tex->loaded) resolvedPath = std::move(fallbackPath);
        }
    }
    if (!tex->loaded) {
        impl->missingTextures.insert(path);
        Console::instance().printf(LogLevel::Error,
            "Texture asset decode failed: '%s' (resolved as '%s')",
            path, resolvedPath.c_str());
        delete tex;
        return nullptr;
    }
    tex->setClampToEdge(clampToEdge);
    impl->textures[cacheKey] = tex;
    stats.textures++;
    Console::instance().printf(LogLevel::Debug, "Texture loaded: %s (%dx%d)", path, tex->width, tex->height);
    return tex;
}

float Renderer::textureAnisotropy() {
    if (!GLEW_EXT_texture_filter_anisotropic) return 1.0f;
    GLfloat maxAniso = 1.0f;
    glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &maxAniso);
    const float level = std::clamp(Console::instance().getFloatVariable("$pref::OpenGL::anisotropy", 1.0f), 0.0f, 1.0f);
    return std::max(1.0f, 1.0f + level * (maxAniso - 1.0f));
}

void Renderer::reloadTextureCache() {
    if (!SDL_GL_GetCurrentContext()) return;
    const float aniso = textureAnisotropy();
    GLint previous = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
    for (auto& entry : impl->textures) {
        Texture* tex = entry.second;
        if (!tex || !tex->loaded || !tex->id) continue;
        if (tex->allowCompression && !tex->sourcePath.empty()) {
            std::vector<uint8_t> data;
            if (Engine::instance().fs().readTextureFile(tex->sourcePath.c_str(), data, nullptr,
                    Renderer::useWebPTextureAssets(), Renderer::useKTX2TextureAssets()) && !data.empty()) {
                const bool clamp = tex->clampToEdge;
                tex->keepGlId = true;
                const bool wasAlpha = tex->hasAlpha;
                std::string lower = tex->sourcePath;
                for (char& c : lower) c = (char)std::tolower((unsigned char)c);
                if (lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".bm8") == 0) tex->loadBM8(data.data(), data.size());
                else tex->load(data.data(), data.size());
                if (!tex->loaded && Renderer::useKTX2TextureAssets()) {
                    std::vector<uint8_t> fallback;
                    std::string fallbackPath;
                    if (Engine::instance().fs().readTextureFile(tex->sourcePath.c_str(), fallback,
                            &fallbackPath, Renderer::useWebPTextureAssets(), false) && !fallback.empty() &&
                        !isKTX2Path(fallbackPath)) {
                        if (fallbackPath.ends_with(".bm8")) tex->loadBM8(fallback.data(), fallback.size());
                        else tex->load(fallback.data(), fallback.size());
                    }
                }
                tex->keepGlId = false;
                tex->clampToEdge = clamp;
                (void)wasAlpha;
                continue;  // loadRaw applied anisotropy
            }
        }
        glBindTexture(GL_TEXTURE_2D, tex->id);
        if (GLEW_EXT_texture_filter_anisotropic)
            glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, aniso);
    }
    glBindTexture(GL_TEXTURE_2D, (GLuint)previous);
}

void Renderer::clearMissingTextureCache() {
    impl->missingTextures.clear();
    impl->textureFrameCache.clear();
}

bool Renderer::loadTextureFrames(const char* path, std::vector<uint32_t>& frames,
                                 std::vector<float>& durations) {
    frames.clear();
    durations.clear();
    if (!path || !*path) return false;
    if (auto cached = impl->textureFrameCache.find(path); cached != impl->textureFrameCache.end()) {
        frames = cached->second.frames;
        durations = cached->second.durations;
        return cached->second.found;
    }
    const bool found = resolveTextureFrames(path, frames, durations);
    impl->textureFrameCache[path] = {frames, durations, found};
    return found;
}

std::string Renderer::resolvedTextureAssetPath(uint32_t textureId) const {
    if (!impl || !textureId) return {};
    for (const auto& [_, texture] : impl->textures)
        if (texture && texture->id == textureId) return texture->resolvedAssetPath;
    return {};
}

bool Renderer::resolveTextureFrames(const char* path, std::vector<uint32_t>& frames,
                                    std::vector<float>& durations) {

    const std::string requested(path);
    // Datablock and material texture names are relative to textures/, so try
    // that location before the literal path.
    std::vector<std::string> direct;
    if (requested.rfind("textures/", 0) != 0)
        direct.push_back("textures/" + requested);
    direct.push_back(requested);
    static constexpr const char* imageExtensions[] = {".png", ".bm8", ".jpg", ".gif", ".bmp", ".tga", ".dds"};
    // A companion IFL is the authored animation, so it takes precedence over
    // a same-named still image. If it has no usable frames, fall back below.
    std::vector<std::string> iflCandidates;
    const auto lower = [&]() {
        std::string value = requested;
        for (char& c : value) c = (char)std::tolower((unsigned char)c);
        return value;
    }();
    if (lower.ends_with(".ifl")) {
        iflCandidates = direct;
    } else {
        for (const auto& candidate : direct) iflCandidates.push_back(candidate + ".ifl");
        const size_t dot = lower.find_last_of('.');
        const size_t slash = lower.find_last_of('/');
        if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
            for (const auto& candidate : direct)
                iflCandidates.push_back(candidate.substr(0, candidate.find_last_of('.')) + ".ifl");
        }
    }
    auto readIfl = [&](const std::string& iflPath) {
        const std::string content = Engine::instance().fs().readText(iflPath.c_str());
        if (content.empty()) return false;
        const size_t slash = iflPath.find_last_of('/');
        const std::string directory = slash == std::string::npos
            ? std::string{} : iflPath.substr(0, slash + 1);
        for (const auto& source : parseTextureFrameSources(content)) {
            if (frames.size() >= MaxTextureFrames) break;
            const std::string& frameName = source.name;
            const float duration = source.duration;
            std::vector<std::string> frameCandidates;
            if (frameName.find('/') == std::string::npos) frameCandidates.push_back(directory + frameName);
            frameCandidates.push_back(frameName);
            if (frameName.rfind("textures/", 0) != 0) frameCandidates.push_back("textures/" + frameName);
            // A list may name a frame by one extension while the install ships another (the demo's
            // lists say .png over .bm8 files): bitmaps resolve by their stem, as in the engine.
            const size_t exactCandidates = frameCandidates.size();
            for (size_t c = 0; c < exactCandidates; ++c) {
                const std::string base = frameCandidates[c];
                const size_t dot = base.find_last_of('.');
                const size_t slash = base.find_last_of('/');
                if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) continue;
                const std::string stem = base.substr(0, dot);
                for (const char* extension : imageExtensions)
                    if (base.compare(dot, std::string::npos, extension) != 0)
                        frameCandidates.push_back(stem + extension);
            }
            for (const auto& framePath : frameCandidates) {
                Texture* texture = loadTexture(framePath.c_str());
                if (texture && texture->loaded) {
                    frames.push_back(texture->id);
                    durations.push_back(duration);
                    break;
                }
            }
        }
        return !frames.empty();
    };
    bool iflFound = false;
    for (const auto& iflPath : iflCandidates) {
        if (Engine::instance().fs().fileExists(iflPath.c_str())) iflFound = true;
        if (readIfl(iflPath)) return true;
        frames.clear();
        durations.clear();
    }
    for (const auto& candidate : direct) {
        std::vector<std::string> candidates{candidate};
        const size_t dot = candidate.find_last_of('.');
        const size_t slash = candidate.find_last_of('/');
        if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
            for (const char* extension : imageExtensions)
                candidates.push_back(candidate + extension);
        for (const auto& image : candidates) {
            if (Texture* texture = loadTexture(image.c_str()); texture && texture->loaded) {
                frames.push_back(texture->id);
                if (iflFound) {
                    Console::instance().printf(LogLevel::Debug,
                        "Texture animation fallback: '%s' using still image '%s'",
                        path, image.c_str());
                }
                return true;
            }
        }
    }

    Console::instance().printf(LogLevel::Warn,
        "Texture animation asset unavailable: '%s' (no usable IFL frame or image)",
        path);
    return false;
}

Shader* Renderer::loadShader(const char* vertPath, const char* fragPath) {
    auto* s = new Shader;
    if (!s->loadFromFiles(vertPath, fragPath)) {
        delete s;
        return nullptr;
    }
    impl->shaders.push_back(s);
    return s;
}

void Renderer::addShader(Shader* shader) {
    impl->shaders.push_back(shader);
}

void Renderer::addTexture(Texture* tex) {
    static int counter = 0;
    char name[64];
    snprintf(name, sizeof(name), "__tex_%d", counter++);
    impl->textures[name] = tex;
}

void Renderer::renderText(const char* text, float x, float y, const ColorF& color, float scale) {
    if (defaultFont) defaultFont->render(text, x, y, color, scale);
}

void Renderer::onResize(int32_t w, int32_t h) {
    cfg.width = std::max(1, w);
    cfg.height = std::max(1, h);
    glViewport(0, 0, cfg.width, cfg.height);

    MatrixF p;
    const float aspect = cfg.width / (float)cfg.height;
    p.perspective(Math::DEG2RAD(Math::horizontalFovToVertical(cfg.fov, aspect)),
                  aspect, cfg.nearPlane, cfg.farPlane);
    setProjection(p);
}

// Mesh
void MeshData::upload() {
    if (uploaded) return;
    if (!SDL_GL_GetCurrentContext()) return;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glGenBuffers(1, &ebo);

    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, vertices.size() * sizeof(Vertex), vertices.data(), GL_STATIC_DRAW);

    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, indices.size() * sizeof(uint32_t), indices.data(), GL_STATIC_DRAW);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, pos));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, normal));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, uv));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, color));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(4, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, uv2));
    glEnableVertexAttribArray(4);
    glVertexAttribPointer(8, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, leafDetail));
    glEnableVertexAttribArray(8);
    glVertexAttribPointer(9, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, bladeWind));
    glEnableVertexAttribArray(9);
    for (GLuint i = 0; i < 3; ++i) {
        glVertexAttribPointer(5 + i, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex),
                              (void*)(offsetof(Vertex, difRockChart0) + i * sizeof(Point3F)));
        glEnableVertexAttribArray(5 + i);
    }

    uploaded = true;
}

void MeshData::updateGPU() {
    if (!uploaded) { upload(); return; }
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferSubData(GL_ARRAY_BUFFER, 0, vertices.size() * sizeof(Vertex), vertices.data());
    meshDrawStats().uploads++;
}

MeshDrawStats& meshDrawStats() { static MeshDrawStats s; return s; }

void MeshData::render() {
    if (vertices.empty() || indices.empty()) return;
    if (!uploaded) upload();
    glBindVertexArray(vao);
    glDrawElements(GL_TRIANGLES, (GLsizei)indices.size(), GL_UNSIGNED_INT, 0);
    meshDrawStats().draws++;
}

void MeshData::destroy() {
    if (SDL_GL_GetCurrentContext()) {
        if (vao) glDeleteVertexArrays(1, &vao);
        if (vbo) glDeleteBuffers(1, &vbo);
        if (ebo) glDeleteBuffers(1, &ebo);
    }
    vao = vbo = ebo = 0;
    uploaded = false;
}

void MeshData::remapUVs(int32_t matFrame, const std::vector<Point2F>& tverts) {
    if (numTVertsPerFrame <= 0 || vertices.empty()) return;
    if (matFrame < 0) matFrame = 0;
    const int32_t frameCount = (int32_t)tverts.size() / numTVertsPerFrame;
    if (frameCount <= 0) return;
    matFrame = std::min(matFrame, frameCount - 1);
    if (matFrame == appliedUvFrame && tverts.data() == appliedUvSource && tverts.size() == appliedUvCount) return;
    appliedUvFrame = matFrame;
    appliedUvSource = tverts.data();
    appliedUvCount = tverts.size();
    int32_t offset = matFrame * numTVertsPerFrame;
    for (size_t i = 0; i < vertices.size(); i++) {
        int32_t baseIndex = tvertIndices.size() == vertices.size()
            ? tvertIndices[i] : (int32_t)i;
        int32_t ti = baseIndex + offset;
        if (ti >= 0 && ti < (int32_t)tverts.size())
            vertices[i].uv = tverts[ti];
    }
    if (uploaded) updateGPU();
}

void MeshData::setFrame(int32_t frame) {
    if (frameVertices.empty() || vertices.empty() || numFrames < 1) return;
    frame = std::clamp(frame, 0, numFrames - 1);
    const size_t count = vertices.size();
    const size_t offset = (size_t)frame * count;
    if (offset + count > frameVertices.size()) return;
    if (frame == appliedFrame) return;
    appliedFrame = frame;
    for (size_t i = 0; i < count; ++i) vertices[i].pos = frameVertices[offset + i];
    if (offset + count <= frameNormals.size())
        for (size_t i = 0; i < count; ++i) vertices[i].normal = frameNormals[offset + i];
    if (uploaded) updateGPU();
}

// Texture
#ifdef TORCH_HAVE_KTX2
static bool loadBasisTextureKTX2(Texture& output, const uint8_t* data, size_t size,
                                bool retainDecodedPixels) {
    static constexpr uint8_t signature[12] = {
        0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};
    if (!data || size < sizeof(signature) || std::memcmp(data, signature, sizeof(signature)) != 0)
        return false;
    ktxTexture2* source = nullptr;
    if (ktxTexture2_CreateFromMemory(data, size, KTX_TEXTURE_CREATE_LOAD_IMAGE_DATA_BIT, &source) != KTX_SUCCESS ||
        !source) return false;
    auto cleanup = [&] { ktxTexture2_Destroy(source); };
    if (source->numDimensions != 2 || source->baseDepth != 1 || source->numLayers != 1 ||
        source->numFaces != 1 || source->isArray || source->isCubemap || source->baseWidth == 0 ||
        source->baseHeight == 0 || source->baseWidth > 8192 || source->baseHeight > 8192) {
        cleanup();
        return false;
    }
    const bool hasAlpha = ktxTexture2_GetNumComponents(source) == 4;
    if (!ktxTexture2_NeedsTranscoding(source)) {
        cleanup();
        return false;
    }
    const bool useBC3 = !retainDecodedPixels && output.allowCompression &&
        Console::instance().getFloatVariable("$pref::OpenGL::allowCompression", 0.0f) != 0.0f &&
        GLEW_ARB_texture_compression && GLEW_EXT_texture_compression_s3tc;
    const auto target = useBC3 ? KTX_TTF_BC3_RGBA : KTX_TTF_RGBA32;
    if (ktxTexture2_TranscodeBasis(source, target, 0) != KTX_SUCCESS) {
        cleanup();
        return false;
    }

    if (useBC3) {
        const bool reuseTexture = output.id != 0;
        GLuint texture = output.id;
        if (!texture) glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        const auto* imageData = ktxTexture_GetData(ktxTexture(source));
        const auto dataSize = ktxTexture_GetDataSize(ktxTexture(source));
        uint32_t width = source->baseWidth, height = source->baseHeight;
        bool uploadOk = imageData && source->numLevels > 0 && source->numLevels <= 16;
        for (uint32_t level = 0; uploadOk && level < source->numLevels; ++level) {
            ktx_size_t offset = 0;
            if (ktxTexture2_GetImageOffset(source, level, 0, 0, &offset) != KTX_SUCCESS) {
                uploadOk = false;
                break;
            }
            const ktx_size_t imageSize = ktxTexture_GetImageSize(ktxTexture(source), level);
            if (offset > dataSize || imageSize > dataSize - offset || imageSize > (ktx_size_t)INT_MAX) {
                uploadOk = false;
                break;
            }
            glCompressedTexImage2D(GL_TEXTURE_2D, (GLint)level, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT,
                (GLsizei)width, (GLsizei)height, 0, (GLsizei)imageSize, imageData + offset);
            if (glGetError() != GL_NO_ERROR) uploadOk = false;
            width = std::max(1u, width / 2);
            height = std::max(1u, height / 2);
        }
        if (!uploadOk) {
            if (texture && !reuseTexture) glDeleteTextures(1, &texture);
            cleanup();
            return false;
        }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                        source->numLevels > 1 ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, (GLint)source->numLevels - 1);
        const GLint wrap = output.clampToEdge ? GL_CLAMP_TO_EDGE : GL_REPEAT;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
        if (GLEW_EXT_texture_filter_anisotropic)
            glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, Renderer::textureAnisotropy());
        output.id = texture;
        output.width = (int32_t)source->baseWidth;
        output.height = (int32_t)source->baseHeight;
        output.format = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
        output.loaded = true;
        output.hasAlpha = hasAlpha;
        cleanup();
        return true;
    }

    ktx_size_t offset = 0;
    const auto* imageData = ktxTexture_GetData(ktxTexture(source));
    const ktx_size_t imageSize = ktxTexture_GetImageSize(ktxTexture(source), 0);
    const size_t requiredSize = (size_t)source->baseWidth * source->baseHeight * 4;
    if (!imageData || ktxTexture2_GetImageOffset(source, 0, 0, 0, &offset) != KTX_SUCCESS ||
        offset > ktxTexture_GetDataSize(ktxTexture(source)) ||
        requiredSize > ktxTexture_GetDataSize(ktxTexture(source)) - offset || imageSize < requiredSize) {
        cleanup();
        return false;
    }
    output.loadRaw(imageData + offset, (int32_t)source->baseWidth, (int32_t)source->baseHeight, 4);
    if (output.loaded) {
        if (retainDecodedPixels)
            output.decodedRgba.assign(imageData + offset, imageData + offset + requiredSize);
        uint64_t zero = 0, nearZero = 0;
        const size_t pixels = (size_t)source->baseWidth * source->baseHeight;
        for (size_t i = 0; i < pixels; ++i) {
            const uint8_t alpha = imageData[offset + i * 4 + 3];
            if (!alpha) ++zero;
            else if (alpha <= 10) ++nearZero;
        }
        output.alphaZeroRatio = pixels ? (float)((double)zero / pixels) : 0.0f;
        output.nearZeroAlphaRatio = pixels ? (float)((double)nearZero / pixels) : 0.0f;
        output.hasAlpha = output.alphaZeroRatio > 0.6f;
    }
    cleanup();
    return output.loaded;
}
#endif

void Texture::load(const uint8_t* data, size_t size, bool retainDecodedPixels) {
    destroy();
#ifdef TORCH_DEDICATED
    return;
#endif
#ifdef TORCH_HAVE_KTX2
    if (loadBasisTextureKTX2(*this, data, size, retainDecodedPixels)) return;
#endif
    int w, h, channels;
    unsigned char* pixels = nullptr;
#ifdef TORCH_HAVE_WEBP
    // stb_image does not decode WebP. The optional libwebp dependency keeps
    // builds portable while allowing generated .webp companions when present.
    if (data && size >= 12 && !memcmp(data, "RIFF", 4) && !memcmp(data + 8, "WEBP", 4)) {
        if (WebPGetInfo(data, size, &w, &h)) pixels = WebPDecodeRGBA(data, size, &w, &h);
    } else
#endif
    pixels = stbi_load_from_memory(data, (int)size, &w, &h, &channels, 4);
    if (!pixels) {
        // Try BM8 format (Tribes 2 proprietary)
        std::vector<uint8_t> bm8Pixels;
        int32_t bm8Width = 0, bm8Height = 0;
        if (decodeBM8(data, size, bm8Pixels, bm8Width, bm8Height)) {
            loadRaw(bm8Pixels.data(), bm8Width, bm8Height, 4);
            if (loaded && retainDecodedPixels) decodedRgba = std::move(bm8Pixels);
            return;
        }
        Console::instance().printf(LogLevel::Error,
            "Texture decode failed; original asset required");
        return;
    }
    // T2 PNG skins key transparency by COLOR (magenta #FF00FF / pure blue
    // #0000FF), not via the alpha channel. When the corner pixel is a key
    // color, zero every matching pixel so shell art composites correctly.
    if (w > 0 && h > 0) {
        auto isKey = [](const unsigned char* p) {
            return (p[0] == 255 && p[1] == 0 && p[2] == 255) ||
                   (p[0] == 0 && p[1] == 0 && p[2] == 255);
        };
        if (isKey(pixels)) {
            size_t n = (size_t)w * h;
            for (size_t i = 0; i < n; i++)
                if (isKey(pixels + i * 4)) pixels[i * 4 + 3] = 0;
        }
    }
    loadRaw(pixels, w, h, 4);
    if (loaded) {
        if (retainDecodedPixels)
            decodedRgba.assign(pixels, pixels + (size_t)w * h * 4);
        int64_t total = 0, zeroAlpha = 0, nearZeroAlpha = 0;
        for (size_t i = 0; i < (size_t)(w * h * 4); i += 4) {
            total++;
            uint8_t a = pixels[i + 3];
            if (a == 0) zeroAlpha++;
            else if (a <= 10) nearZeroAlpha++;
        }
        alphaZeroRatio = total > 0 ? (float)((double)zeroAlpha / (double)total) : 0.0f;
        nearZeroAlphaRatio = total > 0 ? (float)((double)nearZeroAlpha / (double)total) : 0.0f;
        hasAlpha = alphaZeroRatio > 0.6f;
    }
#ifdef TORCH_HAVE_WEBP
    if (data && size >= 12 && !memcmp(data, "RIFF", 4) && !memcmp(data + 8, "WEBP", 4))
        WebPFree(pixels);
    else
#endif
    stbi_image_free(pixels);
}

bool Texture::decodeBM8(const uint8_t* data, size_t size,
                         std::vector<uint8_t>& outPixels,
                         int32_t& outW, int32_t& outH) {
    // T2 BM8 format (from bitmapBm8.cc):
    //   U32 byteSize        - total pixel data size (all mip levels)
    //   U32 width
    //   U32 height
    //   U32 bytesPerPixel   - 1 for palettized
    //   U32 numMipLevels
    //   U32 mipLevelOffsets[numMipLevels]
    //   GPalette: U32 version + U32 type + ColorI[256] (1024 bytes RGBA)
    //   U8 pixelData[byteSize]
    if (!data || size < 20) return false;
    uint32_t byteSize, w, h, bytesPerPixel, numMipLevels;
    memcpy(&byteSize, data + 0, 4);
    memcpy(&w, data + 4, 4);
    memcpy(&h, data + 8, 4);
    memcpy(&bytesPerPixel, data + 12, 4);
    memcpy(&numMipLevels, data + 16, 4);
    if (w == 0 || h == 0 || w > 4096 || h > 4096) return false;
    if (bytesPerPixel != 1) return false; // only palettized supported

    if ((size_t)numMipLevels > (size - 20) / 4) return false;
    const size_t mipDataStart = 20u + (size_t)numMipLevels * 4u;
    if (mipDataStart > size || size - mipDataStart < 1032) return false;

    // Skip GPalette version (U32) and type (U32)
    const size_t paletteStart = mipDataStart + 8;
    if (paletteStart > size || size - paletteStart < 1024) return false;

    const size_t pixelOffset = paletteStart + 1024;
    if (pixelOffset > size || (size_t)byteSize > size - pixelOffset) return false;

    uint8_t palette[1024];
    memcpy(palette, data + paletteStart, 1024);

    // Read palette type: RGB(0) or RGBA(1)
    // T2 uploads RGB palettes as GL_RGB (no alpha) — all pixels are opaque
    uint32_t palType = 0;
    memcpy(&palType, data + mipDataStart + 4, 4);
    bool isRGB = (palType == 0);

    // For RGB palettes, alpha channel is unused — force all to 255 (opaque)
    if (isRGB) {
        for (int i = 0; i < 256; i++)
            palette[i * 4 + 3] = 255;
    }

    size_t pixelCount = (size_t)w * (size_t)h;
    if (pixelCount > byteSize) pixelCount = byteSize;

    outPixels.resize(pixelCount * 4);
    for (size_t i = 0; i < pixelCount; i++) {
        uint8_t idx = data[pixelOffset + i];
        outPixels[i * 4 + 0] = palette[idx * 4 + 0];
        outPixels[i * 4 + 1] = palette[idx * 4 + 1];
        outPixels[i * 4 + 2] = palette[idx * 4 + 2];
        outPixels[i * 4 + 3] = palette[idx * 4 + 3];
    }
    outW = (int32_t)w;
    outH = (int32_t)h;
    return true;
}

bool Texture::loadBM8(const uint8_t* data, size_t size) {
    destroy();
    std::vector<uint8_t> rgba;
    int32_t w, h;
    if (!decodeBM8(data, size, rgba, w, h)) return false;
    loadRaw(rgba.data(), w, h, 4);
    if (loaded) {
        int64_t total = 0, zeroAlpha = 0, nearZeroAlpha = 0;
        for (size_t i = 0; i < rgba.size(); i += 4) {
            total++;
            uint8_t a = rgba[i + 3];
            if (a == 0) zeroAlpha++;
            else if (a <= 10) nearZeroAlpha++;
        }
        alphaZeroRatio = total > 0 ? (float)((double)zeroAlpha / (double)total) : 0.0f;
        nearZeroAlphaRatio = total > 0 ? (float)((double)nearZeroAlpha / (double)total) : 0.0f;
        hasAlpha = alphaZeroRatio > 0.6f;
    }
    return loaded;
}

void Texture::loadRaw(const uint8_t* pixels, int32_t w, int32_t h, int32_t channels) {
    if (!SDL_GL_GetCurrentContext()) {
        width = w;
        height = h;
        loaded = false;
        return;
    }
    if (!id) glGenTextures(1, &id);
    glBindTexture(GL_TEXTURE_2D, id);
    GLenum fmt = (channels == 4) ? GL_RGBA : GL_RGB;
    GLint internalFormat = (GLint)fmt;
    if (allowCompression && w >= 64 && h >= 64 && (w % 4) == 0 && (h % 4) == 0 &&
        Console::instance().getFloatVariable("$pref::OpenGL::allowCompression", 0.0f) != 0.0f &&
        GLEW_ARB_texture_compression && GLEW_EXT_texture_compression_s3tc) {
        // DXT1 for opaque images, DXT5 when any pixel has alpha.
        bool opaque = channels != 4;
        if (!opaque) {
            opaque = true;
            for (size_t i = 3, n = (size_t)w * h * 4; i < n; i += 4)
                if (pixels[i] != 255) { opaque = false; break; }
        }
        internalFormat = opaque ? GL_COMPRESSED_RGB_S3TC_DXT1_EXT : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
        const bool nicest = std::strcmp(Console::instance().getStringVariable("$pref::OpenGL::compressionHint", ""), "GL_NICEST") == 0;
        glHint(GL_TEXTURE_COMPRESSION_HINT_ARB, nicest ? GL_NICEST : GL_FASTEST);
    }
    glTexImage2D(GL_TEXTURE_2D, 0, internalFormat, w, h, 0, fmt, GL_UNSIGNED_BYTE, pixels);
    if (GLEW_EXT_texture_filter_anisotropic)
        glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, Renderer::textureAnisotropy());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    const GLint wrap = clampToEdge ? GL_CLAMP_TO_EDGE : GL_REPEAT;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
    glGenerateMipmap(GL_TEXTURE_2D);
    width = w; height = h;
    loaded = true;
}

bool Texture::buildCloudShapeMap(Texture& output) const {
    constexpr int size = 64;
    if (width <= 0 || height <= 0 || decodedRgba.size() != (size_t)width * height * 4) return false;
    const size_t count = size_t(size) * size;
    std::vector<float> alpha(count), pigment(count), scratch(count);
    auto sample = [&](float x, float y, int channel) {
        const float sx = std::clamp((x + 0.5f) * width / size - 0.5f, 0.0f, (float)width - 1.0f);
        const float sy = std::clamp((y + 0.5f) * height / size - 0.5f, 0.0f, (float)height - 1.0f);
        const int x0 = (int)std::floor(sx), y0 = (int)std::floor(sy);
        const int x1 = std::min(x0 + 1, width - 1), y1 = std::min(y0 + 1, height - 1);
        const float tx = sx - x0, ty = sy - y0;
        auto at = [&](int px, int py) { return decodedRgba[((size_t)py * width + px) * 4 + channel] / 255.0f; };
        return (at(x0,y0) * (1.0f-tx) + at(x1,y0) * tx) * (1.0f-ty) +
               (at(x0,y1) * (1.0f-tx) + at(x1,y1) * tx) * ty;
    };
    for (int y = 0; y < size; ++y) for (int x = 0; x < size; ++x) {
        const size_t i = (size_t)y * size + x;
        alpha[i] = sample((float)x, (float)y, 3);
        const float luminance = 0.2126f * sample((float)x,(float)y,0) +
                                0.7152f * sample((float)x,(float)y,1) +
                                0.0722f * sample((float)x,(float)y,2);
        pigment[i] = alpha[i] * luminance;
    }
    auto blurRows = [&](const std::vector<float>& source, std::vector<float>& target, int step) {
        for (int x = 0; x < size; ++x) {
            const int l2 = (x - 2*step + size) % size, l1 = (x - step + size) % size;
            const int r1 = (x + step) % size, r2 = (x + 2*step) % size;
            for (int y = 0; y < size; ++y) {
                const size_t row = (size_t)y * size;
                target[(size_t)x * size + y] =
                    (source[row+l2] + 4.0f*source[row+l1] + 6.0f*source[row+x] +
                     4.0f*source[row+r1] + source[row+r2]) / 16.0f;
            }
        }
    };
    auto blur = [&](std::vector<float>& field, int step) {
        blurRows(field, scratch, step);
        blurRows(scratch, field, step);
    };
    blur(alpha, 1);
    std::vector<float> bank = alpha;
    blur(bank, 2); blur(bank, 4);
    blur(pigment, 1);
    std::vector<float> broadPigment = pigment;
    blur(broadPigment, 2); blur(broadPigment, 4);
    for (size_t i = 0; i < count; ++i) {
        const float background = broadPigment[i] / std::max(bank[i], 0.01f);
        pigment[i] = (pigment[i] - background * alpha[i]) / (0.12f + background);
    }
    std::vector<uint8_t> pixels(count * 4);
    auto slope = [&](size_t left, size_t right, size_t farLeft, size_t farRight) {
        return 2.7f * (pigment[left] - pigment[right]) + 2.2f * (alpha[left] - alpha[right]) +
               4.0f * (bank[farLeft] - bank[farRight]);
    };
    auto byte = [](float value) { return (uint8_t)std::clamp((int)std::lround(value), 0, 255); };
    for (int y = 0; y < size; ++y) {
        const int up = (y + size - 1) % size, down = (y + 1) % size;
        const int farUp = (y + size - 2) % size, farDown = (y + 2) % size;
        for (int x = 0; x < size; ++x) {
            const int left = (x + size - 1) % size, right = (x + 1) % size;
            const int farLeft = (x + size - 2) % size, farRight = (x + 2) % size;
            const float sx = slope(y*size+left,y*size+right,y*size+farLeft,y*size+farRight);
            const float sy = slope(up*size+x,down*size+x,farUp*size+x,farDown*size+x);
            const float scale = 127.0f / std::sqrt(1.0f + sx*sx + sy*sy);
            const size_t i = ((size_t)y * size + x) * 4;
            pixels[i] = byte(128.0f + sx*scale);
            pixels[i+1] = byte(128.0f + sy*scale);
            pixels[i+2] = byte(255.0f * bank[(size_t)y*size+x]);
            pixels[i+3] = byte(255.0f * alpha[(size_t)y*size+x]);
        }
    }
    output.loadRaw(pixels.data(), size, size, 4);
    if (!output.loaded) return false;
    GLint previous = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
    glBindTexture(GL_TEXTURE_2D, output.id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glBindTexture(GL_TEXTURE_2D, (GLuint)previous);
    return true;
}

void Texture::bind(int32_t unit) {
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, id);
}

void Texture::setClampToEdge(bool clamp) {
    clampToEdge = clamp;
    if (!id || !SDL_GL_GetCurrentContext()) return;
    GLint previous = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
    glBindTexture(GL_TEXTURE_2D, id);
    const GLint wrap = clamp ? GL_CLAMP_TO_EDGE : GL_REPEAT;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
    glBindTexture(GL_TEXTURE_2D, (GLuint)previous);
}

void Texture::destroy() {
    if (!keepGlId) {
        if (id && SDL_GL_GetCurrentContext()) glDeleteTextures(1, &id);
        id = 0;
    }
    width = height = format = 0;
    loaded = false;
    hasAlpha = false;
    alphaZeroRatio = 0.0f;
    nearZeroAlphaRatio = 0.0f;
    decodedRgba.clear();
    resolvedAssetPath.clear();
}

// Shader
bool Shader::load(const char* vertSrc, const char* fragSrc) {
    if (id) destroy();
    auto compile = [](GLenum type, const char* src) -> uint32_t {
        uint32_t shader = glCreateShader(type);
        glShaderSource(shader, 1, &src, nullptr);
        glCompileShader(shader);
        GLint success;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
        if (!success) {
            char log[1024];
            glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
            Console::instance().printf(LogLevel::Error, "Shader compile error: %s", log);
            glDeleteShader(shader);
            return 0;
        }
        return shader;
    };

    uint32_t vs = compile(GL_VERTEX_SHADER, vertSrc);
    uint32_t fs = compile(GL_FRAGMENT_SHADER, fragSrc);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return false;
    }

    id = glCreateProgram();
    glAttachShader(id, vs);
    glAttachShader(id, fs);
    glLinkProgram(id);
    uniformCache.clear();
    uniformByPointer.clear();
    uniformValues.clear();

    GLint success;
    glGetProgramiv(id, GL_LINK_STATUS, &success);
    if (!success) {
        char log[1024];
        glGetProgramInfoLog(id, sizeof(log), nullptr, log);
        Console::instance().printf(LogLevel::Error, "Shader link error: %s", log);
        glDeleteShader(vs);
        glDeleteShader(fs);
        glDeleteProgram(id);
        id = 0;
        return false;
    }

    glDeleteShader(vs);
    glDeleteShader(fs);
    loaded = true;
    return true;
}

bool Shader::loadFromFiles(const char* vertPath, const char* fragPath) {
    auto readFile = [](const char* path) -> std::string {
        return Engine::instance().fs().readText(path);
    };
    auto vert = readFile(vertPath);
    auto frag = readFile(fragPath);
    if (vert.empty() || frag.empty()) return false;
    return load(vert.c_str(), frag.c_str());
}

void Shader::bind() { if (id) glUseProgram(id); }

GLint Shader::getUniformLoc(const char* name) {
    auto byPointer = uniformByPointer.find(name);
    if (byPointer != uniformByPointer.end() && std::strcmp(byPointer->second.first.c_str(), name) == 0)
        return byPointer->second.second;
    GLint loc;
    auto it = uniformCache.find(std::string_view(name));
    if (it != uniformCache.end()) {
        loc = it->second;
    } else {
        loc = glGetUniformLocation(id, name);
        uniformCache.emplace(name, loc);
    }
    uniformByPointer[name] = {name, loc};
    return loc;
}

bool Shader::uniformUnchanged(int loc, int kind, float a, float b, float c, float d) {
    auto it = uniformValues.find(loc);
    if (it != uniformValues.end()) {
        UniformValue& old = it->second;
        if (old.kind == kind && old.v[0] == a && old.v[1] == b && old.v[2] == c && old.v[3] == d) { meshDrawStats().uniformSkips++; return true; }
        old = {kind, {a, b, c, d}};
        meshDrawStats().uniformSends++;
        return false;
    }
    uniformValues.emplace(loc, UniformValue{kind, {a, b, c, d}});
    return false;
}

void Shader::setUniform(const char* name, float v) {
    const GLint loc = getUniformLoc(name);
    if (loc < 0 || uniformUnchanged(loc, 1, v)) return;
    glUniform1f(loc, v);
}

void Shader::setUniform(const char* name, const Point3F& v) {
    const GLint loc = getUniformLoc(name);
    if (loc < 0 || uniformUnchanged(loc, 3, v.x, v.y, v.z)) return;
    glUniform3f(loc, v.x, v.y, v.z);
}

void Shader::setUniform(const char* name, const Point2F& v) {
    const GLint loc = getUniformLoc(name);
    if (loc < 0 || uniformUnchanged(loc, 2, v.x, v.y)) return;
    glUniform2f(loc, v.x, v.y);
}

void Shader::setUniform(const char* name, const MatrixF& m) {
    const GLint loc = getUniformLoc(name);
    if (loc < 0) return;
    uniformValues.erase(loc);
    glUniformMatrix4fv(loc, 1, GL_TRUE, m.data());
}

void Shader::setUniform(const char* name, int32_t v) {
    const GLint loc = getUniformLoc(name);
    if (loc < 0 || uniformUnchanged(loc, 5, (float)v)) return;
    glUniform1i(loc, v);
}

void Shader::setUniform(const char* name, const ColorF& v) {
    const GLint loc = getUniformLoc(name);
    if (loc < 0 || uniformUnchanged(loc, 4, v.r, v.g, v.b, v.a)) return;
    glUniform4f(loc, v.r, v.g, v.b, v.a);
}

Shader::~Shader() { destroy(); }
void Shader::destroy() {
    if (id && SDL_GL_GetCurrentContext()) glDeleteProgram(id);
    id = 0;
    loaded = false;
    uniformCache.clear();
    uniformByPointer.clear();
    uniformValues.clear();
}

// Retail's .gft names are case-inconsistent ("univers condensed_16.gft" beside
// "Univers Condensed_14.gft") and Windows never cared, so font lookup is
// case-insensitive.
static std::string fontKey(const std::string& name, int size) {
    std::string key = name;
    for (char& c : key) c = (char)tolower((unsigned char)c);
    return key + "_" + std::to_string(size);
}

Font* Renderer::getFont(const char* name, int size) {
    if (!name) return defaultFont;
    std::string key = fontKey(name, size);
    auto it = fontCache.find(key);
    if (it != fontCache.end()) return it->second;
    Font* closest = nullptr;
    int closestDistance = INT_MAX;
    for (const auto& [cachedKey, font] : fontCache) {
        if (!font || !font->loaded || strcasecmp(font->fontName.c_str(), name) != 0) continue;
        const int distance = std::abs(font->fontSize - size);
        if (distance < closestDistance ||
            (distance == closestDistance && closest && font->fontSize < closest->fontSize)) {
            closest = font;
            closestDistance = distance;
        }
    }
    if (closest) return closest;
    return defaultFont;
}

void Renderer::addFont(Font* font) {
    if (!font || !font->loaded) return;
    fontCache[fontKey(font->fontName, font->fontSize)] = font;
}

void Renderer::setFontScale(float scale) {
    for (auto& [key, ft] : fontCache) {
        if (ft) ft->defaultScale = scale;
    }
    if (defaultFont) defaultFont->defaultScale = scale;
}

void Renderer::flushQueuedScreenshots() {
    // With the developer panel up the frame is only complete once the panel
    // is drawn around it; Platform::swapBuffers flushes then.
    if (g_sceneFramebuffer) return;
    for (const std::string& path : pendingScreenshots) {
        if (screenshot(path.c_str())) {
            Console::instance().printf(LogLevel::Info, "Screenshot saved: %s", path.c_str());
            if (onScreenshotSaved) onScreenshotSaved(path);
        } else
            Console::instance().printf(LogLevel::Error, "Screenshot failed: %s", path.c_str());
    }
    pendingScreenshots.clear();
}

bool Renderer::screenshot(const char* path) {
    return screenshot(path, nullptr);
}

bool Renderer::screenshot(const char* path, const char* metaData) {
    int w = cfg.width, h = cfg.height;
    // The whole window, unless the frame is in the developer panel's scene target.
    if (impl->window && !g_sceneFramebuffer) SDL_GetWindowSizeInPixels(impl->window, &w, &h);
    w = std::max(1, w);
    h = std::max(1, h);
    std::vector<uint8_t> pixels(w * h * 3);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
    stbi_flip_vertically_on_write(1);

    auto writePng = [path](const void* data, size_t length) {
        FILE* file = fopen(path, "wb");
        if (!file) return false;
        const bool written = fwrite(data, 1, length, file) == length;
        const bool closed = fclose(file) == 0;
        return written && closed;
    };

    // Write PNG to memory, inject tEXt chunk before IEND, write to file
    int len = 0;
    stbi_uc* pngData = stbi_write_png_to_mem(pixels.data(), w * 3, w, h, 3, &len);
    unsigned char* pngBytes = (unsigned char*)pngData;
    if (!pngData) return false;
    if (!metaData || strlen(metaData) == 0) {
        const bool ok = writePng(pngData, (size_t)len);
        stbi_image_free(pngData);
        return ok;
    }

    // Build tEXt chunk: keyword\0value
    std::string chunkData = "TorchMapper";
    chunkData.push_back('\0');
    chunkData += metaData;

    uint32_t dataLen = (uint32_t)chunkData.size();
    std::vector<uint8_t> out;
    // Walk PNG chunks to find IEND
    const unsigned char* iend = nullptr;
    size_t pos = 8; // skip 8-byte PNG signature
    while (pos + 8 <= (size_t)len) {
        uint32_t clen = (pngBytes[pos] << 24) | (pngBytes[pos+1] << 16) | (pngBytes[pos+2] << 8) | pngBytes[pos+3];
        if (memcmp(pngBytes + pos + 4, "IEND", 4) == 0) {
            iend = pngBytes + pos;
            break;
        }
        pos += 12 + clen; // 4(len) + 4(type) + data + 4(crc)
    }
    if (!iend) {
        // Fallback: just write normally
        bool ok = writePng(pngData, (size_t)len);
        stbi_image_free(pngData);
        return ok;
    }

    // Copy data before IEND
    size_t beforeLen = iend - pngBytes;
    out.assign(pngBytes, pngBytes + beforeLen);

    // Insert tEXt chunk
    uint8_t lenBytes[4] = {
        (uint8_t)(dataLen >> 24), (uint8_t)(dataLen >> 16),
        (uint8_t)(dataLen >> 8), (uint8_t)dataLen
    };
    out.insert(out.end(), lenBytes, lenBytes + 4);
    const char tEXt[] = "tEXt";
    out.insert(out.end(), reinterpret_cast<const uint8_t*>(tEXt), reinterpret_cast<const uint8_t*>(tEXt) + 4);
    out.insert(out.end(), chunkData.begin(), chunkData.end());
    uint32_t crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, reinterpret_cast<const uint8_t*>(tEXt), 4);
    crc = crc32(crc, reinterpret_cast<const uint8_t*>(chunkData.data()), dataLen);
    uint8_t crcBytes[4] = {
        (uint8_t)(crc >> 24), (uint8_t)(crc >> 16),
        (uint8_t)(crc >> 8), (uint8_t)crc
    };
    out.insert(out.end(), crcBytes, crcBytes + 4);

    // Copy IEND and rest
    out.insert(out.end(), (uint8_t*)iend, (uint8_t*)(pngBytes + len));

    const bool ok = writePng(out.data(), out.size());
    stbi_image_free(pngData);
    return ok;
}
