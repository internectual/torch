#include "render/dif_loader.h"
#include "render/modern_interior.h"
#include "core/console.h"
#include "core/engine.h"
#include "fs/file_system.h"
#include "stb_image.h"
#include "won/won_json.h"
#include <cstring>
#include <cmath>
#include <algorithm>
#include <map>
#include <tuple>
#include <unordered_map>
#include <zlib.h>
#include <GL/glew.h>
#include <climits>

// ─── Read Helpers ────────────────────────────────────────────────

static uint8_t readU8(const uint8_t*& ptr, size_t& rem) {
    if (rem < 1) return 0;
    uint8_t v = *ptr;
    ptr += 1; rem -= 1;
    return v;
}

static uint16_t readU16(const uint8_t*& ptr, size_t& rem) {
    if (rem < 2) return 0;
    uint16_t v;
    memcpy(&v, ptr, 2);
    ptr += 2; rem -= 2;
    return v;
}

static uint32_t readU32(const uint8_t*& ptr, size_t& rem) {
    if (rem < 4) return 0;
    uint32_t v;
    memcpy(&v, ptr, 4);
    ptr += 4; rem -= 4;
    return v;
}

static float readF32(const uint8_t*& ptr, size_t& rem) {
    if (rem < 4) return 0;
    float v;
    memcpy(&v, ptr, 4);
    ptr += 4; rem -= 4;
    return v;
}

// Sanity cap on attacker-controlled element counts to prevent bad_alloc / hangs.
static const uint32_t kMaxDIFCount = 1u << 16; // bounded elements per array
static const uint32_t kMaxDetailLevels = 64;
static inline uint32_t capU32(uint32_t v) { return v > kMaxDIFCount ? kMaxDIFCount : v; }

// ─── Helper: triangle strip → indexed triangles (matching TGE emitPrimitive) ──

struct TriFan {
    uint32_t windingStart;
    uint32_t windingCount;
};

static void stripToTriangles(const std::vector<uint32_t>& windVerts,
                             std::vector<uint32_t>& outIndices,
                             uint32_t baseIndex = 0)
{
    uint32_t numPoints = (uint32_t)windVerts.size();
    if (numPoints < 3) return;

    for (uint32_t i = 2; i < numPoints; ++i) {
        outIndices.push_back(baseIndex + windVerts[i - 2]);
        outIndices.push_back(baseIndex + windVerts[i % 2 ? i - 1 : i]);
        outIndices.push_back(baseIndex + windVerts[i % 2 ? i : i - 1]);
    }
}

// ─── Texture resolution ────────────────────────────────────────

static bool isDIFMarkerMaterial(const std::string& matName) {
    std::string name = matName;
    for (char& c : name) c = (char)std::tolower((unsigned char)c);
    const auto slash = name.rfind('/');
    const std::string marker = slash == std::string::npos ? name : name.substr(slash + 1);
    return marker == "null" || marker == "origin" ||
           marker == "trigger" || marker == "forcefield";
}

static Texture resolveDIFTexture(const std::string& matName) {
    Texture tex;
    if (matName.empty()) return tex;
    auto& fs = Engine::instance().fs();

    std::string lower = matName;
    for (auto& c : lower) c = (char)std::tolower((unsigned char)c);

    std::vector<std::string> candidates;
    candidates.push_back("textures/" + lower);
    candidates.push_back(lower);

    std::string base = lower;
    for (auto* se : {".lbioderm", ".ifl", ".iflod", ".dml", ".mis", ".png", ".bm8", ".jpg", ".tga", ".dds"}) {
        size_t seLen = strlen(se);
        if (base.size() > seLen && base.rfind(se) == base.size() - seLen) {
            base = base.substr(0, base.size() - seLen);
            break;
        }
    }
    if (base != lower) {
        candidates.push_back("textures/" + base);
        candidates.push_back(base);
    }

    for (auto& cand : candidates) {
        Texture candidate;
        if (Renderer::loadTextureAsset(fs, cand.c_str(), candidate)) return candidate;
    }
    return tex;
}

static bool profileMarksExteriorFixture(const Texture& texture) {
    if (texture.resolvedAssetPath.empty()) return false;
    std::string text;
    if (!Renderer::readTextureRenderProfile(Engine::instance().fs(), texture.resolvedAssetPath, text)) return false;
    try {
        const auto profile = won::Json::parse(text);
        const auto* value = profile.find("exteriorFixture");
        return profile.isObject() && value && value->isBool() && value->asBool();
    } catch (...) {
        return false;
    }
}

static int profileInteriorRockFamily(const Texture& texture) {
    if (texture.resolvedAssetPath.empty()) return 0;
    std::string text;
    if (!Renderer::readTextureRenderProfile(Engine::instance().fs(), texture.resolvedAssetPath, text)) return 0;
    try {
        const auto profile = won::Json::parse(text);
        const auto* family = profile.find("rockFamily");
        if (!profile.isObject() || !family || !family->isString()) return 0;
        if (family->asString() == "badlands") return 1;
        if (family->asString() == "lush") return 2;
        if (family->asString() == "lava") return 3;
    } catch (...) {}
    return 0;
}

// ─── Interior Surface ────────────────────────────────────────────

struct DIFSurface {
    uint32_t windingStart;
    uint8_t windingCount;
    uint16_t planeIndex;
    uint16_t textureIndex;
    uint32_t texGenIndex;
    uint8_t surfaceFlags;
    uint32_t fanMask;
    uint16_t encodedTexGen;
    float texGenOffsetX, texGenOffsetY;
    uint16_t lightCount;
    uint32_t lightStateInfoStart;
    uint8_t mapOffsetX, mapOffsetY;
    uint8_t mapSizeX, mapSizeY;
};

// ─── Interior parsing state ──────────────────────────────────────

struct DIFInterior {
    uint32_t detailLevel;
    float minPixels;
    float bbox[6];
    float sphere[4];
    bool hasAlarmState;

    // Planes
    std::vector<float> uniqueNormals;
    std::vector<uint16_t> planeNormalIndices;
    std::vector<float> planeD;

    // Points (Point3F only, no fog coord padding)
    std::vector<float> points;

    // Point visibility
    std::vector<uint8_t> pointVisibility;

    // TexGen planes
    std::vector<float> texGenEqs;

    // BSP
    struct BSPNode {
        uint16_t planeIndex;
        uint16_t frontIndex;
        uint16_t backIndex;
    };
    std::vector<BSPNode> bspNodes;

    struct BSPSolidLeaf {
        uint32_t surfaceIndex;
        uint16_t surfaceCount;
    };
    std::vector<BSPSolidLeaf> bspSolidLeaves;

    // Material list (from MaterialList::read)
    std::vector<std::string> matNames;

    // Windings
    std::vector<uint32_t> windings;
    std::vector<TriFan> windingIndices;

    // Zones
    struct Zone {
        uint16_t portalStart, portalCount;
        uint32_t surfaceStart;
        uint16_t surfaceCount;
        uint16_t flags;
    };
    std::vector<Zone> zones;
    std::vector<uint16_t> zoneSurfaces;
    std::vector<uint16_t> zonePortalList;

    // Portals
    struct Portal {
        uint16_t planeIndex;
        uint16_t triFanCount;
        uint32_t triFanStart;
        uint16_t zoneFront, zoneBack;
    };
    std::vector<Portal> portals;

    // Surfaces
    std::vector<DIFSurface> surfaces;

    // Lightmap indices (always read)
    std::vector<uint8_t> normalLMapIndices;
    std::vector<uint8_t> alarmLMapIndices;

    // Null surfaces
    struct NullSurface {
        uint32_t windingStart;
        uint16_t planeIndex;
        uint8_t surfaceFlags;
        uint8_t windingCount;
    };
    std::vector<NullSurface> nullSurfaces;

    // Lightmaps
    struct LMapEntry {
        std::vector<uint8_t> pngData;
        bool keep;
    };
    std::vector<LMapEntry> lightmapEntries;

    // Solid leaf surfaces
    std::vector<uint32_t> solidLeafSurfaces;

    // Interior::mNameBuffer (light names by offset)
    std::vector<char> nameBuffer;

    // Animated lights
    std::vector<DIFAnimatedLight> animatedLights;
    std::vector<DIFLightState> lightStates;
    std::vector<DIFLightStateData> lightStateData;
    std::vector<uint8_t> lightStateBuffer;

    // Ambient colours (ColorI, base + alarm)
    uint8_t baseAmbient[4] = {0, 0, 0, 0};
    uint8_t alarmAmbient[4] = {0, 0, 0, 0};

    // Convex hull data for collision
    struct ConvexHull {
        float minX, maxX, minY, maxY, minZ, maxZ;
        uint32_t surfaceStart;
        uint16_t surfaceCount;
    };
    std::vector<ConvexHull> hulls;
    std::vector<uint32_t> hullSurfaceIndices;
    std::vector<uint32_t> hullIndices;
    std::vector<uint16_t> hullPlaneIndices;
};

// ─── Read a single Interior (detail level) ──────────────────────

