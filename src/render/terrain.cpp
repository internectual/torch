#include "render/terrain_clip.h"
#include "render/renderer.h"
#include "render/shader.h"
#include "render/dts_loader.h"
#include "render/glb_loader.h"
#include "render/dts_animation.h"
#include "render/dif_loader.h"
#include "render/dif_lighting_instance.h"
#include "render/material_parity.h"
#include "render/fog_math.h"
#include "render/modern_lighting.h"
#include "render/modern_surfaces.h"
#include "render/planar_water.h"
#include "render/local_reflection.h"
#include "sim/engine_crc.h"
#include "render/dts_detail.h"
#include "game/animation_parity.h"
#include "core/engine.h"
#include "script/script_engine.h"
#include "script/torquescript.h"
#include "fs/path_policy.h"
#include "won/won_json.h"
#include "stb_image.h"
#include <GL/glew.h>
#include <SDL3/SDL.h>
#include <cstring>
#include <cctype>
#include <vector>
#include <algorithm>
#include <cmath>
#include <climits>
#include <fstream>
#include <algorithm>
#include <limits>

static constexpr int kMaxFontTextureDimension = 4096;

struct TerrainRenderFields {
    std::string paint;
    float grassHeight = -1.0f;
    int detailKind = -1;
    int snowKind = 0;
};

static TerrainRenderFields terrainProfileFields(FileSystem& fs, const std::string& sourcePath) {
    std::string text;
    if (sourcePath.empty() || !Renderer::readTextureRenderProfile(fs, sourcePath, text))
        return {};
    try {
        const auto json = won::Json::parse(text);
        const auto* version = json.find("version");
        if (!json.isObject() || !version || version->type() != won::Json::Type::Number ||
            version->asInt() != 1) return {};
        std::string paint;
        int detailKind = -1;
        int snowKind = 0;
        if (const auto* snow = json.find("terrainSnow"); snow && snow->isString()) {
            if (snow->asString() == "full") snowKind = 1;
            else if (snow->asString() == "patches") snowKind = 2;
            else if (snow->asString() == "frost") snowKind = 3;
        }
        if (const auto* value = json.find("terrainPaint"); value && value->isString())
            paint = value->asString();
        // Biome detail selection is independent of the terrain paint profile.
        // A material can retain its own foliage/paint while using the MapGenius
        // detail atlas for higher-frequency color and depth.
        if (const auto* detail = json.find("terrainDetail"); detail && detail->isString()) {
            if (detail->asString() == "lush") detailKind = 0;
            else if (detail->asString() == "desert") detailKind = 1;
        }
        // When no explicit groundcover paint is supplied, use the closest
        // Torch foliage material implied by the biome declaration.
        if (paint.empty() && detailKind == 0) paint = "mixedGrass";
        else if (paint.empty() && detailKind == 1) paint = "dryGrass";
        if (paint.empty()) {
            if (const auto* family = json.find("rockFamily"); family && family->isString()) {
                if (family->asString() == "badlands") paint = "lightRock";
                else if (family->asString() == "lush") paint = "mossyRock";
            }
        }
        float grassHeight = -1.0f;
        if (const auto* value = json.find("grassHeight"); value && value->type() == won::Json::Type::Number) {
            const float height = (float)value->asNumber();
            if (std::isfinite(height) && height >= 0.0f && height <= 1.0f) grassHeight = height;
        }
        return {std::move(paint), grassHeight, detailKind, snowKind};
    } catch (...) {
        return {};
    }
}

static bool profileBlendsInteriorRock(const std::string& path) {
    std::string text;
    if (!Renderer::readTextureRenderProfile(Engine::instance().fs(), path, text)) return false;
    try {
        const auto profile = won::Json::parse(text);
        const auto* rock = profile.find("interiorRock");
        return profile.isObject() && rock && rock->isString() && rock->asString() == "blended";
    } catch (...) { return false; }
}

static bool profileEnablesInteriorRock(const std::string& path) {
    std::string text;
    if (!Renderer::readTextureRenderProfile(Engine::instance().fs(), path, text)) return false;
    try {
        const auto profile = won::Json::parse(text);
        const auto* rock = profile.find("interiorRock");
        return profile.isObject() && rock && rock->isString() &&
               (rock->asString() == "standard" || rock->asString() == "blended");
    } catch (...) { return false; }
}

static bool torchRockEdgesEnabled() {
    auto* script = Engine::instance().script().ts();
    if (!script) return true;
    const auto value = script->getGlobal("$pref::Torch::RockEdgeBlending");
    return value.toString().empty() || value.toBool();
}

static bool torchModernLightingEnabled() {
    auto* script = Engine::instance().script().ts();
    return script && script->getGlobal("$pref::Torch::ModernLighting").toBool();
}

static void bindDIFProbes(const DTSShape& shape, Shader* shader) {
    if (!shader) return;
    auto* script = Engine::instance().script().ts();
    const int view = shape.isInterior && script
        ? std::clamp((int)script->getGlobal("$pref::Torch::DIFMapView").toFloat(), 0, 5) : 0;
    shader->setUniform("uDIFMapView", (int32_t)view);
    shader->setUniform("uHasOriginalDIFMap", (int32_t)0);
    const auto& probes = shape.interiorLighting.probes;
    const bool enabled = shape.isInterior && shape.modernInteriorDraw && probes.visibility && probes.directions[0][0];
    shader->setUniform("uDIFProbes", (int32_t)enabled);
    if (!enabled) return;
    const auto preference = script ? script->getGlobal("$pref::Torch::UseEmissiveTextureList") : VMValue();
    const int mode = !preference.toString().empty() && !preference.toBool() && probes.directions[1][0] ? 1 : 0;
    const int alarm = shape.interiorLightingInstance && shape.interiorLightingInstance->alarm() &&
                      probes.directions[mode][1] ? 1 : 0;
    GLint active = GL_TEXTURE0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glActiveTexture(GL_TEXTURE13);
    glBindTexture(GL_TEXTURE_2D_ARRAY, probes.directions[mode][alarm]);
    glActiveTexture(GL_TEXTURE15);
    glBindTexture(GL_TEXTURE_2D, probes.visibility);
    glActiveTexture((GLenum)active);
    shader->setUniform("uDIFProbeOrigin", Point3F{probes.origin[0], probes.origin[1], probes.origin[2]});
    shader->setUniform("uDIFProbeStep", probes.step);
}

static void bindOriginalDIFMap(const DTSShape& shape, const MeshData& mesh, Shader* shader) {
    if (!shader || !shape.isInterior) return;
    auto* script = Engine::instance().script().ts();
    if (!script || (int)script->getGlobal("$pref::Torch::DIFMapView").toFloat() != 1) return;
    const bool alarm = shape.interiorLightingInstance && shape.interiorLightingInstance->alarm();
    const int index = alarm ? mesh.originalDIFAlarmLightmap : mesh.originalDIFLightmap;
    uint32_t id = 0;
    if (index >= 0 && index < (int)shape.lightmaps.size() && shape.lightmaps[index].loaded) {
        id = shape.lightmaps[index].id;
        if (shape.interiorLightingInstance)
            if (uint32_t animated = shape.interiorLightingInstance->animatedLightmap(index)) id = animated;
    }
    shader->setUniform("uHasOriginalDIFMap", (int32_t)(id != 0));
    if (id) {
        glActiveTexture(GL_TEXTURE14);
        glBindTexture(GL_TEXTURE_2D, id);
    }
}

static float torchRockEdgeAngle() {
    auto* script = Engine::instance().script().ts();
    if (!script) return 150.0f;
    const auto value = script->getGlobal("$pref::Torch::RockEdgeAngle");
    if (value.toString().empty()) return 150.0f;
    const float angle = value.toFloat();
    return std::isfinite(angle) ? std::clamp(angle, 1.0f, 179.0f) : 150.0f;
}

static float torchRockEdgeWidthScale() {
    auto* script = Engine::instance().script().ts();
    if (!script) return 1.0f;
    const auto value = script->getGlobal("$pref::Torch::RockEdgeWidthCm");
    if (value.toString().empty()) return 1.0f;
    const float width = value.toFloat();
    return std::isfinite(width) ? std::clamp(width, 1.0f, 50.0f) / 50.0f : 1.0f;
}

static void smoothDIFRockNormals(std::vector<MeshData>& meshes,
                                 const std::vector<std::string>& materials,
                                 float angleDegrees, bool enabled) {
    using Position = std::array<int32_t, 3>;
    std::map<Position, std::vector<Point3F>> adjacent;
    auto isRock = [&](int32_t materialIndex) {
        if (materialIndex < 0 || (size_t)materialIndex >= materials.size()) return false;
        std::string name = materials[(size_t)materialIndex];
        for (char& c : name) c = (char)std::tolower((unsigned char)c);
        return name.find("rock") != std::string::npos || name.find("brock") != std::string::npos ||
               name.find("drock") != std::string::npos || name.find("prock") != std::string::npos;
    };
    auto keyFor = [](Point3F p) {
        constexpr float scale = 1024.0f;
        return Position{(int32_t)std::lround(p.x * scale), (int32_t)std::lround(p.y * scale),
                        (int32_t)std::lround(p.z * scale)};
    };
    for (auto& mesh : meshes) {
        if (mesh.originalNormals.size() != mesh.vertices.size()) {
            mesh.originalNormals.clear();
            mesh.originalNormals.reserve(mesh.vertices.size());
            for (const auto& vertex : mesh.vertices) mesh.originalNormals.push_back(vertex.normal);
        }
        if (!isRock(mesh.materialIndex)) continue;
        for (size_t i = 0; i < mesh.vertices.size(); ++i)
            adjacent[keyFor(mesh.vertices[i].pos)].push_back(mesh.originalNormals[i]);
    }
    for (auto& mesh : meshes) {
        if (!isRock(mesh.materialIndex)) continue;
        for (size_t i = 0; i < mesh.vertices.size(); ++i) {
            mesh.vertices[i].normal = mesh.originalNormals[i];
        }
    }
    if (enabled && !adjacent.empty()) {
        const float cosineLimit = std::cos(angleDegrees * 3.14159265358979323846f / 180.0f);
        for (auto& mesh : meshes) {
            if (!isRock(mesh.materialIndex)) continue;
            for (size_t i = 0; i < mesh.vertices.size(); ++i) {
                auto& vertex = mesh.vertices[i];
                const auto found = adjacent.find(keyFor(vertex.pos));
                if (found == adjacent.end() || found->second.size() < 2) continue;
                const Point3F& baseline = mesh.originalNormals[i];
                Point3F sum{};
                for (const auto& n : found->second) {
                    const float dot = baseline.x*n.x + baseline.y*n.y + baseline.z*n.z;
                    if (dot >= cosineLimit) { sum.x += n.x; sum.y += n.y; sum.z += n.z; }
                }
                const float length = std::sqrt(sum.x*sum.x + sum.y*sum.y + sum.z*sum.z);
                if (length > 1e-5f)
                    vertex.normal = {sum.x/length, sum.y/length, sum.z/length};
            }
        }
    }
    // Re-upload each affected mesh once after restoring and, when enabled,
    // recomputing from the original normals.
    for (auto& mesh : meshes)
        if (isRock(mesh.materialIndex) && mesh.uploaded) mesh.updateGPU();
}

static void updateDIFRockNormals(DTSShape& shape) {
    if (!shape.hasDIFRockEdges) return;
    const bool enabled = torchRockEdgesEnabled() && torchModernLightingEnabled();
    const float angle = torchRockEdgeAngle();
    if (shape.difRockNormalsEnabled == enabled && std::abs(shape.difRockNormalsAngle - angle) < 0.001f) return;
    smoothDIFRockNormals(shape.meshes, shape.materialNames, angle, enabled);
    shape.difRockNormalsEnabled = enabled;
    shape.difRockNormalsAngle = angle;
}

float TerrainBlock::sampleHeight(float wx, float wz) const {
    if (heights.empty() || size < 2 || squareSize <= 0.0f) return 0.0f;
    float fx = (wx - worldOffset.x) / squareSize;
    float fz = (worldOffset.z - wz) / squareSize;
    const int rawIx = (int)std::floor(fx);
    const int rawIz = (int)std::floor(fz);
    int ix = rawIx % size;
    int iz = rawIz % size;
    if (ix < 0) ix += size;
    if (iz < 0) iz += size;
    float tx = fx - rawIx;
    float tz = fz - rawIz;
    tx = Math::clamp(tx, 0.0f, 1.0f);
    tz = Math::clamp(tz, 0.0f, 1.0f);
    const int ix1 = (ix + 1) % size;
    const int iz1 = (iz + 1) % size;
    float h00 = heights[iz * size + ix];
    float h10 = heights[iz * size + ix1];
    float h01 = heights[iz1 * size + ix];
    float h11 = heights[iz1 * size + ix1];
    // Torque does not bilinearly smooth a square. Its split rule selects one
    // of the two planes represented by the terrain mesh, which is also what
    // the local mapper uses for terrain collision and ray hits.
    float height;
    if (((ix ^ iz) & 1) == 0) {
        height = tx >= tz
            ? h00 + (h10 - h00) * tx + (h11 - h10) * tz
            : h00 + (h01 - h00) * tz + (h11 - h01) * tx;
    } else {
        height = tx + tz <= 1.0f
            ? h00 + (h10 - h00) * tx + (h01 - h00) * tz
            : h11 + (h10 - h11) * (1.0f - tz) +
                  (h01 - h11) * (1.0f - tx);
    }
    return height * heightScale;
}

void TerrainBlock::reset() {
    const bool hasGLContext = SDL_GL_GetCurrentContext() != nullptr;
    if (hasGLContext)
        for (auto& mesh : meshes) mesh.destroy();
    meshes.clear();
    renderTiles.clear();
    if (hasGLContext) {
        for (auto& texture : detailTextures) texture.destroy();
        for (auto& texture : normalTextures) texture.destroy();
        splatMap.destroy();
        splatMap2.destroy();
        gameGrid.destroy();
        lightmap.destroy();
        shoreHeights.destroy();
        modernSurfaceAtlas.destroy();
        terrainMacroNormal.destroy();
        rockMacroNormal.destroy();
        overlayDetailNormalMap.destroy();
        overlayDetailORMMap.destroy();
    }
    detailTextures.clear();
    detailTextureSources.clear();
    detailTerrainPaints.clear();
    detailTerrainDetailKinds.clear();
    detailTerrainSnowKinds.clear();
    detailGrassHeights.clear();
    normalTextures.clear();
    modernSurfacePaths.clear();
    overlayDetailSourcePath.clear();
    overlayDetailMapsAttempted = false;
    modernSurfaceMask = 0;
    modernSurfaceAttempted = false;
    terrainMacroNormalAttempted = false;
    bounceTintsReady = false;
    textureNames.clear();
    splatPixels0.clear();
    splatPixels1.clear();
    heights.clear();
    emptySquares.clear();
    size = 256;
    heightScale = 1.0f;
    squareSize = 8.0f;
    worldOffset = {-1024, 0, 1024};
    repeatBlocks = {};
    std::fill(std::begin(detailTilings), std::end(detailTilings), 0.0f);
    lightDir = {0.5f, 0.8f, 0.6f};
    loaded = false;
}

void TerrainBlock::loadMaterialTextures() {
    const bool hasGL=SDL_GL_GetCurrentContext()!=nullptr;
    if (hasGL) {
        for (auto& texture:detailTextures) texture.destroy();
        for (auto& texture:normalTextures) texture.destroy();
        modernSurfaceAtlas.destroy();
        terrainMacroNormal.destroy();
        rockMacroNormal.destroy();
    }
    modernSurfacePaths.clear();
    modernSurfaceMask = 0;
    modernSurfaceAttempted = false;
    terrainMacroNormalAttempted = false;
    bounceTintsReady = false;
    detailTextures.clear();
    detailTextureSources.clear();
    detailTerrainPaints.clear();
    detailTerrainDetailKinds.clear();
    detailTerrainSnowKinds.clear();
    detailGrassHeights.clear();
    normalTextures.clear();
    if (!hasGL) return;
    auto& fs=Engine::instance().fs();
    for (const auto& material:textureNames) {
        Texture texture;
        std::string surfacePath;
        std::string selectedSource;
        std::vector<std::string> paths;
        if (material.compare(0,8,"terrain.")==0) paths.push_back("textures/terrain/"+material.substr(8));
        else { paths.push_back("textures/terrain/"+material); paths.push_back("textures/"+material); }
        for (const auto& path:paths) {
            for (int pass=0;pass<2&&!texture.loaded;++pass) {
                std::string candidate=path;
                if (pass) for (char& c:candidate) c=(char)std::tolower((unsigned char)c);
                std::vector<uint8_t> data;
                if (Renderer::loadTextureAsset(fs, candidate.c_str(), texture, &selectedSource, &data)) {
                    surfacePath = ModernSurfaces::companionPath(
                        selectedSource, EngineCrc::calculate(data.data(), data.size()) ^ 0xffffffffu);
                }
            }
        }
        if (!texture.loaded)
            Console::instance().printf(LogLevel::Warn,"Terrain: required detail texture '%s' could not be loaded",material.c_str());
        else if (GLEW_EXT_texture_filter_anisotropic && SDL_GL_GetCurrentContext()) {
            // Seen at a grazing angle across the map, the materials need
            // anisotropic filtering or their mips smear into a visible grid.
            texture.bind(0);
            glTexParameterf(GL_TEXTURE_2D,GL_TEXTURE_MAX_ANISOTROPY_EXT,Renderer::textureAnisotropy());
        }
        detailTextures.push_back(std::move(texture));
        detailTextureSources.push_back(std::move(selectedSource));
        const auto profile = terrainProfileFields(fs, detailTextureSources.back());
        detailTerrainPaints.push_back(profile.paint);
        detailGrassHeights.push_back(profile.grassHeight);
        detailTerrainDetailKinds.push_back(profile.detailKind);
        detailTerrainSnowKinds.push_back(profile.snowKind);
        modernSurfacePaths.push_back(std::move(surfacePath));
        Texture normal;
        if (!detailTextureSources.back().empty())
            Renderer::loadTextureCompanionAsset(fs, detailTextureSources.back(), "normal", normal);
        normalTextures.push_back(std::move(normal));
    }
    while (normalTextures.size()<6) normalTextures.emplace_back();
}

void TerrainBlock::prepareModernSurfaceAtlas() {
    if (modernSurfaceAttempted) return;
    modernSurfaceAttempted = true;
    auto& fs = Engine::instance().fs();
    namespace Surface = ModernSurfaces;
    if (!terrainMacroNormalAttempted) {
        terrainMacroNormalAttempted = true;
        if (Renderer::loadTextureAsset(fs, "textures/terrain/macro-normal.webp", terrainMacroNormal)) {
            if (GLEW_EXT_texture_filter_anisotropic) {
                terrainMacroNormal.bind(0);
                glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, Renderer::textureAnisotropy());
            }
            Console::instance().printf(LogLevel::Info, "Modern terrain: loaded MapGenius macro normal");
        }
        if (Renderer::loadTextureAsset(fs, "textures/terrain/rock-macro-normal.webp", rockMacroNormal)) {
            if (GLEW_EXT_texture_filter_anisotropic) {
                rockMacroNormal.bind(0);
                glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, Renderer::textureAnisotropy());
            }
            Console::instance().printf(LogLevel::Info, "Modern terrain: loaded MapGenius rock macro normal");
        }
    }
    std::vector<uint8_t> atlas;
    Texture mapGeniusSheet;
    std::vector<uint8_t> mapGeniusPixels;
    // MapGenius can author per-paint normal, height and ORM companions
    // instead of a stock surface page (notably the IceWorld materials).
    // Pack them into the same padded atlas used by the terrain shader.
    auto loadAuthoredPage = [&](int layer) {
        if (layer < 0 || (size_t)layer >= detailTextureSources.size() ||
            detailTextureSources[layer].empty()) return false;
        Texture height, orm;
        Renderer::loadTextureCompanionAsset(fs, detailTextureSources[layer], "height", height);
        Renderer::loadTextureCompanionAsset(fs, detailTextureSources[layer], "orm", orm);
        auto pixels = [](const Texture& texture) {
            std::vector<uint8_t> result;
            if (!texture.loaded || texture.width <= 0 || texture.height <= 0 ||
                texture.width > 2048 || texture.height > 2048) return result;
            result.resize((size_t)texture.width * texture.height * 4);
            GLint active = GL_TEXTURE0, binding = 0, pack = 0;
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            glActiveTexture(GL_TEXTURE0);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding);
            glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            glBindTexture(GL_TEXTURE_2D, texture.id);
            glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, result.data());
            glBindTexture(GL_TEXTURE_2D, (GLuint)binding);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, (GLuint)pack);
            glActiveTexture((GLenum)active);
            return result;
        };
        const Texture* normal = (size_t)layer < normalTextures.size() ? &normalTextures[layer] : nullptr;
        const auto n = normal ? pixels(*normal) : std::vector<uint8_t>{};
        const auto h = pixels(height), o = pixels(orm);
        if (n.empty() && h.empty() && o.empty()) {
            height.destroy(); orm.destroy();
            return false;
        }
        auto sample = [](const Texture& t, const std::vector<uint8_t>& data, int x, int y, int channel, int fallback) {
            if (data.empty()) return fallback;
            const int sx = std::min(t.width - 1, (2 * x + 1) * t.width / (2 * Surface::Tile));
            const int sy = std::min(t.height - 1, (2 * y + 1) * t.height / (2 * Surface::Tile));
            return (int)data[((size_t)sy * t.width + sx) * 4 + channel];
        };
        if (atlas.empty()) atlas.resize(Surface::Width * Surface::Height * 4, 128);
        for (int y = 0; y < Surface::Slot; ++y) for (int x = 0; x < Surface::Slot; ++x) {
            const int sx = Surface::paddedSource(x), sy = Surface::paddedSource(y);
            const size_t dst = Surface::atlasPixel(layer, x, y);
            atlas[dst] = normal ? sample(*normal, n, sx, sy, 0, 128) : 128;
            atlas[dst + 1] = normal ? sample(*normal, n, sx, sy, 1, 128) : 128;
            atlas[dst + 2] = (uint8_t)(128 + (255 - sample(orm, o, sx, sy, 0, 255)) / 2);
            atlas[dst + 3] = sample(height, h, sx, sy, 0, 128);
            if ((size_t)layer < detailTerrainSnowKinds.size() && detailTerrainSnowKinds[layer] == 3 && !h.empty()) {
                // Frost height companions encode the ice top, mineral bed and
                // exposed ice fraction in RGB.
                for (int c=0;c<3;++c) atlas[dst+c]=sample(height,h,sx,sy,c,0);
                atlas[dst+3]=sample(orm,o,sx,sy,0,255);
            }
        }
        height.destroy(); orm.destroy();
        modernSurfaceMask |= 1u << layer;
        if ((size_t)layer < detailTerrainSnowKinds.size() && detailTerrainSnowKinds[layer] == 3 && !h.empty())
            modernSurfaceMask |= 1u << (8 + layer);
        Console::instance().printf(LogLevel::Info, "Modern terrain: loaded MapGenius paint companions for %s",
                                   detailTextureSources[layer].c_str());
        return true;
    };
    bool mapGeniusAttempted = false;
    auto loadMapGeniusPage = [&](int kind, int layer) {
        if (kind < 0 || kind > 1 || layer < 0 || layer >= Surface::Layers) return false;
        if (!mapGeniusAttempted) {
            mapGeniusAttempted = true;
            if (Renderer::loadTextureAsset(fs, "textures/terrain/lush-surfaces.webp", mapGeniusSheet) &&
                mapGeniusSheet.width == Surface::MapGeniusSheetSize &&
                mapGeniusSheet.height == Surface::MapGeniusSheetSize) {
                mapGeniusPixels.resize((size_t)mapGeniusSheet.width * mapGeniusSheet.height * 4);
                GLint previousActive = GL_TEXTURE0, previousBinding = 0, previousPackBuffer = 0;
                glGetIntegerv(GL_ACTIVE_TEXTURE, &previousActive);
                glActiveTexture(GL_TEXTURE0);
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousBinding);
                glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &previousPackBuffer);
                // glGetTexImage treats its pointer as a PBO offset when a pack
                // buffer is bound. The atlas is copied into CPU memory here.
                glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
                glBindTexture(GL_TEXTURE_2D, mapGeniusSheet.id);
                glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, mapGeniusPixels.data());
                glBindTexture(GL_TEXTURE_2D, (GLuint)previousBinding);
                glBindBuffer(GL_PIXEL_PACK_BUFFER, (GLuint)previousPackBuffer);
                glActiveTexture((GLenum)previousActive);
            } else {
                mapGeniusSheet.destroy();
            }
        }
        if (mapGeniusPixels.empty()) return false;
        const int page = Surface::MapGeniusFirstDetailSlice + kind;
        const int pageX = (page / Surface::MapGeniusRows) * Surface::MapGeniusPage;
        const int pageY = (page % Surface::MapGeniusRows) * Surface::MapGeniusPage;
        const int depthX = (Surface::MapGeniusDetailDepthSlice / Surface::MapGeniusRows) * Surface::MapGeniusPage;
        const int depthY = (Surface::MapGeniusDetailDepthSlice % Surface::MapGeniusRows) * Surface::MapGeniusPage;
        if (atlas.empty()) atlas.resize(Surface::Width * Surface::Height * 4, 128);
        for (int y = 0; y < Surface::Tile; ++y)
            for (int x = 0; x < Surface::Tile; ++x) {
                const int sx = x * 2, sy = y * 2;
                uint32_t rgba[4]{};
                for (int dy = 0; dy < 2; ++dy) for (int dx = 0; dx < 2; ++dx) {
                    const size_t src = ((size_t)(pageY + sy + dy) * Surface::MapGeniusSheetSize +
                                        (size_t)(pageX + sx + dx)) * 4;
                    for (int c = 0; c < 3; ++c) rgba[c] += mapGeniusPixels[src + c];
                    const size_t depth = ((size_t)(depthY + sy + dy) * Surface::MapGeniusSheetSize +
                                          (size_t)(depthX + sx + dx)) * 4;
                    rgba[3] += mapGeniusPixels[depth + kind];
                }
                const size_t dst = Surface::atlasPixel(layer, x + Surface::Tile / 2,
                                                       y + Surface::Tile / 2);
                for (int c = 0; c < 4; ++c) atlas[dst + c] = (uint8_t)((rgba[c] + 2) / 4);
            }
        // Periodic padding keeps generated mips isolated at the repeat seam.
        for (int y = 0; y < Surface::Slot; ++y)
            for (int x = 0; x < Surface::Slot; ++x) {
                const int sx = (x + Surface::Tile / 2) % Surface::Tile;
                const int sy = (y + Surface::Tile / 2) % Surface::Tile;
                const size_t src = Surface::atlasPixel(layer, sx + Surface::Tile / 2,
                                                       sy + Surface::Tile / 2);
                const size_t dst = Surface::atlasPixel(layer, x, y);
                if (src != dst) std::memcpy(atlas.data() + dst, atlas.data() + src, 4);
            }
        modernSurfaceMask |= 1u << layer;
        Console::instance().printf(LogLevel::Info, "Modern terrain: loaded MapGenius detail page %s",
                                   kind == 0 ? "lush" : "desert");
        return true;
    };
    for (int layer = 0; layer < Surface::Layers && layer < (int)modernSurfacePaths.size(); ++layer) {
        const int detailKind = layer < (int)detailTerrainDetailKinds.size()
            ? detailTerrainDetailKinds[(size_t)layer] : -1;
        if (detailKind >= 0 && loadMapGeniusPage(detailKind, layer)) continue;
        const auto& path = modernSurfacePaths[layer];
        if (path.empty()) { loadAuthoredPage(layer); continue; }
        const auto bytes = fs.read(path.c_str());
        int w, h, channels;
        if (bytes.empty() || bytes.size() > 512 * 1024 ||
            !stbi_info_from_memory(bytes.data(), (int)bytes.size(), &w, &h, &channels) ||
            w != Surface::Tile || h != Surface::Tile || channels != 4) {
            loadAuthoredPage(layer);
            continue;
        }
        auto* pixels = stbi_load_from_memory(bytes.data(), (int)bytes.size(), &w, &h, &channels, 4);
        if (!pixels) { loadAuthoredPage(layer); continue; }
        if (atlas.empty()) atlas.resize(Surface::Width * Surface::Height * 4, 128);
        for (int y = 0; y < Surface::Slot; ++y)
            for (int x = 0; x < Surface::Slot; ++x) {
                const int i = (Surface::paddedSource(y) * Surface::Tile + Surface::paddedSource(x)) * 4;
                std::memcpy(atlas.data() + Surface::atlasPixel(layer, x, y), pixels + i, 4);
            }
        stbi_image_free(pixels);
        modernSurfaceMask |= 1u << layer;
        Console::instance().printf(LogLevel::Info, "Modern terrain: loaded %s", path.c_str());
    }
    if (atlas.empty()) return;
    glActiveTexture(GL_TEXTURE14);
    modernSurfaceAtlas.loadRaw(atlas.data(), Surface::Width, Surface::Height, 4);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 6);
}

