#include "render/modern_ground_cover.h"

#include "render/renderer.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <unordered_map>
#include <vector>

namespace GroundCover {

Material materialKind(std::string_view name) {
    std::string s(name);
    for (auto& ch : s) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    if (s.find("snow") != s.npos || s.find("lava") != s.npos || s.find("lakebed") != s.npos ||
        s.find("ice") != s.npos) return Material::None;
    if (s.find("grass") != s.npos || s.find("moss") != s.npos || s.find("swamp") != s.npos ||
        s.find("sedge") != s.npos) return Material::Plant;
    if (s.find("rock") != s.npos || s.find("gravel") != s.npos || s.find("scree") != s.npos)
        return Material::Stone;
    return Material::None;
}

namespace {
constexpr int parts = 18;
constexpr size_t retainedTiles = 112;
constexpr const char* coverVert = R"(
#version 330 core
layout(location=0) in float aPart;
layout(location=1) in vec4 aCenter; // xyz, rotation
layout(location=2) in vec4 aShape;  // radius, height, rock flag, wind phase
layout(location=3) in vec3 aPaint;
uniform mat4 uView;
uniform mat4 uProjection;
uniform vec3 uCamPos;
uniform vec2 uCoverWind;
uniform float uCoverSeconds;
out vec3 vCoverPos;
out vec3 vCoverColor;
out float vCoverHeight;
out float vCoverKind;
vec2 turned(float a, vec2 p) {
    return vec2(cos(a)*p.x - sin(a)*p.y, sin(a)*p.x + cos(a)*p.y);
}
void main() {
    int index = int(aPart);
    float dist = length(aCenter.xyz - uCamPos);
    float fade = 1.0 - smoothstep(83.0, 111.0, dist);
    vec3 local;
    if (aShape.z > 0.5) {
        int side = index / 3;
        int point = index % 3;
        float angle = (float(side) + float(point == 2)) * 1.04719755 + aCenter.w;
        float irregular = 0.83 + 0.17 * sin(angle * 3.0 + aShape.w);
        vec2 base = vec2(cos(angle),sin(angle)) * aShape.x * irregular;
        local = point == 0 ? vec3(0.12*aShape.x,aShape.y,0.0)
                           : vec3(base.x,-0.045,base.y);
        vCoverColor = aPaint * (0.74 + 0.24 * max(cos(angle - 0.3), 0.0)
                              + (point == 0 ? 0.08 : 0.0));
        vCoverHeight = 0.0;
    } else {
        int blade = index / 6;
        int corner = index % 6;
        float side = (corner == 0 || corner == 3 || corner == 5) ? -1.0 : 1.0;
        bool top = corner == 2 || corner == 4 || corner == 5;
        float h = float(top);
        float angle = aCenter.w + float(blade) * 2.0943951;
        vec2 p = turned(angle, vec2(side * (top ? 0.032 : 0.16) * aShape.x,
                 (top ? 0.49 : 0.18) * aShape.x));
        if (top) p += uCoverWind * (0.08 + 0.10 * sin(uCoverSeconds * 1.75 + aShape.w));
        local = vec3(p.x, h * aShape.y * (0.76 + 0.12 * float(blade)), p.y);
        vCoverHeight = h;
        vCoverColor = aPaint * (0.70 + 0.14 * float(blade) + 0.27 * h);
    }
    vCoverKind = aShape.z;
    vCoverPos = aCenter.xyz + local * fade;
    gl_Position = uProjection * uView * vec4(vCoverPos, 1.0);
}
)";
constexpr const char* coverFrag = R"(
#version 330 core
in vec3 vCoverPos;
in vec3 vCoverColor;
in float vCoverHeight;
in float vCoverKind;
uniform vec3 uCamPos;
uniform vec3 uCoverFogColor;
uniform vec2 uCoverFogRange;
uniform vec4 uCoverFog0;
uniform vec4 uCoverFog1;
uniform vec4 uCoverFog2;
out vec4 FragColor;
void main() {
    vec3 color = vCoverColor;
    if (vCoverKind < 0.5) color *= mix(vec3(0.78, 0.84, 0.67), vec3(1.10,1.04,0.86), vCoverHeight);
    if (uCoverFogRange.y > uCoverFogRange.x) {
        float dist = length(vCoverPos - uCamPos);
        if (dist >= uCoverFogRange.y) discard;
        float t = 1.0 - clamp((dist-uCoverFogRange.x)/(uCoverFogRange.y-uCoverFogRange.x), 0.0, 1.0);
        float haze = 1.0 - t*t;
        vec4 layers[3] = vec4[3](uCoverFog0, uCoverFog1, uCoverFog2);
        float lo = min(vCoverPos.y,uCamPos.y), hi = max(vCoverPos.y,uCamPos.y);
        float vol = 0.0;
        for (int i=0; i<3; ++i) {
            vec4 f=layers[i];
            float part = hi-lo > 0.01 ? max(0.0,min(hi,f.z)-max(lo,f.y))/(hi-lo)
                      : float(lo>=f.y && lo<=f.z);
            vol += dist * f.x * f.w * part;
        }
        color = mix(color, uCoverFogColor, clamp(vol+haze,0.0,1.0));
    }
    FragColor = vec4(clamp(color,0.0,1.0),1.0);
}
)";