static bool readInterior(const uint8_t*& ptr, size_t& rem, DIFInterior& out) {
    uint32_t fileVersion = capU32(readU32(ptr, rem));
    if (fileVersion != 0) {
        Console::instance().printf(LogLevel::Warn, "DIF: unexpected Interior version %u (expected 0)", fileVersion);
        return false;
    }

    out.detailLevel = readU32(ptr, rem);
    out.minPixels = readF32(ptr, rem);

    for (int i = 0; i < 6; i++) out.bbox[i] = readF32(ptr, rem);
    for (int i = 0; i < 4; i++) out.sphere[i] = readF32(ptr, rem);

    out.hasAlarmState = readU8(ptr, rem) != 0;

    uint32_t numLightStateEntries = capU32(readU32(ptr, rem));
    (void)numLightStateEntries;

    // ── Planes (indexed encoding) ──
    uint32_t uniqueNormalCount = capU32(readU32(ptr, rem));
    out.uniqueNormals.reserve(uniqueNormalCount * 3);
    for (uint32_t i = 0; i < uniqueNormalCount; i++) {
        out.uniqueNormals.push_back(readF32(ptr, rem));
        out.uniqueNormals.push_back(readF32(ptr, rem));
        out.uniqueNormals.push_back(readF32(ptr, rem));
    }

    uint32_t planeCount = capU32(readU32(ptr, rem));
    out.planeNormalIndices.reserve(planeCount);
    out.planeD.reserve(planeCount);
    for (uint32_t i = 0; i < planeCount; i++) {
        out.planeNormalIndices.push_back(readU16(ptr, rem));
        out.planeD.push_back(readF32(ptr, rem));
    }

    // ── Points (Point3F only, no fog coord) ──
    uint32_t pointCount = capU32(readU32(ptr, rem));
    out.points.reserve(pointCount * 3);
    for (uint32_t i = 0; i < pointCount; i++) {
        float x = readF32(ptr, rem);
        float y = readF32(ptr, rem);
        float z = readF32(ptr, rem);
        out.points.push_back(x);
        out.points.push_back(y);
        out.points.push_back(z);
    }

    // ── Point visibility ──
    uint32_t pointVisCount = capU32(readU32(ptr, rem));
    out.pointVisibility.resize(pointVisCount);
    for (uint32_t i = 0; i < pointVisCount; i++)
        out.pointVisibility[i] = readU8(ptr, rem);

    // ── TexGen planes ──
    uint32_t texGenCount = capU32(readU32(ptr, rem));
    out.texGenEqs.reserve(texGenCount * 8);
    for (uint32_t i = 0; i < texGenCount; i++) {
        for (int j = 0; j < 8; j++) out.texGenEqs.push_back(readF32(ptr, rem));
    }

    // ── BSP nodes ──
    uint32_t nodeCount = capU32(readU32(ptr, rem));
    out.bspNodes.resize(nodeCount);
    for (uint32_t i = 0; i < nodeCount; i++) {
        out.bspNodes[i].planeIndex = readU16(ptr, rem);
        out.bspNodes[i].frontIndex = readU16(ptr, rem);
        out.bspNodes[i].backIndex = readU16(ptr, rem);
    }

    // ── BSP solid leaves ──
    uint32_t leafCount = capU32(readU32(ptr, rem));
    out.bspSolidLeaves.resize(leafCount);
    for (uint32_t i = 0; i < leafCount; i++) {
        out.bspSolidLeaves[i].surfaceIndex = readU32(ptr, rem);
        out.bspSolidLeaves[i].surfaceCount = readU16(ptr, rem);
    }

    // ── Material list (MaterialList::read format) ──
    // U8 BINARY_FILE_VERSION, U32 count, then (U8 length, string) per entry
    uint8_t mlVersion = readU8(ptr, rem);
    if (mlVersion != 1 && mlVersion != 2) {
        Console::instance().printf(LogLevel::Warn, "DIF: unexpected MaterialList version %u", mlVersion);
    }
    (void)mlVersion;
    uint32_t matCount = capU32(readU32(ptr, rem));
    out.matNames.reserve(matCount);
    for (uint32_t i = 0; i < matCount; i++) {
        uint8_t strLen = readU8(ptr, rem);
        if (strLen > rem) {
            out.matNames.push_back("");
            break;
        }
        out.matNames.push_back(std::string((const char*)ptr, strLen));
        ptr += strLen; rem -= strLen;
    }

    // ── Windings ──
    uint32_t windingCount = capU32(readU32(ptr, rem));
    out.windings.reserve(windingCount);
    for (uint32_t i = 0; i < windingCount; i++) {
        out.windings.push_back(readU32(ptr, rem));
    }

    // ── Winding indices (TriFans) ──
    uint32_t fanCount = capU32(readU32(ptr, rem));
    out.windingIndices.resize(fanCount);
    for (uint32_t i = 0; i < fanCount; i++) {
        out.windingIndices[i].windingStart = readU32(ptr, rem);
        out.windingIndices[i].windingCount = readU32(ptr, rem);
    }

    // ── Zones ──
    uint32_t zoneCount = capU32(readU32(ptr, rem));
    out.zones.resize(zoneCount);
    for (uint32_t i = 0; i < zoneCount; i++) {
        out.zones[i].portalStart = readU16(ptr, rem);
        out.zones[i].portalCount = readU16(ptr, rem);
        out.zones[i].surfaceStart = readU32(ptr, rem);
        out.zones[i].surfaceCount = readU16(ptr, rem);
        out.zones[i].flags = readU16(ptr, rem);
    }

    // ── Zone surfaces ──
    uint32_t zoneSurfaceCount = capU32(readU32(ptr, rem));
    out.zoneSurfaces.resize(zoneSurfaceCount);
    for (uint32_t i = 0; i < zoneSurfaceCount; i++) {
        out.zoneSurfaces[i] = readU16(ptr, rem);
    }

    // ── Zone portal list ──
    uint32_t zonePortalCount = capU32(readU32(ptr, rem));
    out.zonePortalList.resize(zonePortalCount);
    for (uint32_t i = 0; i < zonePortalCount; i++) {
        out.zonePortalList[i] = readU16(ptr, rem);
    }

    // ── Portals ──
    uint32_t portalCount = capU32(readU32(ptr, rem));
    out.portals.resize(portalCount);
    for (uint32_t i = 0; i < portalCount; i++) {
        out.portals[i].planeIndex = readU16(ptr, rem);
        out.portals[i].triFanCount = readU16(ptr, rem);
        out.portals[i].triFanStart = readU32(ptr, rem);
        out.portals[i].zoneFront = readU16(ptr, rem);
        out.portals[i].zoneBack = readU16(ptr, rem);
    }

    // ── Surfaces ──
    uint32_t surfaceCount = capU32(readU32(ptr, rem));
    out.surfaces.resize(surfaceCount);
    for (uint32_t i = 0; i < surfaceCount; i++) {
        auto& s = out.surfaces[i];
        s.windingStart = readU32(ptr, rem);
        s.windingCount = readU8(ptr, rem);
        s.planeIndex = readU16(ptr, rem);
        s.textureIndex = readU16(ptr, rem);
        s.texGenIndex = readU32(ptr, rem);
        s.surfaceFlags = readU8(ptr, rem);
        // No padding here - fanMask follows immediately
        s.fanMask = readU32(ptr, rem);
        // Lightmap texgen: U16 encoded + F32 offsetX + F32 offsetY
        s.encodedTexGen = readU16(ptr, rem);
        s.texGenOffsetX = readF32(ptr, rem);
        s.texGenOffsetY = readF32(ptr, rem);
        s.lightCount = readU16(ptr, rem);
        s.lightStateInfoStart = readU32(ptr, rem);
        s.mapOffsetX = readU8(ptr, rem);
        s.mapOffsetY = readU8(ptr, rem);
        s.mapSizeX = readU8(ptr, rem);
        s.mapSizeY = readU8(ptr, rem);
    }

    // ── Normal lightmap indices (always read) ──
    uint32_t normalLMapCount = capU32(readU32(ptr, rem));
    out.normalLMapIndices.resize(normalLMapCount);
    for (uint32_t i = 0; i < normalLMapCount; i++) {
        out.normalLMapIndices[i] = readU8(ptr, rem);
    }

    // ── Alarm lightmap indices (always read) ──
    uint32_t alarmLMapCount = capU32(readU32(ptr, rem));
    out.alarmLMapIndices.resize(alarmLMapCount);
    for (uint32_t i = 0; i < alarmLMapCount; i++) {
        out.alarmLMapIndices[i] = readU8(ptr, rem);
    }

    // ── Null surfaces ──
    uint32_t nullSurfaceCount = capU32(readU32(ptr, rem));
    out.nullSurfaces.resize(nullSurfaceCount);
    for (uint32_t i = 0; i < nullSurfaceCount; i++) {
        auto& ns = out.nullSurfaces[i];
        ns.windingStart = readU32(ptr, rem);
        ns.planeIndex = readU16(ptr, rem);
        ns.surfaceFlags = readU8(ptr, rem);
        ns.windingCount = readU8(ptr, rem);
    }

    // ── Lightmaps ──
    // PNG data is stored raw (no size prefix), self-delimiting via IEND chunk
    // PNG chunk lengths are big-endian
    uint32_t lightmapCount = capU32(readU32(ptr, rem));
    out.lightmapEntries.resize(lightmapCount);
    static const uint8_t s_pngMagic[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    for (uint32_t i = 0; i < lightmapCount; i++) {
        if (rem >= 8 && memcmp(ptr, s_pngMagic, 8) == 0) {
            const uint8_t* scan = ptr + 8;
            size_t scanRem = rem - 8;
            bool foundEnd = false;
            int safety = 100000;
            while (scanRem >= 12 && --safety > 0) {
                uint32_t chunkLen = ((uint32_t)scan[0] << 24) | ((uint32_t)scan[1] << 16) |
                                    ((uint32_t)scan[2] << 8) | (uint32_t)scan[3];
                if (memcmp(scan + 4, "IEND", 4) == 0) {
                    uint32_t pngSize = (uint32_t)(scan + 12 - ptr);
                    out.lightmapEntries[i].pngData.assign(ptr, ptr + pngSize);
                    ptr += pngSize; rem -= pngSize;
                    foundEnd = true;
                    break;
                }
                uint32_t skip = chunkLen + 12;
                if (skip > scanRem) skip = (uint32_t)scanRem;
                if (skip < 12) skip = 12; // minimum forward progress
                scan += skip;
                scanRem -= skip;
            }
            if (!foundEnd) {
                out.lightmapEntries[i].keep = false;
                continue;
            }
        }
        out.lightmapEntries[i].keep = (readU8(ptr, rem) != 0);
    }

    // ── Solid leaf surfaces ──
    uint32_t slsCount = capU32(readU32(ptr, rem));
    out.solidLeafSurfaces.resize(slsCount);
    for (uint32_t i = 0; i < slsCount; i++) {
        out.solidLeafSurfaces[i] = readU32(ptr, rem);
    }

    // ── Animated lights ──
    uint32_t animLightCount = capU32(readU32(ptr, rem));
    out.animatedLights.resize(animLightCount);
    for (auto& light : out.animatedLights) {
        light.nameIndex = readU32(ptr, rem);
        light.stateIndex = readU32(ptr, rem);
        light.stateCount = readU16(ptr, rem);
        light.flags = readU16(ptr, rem);
        light.duration = readU32(ptr, rem);
    }

    // ── Light states ──
    uint32_t lightStateCount = capU32(readU32(ptr, rem));
    out.lightStates.resize(lightStateCount);
    for (auto& state : out.lightStates) {
        for (uint8_t& c : state.color) c = readU8(ptr, rem);
        state.activeTime = readU32(ptr, rem);
        state.dataIndex = readU32(ptr, rem);
        state.dataCount = readU16(ptr, rem);
    }

    // ── State data ──
    uint32_t stateDataCount = capU32(readU32(ptr, rem));
    out.lightStateData.resize(stateDataCount);
    for (auto& data : out.lightStateData) {
        data.surfaceIndex = readU32(ptr, rem);
        data.mapIndex = readU32(ptr, rem);
        data.lightStateIndex = readU16(ptr, rem);
    }

    // ── State data buffer ──
    uint32_t stateDataBufSize = readU32(ptr, rem);
    readU32(ptr, rem); // flags (always 0)
    if (stateDataBufSize > rem) stateDataBufSize = (uint32_t)rem;
    out.lightStateBuffer.assign(ptr, ptr + stateDataBufSize);
    ptr += stateDataBufSize; rem -= stateDataBufSize;

    // ── Name buffer ──
    uint32_t nameBufSize = readU32(ptr, rem);
    if (nameBufSize > rem) nameBufSize = (uint32_t)rem;
    out.nameBuffer.assign(ptr, ptr + nameBufSize);
    ptr += nameBufSize; rem -= nameBufSize;

    // ── Sub-objects ──
    // InteriorSubObject::readISO reads U32 key, then tag-dependent data.
    // MirrorSubObject (key=0): adds U32 dl, U32 zone, F32 alpha, U32 sc, U32 ss, 3xF32
    // Other keys: only the U32 key is consumed (readISO returns NULL)
    uint32_t subObjectCount = capU32(readU32(ptr, rem));
    for (uint32_t i = 0; i < subObjectCount; i++) {
        uint32_t key = capU32(readU32(ptr, rem));
        if (key == 0) { // MirrorSubObjectKey
            readU32(ptr, rem); readU32(ptr, rem); readF32(ptr, rem);
            readU32(ptr, rem); readU32(ptr, rem);
            readF32(ptr, rem); readF32(ptr, rem); readF32(ptr, rem);
        }
    }

    // ── Convex hulls (52 bytes each, no padding between fields) ──
    uint32_t hullCount = capU32(readU32(ptr, rem));
    out.hulls.resize(hullCount);
    for (uint32_t i = 0; i < hullCount; i++) {
        auto& h = out.hulls[i];
        readU32(ptr, rem);             // hullStart
        readU16(ptr, rem);             // hullCount (U16, no padding)
        h.minX = readF32(ptr, rem); h.maxX = readF32(ptr, rem);
        h.minY = readF32(ptr, rem); h.maxY = readF32(ptr, rem);
        h.minZ = readF32(ptr, rem); h.maxZ = readF32(ptr, rem);
        h.surfaceStart = readU32(ptr, rem);
        h.surfaceCount = readU16(ptr, rem);
        readU32(ptr, rem);             // planeStart
        readU32(ptr, rem);             // polyListPlaneStart
        readU32(ptr, rem);             // polyListPointStart
        readU32(ptr, rem);             // polyListStringStart
    }

    auto readVecU8 = [&]() { uint32_t n = capU32(readU32(ptr, rem)); size_t nb = n; if (nb > rem) nb = rem; ptr += nb; rem -= nb; };
    auto readVecU16 = [&](std::vector<uint16_t>& v) { uint32_t n = capU32(readU32(ptr, rem)); v.resize(n); for (uint32_t i = 0; i < n && rem >= 2; i++) v[i] = readU16(ptr, rem); };
    auto readVecU32 = [&](std::vector<uint32_t>& v) { uint32_t n = capU32(readU32(ptr, rem)); v.resize(n); for (uint32_t i = 0; i < n && rem >= 4; i++) v[i] = readU32(ptr, rem); };
    auto skipVecU8 = readVecU8;
    auto skipVecU16 = [&]() { uint32_t n = capU32(readU32(ptr, rem)); size_t nb = (size_t)n * 2; if (nb > rem) nb = rem; ptr += nb; rem -= nb; };
    auto skipVecU32 = [&]() { uint32_t n = capU32(readU32(ptr, rem)); size_t nb = (size_t)n * 4; if (nb > rem) nb = rem; ptr += nb; rem -= nb; };

    readVecU8();                    // hullEmitStrings
    readVecU32(out.hullIndices);    // hullIndices
    readVecU16(out.hullPlaneIndices);
    skipVecU32();                   // hullEmitStringIndices
    readVecU32(out.hullSurfaceIndices);
    skipVecU16();                   // polyListPlanes
    skipVecU32();                   // polyListPoints
    skipVecU8();                    // polyListStrings

    // ── Coord bins (16x16 = 256 entries, each U32+U32) ──
    if (rem >= 256 * 8) { ptr += 256 * 8; rem -= 256 * 8; }
    skipVecU16(); // coord bin indices
    readU32(ptr, rem); // coord bin mode

    // ── Ambient colors (stored as ColorI = 4×U8 each, base + alarm) ──
    for (uint8_t& c : out.baseAmbient) c = readU8(ptr, rem);
    for (uint8_t& c : out.alarmAmbient) c = readU8(ptr, rem);

    // ── 4x U32 padding ──
    if (rem >= 16) { ptr += 16; rem -= 16; }

    return true;
}

// ─── Convert Interior to meshes ──────────────────────────────────

// MapGenius DLB1 bundles contain independently compressed sections. The
// highest-detail stitched lightmap (section 3) supplies padded face charts.
// Animated donor texels are mirrored from the native lightmaps per instance.
struct StitchedDIFLighting {
    uint32_t width = 0, height = 0;
    struct Origin { int x = -1, y = -1; };
    std::vector<Origin> origins;
    std::vector<std::vector<uint8_t>> pixels;
    std::vector<std::map<int, std::vector<uint32_t>>> donors;
    int firstIndex = -1;
};

static uint32_t lightingWord(const uint8_t* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

static bool readDIFLightingSection(const uint8_t* source, size_t size, const char* name,
                                   uint32_t wanted, std::vector<uint8_t>& decoded, uint32_t& hash) {
    if (!name || size > UINT32_MAX) return false;
    const std::string path(name);
    const size_t slash = path.find_last_of('/');
    const std::string dir = slash == std::string::npos ? "" : path.substr(0, slash + 1);
    const std::string leaf = slash == std::string::npos ? path : path.substr(slash + 1);
    if (leaf.size() <= 4 || leaf.substr(leaf.size() - 4) != ".dif") return false;
    std::vector<uint8_t> bundle;
    if (!Engine::instance().fs().readFile(
            (dir + "@" + leaf + "/" + leaf.substr(0, leaf.size() - 4) + ".lighting.bin").c_str(), bundle))
        return false;
    auto word = lightingWord;
    if (bundle.size() < 16 || std::memcmp(bundle.data(), "DLB1", 4) || word(bundle.data() + 4) != size)
        return false;
    hash = 2166136261u;
    for (size_t i = 0; i < size; ++i) hash = (hash ^ source[i]) * 16777619u;
    if (word(bundle.data() + 8) != hash) return false;
    const uint32_t count = word(bundle.data() + 12);
    if (!count || count > 128 || 16u + size_t(count) * 8 > bundle.size()) return false;
    size_t offset = 16 + size_t(count) * 8, compressed = 0;
    const uint8_t* section = nullptr;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t id = word(bundle.data() + 16 + i * 8);
        const uint32_t len = word(bundle.data() + 20 + i * 8);
        if (!len || len > bundle.size() - offset) return false;
        if (id == wanted) { section = bundle.data() + offset; compressed = len; }
        offset += len;
    }
    if (!section || offset != bundle.size() || compressed > UINT_MAX) return false;
    z_stream stream{};
    stream.next_in = const_cast<Bytef*>(section);
    stream.avail_in = (uInt)compressed;
    if (inflateInit2(&stream, 16 + MAX_WBITS) != Z_OK) return false;
    uint8_t chunk[65536];
    int status;
    do {
        stream.next_out = chunk;
        stream.avail_out = sizeof(chunk);
        status = inflate(&stream, Z_NO_FLUSH);
        const size_t produced = sizeof(chunk) - stream.avail_out;
        if (decoded.size() + produced > 64u * 1024u * 1024u) { inflateEnd(&stream); return false; }
        decoded.insert(decoded.end(), chunk, chunk + produced);
    } while (status == Z_OK);
    inflateEnd(&stream);
    if (status != Z_STREAM_END || stream.avail_in != 0) return false;
    // The irradiance and optional delta sections are raw byte planes.
    if (wanted == 1 || wanted == 2) return !decoded.empty();
    return decoded.size() >= 12 && lightingWord(decoded.data() + 4) == size &&
           lightingWord(decoded.data() + 8) == hash;
}

static void loadDIFProbeTextures(const uint8_t* source, size_t size, const char* name,
                                 const DIFInterior& interior, DIFLightingData::ProbeTextures& out) {
    std::vector<uint8_t> grid, packed, delta;
    uint32_t hash = 0;
    if (!readDIFLightingSection(source, size, name, 0, grid, hash) ||
        !readDIFLightingSection(source, size, name, 1, packed, hash) ||
        grid.size() < 44 || std::memcmp(grid.data(), "DPG1", 4)) return;
    const auto word = lightingWord;
    const uint32_t x = word(grid.data()+12), y = word(grid.data()+16), z = word(grid.data()+20);
    const uint32_t states = word(grid.data()+24), width = word(grid.data()+32), height = word(grid.data()+36);
    float step;
    std::memcpy(&step, grid.data()+40, 4);
    GLint maxSize = 0, maxLayers = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxSize);
    glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &maxLayers);
    if (!x || !y || !z || x > 128 || y > 128 || z > 128 || (states != 1 && states != 2) ||
        !(step > 0) || !std::isfinite(step) || !width || !height ||
        width > (uint32_t)maxSize || height > (uint32_t)maxSize || x > (uint32_t)maxSize ||
        7*y > (uint32_t)maxSize || z > (uint32_t)maxLayers ||
        uint64_t(width)*height*16 != grid.size()-44) return;
    const size_t cells = size_t(x)*y*z, stateBytes = cells*29;
    if (packed.size() != stateBytes*states) return;
    // Section 2 is an optional correction for the alternate emissive treatment.
    readDIFLightingSection(source, size, name, 2, delta, hash);
    if (delta.size() != packed.size()) delta.clear();
    glGenTextures(1, &out.visibility);
    glBindTexture(GL_TEXTURE_2D, out.visibility);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, width, height, 0, GL_RGBA, GL_FLOAT, grid.data()+44);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    out.step = step;
    out.origin[0] = interior.bbox[1] + step*0.5f;
    out.origin[1] = interior.bbox[2] + step*0.5f;
    out.origin[2] = interior.bbox[0] + step*0.5f;
    for (int mode = 0; mode < 2; ++mode) {
        if (mode && delta.empty()) {
            // Use the same textures when the bundle has no alternate correction.
            continue;
        }
        auto bytes = packed;
        if (mode) for (size_t i=0; i<bytes.size(); ++i) bytes[i] += delta[i];
        if (states == 2) for (size_t i=0; i<stateBytes; ++i) bytes[stateBytes+i] += bytes[i];
        for (uint32_t state=0; state<states; ++state) {
            std::vector<uint8_t> rgba(cells*28);
            const size_t start = state*stateBytes, plane = size_t(x)*y;
            for (size_t cell=0; cell<cells; ++cell) {
                const size_t dest = 4*(cell + 6*plane*(cell/plane));
                for (size_t band=0; band<7; ++band) {
                    const size_t d = dest + band*plane*4;
                    for (size_t channel=0; channel<3; ++channel)
                        rgba[d+channel] = bytes[start + (7+3*band+channel)*cells + cell];
                    rgba[d+3] = bytes[start + (band ? 28 : 6)*cells + cell];
                }
            }
            auto& texture = out.directions[mode][state];
            glGenTextures(1, &texture);
            glBindTexture(GL_TEXTURE_2D_ARRAY, texture);
            glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, x, 7*y, z, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
    }
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    Console::instance().printf(LogLevel::Info, "DIF: loaded MapGenius probe volume %u x %u x %u", x, y, z);
}