Point3F TerrainBlock::sampleBounceTint(float wx, float wz) {
    constexpr Point3F neutral{0.35f, 0.35f, 0.35f};
    if (!loaded || size < 2 || squareSize <= 0.0f) return neutral;
    if (!bounceTintsReady) {
        bounceTintsReady = true;
        GLint previous = 0, packBuffer = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &packBuffer);
        bounceTints.fill(neutral);
        // Once per material load: the existing final mip is the actual
        // mounted terrain paint averaged by the GPU. Only the resulting
        // bounce uniform is sent to Vision; no new texture format is needed.
        for (size_t i = 0; !packBuffer && i < bounceTints.size() && i < detailTextures.size(); ++i) {
            auto& tex = detailTextures[i];
            if (!tex.loaded || tex.width < 1 || tex.height < 1) continue;
            int level = 0;
            for (int width = std::max(tex.width, tex.height); width > 1; width /= 2) ++level;
            glBindTexture(GL_TEXTURE_2D, tex.id);
            GLint w = 0, h = 0;
            glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_WIDTH, &w);
            glGetTexLevelParameteriv(GL_TEXTURE_2D, level, GL_TEXTURE_HEIGHT, &h);
            if (w != 1 || h != 1) continue;
            uint8_t rgba[4]{};
            glGetTexImage(GL_TEXTURE_2D, level, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
            bounceTints[i] = {rgba[0] / 255.0f, rgba[1] / 255.0f, rgba[2] / 255.0f};
        }
        glBindTexture(GL_TEXTURE_2D, (GLuint)previous);
    }
    const int x = (int)std::floor((wx - worldOffset.x) / squareSize);
    const int z = (int)std::floor((worldOffset.z - wz) / squareSize);
    const auto wrap = [this](int a) { return (a % size + size) % size; };
    const size_t pixel = ((size_t)wrap(z) * size + wrap(x)) * 4;
    Point3F mix{};
    unsigned sum = 0;
    for (size_t i = 0; i < bounceTints.size(); ++i) {
        const auto& splat = i < 4 ? splatPixels0 : splatPixels1;
        const size_t offset = pixel + i % 4;
        const unsigned weight = offset < splat.size() ? splat[offset] : 0;
        mix.x += weight * bounceTints[i].x;
        mix.y += weight * bounceTints[i].y;
        mix.z += weight * bounceTints[i].z;
        sum += weight;
    }
    if (!sum) return neutral;
    return {mix.x / sum, mix.y / sum, mix.z / sum};
}

bool TerrainBlock::prepareShoreHeights() {
    if (shoreHeights.loaded) return true;
    if (!loaded || size < 2 || size > 1024 || squareSize <= 0.0f ||
        heights.size() != (size_t)size * size) return false;
    float high;
    heightRange(shoreHeightLow, high);
    shoreHeightSpan = std::max(high - shoreHeightLow, 1.0f);
    std::vector<uint8_t> bytes(heights.size() * 4, 255);
    for (size_t i = 0; i < heights.size(); ++i) {
        const uint16_t h = ModernSurfaces::encodeHeight(heights[i] * heightScale,
                                                      shoreHeightLow, shoreHeightSpan);
        bytes[i * 4] = (uint8_t)(h >> 8);
        bytes[i * 4 + 1] = (uint8_t)h;
        bytes[i * 4 + 2] = i < emptySquares.size() && emptySquares[i] ? 0 : 255;
    }
    glActiveTexture(GL_TEXTURE3);
    shoreHeights.loadRaw(bytes.data(), size, size, 4);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return shoreHeights.loaded;
}

bool TerrainBlock::buildMaterialMap() {
    if (size<2||std::none_of(textureNames.begin(),textureNames.end(),
                              [](const std::string& name) { return !name.empty(); })) return false;
    const size_t pixelCount=(size_t)size*size;
    if (splatPixels0.size()==pixelCount*4)
        splatMap.loadRaw(splatPixels0.data(),size,size,4);
    if (splatPixels1.size()==pixelCount*4)
        splatMap2.loadRaw(splatPixels1.data(),size,size,4);
    else splatMap2.destroy();
    loadMaterialTextures();
    return true;
}

void TerrainBlock::generateMesh() {
    if (shoreHeights.loaded) shoreHeights.destroy();
    if (heights.empty()) return;

    // Preserve the native terrain sample grid. Downsampling the 256x256 TER
    // into a 128x128 mesh changes silhouettes and makes map comparisons fail.
    int32_t gridRes = size + 1;
    float totalWorldSize = (float)size * squareSize;
    float step = totalWorldSize / (float)size;

    std::vector<Vertex> verts;
    std::vector<uint32_t> idxs;

    for (int32_t z = 0; z < gridRes; z++) {
        for (int32_t x = 0; x < gridRes; x++) {
            float wx = (float)x * step + worldOffset.x;
            float wz = worldOffset.z - (float)z * step;
            float h = sampleHeight(wx, wz);

            // Match MapGenius' smooth vertex normals: central differences of
            // the wrapped bilinear heightfield, rather than the selected
            // triangle plane (which creates diagonal banding).
            float eps = squareSize * 0.5f;
            float hxr = sampleHeight(wx + eps, wz);
            float hxl = sampleHeight(wx - eps, wz);
            float hzf = sampleHeight(wx, wz + eps);
            float hzb = sampleHeight(wx, wz - eps);
            Point3F n = { hxl - hxr, 2.0f * eps, hzb - hzf };
            float nlen = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
            if (nlen > 0) { n.x /= nlen; n.y /= nlen; n.z /= nlen; }

            const Point2F terrainUv{(float)x / size, (float)z / size};
            // The splat and lightmap textures are indexed by terrain square;
            // use the same 0..1/256 coordinates as MapGenius, including the
            // duplicated seam vertex at coordinate 1.
            verts.push_back({{wx, h, wz}, n, terrainUv, terrainUv, {1,1,1,1}});
            // Terrain coloration comes from the native material layers and
            // lightmap, not from an elevation-based replacement tint.
        }
    }

    // One indexed vertex buffer as before. Group its triangles into
    // draw ranges so the colour pass can omit only fully off-camera tiles.
    // The light's shadow pass still submits the entire mesh.
    constexpr int32_t TileSquares = 32;
    const int32_t tilesPerAxis = (size + TileSquares - 1) / TileSquares;
    renderTiles.clear();
    renderTiles.reserve(tilesPerAxis * tilesPerAxis);
    idxs.reserve((size_t)size * size * 6);
    for (int32_t z0 = 0; z0 < size; z0 += TileSquares) {
        for (int32_t x0 = 0; x0 < size; x0 += TileSquares) {
            const int32_t x1 = std::min(size, x0 + TileSquares);
            const int32_t z1 = std::min(size, z0 + TileSquares);
            RenderTile tile;
            tile.firstIndex = (uint32_t)idxs.size();
            for (int32_t z = z0; z < z1; ++z) {
                for (int32_t x = x0; x < x1; ++x) {
                    if (!emptySquares.empty() && emptySquares[(size_t)z * size + x]) continue;
                    const uint32_t a = (uint32_t)(z * gridRes + x);
                    const uint32_t b = a + 1, c = a + gridRes, d = c + 1;
                    // Original Torque alternating diagonal, global parity.
                    if (((x ^ z) & 1) == 0)
                        idxs.insert(idxs.end(), {a, c, d, a, d, b});
                    else
                        idxs.insert(idxs.end(), {a, c, b, b, c, d});
                }
            }
            tile.indexCount = (uint32_t)idxs.size() - tile.firstIndex;
            if (!tile.indexCount) continue;
            tile.lo = tile.hi = verts[idxs[tile.firstIndex]].pos;
            for (size_t i = tile.firstIndex + 1; i < idxs.size(); ++i) {
                const auto& p = verts[idxs[i]].pos;
                tile.lo = {std::min(tile.lo.x, p.x), std::min(tile.lo.y, p.y), std::min(tile.lo.z, p.z)};
                tile.hi = {std::max(tile.hi.x, p.x), std::max(tile.hi.y, p.y), std::max(tile.hi.z, p.z)};
            }
            renderTiles.push_back(tile);
        }
    }

    MeshData mesh;
    mesh.vertices = std::move(verts);
    mesh.indices = std::move(idxs);
    mesh.upload();
    meshes.push_back(std::move(mesh));
}

void TerrainBlock::appendTrianglesInRect(float minX, float minZ, float maxX, float maxZ,
                                         std::vector<Point3F>& out) const {
    if (heights.empty() || size < 1 || squareSize <= 0.0f) return;
    const float span = size * squareSize;
    for (int blockZ = repeatBlocks[2]; blockZ <= repeatBlocks[3]; ++blockZ)
    for (int blockX = repeatBlocks[0]; blockX <= repeatBlocks[1]; ++blockX) {
        const float originX = worldOffset.x + blockX * span;
        const float originZ = worldOffset.z + blockZ * span;
        if (minX > originX + span || maxX < originX || minZ > originZ || maxZ < originZ - span) continue;
        // Grid column x runs along world +X, row z along world -Z.
        const int x0 = std::max(0, (int)std::floor((minX - originX) / squareSize));
        const int x1 = std::min(size - 1, (int)std::floor((maxX - originX) / squareSize));
        const int z0 = std::max(0, (int)std::floor((originZ - maxZ) / squareSize));
        const int z1 = std::min(size - 1, (int)std::floor((originZ - minZ) / squareSize));
        auto vertex = [&](int x, int z) {
            const float wx = (float)x * squareSize + originX;
            const float wz = originZ - (float)z * squareSize;
            return Point3F{wx, sampleHeight(wx, wz), wz};
        };
        for (int z = z0; z <= z1; ++z) {
            for (int x = x0; x <= x1; ++x) {
                if (!emptySquares.empty() && emptySquares[(size_t)z * size + x]) continue;
                const Point3F a = vertex(x, z), b = vertex(x + 1, z), c = vertex(x, z + 1), d = vertex(x + 1, z + 1);
                if (((x ^ z) & 1) == 0) out.insert(out.end(), {a, c, d, a, d, b});
                else out.insert(out.end(), {a, c, b, b, c, d});
            }
        }
    }
}

void TerrainBlock::bakeLightmap(const std::function<bool(const Point3F&)>& occludedByInterior) {
    // Generate a 512x512 terrain lightmap (2 px per terrain square) with smooth
    // bilinearly-sampled normals and ray-marched self-shadowing, matching the
    // approach used in t2-mapper / Torque's relight(). The result is NdotL*shadow
    // stored as the R channel, multiplied as lighting in the terrain shader.
    if (heights.empty()) return;
    // Lightmap resolution configurable via torch.cfg (default 512)
    int LM = 512;
    const char* lmRes = Console::instance().getStringVariable("terrainLightmapResolution");
    if (lmRes) {
        int parsed = atoi(lmRes);
        if (parsed > 0) LM = parsed;
    }
    std::vector<uint8_t> lm(LM * LM);
    std::vector<uint8_t> unshadowed(LM * LM);
    std::vector<uint8_t> visible(LM * LM);
    const auto terrainCoord = [this, LM](int texel) {
        return ((float)texel + 0.5f) * (float)size / (float)LM;
    };
    auto hAt = [&](float col, float row) -> float {
        int cc = (int)std::floor(col);
        int rr = (int)std::floor(row);
        cc = Math::clamp((float)cc, 0.0f, (float)(size - 1));
        rr = Math::clamp((float)rr, 0.0f, (float)(size - 1));
        int c1 = std::min(cc + 1, size - 1);
        int r1 = std::min(rr + 1, size - 1);
        float fx = col - cc, fy = row - rr;
        float h00 = heights[rr * size + cc];
        float h10 = heights[rr * size + c1];
        float h01 = heights[r1 * size + cc];
        float h11 = heights[r1 * size + c1];
        float h0 = h00 + (h10 - h00) * fx;
        float h1 = h01 + (h11 - h01) * fx;
        return (h0 + (h1 - h0) * fy) * heightScale;
    };
    // Sun direction (world, Y-up, pointing FROM scene toward sun => direction light travels).
    Point3F L = lightDir;
    float len = std::sqrt(L.x*L.x + L.y*L.y + L.z*L.z);
    if (len > 0) { L.x/=len; L.y/=len; L.z/=len; } else { L = {0.5f,0.8f,0.6f}; }
    // Ray-march self-shadow
    auto rayShadow = [&](float sc, float sr, float sh) -> float {
        float dCol = L.x / squareSize;       // col ~ world +X (east)
        float dRow = -L.z / squareSize;      // rows increase toward world -Z
        float dHeight = L.y;                 // height ~ world +Y
        float hz = std::sqrt(dCol*dCol + dRow*dRow);
        if (hz < 0.0001f) return 1.0f;
        float scale = 0.5f / hz;
        dCol *= scale; dRow *= scale; dHeight *= scale;
        float col = sc, row = sr, h = sh + 0.1f;
        for (int i = 0; i < size * 3; i++) {
            col += dCol; row += dRow; h += dHeight;
            if (col < 0 || col >= size || row < 0 || row >= size) return 1.0f;
            if (h > 65535.0f) return 1.0f;
            if (h < hAt(col, row)) return 0.0f;
        }
        return 1.0f;
    };
    // Lit (1) or shadowed (0): terrain first, then buildings.
    auto sampleShadow = [&](float sc, float sr, float sh) -> float {
        if (rayShadow(sc, sr, sh) == 0.0f) return 0.0f;
        if (!occludedByInterior) return 1.0f;
        const Point3F p{worldOffset.x + sc * squareSize, sh, worldOffset.z - sr * squareSize};
        return occludedByInterior(p) ? 0.0f : 1.0f;
    };
    const float eps = 0.5f;
    for (int lr = 0; lr < LM; lr++) {
        for (int lc = 0; lc < LM; lc++) {
            float col = terrainCoord(lc);
            float row = terrainCoord(lr);
            float hL = hAt(col - eps, row), hR = hAt(col + eps, row);
            float hU = hAt(col, row - eps), hD = hAt(col, row + eps);
            float dCol = (hR - hL) / (2 * eps);
            float dRow = (hD - hU) / (2 * eps);
            Point3F N{-dCol, squareSize, dRow}; // world normal (col~X, row~-Z)
            float nl = std::sqrt(N.x*N.x + N.y*N.y + N.z*N.z);
            if (nl > 0) { N.x/=nl; N.y/=nl; N.z/=nl; }
            float ndl = N.x*L.x + N.y*L.y + N.z*L.z;
            if (ndl < 0) ndl = 0;
            const size_t index = (size_t)lr * LM + lc;
            unshadowed[index] = (uint8_t)(ndl * 255.0f);
            lm[index] = unshadowed[index];
        }
    }

    // Match Torque's two-pass terrain lighting: first classify each texel with
    // one geometric visibility sample, then supersample only texels that
    // straddle a shadow boundary. This avoids shadow-map acne and removes the
    // stair-stepped edges produced by one binary sample per lightmap texel.
    for (int lr = 0; lr < LM; lr++) {
        for (int lc = 0; lc < LM; lc++) {
            const size_t index = (size_t)lr * LM + lc;
            if (unshadowed[index] == 0) continue;
            const float col = (lc + 0.5f) * (float)size / (float)LM;
            const float row = (lr + 0.5f) * (float)size / (float)LM;
            visible[index] = sampleShadow(col, row, hAt(col, row)) > 0.0f ? 1 : 0;
            if (!visible[index]) lm[index] = 0;
        }
    }

    constexpr int edgeSamples = 4;
    auto isShadowEdge = [&](int lc, int lr) {
        const size_t index = (size_t)lr * LM + lc;
        for (int dr = -1; dr <= 1; dr++) {
            const int nr = lr + dr;
            if (nr < 0 || nr >= LM) continue;
            for (int dc = -1; dc <= 1; dc++) {
                const int nc = lc + dc;
                if (nc < 0 || nc >= LM) continue;
                const size_t neighbor = (size_t)nr * LM + nc;
                if (unshadowed[neighbor] != 0 && visible[neighbor] != visible[index])
                    return true;
            }
        }
        return false;
    };

    for (int lr = 0; lr < LM; lr++) {
        for (int lc = 0; lc < LM; lc++) {
            const size_t index = (size_t)lr * LM + lc;
            if (unshadowed[index] == 0 || !isShadowEdge(lc, lr)) continue;
            int litSamples = 0;
            for (int sr = 0; sr < edgeSamples; sr++) {
                for (int sc = 0; sc < edgeSamples; sc++) {
                    const float col = (lc + (sc + 0.5f) / edgeSamples) *
                                      (float)size / (float)LM;
                    const float row = (lr + (sr + 0.5f) / edgeSamples) *
                                      (float)size / (float)LM;
                    litSamples += sampleShadow(col, row, hAt(col, row)) > 0.0f ? 1 : 0;
                }
            }
            lm[index] = (uint8_t)((unshadowed[index] * litSamples) /
                                  (edgeSamples * edgeSamples));
        }
    }
    // Store as an RGBA texture (R channel holds intensity)
    std::vector<uint8_t> rgba(LM * LM * 4);
    for (int i = 0; i < LM * LM; i++) { rgba[i*4+0] = lm[i]; rgba[i*4+1] = lm[i]; rgba[i*4+2] = lm[i]; rgba[i*4+3] = 255; }
    lightmap.loadRaw(rgba.data(), LM, LM, 4);
    lightmapNdotL = lm;
    lightmapSize = LM;
    Console::instance().printf(LogLevel::Info, "Terrain: baked %dx%d self-shadowing lightmap (%s)", LM, LM,
                               occludedByInterior ? "with buildings" : "terrain only");
}

float TerrainBlock::sampleLightmapNdotL(float wx, float wz) const {
    if (lightmapSize <= 0 || lightmapNdotL.empty() || size < 2 || squareSize <= 0.0f)
        return -1.0f;
    // Lightmap texel c covers terrain squares [c, c+1) * size / lightmapSize,
    // with the same wrapping as the height field.
    const float fx = (wx - worldOffset.x) / squareSize;
    const float fz = (worldOffset.z - wz) / squareSize;
    int col = (int)std::floor(fx * (float)lightmapSize / (float)size) % lightmapSize;
    int row = (int)std::floor(fz * (float)lightmapSize / (float)size) % lightmapSize;
    if (col < 0) col += lightmapSize;
    if (row < 0) row += lightmapSize;
    return lightmapNdotL[(size_t)row * lightmapSize + col] / 255.0f;
}

bool TerrainBlock::load(const uint8_t* data, size_t size, bool bakeLightmapNow) {
    Console::instance().printf(LogLevel::Debug, "Terrain load: %zu bytes", size);
    if (!data || size < 4) {
        Console::instance().printf(LogLevel::Error,
            "Terrain: native .ter data is missing or truncated");
        return false;
    }

    // Parse .ter heightmap format
    // Version 1 byte, then SIZE*SIZE u16 height values
    terrainAttributes.clear();
    modifiedSquares.clear();
    materialGroups.clear();
    uint32_t pos = 0;
    uint8_t version = data[pos++];
    fileVersion=version;
    const uint32_t TERRAIN_SIZE = 256;

    this->size = TERRAIN_SIZE;
    heights.resize(TERRAIN_SIZE * TERRAIN_SIZE, 0.0f);

    float maxH = 0;
    for (uint32_t z = 0; z < TERRAIN_SIZE; z++) {
        for (uint32_t x = 0; x < TERRAIN_SIZE; x++) {
            if (pos + 2 <= size) {
                uint16_t raw = data[pos] | ((uint16_t)data[pos + 1] << 8);
                pos += 2;
                // Convert from T2 11.5 fixed-point heightfield to world units.
                // Tribes2.exe multiplies stored shorts by exactly 0.03125 (= 1/32),
                // NOT by 1/65535 normalization. Using the wrong scale produced
                // terrain with ~200x exaggeration and inverted elevations.
                float h = (float)raw / 32.0f;
                heights[z * TERRAIN_SIZE + x] = h;
                if (std::abs(h) > maxH) maxH = std::abs(h);
            }
        }
    }

    Console::instance().printf(LogLevel::Info, "Terrain: loaded .ter v%u, max height=%.1f", version, maxH);
    // The server's container needs only the heightfield (and the empty
    // squares set before load): no textures, render mesh or lightmap.
    if (collisionOnly) {
        loaded = true;
        return true;
    }

    // The region immediately after the heightfield is per-square flag data
    // (not a lightmap). Preserve it for TerrainBlock::saveToFile and use the
    // mission's explicit emptySquares field separately for collision/render.
    if (pos + TERRAIN_SIZE * TERRAIN_SIZE <= size) {
        terrainAttributes.assign(data+pos,data+pos+TERRAIN_SIZE*TERRAIN_SIZE);
        pos += TERRAIN_SIZE * TERRAIN_SIZE;
    } else {
        terrainAttributes.clear();
    }

    // Read texture names (8 entries). The alpha maps below are packed for
    // non-empty slots, matching t2-mapper's TerrainFile parser.
    textureNames.clear();
    int nonEmptyCount = 0;
    for (int i = 0; i < 8 && pos < size; i++) {
        uint8_t nameLen = data[pos++];
        std::string texName;
        if (nameLen > 0 && pos + nameLen <= size) {
            texName = std::string((const char*)data + pos, nameLen);
            pos += nameLen;
        }
        if (i < 6 && !texName.empty()) {
            textureNames.push_back(std::move(texName));
            nonEmptyCount++;
        }
    }

    // Read alpha maps (nonEmptyCount × 256 × 256 bytes)
    // Build two RGBA splat textures: layers 0-3 (RGBA) and layers 4-5 (RGBA).
    // Up to 6 detail layers are supported; real T2 terrains commonly have 5-6.
    const uint32_t S = TERRAIN_SIZE;
    std::vector<uint8_t> splatPixels0(S * S * 4, 0);
    std::vector<uint8_t> splatPixels1(S * S * 4, 0);
    int maxLayer = nonEmptyCount;
    if (maxLayer > 6) maxLayer = 6;
    const char* detailCapStr = Console::instance().getStringVariable("detailTextureCount", "0");
    int detailCap = detailCapStr ? atoi(detailCapStr) : 0;
    if (detailCap > 0 && detailCap < maxLayer) maxLayer = detailCap;
    for (int layer = 0; layer < maxLayer && pos + S * S <= size; layer++) {
        std::vector<uint8_t>& dst = (layer < 4) ? splatPixels0 : splatPixels1;
        int ch = layer % 4;
        for (uint32_t z = 0; z < S; z++) {
            for (uint32_t x = 0; x < S; x++) {
                uint8_t alpha = data[pos + z * S + x];
                dst[(z * S + x) * 4 + ch] = alpha;
            }
        }
        pos += S * S;
    }
    // Ensure at least one layer has full weight where all are 0
    {
        bool anyNonZero = false;
        for (size_t i = 0; i < S * S * 4; i++) if (splatPixels0[i] > 0) { anyNonZero = true; break; }
        if (!anyNonZero && maxLayer > 0) {
            for (uint32_t i = 0; i < S * S; i++) splatPixels0[i * 4] = 255;
        }
    }
    splatMap.loadRaw(splatPixels0.data(), S, S, 4);
    this->splatPixels0 = splatPixels0;
    if (maxLayer > 4) {
        bool anyNonZero1 = false;
        for (size_t i = 0; i < S * S * 4; i++) if (splatPixels1[i] > 0) { anyNonZero1 = true; break; }
        if (!anyNonZero1) for (uint32_t i = 0; i < S * S; i++) splatPixels1[i * 4] = 255;
        splatMap2.loadRaw(splatPixels1.data(), S, S, 4);
        this->splatPixels1 = splatPixels1;
    }

    // Load detail textures from filesystem
    auto& fs = Engine::instance().fs();
    int loadLayers = nonEmptyCount;
    if (loadLayers > 6) loadLayers = 6;
    if (detailCap > 0 && detailCap < loadLayers) loadLayers = detailCap;
    detailTextureSources.clear();
    detailTextureSources.reserve(loadLayers);
    detailTerrainPaints.clear();
    detailTerrainPaints.reserve(loadLayers);
    detailTerrainDetailKinds.clear();
    detailTerrainDetailKinds.reserve(loadLayers);
    detailTerrainSnowKinds.clear();
    detailTerrainSnowKinds.reserve(loadLayers);
    detailGrassHeights.clear();
    detailGrassHeights.reserve(loadLayers);
    if (SDL_GL_GetCurrentContext()) for (int i = 0; i < loadLayers; i++) {
        Texture tex;
        std::string surfacePath;
        std::string selectedSource;
        // Convert terrain.X.Y.Z → textures/terrain/X.Y.Z
        // Also try textures/terrain/ prefix for names like "LushWorld.RockLight"
        std::string search = textureNames[i];
        std::vector<std::string> searchPaths;
        if (search.compare(0, 8, "terrain.") == 0)
            searchPaths.push_back("textures/terrain/" + search.substr(8));
        else {
            searchPaths.push_back("textures/terrain/" + search);
            searchPaths.push_back("textures/" + search);
        }
        // Try each search path with each extension, in original case then lowercase
        for (const auto& sp : searchPaths) {
            bool found = false;
            std::vector<uint8_t> data;
            if (Renderer::loadTextureAsset(fs, sp.c_str(), tex, &selectedSource, &data)) {
                surfacePath = ModernSurfaces::companionPath(selectedSource,
                    EngineCrc::calculate(data.data(), data.size()) ^ 0xffffffffu);
                found = true;
            }
            if (!found) {
                std::string lower = sp;
                for (auto& c : lower) c = std::tolower(c);
                if (Renderer::loadTextureAsset(fs, lower.c_str(), tex, &selectedSource, &data)) {
                    surfacePath = ModernSurfaces::companionPath(selectedSource,
                        EngineCrc::calculate(data.data(), data.size()) ^ 0xffffffffu);
                    found = true;
                }
            }
            if (tex.loaded) break;
        }
        detailTextures.push_back(std::move(tex));
        detailTextureSources.push_back(std::move(selectedSource));
        const auto profile = terrainProfileFields(fs, detailTextureSources.back());
        detailTerrainPaints.push_back(profile.paint);
        detailGrassHeights.push_back(profile.grassHeight);
        detailTerrainDetailKinds.push_back(profile.detailKind);
        detailTerrainSnowKinds.push_back(profile.snowKind);
        modernSurfacePaths.push_back(std::move(surfacePath));
        if (!detailTextures.back().loaded)
            Console::instance().printf(LogLevel::Warn,
                "Terrain: required detail texture '%s' could not be loaded",
                textureNames[i].c_str());
    }

    // Load optional normal maps for each layer (independent of detail textures)
    if (SDL_GL_GetCurrentContext()) for (int i = 0; i < loadLayers; i++) {
        Texture tex;
        std::string baseName = textureNames[i];
        // Convert terrain.X.Y.Z → textures/terrain/X.Y.Z
        // Also try textures/terrain/ prefix for names like "LushWorld.RockLight"
        std::vector<std::string> searchPaths;
        if (baseName.compare(0, 8, "terrain.") == 0)
            searchPaths.push_back("textures/terrain/" + baseName.substr(8));
        else {
            searchPaths.push_back("textures/terrain/" + baseName);
            searchPaths.push_back("textures/" + baseName);
        }
        std::string normalSuffix = "_normal";
        bool found = (size_t)i < detailTextureSources.size() && !detailTextureSources[(size_t)i].empty() &&
            Renderer::loadTextureCompanionAsset(fs, detailTextureSources[(size_t)i], "normal", tex);
        for (const auto& sp : searchPaths) {
            if (found) break;
            std::string normalSearch = sp + normalSuffix;
            found = Renderer::loadTextureAsset(fs, normalSearch.c_str(), tex);
            if (!found) {
                std::string lower = normalSearch;
                for (auto& c : lower) c = std::tolower(c);
                found = Renderer::loadTextureAsset(fs, lower.c_str(), tex);
            }
            if (tex.loaded) break;
        }
        normalTextures.push_back(std::move(tex));
    }
    // Pad normalTextures to match detail texture count (max 6)
    while (normalTextures.size() < 6) {
        Texture empty;
        normalTextures.push_back(std::move(empty));
    }

    generateMesh();
    if (bakeLightmapNow) bakeLightmap();
    loaded = true;
    return true;
}

