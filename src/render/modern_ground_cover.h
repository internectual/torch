#pragma once

#include "core/math.h"
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

class Renderer;
struct TerrainBlock;

namespace GroundCover {
constexpr float tileSpan = 32.0f;
constexpr float drawRadius = 88.0f;
constexpr int samplesPerAxis = 7;

struct LodRange { float fadeStart, reach; };
inline constexpr LodRange lodRange(int kind) {
    if (kind == 0) return {38.0f, 68.0f};       // grass blades
    if (kind == 1) return {23.0f, 39.0f};       // stones
    if (kind == 2) return {22.0f, 36.0f};       // exposed roots
    if (kind == 3) return {16.0f, 30.0f};       // vines
    if (kind == 4) return {13.0f, 26.0f};       // broad leaves
    if (kind == 8) return {83.0f, 88.0f};       // distant grass cover
    if (kind == 9) return {19.0f, 36.0f};       // hillside sod and exposed earth
    return {16.0f, 30.0f};                      // litter and gravel
}

inline float coverCutoff(float rank) {
    if (rank <= 1.0f / 3.0f) return 88.0f;
    if (rank <= 0.5f) return 88.0f - 23.0f * ((rank - 1.0f / 3.0f) / (0.5f - 1.0f / 3.0f));
    return 65.0f - 23.0f * ((rank - 0.5f) / 0.5f);
}

inline bool withinLodRange(int kind, float dx, float dy, float dz, float cutoff = 88.0f) {
    const float reach = kind == 8 ? cutoff : lodRange(kind).reach;
    return dx * dx + dy * dy + dz * dz < reach * reach;
}

inline bool allowed(bool modern, bool requested, bool commander, bool live) {
    return modern && requested && !commander && !live;
}

inline uint32_t mixBits(uint32_t v) {
    v = (v ^ (v >> 16)) * 0x7feb352du;
    v = (v ^ (v >> 15)) * 0x846ca68bu;
    return v ^ (v >> 16);
}

inline uint32_t missionSeed(std::string_view name) {
    const auto slash = name.find_last_of("/\\");
    if (slash != std::string_view::npos) name.remove_prefix(slash + 1);
    if (name.size() >= 4) {
        const auto ext = name.substr(name.size() - 4);
        if (ext[0] == '.' && (ext[1] == 'm' || ext[1] == 'M') &&
            (ext[2] == 'i' || ext[2] == 'I') && (ext[3] == 's' || ext[3] == 'S'))
            name.remove_suffix(4);
    }
    uint32_t v = 2166136261u;
    for (unsigned char ch : name) {
        if (ch >= 'A' && ch <= 'Z') ch = ch + 'a' - 'A';
        v = (v ^ ch) * 16777619u;
    }
    return mixBits(v);
}

inline uint32_t tileSeed(uint32_t mission, int x, int z) {
    return mixBits(mission ^ mixBits(uint32_t(x) + 0x9168ef8bu) ^
                           mixBits(uint32_t(z) + 0xccac2e65u));
}
inline float random01(uint32_t& state) {
    state += 0x9e3779b9u;
    return (mixBits(state) >> 8) * (1.0f / 16777216.0f);
}

struct Patch { float x, z, pick, angle, scale, color; };
struct BankZone { float x, z, sizeX, sizeZ, level; };
struct TreeRoot {
    float x, z, radius;
    std::array<float,8> contour{};
    std::array<Point2F,8> barkUV{};
    float stemRadius = 0.35f;
    uint32_t barkTexture = 0;
};

inline Patch candidate(uint32_t& state, int tileX, int tileZ, int column, int row) {
    constexpr float step = tileSpan / samplesPerAxis;
    return {tileX * tileSpan + (column + 0.08f + random01(state) * 0.84f) * step,
            tileZ * tileSpan + (row + 0.08f + random01(state) * 0.84f) * step,
            random01(state), random01(state) * 6.283185307f, random01(state), random01(state)};
}

enum class Material { None, Plant, Stone };
Material materialKind(std::string_view name);

class Pass {
public:
    explicit Pass(uint32_t seed);
    ~Pass();
    Pass(const Pass&) = delete;
    Pass& operator=(const Pass&) = delete;
    using Exclusion = std::function<bool(Point3F)>;
    void draw(Renderer&, TerrainBlock&, Point3F camera, Point3F sun, ColorF ambient,
              ColorF sunlight, bool fog, ColorF fogColor, float fogStart, float fogEnd,
              const ColorF (&volumes)[3], Point2F wind, float seconds,
              const std::vector<TreeRoot>& treeRoots,
              const std::vector<BankZone>& swampBanks, const Exclusion&);
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
} // namespace GroundCover