static bool loadStitchedDIFLighting(const uint8_t* source, size_t size, const char* name,
                                    const DIFInterior& interior, StitchedDIFLighting& out) {
    std::vector<uint8_t> decoded;
    uint32_t hash = 0;
    if (!readDIFLightingSection(source, size, name, 3, decoded, hash)) return false;
    auto word = lightingWord;
    if (decoded.size() < 28 || std::memcmp(decoded.data(), "DLM1", 4) ||
        word(decoded.data() + 4) != size || word(decoded.data() + 8) != hash) return false;
    const uint32_t width = word(decoded.data() + 12), height = word(decoded.data() + 16);
    const uint32_t states = word(decoded.data() + 20), charts = word(decoded.data() + 24);
    if (!width || !height || width > 4096 || height > 4096 ||
        states != (interior.hasAlarmState ? 2u : 1u) || charts > interior.surfaces.size()) return false;
    size_t cursor = 28;
    StitchedDIFLighting result;
    result.width = width; result.height = height;
    result.origins.resize(interior.surfaces.size());
    for (uint32_t i = 0; i < charts; ++i) {
        if (decoded.size() - cursor < 12) return false;
        const uint32_t face = word(decoded.data() + cursor);
        const uint32_t x = word(decoded.data() + cursor + 4), y = word(decoded.data() + cursor + 8);
        cursor += 12;
        if (face >= result.origins.size() || x < 2 || y < 2 || x >= width || y >= height ||
            result.origins[face].x >= 0) return false;
        const auto& surface = interior.surfaces[face];
        if (surface.mapSizeX > width - x || surface.mapSizeY > height - y) return false;
        result.origins[face] = {(int)x, (int)y};
    }
    const size_t bytes = size_t(width) * height * 4;
    for (uint32_t i = 0; i < states; ++i) {
        if (bytes > decoded.size() - cursor) return false;
        result.pixels.emplace_back(decoded.begin() + cursor, decoded.begin() + cursor + bytes);
        cursor += bytes;
        if (decoded.size() - cursor < 4) return false;
        const uint32_t groups = word(decoded.data() + cursor);
        cursor += 4;
        if (groups > interior.lightmapEntries.size()) return false;
        auto& donors = result.donors.emplace_back();
        for (uint32_t g = 0; g < groups; ++g) {
            if (decoded.size() - cursor < 8) return false;
            const uint32_t atlas = word(decoded.data() + cursor), length = word(decoded.data() + cursor + 4);
            cursor += 8;
            if (atlas >= interior.lightmapEntries.size() || length % 2 ||
                length > (decoded.size() - cursor) / 4 || donors.count((int)atlas)) return false;
            auto& pairs = donors[(int)atlas];
            pairs.reserve(length);
            for (uint32_t p = 0; p < length; p += 2) {
                const uint32_t src = word(decoded.data() + cursor), dst = word(decoded.data() + cursor + 4);
                if (dst >= size_t(width) * height) return false;
                pairs.push_back(src); pairs.push_back(dst);
                cursor += 8;
            }
        }
    }
    if (cursor != decoded.size()) return false;
    out = std::move(result);
    return true;
}