bool TerrainBlock::saveToFile(const std::string& filename) const {
    if (!loaded||size!=256||heights.size()!=256u*256u||filename.empty()) return false;
    std::string outputPath;
    if (!TorchPath::safeOutputPath(".",filename.c_str(),outputPath)) return false;
    std::ofstream file(outputPath,std::ios::binary|std::ios::trunc);
    if (!file) return false;
    const uint8_t version=fileVersion;
    file.write(reinterpret_cast<const char*>(&version),1);
    for (float height:heights) {
        if (!std::isfinite(height)) return false;
        const double scaled=std::clamp((double)height*32.0,0.0,65535.0);
        const uint16_t fixed=(uint16_t)std::lround(scaled);
        const uint8_t bytes[2]={(uint8_t)(fixed&0xff),(uint8_t)(fixed>>8)};
        file.write(reinterpret_cast<const char*>(bytes),2);
    }
    if (terrainAttributes.size()==256u*256u)
        file.write(reinterpret_cast<const char*>(terrainAttributes.data()),(std::streamsize)terrainAttributes.size());
    else if (emptySquares.size()==256u*256u)
        file.write(reinterpret_cast<const char*>(emptySquares.data()),(std::streamsize)emptySquares.size());
    else {
        const std::array<uint8_t,256u*256u> empty{};
        file.write(reinterpret_cast<const char*>(empty.data()),(std::streamsize)empty.size());
    }
    const size_t layers=std::min<size_t>(6,textureNames.size());
    for (size_t layer=0;layer<8;++layer) {
        const std::string name=layer<layers?textureNames[layer]:std::string();
        if (name.size()>255) return false;
        const uint8_t length=(uint8_t)name.size();
        file.write(reinterpret_cast<const char*>(&length),1);
        if (length) file.write(name.data(),length);
    }
    for (size_t layer=0;layer<layers;++layer) {
        std::array<uint8_t,256u*256u> alpha{};
        const auto& pixels=layer<4?splatPixels0:splatPixels1;
        const size_t channel=layer<4?layer:layer-4;
        if (pixels.size()==256u*256u*4)
            for (size_t i=0;i<alpha.size();++i) alpha[i]=pixels[i*4+channel];
        else if (layer==0) alpha.fill(255);
        file.write(reinterpret_cast<const char*>(alpha.data()),(std::streamsize)alpha.size());
    }
    file.flush();
    return file.good();
}

void TerrainBlock::render(const Point3F& cameraPos, bool fogEnabled, const ColorF& fogColor, float fogDensity, const Point3F* lightDir,
                           const ColorF* sunColor, const ColorF* ambient, float fogStart, float fogEnd, const Sky* modernSky) {
    auto* shader = ShaderManager::getTerrainShader();
    if (!shader) return;
    if (modernSky && !overlayDetailMapsAttempted) {
        overlayDetailMapsAttempted = true;
        if (!overlayDetailSourcePath.empty()) {
            auto& fs = Engine::instance().fs();
            Renderer::loadTextureCompanionAsset(fs, overlayDetailSourcePath, "normal", overlayDetailNormalMap);
            Renderer::loadTextureCompanionAsset(fs, overlayDetailSourcePath, "orm", overlayDetailORMMap);
        }
    }
    shader->bind();

    const auto& authoredVolumes = Engine::instance().game().world().fogVolumes;
    for (int i = 0; i < 3; ++i) {
        ColorF packed{};
        if (i < (int)authoredVolumes.size() && fogVolumeIsUsable({
                authoredVolumes[i].visibleDistance, authoredVolumes[i].minHeight,
                authoredVolumes[i].maxHeight, authoredVolumes[i].percentage})) {
            const auto& volume = authoredVolumes[i];
            packed = {volume.visibleDistance > 0.0f ? 1.0f / volume.visibleDistance : 0.0f,
                      volume.minHeight, volume.maxHeight,
                      std::clamp(volume.percentage, 0.0f, 1.0f)};
        }
        shader->setUniform((std::string("uFogVolume") + std::to_string(i)).c_str(), packed);
    }
    float terrainTop = 0.0f;
    {
        float lo;
        heightRange(lo, terrainTop);
        const float hi = terrainTop;
        const float rowStep = std::max(0.0f, (hi - lo) / 64.0f);
        shader->setUniform("uFogRowBase", lo + rowStep * 0.5f);
        shader->setUniform("uFogRowStep", rowStep);
    }

    // Apply dynamic light direction if provided
    if (lightDir) {
        shader->setUniform("uLightDir", *lightDir);
    }
    if (sunColor) shader->setUniform("uSunColor", Point3F{sunColor->r, sunColor->g, sunColor->b});
    if (ambient) shader->setUniform("uAmbient", Point3F{ambient->r, ambient->g, ambient->b});

    auto* terrainSettings = Engine::instance().script().ts();
    auto terrainStrength = [&](const char* key, float fallback, float minimum, float maximum) {
        if (!terrainSettings) return fallback;
        const auto value = terrainSettings->getGlobal(key);
        if (value.toString().empty()) return fallback;
        const float strength = value.toFloat();
        return std::isfinite(strength) ? std::clamp(strength, minimum, maximum) : fallback;
    };
    shader->setUniform("uModernLighting", (int32_t)(modernSky != nullptr));
    shader->setUniform("uCloudShadowMap", (int32_t)12);
    float shadowStrength = 0.0f;
    if (modernSky) {
        const Sky& sky = *modernSky;
        shader->setUniform("uSkyFillTint", Point3F{sky.fogColor.r, sky.fogColor.g, sky.fogColor.b});
        shader->setUniform("uHorizonAtmosphere", terrainStrength("$pref::Torch::HorizonAtmosphere", 0.5f, 0.0f, 1.0f));
        const auto& game = Engine::instance().game();
        const double weatherTime = game.gameTime();
        const double scrollTime = ModernLighting::sceneSeconds(game.isDemoPlaying(),
            game.isLiveClient(), game.gameTime(), game.getDemoTime());
        if (lightDir && sky.prefSkyOn && sky.prefCloudsOn && sky.cloudLayersVisible) {
            for (size_t i = 0; i < sky.cloudLayers.size() && (int)i < sky.prefCloudLayers; ++i) {
                const auto& layer = sky.cloudLayers[i];
                if (!layer.texture.loaded) continue;
                const auto projection = ModernLighting::cloudProjection(
                    *lightDir, sky.windX, sky.windY, layer.speed, layer.height,
                    sky.visibleDistance, terrainTop, sky.cloudOpacity(weatherTime), scrollTime);
                if (projection.strength <= 0.0f) continue;
                glActiveTexture(GL_TEXTURE12);
                glBindTexture(GL_TEXTURE_2D, layer.texture.id);
                shader->setUniform("uCloudShadowProjection", projection.plane);
                shader->setUniform("uCloudShadowOffset", projection.offset);
                shadowStrength = projection.strength;
                break;  // The first visible layer gives a single-tap shadow.
            }
        }
    }
    shader->setUniform("uCloudShadowStrength", shadowStrength * terrainStrength("$pref::Torch::CloudShadowStrength", 0.5f, 0.0f, 1.0f) * 2.0f);

    if (modernSky) prepareModernSurfaceAtlas();
    if (modernSky && modernSurfaceAtlas.loaded) modernSurfaceAtlas.bind(14);
    shader->setUniform("uSurfaceAtlas", (int32_t)14);
    shader->setUniform("uSurfaceMask", (int32_t)(modernSky && modernSurfaceAtlas.loaded ? modernSurfaceMask : 0));
    int snowKinds = 0;
    if (modernSky) for (size_t i = 0; i < detailTerrainSnowKinds.size() && i < 6; ++i)
        snowKinds |= (detailTerrainSnowKinds[i] & 3) << (2 * i);
    shader->setUniform("uTerrainSnowKinds", (int32_t)snowKinds);
    const bool useTerrainMacroNormal = modernSky && terrainMacroNormal.loaded;
    // Keep the macro normal off unit 5, which is reserved for the shadow
    // sampler. WebGL rejects draws when sampler2D and sampler2DShadow share
    // a texture unit even if both samplers are active in one program.
    if (useTerrainMacroNormal) terrainMacroNormal.bind(10);
    shader->setUniform("uTerrainMacroNormal", (int32_t)10);
    shader->setUniform("uUseTerrainMacroNormal", (int32_t)useTerrainMacroNormal);
    shader->setUniform("uTerrainNormalStrength", terrainStrength("$pref::Torch::TerrainNormalStrength", 1.0f, 0.0f, 2.0f));
    shader->setUniform("uTerrainParallaxStrength", terrainStrength("$pref::Torch::TerrainParallaxStrength", 0.5f, 0.0f, 2.0f));
    shader->setUniform("uTerrainDetailStrength", terrainStrength("$pref::Torch::TerrainDetailStrength", 0.5f, 0.0f, 1.0f));
    shader->setUniform("uTerrainCrackStrength", terrainStrength("$pref::Torch::TerrainCrackStrength", 0.5f, 0.0f, 2.0f));
    shader->setUniform("uTerrainMacroNormalStrength", terrainStrength("$pref::Torch::TerrainMacroNormalStrength", 1.0f, 0.0f, 2.0f));
    shader->setUniform("uTerrainMacroNormalTiling", terrainStrength("$pref::Torch::TerrainMacroNormalTiling", 4.0f, 0.25f, 16.0f));
    shader->setUniform("uTerrainStockReach", terrainStrength("$pref::Torch::TerrainStockReach", 1.0f, 0.25f, 4.0f));
    shader->setUniform("uTerrainStockStart", terrainStrength("$pref::Torch::TerrainStockStart", 0.0f, 0.0f, 0.9f));
    shader->setUniform("uTerrainReliefReach", terrainStrength("$pref::Torch::TerrainReliefReach", 40.0f, 8.0f, 160.0f));
    shader->setUniform("uTerrainReliefStart", terrainStrength("$pref::Torch::TerrainReliefStart", 0.25f, 0.0f, 0.9f));
    shader->setUniform("uTerrainWorldSpan", (float)size * squareSize);
    auto* terrainScript = Engine::instance().script().ts();
    int terrainView = terrainScript
        ? std::clamp((int)terrainScript->getGlobal("$pref::Torch::TerrainMapView").toFloat(), 0, 8) : 0;
    if (!modernSky && terrainView > 2) terrainView = 0;
    shader->setUniform("uTerrainMapView", (int32_t)terrainView);

    if (splatMap.loaded) splatMap.bind(0);
    if (splatMap2.loaded) splatMap2.bind(7);
    if (detailTextures.size() >= 1 && detailTextures[0].loaded) detailTextures[0].bind(1);
    if (detailTextures.size() >= 2 && detailTextures[1].loaded) detailTextures[1].bind(2);
    if (detailTextures.size() >= 3 && detailTextures[2].loaded) detailTextures[2].bind(3);
    if (detailTextures.size() >= 4 && detailTextures[3].loaded) detailTextures[3].bind(4);
    if (detailTextures.size() >= 5 && detailTextures[4].loaded) detailTextures[4].bind(8);
    if (detailTextures.size() >= 6 && detailTextures[5].loaded) detailTextures[5].bind(9);
    shader->setUniform("uSplatMap", (int32_t)0);
    shader->setUniform("uSplatMap2", (int32_t)7);
    shader->setUniform("uUseSplatMap2", (int32_t)(splatMap2.loaded ? 1 : 0));
    shader->setUniform("uDetail0", (int32_t)1);
    shader->setUniform("uDetail1", (int32_t)2);
    shader->setUniform("uDetail2", (int32_t)3);
    shader->setUniform("uDetail3", (int32_t)4);
    shader->setUniform("uDetail4", (int32_t)8);
    shader->setUniform("uDetail5", (int32_t)9);
    shader->setUniform("uUseOverlayDetail", (int32_t)(overlayDetailTexture ? 1 : 0));
    if (overlayDetailTexture) {
        glActiveTexture(GL_TEXTURE11);
        glBindTexture(GL_TEXTURE_2D, overlayDetailTexture);
        glActiveTexture(GL_TEXTURE0);
        shader->setUniform("uOverlayDetail", (int32_t)11);
        shader->setUniform("uOverlayDetailTiling", Point3F{overlayDetailTiling[0], overlayDetailTiling[1], 0.0f});
        shader->setUniform("uSquareSize", squareSize);
        shader->setUniform("uViewportHeight", (float)Engine::instance().renderer().config().height);
    }
    const bool useOverlayNormal = modernSky && overlayDetailNormalMap.loaded;
    const bool useOverlayORM = modernSky && overlayDetailORMMap.loaded;
    if (useOverlayNormal) overlayDetailNormalMap.bind(15);
    if (useOverlayORM) overlayDetailORMMap.bind(13);
    shader->setUniform("uOverlayDetailNormal", (int32_t)15);
    shader->setUniform("uOverlayDetailORM", (int32_t)13);
    shader->setUniform("uUseOverlayDetailNormal", (int32_t)useOverlayNormal);
    shader->setUniform("uUseOverlayDetailORM", (int32_t)useOverlayORM);
    // Bind normal map if enabled and available
    if (Engine::instance().renderer().config().useNormalMap && normalTextures.size() >= 1 && normalTextures[0].loaded) {
        normalTextures[0].bind(10);
        shader->setUniform("uNormal0", (int32_t)10);
        shader->setUniform("uUseNormalMap", (int32_t)1);
    } else {
        shader->setUniform("uUseNormalMap", (int32_t)0);
    }

    if (lightmap.loaded) {
        lightmap.bind(6);
        shader->setUniform("uLightmap", (int32_t)6);
        shader->setUniform("uUseLightmap", (int32_t)1);
    } else {
        shader->setUniform("uUseLightmap", (int32_t)0);
    }

    // Use vertex color when no detail textures (procedural terrain)
    bool hasDetails = splatMap.loaded && detailTextures.size() >= 1 && detailTextures[0].loaded;
    shader->setUniform("uUseVertexColor", (int32_t)(hasDetails ? 0 : 1));

    // Each material texture spans 8 squares (32 repeats across a 256-square
    // block), as Tribes 2's blender lays them out (t2-mapper's TILING).
    float defaultTiling = ((float)size / 8.0f) * Engine::instance().renderer().config().detailScale;
    shader->setUniform("uDetailTiling", defaultTiling);
    shader->setUniform("uDetailTiling0", detailTilings[0] > 0 ? detailTilings[0] : defaultTiling);
    shader->setUniform("uDetailTiling1", detailTilings[1] > 0 ? detailTilings[1] : defaultTiling);
    shader->setUniform("uDetailTiling2", detailTilings[2] > 0 ? detailTilings[2] : defaultTiling);
    shader->setUniform("uDetailTiling3", detailTilings[3] > 0 ? detailTilings[3] : defaultTiling);
    shader->setUniform("uDetailTiling4", detailTilings[4] > 0 ? detailTilings[4] : defaultTiling);
    shader->setUniform("uDetailTiling5", detailTilings[5] > 0 ? detailTilings[5] : defaultTiling);

    // Z-flip in generateMesh reverses triangle winding order; disable culling
    glDisable(GL_CULL_FACE);


    auto& renderer = Engine::instance().renderer();
    MatrixF model;
    shader->setUniform("uProjection", renderer.projection);
    shader->setUniform("uView", renderer.view);
    shader->setUniform("uModel", model);
    shader->setUniform("uCamPos", cameraPos);
    // The terrain is rendered before the next shadow pass is configured. Keep
    // the sampler disabled when the current frame has no valid shadow map.
    shader->setUniform("uShadowStrength", renderer.shadowsActive ? 0.6f : 0.0f);
    shader->setUniform("uFogEnabled", (int32_t)(fogEnabled ? 1 : 0));
    const float effectiveFogStart = fogStart >= 0.0f ? fogStart : (fogDensity > 0.0f ? 1.0f / fogDensity : -1.0f);
    const float effectiveFogEnd = fogEnd > 0.0f ? fogEnd : renderer.config().farPlane;
    if (fogEnabled) {
        shader->setUniform("uFogColor", Point3F{fogColor.r, fogColor.g, fogColor.b});
        shader->setUniform("uFogDensity", fogDensity);
        shader->setUniform("uFogStart", effectiveFogStart);
        shader->setUniform("uFogEnd", effectiveFogEnd);
    }

    if (meshes.size() != 1 || renderTiles.empty()) {
        for (auto& mesh : meshes) mesh.render();
        return;
    }

    const MatrixF clip = renderer.projection * renderer.view;
    const TerrainClip::Frustum frustum(clip.m);
    // Adjacent visible ranges share a submission in index order. A view
    // which sees everything takes the original single-draw route.
    std::vector<GLsizei> counts;
    std::vector<const GLvoid*> offsets;
    counts.reserve(renderTiles.size());
    offsets.reserve(renderTiles.size());
    // Disable only for A/B diagnostics. The shaders and scene settings remain
    // identical on either side of the comparison.
    static const bool useFogTileCull = std::getenv("TORCH_NO_FOG_TILE_CULL") == nullptr;
    static const bool traceTileCull = std::getenv("TORCH_TRACE_TERRAIN_TILES") != nullptr;
    const double fogRadiusSq = TerrainClip::fogCullRadiusSquared(
        fogEnabled, effectiveFogStart, effectiveFogEnd);
    const float span = size * squareSize;
    for (int blockZ = repeatBlocks[2]; blockZ <= repeatBlocks[3]; ++blockZ)
    for (int blockX = repeatBlocks[0]; blockX <= repeatBlocks[1]; ++blockX) {
        const Point3F shift{blockX * span, 0, blockZ * span};
        model.m[0][3] = shift.x;
        model.m[2][3] = shift.z;
        shader->setUniform("uModel", model);
        counts.clear();
        offsets.clear();
        uint32_t previousEnd = 0;
        uint32_t indicesDrawn = 0;
        size_t visibleTiles = 0, fogTiles = 0;
        for (const auto& tile : renderTiles) {
            const Point3F lo{tile.lo.x + shift.x, tile.lo.y, tile.lo.z + shift.z};
            const Point3F hi{tile.hi.x + shift.x, tile.hi.y, tile.hi.z + shift.z};
            if (frustum.outside(lo, hi)) continue;
            ++visibleTiles;
            if ((useFogTileCull || traceTileCull) &&
                TerrainClip::outsideFog(cameraPos, lo, hi, fogRadiusSq)) {
                ++fogTiles;
                if (useFogTileCull) continue;
            }
            if (!counts.empty() && tile.firstIndex == previousEnd) {
                counts.back() += (GLsizei)tile.indexCount;
            } else {
                counts.push_back((GLsizei)tile.indexCount);
                offsets.push_back(reinterpret_cast<const GLvoid*>(
                    static_cast<uintptr_t>(tile.firstIndex) * sizeof(uint32_t)));
            }
            previousEnd = tile.firstIndex + tile.indexCount;
            indicesDrawn += tile.indexCount;
        }
        if (traceTileCull)
            Console::instance().printf(LogLevel::Info,
                "Terrain tiles at %.3fs: visible %zu, beyond fog %zu, fog %d (%.1f to %.1f), submitted %u indices",
                Engine::instance().game().getDemoTime(), visibleTiles, fogTiles,
                (int)fogEnabled, effectiveFogStart, effectiveFogEnd, indicesDrawn);
        if (counts.empty()) continue;
        auto& mesh = meshes.front();
        if (indicesDrawn == mesh.indices.size() || !glMultiDrawElements) {
            mesh.render();
            continue;
        }
        if (!mesh.uploaded) mesh.upload();
        glBindVertexArray(mesh.vao);
        glMultiDrawElements(GL_TRIANGLES, counts.data(), GL_UNSIGNED_INT, offsets.data(), (GLsizei)counts.size());
        ++meshDrawStats().draws;
    }

}

// Font
#include "render/font8x8.h"

bool Font::loadGFT(const uint8_t* data, size_t size) {
    destroy();
    // V12 GFT format: version(u32), fontHeight(u32), baseLine(u32), charCount(u32)
    if (!data || size < 16) return false;
    uint32_t ver, fontHeight, baseLineVal, count;
    memcpy(&ver, data, 4); memcpy(&fontHeight, data+4, 4); memcpy(&baseLineVal, data+8, 4); memcpy(&count, data+12, 4);
    (void)ver;
    if (count > 256) return false;
    // Per-char data: 9 bytes each: bitmapIndex(u16), xOffset(u8), yOffset(u8), width(u8), height(u8), xOrigin(s8), yOrigin(s8), xAdvance(u8)
    // Note: xOffset/yOffset = atlas position, xOrigin/yOrigin = bearings (V12 naming)
    uint32_t charDataOff = 16;
    uint32_t charDataSize = count * 9;
    size_t pngStartOff = charDataOff + charDataSize + 4; // 4 bytes for bitmapCount
    if (pngStartOff >= size) return false;
    // Read per-char metrics
    int asciiOff = 32;
    uint32_t maxW = 0;
    for (uint32_t i = 0; i < count && i + asciiOff < 256; i++) {
        const uint8_t* cd = data + charDataOff + i * 9;
        uint32_t ci = i + asciiOff;
        glyphs[ci].width = cd[4];
        glyphs[ci].height = cd[5];
        glyphs[ci].xOff = (int8_t)cd[6];   // bearing X
        glyphs[ci].yOff = (int8_t)cd[7];   // bearing Y
        glyphs[ci].xAdvance = cd[8];
        if (glyphs[ci].width > maxW) maxW = glyphs[ci].width;
    }
    charWidth = maxW > 0 ? maxW : (int32_t)fontHeight;
    charHeight = (int32_t)fontHeight;
    baseLine = (int32_t)baseLineVal;
    if (charHeight <= 0) charHeight = 12;
    if (baseLine <= 0) baseLine = charHeight;
    fontSize = (int32_t)fontHeight;
    proportional = true;


    // Skip bitmapCount (4 bytes) - always 1. PNG data follows immediately.
    const uint8_t* pngData = data + pngStartOff;
    size_t pngAvail = size - pngStartOff;
    if (pngAvail > (size_t)INT_MAX) return false;
    int infoW = 0, infoH = 0, infoChannels = 0;
    if (!stbi_info_from_memory(pngData, (int)pngAvail, &infoW, &infoH, &infoChannels) ||
        infoW <= 0 || infoH <= 0 || infoW > kMaxFontTextureDimension ||
        infoH > kMaxFontTextureDimension) return false;
    int tw, th, tc;
    // GFT atlases are single-channel grayscale where intensity == coverage.
    // Decode as 1 channel and expand to RGBA (white glyph, alpha = coverage)
    // so vColor * tex yields correctly anti-aliased glyphs with a transparent
    // background instead of opaque black boxes.
    unsigned char* pixels = stbi_load_from_memory(pngData, (int)pngAvail, &tw, &th, &tc, 1);
    if (!pixels) return false;
    texWidth = tw; texHeight = th;
    std::vector<uint8_t> rgba((size_t)tw * th * 4);
    for (size_t i = 0, n = (size_t)tw * th; i < n; i++) {
        rgba[i * 4 + 0] = 255;
        rgba[i * 4 + 1] = 255;
        rgba[i * 4 + 2] = 255;
        rgba[i * 4 + 3] = pixels[i];
    }
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    stbi_image_free(pixels);
    // Build UV coordinates for each char from the per-char position data
    for (uint32_t i = 0; i < count && i + asciiOff < 256; i++) {
        const uint8_t* cd = data + charDataOff + i * 9;
        uint32_t ci = i + asciiOff;
        uint8_t xo = cd[2], yo = cd[3];
        uint8_t gw = cd[4], gh = cd[5];
        if (gw == 0 || gh == 0) continue;
        float u0 = (float)xo / texWidth, v0 = (float)yo / texHeight;
        float u1 = (float)(xo + gw) / texWidth, v1 = (float)(yo + gh) / texHeight;
        charUV[ci][0] = u0; charUV[ci][1] = v0;
        charUV[ci][2] = u1; charUV[ci][3] = v1;
    }
    loaded = true;
    return true;
}

bool Font::loadDefault(int size) {
    if (size <= 0) size = 8;
    static const int cols = 16, rows = 16;
    int cw = size, ch = size;
    int tw = cols * cw, th = rows * ch;
    std::vector<uint8_t> pixels(tw * th * 4, 0);

    for (int i = 32; i <= 126; i++) {
        int idx = i - 32;
        int cx = (i % cols) * cw;
        int cy = (i / cols) * ch;
        for (int py = 0; py < ch && idx < 95; py++) {
            int srcRow = (size <= 8) ? py : py * 8 / size;
            uint8_t row = font8x8_basic[idx][srcRow];
            for (int px = 0; px < cw; px++) {
                int pi = ((cy + py) * tw + (cx + px)) * 4;
                int sx = (size <= 8) ? px : px * 8 / size;
                if (row & (0x80 >> sx)) {
                    pixels[pi + 0] = 255;
                    pixels[pi + 1] = 255;
                    pixels[pi + 2] = 255;
                    pixels[pi + 3] = 255;
                }
            }
        }
    }

    texWidth = tw;
    texHeight = th;
    charWidth = cw;
    charHeight = ch;
    proportional = false;

    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    float cw_f = 1.0f / cols, ch_f = 1.0f / rows;
    for (int i = 0; i < 256; i++) {
        int x = i % cols, y = i / cols;
        charUV[i][0] = x * cw_f;
        charUV[i][1] = y * ch_f;
        charUV[i][2] = (x + 1) * cw_f;
        charUV[i][3] = (y + 1) * ch_f;
    }

    // Initialize glyph metrics for all chars (monospace)
    for (int i = 0; i < 256; i++) {
        glyphs[i].width = cw;
        glyphs[i].height = ch;
        glyphs[i].xAdvance = cw;
    }

    loaded = true;
    return true;
}

bool Font::load(const uint8_t* data, size_t size) {
    // Load a bitmap font texture
    destroy();
    if (!data || size > (size_t)INT_MAX) return false;
    int infoW = 0, infoH = 0, infoChannels = 0;
    if (!stbi_info_from_memory(data, (int)size, &infoW, &infoH, &infoChannels) ||
        infoW <= 0 || infoH <= 0 || infoW > kMaxFontTextureDimension ||
        infoH > kMaxFontTextureDimension) return false;
    int w, h, channels;
    unsigned char* pixels = stbi_load_from_memory(data, (int)size, &w, &h, &channels, 4);
    if (!pixels) return false;

    texWidth = w;
    texHeight = h;
    charWidth = w / 16;
    charHeight = h / 16;

    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    stbi_image_free(pixels);

    // Build UV coordinates for each char
    float cw = 1.0f / 16.0f;
    float ch = 1.0f / 16.0f;
    for (int i = 0; i < 256; i++) {
        int cx = i % 16;
        int cy = i / 16;
        charUV[i][0] = cx * cw;
        charUV[i][1] = cy * ch;
        charUV[i][2] = (cx + 1) * cw;
        charUV[i][3] = (cy + 1) * ch;
    }

    loaded = true;
    return true;
}

void Font::destroy() {
    if (SDL_GL_GetCurrentContext()) {
        if (texture) glDeleteTextures(1, &texture);
        if (fontVAO) glDeleteVertexArrays(1, &fontVAO);
        if (fontVBO) glDeleteBuffers(1, &fontVBO);
        if (fontEBO) glDeleteBuffers(1, &fontEBO);
    }
    texture = fontVAO = fontVBO = fontEBO = 0;
    loaded = false;
}