struct Instance {
    std::array<float,4> center, shape;
    std::array<float,3> paint;
};
struct Tile {
    GLuint vao = 0, buffer = 0;
    GLsizei count = 0;
    uint64_t frame = 0;
    void release() {
        if (vao) glDeleteVertexArrays(1, &vao);
        if (buffer) glDeleteBuffers(1, &buffer);
    }
};

float volumeWeight(const TerrainBlock& terrain, size_t index, size_t slot) {
    const auto& weights = slot < 4 ? terrain.splatPixels0 : terrain.splatPixels1;
    const size_t at = index * 4 + slot % 4;
    return at < weights.size() ? weights[at] / 255.0f : 0.0f;
}

uint64_t key(int x, int z) { return (uint64_t(uint32_t(x)) << 32) | uint32_t(z); }
} // namespace

struct Pass::Impl {
    explicit Impl(uint32_t key) : seed(key) {}
    Shader shader;
    GLuint partsBuffer = 0;
    uint32_t seed;
    uint64_t frame = 0;
    bool triedShader = false;
    std::unordered_map<uint64_t,Tile> tiles;
};

Pass::Pass(uint32_t seed) : impl(std::make_unique<Impl>(seed)) {}
Pass::~Pass() {
    if (!SDL_GL_GetCurrentContext()) { impl->shader.id = 0; return; }
    for (auto& [_, t] : impl->tiles) t.release();
    if (impl->partsBuffer) glDeleteBuffers(1, &impl->partsBuffer);
}