static bool interiorToMeshes(DIFInterior& interior,
                              std::vector<MeshData>& outMeshes,
                              std::vector<Texture>& outTextures,
                              std::vector<uint32_t>& outMatFlags,
                               std::vector<int16_t>& outMatLMIndex,
                              std::vector<int16_t>& outMatAlarmLMIndex,
                              std::vector<Texture>& outLightmaps,
                              std::vector<std::string>& outMatNames,
                              bool skipGpu = false,
                              bool enableRockSeams = false,
                              StitchedDIFLighting* stitched = nullptr,
                              std::vector<float>* outCollVerts = nullptr,
                              std::vector<uint32_t>* outCollIndices = nullptr)
{
    if (interior.surfaces.empty() || interior.points.empty()) {
        Console::instance().printf(LogLevel::Warn, "DIF: no surfaces or points in interior");
        return false;
    }

    // Load textures from material names (skip GPU ops if skipGpu)
    struct MatSlot { int texIdx = -1; };
    std::vector<MatSlot> matSlots(interior.matNames.size());

    if (!skipGpu) {
        for (size_t i = 0; i < interior.matNames.size(); i++) {
            Texture tex = resolveDIFTexture(interior.matNames[i]);
            if (tex.loaded) {
                matSlots[i].texIdx = (int)outTextures.size();
                const bool hasAlpha = tex.hasAlpha;
                outTextures.push_back(std::move(tex));
                 // Interior surfaces render opaque; the texture's alpha channel
                 // is not a translucency flag (t2-mapper DIFMaterial).
                 (void)hasAlpha;
                 outMatFlags.push_back(MatFlag_None);
                outMatNames.push_back(interior.matNames[i]);
            } else if (!isDIFMarkerMaterial(interior.matNames[i])) {
                Console::instance().printf(LogLevel::Error,
                    "DIF: required texture '%s' could not be loaded",
                    interior.matNames[i].c_str());
            }
        }
    } else {
        // skipGpu: assign virtual indices so offline analysis/collision works
        for (size_t i = 0; i < interior.matNames.size(); i++)
            matSlots[i].texIdx = (int)i;
    }
    // Load lightmaps (skip GPU ops if skipGpu)
    if (!skipGpu) {
        for (auto& lme : interior.lightmapEntries) {
            if (lme.pngData.empty()) {
                Texture empty;
                outLightmaps.push_back(std::move(empty));
                continue;
            }
            Texture lmap;
            lmap.load(lme.pngData.data(), lme.pngData.size());
            outLightmaps.push_back(std::move(lmap));
        }
    }
    int stitchedNormal = -1, stitchedAlarm = -1;
    if (!skipGpu && stitched && !stitched->pixels.empty() &&
        outLightmaps.size() + stitched->pixels.size() <= INT16_MAX) {
        GLint maxTextureSize = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTextureSize);
        if (stitched->width <= (uint32_t)maxTextureSize && stitched->height <= (uint32_t)maxTextureSize) {
            const size_t first = outLightmaps.size();
            for (const auto& pixels : stitched->pixels) {
                Texture tex;
                tex.clampToEdge = true;
                tex.loadRaw(pixels.data(), stitched->width, stitched->height, 4);
                if (tex.loaded) {
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    outLightmaps.push_back(std::move(tex));
                } else {
                    for (size_t i = first; i < outLightmaps.size(); ++i) outLightmaps[i].destroy();
                    outLightmaps.resize(first);
                    break;
                }
            }
            if (outLightmaps.size() == first + stitched->pixels.size()) {
                stitchedNormal = (int)first;
                stitched->firstIndex = stitchedNormal;
                stitchedAlarm = stitched->pixels.size() > 1 ? (int)first + 1 : stitchedNormal;
                Console::instance().printf(LogLevel::Info, "DIF: loaded MapGenius stitched lightmaps (%u x %u)",
                                           stitched->width, stitched->height);
            }
        }
    }
    auto canStitch = [&](size_t si) {
        if (stitchedNormal < 0 || si >= stitched->origins.size() || stitched->origins[si].x < 0 ||
            si >= interior.normalLMapIndices.size()) return false;
        const int normal = interior.normalLMapIndices[si];
        if (normal == 0xff || normal >= stitchedNormal || !outLightmaps[normal].loaded) return false;
        if (interior.hasAlarmState) {
            if (si >= interior.alarmLMapIndices.size()) return false;
            const int alarm = interior.alarmLMapIndices[si];
            if (alarm == 0xff || alarm >= stitchedNormal || !outLightmaps[alarm].loaded ||
                outLightmaps[alarm].width != outLightmaps[normal].width ||
                outLightmaps[alarm].height != outLightmaps[normal].height) return false;
        }
        const auto& surface = interior.surfaces[si];
        return surface.mapOffsetX + surface.mapSizeX <= outLightmaps[normal].width &&
               surface.mapOffsetY + surface.mapSizeY <= outLightmaps[normal].height;
    };

    // Group surfaces by texture slot, normal and alarm lightmaps, zone and
    // outside visibility.
    std::vector<int> surfaceZones(interior.surfaces.size(), -1);
    for (size_t zone = 0; zone < interior.zones.size(); zone++) {
        const auto& z = interior.zones[zone];
        for (uint32_t i = 0; i < z.surfaceCount && z.surfaceStart + i < interior.zoneSurfaces.size(); i++) {
            uint16_t surface = interior.zoneSurfaces[z.surfaceStart + i];
            if (surface < surfaceZones.size()) surfaceZones[surface] = (int)zone;
        }
    }

    struct GroupKey {
        int texIdx;   // texture slot -> materialIndex (texture binding)
        int lmIdx;    // lightmap index -> lightmap binding
        int alarmLmIdx; // alarm lightmap index -> lightmap binding in alarm mode
        int originalLmIdx, originalAlarmLmIdx;
        int zone;
        bool outsideVisible;
        bool operator<(const GroupKey& o) const {
            return std::tie(texIdx, lmIdx, alarmLmIdx, originalLmIdx, originalAlarmLmIdx, zone, outsideVisible) <
                   std::tie(o.texIdx, o.lmIdx, o.alarmLmIdx, o.originalLmIdx, o.originalAlarmLmIdx, o.zone, o.outsideVisible);
        }
    };
    auto lightmapAt = [&](const std::vector<uint8_t>& indices, size_t si) {
        const int index = si < indices.size() ? indices[si] : -1;
        return index >= 0 && index < (int)outLightmaps.size() ? index : -1;
    };
    // The group id is mesh.materialIdx (the lightmap binding lookup).
    std::vector<GroupKey> groupKeys;
    std::map<GroupKey, int> keyToGroup;
    std::vector<std::vector<int>> surfGroups;
    size_t dbgSurfGeo = 0, dbgSurfNoTex = 0, dbgSurfFew = 0;
    for (size_t si = 0; si < interior.surfaces.size(); si++) {
        auto& surf = interior.surfaces[si];
        if (surf.windingCount < 3) { dbgSurfFew++; continue; }
        dbgSurfGeo++;
        int matIdx = surf.textureIndex;
        int texIdx = (matIdx >= 0 && matIdx < (int)matSlots.size()) ? matSlots[matIdx].texIdx : -1;
        if (texIdx < 0) {
            dbgSurfNoTex++;
            continue;
        }
        const bool useStitch = canStitch(si);
        const int lmIdx = useStitch ? stitchedNormal : lightmapAt(interior.normalLMapIndices, si);
        const int alarmLmIdx = useStitch ? stitchedAlarm :
            (interior.hasAlarmState ? lightmapAt(interior.alarmLMapIndices, si) : lmIdx);
        const int original = lightmapAt(interior.normalLMapIndices, si);
        const int originalAlarm = interior.hasAlarmState ? lightmapAt(interior.alarmLMapIndices, si) : original;
        const GroupKey key{texIdx, lmIdx, alarmLmIdx, original, originalAlarm, surfaceZones[si], (surf.surfaceFlags & (1u << 4)) != 0};
        auto it = keyToGroup.find(key);
        if (it == keyToGroup.end()) {
            it = keyToGroup.emplace(key, (int)groupKeys.size()).first;
            groupKeys.push_back(key);
            surfGroups.emplace_back();
        }
        surfGroups[it->second].push_back((int)si);
    }

    // materialLightmapIndex is indexed by the per-group id (mesh.materialIdx).
    outMatLMIndex.assign(groupKeys.size(), -1);
    outMatAlarmLMIndex.assign(groupKeys.size(), -1);
    for (size_t g = 0; g < groupKeys.size(); g++) {
        outMatLMIndex[g] = (int16_t)groupKeys[g].lmIdx;
        outMatAlarmLMIndex[g] = (int16_t)groupKeys[g].alarmLmIdx;
    }
    Console::instance().printf(LogLevel::Debug,
        "DIFDIAG totalSurfaces=%zu geometrySurfaces=%zu noTexture=%zu fewVerts=%zu matNames=%zu lightmaps=%zu",
        interior.surfaces.size(), dbgSurfGeo, dbgSurfNoTex, dbgSurfFew, interior.matNames.size(), outLightmaps.size());
    if (dbgSurfNoTex > 0) {
        std::unordered_map<std::string,int> noTexMats;
        for (size_t si = 0; si < interior.surfaces.size(); si++) {
            auto& surf = interior.surfaces[si];
            if (surf.windingCount < 3) continue;
            int matIdx = surf.textureIndex;
            int texIdx = (matIdx >= 0 && matIdx < (int)matSlots.size()) ? matSlots[matIdx].texIdx : -1;
            if (texIdx >= 0) continue;
            if (matIdx >= 0 && matIdx < (int)interior.matNames.size())
                noTexMats[interior.matNames[matIdx]]++;
        }
        int shown = 0;
        for (auto& [name, cnt] : noTexMats) {
        Console::instance().printf(LogLevel::Debug, "DIFDIAG noTex '%s' x%d", name.c_str(), cnt);
            if (++shown > 20) break;
        }
    }

    if (surfGroups.empty()) {
        Console::instance().printf(LogLevel::Warn, "DIF: no surface groups");
        return false;
    }

    // Get plane normal
    auto getPlaneNormal = [&](uint16_t planeIdx) -> Point3F {
        uint16_t ni = planeIdx & 0x7FFF;
        bool flipped = (planeIdx & 0x8000) != 0;
        if (ni < interior.planeNormalIndices.size()) {
            uint16_t normIdx = interior.planeNormalIndices[ni];
            if (normIdx < interior.uniqueNormals.size() / 3) {
                Point3F n;
                n.x = interior.uniqueNormals[normIdx * 3];
                n.y = interior.uniqueNormals[normIdx * 3 + 1];
                n.z = interior.uniqueNormals[normIdx * 3 + 2];
                if (flipped) { n.x = -n.x; n.y = -n.y; n.z = -n.z; }
                return n;
            }
        }
        return {0, 1, 0};
    };

    // Generate UVs from TexGen planes
    auto genUV = [&](uint32_t texGenIdx, const Point3F& pos) -> Point2F {
        if (texGenIdx < interior.texGenEqs.size() / 8) {
            float* eq = &interior.texGenEqs[texGenIdx * 8];
            float u = eq[0]*pos.x + eq[1]*pos.y + eq[2]*pos.z + eq[3];
            float v = eq[4]*pos.x + eq[5]*pos.y + eq[6]*pos.z + eq[7];
            return {u, v};
        }
        return {0, 0};
    };

    struct RockFace {
        Point3F normal{};
        std::vector<Point3F> points;
        std::vector<Point2F> uvs;
        std::array<std::vector<Point3F>, 3> charts;
        uint8_t chartCount = 0;
    };
    std::vector<RockFace> rockFaces(interior.surfaces.size());
    if (enableRockSeams) {
        using PositionKey = std::array<int64_t, 3>;
        using EdgeKey = std::pair<PositionKey, PositionKey>;
        struct Side { size_t face; uint32_t a, b; PositionKey from; };
        std::map<EdgeKey, std::vector<Side>> edges;
        auto pointKey = [&](uint32_t id) {
            const size_t o = (size_t)id * 3;
            constexpr double scale = 10000.0;
            return PositionKey{(int64_t)std::llround(interior.points[o] * scale),
                               (int64_t)std::llround(interior.points[o+1] * scale),
                               (int64_t)std::llround(interior.points[o+2] * scale)};
        };
        auto boundary = [](size_t count) {
            std::vector<size_t> order{0};
            for (size_t i=1; i<count; i+=2) order.push_back(i);
            for (size_t i=(count-1)&~size_t(1); i>0; i-=2) order.push_back(i);
            return order;
        };
        for (size_t fi=0; fi<interior.surfaces.size(); ++fi) {
            const auto& surface = interior.surfaces[fi];
            auto& face = rockFaces[fi];
            face.normal = getPlaneNormal(surface.planeIndex);
            for (uint32_t j=0; j<surface.windingCount && surface.windingStart+j<interior.windings.size(); ++j) {
                const uint32_t id = interior.windings[surface.windingStart+j];
                const size_t o = (size_t)id*3;
                if (o+2>=interior.points.size()) continue;
                Point3F p{interior.points[o],interior.points[o+1],interior.points[o+2]};
                face.points.push_back(p); face.uvs.push_back(genUV(surface.texGenIndex,p));
            }
            for (auto& chart:face.charts) chart.resize(face.points.size(), Point3F{0,0,1});
            if (face.points.size()!=surface.windingCount || face.points.size()<3) continue;
            const auto order=boundary(face.points.size());
            for (size_t i=0;i<order.size();++i) {
                const uint32_t a=interior.windings[surface.windingStart+order[i]];
                const uint32_t b=interior.windings[surface.windingStart+order[(i+1)%order.size()]];
                if ((size_t)a*3+2>=interior.points.size() || (size_t)b*3+2>=interior.points.size()) continue;
                auto ka=pointKey(a), kb=pointKey(b);
                if (ka==kb) continue;
                const EdgeKey key=ka<kb?EdgeKey{ka,kb}:EdgeKey{kb,ka};
                edges[key].push_back({fi,a,b,ka});
            }
        }
        auto uvAt=[&](size_t fi, Point3F p) { return genUV(interior.surfaces[fi].texGenIndex,p); };
        for (const auto& [_, pair]:edges) {
            if (pair.size()!=2) continue;
            const auto& a=pair[0]; const auto& b=pair[1];
            const auto& sa=interior.surfaces[a.face]; const auto& sb=interior.surfaces[b.face];
            if (a.face==b.face || a.from==b.from || sa.textureIndex!=sb.textureIndex ||
                ((sa.surfaceFlags^sb.surfaceFlags)&(1u<<4))) continue;
            const size_t oa=(size_t)a.a*3, ob=(size_t)a.b*3;
            Point3F p0{interior.points[oa],interior.points[oa+1],interior.points[oa+2]};
            Point3F p1{interior.points[ob],interior.points[ob+1],interior.points[ob+2]};
            Point2F d0{uvAt(a.face,p0).x-uvAt(b.face,p0).x,uvAt(a.face,p0).y-uvAt(b.face,p0).y};
            Point2F d1{uvAt(a.face,p1).x-uvAt(b.face,p1).x,uvAt(a.face,p1).y-uvAt(b.face,p1).y};
            const float wx=std::round((d0.x+d1.x)*0.5f), wy=std::round((d0.y+d1.y)*0.5f);
            if (std::max(std::hypot(d0.x-wx,d0.y-wy),std::hypot(d1.x-wx,d1.y-wy))<=2.0f/256.0f) continue;
            auto addChart=[&](const Side& side,const Side& neighbour) {
                auto& face=rockFaces[side.face]; auto& other=rockFaces[neighbour.face];
                if(face.chartCount>=3) return;
                const size_t slot=face.chartCount++;
                if(slot==3) return;
                const size_t oa=(size_t)side.a*3, ob=(size_t)side.b*3;
                Point3F start{interior.points[oa],interior.points[oa+1],interior.points[oa+2]};
                Point3F end{interior.points[ob],interior.points[ob+1],interior.points[ob+2]};
                Point3F along{end.x-start.x,end.y-start.y,end.z-start.z};
                float len=std::sqrt(along.x*along.x+along.y*along.y+along.z*along.z); if(len<1e-6f)return;
                along={along.x/len,along.y/len,along.z/len};
                auto acrossFor=[&](Point3F n) { return Point3F{n.y*along.z-n.z*along.y,n.z*along.x-n.x*along.z,n.x*along.y-n.y*along.x}; };
                Point3F across=acrossFor(face.normal), otherAcross=acrossFor(other.normal);
                auto norm=[](Point3F& v){float l=std::sqrt(v.x*v.x+v.y*v.y+v.z*v.z);if(l>1e-6f){v.x/=l;v.y/=l;v.z/=l;}return l;};
                if(norm(across)<1e-6f||norm(otherAcross)<1e-6f)return;
                const Point2F u0=uvAt(side.face,start), u1=uvAt(side.face,{start.x+across.x,start.y+across.y,start.z+across.z});
                const float rate=std::hypot(u1.x-u0.x,u1.y-u0.y);
                std::vector<float> distances(face.points.size()); float maxDistance=0;
                for(size_t i=0;i<face.points.size();++i){const auto&p=face.points[i];float dx=p.x-start.x,dy=p.y-start.y,dz=p.z-start.z;distances[i]=std::fabs(dx*across.x+dy*across.y+dz*across.z);maxDistance=std::max(maxDistance,distances[i]);}
                const float width=std::min(6.0f/(256.0f*std::max(rate,1e-6f)),0.15f*maxDistance);
                for(size_t i=0;i<face.points.size();++i){const auto&p=face.points[i];float dx=p.x-start.x,dy=p.y-start.y,dz=p.z-start.z;
                    float alongD=dx*along.x+dy*along.y+dz*along.z, acrossD=dx*across.x+dy*across.y+dz*across.z;
                    Point3F unfolded{start.x+along.x*alongD+otherAcross.x*acrossD,start.y+along.y*alongD+otherAcross.y*acrossD,start.z+along.z*alongD+otherAcross.z*acrossD};
                    const auto uv=uvAt(neighbour.face,unfolded); face.charts[slot][i]={uv.x,uv.y,distances[i]/std::max(width,1e-6f)};
                }
            };
            addChart(a,b); addChart(b,a);
        }
    }

    // Decode lightmap texgen for a surface
    // returns {genX[0..3], genY[0..3]} where [0]=x coefficient, [1]=y, [2]=z, [3]=offset
    auto decodeLMTexGen = [](uint16_t encoded, float offsetX, float offsetY) -> std::pair<float[4], float[4]> {
        uint32_t stEnc = (encoded >> 13) & 7;
        uint32_t logScaleX = (encoded >> 6) & 0x3F;
        uint32_t logScaleY = encoded & 0x3F;
        int sc = 0, tc = 1;
        switch (stEnc) {
            case 0: sc = 0; tc = 1; break;
            case 1: sc = 0; tc = 2; break;
            case 2: sc = 1; tc = 0; break;
            case 3: sc = 1; tc = 2; break;
            case 4: sc = 2; tc = 0; break;
            case 5: sc = 2; tc = 1; break;
        }
        std::pair<float[4], float[4]> result;
        for (int i = 0; i < 4; i++) result.first[i] = result.second[i] = 0;
        result.first[sc] = 1.0f / (float)(1 << logScaleX);
        result.second[tc] = 1.0f / (float)(1 << logScaleY);
        result.first[3] = offsetX;
        result.second[3] = offsetY;
        return result;
    };

    // Build meshes
    for (size_t group = 0; group < surfGroups.size(); group++) {
        const std::vector<int>& surfIdxs = surfGroups[group];
        const int texIdx = groupKeys[group].texIdx;
        const int zone = groupKeys[group].zone;
        const bool outsideVisible = groupKeys[group].outsideVisible;

        MeshData mesh;
        mesh.materialIndex = texIdx;   // texture binding
        mesh.materialIdx = (int32_t)group; // lightmap binding (looks up materialLightmapIndex)
        mesh.interiorZone = zone;
        mesh.originalDIFLightmap = groupKeys[group].originalLmIdx;
        mesh.originalDIFAlarmLightmap = groupKeys[group].originalAlarmLmIdx;
        mesh.interiorOutsideVisible = outsideVisible;
        const size_t material = interior.surfaces[surfIdxs.front()].textureIndex;
        if (material < interior.matNames.size()) {
            std::string materialName=interior.matNames[material];
            for(char& c:materialName)c=(char)std::tolower((unsigned char)c);
            const bool rockMaterial=materialName.find("rock")!=std::string::npos ||
                materialName.find("brock")!=std::string::npos || materialName.find("drock")!=std::string::npos ||
                materialName.find("prock")!=std::string::npos;
            mesh.interiorRockBlend=enableRockSeams && rockMaterial;
        }
        if (texIdx >= 0 && (size_t)texIdx < outTextures.size())
            mesh.interiorRockFamily=profileInteriorRockFamily(outTextures[(size_t)texIdx]);
        mesh.interiorFixture = material < interior.matNames.size() &&
            ModernInterior::fixtureMaterial(interior.matNames[material]);
        if (material < matSlots.size() && matSlots[material].texIdx >= 0 &&
            (size_t)matSlots[material].texIdx < outTextures.size())
            mesh.interiorFixture = mesh.interiorFixture ||
                profileMarksExteriorFixture(outTextures[(size_t)matSlots[material].texIdx]);

        struct VertKey {
            float x, y, z;
            float nx, ny, nz;
            float u, v;
            float u2, v2; // lightmap UV — must be unique per vertex too
            int surface;
            bool operator==(const VertKey& o) const {
                return fabsf(x-o.x)<1e-6f && fabsf(y-o.y)<1e-6f && fabsf(z-o.z)<1e-6f
                    && fabsf(nx-o.nx)<1e-4f && fabsf(ny-o.ny)<1e-4f && fabsf(nz-o.nz)<1e-4f
                    && fabsf(u-o.u)<1e-5f && fabsf(v-o.v)<1e-5f
                    && fabsf(u2-o.u2)<1e-5f && fabsf(v2-o.v2)<1e-5f && surface==o.surface;
            }
        };
        struct VertHash {
            size_t operator()(const VertKey& k) const {
                size_t h1 = std::hash<float>()(k.x) ^ std::hash<float>()(k.y) ^ std::hash<float>()(k.z);
                size_t h2 = std::hash<float>()(k.u) ^ std::hash<float>()(k.v);
                size_t h3 = std::hash<float>()(k.u2) ^ std::hash<float>()(k.v2);
                return h1 ^ (h2 << 1) ^ (h3 << 2) ^ (std::hash<int>()(k.surface)<<3);
            }
        };
        std::unordered_map<VertKey, uint32_t, VertHash> vertMap;
        std::vector<uint32_t> triIndices;

        for (int si : surfIdxs) {
            auto& surf = interior.surfaces[si];
            const bool useStitch = canStitch((size_t)si);
            Point3F normal = getPlaneNormal(surf.planeIndex);

            // Decode lightmap texgen for this surface
            auto lmtg = decodeLMTexGen(surf.encodedTexGen, surf.texGenOffsetX, surf.texGenOffsetY);
            float* lmGX = lmtg.first;
            float* lmGY = lmtg.second;

            std::vector<uint32_t> windVerts;
            for (uint32_t j = 0; j < surf.windingCount && (surf.windingStart + j) < interior.windings.size(); j++) {
                uint32_t ptIdx = interior.windings[surf.windingStart + j];
                const size_t pointOffset = (size_t)ptIdx * 3;
                if (pointOffset <= interior.points.size() &&
                    interior.points.size() - pointOffset >= 3) {
                    float px = interior.points[pointOffset];
                    float py = interior.points[pointOffset + 1];
                    float pz = interior.points[pointOffset + 2];
                    Point3F pos = {px, py, pz};
                    Point2F uv = genUV(surf.texGenIndex, pos);
                    Point2F uv2 = {
                        pos.x * lmGX[0] + pos.y * lmGX[1] + pos.z * lmGX[2] + lmGX[3],
                        pos.x * lmGY[0] + pos.y * lmGY[1] + pos.z * lmGY[2] + lmGY[3]
                    };
                    const Point2F originalUV = uv2;
                    if (useStitch) {
                        const auto& native = outLightmaps[interior.normalLMapIndices[si]];
                        const auto& origin = stitched->origins[si];
                        uv2.x = (uv2.x * native.width - surf.mapOffsetX + origin.x) / stitched->width;
                        uv2.y = (uv2.y * native.height - surf.mapOffsetY + origin.y) / stitched->height;
                    }

                    VertKey vk = {pos.x, pos.y, pos.z, normal.x, normal.y, normal.z, uv.x, uv.y, uv2.x, uv2.y,
                                  enableRockSeams ? si : -1};
                    auto it = vertMap.find(vk);
                    uint32_t idx;
                    if (it != vertMap.end()) {
                        idx = it->second;
                    } else {
                        idx = (uint32_t)mesh.vertices.size();
                        vertMap[vk] = idx;
                        Vertex vert;
                        vert.pos = pos;
                        vert.normal = normal;
                        vert.uv = uv;
                        vert.uv2 = uv2;
                        // DIFs do not use the tree leaf attribute. Retain the
                        // embedded atlas coordinates alongside stitched UVs.
                        vert.leafDetail = {originalUV.x, originalUV.y, 0, -1};
                        vert.color = {1, 1, 1, 1};
                        if (enableRockSeams) {
                            const size_t corner=(size_t)j;
                            vert.difRockChart0=rockFaces[(size_t)si].charts[0][corner];
                            vert.difRockChart1=rockFaces[(size_t)si].charts[1][corner];
                            vert.difRockChart2=rockFaces[(size_t)si].charts[2][corner];
                        }
                        mesh.vertices.push_back(vert);
                    }
                    windVerts.push_back(idx);
                }
            }
            if (windVerts.size() < 3) continue;

            stripToTriangles(windVerts, triIndices, 0);
        }

        if (triIndices.empty()) continue;

        mesh.indices = std::move(triIndices);
        // upload() called later when renderer is ready (DTSShape::render)
        outMeshes.push_back(std::move(mesh));
    }

    {
        static bool dbgDump = false;
        if (!dbgDump) { dbgDump = true; }
        if (getenv("TORCH_DIF_DIAG")) {
            for (size_t mi=0; mi<outMeshes.size(); mi++) {
                auto& m = outMeshes[mi];
                Point3F mn{1e30f,1e30f,1e30f}, mx{-1e30f,-1e30f,-1e30f};
                for (auto& v : m.vertices) {
                    mn.x=fminf(mn.x,v.pos.x); mn.y=fminf(mn.y,v.pos.y); mn.z=fminf(mn.z,v.pos.z);
                    mx.x=fmaxf(mx.x,v.pos.x); mx.y=fmaxf(mx.y,v.pos.y); mx.z=fmaxf(mx.z,v.pos.z);
                }
                Console::instance().printf(LogLevel::Info,
                    "MESH[%zu] verts=%zu tris=%zu aabb(min %.1f %.1f %.1f max %.1f %.1f %.1f)",
                    mi, m.vertices.size(), m.indices.size()/3,
                    mn.x,mn.y,mn.z, mx.x,mx.y,mx.z);
            }
        }
        // histogram of triangle counts per mesh
        size_t zeros=0, small=0, reg=0, big=0; size_t totTris=0; size_t degen=0; size_t geoDeg=0;
        size_t surfMask=0;
        for (size_t mi=0; mi<outMeshes.size(); mi++) {
            auto& m = outMeshes[mi];
            size_t t = m.indices.size()/3; totTris += t;
            if (t==0) zeros++; else if (t<20) small++; else if (t<500) reg++; else big++;
            for (size_t k=0; k+3<=m.indices.size(); k+=3) {
                uint32_t a=m.indices[k], b=m.indices[k+1], c=m.indices[k+2];
                if (a==b||b==c||a==c) { degen++; continue; }
                // Geometric (zero-area) degeneracy: distinct indices but collinear points
                if (a>=m.vertices.size()||b>=m.vertices.size()||c>=m.vertices.size()) continue;
                const auto& va=m.vertices[a].pos; const auto& vb=m.vertices[b].pos; const auto& vc=m.vertices[c].pos;
                float abx=vb.x-va.x, aby=vb.y-va.y, abz=vb.z-va.z;
                float acx=vc.x-va.x, acy=vc.y-va.y, acz=vc.z-va.z;
                float nx=aby*acz-abz*acy, ny=abz*acx-abx*acz, nz=abx*acy-aby*acx;
                float area2 = nx*nx+ny*ny+nz*nz;
                if (area2 < 1e-10f) {
                    geoDeg++;
                    if (getenv("TORCH_DIF_DIAG"))
                        Console::instance().printf(LogLevel::Info,
                            "GEODEGEN mesh[%zu] tri[%zu] idx %u/%u/%u pos (%.3f %.3f %.3f)/(%.3f %.3f %.3f)/(%.3f %.3f %.3f) area2=%.2e",
                            mi, k/3, a,b,c, va.x,va.y,va.z, vb.x,vb.y,vb.z, vc.x,vc.y,vc.z, area2);
                }
            }
        }
        for (auto& s : interior.surfaces) if ((s.fanMask & 0xFFFFFFFFu)!=0) surfMask++;
        Console::instance().printf(LogLevel::Debug, "DIFDIAG meshes=%zu tris=%zu degen=%zu geoDeg=%zu [empty=%zu tiny<20=%zu reg=%zu big=%zu] concaveSurf=%zu/%zu",
            outMeshes.size(), totTris, degen, geoDeg, zeros, small, reg, big, surfMask, interior.surfaces.size());
        if (getenv("TORCH_DUMPMASK")) {
            int shown=0;
            for (auto& s : interior.surfaces) {
                Console::instance().printf(LogLevel::Info, "MASK wc=%u fan=0x%08X planeIdx=%u texIdx=%u texGen=%u",
                    (unsigned)s.windingCount, (unsigned)(s.fanMask&0xFFFFFFFFu), (unsigned)s.planeIndex,
                    (unsigned)s.textureIndex, (unsigned)s.texGenIndex);
                if (++shown>=15) break;
            }
        }
    }

    if (!outMeshes.empty() && outCollVerts && outCollIndices) {
        // Extract collision triangles from hull-referenced surfaces
        size_t totalSurfs = 0;
        for (auto& hull : interior.hulls) {
            for (uint16_t j = 0; j < hull.surfaceCount; j++) {
                uint32_t surfIdx = hull.surfaceStart + j < interior.hullSurfaceIndices.size()
                    ? interior.hullSurfaceIndices[hull.surfaceStart + j] : UINT32_MAX;
                std::vector<uint32_t> collVerts;
                auto addPoint = [&](uint32_t windingIndex) {
                    if (windingIndex >= interior.windings.size()) return;
                    uint32_t ptIdx = interior.windings[windingIndex];
                    const size_t pointOffset = (size_t)ptIdx * 3;
                    if (pointOffset <= interior.points.size() &&
                        interior.points.size() - pointOffset >= 3) {
                        uint32_t vi = (uint32_t)outCollVerts->size() / 3;
                        outCollVerts->push_back(interior.points[pointOffset]);
                        outCollVerts->push_back(interior.points[pointOffset + 1]);
                        outCollVerts->push_back(interior.points[pointOffset + 2]);
                        collVerts.push_back(vi);
                    }
                };
                const size_t firstIndex = outCollIndices->size();
                uint16_t planeIndex = 0;
                if (surfIdx != UINT32_MAX && (surfIdx & 0x80000000u)) {
                    // Interior::buildPolyList: a NULL surface (a face with no
                    // texture, collision only) is its winding as a polygon.
                    const uint32_t nullIdx = surfIdx & ~0x80000000u;
                    if (nullIdx >= interior.nullSurfaces.size()) continue;
                    totalSurfs++;
                    const auto& ns = interior.nullSurfaces[nullIdx];
                    if (ns.windingCount < 3) continue;
                    for (uint32_t k = 0; k < ns.windingCount; k++) addPoint(ns.windingStart + k);
                    for (size_t k = 1; k + 1 < collVerts.size(); k++) {
                        outCollIndices->push_back(collVerts[0]);
                        outCollIndices->push_back(collVerts[k]);
                        outCollIndices->push_back(collVerts[k + 1]);
                    }
                    planeIndex = ns.planeIndex;
                } else {
                    if (surfIdx >= interior.surfaces.size()) continue;
                    totalSurfs++;
                    auto& surf = interior.surfaces[surfIdx];
                    if (surf.windingCount < 3) continue;
                    // Interior::collisionFanFromSurface: the strip winding as a
                    // polygon loop (0, 1, 3, 5, ..., 4, 2), keeping the loop
                    // positions set in fanMask.
                    std::vector<uint32_t> loop;
                    loop.push_back(0);
                    for (uint32_t k = 1; k < surf.windingCount; k += 2) loop.push_back(k);
                    for (uint32_t k = (surf.windingCount - 1) & ~1u; k > 0; k -= 2) loop.push_back(k);
                    for (uint32_t i = 0; i < surf.windingCount && i < 32 && i < loop.size(); i++)
                        if (surf.fanMask & (uint32_t(1) << i)) addPoint(surf.windingStart + loop[i]);
                    // The poly list takes it as one convex polygon.
                    for (size_t k = 1; k + 1 < collVerts.size(); k++) {
                        outCollIndices->push_back(collVerts[0]);
                        outCollIndices->push_back(collVerts[k]);
                        outCollIndices->push_back(collVerts[k + 1]);
                    }
                    planeIndex = surf.planeIndex;
                }
                // Collision faces point toward free space: the surface plane
                // (its flip bit applied), whatever the strip's parity.
                const Point3F planeNormal = getPlaneNormal(planeIndex);
                auto& idx = *outCollIndices;
                const auto& v = *outCollVerts;
                for (size_t t = firstIndex; t + 2 < idx.size(); t += 3) {
                    const float* a = &v[(size_t)idx[t] * 3];
                    const float* b = &v[(size_t)idx[t + 1] * 3];
                    const float* c = &v[(size_t)idx[t + 2] * 3];
                    const float ux = b[0] - a[0], uy = b[1] - a[1], uz = b[2] - a[2];
                    const float wx = c[0] - a[0], wy = c[1] - a[1], wz = c[2] - a[2];
                    const float nx = uy * wz - uz * wy, ny = uz * wx - ux * wz, nz = ux * wy - uy * wx;
                    if (nx * planeNormal.x + ny * planeNormal.y + nz * planeNormal.z < 0.0f)
                        std::swap(idx[t + 1], idx[t + 2]);
                }
            }
        }
        Console::instance().printf(LogLevel::Info, "  DIF: %zu hull surfaces processed, %zu collision verts, %zu indices",
            totalSurfs, outCollVerts->size(), outCollIndices->size());
    }

    return !outMeshes.empty();
}