void DTSShape::destroy() {
    if (interiorLighting.probes.visibility) glDeleteTextures(1, &interiorLighting.probes.visibility);
    for (auto& mode : interiorLighting.probes.directions)
        for (auto& texture : mode) if (texture) glDeleteTextures(1, &texture);
    interiorLighting.probes = {};
    for (auto& mesh : meshes) mesh.destroy();
    for (auto& texture : materialTextures) texture.destroy();
    for (auto& texture : materialNormalMaps) texture.destroy();
    for (auto& texture : materialModernBaseColorMaps) texture.destroy();
    for (auto& texture : materialRoughnessMaps) texture.destroy();
    for (auto& texture : materialORMMaps) texture.destroy();
    for (auto& texture : materialWeatheringMaps) texture.destroy();
    for (auto& texture : lightmaps) texture.destroy();
    meshes.clear();
    materialTextures.clear();
    materialNormalMaps.clear();
    materialModernBaseColorMaps.clear();
    materialRoughnessMaps.clear();
    materialORMMaps.clear();
    materialWeatheringMaps.clear();
    materialRoughnessGreenChannel.clear();
    materialCompanionMapsLoaded = false;
    materialSlots.clear();
    lightmaps.clear();
    interiorPlanes.clear();
    interiorBSP.clear();
    interiorPortals.clear();
    interiorSurfaces.clear();
    interiorZoneNeighbors.clear();
    collisionVerts.clear();
    collisionIndices.clear();
    cloakTextureOverride = nullptr;
    nativeDTS = false;
    isInterior = false;
    hasDIFRockEdges = false;
    difRockNormalsEnabled = false;
    difRockNormalsAngle = -1.0f;
    loaded = false;
}

void DTSShape::refreshMaterialCompanionMaps(size_t slot) {
    if (!materialCompanionMapsLoaded) return;
    if (slot >= materialTextures.size()) return;
    if (materialNormalMaps.size() < materialTextures.size()) materialNormalMaps.resize(materialTextures.size());
    if (materialModernBaseColorMaps.size() < materialTextures.size()) materialModernBaseColorMaps.resize(materialTextures.size());
    if (materialRoughnessMaps.size() < materialTextures.size()) materialRoughnessMaps.resize(materialTextures.size());
    if (materialORMMaps.size() < materialTextures.size()) materialORMMaps.resize(materialTextures.size());
    if (materialWeatheringMaps.size() < materialTextures.size()) materialWeatheringMaps.resize(materialTextures.size());
    if (materialRoughnessGreenChannel.size() < materialTextures.size()) materialRoughnessGreenChannel.resize(materialTextures.size(), false);
    if (materialRoughness.size() < materialTextures.size()) materialRoughness.resize(materialTextures.size(), 0.5f);
    if (SDL_GL_GetCurrentContext()) {
        materialNormalMaps[slot].destroy();
        materialModernBaseColorMaps[slot].destroy();
        materialRoughnessMaps[slot].destroy();
        materialORMMaps[slot].destroy();
        materialWeatheringMaps[slot].destroy();
    }
    materialRoughnessGreenChannel[slot] = false;
    const auto& source = materialTextures[slot].resolvedAssetPath;
    if (source.empty()) return;
    auto& fs = Engine::instance().fs();
    Renderer::loadTextureCompanionAsset(fs, source, "normal", materialNormalMaps[slot]);
    Renderer::loadTextureCompanionAsset(fs, source, "basecolor", materialModernBaseColorMaps[slot]);
    Renderer::loadTextureCompanionAsset(fs, source, "roughness", materialRoughnessMaps[slot]);
    Renderer::loadTextureCompanionAsset(fs, source, "orm", materialORMMaps[slot]);
    std::string profileText;
    if (Renderer::readTextureRenderProfile(fs, source, profileText)) {
        try {
            const auto profile = won::Json::parse(profileText);
            const auto* role = profile.find("treePaint");
            const auto* atlas = profile.find("canopyAtlas");
            if (role && role->isString()) {
                const auto& value = role->asString();
                const bool leaf = value == "foliage" || value == "crown" || value == "twigs" || value == "plant";
                if (value == "bark") materialRoughness[slot] = 0.97f;
                else if (leaf)
                    materialRoughness[slot] = 0.94f;
                else if (value == "wood") materialRoughness[slot] = 0.92f;
                if (value == "wood" && materialRoughnessMaps[slot].loaded) {
                    // MapGenius Oldwood packs displacement, perceptual
                    // roughness, and cavity into RGB respectively.
                    materialRoughnessGreenChannel[slot] = true;
                    if (materialNormalMaps[slot].loaded)
                        Renderer::loadTextureCompanionAsset(fs, source, "weathering", materialWeatheringMaps[slot]);
                }
                // Prefer UV-matched per-paint maps; use the shared atlas only
                // when this material has no local baked surface companion.
                if (leaf) {
                    Texture leafRelief;
                    if (Renderer::loadTextureCompanionAsset(fs, source, "relief", leafRelief)) {
                        materialNormalMaps[slot].destroy();
                        materialNormalMaps[slot] = std::move(leafRelief);
                    }
                }
                if (leaf && !materialModernBaseColorMaps[slot].loaded)
                    Renderer::loadTextureCompanionAsset(fs, source, "canopy", materialModernBaseColorMaps[slot]);
                // `canopyAtlas` is authored for the replacement modern shape's
                // UV layout. Legacy DTS keeps the per-material crops above.
                if (leaf && !nativeDTS && atlas && atlas->isString() && !atlas->asString().empty()) {
                    const std::string atlasPath = atlas->asString();
                    if (!materialModernBaseColorMaps[slot].loaded)
                        Renderer::loadTextureAsset(fs, (atlasPath + ".webp").c_str(),
                                                   materialModernBaseColorMaps[slot]);
                    if (!materialNormalMaps[slot].loaded)
                        Renderer::loadTextureCompanionAsset(fs, source, "canopy-relief", materialNormalMaps[slot]);
                    if (!materialNormalMaps[slot].loaded)
                        Renderer::loadTextureAsset(fs, (atlasPath + "-relief.webp").c_str(), materialNormalMaps[slot]);
                }
            }
        } catch (...) {}
    }
}

void DTSShape::loadMaterialCompanionMaps() {
    if (materialCompanionMapsLoaded || !Renderer::useModernMaterialMaps()) return;
    materialNormalMaps.resize(materialTextures.size());
    materialModernBaseColorMaps.resize(materialTextures.size());
    materialRoughnessMaps.resize(materialTextures.size());
    materialORMMaps.resize(materialTextures.size());
    materialWeatheringMaps.resize(materialTextures.size());
    materialRoughnessGreenChannel.resize(materialTextures.size(), false);
    materialCompanionMapsLoaded = true;
    for (size_t i = 0; i < materialTextures.size(); ++i) refreshMaterialCompanionMaps(i);
}

void Font::render(const char* text, float x, float y, const ColorF& color, float scale, bool exactColor, int maxChars) {
    if (!loaded || !text) return;
    scale *= defaultScale;
    // Honor the requested color exactly. T2 profiles pair dark font colors
    // (e.g. ShellButtonProfile "8 19 6") with light skin backgrounds, so no
    // brightness clamping — the old clamp also turned black text into solid
    // boxes when combined with the atlas alpha bug.
    ColorF col = color;
    if (maxChars < 0) maxChars = 2147483647;

    // Flush any pending sprite batch before we bind our own shader/projection
    Engine::instance().renderer().flushSpriteBatch();

    auto* shader = ShaderManager::getSpriteShader();
    if (!shader || !shader->loaded) return;
    shader->bind();

    auto& eng = Engine::instance();
    GLboolean depthWasOn = glIsEnabled(GL_DEPTH_TEST);
    GLboolean blendWasOn = glIsEnabled(GL_BLEND);
    GLboolean cullWasOn = glIsEnabled(GL_CULL_FACE);
    GLboolean depthWriteWasOn = GL_TRUE;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depthWriteWasOn);
    GLint blendSrcRGB, blendDstRGB, blendSrcAlpha, blendDstAlpha;
    glGetIntegerv(GL_BLEND_SRC_RGB, &blendSrcRGB);
    glGetIntegerv(GL_BLEND_DST_RGB, &blendDstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &blendSrcAlpha);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &blendDstAlpha);

    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    // Use the active 2D projection. GUI dialogs intentionally render in a
    // logical 640x480 canvas even when the window is larger; rebuilding this
    // matrix from the physical window size misaligns every glyph.
    shader->setUniform("uProjection", eng.renderer().projection);
    shader->setUniform("uView", eng.renderer().view);
    shader->setUniform("uUseTexture", int32_t(1));
    shader->setUniform("uTexture", 0);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture);

    float lh = charHeight * scale;
    bool prop = proportional;

    struct SpriteVert { float x, y, z; float u, v; float r, g, b, a; };
    std::vector<SpriteVert> verts;

    float penX = x;
    float penY = y;

    int ctr = 0;
    for (const char* p = text; *p; p++) {
        if (ctr >= maxChars) break;
        ctr++;
        unsigned char c = (unsigned char)*p;
        // Torque script strings can retain the carriage return from CRLF
        // files.  It is a line terminator, not a glyph; rendering it produces
        // a visible box and advances the text unexpectedly on Windows-authored
        // HUD and menu labels.
        if (c == '\r') continue;
        if (c == '\n') {
            penX = x;
            penY += lh;
            continue;
        }

        float gW = prop ? (float)glyphs[c].width * scale : lh;
        float gH = prop ? (float)glyphs[c].height * scale : lh;
        float gXOff = prop ? (float)glyphs[c].xOff * scale : 0;
        float gYOff = prop ? (float)(baseLine - glyphs[c].yOff) * scale : 0;
        float adv = prop ? (float)glyphs[c].xAdvance * scale : lh;

        // T2 blits glyphs on whole pixels. The atlas is point-sampled, so a
        // fractional origin (centered labels, scaled advances) duplicates or
        // drops texel columns and makes the text look blocky and uneven.
        float l = std::floor(penX + gXOff + 0.5f), r2 = l + gW;
        float t = std::floor(penY + gYOff + 0.5f), b2 = t + gH;
        float ra = col.r, ga = col.g, ba = col.b, aa = col.a;

        float u0 = charUV[c][0], v0 = charUV[c][1];
        float u1 = charUV[c][2], v1 = charUV[c][3];

        // 6 vertices per glyph (2 triangles, no index buffer)
        verts.push_back({l, t, 0, u0, v0, ra, ga, ba, aa});
        verts.push_back({r2, t, 0, u1, v0, ra, ga, ba, aa});
        verts.push_back({l, b2, 0, u0, v1, ra, ga, ba, aa});
        verts.push_back({r2, t, 0, u1, v0, ra, ga, ba, aa});
        verts.push_back({r2, b2, 0, u1, v1, ra, ga, ba, aa});
        verts.push_back({l, b2, 0, u0, v1, ra, ga, ba, aa});
        penX += adv;
    }

    if (verts.empty()) {
        if (depthWasOn) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
        if (blendWasOn) glEnable(GL_BLEND); else glDisable(GL_BLEND);
        if (cullWasOn) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
        glDepthMask(depthWriteWasOn);
        glBlendFuncSeparate((GLenum)blendSrcRGB, (GLenum)blendDstRGB,
                            (GLenum)blendSrcAlpha, (GLenum)blendDstAlpha);
        return;
    }

    if (!fontVAO) {
        glGenVertexArrays(1, &fontVAO);
        glGenBuffers(1, &fontVBO);
        glBindVertexArray(fontVAO);
        glBindBuffer(GL_ARRAY_BUFFER, fontVBO);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(SpriteVert), (void*)0);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(SpriteVert), (void*)(3*sizeof(float)));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(SpriteVert), (void*)(5*sizeof(float)));
        glEnableVertexAttribArray(2);
    }

    glBindVertexArray(fontVAO);
    glBindBuffer(GL_ARRAY_BUFFER, fontVBO);
    glBufferData(GL_ARRAY_BUFFER, verts.size() * sizeof(SpriteVert), verts.data(), GL_DYNAMIC_DRAW);

    glDisable(GL_CULL_FACE);
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)verts.size());
    if (depthWasOn) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (blendWasOn) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    if (cullWasOn) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    glDepthMask(depthWriteWasOn);
    glBlendFuncSeparate((GLenum)blendSrcRGB, (GLenum)blendDstRGB,
                        (GLenum)blendSrcAlpha, (GLenum)blendDstAlpha);
}

Point2F Font::measure(const char* text, float scale) {
    // Null text is used by optional HUD labels; it must measure as empty
    // rather than returning indeterminate coordinates.
    Point2F result{0.0f, 0.0f};
    if (!text) return result;
    scale *= defaultScale;
    float lineWidth = 0.0f;
    int lines = 1;
    for (const char* p = text; *p; ++p) {
        // Ignore the CR half of CRLF text, matching render() and preventing a
        // Windows-authored label from measuring wider than it is drawn.
        if (*p == '\r') continue;
        if (*p == '\n') {
            result.x = std::max(result.x, lineWidth);
            lineWidth = 0.0f;
            ++lines;
            continue;
        }
        const float advance = proportional
            ? (float)glyphs[(unsigned char)*p].xAdvance
            : (float)charWidth;
        lineWidth += advance * scale;
    }
    result.x = std::max(result.x, lineWidth);
    result.y = charHeight * scale * lines;
    return result;
}

// Sky
void Sky::reset() {
    if (SDL_GL_GetCurrentContext()) {
        if (cubemap) glDeleteTextures(1, &cubemap);
        if (vao) glDeleteVertexArrays(1, &vao);
        if (vbo) glDeleteBuffers(1, &vbo);
        for (auto& layer : cloudLayers) {
            if (layer.vao) glDeleteVertexArrays(1, &layer.vao);
            if (layer.vbo) glDeleteBuffers(1, &layer.vbo);
            if (layer.ebo) glDeleteBuffers(1, &layer.ebo);
        }
        emap.destroy();
        for (auto& layer : cloudLayers) {
            layer.texture.destroy();
            layer.shapeMap.destroy();
        }
    }
    cubemap = vao = vbo = 0;
    emap = {};
    cloudLayers.clear();
    windX = windY = 0.0f;
    fogVolumes.clear();
    skyPaintCurve = {0.18f, 0.0f, 0.0f, 0.0f};
    skyAllowsSyntheticSun = false;
    skyHorizonMean = skyHorizonEast = skyHorizonNorth = {};
    stormFogOn=false;
    stormFogTransition=false;
    realFogEnabled=0;
    realFogMax=realFogMin=realFogSpeed=0.0f;
    realFogState.clear();
    loaded = false;
}

void Sky::setRealFog(int32_t value,float max,float min,float speed) {
    if (realFogEnabled==value&&realFogMax==max&&realFogMin==min&&realFogSpeed==speed&&
        realFogState.size()==fogVolumes.size()) return;
    realFogEnabled=value;
    realFogMax=max;
    realFogMin=min;
    realFogSpeed=speed;
    realFogState.assign(fogVolumes.size(),{});
    if (!realFogEnabled) return;
    const int count=(int)fogVolumes.size();
    for (int i=0;i<count;++i) {
        auto& state=realFogState[(size_t)i];
        state.lastPercentage=max;
        state.endPercentage=min;
        const float remaining=(float)(count-i);
        state.speed=-(remaining*remaining)*speed;
    }
    if (count>1) std::swap(realFogState[0].speed,realFogState[1].speed);
}

void Sky::updateRealFog() {
    if (!realFogEnabled||!stormFogOn||!fogVolumesVisible) return;
    if (realFogState.size()!=fogVolumes.size()) setRealFog(realFogEnabled,realFogMax,realFogMin,realFogSpeed);
    for (size_t i=0;i<fogVolumes.size();++i) {
        auto& state=realFogState[i];
        auto& volume=fogVolumes[i];
        volume.percentage+=state.speed;
        if ((state.speed<0.0f&&volume.percentage<=state.endPercentage)||
            (state.speed>0.0f&&volume.percentage>=state.endPercentage)) {
            volume.percentage=state.endPercentage;
            std::swap(state.lastPercentage,state.endPercentage);
            state.speed=-state.speed;
        }
    }
    if (Engine::instance().hasGame()) {
        auto& worldFog=Engine::instance().game().world().fogVolumes;
        for (size_t i=0;i<std::min(worldFog.size(),fogVolumes.size());++i)
            worldFog[i].percentage=fogVolumes[i].percentage;
    }
}

static ColorF analyzeSkyPaint(const std::vector<uint8_t> facePixels[6],
                              const int faceW[6], const int faceH[6]) {
    constexpr int side = 24;
    for (int face = 0; face < 6; ++face)
        if (faceW[face] <= 0 || faceH[face] <= 0 ||
            facePixels[face].size() < (size_t)faceW[face] * faceH[face] * 4)
            return {0.18f, 0.0f, 0.0f, 0.0f};
    std::vector<float> luminance((size_t)side * side * 3);
    static constexpr int wallDmlFaces[4] = {1, 3, 0, 2}; // +X, -X, +Z, -Z
    auto sample = [&](int face, float u, float v, int channel) {
        const int w = faceW[face], h = faceH[face];
        const float x = std::clamp(u * w - 0.5f, 0.0f, (float)w - 1.0f);
        const float y = std::clamp(v * h - 0.5f, 0.0f, (float)h - 1.0f);
        const int x0 = (int)std::floor(x), y0 = (int)std::floor(y);
        const int x1 = std::min(x0 + 1, w - 1), y1 = std::min(y0 + 1, h - 1);
        const float tx = x - x0, ty = y - y0;
        auto at = [&](int px, int py) { return facePixels[face][((size_t)py * w + px) * 4 + channel] / 255.0f; };
        return (at(x0,y0) * (1.0f-tx) + at(x1,y0) * tx) * (1.0f-ty) +
               (at(x0,y1) * (1.0f-tx) + at(x1,y1) * tx) * ty;
    };
    static constexpr float weights[3] = {0.2126f, 0.7152f, 0.0722f};
    size_t out = 0;
    auto append = [&](int face, float u, float v) {
        float y = 0.0f;
        for (int c = 0; c < 3; ++c) {
            const float s = sample(face, u, v, c);
            const float linear = s <= 0.04045f ? s / 12.92f : std::pow((s + 0.055f) / 1.055f, 2.4f);
            y += weights[c] * linear;
        }
        luminance[out++] = y;
    };
    // MapGenius meters the top face and the upper half of each wall, avoiding
    // the artificial lower hemisphere and horizon band.
    for (int y = 0; y < side; ++y)
        for (int x = 0; x < side; ++x)
            append(4, (x + 0.5f) / side, (y + 0.5f) / side);
    for (int face : wallDmlFaces)
        for (int y = 0; y < side / 2; ++y)
            for (int x = 0; x < side; ++x)
                append(face, (x + 0.5f) / side, ((y + 0.5f) / side) * 0.5f);
    std::sort(luminance.begin(), luminance.end());
    const float middle = luminance[(size_t)(luminance.size() * 0.50f)];
    const float low = luminance[(size_t)(luminance.size() * 0.10f)];
    const float high = luminance[(size_t)(luminance.size() * 0.90f)];
    const float white = luminance[(size_t)(luminance.size() * 0.96f)];
    const float span = std::min(1.0f, (white - middle) / std::max(0.08f, middle));
    const float stops = span * std::min(0.7f, std::max(0.0f,
        std::log2(1.05f / std::max(0.001f, white))));
    const float subdued = 1.0f - std::min(1.0f, std::max(0.0f, (high - 0.24f) / 0.26f));
    const float shadowDepth = 1.0f - std::min(1.0f, low / std::max(0.001f, middle));
    return {std::max(0.025f, middle), std::min(1.0f, std::max(0.0f, (middle - 0.003f) / 0.107f)),
            subdued * shadowDepth, stops};
}

static float skyByteLinear(uint8_t byte) {
    const float s = byte / 255.0f;
    return s <= 0.04045f ? s / 12.92f : std::pow((s + 0.055f) / 1.055f, 2.4f);
}
static float skyLinearSrgb(float x) {
    x = std::max(0.0f, x);
    return x <= 0.0031308f ? 12.92f*x : 1.055f*std::pow(x, 1.0f/2.4f)-0.055f;
}
static void fitSkyHorizon(const std::vector<uint8_t> pixels[6], const int widths[6], const int heights[6],
                          Point3F& mean, Point3F& eastDelta, Point3F& northDelta) {
    float faceColors[4][3]{};
    static constexpr int dmlFaces[4] = {0, 2, 3, 1}; // north, south, west, east
    for (int f=0; f<4; ++f) {
        const int face=dmlFaces[f]; int count=0;
        if (widths[face]<=0 || heights[face]<=0 || pixels[face].empty()) return;
        for (int y=heights[face]/3; y<heights[face]/2-1; ++y)
            for (int x=0; x<widths[face]; ++x) {
                const size_t i=((size_t)y*widths[face]+x)*4;
                for (int c=0;c<3;++c) faceColors[f][c]+=skyByteLinear(pixels[face][i+c]);
                ++count;
            }
        if (!count) return;
        for (float& channel:faceColors[f]) channel/=count;
    }
    float* m=&mean.x; float* e=&eastDelta.x; float* n=&northDelta.x;
    for (int c=0;c<3;++c) {
        const float north=skyLinearSrgb(faceColors[0][c]);
        const float south=skyLinearSrgb(faceColors[1][c]);
        const float west=skyLinearSrgb(faceColors[2][c]);
        const float east=skyLinearSrgb(faceColors[3][c]);
        m[c]=0.25f*(north+south+west+east);
        e[c]=0.5f*(east-west);
        n[c]=0.5f*(north-south);
    }
}

// Avoid drawing a synthetic sun over a disc already present in the authored
// cubemap. Sample the upper hemisphere at a fixed resolution and look for a
// bright core with a darker compact surround.
static bool skyHasPaintedSun(const std::vector<uint8_t> facePixels[6],
                             const int faceW[6], const int faceH[6]) {
    constexpr int side = 96;
    static constexpr int faces[5] = {4, 0, 1, 2, 3};
    float image[side * side * 3]{};
    for (int f = 0; f < 5; ++f) {
        const int face = faces[f];
        if (faceW[face] <= 0 || faceH[face] <= 0 || facePixels[face].empty()) return true;
        const int rows = f == 0 ? side : side / 2;
        const int yOffset = f == 0 ? 0 : side + (f - 1) * (side / 2);
        for (int y = 0; y < rows; ++y) for (int x = 0; x < side; ++x) {
            const int sx = std::min(faceW[face] - 1, (int)((x + 0.5f) * faceW[face] / side));
            const float v = f == 0 ? (y + 0.5f) / side : (y + 0.5f) / side * 0.5f;
            const int sy = std::min(faceH[face] - 1, (int)(v * faceH[face]));
            const size_t src = ((size_t)sy * faceW[face] + sx) * 4;
            float luma = 0.0f;
            for (int c = 0; c < 3; ++c) {
                const float s = facePixels[face][src + c] / 255.0f;
                const float linear = s <= 0.04045f ? s / 12.92f : std::pow((s + 0.055f) / 1.055f, 2.4f);
                luma += linear * (c == 0 ? 0.2126f : c == 1 ? 0.7152f : 0.0722f);
            }
            image[(yOffset + y) * side + x] = luma;
        }
    }
    auto ringPeak = [&](int x, int y, int top, int bottom, int radius) {
        float peak = 0.0f; int count = 0;
        for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
            if (!dx && !dy) continue;
            const int xx = x + dx * radius, yy = y + dy * radius;
            if (xx < 0 || xx >= side || yy < top || yy >= bottom) continue;
            peak = std::max(peak, image[yy * side + xx]); ++count;
        }
        return count >= 5 ? peak : 1.0f;
    };
    for (int f = 0; f < 5; ++f) {
        const int top = f == 0 ? 0 : side + (f - 1) * (side / 2);
        const int bottom = top + (f == 0 ? side : side / 2);
        for (int y = top; y < bottom; ++y) for (int x = 0; x < side; ++x) {
            const float core = image[y * side + x];
            if (core >= 0.73f && ringPeak(x,y,top,bottom,2) < 0.76f*core &&
                (ringPeak(x,y,top,bottom,5) < 0.65f*core || ringPeak(x,y,top,bottom,8) < 0.65f*core)) return true;
        }
    }
    return false;
}

void Sky::load(const std::vector<std::string>& faces) {
    // Prepare the replacement before retiring the currently displayed sky.
    // Live material changes must not leave stale GPU textures or geometry.
    GLuint replacement = 0;
    glGenTextures(1, &replacement);
    if (!replacement) return;
    glBindTexture(GL_TEXTURE_CUBE_MAP, replacement);

    // Tribes 2 .dml sky lists are ordered F, R, B, L, T, D (front/right/back/
    // left/top/down).  This assignment matches the authoritative t2-mapper
    // reference (Sky.tsx): it maps the DML faces into the OpenGL cube faces via
    //  +X=dml[1], -X=dml[3], +Y=dml[4], -Y=dml[5], +Z=dml[0], -Z=dml[2].
    static const GLenum kCubemapFaceForDML[6] = {
        GL_TEXTURE_CUBE_MAP_POSITIVE_Z, // dml[0] front  -> +Z
        GL_TEXTURE_CUBE_MAP_POSITIVE_X, // dml[1] right  -> +X
        GL_TEXTURE_CUBE_MAP_NEGATIVE_Z, // dml[2] back   -> -Z
        GL_TEXTURE_CUBE_MAP_NEGATIVE_X, // dml[3] left   -> -X
        GL_TEXTURE_CUBE_MAP_POSITIVE_Y, // dml[4] top    -> +Y
        GL_TEXTURE_CUBE_MAP_NEGATIVE_Y, // dml[5] down   -> -Y
    };

    // A GL_TEXTURE_CUBE_MAP is only complete (sampleable) when all 6 faces share
    // the same resolution. T2's DML "down" face (e.g. desert/skies/dd2) is a tiny
    // 4x4 placeholder, which would otherwise make the whole cubemap incomplete and
    // sample as black. Decode every face, record the max size, then upscale any
    // smaller face (nearest-neighbor) before uploading.
    const int kMaxFaces = 6;
    std::vector<uint8_t> facePixels[kMaxFaces];
    int faceW[kMaxFaces] = {0}, faceH[kMaxFaces] = {0};
    bool faceLoaded[kMaxFaces] = {false};
    int maxSize = 0;
    GLint maxCubeSize = 0;
    glGetIntegerv(GL_MAX_CUBE_MAP_TEXTURE_SIZE, &maxCubeSize);
    const int maxFaceSize = std::min(4096, maxCubeSize > 0 ? maxCubeSize : 4096);

    for (int i = 0; i < kMaxFaces && i < (int)faces.size(); i++) {
        auto data = Engine::instance().fs().read(faces[i].c_str());
        if (!data.empty()) {
            int w = 0, h = 0, ch = 0;
            unsigned char* pixels = nullptr;
            std::vector<uint8_t> bm8pixels;
            bool isBM8 = faces[i].size() >= 4 &&
                (faces[i].compare(faces[i].size() - 4, 4, ".bm8") == 0 ||
                 faces[i].compare(faces[i].size() - 4, 4, ".BM8") == 0);
            if (isBM8) {
                int32_t bw, bh;
                if (Texture::decodeBM8(data.data(), data.size(), bm8pixels, bw, bh)) {
                    pixels = bm8pixels.data();
                    w = bw; h = bh; ch = 4;
                }
            } else {
                pixels = stbi_load_from_memory(data.data(), (int)data.size(), &w, &h, &ch, 4);
            }
            if (pixels) {
                if (w <= 0 || h <= 0 || w > maxFaceSize || h > maxFaceSize) {
                    if (!isBM8) stbi_image_free(pixels);
                    continue;
                }
                faceW[i] = w; faceH[i] = h;
                facePixels[i].assign(pixels, pixels + (size_t)w * h * 4);
                faceLoaded[i] = true;
                if (w > maxSize) maxSize = w;
                if (h > maxSize) maxSize = h;
                if (!isBM8) stbi_image_free(pixels);
            }
        }
    }

    const ColorF replacementPaintCurve = analyzeSkyPaint(facePixels, faceW, faceH);
    Point3F replacementHorizonMean{}, replacementHorizonEast{}, replacementHorizonNorth{};
    fitSkyHorizon(facePixels, faceW, faceH, replacementHorizonMean,
                  replacementHorizonEast, replacementHorizonNorth);
    const bool replacementAllowsSun = replacementPaintCurve.g > 0.0f &&
                                      !skyHasPaintedSun(facePixels, faceW, faceH);
    for (int i = 0; i < kMaxFaces; i++) {
        int size = maxSize > 0 ? maxSize : 256;
        if (!faceLoaded[i]) {
            Console::instance().printf(LogLevel::Error,
                "Sky: required native sky face failed to load: %s",
                i < (int)faces.size() ? faces[i].c_str() : "(missing DML face)");
            glDeleteTextures(1, &replacement);
            return;
        }
        // Upscale small faces (e.g. the 4x4 down face) to cubemap-complete size.
        if (faceW[i] != size || faceH[i] != size) {
            const size_t scaledBytes = (size_t)size * (size_t)size * 4u;
            std::vector<uint8_t> scaled(scaledBytes);
            for (int y = 0; y < size; y++) {
                int sy = std::min((int)((int64_t)y * faceH[i] / size), faceH[i] - 1);
                for (int x = 0; x < size; x++) {
                    int sx = std::min((int)((int64_t)x * faceW[i] / size), faceW[i] - 1);
                    size_t src = ((size_t)sy * faceW[i] + sx) * 4;
                    size_t dst = ((size_t)y * size + x) * 4;
                    scaled[dst + 0] = facePixels[i][src + 0];
                    scaled[dst + 1] = facePixels[i][src + 1];
                    scaled[dst + 2] = facePixels[i][src + 2];
                    scaled[dst + 3] = facePixels[i][src + 3];
                }
            }
            glTexImage2D(kCubemapFaceForDML[i], 0, GL_RGBA, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, scaled.data());
        } else {
            glTexImage2D(kCubemapFaceForDML[i], 0, GL_RGBA, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, facePixels[i].data());
        }
    }

    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);

    if (cubemap) glDeleteTextures(1, &cubemap);
    cubemap = replacement;
    skyPaintCurve = replacementPaintCurve;
    skyAllowsSyntheticSun = replacementAllowsSun;
    skyHorizonMean = replacementHorizonMean;
    skyHorizonEast = replacementHorizonEast;
    skyHorizonNorth = replacementHorizonNorth;
    loaded = true;
    if (vao && vbo) return;

    // Skybox fullscreen triangle: covers the whole screen in NDC regardless of
    // FOV/aspect (the old unit cube only covered ~90 degrees of view and left
    // the periphery showing the clear color).
    float skyVerts[] = {
        -1.0f, -1.0f, 0.0f,
         3.0f, -1.0f, 0.0f,
        -1.0f,  3.0f, 0.0f,
    };

    if (!vao) glGenVertexArrays(1, &vao);
    if (!vbo) glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(skyVerts), skyVerts, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), 0);
    glEnableVertexAttribArray(0);
}