void Pass::draw(Renderer& renderer, TerrainBlock& terrain, Point3F camera,
                Point3F sun, ColorF ambient, ColorF sunlight, bool fog,
                ColorF fogColor, float fogStart, float fogEnd, const ColorF (&volumes)[3],
                Point2F wind, float seconds, const Exclusion& excluded) {
    if (!terrain.loaded || terrain.size < 2 || !(terrain.squareSize > 0.0f) ||
        !std::isfinite(camera.x) || !std::isfinite(camera.y) || !std::isfinite(camera.z) ||
        std::fabs(camera.x) > 1e5f || std::fabs(camera.z) > 1e5f) return;
    auto& state = *impl;
    if (!state.triedShader) {
        state.triedShader = true;
        if (state.shader.load(coverVert, coverFrag)) {
            float corners[parts];
            for (int i = 0; i < parts; ++i) corners[i] = (float)i;
            glGenBuffers(1, &state.partsBuffer);
            glBindBuffer(GL_ARRAY_BUFFER, state.partsBuffer);
            glBufferData(GL_ARRAY_BUFFER, sizeof(corners), corners, GL_STATIC_DRAW);
        }
    }
    if (!state.shader.loaded || !state.partsBuffer) return;
    const GLboolean cull = glIsEnabled(GL_CULL_FACE);
    const GLboolean blend = glIsEnabled(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    auto& shader = state.shader;
    shader.bind();
    shader.setUniform("uProjection", renderer.projection);
    shader.setUniform("uView", renderer.view);
    shader.setUniform("uCamPos", camera);
    shader.setUniform("uCoverWind", wind);
    shader.setUniform("uCoverSeconds", seconds);
    shader.setUniform("uCoverFogColor", Point3F{fogColor.r,fogColor.g,fogColor.b});
    shader.setUniform("uCoverFogRange", fog ? Point2F{fogStart,fogEnd} : Point2F{0,0});
    shader.setUniform("uCoverFog0", volumes[0]);shader.setUniform("uCoverFog1", volumes[1]);shader.setUniform("uCoverFog2",volumes[2]);
    std::array<Material,6> materials{};
    for (size_t i = 0; i < terrain.textureNames.size() && i < materials.size(); ++i)
        materials[i] = materialKind(terrain.textureNames[i]);
    const int minX=(int)std::floor((camera.x-drawRadius)/tileSpan), maxX=(int)std::floor((camera.x+drawRadius)/tileSpan);
    const int minZ=(int)std::floor((camera.z-drawRadius)/tileSpan), maxZ=(int)std::floor((camera.z+drawRadius)/tileSpan);
    ++state.frame;
    for (int tz=minZ;tz<=maxZ;++tz) for (int tx=minX;tx<=maxX;++tx) {
        const float x0=tx*tileSpan,z0=tz*tileSpan;
        const float dx=camera.x-std::clamp(camera.x,x0,x0+tileSpan);
        const float dz=camera.z-std::clamp(camera.z,z0,z0+tileSpan);
        if (dx*dx+dz*dz>drawRadius*drawRadius) continue;
        auto [it, isNew] = state.tiles.try_emplace(key(tx,tz));
        auto& tile = it->second;
        tile.frame = state.frame;
        if (isNew) {
            uint32_t random = tileSeed(state.seed, tx, tz);
            std::vector<Instance> instances;
            instances.reserve(samplesPerAxis*samplesPerAxis);
            for (int j=0;j<samplesPerAxis;++j) for (int i=0;i<samplesPerAxis;++i) {
                // Consume the entire sample before filtering so all future
                // placements are independent of exclusions and render order.
                const Patch seed = candidate(random,tx,tz,i,j);
                if (!terrain.contains(seed.x,seed.z) || terrain.isEmptySquare(seed.x,seed.z)) continue;
                const int ix=(int)std::floor((seed.x-terrain.worldOffset.x)/terrain.squareSize);
                const int iz=(int)std::floor((terrain.worldOffset.z-seed.z)/terrain.squareSize);
                const auto wrap=[&](int p){ return (p%terrain.size+terrain.size)%terrain.size; };
                const size_t texel=(size_t)wrap(iz)*terrain.size+wrap(ix);
                float grass=0.0f,rock=0.0f;
                for (size_t m=0;m<materials.size();++m) {
                    const float weight=volumeWeight(terrain,texel,m);
                    if (materials[m]==Material::Plant) grass+=weight;
                    if (materials[m]==Material::Stone) rock+=weight;
                }
                const bool plant=grass>=0.22f && seed.pick<std::min(0.9f,grass*1.25f);
                const bool stone=!plant && rock>=0.4f && seed.pick>0.80f;
                if (!plant && !stone) continue;
                const float h=terrain.sampleHeight(seed.x,seed.z);
                const float gx=terrain.sampleHeight(seed.x+0.8f,seed.z)-terrain.sampleHeight(seed.x-0.8f,seed.z);
                const float gz=terrain.sampleHeight(seed.x,seed.z+0.8f)-terrain.sampleHeight(seed.x,seed.z-0.8f);
                if (std::hypot(gx,gz)>(plant?1.22f:0.92f) || excluded({seed.x,h,seed.z})) continue;
                const Point3F tint=terrain.sampleBounceTint(seed.x,seed.z);
                const float baked=terrain.sampleLightmapNdotL(seed.x,seed.z);
                const float sunAmount=baked>=0 ? baked : std::max(0.0f,sun.y);
                const float variation=0.81f+0.36f*seed.color;
                auto light=[&](float ground,float hue,float a,float s){
                    return std::min(1.0f,(0.67f*ground+0.33f*hue)*std::clamp(a+s*sunAmount,0.22f,1.0f)*variation);
                };
                constexpr Point3F blades{0.24f,0.32f,0.105f}, stones{0.35f,0.34f,0.31f};
                const Point3F hue = plant ? blades : stones;
                instances.push_back({{seed.x,h-0.025f,seed.z,seed.angle},
                    {plant?0.23f+0.39f*seed.scale:0.24f+0.34f*seed.scale,
                     plant?0.24f+0.55f*seed.scale:0.12f+0.19f*seed.scale,
                     stone?1.0f:0.0f,seed.color*6.2831853f},
                    {light(tint.x,hue.x,ambient.r,sunlight.r),light(tint.y,hue.y,ambient.g,sunlight.g),
                     light(tint.z,hue.z,ambient.b,sunlight.b)}});
            }
            if (!instances.empty()) {
                glGenVertexArrays(1,&tile.vao);
                glGenBuffers(1,&tile.buffer);
                glBindVertexArray(tile.vao);
                glBindBuffer(GL_ARRAY_BUFFER,state.partsBuffer);
                glVertexAttribPointer(0,1,GL_FLOAT,GL_FALSE,sizeof(float),nullptr);
                glEnableVertexAttribArray(0);
                glBindBuffer(GL_ARRAY_BUFFER,tile.buffer);
                glBufferData(GL_ARRAY_BUFFER,instances.size()*sizeof(Instance),instances.data(),GL_STATIC_DRAW);
                glVertexAttribPointer(1,4,GL_FLOAT,GL_FALSE,sizeof(Instance),(void*)offsetof(Instance,center));
                glVertexAttribPointer(2,4,GL_FLOAT,GL_FALSE,sizeof(Instance),(void*)offsetof(Instance,shape));
                glVertexAttribPointer(3,3,GL_FLOAT,GL_FALSE,sizeof(Instance),(void*)offsetof(Instance,paint));
                for (GLuint a=1;a<=3;++a) {glEnableVertexAttribArray(a);glVertexAttribDivisor(a,1);}
                tile.count=(GLsizei)instances.size();
            }
        }
        if (tile.count) {
            glBindVertexArray(tile.vao);
            glDrawArraysInstanced(GL_TRIANGLES,0,parts,tile.count);
        }
    }
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER,0);
    if (cull) glEnable(GL_CULL_FACE);
    if (blend) glEnable(GL_BLEND);
    while (state.tiles.size()>retainedTiles) {
        const auto oldest=std::min_element(state.tiles.begin(),state.tiles.end(),
            [](const auto& a,const auto& b){return a.second.frame<b.second.frame;});
        oldest->second.release();
        state.tiles.erase(oldest);
    }
}
} // namespace GroundCover