// ─── Animated lighting ────────────────────────────────────────────

// Keeps the animated lights and their relight plans, with the decoded base
// image of every lightmap a plan rewrites. A table that references outside
// its targets leaves the interior with its static lightmaps.
static void buildInteriorLighting(const DIFInterior& interior, DIFLoadResult& result,
                                  const char* name, bool skipGpu) {
    memcpy(result.baseAmbient, interior.baseAmbient, sizeof(result.baseAmbient));
    memcpy(result.alarmAmbient, interior.alarmAmbient, sizeof(result.alarmAmbient));
    DIFLightingData& lighting = result.lighting;
    lighting.hasAlarmState = interior.hasAlarmState;
    if (interior.animatedLights.empty()) return;

    std::vector<DIFLitSurface> surfaces(interior.surfaces.size());
    for (size_t i = 0; i < surfaces.size(); i++) {
        const DIFSurface& surface = interior.surfaces[i];
        surfaces[i] = {surface.lightCount, surface.lightStateInfoStart,
                       surface.mapOffsetX, surface.mapOffsetY, surface.mapSizeX, surface.mapSizeY};
    }
    const char* error = nullptr;
    if (!validateDIFLighting(interior.animatedLights, interior.lightStates, interior.lightStateData,
                             interior.lightStateBuffer.size(), surfaces, error)) {
        Console::instance().printf(LogLevel::Warn, "DIF: '%s' animated lights not used: %s", name, error);
        return;
    }
    auto plans = buildDIFLightingPlans(interior.animatedLights, interior.lightStates,
                                       interior.lightStateData, surfaces,
                                       interior.normalLMapIndices, interior.alarmLMapIndices,
                                       interior.hasAlarmState);
    if (!skipGpu) {
        for (const auto& [key, plan] : plans) {
            const int index = key / 2;
            if (lighting.basePixels.count(index)) continue;
            if (index >= (int)interior.lightmapEntries.size() ||
                interior.lightmapEntries[index].pngData.empty()) {
                Console::instance().printf(LogLevel::Warn,
                    "DIF: '%s' animated lights not used: lightmap %d has no image", name, index);
                return;
            }
            const auto& png = interior.lightmapEntries[index].pngData;
            int w = 0, h = 0, channels = 0;
            unsigned char* pixels = stbi_load_from_memory(png.data(), (int)png.size(), &w, &h, &channels, 4);
            if (!pixels) {
                Console::instance().printf(LogLevel::Warn,
                    "DIF: '%s' animated lights not used: lightmap %d does not decode", name, index);
                return;
            }
            DIFLightingData::Pixels& base = lighting.basePixels[index];
            base.width = w;
            base.height = h;
            base.rgba.assign(pixels, pixels + (size_t)w * h * 4);
            stbi_image_free(pixels);
        }
        for (const auto& [key, plan] : plans) {
            const DIFLightingData::Pixels& base = lighting.basePixels[key / 2];
            for (const auto& surface : plan.surfaces)
                if (surface.x + surface.width > base.width || surface.y + surface.height > base.height) {
                    Console::instance().printf(LogLevel::Warn,
                        "DIF: '%s' animated lights not used: surface patch outside lightmap %d",
                        name, key / 2);
                    lighting.basePixels.clear();
                    return;
                }
        }
    }
    lighting.lights = interior.animatedLights;
    lighting.states = interior.lightStates;
    lighting.stateBuffer = interior.lightStateBuffer;
    lighting.plans = std::move(plans);
}