void Sky::render(const MatrixF& view, const MatrixF& proj, float cameraHeight, bool modernLighting,
                 int modernSkyMode, Point3F sunDirection, Point3F sunColor,
                 Point3F solarColor, Point2F solarRadii) {
    const double weatherTime=Engine::instance().hasGame()?Engine::instance().game().gameTime():0.0;
    if (stormFogTransition&&stormFogDuration>0.0&&weatherTime-stormFogStartTime>=stormFogDuration) {
        stormFogTransition=false;
        stormFogOn=false;
    }
    updateRealFog();
    auto* shader = ShaderManager::getSkyShader();
    if (!shader) return;
    shader->bind();

    GLint depthFunc;
    glGetIntegerv(GL_DEPTH_FUNC, &depthFunc);
    GLboolean blendWasOn = glIsEnabled(GL_BLEND);
    GLint blendSrcRGB, blendDstRGB, blendSrcAlpha, blendDstAlpha;
    glGetIntegerv(GL_BLEND_SRC_RGB, &blendSrcRGB);
    glGetIntegerv(GL_BLEND_DST_RGB, &blendDstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &blendSrcAlpha);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &blendDstAlpha);
    glDepthFunc(GL_LEQUAL);
    // Invert the full view-projection so the fullscreen skybox pass can recover
    // a per-pixel world-space ray that is independent of FOV and aspect ratio.
    MatrixF invVP = (proj * view).inverse();
    shader->setUniform("uInvViewProj", invVP);
    // Recover the camera position from the view matrix so sky sampling stays
    // rotationally stable when the camera moves across a large mission.
    shader->setUniform("uCameraPos", view.inverse().transform({0.0f, 0.0f, 0.0f}));

    // The native renderer still draws the solid sky when a requested DML face
    // is unavailable; do not leave the frame clear-color exposed.
    const bool drawCubemap = useSkyTextures && prefSkyOn && loaded && cubemap;
    auto* skySettings = Engine::instance().script().ts();
    float skyGain = 1.0f;
    if (skySettings) {
        const auto value = skySettings->getGlobal("$pref::Torch::SkyGain");
        if (!value.toString().empty() && std::isfinite(value.toFloat()))
            skyGain = std::clamp(value.toFloat(), 0.0f, 1.0f);
    }
    ColorF effectiveSkyCurve = skyPaintCurve;
    effectiveSkyCurve.g *= skyGain;
    shader->setUniform("uUseGradient", (int32_t)(drawCubemap ? 0 : 1));
    shader->setUniform("uModernSky", (int32_t)(modernLighting && drawCubemap && modernSkyMode >= 1));
    shader->setUniform("uLitClouds", (int32_t)(modernLighting && drawCubemap && modernSkyMode >= 2 && effectiveSkyCurve.g > 0.0f));
    shader->setUniform("uSkySunDir", sunDirection);
    shader->setUniform("uSkySunColor", sunColor);
    shader->setUniform("uSkyPaintCurve", effectiveSkyCurve);
    shader->setUniform("uSkyAllowSun", (int32_t)(skyAllowsSyntheticSun && modernLighting && drawCubemap && modernSkyMode >= 2));
    shader->setUniform("uSkySolarRadii", solarRadii);
    shader->setUniform("uSkySolarColor", solarColor);
    const auto& world = Engine::instance().game().world();
    shader->setUniform("uSkyHorizonMean", skyHorizonMean);
    shader->setUniform("uSkyHorizonEast", skyHorizonEast);
    shader->setUniform("uSkyHorizonNorth", skyHorizonNorth);
    float horizonStrength = 0.5f;
    if (skySettings) {
        const auto value = skySettings->getGlobal("$pref::Torch::HorizonAtmosphere");
        if (!value.toString().empty() && std::isfinite(value.toFloat()))
            horizonStrength = std::clamp(value.toFloat(), 0.0f, 1.0f);
    }
    shader->setUniform("uHorizonPaintStrength", modernLighting && drawCubemap && modernSkyMode >= 2
        ? horizonStrength * effectiveSkyCurve.g : 0.0f);
    solarAirTransmission = {1.0f, 1.0f, 1.0f};
    if (world.fog.enabled && effectiveSkyCurve.g > 0.0f && sunDirection.y > 0.0f && world.visibleDistance > 0.0f) {
        const float haze = 1.0f - std::clamp(world.fog.distance / world.visibleDistance, 0.0f, 1.0f);
        const float airMass = 1.0f / std::sqrt(0.0324f + sunDirection.y * sunDirection.y) - 1.0f / std::sqrt(1.0324f);
        const float depth = horizonStrength * effectiveSkyCurve.g * haze * std::min(1.0f, 400.0f / world.visibleDistance) *
                            (0.4f * std::max(0.0f, airMass));
        const Point3F paint{
            std::clamp(skyHorizonMean.x + skyHorizonEast.x*sunDirection.x + skyHorizonNorth.x*sunDirection.z,0.0f,1.0f),
            std::clamp(skyHorizonMean.y + skyHorizonEast.y*sunDirection.x + skyHorizonNorth.y*sunDirection.z,0.0f,1.0f),
            std::clamp(skyHorizonMean.z + skyHorizonEast.z*sunDirection.x + skyHorizonNorth.z*sunDirection.z,0.0f,1.0f)};
        const float peak=std::max({0.1f,paint.x,paint.y,paint.z});
        solarAirTransmission={std::exp(-depth*(1.7f-paint.x/peak)),
                              std::exp(-depth*(1.7f-paint.y/peak)),
                              std::exp(-depth*(1.7f-paint.z/peak))};
    }
    shader->setUniform("uSkySolarAirTransmission", solarAirTransmission);
    shader->setUniform("uGradTop", Point3F{solidColor.r, solidColor.g, solidColor.b});
    shader->setUniform("uGradBot", Point3F{solidColor.r, solidColor.g, solidColor.b});
    shader->setUniform("uFogColor", Point3F{fogColor.r, fogColor.g, fogColor.b});
    float fogTop = 0.0f;
    float fogVisibility = 0.0f;
    float fogPercentage = 1.0f;
    int lastVolume = -1;
    int firstVolume = -1;
    for (size_t i = 0; i < fogVolumes.size(); ++i) {
        const auto& volume = fogVolumes[i];
        if (fogVolumeIsUsable({volume.visibleDistance, volume.minHeight,
                               volume.maxHeight, volume.percentage})) {
            if (firstVolume < 0) firstVolume = (int)i;
            lastVolume = (int)i;
            fogTop = std::max(fogTop, volume.maxHeight);
        }
    }
    if (lastVolume >= 0) {
        // Sky::calcPoints: the last volume's visibility, reduced by every
        // denser volume before it (each against the last volume's own
        // visibility, not the running value).
        const float lastVisibility = fogVolumes[lastVolume].visibleDistance;
        fogVisibility = lastVisibility;
        fogPercentage = fogVolumes[firstVolume].percentage;
        for (int i = 0; i < lastVolume; ++i) {
            const auto& volume = fogVolumes[i];
            if (!fogVolumeIsUsable({volume.visibleDistance, volume.minHeight,
                                    volume.maxHeight, volume.percentage}) ||
                volume.visibleDistance >= lastVisibility) continue;
            const float depthInVolume = cameraHeight < volume.minHeight
                ? volume.maxHeight - volume.minHeight
                : volume.maxHeight - cameraHeight;
            if (depthInVolume > 0.0f)
                fogVisibility -= lastVisibility * depthInVolume / volume.visibleDistance;
        }
    }
    if (!fogVolumesVisible) fogVisibility=0.0f;
    else fogPercentage*=stormFogOpacity(weatherTime);
    const float radius = 0.95f * visibleDistance / std::sqrt(3.0f);
    float h0 = 0.0f, h1 = 60.0f, a0 = 0.0f, a1 = 0.0f;
    const float depth = fogTop - cameraHeight;
    if (fogVisibility > 0.0f && depth > 0.0f) {
        const float cap = radius / std::sqrt(2.0f);
        if (fogVisibility <= depth) h0 = h1 = cap, a0 = a1 = 1.0f;
        else {
            const float side = std::sqrt(fogVisibility * fogVisibility - depth * depth);
            h0 = std::min(cap, radius * depth / side);
            h1 = std::min(cap, radius * depth / (fogVisibility * 0.2f));
            if (h1 < 60.0f) h1 = 60.0f;
            a0 = h0 / cap;
            // When both rings reach the sphere cap, V12 keeps the strip opaque
            // and derives the fan alpha from the saturation ray.
            if (h0 == cap && h1 == cap) {
                a0 = 1.0f;
                const float temp = ((radius * depth / side) - cap) * side / depth;
                a1 = temp <= radius ? temp / radius : 1.0f;
            }
        }
        h0 *= fogPercentage; h1 = std::max(60.0f, h1 * fogPercentage);
    }
    shader->setUniform("uFogBands", ColorF{h0, h1, a0, a1});
    shader->setUniform("uSkyRadius", radius);
    {
        float speed = 0.0f;
        if (auto* ts = Engine::instance().script().ts())
            speed = EyeCandy::skyRotationSpeed(ts->getGlobal("$pref::skyRotationSpeed").toString());
        rotation.advance(speed, Engine::instance().timer().now());
        shader->setUniform("uSkyRotation", Point2F{std::cos(rotation.angle), std::sin(rotation.angle)});
    }
    if (drawCubemap) {
        shader->setUniform("uSkybox", 0);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_CUBE_MAP, cubemap);
    }

    // Ensure VAO exists (create on first render if needed)
    if (!vao) {
        // Fullscreen triangle: covers the whole screen in NDC with 3 vertices,
        // unlike the old unit cube which only covered a ~90 degree FOV and left
        // the periphery showing the clear color.
        float skyVerts[] = {
            -1.0f, -1.0f, 0.0f,
             3.0f, -1.0f, 0.0f,
            -1.0f,  3.0f, 0.0f,
        };
        glGenVertexArrays(1, &vao);
        glGenBuffers(1, &vbo);
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(skyVerts), skyVerts, GL_STATIC_DRAW);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, 0);
        glEnableVertexAttribArray(0);
    }

    // A skybox must never be face-culled.
    GLboolean skyCullWasOn = glIsEnabled(GL_CULL_FACE);
    glDisable(GL_CULL_FACE);

    glBindVertexArray(vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    if (skyCullWasOn) glEnable(GL_CULL_FACE);

    // Cloud layers, drawn after the sky box in index order, camera-centred.
    const float cloudFade=cloudOpacity(weatherTime);
    if (cloudLayersVisible&&prefCloudsOn&&prefSkyOn&&prefCloudLayers>0&&cloudFade>0.0f&&!cloudLayers.empty()) {
        auto* cloudShader = ShaderManager::getCloudShader();
        if (cloudShader) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glDepthMask(GL_FALSE);
            glDisable(GL_CULL_FACE);
            cloudShader->bind();
            const Point3F cameraPosition = view.inverse().transform({0, 0, 0});
            MatrixF model;
            model.setTranslation(cameraPosition);
            cloudShader->setUniform("uMVP", proj * view * model);
            cloudShader->setUniform("uFogColor", Point3F{fogColor.r, fogColor.g, fogColor.b});
            cloudShader->setUniform("uFogBands", ColorF{h0, h1, a0, a1});
            cloudShader->setUniform("uSkyRadius", radius);
            cloudShader->setUniform("uCloudOpacity",cloudFade);
            const bool modernClouds = modernLighting && drawCubemap && modernSkyMode >= 1;
            cloudShader->setUniform("uModernSky", (int32_t)modernClouds);
            cloudShader->setUniform("uLitClouds", (int32_t)(modernClouds && modernSkyMode >= 2 && effectiveSkyCurve.g > 0.0f));
            cloudShader->setUniform("uCloudSunDir", sunDirection);
            cloudShader->setUniform("uCloudSunColor", sunColor);
            cloudShader->setUniform("uCloudPaintCurve", effectiveSkyCurve);
            cloudShader->setUniform("uCloudShapeMap", (int32_t)1);
            cloudShader->setUniform("uUpperCloudOpacity0", (int32_t)2);
            cloudShader->setUniform("uUpperCloudOpacity1", (int32_t)3);
            // Cloud::updateCoord: offset += wind x speed x (elapsed ms / 32),
            // wrapped to [0, 1).
            const auto& game = Engine::instance().game();
            const float scrollTime = modernLighting ? ModernLighting::sceneSeconds(game.isDemoPlaying(),
                game.isLiveClient(), game.gameTime(), game.getDemoTime()) : game.gameTime();
            const float ticks = scrollTime * 1000.0f / 32.0f;
            float windU = windY, windV = -windX;
            const float windLength = std::sqrt(windU * windU + windV * windV);
            if (windLength > 0.0f) { windU /= windLength; windV /= windLength; }
            else { windU = 1.0f; windV = 0.0f; }
            const float domeRadius = 0.95f * (visibleDistance > 0.0f ? visibleDistance : 500.0f);
            cloudShader->setUniform("uCloudDomeRadius", domeRadius);
            auto cloudOffset = [&](const CloudLayer& layer) {
                float u = windU * layer.speed * ticks, v = windV * layer.speed * ticks;
                u -= std::floor(u); v -= std::floor(v);
                return Point2F{u, v};
            };

            int cloudIndex = 0;
            for (auto& cloud : cloudLayers) {
                if (cloudIndex++ >= prefCloudLayers) break;
                if (!cloud.texture.loaded) continue;
                cloud.texture.bind(0);
                const bool hasShapeMap = cloud.shapeMap.loaded;
                if (hasShapeMap) cloud.shapeMap.bind(1);
                cloudShader->setUniform("uHasCloudShapeMap", (int32_t)hasShapeMap);
                int upperCount = 0;
                cloudShader->setUniform("uUpperCloudCount", (int32_t)0);
                for (auto& upper : cloudLayers) {
                    if (upper.height <= cloud.height || !upper.shapeMap.loaded || upperCount >= 2) continue;
                    const Point2F offset = cloudOffset(upper);
                    upper.shapeMap.bind(2 + upperCount);
                    cloudShader->setUniform(upperCount == 0 ? "uUpperCloudLayer0" : "uUpperCloudLayer1",
                        ColorF{upper.height - cloud.height, offset.x, offset.y, 0.0f});
                    ++upperCount;
                }
                cloudShader->setUniform("uUpperCloudCount", (int32_t)upperCount);
                if (!cloud.vao || cloud.builtRadius != domeRadius) {
                    // Torque layout: column along +Y, row along -X; Y-up here.
                    constexpr int Grid = 5;
                    const float step = domeRadius * 2.0f / (Grid - 1);
                    const float c = cloud.height, in = cloud.height - 0.05f, e = 0.05f;
                    const float heights[Grid * Grid] = {e, e, e, e, e,  e, in, in, in, e,  e, in, c, in, e,
                                                        e, in, in, in, e,  e, e, e, e, e};
                    Point3F pos[Grid * Grid];
                    for (int row = 0; row < Grid; ++row)
                        for (int col = 0; col < Grid; ++col) {
                            const int k = row * Grid + col;
                            pos[k] = Math::torquePointToYUp({domeRadius - row * step, -domeRadius + col * step,
                                                             domeRadius * heights[k]});
                        }
                    // Corners lie on the plane of their neighbours.
                    auto corner = [&](int at, int a, int b, int inner) {
                        const Point3F mid{pos[a].x + (pos[b].x - pos[a].x) * 0.5f,
                                          pos[a].y + (pos[b].y - pos[a].y) * 0.5f,
                                          pos[a].z + (pos[b].z - pos[a].z) * 0.5f};
                        pos[at] = {pos[inner].x + (mid.x - pos[inner].x) * 2.0f,
                                   pos[inner].y + (mid.y - pos[inner].y) * 2.0f,
                                   pos[inner].z + (mid.z - pos[inner].z) * 2.0f};
                    };
                    corner(0, 5, 1, 6); corner(4, 9, 3, 8); corner(20, 21, 15, 16); corner(24, 23, 19, 18);
                    std::vector<float> verts;
                    for (int row = 0; row < Grid; ++row)
                        for (int col = 0; col < Grid; ++col) {
                            const Point3F& p = pos[row * Grid + col];
                            float alpha = 1.3f - std::sqrt(p.x * p.x + p.z * p.z) / domeRadius;
                            if (alpha < 0.4f) alpha = 0.0f;
                            else if (alpha > 0.8f) alpha = 1.0f;
                            verts.insert(verts.end(), {p.x, p.y, p.z, (float)col, (float)row, alpha});
                        }
                    std::vector<uint32_t> indices;
                    for (int row = 0; row + 1 < Grid; ++row)
                        for (int col = 0; col + 1 < Grid; ++col) {
                            const uint32_t tl = row * Grid + col, tr = tl + 1, bl = tl + Grid, br = bl + 1;
                            indices.insert(indices.end(), {tl, bl, br, tl, br, tr});
                        }
                    if (!cloud.vao) {
                        glGenVertexArrays(1, &cloud.vao);
                        glGenBuffers(1, &cloud.vbo);
                        glGenBuffers(1, &cloud.ebo);
                    }
                    glBindVertexArray(cloud.vao);
                    glBindBuffer(GL_ARRAY_BUFFER, cloud.vbo);
                    glBufferData(GL_ARRAY_BUFFER, verts.size() * sizeof(float), verts.data(), GL_STATIC_DRAW);
                    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, cloud.ebo);
                    glBufferData(GL_ELEMENT_ARRAY_BUFFER, indices.size() * sizeof(uint32_t), indices.data(), GL_STATIC_DRAW);
                    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)0);
                    glEnableVertexAttribArray(0);
                    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)(3 * sizeof(float)));
                    glEnableVertexAttribArray(1);
                    glVertexAttribPointer(2, 1, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)(5 * sizeof(float)));
                    glEnableVertexAttribArray(2);
                    cloud.builtRadius = domeRadius;
                }
                const Point2F offset = cloudOffset(cloud);
                cloudShader->setUniform("uUVOffset", Point3F{offset.x, offset.y, 0.0f});
                cloud.texture.bind(0);
                cloudShader->setUniform("uTexture", (int32_t)0);
                glBindVertexArray(cloud.vao);
                glDrawElements(GL_TRIANGLES, 96, GL_UNSIGNED_INT, nullptr);
            }
            glBindVertexArray(0);
            glDepthMask(GL_TRUE);
            if (skyCullWasOn) glEnable(GL_CULL_FACE);
            if (blendWasOn) glEnable(GL_BLEND); else glDisable(GL_BLEND);
            glBlendFuncSeparate((GLenum)blendSrcRGB, (GLenum)blendDstRGB,
                                (GLenum)blendSrcAlpha, (GLenum)blendDstAlpha);
        }
    }

    glDepthFunc((GLenum)depthFunc);
}

bool DTSShape::loadGLB(const uint8_t* data, size_t size,
                       const std::vector<std::string>* sourceMaterialNames) {
    ::GLBMesh glb = ::loadGLB(data, size);
    if (glb.meshes.empty()) return false;
    if (sourceMaterialNames) {
        for (auto& material : glb.materials) {
            if (material.resourcePath.empty() && material.treeMaterial >= 0 &&
                (size_t)material.treeMaterial < sourceMaterialNames->size())
                material.resourcePath = (*sourceMaterialNames)[(size_t)material.treeMaterial];
        }
    }
    meshes = std::move(glb.meshes);
    if (!glb.treeDetails.empty()) {
        details.clear();
        for (auto& treeDetail : glb.treeDetails) {
            DetailLevel detail{};
            detail.size = treeDetail.size;
            detail.meshIndices = std::move(treeDetail.meshIndices);
            detail.meshIndex = detail.meshIndices.empty() ? 0 : detail.meshIndices.front();
            details.push_back(std::move(detail));
        }
        DTSDetail::smallestVisible(details, smallestVisibleSize, smallestVisibleDL);
    }
    // MapGenius tree GLBs replace a stock DTS draw but still need stable
    // shape-space bounds for canopy sway and culling.
    Point3F boundsMin{std::numeric_limits<float>::infinity(),
                      std::numeric_limits<float>::infinity(),
                      std::numeric_limits<float>::infinity()};
    Point3F boundsMax{-std::numeric_limits<float>::infinity(),
                      -std::numeric_limits<float>::infinity(),
                      -std::numeric_limits<float>::infinity()};
    for (const auto& mesh : meshes) {
        for (const auto& vertex : mesh.vertices) {
            const auto& p = vertex.pos;
            if (!(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z))) continue;
            boundsMin.x = std::min(boundsMin.x, p.x);
            boundsMin.y = std::min(boundsMin.y, p.y);
            boundsMin.z = std::min(boundsMin.z, p.z);
            boundsMax.x = std::max(boundsMax.x, p.x);
            boundsMax.y = std::max(boundsMax.y, p.y);
            boundsMax.z = std::max(boundsMax.z, p.z);
        }
    }
    hasHeaderBounds = std::isfinite(boundsMin.x) && std::isfinite(boundsMin.y) &&
                      std::isfinite(boundsMin.z) && std::isfinite(boundsMax.x) &&
                      std::isfinite(boundsMax.y) && std::isfinite(boundsMax.z);
    if (hasHeaderBounds) {
        headerBoundsMin = boundsMin;
        headerBoundsMax = boundsMax;
        shapeCenter = {(boundsMin.x + boundsMax.x) * 0.5f,
                       (boundsMin.y + boundsMax.y) * 0.5f,
                       (boundsMin.z + boundsMax.z) * 0.5f};
        shapeRadius = std::sqrt((boundsMax.x - shapeCenter.x) * (boundsMax.x - shapeCenter.x) +
                                (boundsMax.y - shapeCenter.y) * (boundsMax.y - shapeCenter.y) +
                                (boundsMax.z - shapeCenter.z) * (boundsMax.z - shapeCenter.z));
        boundsValid = false;
    }
    materialTextures = std::move(glb.textures);

    // ── Build material flags parallel to materialTextures ──
    // Each entry in materialTextures corresponds to a slot; map from GLB material index.
    std::vector<int> matToTex(glb.materials.size(), -1);
    materialFlags.clear();

    // For embedded textures, map material → existing texture index
    for (size_t i = 0; i < glb.materials.size(); i++) {
        if (i < materialTextures.size() && materialTextures[i].loaded) {
            matToTex[i] = (int)i;
        }
    }

    // Resolve textures from filesystem for materials with resource_path
    // but no embedded texture loaded (common for shapes)
    bool needsResolution = false;
    for (size_t i = 0; i < glb.materials.size(); i++) {
        if (!glb.materials[i].resourcePath.empty() && matToTex[i] < 0) {
            needsResolution = true;
            break;
        }
    }

    if (needsResolution) {
        auto& fs = Engine::instance().fs();

        for (size_t i = 0; i < glb.materials.size(); i++) {
            auto& mat = glb.materials[i];
            if (mat.resourcePath.empty() || matToTex[i] >= 0) continue;

            std::string texPath = mat.resourcePath;
            if (!texPath.starts_with("textures/")) texPath = "textures/" + texPath;
            Texture tex;
            if (Renderer::loadTextureAsset(fs, texPath.c_str(), tex)) {
                matToTex[i] = (int)materialTextures.size();
                materialTextures.push_back(std::move(tex));
            }
        }
    }

    // Store material names (resource paths) for skin override support
    materialNames.clear();
    for (auto& mat : glb.materials)
        materialNames.push_back(mat.resourcePath);

    // Embedded base-color images do not carry a filesystem path. Recover the
    // matching source asset name so its declarative profile and PBR sidecars
    // can still be discovered by the common companion loader.
    {
        auto& fs = Engine::instance().fs();
        for (size_t i = 0; i < glb.materials.size(); ++i) {
            const int textureIndex = i < matToTex.size() ? matToTex[i] : -1;
            const auto& resource = glb.materials[i].resourcePath;
            if (textureIndex < 0 || (size_t)textureIndex >= materialTextures.size() ||
                !materialTextures[(size_t)textureIndex].resolvedAssetPath.empty() || resource.empty()) continue;
            const std::string candidate = resource.starts_with("textures/") ? resource : "textures/" + resource;
            Texture resolved;
            if (Renderer::loadTextureAsset(fs, candidate.c_str(), resolved)) {
                materialTextures[(size_t)textureIndex].resolvedAssetPath = resolved.resolvedAssetPath;
                resolved.destroy();
            }
        }
    }

    // Finalize material flags — one per slot in materialTextures
    materialFlags.resize(materialTextures.size(), 0);
    materialMetallic.resize(materialTextures.size(), 0.0f);
    materialRoughness.resize(materialTextures.size(), 0.5f);
    for (size_t i = 0; i < glb.materials.size(); i++) {
        int ti = matToTex[i];
        if (ti >= 0 && ti < (int)materialFlags.size()) {
            materialFlags[ti] = glb.materials[i].flags;
            materialMetallic[ti] = glb.materials[i].metallic;
            materialRoughness[ti] = glb.materials[i].roughness;
        }
    }

    // Store all lightmaps from GLB
    lightmaps = std::move(glb.lightmaps);

    // Build per-material lightmap index (maps material → lightmaps[] entry, -1 if none)
    materialLightmapIndex.resize(glb.materials.size(), -1);
    for (size_t i = 0; i < glb.materials.size(); i++) {
        int ei = glb.materials[i].emissiveTextureIndex;
        if (ei >= 0 && ei < (int)lightmaps.size() && lightmaps[ei].loaded)
            materialLightmapIndex[i] = ei;
    }

    // Update mesh materialIndex
    for (auto& mesh : meshes) {
        if (mesh.materialIdx >= 0 && mesh.materialIdx < (int)matToTex.size()) {
            int newIdx = matToTex[mesh.materialIdx];
            if (newIdx >= 0) mesh.materialIndex = newIdx;
        }
    }

    // Copy animations from GLB
    animations = std::move(glb.animations);

    // GLB meshes are authored Y-up; no Z-up->Y-up conversion needed.
    upConvert = false;

    loadMaterialCompanionMaps();

    loaded = true;
    return true;
}

// DTS/DIF shape loader — parses Torque DTS binary or DIF interior format
bool DTSShape::load(const uint8_t* data, size_t size) {
    if (!data || size < 12) return false;
    // Companion GLBs are modern render replacements, not native Torque DTS
    // geometry. Clear a previous load's format state before attempting one.
    nativeDTS = false;
    hasDIFRockEdges = false;
    difRockNormalsEnabled = false;
    difRockNormalsAngle = -1.0f;

    // MapGenius modern shape companions are opt-in with modern lighting. Keep
    // the authored DTS as the source of names, collision, and classic draws;
    // the GLB is a render replacement only when it parses successfully.
    if (Renderer::useModernTreeAssets() && !name.empty()) {
        std::string source = name;
        for (char& c : source) if (c == '\\') c = '/';
        const size_t slash = source.find_last_of('/');
        const std::string leaf = source.substr(slash == std::string::npos ? 0 : slash + 1);
        const size_t dot = leaf.find_last_of('.');
        if (dot != std::string::npos && dot > 0 && leaf.substr(dot) == ".dts") {
            const std::string directory = slash == std::string::npos ? "" : source.substr(0, slash + 1);
            const std::string companion = directory + "@" + leaf + "/" + leaf.substr(0, dot) + ".glb";
            const auto bytes = Engine::instance().fs().read(companion.c_str());
            if (!bytes.empty()) {
                DTSLoadResult sourceShape = loadDTS(data, size, name.c_str());
                const auto sourceMaterialNames = sourceShape.materialNames;
                for (auto& texture : sourceShape.textures) texture.destroy();
                if (loadGLB(bytes.data(), bytes.size(), &sourceMaterialNames)) return true;
            }
        }
    }

    // DIF interiors: version 44 at offset 0 (or isInterior flag is set)
    uint32_t version = *(const uint32_t*)data;
    if (isInterior || version == 44) {
        const bool interiorRock = profileEnablesInteriorRock(name);
        const bool blendInteriorRock = profileBlendsInteriorRock(name);
        const bool skipGpu=!Engine::instance().hasRenderer()||!Engine::instance().renderer().isInitialized();
        DIFLoadResult difResult = loadDIF(data,size,name.c_str(),skipGpu,interiorRock);
        if (difResult.loaded) {
            meshes = std::move(difResult.meshes);
            materialTextures = std::move(difResult.textures);
            loadMaterialCompanionMaps();
            materialFlags = std::move(difResult.materialFlags);
            materialLightmapIndex = std::move(difResult.materialLightmapIndex);
            materialAlarmLightmapIndex = std::move(difResult.materialAlarmLightmapIndex);
            interiorLighting = std::move(difResult.lighting);
            lightmaps = std::move(difResult.lightmaps);
            materialNames = std::move(difResult.materialNames);
            hasDIFRockEdges = blendInteriorRock;
            difRockNormalsEnabled = false;
            difRockNormalsAngle = -1.0f;
            collisionVerts = std::move(difResult.hullCollisionVerts);
            collisionIndices = std::move(difResult.hullCollisionIndices);
            details = difResult.details;
            interiorPlanes.clear();
            for (const auto& plane : difResult.interiorPlanes)
                interiorPlanes.push_back({plane.normal, plane.d});
            interiorBSP.clear();
            for (const auto& node : difResult.interiorBSP)
                interiorBSP.push_back({node.planeIndex, node.frontIndex, node.backIndex});
            interiorPortals.clear();
            for (const auto& portal : difResult.interiorPortals)
                interiorPortals.push_back({portal.planeIndex, portal.zoneFront, portal.zoneBack, portal.vertices});
            interiorSurfaces.clear();
            for (const auto& surface : difResult.interiorSurfaces)
                interiorSurfaces.push_back({surface.planeIndex, surface.textureIndex, surface.flags,
                                            surface.zones, surface.vertices, surface.collisionOnly});
            interiorZoneNeighbors = std::move(difResult.interiorZoneNeighbors);
            isInterior = true;
            loaded = true;
            return true;
        }
    }

    // Try native DTS loading
    try {
    nativeDTS = false;
    DTSLoadResult dtsResult = loadDTS(data, size, name.c_str());
    if (dtsResult.loaded) {
        meshes = std::move(dtsResult.meshes);
        skins = std::move(dtsResult.skins);
        defaultTransforms = std::move(dtsResult.defaultTransforms);
        defaultLocalTransforms = std::move(dtsResult.defaultLocalTransforms);
        materialTextures = std::move(dtsResult.textures);
        loadMaterialCompanionMaps();
        materialFlags = std::move(dtsResult.materialFlags);
        materialReflectionAmount = std::move(dtsResult.materialReflectionAmount);
        lightmaps = std::move(dtsResult.lightmaps);
        materialLightmapIndex = std::move(dtsResult.materialLightmapIndex);
        materialNames = std::move(dtsResult.materialNames);
        materialSlots = std::move(dtsResult.materialSlots);
        details = dtsResult.details;
        animations = dtsResult.animations;
        nodes = dtsResult.nodes;
        objectStartMesh = std::move(dtsResult.objectStartMesh);
        objectNumMeshes = std::move(dtsResult.objectNumMeshes);
        meshTVerts = std::move(dtsResult.meshTVerts);
        objectDefaults.clear();
        for (const auto& state : dtsResult.objectDefaults)
            objectDefaults.push_back({state.vis, state.frame, state.matFrame});
        subShapeFirstNode = std::move(dtsResult.subShapeFirstNode);
        headerBoundsMin = dtsResult.boundsMin;
        headerBoundsMax = dtsResult.boundsMax;
        hasHeaderBounds = dtsResult.hasBounds;
        shapeRadius = dtsResult.radius;
        shapeCenter = dtsResult.center;
        // TSShape::init derives the smallest visible detail from the sizes.
        DTSDetail::smallestVisible(details, smallestVisibleSize, smallestVisibleDL);
        utilityDetails.clear();
        for (auto& utility : dtsResult.utilityDetails)
            utilityDetails.push_back({std::move(utility.name), std::move(utility.meshIndices)});
        iflMaterials.clear();
        for (const auto& ifl : dtsResult.iflMaterials) {
            IflMaterial material;
            material.name = ifl.name;
            material.materialSlot = ifl.materialSlot;
            std::vector<float> durations;
            Engine::instance().renderer().loadTextureFrames(ifl.name.c_str(), material.frames, durations);
            float total = 0.0f;
            for (size_t f = 0; f < material.frames.size(); ++f) {
                total += f < durations.size() ? durations[f] : 1.0f / 30.0f;
                material.offTimes.push_back(total);
            }
            iflMaterials.push_back(std::move(material));
        }

        if (details.empty()) {
            DTSShape::DetailLevel dl;
            dl.size = 1000.0f;
            dl.meshIndex = 0;
            details.push_back(dl);
        }

        // Native DTS data was canonicalized to the renderer basis by loadDTS.
        // No additional render-time axis conversion is needed.
        upConvert = false;
        nativeDTS = true;

        loaded = true;
        return true;
    }

    return false;
    } catch (const std::exception& e) {
        Console::instance().printf(LogLevel::Warn, "DTS: exception loading '%s': %s", name.c_str(), e.what());
        return false;
    } catch (...) {
        Console::instance().printf(LogLevel::Warn, "DTS: unknown exception loading '%s' - skipping", name.c_str());
        return false;
    }
}

int DTSShape::interiorZoneForPoint(const Point3F& point) const {
    if (interiorBSP.empty() || interiorPlanes.empty()) return -1;
    uint16_t node = 0;
    for (size_t steps = 0; steps <= interiorBSP.size(); steps++) {
        if (node >= interiorBSP.size()) return -1;
        const auto& bsp = interiorBSP[node];
        if (bsp.planeIndex >= interiorPlanes.size()) return -1;
        const auto& plane = interiorPlanes[bsp.planeIndex & 0x7FFF];
        float distance = plane.normal.x * point.x + plane.normal.y * point.y +
                         plane.normal.z * point.z + plane.d;
        if (bsp.planeIndex & 0x8000) distance = -distance;
        uint16_t child = distance >= 0.0f ? bsp.frontIndex : bsp.backIndex;
        if ((child & 0x8000) == 0) { node = child; continue; }
        if (child & 0x4000) return -1;
        return child & ~0xC000;
    }
    return -1;
}

void DTSShape::interiorVisibleZones(int zone, const Point3F& camera,
                                    const MatrixF& clipTransform,
                                    std::vector<bool>& visible) const {
    visible.assign(interiorZoneNeighbors.size(), false);
    if (zone < 0) {
        std::fill(visible.begin(), visible.end(), true);
        return;
    }
    if (zone >= (int)interiorZoneNeighbors.size()) return;
    struct ScreenRect { float left, bottom, right, top; };
    struct ClipPlane { Point3F normal; float d; };
    const ScreenRect fullScreen{-1.0f, -1.0f, 1.0f, 1.0f};
    struct PendingZone { uint16_t zone; ScreenRect rect; std::vector<ClipPlane> planes; };
    std::vector<PendingZone> pending{{(uint16_t)zone, fullScreen, {}}};
    std::vector<ScreenRect> zoneRects(interiorZoneNeighbors.size(), {1.0f, 1.0f, -1.0f, -1.0f});
    zoneRects[zone] = fullScreen;
    visible[zone] = true;

    auto portalRect = [&](const InteriorPortal& portal, ScreenRect& rect) {
        rect = {1.0f, 1.0f, -1.0f, -1.0f};
        for (const auto& point : portal.vertices) {
            const float x = clipTransform.m[0][0] * point.x + clipTransform.m[0][1] * point.y +
                             clipTransform.m[0][2] * point.z + clipTransform.m[0][3];
            const float y = clipTransform.m[1][0] * point.x + clipTransform.m[1][1] * point.y +
                             clipTransform.m[1][2] * point.z + clipTransform.m[1][3];
            const float w = clipTransform.m[3][0] * point.x + clipTransform.m[3][1] * point.y +
                            clipTransform.m[3][2] * point.z + clipTransform.m[3][3];
            if (w <= 0.0f) {
                rect = fullScreen;
                return true;
            }
            const float ndcX = x / w, ndcY = y / w;
            rect.left = std::min(rect.left, ndcX);
            rect.bottom = std::min(rect.bottom, ndcY);
            rect.right = std::max(rect.right, ndcX);
            rect.top = std::max(rect.top, ndcY);
        }
        return rect.left <= 1.0f && rect.right >= -1.0f &&
               rect.bottom <= 1.0f && rect.top >= -1.0f;
    };

    for (size_t i = 0; i < pending.size(); i++) {
        uint16_t current = pending[i].zone;
        const ScreenRect parentRect = pending[i].rect;
        const auto parentPlanes = pending[i].planes;
        for (uint16_t neighbor : interiorZoneNeighbors[current]) {
            bool portalInView = false;
            ScreenRect childRect{};
            std::vector<ClipPlane> childPlanes;
            for (const auto& portal : interiorPortals) {
                const bool matches = (portal.zoneFront == current && portal.zoneBack == neighbor) ||
                                     (portal.zoneBack == current && portal.zoneFront == neighbor);
                if (!matches) continue;
                if ((portal.planeIndex & 0x7FFF) < interiorPlanes.size() &&
                    !interiorPortalAllowsTraversal(
                        portal.planeIndex, portal.zoneFront, portal.zoneBack,
                        current, camera, interiorPlanes[portal.planeIndex & 0x7FFF]))
                    continue;
                bool outsideParentPlane = false;
                for (const auto& plane : parentPlanes) {
                    bool anyInside = false;
                    for (const auto& point : portal.vertices) {
                        if (plane.normal.x * point.x + plane.normal.y * point.y +
                            plane.normal.z * point.z + plane.d >= 0.0f) {
                            anyInside = true;
                            break;
                        }
                    }
                    if (!anyInside) {
                        outsideParentPlane = true;
                        break;
                    }
                }
                if (outsideParentPlane) break;
                portalInView = portalRect(portal, childRect);
                childRect.left = std::max(childRect.left, parentRect.left);
                childRect.bottom = std::max(childRect.bottom, parentRect.bottom);
                childRect.right = std::min(childRect.right, parentRect.right);
                childRect.top = std::min(childRect.top, parentRect.top);
                portalInView = portalInView && childRect.left <= childRect.right &&
                               childRect.bottom <= childRect.top;
                if (portalInView && portal.vertices.size() >= 3) {
                    childPlanes = parentPlanes;
                    Point3F center{0, 0, 0};
                    for (const auto& point : portal.vertices) {
                        center.x += point.x; center.y += point.y; center.z += point.z;
                    }
                    const float count = (float)portal.vertices.size();
                    center.x /= count; center.y /= count; center.z /= count;
                    for (size_t edge = 0; edge < portal.vertices.size(); edge++) {
                        const Point3F& a = portal.vertices[edge];
                        const Point3F& b = portal.vertices[(edge + 1) % portal.vertices.size()];
                        const Point3F va{a.x - camera.x, a.y - camera.y, a.z - camera.z};
                        const Point3F vb{b.x - camera.x, b.y - camera.y, b.z - camera.z};
                        Point3F normal{
                            va.y * vb.z - va.z * vb.y,
                            va.z * vb.x - va.x * vb.z,
                            va.x * vb.y - va.y * vb.x};
                        float d = -(normal.x * camera.x + normal.y * camera.y + normal.z * camera.z);
                        if (normal.x * center.x + normal.y * center.y + normal.z * center.z + d < 0.0f) {
                            normal.x = -normal.x; normal.y = -normal.y; normal.z = -normal.z; d = -d;
                        }
                        childPlanes.push_back({normal, d});
                    }
                }
                break;
            }
            if (!portalInView) continue;
            if (neighbor < visible.size()) {
                const ScreenRect previous = zoneRects[neighbor];
                const ScreenRect merged{
                    std::min(previous.left, childRect.left),
                    std::min(previous.bottom, childRect.bottom),
                    std::max(previous.right, childRect.right),
                    std::max(previous.top, childRect.top)};
                const bool expanded = !visible[neighbor] ||
                    merged.left < previous.left || merged.bottom < previous.bottom ||
                    merged.right > previous.right || merged.top > previous.top;
                if (expanded) {
                    visible[neighbor] = true;
                    zoneRects[neighbor] = merged;
                    pending.push_back({neighbor, merged, std::move(childPlanes)});
                }
            }
        }
    }
}

bool DTSShape::applySkin(const std::string& skinName) {
    if (materialNames.empty() || materialTextures.empty() || skinName.empty()) return false;

    auto& fs = Engine::instance().fs();
    bool anyReplaced = false;
    for (size_t i = 0; i < materialNames.size(); i++) {
        std::string matName = materialNames[i];
        if (matName.empty()) continue;

        // Keep armor suffixes such as `.lmale`; strip only actual image
        // extensions from material resource paths.
        for (const char* ext : {".png", ".bm8", ".jpg", ".jpeg", ".gif", ".bmp", ".dds"}) {
            if (matName.size() > std::strlen(ext) &&
                matName.compare(matName.size() - std::strlen(ext), std::strlen(ext), ext) == 0) {
                matName.resize(matName.size() - std::strlen(ext));
                break;
            }
        }

        // Remove leading "textures/" prefix if present (it's added by texture search)
        if (matName.find("textures/") == 0) matName = matName.substr(9);

        std::string materialFile = matName;
        const auto slash = materialFile.rfind('/');
        if (slash != std::string::npos) materialFile = materialFile.substr(slash + 1);
        const auto materialDot = materialFile.find('.');
        const std::string materialSuffix = materialDot == std::string::npos
            ? std::string() : materialFile.substr(materialDot);

        // Try multiple candidate paths for the skin variant
        std::vector<std::string> candidates = {
            matName + "/" + skinName,                        // "skins/base/light_red"
            "skins/" + skinName + "/" + matName,             // "skins/light_red/skins/base"
            skinName + "/" + matName,                        // "light_red/skins/base"
            "skins/" + skinName + "." + matName,             // "skins/beagle.lmale"
            skinName + "." + matName,                         // "beagle.lmale"
            "skins/" + skinName + materialSuffix,             // "skins/beagle.lmale"
            skinName + materialSuffix,                         // "beagle.lmale"
            "skins/" + skinName,                             // "skins/light_red"
            skinName,                                        // "light_red"
        };

        // Try each candidate with the "textures/" prefix and each extension
        bool found = false;
        for (auto& cand : candidates) {
            const std::string path = "textures/" + cand;
            Texture tex;
            if (Renderer::loadTextureAsset(fs, path.c_str(), tex)) {
                // Find the texture slot for this material. Older loaders can compact slots.
                const size_t slot = i < materialSlots.size() && materialSlots[i] >= 0
                    ? (size_t)materialSlots[i] : i;
                if (slot < materialTextures.size()) {
                    materialTextures[slot] = std::move(tex);
                    refreshMaterialCompanionMaps(slot);
                    anyReplaced = true;
                    found = true;
                    Console::instance().printf(LogLevel::Debug, "applySkin('%s'): material '%s' -> %s",
                                               skinName.c_str(), materialNames[i].c_str(), path.c_str());
                }
                if (found) break;
            }
            if (found) break;
        }
        if (!found)
            Console::instance().printf(LogLevel::Debug, "applySkin('%s'): no skin texture for material '%s'",
                                       skinName.c_str(), materialNames[i].c_str());
    }

    if (anyReplaced)
        Console::instance().printf(LogLevel::Debug, "applySkin('%s'): replaced %zu materials", skinName.c_str(), materialTextures.size());
    return anyReplaced;
}

namespace {
// Debug switches read from the environment; DTSShape::render asks for them per draw.
bool cachedEnvFlag(const char* name) {
    static std::unordered_map<const char*, bool> flags;
    auto it = flags.find(name);
    if (it == flags.end()) it = flags.emplace(name, getenv(name) != nullptr).first;
    return it->second;
}
struct MirroredFrontFace {
    explicit MirroredFrontFace(const MatrixF& m) {
        const float det = m.m[0][0] * (m.m[1][1] * m.m[2][2] - m.m[1][2] * m.m[2][1]) -
                          m.m[0][1] * (m.m[1][0] * m.m[2][2] - m.m[1][2] * m.m[2][0]) +
                          m.m[0][2] * (m.m[1][0] * m.m[2][1] - m.m[1][1] * m.m[2][0]);
        glFrontFace((det < 0.0f) != PlanarWater::capturing ? GL_CW : GL_CCW);
    }
    ~MirroredFrontFace() { glFrontFace(PlanarWater::capturing ? GL_CW : GL_CCW); }
};
} // namespace