// ─── Main DIF Loader ──────────────────────────────────────────────

DIFLoadResult loadDIF(const uint8_t* data, size_t size, const char* name, bool skipGpu,
                      bool enableRockSeams) {
    DIFLoadResult result;
    if (!data || size < 12) return result;

    const uint8_t* ptr = data;
    size_t rem = size;

    uint32_t fileVersion = capU32(readU32(ptr, rem));
    if (fileVersion != 44) {
        Console::instance().printf(LogLevel::Warn, "DIF: unsupported version %u (expected 44) for '%s'", fileVersion, name);
        return result;
    }

    Console::instance().printf(LogLevel::Debug, "DIF: loading '%s' v%u (%zu bytes)", name, fileVersion, size);

    bool hasPreview = readU8(ptr, rem) != 0;
    if (hasPreview) {
        uint32_t pngSize = readU32(ptr, rem);
        if (pngSize > 0 && pngSize <= rem) {
            ptr += pngSize; rem -= pngSize;
        }
    }

    uint32_t numDetailLevels = capU32(readU32(ptr, rem));
    if (numDetailLevels > kMaxDetailLevels) numDetailLevels = kMaxDetailLevels;

    // Current world rendering, collision, and bounds use only the first
    // (highest-detail) Interior. Avoid parsing lower LOD payloads that are not
    // consumed; some stock interiors use a secondary layout we do not need.
    const uint32_t loadedDetailLevels = std::min(numDetailLevels, 1u);
    size_t prevRem = rem;
    std::vector<DIFInterior> interiors(loadedDetailLevels);
    for (uint32_t i = 0; i < loadedDetailLevels; i++) {
        if (rem < 60) {
            Console::instance().printf(LogLevel::Warn, "DIF: not enough data for detail level %u", i);
            break;
        }
        if (!readInterior(ptr, rem, interiors[i])) {
            Console::instance().printf(LogLevel::Warn, "DIF: failed to parse detail level %u", i);
            break;
        }
        // Sanity: if we consumed suspiciously few bytes (e.g., all zeros), skip
        size_t consumed = prevRem - rem;
        if (interiors[i].surfaces.empty() && consumed < 100) {
            Console::instance().printf(LogLevel::Warn, "DIF: detail level %u suspiciously small, stopping", i);
            break;
        }
        prevRem = rem;
    }

    // Skip sub-objects and remaining top-level data (triggers, paths, etc.)
    // We only need the highest-detail level for rendering.


    if (interiors.empty()) return result;
    result.numDetailLevels = numDetailLevels;
    result.animatedLights = interiors[0].animatedLights;
    // Interior::getName: the NUL-terminated name at the light's offset.
    for (const DIFAnimatedLight& light : interiors[0].animatedLights) {
        const std::vector<char>& names = interiors[0].nameBuffer;
        std::string name;
        for (size_t i = light.nameIndex; i < names.size() && names[i]; ++i) name += names[i];
        result.lightNames.push_back(std::move(name));
    }
    result.lighting.lightNames=result.lightNames;
    result.hasAlarmState = interiors[0].hasAlarmState;
    for (int i = 0; i < 3; ++i) {
        result.boundsMin[i] = interiors[0].bbox[i];
        result.boundsMax[i] = interiors[0].bbox[i + 3];
    }


    StitchedDIFLighting stitched;
    const bool useStitched = !skipGpu && Renderer::useModernMaterialMaps() &&
        loadStitchedDIFLighting(data, size, name, interiors[0], stitched);
    if (!interiorToMeshes(interiors[0],
                          result.meshes,
                          result.textures,
                          result.materialFlags,
                          result.materialLightmapIndex,
                          result.materialAlarmLightmapIndex,
                          result.lightmaps,
                          result.materialNames,
                          skipGpu,
                          enableRockSeams,
                          useStitched ? &stitched : nullptr,
                          &result.hullCollisionVerts,
                          &result.hullCollisionIndices))
    {
        Console::instance().printf(LogLevel::Warn, "DIF: no meshes generated from '%s'", name);
        return result;
    }

    for (size_t i = 0; i < interiors[0].planeNormalIndices.size(); i++) {
        uint16_t normalIndex = interiors[0].planeNormalIndices[i];
        Point3F normal{0, 1, 0};
        if (normalIndex < interiors[0].uniqueNormals.size() / 3)
            normal = {interiors[0].uniqueNormals[normalIndex * 3],
                      interiors[0].uniqueNormals[normalIndex * 3 + 1],
                      interiors[0].uniqueNormals[normalIndex * 3 + 2]};
        result.interiorPlanes.push_back({normal, interiors[0].planeD[i]});
    }
    for (const auto& node : interiors[0].bspNodes)
        result.interiorBSP.push_back({node.planeIndex, node.frontIndex, node.backIndex});
    result.interiorSurfaces.resize(interiors[0].surfaces.size());
    for (size_t zone = 0; zone < interiors[0].zones.size(); ++zone) {
        const auto& z = interiors[0].zones[zone];
        for (uint32_t i = 0; i < z.surfaceCount && z.surfaceStart + i < interiors[0].zoneSurfaces.size(); ++i) {
            const uint16_t surfaceIndex = interiors[0].zoneSurfaces[z.surfaceStart + i];
            if (surfaceIndex < result.interiorSurfaces.size())
                result.interiorSurfaces[surfaceIndex].zones.push_back((uint16_t)zone);
        }
    }
    for (size_t index = 0; index < interiors[0].surfaces.size(); ++index) {
        const DIFSurface& surface = interiors[0].surfaces[index];
        auto& retained = result.interiorSurfaces[index];
        retained.planeIndex = surface.planeIndex;
        retained.textureIndex = surface.textureIndex;
        retained.flags = surface.surfaceFlags;
        std::vector<uint32_t> loop;
        if (surface.windingCount >= 3) {
            loop.push_back(0);
            for (uint32_t i = 1; i < surface.windingCount; i += 2) loop.push_back(i);
            for (uint32_t i = (surface.windingCount - 1) & ~1u; i > 0; i -= 2) loop.push_back(i);
        }
        retained.vertices.reserve(loop.size());
        for (size_t i = 0; i < loop.size() && i < 32; ++i) {
            if (!(surface.fanMask & (uint32_t(1) << i))) continue;
            const uint32_t winding = surface.windingStart + loop[i];
            if (winding >= interiors[0].windings.size()) continue;
            const uint32_t point = interiors[0].windings[winding];
            const size_t offset = (size_t)point * 3;
            if (offset > interiors[0].points.size() || interiors[0].points.size() - offset < 3) continue;
            retained.vertices.push_back({interiors[0].points[offset], interiors[0].points[offset + 1],
                                         interiors[0].points[offset + 2]});
        }
    }
    for (const auto& surface:interiors[0].nullSurfaces) {
        DIFLoadResult::InteriorSurface retained;
        retained.planeIndex=surface.planeIndex;
        retained.textureIndex=UINT16_MAX;
        retained.flags=surface.surfaceFlags;
        retained.collisionOnly=true;
        retained.vertices.reserve(surface.windingCount);
        for (uint32_t i=0;i<surface.windingCount;++i) {
            const size_t winding=(size_t)surface.windingStart+i;
            if (winding>=interiors[0].windings.size()) break;
            const size_t offset=(size_t)interiors[0].windings[winding]*3;
            if (offset>interiors[0].points.size()||interiors[0].points.size()-offset<3) break;
            retained.vertices.push_back({interiors[0].points[offset],interiors[0].points[offset+1],
                                         interiors[0].points[offset+2]});
        }
        if (retained.vertices.size()>=3) result.interiorSurfaces.push_back(std::move(retained));
    }
    result.interiorZoneNeighbors.resize(interiors[0].zones.size());
    for (size_t zone = 0; zone < interiors[0].zones.size(); zone++) {
        const auto& z = interiors[0].zones[zone];
        for (uint32_t i = 0; i < z.portalCount && z.portalStart + i < interiors[0].zonePortalList.size(); i++) {
            const uint16_t portalIndex = interiors[0].zonePortalList[z.portalStart + i];
            if (portalIndex >= interiors[0].portals.size()) continue;
            const auto& portal = interiors[0].portals[portalIndex];
            if (portal.zoneFront >= result.interiorZoneNeighbors.size() ||
                portal.zoneBack >= result.interiorZoneNeighbors.size() ||
                portal.zoneFront == portal.zoneBack) continue;
            auto& front = result.interiorZoneNeighbors[portal.zoneFront];
            auto& back = result.interiorZoneNeighbors[portal.zoneBack];
            if (std::find(front.begin(), front.end(), portal.zoneBack) == front.end())
                front.push_back(portal.zoneBack);
            if (std::find(back.begin(), back.end(), portal.zoneFront) == back.end())
                back.push_back(portal.zoneFront);
        }
    }
    for (const auto& portal : interiors[0].portals) {
        if (portal.zoneFront >= result.interiorZoneNeighbors.size() ||
            portal.zoneBack >= result.interiorZoneNeighbors.size()) continue;

        DIFLoadResult::InteriorPortal retained;
         retained.planeIndex = portal.planeIndex;
         retained.zoneFront = portal.zoneFront;
        retained.zoneBack = portal.zoneBack;
        for (uint32_t fan = 0; fan < portal.triFanCount; fan++) {
            uint32_t fanIndex = portal.triFanStart + fan;
            if (fanIndex >= interiors[0].windingIndices.size()) continue;
            const auto& triFan = interiors[0].windingIndices[fanIndex];
            for (uint32_t i = 0; i < triFan.windingCount; i++) {
                uint32_t windingIndex = triFan.windingStart + i;
                if (windingIndex >= interiors[0].windings.size()) continue;
                uint32_t point = interiors[0].windings[windingIndex];
                const size_t pointOffset = (size_t)point * 3;
                if (pointOffset > interiors[0].points.size() ||
                    interiors[0].points.size() - pointOffset < 3) continue;
                retained.vertices.push_back({interiors[0].points[pointOffset],
                                              interiors[0].points[pointOffset + 1],
                                              interiors[0].points[pointOffset + 2]});
            }
        }
        if (retained.vertices.size() >= 3)
            result.interiorPortals.push_back(std::move(retained));
    }

    buildInteriorLighting(interiors[0], result, name, skipGpu);
    if (!skipGpu && Renderer::useModernMaterialMaps())
        loadDIFProbeTextures(data, size, name, interiors[0], result.lighting.probes);
    if (useStitched && stitched.firstIndex >= 0) {
        for (size_t state = 0; state < stitched.donors.size(); ++state) {
            if (stitched.donors[state].empty()) continue;
            auto& donors = stitched.donors[state];
            for (auto it = donors.begin(); it != donors.end();) {
                const auto base = result.lighting.basePixels.find(it->first);
                bool valid = base != result.lighting.basePixels.end();
                if (valid) for (size_t p = 0; p < it->second.size(); p += 2)
                    if (it->second[p] >= base->second.rgba.size() / 4) { valid = false; break; }
                if (!valid) it = donors.erase(it); else ++it;
            }
            if (donors.empty()) continue;
            auto& atlas = result.lighting.stitched.emplace_back();
            atlas.index = stitched.firstIndex + (int)state;
            atlas.alarm = state != 0;
            atlas.width = (int)stitched.width; atlas.height = (int)stitched.height;
            atlas.rgba = std::move(stitched.pixels[state]);
            atlas.donors = std::move(stitched.donors[state]);
        }
    }

    DTSShape::DetailLevel dl;
    dl.size = interiors[0].minPixels > 0 ? interiors[0].minPixels : 1000.0f;
    dl.meshIndex = 0;
    result.details.push_back(dl);

    Console::instance().printf(LogLevel::Info, "DIF: loaded '%s' (%zu meshes, %zu textures, %zu lightmaps)",
        name, result.meshes.size(), result.textures.size(), result.lightmaps.size());
    if (getenv("TORCH_DIF_DIAG")) {
        Console::instance().printf(LogLevel::Debug,
            "  materialLightmapIndex: %zu entries", result.materialLightmapIndex.size());
        for (size_t i = 0; i < result.materialLightmapIndex.size() && i < 20; i++)
            Console::instance().printf(LogLevel::Debug,
                "  matLMIndex[%zu] = %d", i, (int)result.materialLightmapIndex[i]);
    }
    result.loaded = true;
    return result;
}