void DTSShape::render(int32_t detailLevel, const NodeOverride* overrides, int numOverrides) {
    try {
    updateDIFRockNormals(*this);
    const bool rockEdgeBlending = torchRockEdgesEnabled();
    const float rockEdgeWidth = torchRockEdgeWidthScale();
    // renderAnimation mutates mesh frame/UV buffers; static draws must restore
    // the bind pose so an animated instance cannot contaminate the next draw.
    for (size_t mi = 0; mi < meshes.size(); ++mi) {
        meshes[mi].setFrame(0);
        if (mi < meshTVerts.size()) meshes[mi].remapUVs(0, meshTVerts[mi]);
    }
    auto* shader = ShaderManager::getDefaultShader();
    if (shader) shader->bind();
    auto& r = Engine::instance().renderer();
    if (!shader) return;
    shader->setUniform("uProjection", r.projection);
    shader->setUniform("uView", r.view);
    shader->setUniform("uCamPos", r.cameraPos);
    if (shader) shader->setUniform("uShadowStrength", r.shadowsActive ? 0.6f : 0.0f);
    shader->setUniform("uDebugInterior", (int32_t)(cachedEnvFlag("TORCH_DIF_RED") ? 1 : 0));
    shader->setUniform("uInterior", (int32_t)(isInterior ? 1 : 0));
    bindDIFProbes(*this, shader);
    if (isInterior) {
        shader->setUniform("uModernInterior", (int32_t)modernInteriorDraw);
        if (modernInteriorDraw) shader->setUniform("uInteriorGroundBounce", modernTerrainBounce);
    }
    shader->setUniform("uInteriorOutsideVisible", (int32_t)0);
    shader->setUniform("uShapeLightMode", (int32_t)lighting.mode);
    shader->setUniform("uShapeLightColor", Point3F{lighting.color.r, lighting.color.g, lighting.color.b});
    shader->setUniform("uShapeBoundRadius", boundsRadius());
    shader->setUniform("uDebugLightmap", (int32_t)(cachedEnvFlag("TORCH_DIF_LMUV") ? 1 : 0));
    // Also check lightmap-only mode for debugging
    shader->setUniform("uDebugTex", (int32_t)(cachedEnvFlag("TORCH_DIF_TEXUV") ? 1 : 0));
    shader->setUniform("uDebugTexColor", (int32_t)(cachedEnvFlag("TORCH_DIF_TEXCOL") ? 1 : 0));
    shader->setUniform("uDebugTexOnly", (int32_t)(cachedEnvFlag("TORCH_DIF_TEXONLY") ? 1 : 0));
    shader->setUniform("uDebugLightmapContent", (int32_t)(cachedEnvFlag("TORCH_DIF_LMCONTENT") ? 1 : 0));

    // Build effective node transforms, applying any overrides
    std::vector<MatrixF> nodeWorld = defaultTransforms;
    if (overrides && numOverrides > 0) {
        std::vector<MatrixF> nodeLocal = defaultLocalTransforms;
        std::vector<const NodeOverride*> overrideByNode(nodeWorld.size(), nullptr);
        for (int i = 0; i < numOverrides; i++) {
            const int32_t nodeIndex = overrides[i].nodeIndex;
            if (nodeIndex >= 0 && nodeIndex < (int)nodeWorld.size())
                overrideByNode[nodeIndex] = &overrides[i];
        }
        for (int32_t i = 0; i < (int32_t)nodeWorld.size(); i++) {
            const int32_t parentIndex = nodes[i].parentIndex;
            if (overrideByNode[i]) {
                if (parentIndex >= 0 && parentIndex < (int32_t)nodeWorld.size())
                    nodeLocal[i] = nodeWorld[parentIndex].inverse() * overrideByNode[i]->transform;
                else
                    nodeLocal[i] = overrideByNode[i]->transform;
            }
            if (parentIndex >= 0 && parentIndex < (int32_t)nodeWorld.size())
                nodeWorld[i] = nodeWorld[parentIndex] * nodeLocal[i];
            else
                nodeWorld[i] = nodeLocal[i];
        }
    }
    animatedNodeWorld = nodeWorld;
    const MatrixF baseModel = r.modelMatrix();
    // A mirrored placement (the native DTS frame flips z) reverses the
    // triangle winding; keep culling the true back faces.
    const MirroredFrontFace frontFace(baseModel);

    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);

    // Diagnostic: print world-space AABB of interiors for camera framing
    if (isInterior && cachedEnvFlag("TORCH_AABB")) {
        Point3F mn{1e30f,1e30f,1e30f}, mx{-1e30f,-1e30f,-1e30f};
        for (auto& m : meshes) for (auto& v : m.vertices) {
            Point3F wp = baseModel.transform(v.pos);
            mn.x=fminf(mn.x,wp.x); mn.y=fminf(mn.y,wp.y); mn.z=fminf(mn.z,wp.z);
            mx.x=fmaxf(mx.x,wp.x); mx.y=fmaxf(mx.y,wp.y); mx.z=fmaxf(mx.z,wp.z);
        }
        fprintf(stderr, "AABB '%s' min=(%.1f %.1f %.1f) max=(%.1f %.1f %.1f)\n",
                name.c_str(), mn.x,mn.y,mn.z, mx.x,mx.y,mx.z);
        // Per-mesh world-space AABB
        for (size_t mi=0; mi<meshes.size(); mi++) {
            auto& m = meshes[mi];
            Point3F mmn{1e30f,1e30f,1e30f}, mmx{-1e30f,-1e30f,-1e30f};
            for (auto& v : m.vertices) {
                Point3F wp = baseModel.transform(v.pos);
                mmn.x=fminf(mmn.x,wp.x); mmn.y=fminf(mmn.y,wp.y); mmn.z=fminf(mmn.z,wp.z);
                mmx.x=fmaxf(mmx.x,wp.x); mmx.y=fmaxf(mmx.y,wp.y); mmx.z=fmaxf(mmx.z,wp.z);
            }
            fprintf(stderr, "MESHW[%zu] tris=%zu aabb(min %.1f %.1f %.1f max %.1f %.1f %.1f)\n",
                    mi, m.indices.size()/3, mmn.x,mmn.y,mmn.z, mmx.x,mmx.y,mmx.z);
        }
    }

    // Reset GL state
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
    if (cachedEnvFlag("TORCH_NODEPTHTEST")) glDepthFunc(GL_ALWAYS);
    if (cachedEnvFlag("TORCH_WIRE")) glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);

    // T2 fadeSet: force alpha test + translucent blending for ALL materials.
    // For RGB textures (alpha=255), this changes nothing. For RGBA textures,
    // alpha=0 pixels are discarded and the rest blend correctly.
    // Two-pass: textures with alphaZeroRatio=0 render opaque (depth writes ON),
    // textures with alphaZeroRatio>0 render translucent (depth writes OFF, blending ON).
    auto renderMesh = [&](size_t mi, bool doBlend) {
        MeshData& mesh = meshes[mi];
        if (shader) shader->setUniform("uTint", ColorF{1, 1, 1, alphaScale});
        if (shader) shader->setUniform("uInteriorOutsideVisible",
            (int32_t)(isInterior && mesh.interiorOutsideVisible ? 1 : 0));
        if (shader && isInterior && modernInteriorDraw)
            shader->setUniform("uInteriorFixture", (int32_t)mesh.interiorFixture);
        if (shader && isInterior)
            shader->setUniform("uInteriorRockBlend", (int32_t)(mesh.interiorRockBlend && rockEdgeBlending && modernInteriorDraw));
        if (shader) shader->setUniform("uRockEdgeWidth", rockEdgeWidth);
        if (shader && isInterior)
            shader->setUniform("uInteriorRockFamily", (int32_t)mesh.interiorRockFamily);
        if (mi < skins.size() && skins[mi].hasSkin) {
            updateSkinnedMesh(mesh, skins[mi], nodeWorld, defaultTransforms);
            r.setModel(baseModel);
        } else {
            MatrixF fm = baseModel;
            if (mesh.nodeIndex >= 0 && mesh.nodeIndex < (int)nodeWorld.size())
                fm = baseModel * nodeWorld[mesh.nodeIndex];
            r.setModel(fm);
        }
        // Keep the draw for replay (shadow silhouette, shocklance zap).
        if (r.shadowCapture) {
            const uint32_t captureFlags = mesh.materialIndex >= 0 && mesh.materialIndex < (int)materialFlags.size()
                ? materialFlags[mesh.materialIndex] : 0u;
            r.shadowCapture->push_back({&mesh, r.modelMatrix(), (captureFlags & MatFlag_Translucent) != 0});
        }
        uint32_t flags = 0;
        if (mesh.materialIndex >= 0 && mesh.materialIndex < (int)materialTextures.size()) {
            // Originally translucent materials keep their own texture.
            const uint32_t materialFlagsHere = mesh.materialIndex < (int)materialFlags.size()
                ? materialFlags[mesh.materialIndex] : 0u;
            Texture* texOverride = (materialFlagsHere & (MatFlag_Translucent | MatFlag_Additive))
                ? nullptr : cloakTextureOverride;
            if (shader) shader->setUniform("uUVShift", texOverride
                ? Point3F{cloakShiftU, cloakShiftV, 0.0f} : Point3F{0.0f, 0.0f, 0.0f});
            auto& tex = texOverride ? *texOverride : materialTextures[mesh.materialIndex];
            if (tex.loaded) {
                tex.bind(0);
                if (shader) shader->setUniform("uTexture", (int32_t)0);
                if (shader) shader->setUniform("uUseTexture", (int32_t)1);
                if (cachedEnvFlag("TORCH_TEXDRAWLOG")) {
                    static std::unordered_set<uint64_t> reportedDraws;
                    const uint64_t drawKey = ((uint64_t)(uintptr_t)this << 16) ^ (uint64_t)(uint32_t)mesh.materialIndex;
                    if (reportedDraws.insert(drawKey).second)
                        Console::instance().printf(LogLevel::Info, "DTS draw %s material %d '%s' tex=%u %dx%d override=%d",
                            name.c_str(), (int)mesh.materialIndex,
                            mesh.materialIndex < (int)materialNames.size() ? materialNames[mesh.materialIndex].c_str() : "?",
                            tex.id, tex.width, tex.height, texOverride ? 1 : 0);
                }
                if (cachedEnvFlag("TORCH_TEXDIAG") && materialLightmapIndex.size() == 102)
                    Console::instance().printf(LogLevel::Debug,
                        "TEXBIND mesh=%d matIdx=%d matIdx2=%d texId=%u %dx%d "
                        "matLMIndex_size=%zu matLMIndex[%d]=%d lmIdx=%d name='%s'",
                        (int)mi, (int)mesh.materialIndex, (int)mesh.materialIdx, tex.id,
                        tex.width, tex.height,
                        materialLightmapIndex.size(),
                        (int)mesh.materialIdx,
                        (mesh.materialIdx >= 0 && mesh.materialIdx < (int)materialLightmapIndex.size())
                            ? materialLightmapIndex[mesh.materialIdx] : -999,
                        (mesh.materialIdx >= 0 && mesh.materialIdx < (int)materialLightmapIndex.size())
                            ? materialLightmapIndex[mesh.materialIdx] : -1,
                        (mesh.materialIndex < (int)materialNames.size() ? materialNames[mesh.materialIndex].c_str() : "?"));
            } else {
                if (shader) shader->setUniform("uUseTexture", (int32_t)0);
                // Once per shape and material: an untextured draw is otherwise silent.
                static std::unordered_set<uint64_t> reportedUntextured;
                const uint64_t key = ((uint64_t)(uintptr_t)this << 16) ^ (uint64_t)(uint32_t)mesh.materialIndex;
                if (reportedUntextured.insert(key).second)
                    Console::instance().printf(LogLevel::Debug,
                        "DTS: material %d '%s' has no loaded texture (%s)", (int)mesh.materialIndex,
                        mesh.materialIndex < (int)materialNames.size() ? materialNames[mesh.materialIndex].c_str() : "?",
                        name.c_str());
            }
            if (mesh.materialIndex < (int)materialFlags.size())
                flags = materialFlags[mesh.materialIndex];
        } else {
            if (shader) shader->setUniform("uUseTexture", (int32_t)0);
        }

        // Alpha test only for materials with Translucent or Additive flags
        bool alphaTest = (flags & (MatFlag_Translucent | MatFlag_Additive)) != 0;
        if (cachedEnvFlag("TORCH_NO_ALPHATEST")) alphaTest = false; // diagnostic escape hatch
        if (shader) shader->setUniform("uAlphaTest", (int32_t)alphaTest);
        if (shader) shader->setUniform("uAlphaTestThreshold", materialAlphaTestThreshold(flags));

        uint32_t lightmap = lightmapTexture(mesh);
        if (cachedEnvFlag("TORCH_NOLMMAP")) lightmap = 0; // diagnostic: disable lightmaps
        if (lightmap) {
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, lightmap);
            if (shader) shader->setUniform("uLightmap", (int32_t)1);
            if (shader) shader->setUniform("uUseLightmap", (int32_t)1);
        } else {
            if (shader) shader->setUniform("uUseLightmap", (int32_t)0);
        }

        // T2 fadeSet: all materials get translucent blending
        if (flags & MatFlag_Additive) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE);
            glDepthMask(GL_FALSE);
        } else if (doBlend) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glDepthMask(GL_FALSE);
        } else {
            glDisable(GL_BLEND);
            glDepthMask(GL_TRUE);
        }

        if (shader) shader->setUniform("uSelfIlluminated", (int32_t)((flags & MatFlag_SelfIlluminating) ? 1 : 0));
        if (shader) shader->setUniform("uFogAdditive", (int32_t)((flags & MatFlag_Additive) ? 1 : 0));

        float metallic = 0.0f, roughness = 0.5f;
        if (isInterior) roughness = 1.0f;
        if (mesh.materialIndex >= 0 && mesh.materialIndex < (int)materialMetallic.size()) {
            metallic = materialMetallic[mesh.materialIndex];
            roughness = materialRoughness[mesh.materialIndex];
        }
        if (shader) shader->setUniform("uMetallic", metallic);
        if (shader) shader->setUniform("uRoughness", roughness);
        const bool modernMaps = Renderer::useModernMaterialMaps();
        if (modernMaps && !materialCompanionMapsLoaded) loadMaterialCompanionMaps();
        auto* sceneTerrain = Engine::instance().game().world().terrain();
        if (modernMaps && sceneTerrain && !sceneTerrain->terrainMacroNormalAttempted)
            sceneTerrain->prepareModernSurfaceAtlas();
        const bool useRockMacro = modernMaps && isInterior && mesh.interiorRockFamily > 0 &&
                                  sceneTerrain && sceneTerrain->rockMacroNormal.loaded;
        if (useRockMacro) sceneTerrain->rockMacroNormal.bind(14);
        if (shader) shader->setUniform("uRockMacroNormal", (int32_t)14);
        if (shader) shader->setUniform("uUseRockMacroNormal", (int32_t)useRockMacro);
        const size_t surfaceSlot = mesh.materialIndex >= 0 ? (size_t)mesh.materialIndex : materialTextures.size();
        const bool useNormalMap = modernMaps && surfaceSlot < materialNormalMaps.size() &&
                                  materialNormalMaps[surfaceSlot].loaded;
        const bool useBaseColorMap = modernMaps && surfaceSlot < materialModernBaseColorMaps.size() &&
                                     materialModernBaseColorMaps[surfaceSlot].loaded;
        const bool useRoughnessMap = modernMaps && surfaceSlot < materialRoughnessMaps.size() &&
                                     materialRoughnessMaps[surfaceSlot].loaded;
        const bool useORMMap = modernMaps && surfaceSlot < materialORMMaps.size() &&
                               materialORMMaps[surfaceSlot].loaded;
        const bool useWeatheringMap = modernMaps && surfaceSlot < materialWeatheringMaps.size() &&
                                      materialWeatheringMaps[surfaceSlot].loaded;
        if (shader && isInterior)
            shader->setUniform("uInteriorRockFamily", (int32_t)(useNormalMap && useORMMap ? mesh.interiorRockFamily : 0));
        if (useNormalMap) materialNormalMaps[surfaceSlot].bind(8);
        if (useBaseColorMap) materialModernBaseColorMaps[surfaceSlot].bind(11);
        if (useRoughnessMap) materialRoughnessMaps[surfaceSlot].bind(9);
        if (useORMMap) materialORMMaps[surfaceSlot].bind(10);
        if (useWeatheringMap) materialWeatheringMaps[surfaceSlot].bind(12);
        if (shader) shader->setUniform("uShapeNormalMap", (int32_t)8);
        if (shader) shader->setUniform("uShapeBaseColorMap", (int32_t)11);
        if (shader) shader->setUniform("uShapeRoughnessMap", (int32_t)9);
        if (shader) shader->setUniform("uShapeORMMap", (int32_t)10);
        if (shader) shader->setUniform("uUseShapeNormalMap", (int32_t)useNormalMap);
        if (shader) shader->setUniform("uUseShapeBaseColorMap", (int32_t)useBaseColorMap);
        if (shader) shader->setUniform("uUseShapeRoughnessMap", (int32_t)useRoughnessMap);
        if (shader) shader->setUniform("uUseShapeORMMap", (int32_t)useORMMap);
        if (shader) shader->setUniform("uUseShapeWeatheringMap", (int32_t)useWeatheringMap);
        if (shader) shader->setUniform("uShapeWeatheringMap", (int32_t)12);
        const bool roughnessGreen = surfaceSlot < materialRoughnessGreenChannel.size() &&
                                    materialRoughnessGreenChannel[surfaceSlot];
        if (shader) shader->setUniform("uShapeRoughnessGreenChannel", (int32_t)roughnessGreen);
        if (shader) shader->setUniform("uUseModernSurfaceMaps", (int32_t)(modernMaps && (useNormalMap || useRoughnessMap || useORMMap)));
        float reflectionAmount = 0.0f;
        if (materialReflectionAmount.empty())
            reflectionAmount = 1.0f;
        else if (mesh.materialIndex >= 0 && mesh.materialIndex < (int)materialReflectionAmount.size())
            reflectionAmount = materialReflectionAmount[mesh.materialIndex];
        if (shader) shader->setUniform("uReflectionAmount", reflectionAmount);

        bool useEnvMap = false;
        auto& ren = Engine::instance().renderer();
        // Native DTS materials use the sky sphere map independently of the
        // PBR metallic placeholder; the asset-side opt-out is NeverEnvMap.
        // ShapeBaseData::emap gates the environment map (off by default).
        if (!isInterior && emapEnabled && ren.sky && ren.sky->emap.loaded && reflectionAmount > 0.0f &&
            !(flags & MatFlag_NeverEnvMap))
            useEnvMap = true;
        if (shader) shader->setUniform("uUseEnvMap", (int32_t)(useEnvMap ? 1 : 0));

        LocalReflection::bind(shader,!isInterior && LocalReflection::available() && torchModernLightingEnabled() &&
            reflectionAmount>0.0f && !(flags & MatFlag_NeverEnvMap));
        bindOriginalDIFMap(*this, mesh, shader);
        mesh.render();
    };

    // Classify meshes by material flags (Translucent/Additive → translucent pass)
    auto needsTranslucent = [&](size_t mi) -> bool {
        if (alphaScale < 0.999f) return true;
        if (mi >= meshes.size()) return false;
        int32_t matIdx = meshes[mi].materialIndex;
        if (matIdx >= 0 && matIdx < (int)materialFlags.size())
            return (materialFlags[matIdx] & (MatFlag_Translucent | MatFlag_Additive)) != 0;
        return false;
    };
    auto needsAdditive = [&](size_t mi) -> bool {
        if (mi >= meshes.size()) return false;
        const int32_t matIdx = meshes[mi].materialIndex;
        return matIdx >= 0 && matIdx < (int)materialFlags.size() &&
            (materialFlags[matIdx] & MatFlag_Additive) != 0;
    };

    // Determine which meshes to render for the selected detail level; a
    // shape below its smallest visible size draws nothing.
    if (detailLevel == SelectDetail) detailLevel = selectDetail();
    std::vector<size_t> renderList;
    if (detailLevel >= 0 && detailLevel < (int)details.size() && !details[detailLevel].meshIndices.empty()) {
        renderList.reserve(details[detailLevel].meshIndices.size());
        for (int32_t mi : details[detailLevel].meshIndices) {
            if (mi >= 0 && mi < (int)meshes.size())
                renderList.push_back((size_t)mi);
        }
    } else if (detailLevel >= 0) {
        renderList.reserve(meshes.size());
        for (size_t mi = 0; mi < meshes.size(); mi++)
            renderList.push_back(mi);
    }
    // Objects whose default state hides them (muzzle flashes, jet flares)
    // stay hidden without a thread.
    // A part instance (onlyObject) draws just its object.
    renderList.erase(std::remove_if(renderList.begin(), renderList.end(), [&](size_t mi) {
        for (size_t oi = 0; oi < objectStartMesh.size() && oi < objectDefaults.size(); ++oi)
            if (mi >= (size_t)objectStartMesh[oi] && mi < (size_t)(objectStartMesh[oi] + objectNumMeshes[oi]))
                return objectDefaults[oi].vis <= 0.01f || (onlyObject >= 0 && (int32_t)oi != onlyObject);
        return onlyObject >= 0;
    }), renderList.end());

    // Pass 1: Opaque meshes
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
    if (isInterior) glDepthFunc(GL_LEQUAL);
    for (size_t mi : renderList) {
        if (isInterior && !activeInteriorZones.empty() &&
            meshes[mi].interiorZone >= 0 &&
            (meshes[mi].interiorZone >= (int)activeInteriorZones.size() ||
             !activeInteriorZones[meshes[mi].interiorZone]))
            continue;
        if (!needsTranslucent(mi))
            renderMesh(mi, false);
    }

    // Pass 2: alpha-blended meshes. Additive materials are deferred so glow
    // cannot be written underneath ordinary translucent surfaces.
    glDepthMask(GL_FALSE);
    glDepthFunc(GL_LEQUAL);
    for (size_t mi : renderList) {
        if (isInterior && !activeInteriorZones.empty() &&
            meshes[mi].interiorZone >= 0 &&
            (meshes[mi].interiorZone >= (int)activeInteriorZones.size() ||
             !activeInteriorZones[meshes[mi].interiorZone]))
            continue;
        if (needsTranslucent(mi) && !needsAdditive(mi))
            renderMesh(mi, true);
    }

    // Pass 3: additive glow after alpha transparency.
    for (size_t mi : renderList) {
        if (isInterior && !activeInteriorZones.empty() &&
            meshes[mi].interiorZone >= 0 &&
            (meshes[mi].interiorZone >= (int)activeInteriorZones.size() ||
             !activeInteriorZones[meshes[mi].interiorZone]))
            continue;
        if (needsAdditive(mi))
            renderMesh(mi, true);
    }

    // Restore GL state
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_LESS);
    glDisable(GL_BLEND);
    glCullFace(GL_BACK);
    glEnable(GL_CULL_FACE);
    if (shader && isInterior && modernInteriorDraw)
        shader->setUniform("uModernInterior", (int32_t)0);
    if (shader) {
        shader->setUniform("uDIFProbes", (int32_t)0);
        shader->setUniform("uDIFMapView", (int32_t)0);
        shader->setUniform("uUseRoomReflection", (int32_t)0);
    }
    if (auto* fogShader = ShaderManager::getDefaultShader()) { fogShader->setUniform("uFogAdditive", (int32_t)0); fogShader->setUniform("uUVShift", Point3F{0, 0, 0}); }
    } catch (const std::exception& e) {
        fprintf(stderr, "DBG DTSShape::render EXCEPTION: %s\n", e.what());
    } catch (...) {
        fprintf(stderr, "DBG DTSShape::render EXCEPTION: unknown\n");
    }
}

int32_t DTSShape::selectDetail() const {
    // Interiors keep their loaded detail; a shape without detail sizes has
    // only detail 0.
    if (isInterior || smallestVisibleDL < 0) return 0;
    auto& r = Engine::instance().renderer();
    const MatrixF& model = r.modelMatrix();
    const Point3F center = model.transform(shapeCenter);
    const float dx = center.x - r.cameraPos.x, dy = center.y - r.cameraPos.y, dz = center.z - r.cameraPos.z;
    const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
    float scale = 0.0f;
    for (int c = 0; c < 3; ++c)
        scale = std::max(scale, model.m[0][c] * model.m[0][c] + model.m[1][c] * model.m[1][c] +
                                model.m[2][c] * model.m[2][c]);
    // Pixel scale from the (zoomed) projection: height / 2 / tan(vfov / 2).
    const bool perspective = r.projection.m[3][3] == 0.0f;
    const float pixelScale = (float)r.config().height * 0.5f * std::fabs(r.projection.m[1][1]);
    const float pixels = DTSDetail::pixelSize(
        shapeRadius, std::sqrt(scale), perspective ? distance : 1.0f, pixelScale,
        Console::instance().getFloatVariable("$pref::TS::detailAdjust", 1.0f));
    return DTSDetail::select(details, smallestVisibleDL, smallestVisibleSize, pixels);
}

uint32_t DTSShape::lightmapTexture(const MeshData& mesh) const {
    const bool alarm = interiorLightingInstance && interiorLightingInstance->alarm();
    const auto& indices = alarm ? materialAlarmLightmapIndex : materialLightmapIndex;
    if (mesh.materialIdx < 0 || mesh.materialIdx >= (int)indices.size()) return 0;
    const int index = indices[mesh.materialIdx];
    if (index < 0 || index >= (int)lightmaps.size() || !lightmaps[index].loaded) return 0;
    if (interiorLightingInstance)
        if (const uint32_t animated = interiorLightingInstance->animatedLightmap(index)) return animated;
    return lightmaps[index].id;
}

float DTSShape::cloakShiftU = 0.0f, DTSShape::cloakShiftV = 0.0f;
void DTSShape::advanceCloakShift() {
    // Different moduli keep the shimmer from repeating.
    static int shiftX = 0, shiftY = 0;
    shiftX = (shiftX + 1) % 128;
    shiftY = (shiftY + 1) % 127;
    cloakShiftU = shiftX / 127.0f;
    cloakShiftV = shiftY / 126.0f;
}

int DTSShape::findNode(const std::string& name) const {
    for (int i = 0; i < (int)nodes.size(); i++)
        if (nodes[i].name == name) return i;
    std::string wanted = name;
    for (char& c : wanted) c = (char)std::tolower((unsigned char)c);
    for (int i = 0; i < (int)nodes.size(); i++) {
        std::string candidate = nodes[i].name;
        for (char& c : candidate) c = (char)std::tolower((unsigned char)c);
        if (candidate == wanted) return i;
    }
    return -1;
}

Point3F DTSShape::boundsCenter() const {
    boundsRadius();
    return cachedBoundsCenter;
}

float DTSShape::boundsRadius() const {
    if (boundsValid) return cachedBoundsRadius;
    boundsValid = true;
    Point3F lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    bool any = false;
    for (size_t mi = 0; mi < meshes.size(); ++mi) {
        const MeshData& mesh = meshes[mi];
        const bool skinned = mi < skins.size() && skins[mi].hasSkin;
        MatrixF xform;
        xform.identity();
        if (!skinned && mesh.nodeIndex >= 0 && mesh.nodeIndex < (int)defaultTransforms.size())
            xform = defaultTransforms[mesh.nodeIndex];
        for (const auto& vertex : mesh.vertices) {
            const Point3F p = xform.transform(vertex.pos);
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
            any = true;
        }
    }
    if (!any) return cachedBoundsRadius;
    cachedBoundsCenter = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    const Point3F size{hi.x - lo.x, hi.y - lo.y, hi.z - lo.z};
    cachedBoundsRadius = std::max(0.01f, 0.5f * std::sqrt(size.x * size.x + size.y * size.y + size.z * size.z));
    return cachedBoundsRadius;
}

void DTSShape::renderAnimation(const char* animName, float time,
                               const NodeOverride* overrides, int numOverrides,
                               int32_t detailLevel) {
    if (!loaded) return;
    std::string wanted = animName ? animName : "";
    for (char& c : wanted) c = (char)std::tolower((unsigned char)c);
    for (size_t i = 0; i < animations.size(); ++i) {
        std::string candidate = animations[i].name;
        for (char& c : candidate) c = (char)std::tolower((unsigned char)c);
        if (candidate == wanted) {
            renderAnimationIndex((int)i, time, overrides, numOverrides, nullptr, 0, detailLevel);
            return;
        }
    }
    render(detailLevel, overrides, numOverrides);
}

void DTSShape::renderAnimationIndex(int animationIndex, float time,
                                    const NodeOverride* overrides, int numOverrides,
                                    const BlendThread* blends, int numBlends,
                                    int32_t detailLevel) {
    if (!loaded) return;
    updateDIFRockNormals(*this);
    const bool rockEdgeBlending = torchRockEdgesEnabled();
    const float rockEdgeWidth = torchRockEdgeWidthScale();

    if (animationIndex < 0 || animationIndex >= (int)animations.size()) {
        render(detailLevel, overrides, numOverrides);
        return;
    }
    const Animation* anim = &animations[animationIndex];

    const Animation* objectAnim = anim;

    // Keep renderer sampling consistent with the native animation clock. A
    // reverse presentation delta must not wrap a looping sequence to its end.
    const float t = animationSampleTime(time, anim->duration, anim->looping);

    int32_t numNodes = (int32_t)nodes.size();
    if (numNodes <= 0) { render(0); return; }

    // ── Step 1: Per-node interpolated rotation & translation (from keyframes) ──
    std::vector<QuatF> nodeRot(numNodes, {0, 0, 0, 1});
    std::vector<Point3F> nodeTrans(numNodes, {0, 0, 0});
    std::vector<Point3F> nodeScale(numNodes, {1, 1, 1});
    std::vector<bool> rotSet(numNodes, false), transSet(numNodes, false), scaleSet(numNodes, false);

    // Group keyframes by node — keyframes are sorted by (nodeIndex, time) from dts_loader.
    // For each animated node, find bracketing keyframes and interpolate.
    // Samples one sequence's animated node channels at time st.
    auto sampleChannels = [&](const Animation& a, float st,
                              std::vector<QuatF>& nodeRot, std::vector<Point3F>& nodeTrans,
                              std::vector<Point3F>& nodeScale, std::vector<bool>& rotSet,
                              std::vector<bool>& transSet, std::vector<bool>& scaleSet) {
        size_t ki = 0;
        while (ki < a.keyframes.size()) {
            int32_t ni = a.keyframes[ki].nodeIndex;
            if (ni < 0 || ni >= numNodes) { ki++; continue; }

            // Collect all keyframes for this node (contiguous since sorted by nodeIndex)
            size_t start = ki;
            while (ki < a.keyframes.size() && a.keyframes[ki].nodeIndex == ni) ki++;
            size_t end = ki;

            // Find bracketing pair for rotation
            if (!rotSet[ni]) {
                const Keyframe* kf0 = nullptr;
                const Keyframe* kf1 = nullptr;
                for (size_t j = start; j < end; j++) {
                    if (!a.keyframes[j].hasRotation) continue;
                    if (a.keyframes[j].time <= st) {
                        if (!kf0 || a.keyframes[j].time >= kf0->time) kf0 = &a.keyframes[j];
                    }
                    if (a.keyframes[j].time >= st) {
                        if (!kf1 || a.keyframes[j].time <= kf1->time) kf1 = &a.keyframes[j];
                    }
                }
                if (kf0 && kf1) {
                    if (kf0 == kf1 || std::abs(kf1->time - kf0->time) < 0.0001f) {
                        nodeRot[ni] = kf0->rotation;
                    } else {
                        float alpha = (st - kf0->time) / (kf1->time - kf0->time);
                        nodeRot[ni] = Math::quatSlerp(kf0->rotation, kf1->rotation, alpha);
                    }
                } else if (kf0) {
                    nodeRot[ni] = kf0->rotation;
                }
                if (kf0) rotSet[ni] = true;
            }

            // Find bracketing pair for translation
            if (!transSet[ni]) {
                const Keyframe* kf0 = nullptr;
                const Keyframe* kf1 = nullptr;
                for (size_t j = start; j < end; j++) {
                    if (!a.keyframes[j].hasTranslation) continue;
                    if (a.keyframes[j].time <= st) {
                        if (!kf0 || a.keyframes[j].time >= kf0->time) kf0 = &a.keyframes[j];
                    }
                    if (a.keyframes[j].time >= st) {
                        if (!kf1 || a.keyframes[j].time <= kf1->time) kf1 = &a.keyframes[j];
                    }
                }
                if (kf0 && kf1) {
                    if (kf0 == kf1 || std::abs(kf1->time - kf0->time) < 0.0001f) {
                        nodeTrans[ni] = kf0->translation;
                    } else {
                        float alpha = (st - kf0->time) / (kf1->time - kf0->time);
                        nodeTrans[ni].x = kf0->translation.x + alpha * (kf1->translation.x - kf0->translation.x);
                        nodeTrans[ni].y = kf0->translation.y + alpha * (kf1->translation.y - kf0->translation.y);
                        nodeTrans[ni].z = kf0->translation.z + alpha * (kf1->translation.z - kf0->translation.z);
                    }
                } else if (kf0) {
                    nodeTrans[ni] = kf0->translation;
                }
                if (kf0) transSet[ni] = true;
            }

            // Find bracketing pair for scale
            if (!scaleSet[ni]) {
                const Keyframe* kf0 = nullptr;
                const Keyframe* kf1 = nullptr;
                for (size_t j = start; j < end; j++) {
                    if (!a.keyframes[j].hasScale) continue;
                    if (a.keyframes[j].time <= st) {
                        if (!kf0 || a.keyframes[j].time >= kf0->time) kf0 = &a.keyframes[j];
                    }
                    if (a.keyframes[j].time >= st) {
                        if (!kf1 || a.keyframes[j].time <= kf1->time) kf1 = &a.keyframes[j];
                    }
                }
                if (kf0 && kf1) {
                    if (kf0 == kf1 || std::abs(kf1->time - kf0->time) < 0.0001f) {
                        nodeScale[ni] = kf0->scale;
                    } else {
                        float alpha = (st - kf0->time) / (kf1->time - kf0->time);
                        nodeScale[ni].x = kf0->scale.x + alpha * (kf1->scale.x - kf0->scale.x);
                        nodeScale[ni].y = kf0->scale.y + alpha * (kf1->scale.y - kf0->scale.y);
                        nodeScale[ni].z = kf0->scale.z + alpha * (kf1->scale.z - kf0->scale.z);
                    }
                } else if (kf0) {
                    nodeScale[ni] = kf0->scale;
                }
                if (kf0) scaleSet[ni] = true;
            }
        }
    };
    sampleChannels(*anim, t, nodeRot, nodeTrans, nodeScale, rotSet, transSet, scaleSet);

    // Blend threads (e.g. head/look aiming) postmultiply each node's local
    // pose with the blend sequence's keyframe, as TSThread blending does.
    struct BlendSample {
        std::vector<QuatF> rot; std::vector<Point3F> trans, scale;
        std::vector<bool> rotSet, transSet, scaleSet;
    };
    // Non-blend layers are independent threads: the channels and objects
    // they animate take the layer's values instead of the primary's.
    struct OverlayThread { const Animation* anim; float time; };
    std::vector<OverlayThread> overlayThreads;
    std::vector<BlendSample> blendSamples;
    for (int b = 0; b < numBlends && blends; ++b) {
        const int index = blends[b].animationIndex;
        if (index < 0 || index >= (int)animations.size()) continue;
        const Animation& blendAnim = animations[index];
        BlendSample sample{std::vector<QuatF>(numNodes, {0, 0, 0, 1}),
                           std::vector<Point3F>(numNodes, {0, 0, 0}),
                           std::vector<Point3F>(numNodes, {1, 1, 1}),
                           std::vector<bool>(numNodes, false), std::vector<bool>(numNodes, false),
                           std::vector<bool>(numNodes, false)};
        const float layerTime =
            animationSampleTime(blends[b].time, blendAnim.duration, blendAnim.looping);
        sampleChannels(blendAnim, layerTime,
                       sample.rot, sample.trans, sample.scale,
                       sample.rotSet, sample.transSet, sample.scaleSet);
        if (!blendAnim.blend) {
            for (int32_t n = 0; n < numNodes; ++n) {
                if (sample.rotSet[n]) { nodeRot[n] = sample.rot[n]; rotSet[n] = true; }
                if (sample.transSet[n]) { nodeTrans[n] = sample.trans[n]; transSet[n] = true; }
                if (sample.scaleSet[n]) { nodeScale[n] = sample.scale[n]; scaleSet[n] = true; }
            }
            overlayThreads.push_back({&blendAnim, layerTime});
            continue;
        }
        blendSamples.push_back(std::move(sample));
    }

    // ── Step 2: Fill in defaults for unanimated components from bind pose ──
    for (int32_t i = 0; i < numNodes; i++) {
        if (!rotSet[i]) {
            nodeRot[i] = objectAnim->blend
                ? QuatF{0, 0, 0, 1}
                : QuatF::fromMatrix(defaultLocalTransforms[i]);
        }
        if (!transSet[i]) {
            nodeTrans[i] = objectAnim->blend
                ? Point3F{0, 0, 0}
                : Point3F{defaultLocalTransforms[i].m[0][3],
                          defaultLocalTransforms[i].m[1][3],
                          defaultLocalTransforms[i].m[2][3]};
        }
        if (!scaleSet[i]) {
            nodeScale[i] = {1, 1, 1};
        }
    }

    // Transition: blend from the previous sequence's pose on every node
    // either sequence animates.
    if (transition.animationIndex >= 0 && transition.animationIndex < (int)animations.size() &&
        transition.weight < 1.0f && !objectAnim->blend) {
        const Animation& prev = animations[transition.animationIndex];
        std::vector<QuatF> prevRot(numNodes, {0, 0, 0, 1});
        std::vector<Point3F> prevTrans(numNodes, {0, 0, 0}), prevScale(numNodes, {1, 1, 1});
        std::vector<bool> prevRotSet(numNodes, false), prevTransSet(numNodes, false), prevScaleSet(numNodes, false);
        sampleChannels(prev, animationSampleTime(transition.time, prev.duration, prev.looping),
                       prevRot, prevTrans, prevScale, prevRotSet, prevTransSet, prevScaleSet);
        const float w = std::clamp(transition.weight, 0.0f, 1.0f);
        for (int32_t i = 0; i < numNodes; ++i) {
            if (!prevRotSet[i] && !rotSet[i] && !prevTransSet[i] && !transSet[i]) continue;
            const QuatF pr = prevRotSet[i] ? prevRot[i] : QuatF::fromMatrix(defaultLocalTransforms[i]);
            const Point3F pt = prevTransSet[i] ? prevTrans[i]
                : Point3F{defaultLocalTransforms[i].m[0][3], defaultLocalTransforms[i].m[1][3],
                          defaultLocalTransforms[i].m[2][3]};
            const Point3F ps = prevScaleSet[i] ? prevScale[i] : Point3F{1, 1, 1};
            nodeRot[i] = Math::quatSlerp(pr, nodeRot[i], w);
            nodeTrans[i] = {pt.x + (nodeTrans[i].x - pt.x) * w, pt.y + (nodeTrans[i].y - pt.y) * w,
                            pt.z + (nodeTrans[i].z - pt.z) * w};
            nodeScale[i] = {ps.x + (nodeScale[i].x - ps.x) * w, ps.y + (nodeScale[i].y - ps.y) * w,
                            ps.z + (nodeScale[i].z - ps.z) * w};
        }
    }

    if (!objectAnim->blend) {
        for (int node : maskedNodes) {
            if (node < 0 || node >= numNodes) continue;
            nodeRot[node] = QuatF::fromMatrix(defaultLocalTransforms[node]);
            nodeTrans[node] = {defaultLocalTransforms[node].m[0][3], defaultLocalTransforms[node].m[1][3],
                               defaultLocalTransforms[node].m[2][3]};
            rotSet[node] = transSet[node] = false;
        }
    }

    // ── Step 3: Build local matrices and compose world transforms ──
    // T2: setMatrix(rot, trans, &local) then world[i] = world[parent] * local
    std::vector<MatrixF> nodeLocal(numNodes);
    std::vector<MatrixF> nodeWorld(numNodes);
    for (int32_t i = 0; i < numNodes; i++) {
        MatrixF local;
        if (rotSet[i] || transSet[i] || scaleSet[i]) {
            // At least one component was animated — build from interpolated values
            local = nodeRot[i].toMatrix();
            MatrixF scaleMat;
            scaleMat.identity();
            scaleMat.setScale(nodeScale[i]);
            local = local * scaleMat;
            local.m[0][3] = nodeTrans[i].x;
            local.m[1][3] = nodeTrans[i].y;
            local.m[2][3] = nodeTrans[i].z;
            local.m[3][3] = 1.0f;
            if (objectAnim->blend)
                local = defaultLocalTransforms[i] * local;
        } else {
            // Fully unanimated — use bind-pose local transform directly
            local = defaultLocalTransforms[i];
        }

        for (const BlendSample& blend : blendSamples) {
            if (!blend.rotSet[i] && !blend.transSet[i] && !blend.scaleSet[i]) continue;
            MatrixF blendLocal = blend.rot[i].toMatrix();
            MatrixF scaleMat;
            scaleMat.identity();
            scaleMat.setScale(blend.scale[i]);
            blendLocal = blendLocal * scaleMat;
            blendLocal.m[0][3] = blend.trans[i].x;
            blendLocal.m[1][3] = blend.trans[i].y;
            blendLocal.m[2][3] = blend.trans[i].z;
            blendLocal.m[3][3] = 1.0f;
            local = local * blendLocal;
        }
        nodeLocal[i] = local;

        // Compose with parent
        int32_t pi = nodes[i].parentIndex;
        if (pi >= 0 && pi < numNodes)
            nodeWorld[i] = nodeWorld[pi] * local;
        else
            nodeWorld[i] = local;
    }

    // Overrides are supplied as world transforms. Convert each one back into
    // the node's local frame before composition so descendants inherit the
    // changed parent transform instead of remaining in the old world frame.
    if (overrides && numOverrides > 0) {
        for (int i = 0; i < numOverrides; i++) {
            const int32_t nodeIndex = overrides[i].nodeIndex;
            if (nodeIndex < 0 || nodeIndex >= numNodes) continue;
            const int32_t parentIndex = nodes[nodeIndex].parentIndex;
            if (parentIndex >= 0 && parentIndex < numNodes)
                nodeLocal[nodeIndex] = nodeWorld[parentIndex].inverse() * overrides[i].transform;
            else
                nodeLocal[nodeIndex] = overrides[i].transform;
        }
        for (int32_t i = 0; i < numNodes; i++) {
            const int32_t parentIndex = nodes[i].parentIndex;
            if (parentIndex >= 0 && parentIndex < numNodes)
                nodeWorld[i] = nodeWorld[parentIndex] * nodeLocal[i];
            else
                nodeWorld[i] = nodeLocal[i];
        }
    }
    animatedNodeWorld = nodeWorld;
    if (cullDraw) return;

    // Off-screen samples still publish a pose for mount points and effects,
    // but don't write shared mesh buffers. Reset every mesh before a visible
    // draw so hidden meshes cannot retain a prior vertex or UV frame.
    // The static fallback resets its own buffers in render().
    for (size_t mi = 0; mi < meshes.size(); ++mi) {
        meshes[mi].setFrame(0);
        if (mi < meshTVerts.size()) meshes[mi].remapUVs(0, meshTVerts[mi]);
    }

    // ── Step 4: Handle object-level vis/frame/matFrame animation ──
    // TSShapeInstance::MeshObjectInstance::render: an object draws when its
    // visibility exceeds 0.01, and below 0.99 it fades (setFade) as a
    // translucent mesh with that alpha.
    std::vector<float> objectVisible(objectStartMesh.size() > 0 ? objectStartMesh.size() : defaultTransforms.size(), 1.0f);
    std::vector<int32_t> objectFrame(objectVisible.size(), 0);
    std::vector<int32_t> objectMatFrame(objectVisible.size(), 0);
    for (size_t oi = 0; oi < objectVisible.size() && oi < objectDefaults.size(); ++oi) {
        objectVisible[oi] = objectDefaults[oi].vis;
        objectFrame[oi] = objectDefaults[oi].frame;
        objectMatFrame[oi] = objectDefaults[oi].matFrame;
    }
    // Each sequence's object keys are grouped per object; the latest key at
    // or before the sample time sets the state. Overlay threads then take
    // over the objects they animate.
    auto applyObjectKeys = [&](const std::vector<ObjectKeyframe>& keys, float objectTime) {
        for (size_t k = 0; k < keys.size(); ) {
            const int32_t objIdx = keys[k].objectIndex;
            size_t end = k;
            while (end < keys.size() && keys[end].objectIndex == objIdx) ++end;
            if (objIdx >= 0 && objIdx < (int32_t)objectVisible.size()) {
                DTSObjectSample sample;
                float sampledTime = -std::numeric_limits<float>::infinity();
                for (size_t i = k; i < end; ++i) {
                    if (keys[i].time > objectTime || keys[i].time < sampledTime) continue;
                    sampledTime = keys[i].time;
                    sample.vis = keys[i].vis;
                    sample.frameIndex = keys[i].frameIndex;
                    sample.matFrameIndex = keys[i].matFrameIndex;
                }
                objectVisible[objIdx] = sample.vis;
                objectFrame[objIdx] = sample.frameIndex;
                objectMatFrame[objIdx] = sample.matFrameIndex;
            }
            k = end;
        }
    };
    applyObjectKeys(objectAnim->objectKeyframes, std::min(t, objectAnim->duration));
    for (const OverlayThread& thread : overlayThreads)
        applyObjectKeys(thread.anim->objectKeyframes,
                        std::min(thread.time, thread.anim->duration));

    // ── Step 5: Render with animated transforms ──
    auto* shader = ShaderManager::getDefaultShader();
    if (shader) shader->bind();
    auto& r = Engine::instance().renderer();
    if (!shader) return;
    shader->setUniform("uProjection", r.projection);
    shader->setUniform("uView", r.view);
    shader->setUniform("uCamPos", r.cameraPos);
    shader->setUniform("uInterior", (int32_t)(isInterior ? 1 : 0));
    bindDIFProbes(*this, shader);
    if (isInterior) {
        shader->setUniform("uModernInterior", (int32_t)modernInteriorDraw);
        if (modernInteriorDraw) shader->setUniform("uInteriorGroundBounce", modernTerrainBounce);
    }
    if (shader) shader->setUniform("uShadowStrength", r.shadowsActive ? 0.6f : 0.0f);
    shader->setUniform("uShapeLightMode", (int32_t)lighting.mode);
    shader->setUniform("uShapeLightColor", Point3F{lighting.color.r, lighting.color.g, lighting.color.b});
    shader->setUniform("uShapeBoundRadius", boundsRadius());

    const MatrixF baseModel = r.modelMatrix();
    // A mirrored placement (the native DTS frame flips z) reverses the
    // triangle winding; keep culling the true back faces.
    const MirroredFrontFace frontFace(baseModel);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);

    // Classify meshes by material flags (same as render())
    auto needsTranslucent = [&](size_t mi) -> bool {
        if (alphaScale < 0.999f) return true;
        if (mi >= meshes.size()) return false;
        int32_t matIdx = meshes[mi].materialIndex;
        if (matIdx >= 0 && matIdx < (int)materialFlags.size())
            return (materialFlags[matIdx] & (MatFlag_Translucent | MatFlag_Additive)) != 0;
        return false;
    };
    auto needsAdditive = [&](size_t mi) -> bool {
        if (mi >= meshes.size()) return false;
        const int32_t matIdx = meshes[mi].materialIndex;
        return matIdx >= 0 && matIdx < (int)materialFlags.size() &&
            (materialFlags[matIdx] & MatFlag_Additive) != 0;
    };

    // Pre-setup: determine mesh visibility, apply matFrame UVs, apply skinning
    // Two-pass render: opaque first (depth writes ON), then translucent (blending ON)
    // TSShapeInstance::animateIfls: the first thread whose sequence drives an
    // IFL picks its frame from the thread time (plus toolBegin), looping over
    // the IFL's length; other IFLs show their first frame.
    std::vector<uint32_t> iflFrameTexture(iflMaterials.size(), 0);
    {
        struct IflThread { const Animation* anim; float time; };
        std::vector<IflThread> iflThreads{{anim, t}};
        for (int b = 0; b < numBlends && blends; ++b) {
            const int index = blends[b].animationIndex;
            if (index < 0 || index >= (int)animations.size()) continue;
            const Animation& layer = animations[index];
            iflThreads.push_back({&layer, animationSampleTime(blends[b].time, layer.duration, layer.looping)});
        }
        for (size_t i = 0; i < iflMaterials.size(); ++i) {
            const IflMaterial& ifl = iflMaterials[i];
            if (ifl.frames.empty()) continue;
            size_t frame = 0;
            for (const IflThread& thread : iflThreads) {
                if (std::find(thread.anim->iflMatters.begin(), thread.anim->iflMatters.end(),
                              (int32_t)i) == thread.anim->iflMatters.end()) continue;
                const float duration = ifl.offTimes.back();
                float iflTime = thread.time + thread.anim->toolBegin;
                if (iflTime > duration && duration > 0.0f)
                    iflTime -= duration * (float)(int)(iflTime / duration);
                while (frame + 1 < ifl.frames.size() && iflTime > ifl.offTimes[frame]) ++frame;
                break;
            }
            iflFrameTexture[i] = ifl.frames[frame];
        }
    }
    auto iflTextureFor = [&](int32_t materialSlot) -> uint32_t {
        for (size_t i = 0; i < iflMaterials.size(); ++i)
            if (iflMaterials[i].materialSlot == materialSlot) return iflFrameTexture[i];
        return 0;
    };
    auto meshObject = [&](size_t mi) -> int32_t {
        for (size_t oi = 0; oi < objectStartMesh.size(); ++oi)
            if (mi >= (size_t)objectStartMesh[oi] &&
                mi < (size_t)(objectStartMesh[oi] + objectNumMeshes[oi]))
                return (int32_t)oi;
        return -1;
    };
    auto meshVisibility = [&](size_t mi) {
        const int32_t oi = meshObject(mi);
        if (onlyObject >= 0 && oi != onlyObject) return 0.0f;
        return (oi >= 0 && oi < (int32_t)objectVisible.size() ? objectVisible[oi] : 1.0f) * alphaScale;
    };
    auto renderAnimMesh = [&](size_t mi, bool doBlend) {
        MeshData& mesh = meshes[mi];
        const float fade = meshVisibility(mi);
        if (shader) shader->setUniform("uTint", ColorF{1, 1, 1, fade > 0.99f ? 1.0f : fade});
        int32_t frame = 0;
        for (size_t oi = 0; oi < objectStartMesh.size(); ++oi)
            if (mi >= (size_t)objectStartMesh[oi] &&
                mi < (size_t)(objectStartMesh[oi] + objectNumMeshes[oi])) {
                if (oi < objectFrame.size()) frame = objectFrame[oi];
                break;
            }
        mesh.setFrame(frame);
        if (shader) shader->setUniform("uInteriorOutsideVisible",
            (int32_t)(isInterior && mesh.interiorOutsideVisible ? 1 : 0));
        if (shader && isInterior && modernInteriorDraw)
            shader->setUniform("uInteriorFixture", (int32_t)mesh.interiorFixture);
        if (shader && isInterior)
            shader->setUniform("uInteriorRockBlend", (int32_t)(mesh.interiorRockBlend && rockEdgeBlending && modernInteriorDraw));
        if (shader) shader->setUniform("uRockEdgeWidth", rockEdgeWidth);
        if (shader && isInterior)
            shader->setUniform("uInteriorRockFamily", (int32_t)mesh.interiorRockFamily);
        // Apply skinned mesh deformation if needed
        if (mi < skins.size() && skins[mi].hasSkin) {
            updateSkinnedMesh(mesh, skins[mi], nodeWorld, defaultTransforms);
            r.setModel(baseModel);
        } else {
            MatrixF fm = baseModel;
            if (mesh.nodeIndex >= 0 && mesh.nodeIndex < (int)nodeWorld.size())
                fm = baseModel * nodeWorld[mesh.nodeIndex];
            r.setModel(fm);
        }
        // Keep the draw for replay (shadow silhouette, shocklance zap).
        if (r.shadowCapture) {
            const uint32_t captureFlags = mesh.materialIndex >= 0 && mesh.materialIndex < (int)materialFlags.size()
                ? materialFlags[mesh.materialIndex] : 0u;
            r.shadowCapture->push_back({&mesh, r.modelMatrix(), (captureFlags & MatFlag_Translucent) != 0});
        }

        // Bind texture and set material properties
        uint32_t flags = 0;
        if (mesh.materialIndex >= 0 && mesh.materialIndex < (int)materialTextures.size()) {
            // Originally translucent materials keep their own texture.
            const uint32_t materialFlagsHere = mesh.materialIndex < (int)materialFlags.size()
                ? materialFlags[mesh.materialIndex] : 0u;
            Texture* texOverride = (materialFlagsHere & (MatFlag_Translucent | MatFlag_Additive))
                ? nullptr : cloakTextureOverride;
            if (shader) shader->setUniform("uUVShift", texOverride
                ? Point3F{cloakShiftU, cloakShiftV, 0.0f} : Point3F{0.0f, 0.0f, 0.0f});
            auto& tex = texOverride ? *texOverride : materialTextures[mesh.materialIndex];
            if (tex.loaded) {
                const uint32_t ifl = texOverride ? 0u : iflTextureFor(mesh.materialIdx);
                if (cachedEnvFlag("TORCH_TEXDRAWLOG")) {
                    static std::unordered_set<uint64_t> reportedSkinnedDraws;
                    const uint64_t drawKey = ((uint64_t)(uintptr_t)this << 16) ^ (uint64_t)(uint32_t)mesh.materialIndex;
                    if (reportedSkinnedDraws.insert(drawKey).second)
                        Console::instance().printf(LogLevel::Info,
                            "DTS draw(skinned) %s material %d/%d '%s' tex=%u %dx%d ifl=%u override=%d",
                            name.c_str(), (int)mesh.materialIndex, (int)mesh.materialIdx,
                            mesh.materialIndex < (int)materialNames.size() ? materialNames[mesh.materialIndex].c_str() : "?",
                            tex.id, tex.width, tex.height, ifl, texOverride ? 1 : 0);
                }
                if (ifl) {
                    glActiveTexture(GL_TEXTURE0);
                    glBindTexture(GL_TEXTURE_2D, ifl);
                } else {
                    tex.bind(0);
                }
                if (shader) shader->setUniform("uTexture", (int32_t)0);
                if (shader) shader->setUniform("uUseTexture", (int32_t)1);
                if (getenv("TORCH_TEXDIAG") && materialLightmapIndex.size() == 102)
                    Console::instance().printf(LogLevel::Debug,
                        "TEXBIND mesh=%d matIdx=%d matIdx2=%d texId=%u %dx%d "
                        "matLMIndex_size=%zu matLMIndex[%d]=%d lmIdx=%d name='%s'",
                        (int)mi, (int)mesh.materialIndex, (int)mesh.materialIdx, tex.id,
                        tex.width, tex.height,
                        materialLightmapIndex.size(),
                        (int)mesh.materialIdx,
                        (mesh.materialIdx >= 0 && mesh.materialIdx < (int)materialLightmapIndex.size())
                            ? materialLightmapIndex[mesh.materialIdx] : -999,
                        (mesh.materialIdx >= 0 && mesh.materialIdx < (int)materialLightmapIndex.size())
                            ? materialLightmapIndex[mesh.materialIdx] : -1,
                        (mesh.materialIndex < (int)materialNames.size() ? materialNames[mesh.materialIndex].c_str() : "?"));
            } else {
                if (shader) shader->setUniform("uUseTexture", (int32_t)0);
            }
            if (mesh.materialIndex < (int)materialFlags.size())
                flags = materialFlags[mesh.materialIndex];
        } else {
            if (shader) shader->setUniform("uUseTexture", (int32_t)0);
            if (cachedEnvFlag("TORCH_TEXDRAWLOG")) {
                static std::unordered_set<uint64_t> reportedNoSlot;
                const uint64_t slotKey = ((uint64_t)(uintptr_t)this << 16) ^ (uint64_t)(uint32_t)(mesh.materialIndex + 1);
                if (reportedNoSlot.insert(slotKey).second)
                    Console::instance().printf(LogLevel::Info,
                        "DTS draw(skinned) %s mesh %d: materialIndex %d outside %zu textures (idx2 %d)",
                        name.c_str(), (int)mi, (int)mesh.materialIndex, materialTextures.size(), (int)mesh.materialIdx);
            }
        }

        // Alpha test only for Translucent or Additive materials; a faded
        // object (visibility below 0.99) blends without it.
        bool alphaTest = (flags & (MatFlag_Translucent | MatFlag_Additive)) != 0 && fade > 0.99f;
        if (shader) shader->setUniform("uAlphaTest", (int32_t)alphaTest);
        if (shader) shader->setUniform("uAlphaTestThreshold", materialAlphaTestThreshold(flags));

        // Lightmap
        uint32_t lightmap = lightmapTexture(mesh);
        if (getenv("TORCH_NOLMMAP")) lightmap = 0; // diagnostic: disable lightmaps
        if (lightmap) {
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, lightmap);
            if (shader) shader->setUniform("uLightmap", (int32_t)1);
            if (shader) shader->setUniform("uUseLightmap", (int32_t)1);
        } else {
            if (shader) shader->setUniform("uUseLightmap", (int32_t)0);
        }

        // T2 fadeSet: all materials get translucent blending
        if (flags & MatFlag_Additive) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE);
            glDepthMask(GL_FALSE);
        } else if (doBlend) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glDepthMask(GL_FALSE);
        } else {
            glDisable(GL_BLEND);
            glDepthMask(GL_TRUE);
        }

        if (shader) shader->setUniform("uSelfIlluminated", (int32_t)((flags & MatFlag_SelfIlluminating) ? 1 : 0));
        if (shader) shader->setUniform("uFogAdditive", (int32_t)((flags & MatFlag_Additive) ? 1 : 0));

        float metallic = 0.0f, roughness = 0.5f;
        if (mesh.materialIndex >= 0 && mesh.materialIndex < (int)materialMetallic.size()) {
            metallic = materialMetallic[mesh.materialIndex];
            roughness = materialRoughness[mesh.materialIndex];
        }
        if (shader) shader->setUniform("uMetallic", metallic);
        if (shader) shader->setUniform("uRoughness", roughness);
        const bool modernMaps = Renderer::useModernMaterialMaps();
        if (modernMaps && !materialCompanionMapsLoaded) loadMaterialCompanionMaps();
        auto* sceneTerrain = Engine::instance().game().world().terrain();
        if (modernMaps && sceneTerrain && !sceneTerrain->terrainMacroNormalAttempted)
            sceneTerrain->prepareModernSurfaceAtlas();
        const bool useRockMacro = modernMaps && isInterior && mesh.interiorRockFamily > 0 &&
                                  sceneTerrain && sceneTerrain->rockMacroNormal.loaded;
        if (useRockMacro) sceneTerrain->rockMacroNormal.bind(14);
        if (shader) shader->setUniform("uRockMacroNormal", (int32_t)14);
        if (shader) shader->setUniform("uUseRockMacroNormal", (int32_t)useRockMacro);
        const size_t surfaceSlot = mesh.materialIndex >= 0 ? (size_t)mesh.materialIndex : materialTextures.size();
        const bool useNormalMap = modernMaps && surfaceSlot < materialNormalMaps.size() &&
                                  materialNormalMaps[surfaceSlot].loaded;
        const bool useBaseColorMap = modernMaps && surfaceSlot < materialModernBaseColorMaps.size() &&
                                     materialModernBaseColorMaps[surfaceSlot].loaded;
        const bool useRoughnessMap = modernMaps && surfaceSlot < materialRoughnessMaps.size() &&
                                     materialRoughnessMaps[surfaceSlot].loaded;
        const bool useORMMap = modernMaps && surfaceSlot < materialORMMaps.size() &&
                               materialORMMaps[surfaceSlot].loaded;
        const bool useWeatheringMap = modernMaps && surfaceSlot < materialWeatheringMaps.size() &&
                                      materialWeatheringMaps[surfaceSlot].loaded;
        if (shader && isInterior)
            shader->setUniform("uInteriorRockFamily", (int32_t)(useNormalMap && useORMMap ? mesh.interiorRockFamily : 0));
        if (useNormalMap) materialNormalMaps[surfaceSlot].bind(8);
        if (useBaseColorMap) materialModernBaseColorMaps[surfaceSlot].bind(11);
        if (useRoughnessMap) materialRoughnessMaps[surfaceSlot].bind(9);
        if (useORMMap) materialORMMaps[surfaceSlot].bind(10);
        if (useWeatheringMap) materialWeatheringMaps[surfaceSlot].bind(12);
        if (shader) shader->setUniform("uShapeNormalMap", (int32_t)8);
        if (shader) shader->setUniform("uShapeBaseColorMap", (int32_t)11);
        if (shader) shader->setUniform("uShapeRoughnessMap", (int32_t)9);
        if (shader) shader->setUniform("uShapeORMMap", (int32_t)10);
        if (shader) shader->setUniform("uUseShapeNormalMap", (int32_t)useNormalMap);
        if (shader) shader->setUniform("uUseShapeBaseColorMap", (int32_t)useBaseColorMap);
        if (shader) shader->setUniform("uUseShapeRoughnessMap", (int32_t)useRoughnessMap);
        if (shader) shader->setUniform("uUseShapeORMMap", (int32_t)useORMMap);
        if (shader) shader->setUniform("uUseShapeWeatheringMap", (int32_t)useWeatheringMap);
        if (shader) shader->setUniform("uShapeWeatheringMap", (int32_t)12);
        const bool roughnessGreen = surfaceSlot < materialRoughnessGreenChannel.size() &&
                                    materialRoughnessGreenChannel[surfaceSlot];
        if (shader) shader->setUniform("uShapeRoughnessGreenChannel", (int32_t)roughnessGreen);
        if (shader) shader->setUniform("uUseModernSurfaceMaps", (int32_t)(modernMaps && (useNormalMap || useRoughnessMap || useORMMap)));
        float reflectionAmount = 0.0f;
        if (materialReflectionAmount.empty())
            reflectionAmount = 1.0f;
        else if (mesh.materialIndex >= 0 && mesh.materialIndex < (int)materialReflectionAmount.size())
            reflectionAmount = materialReflectionAmount[mesh.materialIndex];
        if (shader) shader->setUniform("uReflectionAmount", reflectionAmount);

        bool useEnvMap = false;
        auto& ren = Engine::instance().renderer();
        if (!isInterior && emapEnabled && ren.sky && ren.sky->emap.loaded && reflectionAmount > 0.0f &&
            !(flags & MatFlag_NeverEnvMap))
            useEnvMap = true;
        if (shader) shader->setUniform("uUseEnvMap", (int32_t)(useEnvMap ? 1 : 0));

        LocalReflection::bind(shader,!isInterior && LocalReflection::available() && torchModernLightingEnabled() &&
            reflectionAmount>0.0f && !(flags & MatFlag_NeverEnvMap));
        bindOriginalDIFMap(*this, mesh, shader);
        mesh.render();
    };

    // Determine which meshes to render for the selected detail level; a
    // shape below its smallest visible size draws nothing.
    std::vector<size_t> renderList;
    {
        const int32_t dl = detailLevel == SelectDetail ? selectDetail() : detailLevel;
        if (dl >= 0 && dl < (int)details.size() && !details[dl].meshIndices.empty()) {
            renderList.reserve(details[dl].meshIndices.size());
            for (int32_t mi : details[dl].meshIndices) {
                if (mi >= 0 && mi < (int)meshes.size())
                    renderList.push_back((size_t)mi);
            }
        } else if (dl >= 0) {
            renderList.reserve(meshes.size());
            for (size_t mi = 0; mi < meshes.size(); mi++)
                renderList.push_back(mi);
        }
    }

    // Pass 1: Opaque meshes
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
    for (size_t mi : renderList) {
        if (meshVisibility(mi) <= 0.01f) continue;

        // Apply material frame animation
        {
            int32_t objForMesh = -1;
            for (size_t oi = 0; oi < objectStartMesh.size(); oi++) {
                if (mi >= (size_t)objectStartMesh[oi] &&
                    mi < (size_t)(objectStartMesh[oi] + objectNumMeshes[oi])) {
                    objForMesh = (int32_t)oi; break;
                }
            }
            int32_t mf = 0;
            if (objForMesh >= 0 && objForMesh < (int32_t)objectMatFrame.size())
                mf = objectMatFrame[objForMesh];
            if (mi < meshTVerts.size())
                meshes[mi].remapUVs(mf, meshTVerts[mi]);
        }

        if (!needsTranslucent(mi) && meshVisibility(mi) > 0.99f)
            renderAnimMesh(mi, false);
    }

    // Pass 2: Translucent meshes
    glDepthMask(GL_FALSE);
    glDepthFunc(GL_LEQUAL);
    for (size_t mi : renderList) {
        if (meshVisibility(mi) <= 0.01f) continue;

        {
            int32_t objForMesh = -1;
            for (size_t oi = 0; oi < objectStartMesh.size(); oi++) {
                if (mi >= (size_t)objectStartMesh[oi] &&
                    mi < (size_t)(objectStartMesh[oi] + objectNumMeshes[oi])) {
                    objForMesh = (int32_t)oi; break;
                }
            }
            int32_t mf = 0;
            if (objForMesh >= 0 && objForMesh < (int32_t)objectMatFrame.size())
                mf = objectMatFrame[objForMesh];
            if (mi < meshTVerts.size())
                meshes[mi].remapUVs(mf, meshTVerts[mi]);
        }

        if ((needsTranslucent(mi) || meshVisibility(mi) <= 0.99f) && !needsAdditive(mi))
            renderAnimMesh(mi, true);
    }
    // Additive effects are the final transparent sub-pass.
    for (size_t mi : renderList) {
        if (meshVisibility(mi) <= 0.01f || !needsAdditive(mi)) continue;
        renderAnimMesh(mi, true);
    }
    if (shader) shader->setUniform("uTint", ColorF{1, 1, 1, 1});

    glDepthMask(GL_TRUE);
    glDepthFunc(GL_LESS);
    glDisable(GL_BLEND);
    glCullFace(GL_BACK);
    glEnable(GL_CULL_FACE);
    if (shader && isInterior && modernInteriorDraw)
        shader->setUniform("uModernInterior", (int32_t)0);
    if (shader) {
        shader->setUniform("uDIFProbes", (int32_t)0);
        shader->setUniform("uDIFMapView", (int32_t)0);
        shader->setUniform("uUseRoomReflection", (int32_t)0);
    }
    if (auto* fogShader = ShaderManager::getDefaultShader()) { fogShader->setUniform("uFogAdditive", (int32_t)0); fogShader->setUniform("uUVShift", Point3F{0, 0, 0}); }
}
