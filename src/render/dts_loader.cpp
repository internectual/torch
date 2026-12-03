#include "render/dts_loader.h"
#include "render/dts_animation.h"
#include "render/dts_detail.h"
#include "render/texture_frames.h"
#include "core/console.h"
#include "core/engine.h"
#include "core/math.h"
#include "fs/file_system.h"
#include "render/material_parity.h"
#include <cstring>
#include <cmath>
#include <algorithm>
#include <unordered_map>
#include <cctype>
#include <map>

// DTS element-count sanity caps (prevent bad_alloc / parse hangs on hostile files)
static const int32_t kMaxDTSCount = 1 << 16;
static inline int32_t capCount(int32_t v) {
    if (v < 0) return 0;
    if (v > kMaxDTSCount) return kMaxDTSCount;
    return v;
}


struct DTSBuf {
    const uint32_t* buf32 = nullptr;
    const uint16_t* buf16 = nullptr;
    const uint8_t*  buf8  = nullptr;
    size_t pos32 = 0, pos16 = 0, pos8 = 0;
    size_t size32 = 0, size16 = 0, size8 = 0;
    int guard = 0;
    bool corrupted = false;

    uint32_t readU32() {
        if (pos32 >= size32) { corrupted = true; return 0; }
        return buf32[pos32++];
    }
    int32_t  readS32() { return (int32_t)readU32(); }
    float    readF32() {
        if (pos32 >= size32) { corrupted = true; return 0; }
        float f; memcpy(&f, &buf32[pos32++], 4); return f;
    }
    uint16_t readU16() {
        if (pos16 >= size16) { corrupted = true; return 0; }
        return buf16[pos16++];
    }
    int16_t  readS16() { return (int16_t)readU16(); }
    uint8_t  readU8()  {
        if (pos8 >= size8) { corrupted = true; return 0; }
        return buf8[pos8++];
    }
    Point3F readPoint3F() {
        // Native T2 DTS model space uses the established model basis. World
        // placement applies the separate proper Torque-world conversion.
        float x = readF32(), y = readF32(), z = readF32();
        return {x, z, y};
    }
    QuatF readQuat16() {
        int16_t x = readS16(), y = readS16(), z = readS16(), w = readS16();
        return {(float)x/32767.f, (float)z/32767.f, (float)y/32767.f, (float)w/32767.f};
    }
    // allocShape*(n) does NOT advance input; copyToShape*(n) advances input by n; get*(n) advances input by n
    void checkGuard() {
        uint32_t g32 = readU32();
        uint16_t g16 = readU16();
        uint8_t  g8  = readU8();
        if ((int)g32 != guard || (int)g16 != guard || (int8_t)g8 != (int8_t)guard) {
            static int guardWarnCount = 0;
            if (guardWarnCount < 5)
                Console::instance().printf(LogLevel::Warn,
                    "DTS: GUARD mismatch at %d (got %u/%u/%u) - continuing", guard, g32, g16, g8);
            guardWarnCount++;
        }
        guard++;
    }
    void alignS16() { if (pos16 & 1) pos16++; }
    void align8() { pos8 = (pos8 + 3) & ~(size_t)3; } // align to 4-byte boundary (matches T2 align32())
};

enum : uint32_t {
    DTSMesh_Standard = 0, DTSMesh_Skin = 1, DTSMesh_Decal = 2, DTSMesh_Sorted = 3, DTSMesh_Null = 4,
};

static const char* skipExts[] = {".lbioderm", ".ifl", ".iflod", ".dml", ".mis"};
static bool hasExt(const std::string& s, const char* ext) {
    if (s.size() < strlen(ext)) return false;
    auto p = s.rfind(ext);
    return p != std::string::npos && p + strlen(ext) == s.size();
}

bool updateSkinnedMesh(MeshData& mesh, SkinInfo& skin,
                       const std::vector<MatrixF>& nodeWorld,
                       const std::vector<MatrixF>& defaultTransforms) {
    if (!skin.hasSkin || mesh.vertices.empty()) return false;
    if (skin.vertexIndices.empty() || skin.initialPositions.empty()) return false;

    // Zero out positions and normals
    for (auto& v : mesh.vertices) {
        v.pos = {0, 0, 0};
        v.normal = {0, 0, 0};
    }

    // For each skin vertex entry, blend bone transform using initial (bind-pose) data
    for (size_t i = 0; i < skin.vertexIndices.size(); i++) {
        int32_t vertIdx = skin.vertexIndices[i];
        if (vertIdx < 0 || vertIdx >= (int)mesh.vertices.size()) continue;
        if (i >= skin.initialPositions.size()) break;

        int32_t boneIdx = (i < skin.boneIndices.size()) ? skin.boneIndices[i] : 0;
        int32_t nodeIdx = (i < skin.nodeIndices.size()) ? skin.nodeIndices[i] : 0;
        float weight = (i < skin.boneWeights.size()) ? skin.boneWeights[i] : 1.0f;

        if (weight < 0.001f) continue;

        // Compute bone transform: nodeWorld * initialTransform
        MatrixF boneTransform;
        if (nodeIdx >= 0 && nodeIdx < (int)nodeWorld.size())
            boneTransform = nodeWorld[nodeIdx];
        else
            boneTransform.identity();

        if (boneIdx >= 0 && boneIdx < (int)skin.initialTransforms.size())
            boneTransform = boneTransform * skin.initialTransforms[boneIdx];

        // Get bind-pose position and normal from skin data
        Point3F bindPos = skin.initialPositions[i];
        Point3F bindNrm = (i < skin.initialNormals.size()) ? skin.initialNormals[i] : Point3F{0,0,1};

        // Transform and accumulate
        Point3F transformedPos = boneTransform.transform(bindPos);
        Point3F transformedNrm = boneTransform.transformNormal(bindNrm);

        mesh.vertices[vertIdx].pos.x += weight * transformedPos.x;
        mesh.vertices[vertIdx].pos.y += weight * transformedPos.y;
        mesh.vertices[vertIdx].pos.z += weight * transformedPos.z;
        mesh.vertices[vertIdx].normal.x += weight * transformedNrm.x;
        mesh.vertices[vertIdx].normal.y += weight * transformedNrm.y;
        mesh.vertices[vertIdx].normal.z += weight * transformedNrm.z;
    }

    // Normalize normals
    for (auto& v : mesh.vertices) {
        float len = sqrtf(v.normal.x*v.normal.x + v.normal.y*v.normal.y + v.normal.z*v.normal.z);
        if (len > 0.001f) {
            v.normal.x /= len;
            v.normal.y /= len;
            v.normal.z /= len;
        }
    }

    mesh.updateGPU();
    return true;
}

// v15-v18 old format: read directly from sequential stream (no 3-buffer header).
// DebugGuard() values are synthetic — written to output buffer, NOT present in input.
// Little-endian cursor over the plain (non-buffered) part of a DTS file or a
// whole DSQ file. It shares the caller's cursor so mixed reads stay in sync.
struct DTSPlainReader {
    const uint8_t*& p;
    size_t& rem;
    DTSPlainReader(const uint8_t*& ptr, size_t& remaining) : p(ptr), rem(remaining) {}
    bool take(void* out, size_t n) {
        if (rem < n) { rem = 0; memset(out, 0, n); return false; }
        memcpy(out, p, n); p += n; rem -= n; return true;
    }
    int32_t s32() { int32_t v; take(&v, 4); return v; }
    float f32() { float v; take(&v, 4); return v; }
    int16_t s16() { int16_t v; take(&v, 2); return v; }
    uint8_t u8() { uint8_t v; take(&v, 1); return v; }
    // Same basis as DTSBuf: swap y/z into Torch model space.
    Point3F point3F() { float x = f32(), y = f32(), z = f32(); return {x, z, y}; }
    QuatF quat16() {
        int16_t x = s16(), y = s16(), z = s16(), w = s16();
        return {(float)x/32767.f, (float)z/32767.f, (float)y/32767.f, (float)w/32767.f};
    }
    // Name written by TSShape::writeName: S32 length + characters.
    std::string name() {
        const int32_t len = s32();
        if (len <= 0 || (size_t)len > rem) { if (len > 0) rem = 0; return {}; }
        std::string value((const char*)p, (size_t)len);
        p += len; rem -= len;
        return value;
    }
    // TSIntegerSet: S32 numInts, S32 numWords, then numWords U32 words.
    std::vector<int32_t> intSet() {
        std::vector<int32_t> bits;
        capCount(s32());
        const int32_t nw = capCount(s32());
        if (nw > 0 && nw < 256 && (size_t)(nw * 4) <= rem) {
            for (int w = 0; w < nw; w++) {
                int32_t word;
                memcpy(&word, p, 4);
                p += 4; rem -= 4;
                for (int b = 0; b < 32; b++)
                    if (word & (1 << b)) bits.push_back(w * 32 + b);
            }
        } else if (nw > 0 && nw < 1024) {
            // Skip corrupted data
            p += nw;
            if (rem >= (size_t)nw) rem -= nw; else rem = 0;
        }
        return bits;
    }
    void skipIntSet() {
        capCount(s32());
        const int32_t nw = capCount(s32());
        if (nw > 0 && nw < 256) {
            const size_t bytes = (size_t)nw * 4;
            if (bytes <= rem) { p += bytes; rem -= bytes; }
        }
    }
};

struct DTSSequenceHeader {
    int32_t nameIndex = -1;
    uint32_t flags = 0;
    int32_t numKeyframes = 0;
    float duration = 0.0f;
    int32_t priority = 0;
    int32_t firstGroundFrame = 0, numGroundFrames = 0;
    int32_t baseRotation = 0, baseTranslation = 0, baseScale = 0, baseObjectState = 0;
    int32_t firstTrigger = 0, numTriggers = 0;
    int version = 0;
    std::vector<int32_t> rotationMatters, translationMatters, scaleMatters;
    std::vector<int32_t> visMatters, frameMatters, matFrameMatters;
    std::vector<int32_t> iflMatters;
    float toolBegin = 0.0f;
};

// TSShape::Sequence::read. DSQ files store the name separately, so they pass
// readNameIndex=false.
static void readDTSSequenceHeader(DTSPlainReader& r, int ver, bool readNameIndex,
                                  DTSSequenceHeader& seq) {
    seq.version = ver;
    if (readNameIndex) seq.nameIndex = capCount(r.s32());
    if (ver > 21) seq.flags = (uint32_t)capCount(r.s32());
    seq.numKeyframes = capCount(r.s32());
    seq.duration = r.f32();
    if (ver < 22) {
        // blend, cyclic, makePath bools
        const bool blend = r.u8() != 0, cyclic = r.u8() != 0;
        r.u8();
        if (blend) seq.flags |= 0x8;
        if (cyclic) seq.flags |= 0x10;
    }
    seq.priority = r.s32();
    seq.firstGroundFrame = capCount(r.s32());
    seq.numGroundFrames = capCount(r.s32());
    if (ver > 21) {
        seq.baseRotation = capCount(r.s32());
        seq.baseTranslation = capCount(r.s32());
        seq.baseScale = capCount(r.s32());
        seq.baseObjectState = capCount(r.s32());
        capCount(r.s32()); // baseDecalState
    } else if (ver >= 17) {
        seq.baseRotation = capCount(r.s32());
        seq.baseTranslation = seq.baseRotation; // baseTranslation = baseRotation for v<22
        seq.baseObjectState = capCount(r.s32());
        capCount(r.s32()); // baseDecalState
    }
    if (ver > 8) { seq.firstTrigger = capCount(r.s32()); seq.numTriggers = capCount(r.s32()); }
    if (ver > 7) seq.toolBegin = r.f32();
    seq.rotationMatters = r.intSet();
    if (ver >= 22) {
        seq.translationMatters = r.intSet();
        seq.scaleMatters = r.intSet();
    } else {
        // v<22: translationMatters = rotationMatters; scale not animated.
        seq.translationMatters = seq.rotationMatters;
    }
    if (ver > 10) r.skipIntSet(); // decalMatters
    if (ver > 5) seq.iflMatters = r.intSet();
    seq.visMatters = r.intSet();
    seq.frameMatters = r.intSet();
    seq.matFrameMatters = r.intSet();
    if (ver < 17) r.skipIntSet(); // nodeTransformStatic (obsolete)
}

struct DTSKeyPools {
    const std::vector<QuatF>* rotations;
    const std::vector<Point3F>* translations;
    const std::vector<float>* uniformScales;
    const std::vector<Point3F>* alignedScales;
    // TSShape groundTranslations / groundRotations (null when not kept).
    const std::vector<Point3F>* groundTranslations = nullptr;
    const std::vector<QuatF>* groundRotations = nullptr;
};

// Expands a sequence's node keyframes. The r-th member of a matters set owns
// keyframes base + r * numKeyframes; nodeFor maps the member (a node index in
// the source shape) to this shape's node, or -1 to drop it.
template <typename NodeFor>
static void buildDTSNodeAnimation(DTSShape::Animation& anim, const DTSSequenceHeader& seq,
                                  const DTSKeyPools& pools, NodeFor nodeFor) {
    const int32_t numKFrames = seq.numKeyframes;
    const float dur = seq.duration;
    anim.duration = dur;
    anim.iflMatters = seq.iflMatters;
    anim.toolBegin = seq.toolBegin;
    // The sequence's ground frames: how the shape's root moves over it.
    if (pools.groundTranslations && pools.groundRotations)
        for (int32_t i = 0; i < seq.numGroundFrames; ++i) {
            const size_t frame = (size_t)(seq.firstGroundFrame + i);
            if (frame >= pools.groundTranslations->size() || frame >= pools.groundRotations->size()) break;
            anim.groundTranslations.push_back((*pools.groundTranslations)[frame]);
            anim.groundRotations.push_back((*pools.groundRotations)[frame]);
        }
    // TSShape::Sequence flags: Blend=0x08, Cyclic=0x10.
    anim.looping = (seq.flags & 0x10) != 0;
    anim.blend = (seq.flags & 0x8) != 0;
    if (numKFrames <= 0) return;

    auto frameTime = [&](int k) {
        return dtsKeyframeTime(k,numKFrames,dur);
    };
    // Keyframes are shared by node and frame across the channels.
    std::unordered_map<int64_t, size_t> keyframeIndex;
    auto keyframeFor = [&](int32_t nodeIdx, int frame) -> DTSShape::Keyframe& {
        const int64_t key = ((int64_t)nodeIdx << 32) | (uint32_t)frame;
        auto found = keyframeIndex.find(key);
        if (found != keyframeIndex.end()) return anim.keyframes[found->second];
        keyframeIndex.emplace(key, anim.keyframes.size());
        const float t = frameTime(frame);
        DTSShape::Keyframe kf;
        kf.time = t;
        kf.nodeIndex = nodeIdx;
        kf.rotation = {0, 0, 0, 1};
        kf.translation = {0, 0, 0};
        kf.scale = {1, 1, 1};
        // Unanimated components keep the node's bind pose.
        kf.hasRotation = kf.hasTranslation = kf.hasScale = false;
        anim.keyframes.push_back(kf);
        return anim.keyframes.back();
    };

    for (size_t j = 0; j < seq.rotationMatters.size(); j++) {
        const int32_t nodeIdx = nodeFor(seq.rotationMatters[j]);
        if (nodeIdx < 0) continue;
        for (int k = 0; k < numKFrames; k++) {
            DTSShape::Keyframe& kf = keyframeFor(nodeIdx, k);
            kf.hasRotation = true;
            const int32_t idx = seq.baseRotation + (int32_t)j * numKFrames + k;
            if (idx >= 0 && idx < (int)pools.rotations->size())
                kf.rotation = (*pools.rotations)[idx];
        }
    }
    for (size_t j = 0; j < seq.translationMatters.size(); j++) {
        const int32_t nodeIdx = nodeFor(seq.translationMatters[j]);
        if (nodeIdx < 0) continue;
        for (int k = 0; k < numKFrames; k++) {
            DTSShape::Keyframe& kf = keyframeFor(nodeIdx, k);
            const int32_t idx = seq.baseTranslation + (int32_t)j * numKFrames + k;
            if (idx >= 0 && idx < (int)pools.translations->size()) {
                kf.hasTranslation = true;
                kf.translation = (*pools.translations)[idx];
            }
        }
    }
    const bool uniformScale = (seq.flags & 0x1) != 0;
    const bool alignedScale = (seq.flags & 0x2) != 0;
    for (size_t j = 0; j < seq.scaleMatters.size(); j++) {
        const int32_t nodeIdx = nodeFor(seq.scaleMatters[j]);
        if (nodeIdx < 0) continue;
        for (int k = 0; k < numKFrames; k++) {
            DTSShape::Keyframe& kf = keyframeFor(nodeIdx, k);
            const int32_t idx = seq.baseScale + (int32_t)j * numKFrames + k;
            if (uniformScale && idx >= 0 && idx < (int)pools.uniformScales->size()) {
                const float value = (*pools.uniformScales)[idx];
                kf.scale = {value, value, value};
                kf.hasScale = true;
            } else if (alignedScale && idx >= 0 && idx < (int)pools.alignedScales->size()) {
                kf.scale = (*pools.alignedScales)[idx];
                kf.hasScale = true;
            }
        }
    }

    // Sort keyframes by node then time for efficient lookup
    std::sort(anim.keyframes.begin(), anim.keyframes.end(),
        [](const DTSShape::Keyframe& a, const DTSShape::Keyframe& b) {
            if (a.nodeIndex != b.nodeIndex) return a.nodeIndex < b.nodeIndex;
            return a.time < b.time;
        });
}

struct DTSObjectState { float vis; int32_t frameIndex; int32_t matFrameIndex; };

// Expands a sequence's object vis/frame/material-frame keyframes.
static void buildDTSObjectAnimation(DTSShape::Animation& anim, const DTSSequenceHeader& seq,
                                    const std::vector<DTSObjectState>& objStates) {
    const int32_t numKFrames = seq.numKeyframes;
    const float dur = seq.duration;
    const int32_t baseObjState = seq.baseObjectState;
    const std::vector<int32_t>& visMatters = seq.visMatters;
    const std::vector<int32_t>& frameMatters = seq.frameMatters;
    const std::vector<int32_t>& matFrameMatters = seq.matFrameMatters;
    // Generate object keyframes for vis/frame animation
    if (numKFrames > 0 && (!visMatters.empty() || !frameMatters.empty() || !matFrameMatters.empty())) {
        // Torque packs object states using the union of all object-state
        // memberships, rather than a separate index per membership set.
        std::vector<int32_t> objectMatters;
        auto addObjectMatters = [&](const std::vector<int32_t>& matters) {
            for (int32_t object : matters) {
                if (std::find(objectMatters.begin(), objectMatters.end(), object) == objectMatters.end())
                    objectMatters.push_back(object);
            }
        };
        addObjectMatters(visMatters);
        addObjectMatters(frameMatters);
        addObjectMatters(matFrameMatters);
        std::sort(objectMatters.begin(), objectMatters.end());
        auto objectStateNumber = [&](int32_t object) -> int32_t {
            auto it = std::find(objectMatters.begin(), objectMatters.end(), object);
            return it == objectMatters.end() ? -1 : (int32_t)(it - objectMatters.begin());
        };
        // Object state rows are indexed by the sorted union of every
        // membership set. This also preserves material-only animations.
        for (int j = 0; j < (int)objectMatters.size(); j++) {
            int32_t objIdx = objectMatters[j];
            int32_t stateObject = objectStateNumber(objIdx);
            if (stateObject < 0) continue;
            for (int k = 0; k < numKFrames; k++) {
                int32_t stateIdx = baseObjState + stateObject * numKFrames + k;
                if (stateIdx < 0 || stateIdx >= (int)objStates.size()) continue;
                DTSShape::ObjectKeyframe okf;
                okf.objectIndex = objIdx;
                okf.time = dtsKeyframeTime(k,numKFrames,dur);
                okf.vis = objStates[stateIdx].vis;
                okf.frameIndex = objStates[stateIdx].frameIndex;
                okf.matFrameIndex = objStates[stateIdx].matFrameIndex;
                anim.objectKeyframes.push_back(okf);
            }
        }
        // Sort object keyframes by object index then time
        std::sort(anim.objectKeyframes.begin(), anim.objectKeyframes.end(),
            [](const DTSShape::ObjectKeyframe& a, const DTSShape::ObjectKeyframe& b) {
                if (a.objectIndex != b.objectIndex) return a.objectIndex < b.objectIndex;
                return a.time < b.time;
            });
    }
}

// Every named material gets a texture slot, loaded or not. A skin replaces its material's slot
// (DTSShape::applySkin), so a base texture the install lacks (the demo has base.lmale but no
// base.mmale/base.hmale) must not leave its meshes at -1 and shift every later slot.
template <class Slots>
static void giveEveryMaterialASlot(DTSLoadResult& result, Slots& slots,
                                   const std::vector<uint32_t>& dtsMatFlags) {
    result.materialSlots.assign(slots.size(), -1);
    for (size_t i = 0; i < slots.size(); ++i) {
        if (slots[i].texIdx < 0 && i < result.materialNames.size() && !result.materialNames[i].empty()) {
            slots[i].texIdx = (int)result.textures.size();
            result.materialFlags.push_back(i < dtsMatFlags.size() ? dtsMatFlags[i] : 0u);
            result.textures.emplace_back();
        }
        result.materialSlots[i] = slots[i].texIdx;
    }
}

static DTSLoadResult loadDTSOld(const uint8_t* data, size_t size, const char* name) {
    DTSLoadResult result;
    if (!data || size < 4) return result;
    try {
    size_t pos = 0;
    auto rS32 = [&]() -> int32_t { if (pos+4 > size) { return 0; } int32_t v; memcpy(&v, data+pos, 4); pos+=4; return v; };
    auto rU32 = [&]() -> uint32_t { if (pos+4 > size) { return 0; } uint32_t v; memcpy(&v, data+pos, 4); pos+=4; return v; };
    auto rF32 = [&]() -> float { if (pos+4 > size) { return 0; } float v; memcpy(&v, data+pos, 4); pos+=4; return v; };
    auto rS16 = [&]() -> int16_t { if (pos+2 > size) { return 0; } int16_t v; memcpy(&v, data+pos, 2); pos+=2; return v; };
    auto rU16 = [&]() -> uint16_t { if (pos+2 > size) { return 0; } uint16_t v; memcpy(&v, data+pos, 2); pos+=2; return v; };
    auto rU8 = [&]() -> uint8_t { if (pos >= size) { return 0; } return data[pos++]; };
    auto skip = [&](size_t n) { pos = (pos + n <= size) ? pos + n : size; };
    auto eof = [&]() { return pos >= size; };
    auto readCount = [&](int32_t maximum) -> int32_t {
        const int32_t value = rS32();
        if (value < 0 || value > maximum) {
            pos = size;
            return 0;
        }
        return value;
    };

    const uint16_t ver16 = rU16();
    (void)rU16(); // padding
    int ver = (int)ver16;
    if (ver < 15 || ver > 18) return result;

    // Stream layout: no guards in file, DebugGuard() is synthetic.
    // After version+pad, stream contains: bounds → header counts → data sections...

    // Bounds: radius, tubeRadius, center(3), min(3), max(3) = 11 F32s
    result.radius = rF32();
    (void)rF32(); // tubeRadius
    result.center.x = rF32(); result.center.y = rF32(); result.center.z = rF32();
    float bminx = rF32(), bminy = rF32(), bminz = rF32();
    float bmaxx = rF32(), bmaxy = rF32(), bmaxz = rF32();
    result.boundsMin = {bminx, bminy, bminz};
    result.boundsMax = {bmaxx, bmaxy, bmaxz};
    result.hasBounds = bmaxx >= bminx && bmaxy >= bminy && bmaxz >= bminz;

    // Header counts (read sequentially from stream, stored at output positions [0]-[14])
    int32_t numNodes = readCount(100000);
    struct OldNode { int32_t ni, pi; };
    std::vector<OldNode> nodes(numNodes);
    for (int i = 0; i < numNodes; i++) {
        nodes[i].ni = rS32();
        nodes[i].pi = rS32();
        if (ver < 17) rU8(); // obsolete bool member
        // v17+: 2 S32s read, then 3 computed (not in stream)
        // v<17: 2 S32s + 1 bool read, then 3 computed (not in stream)
    }

    int32_t numObjects = readCount(100000);
    struct OldObj { int32_t ni, nm, sm, no; };
    std::vector<OldObj> objs(numObjects);
    for (int i = 0; i < numObjects; i++) {
        objs[i].ni = rS32(); objs[i].nm = rS32(); objs[i].sm = rS32(); objs[i].no = rS32();
    }

    int32_t numDecals = readCount(100000);
    skip(numDecals * 4 * 4); // 4 S32s per decal (not needed)

    int32_t numIFLs = readCount(100000);
    std::vector<std::pair<int32_t, int32_t>> iflNameSlots(numIFLs); // nameIndex, materialSlot
    for (auto& ifl : iflNameSlots) { ifl.first = rS32(); ifl.second = rS32(); }

    int32_t numSubShapes = readCount(100000);
    std::vector<int32_t> subFirstNode(numSubShapes), subFirstObj(numSubShapes), subFirstDecal(numSubShapes);
    for (int i = 0; i < numSubShapes; i++) subFirstNode[i] = rS32();
    result.subShapeFirstNode = subFirstNode;
    rS32(); // tossed (subShapeLastNode not in file)
    for (int i = 0; i < numSubShapes; i++) subFirstObj[i] = rS32();
    rS32(); // tossed
    for (int i = 0; i < numSubShapes; i++) subFirstDecal[i] = rS32();

    // Mesh index list (v15 only)
    if (ver < 16) { int32_t sz = capCount(rS32()); skip((size_t)sz * 4); }

    // Keyframes (v15-v16 only)
    if (ver < 17) { int32_t sz = capCount(rS32()); skip((size_t)sz * 3 * 4); }

    // Default node states: rotations (S16×4 per node) + translations (F32×3 per node)
    int32_t numNodeStates = readCount(100000);
    std::vector<QuatF> defRot(numNodeStates);
    std::vector<Point3F> defTrans(numNodeStates);
    for (int i = 0; i < numNodeStates; i++) {
        int16_t rx = rS16(), ry = rS16(), rz = rS16(), rw = rS16();
        defRot[i] = {(float)rx/32767.f, (float)ry/32767.f, (float)rz/32767.f, (float)rw/32767.f};
        defTrans[i] = {rF32(), rF32(), rF32()};
    }

    // Object states (F32 vis, S32 frameIndex, S32 matFrameIndex per state)
    int32_t numObjStates = capCount(rS32());
    std::vector<DTSObjectState> objStates(numObjStates);
    for (auto& state : objStates) {
        state.vis = rF32();
        state.frameIndex = capCount(rS32());
        state.matFrameIndex = capCount(rS32());
    }
    // The first numObjects states are each object's default state.
    for (int i = 0; i < numObjects && i < numObjStates; ++i)
        result.objectDefaults.push_back({objStates[i].vis, objStates[i].frameIndex, objStates[i].matFrameIndex});

    // Decal states
    int32_t numDecalStates = capCount(rS32());
    for (int i = 0; i < numDecalStates; i++) rS32();

    // Triggers (U32 state, F32 pos per trigger)
    int32_t numTriggers = capCount(rS32());
    for (int i = 0; i < numTriggers; i++) { rU32(); rF32(); }

    // Details: nameIndex, sub, objDetail, size (4 S32s per detail)
    int32_t numDetails = capCount(rS32());
    struct OldDetail { int32_t nameIdx, sub, objDetail; float sz; };
    std::vector<OldDetail> details(numDetails);
    for (int i = 0; i < numDetails; i++) {
        details[i].nameIdx = rS32(); details[i].sub = rS32(); details[i].objDetail = rS32(); details[i].sz = rF32();
    }

    // Sequences. v17+ index the shared node-state pool (defaults first,
    // then keyframes) in the old loader's native basis.
    int32_t numSeqs = capCount(rS32());
    std::vector<std::pair<int32_t, DTSShape::Animation>> oldAnimations;
    {
        const uint8_t* cursor = data + pos;
        size_t remaining = size - pos;
        DTSPlainReader reader(cursor, remaining);
        const std::vector<float> noUniformScales;
        const std::vector<Point3F> noAlignedScales;
        const DTSKeyPools pools{&defRot, &defTrans, &noUniformScales, &noAlignedScales};
        for (int s = 0; s < numSeqs; s++) {
            DTSSequenceHeader seq;
            if (ver < 17) {
                // startKeyframe/endKeyframe layout: consume, but the old
                // keyframe table is not supported.
                reader.s32(); reader.s32(); reader.s32(); reader.f32();
                reader.u8(); reader.u8(); reader.u8();
                reader.s32(); reader.s32(); reader.s32();
                reader.s32(); reader.s32(); reader.f32();
                for (int set = 0; set < 8; ++set) reader.skipIntSet();
                continue;
            }
            readDTSSequenceHeader(reader, ver, true, seq);
            DTSShape::Animation anim;
            buildDTSNodeAnimation(anim, seq, pools, [](int32_t node) { return node; });
            buildDTSObjectAnimation(anim, seq, objStates);
            oldAnimations.emplace_back(seq.nameIndex, std::move(anim));
        }
        pos = size - remaining;
    }

    // Meshes — read meshType as S32, then mesh body
    int32_t numMeshes = capCount(rS32());

    for (int m = 0; m < numMeshes && m < 10000; m++) {
        if (eof()) break;
        int32_t meshType = rS32();
        if (meshType == 4) {
            // Null meshes have no data but we must preserve index mapping
            result.meshes.push_back(MeshData());
            result.skins.push_back(SkinInfo());
            continue;
        }

        // Mesh body from readAllocMesh (v15-v18):
        // DebugGuard (synthetic, no stream read)
        // numFrames (S32), numMatFrames (S32)
        // parentMesh: oldAlloc only, NOT in stream (hardcoded to -1)
        // bounds: oldAlloc only, NOT in stream (computed later)
        // numVerts, verts, numTVerts, tverts, numNorms, norms, prims, indices, merge, vertsPerFrame, flags

        int32_t numFrames = rS32();
        if (numFrames < 1 || numFrames > 10000) numFrames = 1;
        (void)rS32(); // numMatFrames; material animation is not represented by this mesh type
        // parentMesh and bounds are oldAlloc'd, NOT read from stream

        int32_t numVerts = rS32();
        if (numVerts < 0 || numVerts > 100000) numVerts = 0;
        std::vector<Point3F> verts(numVerts);
        for (int i = 0; i < numVerts; i++) verts[i] = {rF32(), rF32(), rF32()};

        int32_t numTVerts = rS32();
        if (numTVerts < 0 || numTVerts > 100000) numTVerts = 0;
        std::vector<Point2F> tverts(numTVerts);
        for (int i = 0; i < numTVerts; i++) tverts[i] = {rF32(), rF32()};

        int32_t numNorms = rS32();
        if (numNorms < 0 || numNorms > 100000) numNorms = 0;
        std::vector<Point3F> norms(numNorms);
        for (int i = 0; i < numNorms; i++) norms[i] = {rF32(), rF32(), rF32()};

        // Primitives
        int32_t numPrims = rS32();
        if (numPrims < 0 || numPrims > 10000) numPrims = 0;
        std::vector<int32_t> primStart(numPrims), primNumElems(numPrims), primMatIdx(numPrims);
        if (ver < 18) {
            for (int i = 0; i < numPrims; i++) { primStart[i] = (int16_t)rS32(); primNumElems[i] = (int16_t)rS32(); }
            for (int i = 0; i < numPrims; i++) primMatIdx[i] = rS32();
        } else {
            for (int i = 0; i < numPrims; i++) {
                primStart[i] = rS16();
                primNumElems[i] = rS16();
                primMatIdx[i] = rS32();
            }
        }
        // Indices
        int32_t numIndices = rS32();
        if (numIndices < 0 || numIndices > 100000) numIndices = 0;
        std::vector<uint32_t> indices(numIndices);
        if (ver < 18) {
            for (int i = 0; i < numIndices; i++) indices[i] = (uint16_t)rU32();
        } else {
            for (int i = 0; i < numIndices; i++) indices[i] = (uint16_t)rU16();
        }

        // mergeIndices: oldAlloc only, NOT read from stream
        int32_t vertsPerFrame = rS32();
        if (vertsPerFrame <= 0 || vertsPerFrame > numVerts) vertsPerFrame = numVerts;
        rS32(); // flags

        // Skin mesh extension (after base mesh body) — old format readAllocMesh layout
        if (meshType == 1) {
            int32_t sz;
            sz = rS32(); skip(capCount(sz) * 3 * 4); // initialVerts: count + count*3 F32s
            sz = rS32(); skip(capCount(sz) * 3 * 4); // initialNorms: count + count*3 F32s
            sz = rS32(); skip(capCount(sz) * 16 * 4); // initTransforms: count + count*16 F32s
            sz = rS32(); skip(capCount(sz) * 4); // vertexIndex: count + count S32s
            sz = rS32(); skip(capCount(sz) * 4); // boneIndex: count + count S32s
            // weight slots are oldAlloc'd only (no stream read for storage)
            sz = rS32(); skip(capCount(sz) * 4); // nodeIndex: count + count S32s
            sz = rS32(); skip(capCount(sz) * 4); // weight: count + count F32s
        }
        if (meshType == 3) {
            // SortedMesh extension
            int32_t sz;
            sz = rS32(); skip(capCount(sz) * 8 * 4); // clusters (8 S32s each)
            sz = rS32(); skip(capCount(sz) * 4); // startCluster
            sz = rS32(); skip(capCount(sz) * 4); // firstVerts
            sz = rS32(); skip(capCount(sz) * 4); // numVerts
            sz = rS32(); skip(capCount(sz) * 4); // firstTVerts
            rU8(); // alwaysWriteZ (read as bool)
        }
        if (meshType == 2) {
            // DecalMesh extension
            int32_t sz;
            sz = rS32(); skip(capCount(sz) * 4); // startPrimitive
            if (ver >= 17) {
                sz = rS32(); skip(capCount(sz) * 4); // startTVerts (obsolete)
                sz = rS32(); skip(capCount(sz) * 4); // tvertIndex (obsolete)
            }
            rS32(); // materialIndex
        }

        // Build MeshData
        MeshData md;
        int nodeIdx = -1;
        for (int oi = 0; oi < numObjects; oi++) {
            if (m >= objs[oi].sm && m < objs[oi].sm + objs[oi].nm) {
                nodeIdx = objs[oi].no; break;
            }
        }
        for (int vi = 0; vi < vertsPerFrame; vi++) {
            Vertex v;
            v.pos = (vi < (int)verts.size()) ? verts[vi] : Point3F{0,0,0};
            v.normal = (vi < (int)norms.size()) ? norms[vi] : Point3F{0,1,0};
            v.uv = (vi < (int)tverts.size()) ? tverts[vi] : Point2F{0,0};
            v.color = {1,1,1,1};
            md.vertices.push_back(v);
        }
        md.tvertIndices.resize(md.vertices.size());
        for (size_t vi = 0; vi < md.tvertIndices.size(); ++vi)
            md.tvertIndices[vi] = (int32_t)vi;
        for (int pi = 0; pi < numPrims; pi++) {
            if (primNumElems[pi] < 3) continue;
            int32_t type = primMatIdx[pi] & (3 << 30);
            if (type == (1 << 30)) {
                for (int i = 0; i + 2 < primNumElems[pi]; i++) {
                    int s = primStart[pi];
                    if (s + i + 2 < (int)indices.size()) {
                        if (i & 1) { md.indices.push_back(indices[s+i+1]); md.indices.push_back(indices[s+i]); md.indices.push_back(indices[s+i+2]); }
                        else { md.indices.push_back(indices[s+i]); md.indices.push_back(indices[s+i+1]); md.indices.push_back(indices[s+i+2]); }
                    }
                }
            } else if (type == (2 << 30)) {
                for (int i = 1; i + 1 < primNumElems[pi]; i++) {
                    int s = primStart[pi];
                    if (s + i + 1 < (int)indices.size()) { md.indices.push_back(indices[s]); md.indices.push_back(indices[s+i]); md.indices.push_back(indices[s+i+1]); }
                }
            } else {
                for (int i = 0; i + 2 < primNumElems[pi]; i += 3) {
                    int s = primStart[pi];
                    if (s + i + 2 < (int)indices.size()) { md.indices.push_back(indices[s+i]); md.indices.push_back(indices[s+i+1]); md.indices.push_back(indices[s+i+2]); }
                }
            }
            if (md.indices.size() > 1000000) break;
        }
        // Extract material index from first primitive (MaterialMask = 0x0FFFFFFF)
        {
            int32_t matMask = 0x0FFFFFFF;
            int32_t bestMat = 0, bestCount = 0;
            std::unordered_map<int32_t, int32_t> matCounts;
            for (int pi = 0; pi < numPrims; pi++) {
                if (primMatIdx[pi] & (1 << 28)) continue; // NoMaterial flag
                int32_t mi = primMatIdx[pi] & matMask;
                matCounts[mi]++;
            }
            for (auto& [m, c] : matCounts) {
                if (c > bestCount) { bestCount = c; bestMat = m; }
            }
            md.materialIdx = bestCount > 0 ? bestMat : 0;
        }
        md.nodeIndex = nodeIdx;
        md.numTVertsPerFrame = vertsPerFrame;
        md.numFrames = vertsPerFrame > 0 ? std::max(1, std::min(numFrames, numVerts / vertsPerFrame)) : 1;
        if (md.numFrames > 1) { md.frameVertices = verts; md.frameNormals = norms; }
        // Fix winding: first check if winding is already correct using vertex normals.
        // Only apply center-based fix when vertex normals reveal systematic winding errors.
        {
            Point3F center{0,0,0};
            for (auto& v : md.vertices) { center.x += v.pos.x; center.y += v.pos.y; center.z += v.pos.z; }
            float invN = 1.0f / std::max(1, (int)md.vertices.size());
            center.x *= invN; center.y *= invN; center.z *= invN;

            // First pass: check if vertex normals agree with face normals
            int disagreeCount = 0, totalCount = 0;
            for (size_t fi = 0; fi + 2 < md.indices.size(); fi += 3) {
                int i0 = md.indices[fi], i1 = md.indices[fi+1], i2 = md.indices[fi+2];
                if (i0 < 0 || i0 >= (int)md.vertices.size() || i1 < 0 || i1 >= (int)md.vertices.size() || i2 < 0 || i2 >= (int)md.vertices.size()) continue;
                if (i0 == i1 || i1 == i2 || i0 == i2) continue;
                auto& v0 = md.vertices[i0].pos; auto& v1 = md.vertices[i1].pos; auto& v2 = md.vertices[i2].pos;
                float e1x = v1.x-v0.x, e1y = v1.y-v0.y, e1z = v1.z-v0.z;
                float e2x = v2.x-v0.x, e2y = v2.y-v0.y, e2z = v2.z-v0.z;
                float fnx = e1y*e2z - e1z*e2y, fny = e1z*e2x - e1x*e2z, fnz = e1x*e2y - e1y*e2x;
                auto& n0 = md.vertices[i0].normal; auto& n1 = md.vertices[i1].normal; auto& n2 = md.vertices[i2].normal;
                float vnx = n0.x+n1.x+n2.x, vny = n0.y+n1.y+n2.y, vnz = n0.z+n1.z+n2.z;
                float nDot = fnx*vnx + fny*vny + fnz*vnz;
                float nlen = sqrtf(vnx*vnx + vny*vny + vnz*vnz);
                totalCount++;
                if (nlen > 0.001f && nDot < 0) disagreeCount++;
            }

            // If vertex normals disagree on many faces, winding is systematically wrong — fix it with center test
            bool needsFix = (totalCount > 0 && (float)disagreeCount / totalCount > 0.3f);

            if (needsFix) {
                for (size_t fi = 0; fi + 2 < md.indices.size(); fi += 3) {
                    int i0 = md.indices[fi], i1 = md.indices[fi+1], i2 = md.indices[fi+2];
                    if (i0 < 0 || i0 >= (int)md.vertices.size() || i1 < 0 || i1 >= (int)md.vertices.size() || i2 < 0 || i2 >= (int)md.vertices.size()) continue;
                    if (i0 == i1 || i1 == i2 || i0 == i2) continue;
                    auto& v0 = md.vertices[i0].pos; auto& v1 = md.vertices[i1].pos; auto& v2 = md.vertices[i2].pos;
                    float fcx = (v0.x+v1.x+v2.x)/3.0f, fcy = (v0.y+v1.y+v2.y)/3.0f, fcz = (v0.z+v1.z+v2.z)/3.0f;
                    float e1x = v1.x-v0.x, e1y = v1.y-v0.y, e1z = v1.z-v0.z;
                    float e2x = v2.x-v0.x, e2y = v2.y-v0.y, e2z = v2.z-v0.z;
                    float fnx = e1y*e2z - e1z*e2y, fny = e1z*e2x - e1x*e2z, fnz = e1x*e2y - e1y*e2x;
                    float dx = fcx-center.x, dy = fcy-center.y, dz = fcz-center.z;
                    float dot = fnx*dx + fny*dy + fnz*dz;
                    if (dot < 0) { std::swap(md.indices[fi+1], md.indices[fi+2]); }
                }
            }
        }
        if (!md.vertices.empty() && !md.indices.empty()) {
        result.meshes.push_back(std::move(md));
        }
    }

    // Names
    int32_t numNames = capCount(rS32());
    std::vector<std::string> names(numNames);
    for (int i = 0; i < numNames; i++) {
        int32_t sz = rS32();
        if (sz > 0 && sz < 1000 && pos + sz <= size) {
            names[i] = std::string((const char*)data + pos, sz);
            pos += sz;
        }
    }

    for (const auto& [nameIndex, slot] : iflNameSlots)
        if (nameIndex >= 0 && nameIndex < (int)names.size()) {
            std::string name = names[nameIndex];
            std::replace(name.begin(), name.end(), '\\', '/'); // readIflMaterials fixes slashes
            result.iflMaterials.push_back({name, slot});
        }

    // Material list (old format v<19: embedded in S32 stream)
    // T2 format: gotList(S32), then TSMaterialList::read = version(U8) + count(U32) + names + flags(reflectance,bump,detail in separate loops)
    int32_t gotList = rS32();
    if (gotList != 0) {
        (void)rU8(); // TSMaterialList version
        int32_t numMats = capCount(rS32());   // material count
        result.materialNames.resize(numMats);
        result.materialFlags.resize(numMats, 0);
        // Read names first (MaterialList::read: version + count + names)
        // T2 readString reads U8 length (1 byte) + string bytes
        for (int i = 0; i < numMats; i++) {
            uint8_t nameLen = rU8();
            if (nameLen > 0 && pos + nameLen <= size) {
                result.materialNames[i] = std::string((const char*)data + pos, nameLen);
                pos += nameLen;
            }
        }
        // Read flags, reflectance, bump, detail in SEPARATE loops (TSMaterialList::read)
        for (int i = 0; i < numMats; i++) {
            uint32_t rawFlags = rS32();
            uint32_t flags = 0;
            if (rawFlags & (1 << 0)) flags |= 16;
            if (rawFlags & (1 << 1)) flags |= 32;
            if (rawFlags & (1 << 2)) flags |= 1;
            if (rawFlags & (1 << 3)) flags |= 2;
            if (rawFlags & (1 << 5)) flags |= 4;
            if (rawFlags & (1 << 6)) flags |= 8;
            result.materialFlags[i] = flags;
        }
        for (int i = 0; i < numMats; i++) rS32(); // reflectance
        for (int i = 0; i < numMats; i++) rS32(); // bump
        for (int i = 0; i < numMats; i++) rS32(); // detail
        if (ver > 11) for (int i = 0; i < numMats; i++) rS32(); // detailScale
        if (ver > 20) for (int i = 0; i < numMats; i++) rS32(); // reflectionAmount
    }

    // Skins — read as meshes but don't add to result
    int32_t numSkins = capCount(rS32());
    for (int i = 0; i < numSkins; i++) {
        int32_t meshType = rS32();
        if (meshType == 4) continue; // NullMeshType
        // Same body as regular mesh: numFrames, numMatFrames only (parentMesh/bounds NOT in stream)
        rS32(); rS32(); // numFrames, numMatFrames
        // numVerts, verts, tverts, norms, prims, indices, merge, vertsPerFrame, flags
        int32_t nv = capCount(rS32()); skip((size_t)nv * 3 * 4); // verts
        nv = capCount(rS32()); skip((size_t)nv * 2 * 4); // tverts
        nv = capCount(rS32()); skip((size_t)nv * 3 * 4); // norms
        nv = capCount(rS32()); // numPrims
        if (ver < 18) { skip((size_t)nv * 2 * 4); skip((size_t)nv * 4); } // S32 pairs + matIdx
        else { skip((size_t)nv * 2 * 2); skip((size_t)nv * 4); } // S16 pairs + matIdx
        nv = capCount(rS32()); // numIndices
        if (ver < 18) skip((size_t)nv * 4); else skip((size_t)nv * 2);
        // mergeIndices: oldAlloc only, NOT read from stream
        rS32(); rS32(); // vertsPerFrame, flags
        // Skin extension data
        if (meshType == 1) {
            int32_t sz;
            sz = rS32(); skip(capCount(sz) * 3 * 4); // initialVerts
            sz = rS32(); skip(capCount(sz) * 3 * 4); // initialNorms
            sz = rS32(); skip(capCount(sz) * 16 * 4); // initTransforms
            sz = rS32(); skip(capCount(sz) * 4); // vertexIndex
            sz = rS32(); skip(capCount(sz) * 4); // boneIndex
            sz = rS32(); skip(capCount(sz) * 4); // nodeIndex
            sz = rS32(); skip(capCount(sz) * 4); // weights
        }
        if (meshType == 3) {
            int32_t sz;
            sz = rS32(); skip(capCount(sz) * 8 * 4);
            sz = rS32(); skip(capCount(sz) * 4);
            sz = rS32(); skip(capCount(sz) * 4);
            sz = rS32(); skip(capCount(sz) * 4);
            sz = rS32(); skip(capCount(sz) * 4);
            rU8(); // alwaysWriteZ
        }
        if (meshType == 2) {
            int32_t sz;
            sz = rS32(); skip(capCount(sz) * 4);
            if (ver >= 17) { sz = rS32(); skip(capCount(sz) * 4); sz = rS32(); skip(capCount(sz) * 4); }
            rS32(); // materialIndex
        }
    }

    // Detail skin counts (only if numSkins > 0)
    if (numSkins > 0) {
        rS32(); // sz (detailFirstSkin count)
        skip(numDetails * 4); // detailFirstSkin array
    }

    for (auto& [nameIndex, anim] : oldAnimations) {
        anim.name = nameIndex >= 0 && nameIndex < (int)names.size()
            ? names[nameIndex] : "seq" + std::to_string(result.animations.size());
        result.animations.push_back(std::move(anim));
    }
    for (const auto& object : objs) {
        result.objectStartMesh.push_back(object.sm);
        result.objectNumMeshes.push_back(object.nm);
    }

    // Build nodes
    result.nodes.resize(numNodes);
    for (int i = 0; i < numNodes; i++) {
        result.nodes[i].parentIndex = nodes[i].pi;
        if (nodes[i].ni >= 0 && nodes[i].ni < (int)names.size())
            result.nodes[i].name = names[nodes[i].ni];
        else
            result.nodes[i].name = "node" + std::to_string(i);
    }

    // Build detail levels with meshIndices (same as v19+ path): a detail's
    // meshes come from its subshape's objects, which run to the next
    // subshape's first object.
    auto inSubShape = [&](int32_t subShape, int32_t object) {
        if (subShape < 0) return true; // a billboard draws its source detail
        if (subShape >= numSubShapes) return false;
        const int32_t end = subShape + 1 < numSubShapes ? subFirstObj[subShape + 1] : numObjects;
        return object >= subFirstObj[subShape] && object < end;
    };
    for (int i = 0; i < numDetails; i++) {
        if (details[i].sz < 0.0f) {
            DTSLoadResult::UtilityDetail utility;
            if (details[i].nameIdx >= 0 && details[i].nameIdx < (int)names.size())
                utility.name = names[details[i].nameIdx];
            const int32_t od = details[i].objDetail;
            for (int j = 0; j < numObjects; j++)
                if (inSubShape(details[i].sub, j) && od >= 0 && od < objs[j].nm && objs[j].sm + od >= 0 &&
                    objs[j].sm + od < (int)result.meshes.size() &&
                    !result.meshes[objs[j].sm + od].vertices.empty())
                    utility.meshIndices.push_back(objs[j].sm + od);
            result.utilityDetails.push_back(std::move(utility));
        }
        DTSShape::DetailLevel dl;
        dl.size = details[i].sz;
        dl.meshIndex = details[i].objDetail;
                if (dl.size >= 0.0f) {
            int32_t od = details[i].objDetail;
            for (int j = 0; j < numObjects; j++) {
                if (!inSubShape(details[i].sub, j)) continue;
                int32_t sm = objs[j].sm;
                int32_t nm = objs[j].nm;
                if (od >= 0 && od < nm && sm + od >= 0 && sm + od < (int)result.meshes.size()) {
                    if (!result.meshes[sm + od].vertices.empty())
                        dl.meshIndices.push_back(sm + od);
                }
            }
        }
        result.details.push_back(dl);
    }

    // Build default transforms
    if (defRot.empty()) defRot.push_back({0, 0, 0, 1});
    if (defTrans.empty()) defTrans.push_back({0, 0, 0});
    int nNodes = std::max(numNodes, 1);
    result.defaultTransforms.resize(nNodes);
    result.defaultLocalTransforms.resize(nNodes);
    for (int i = 0; i < nNodes; i++) {
        int si = std::min(i, (int)defRot.size() - 1);
        float qlen = defRot[si].x*defRot[si].x + defRot[si].y*defRot[si].y + 
                     defRot[si].z*defRot[si].z + defRot[si].w*defRot[si].w;
        if (qlen < 0.01f || qlen > 100.0f || std::isnan(qlen)) {
            defRot[si] = {0, 0, 0, 1};
            defTrans[si] = {0, 0, 0};
        }
        MatrixF rot = defRot[si].toMatrix();
        MatrixF t; t.identity(); t.setTranslation(defTrans[si]);
        MatrixF local = t * rot;
        result.defaultLocalTransforms[i] = local;
        int p = (i < numNodes) ? nodes[i].pi : -1;
        if (p >= 0 && p < i) result.defaultTransforms[i] = result.defaultTransforms[p] * local;
        else result.defaultTransforms[i] = local;
    }

    result.loaded = !result.meshes.empty();
    result.meshTVerts.resize(result.meshes.size());

    // ─── Resolve textures (shared with v19+ path) ────────────────────
    for (auto& n : result.materialNames)
        for (auto& c : n) if (c == '\\') c = '/';

    // Save per-DTS-material flags
    std::vector<uint32_t> dtsMatFlags = result.materialFlags;
    result.materialFlags.clear();

    struct MatSlot { int texIdx = -1; };
    std::vector<MatSlot> matSlots(result.materialNames.size());
    auto& fs = Engine::instance().fs();
    static const char* texExts[] = {".bm8", ".png", ".jpg", ".jpeg", ".gif", ".bmp", ".tga", ".dds"};
    static const char* skipExts[] = {".dds", ".png", ".jpg", ".bmp", ".tga", ".ifl", ".iflod", ".dml", ".mis"};
    auto hasExt = [](const std::string& s, const char* ext) {
        size_t el = strlen(ext);
        return s.size() >= el && s.compare(s.size() - el, el, ext) == 0;
    };

    try {
    for (size_t i = 0; i < result.materialNames.size(); i++) {
        if (result.materialNames[i].empty()) continue;
        std::string lower = result.materialNames[i];
        for (auto& c : lower) c = (char)std::tolower((unsigned char)c);
        std::string base = lower;
        for (auto* se : skipExts) if (hasExt(base, se)) { base = base.substr(0, base.size() - strlen(se)); break; }
        std::string stripped = base;
        if (stripped.size() > 2 && stripped.back() == 'c') stripped.pop_back();
        std::vector<std::string> cands = {"textures/"+lower, "textures/"+base, "textures/"+stripped, lower, base, stripped};

        bool loaded = false;

        // IFL (Image File List) support: parse the .ifl file and load the first frame
        if (!loaded && lower.size() > 4 && lower.substr(lower.size() - 4) == ".ifl") {
            for (auto* prefix : {"textures/", ""}) {
                if (loaded) break;
                auto iflData = fs.read((prefix + lower).c_str());
                if (iflData.empty()) continue;
                std::string iflContent(iflData.begin(), iflData.end());
                const auto iflFrames = parseTextureFrameSources(iflContent);
                std::string texName = iflFrames.empty() ? std::string() : iflFrames.front().name;
                if (texName.empty()) continue;
                std::string texLower = texName;
                for (auto& c : texLower) c = (char)std::tolower((unsigned char)c);
                size_t iflSlash = lower.rfind('/');
                std::string relativeTexture = iflSlash == std::string::npos
                    ? texLower : lower.substr(0, iflSlash + 1) + texLower;
                std::vector<std::string> texCands = {
                    prefix + relativeTexture, "textures/" + relativeTexture,
                    prefix + texLower, "textures/" + texLower
                };
                for (auto& tc : texCands) {
                    if (loaded) break;
                    auto exactTextureData = fs.read(tc.c_str());
                    if (getenv("TORCH_DTS_TEXDIAG") && lower.ends_with("plasmaturret"))
                        Console::instance().printf(LogLevel::Info,
                            "DTS TEXDIAG: IFL candidate '%s' bytes=%zu",
                            tc.c_str(), exactTextureData.size());
                    if (!exactTextureData.empty()) {
                        Texture t;
                        t.load(exactTextureData.data(), exactTextureData.size());
                        if (t.loaded) {
                            matSlots[i].texIdx = (int)result.textures.size();
                            uint32_t flags = (i < dtsMatFlags.size()) ? dtsMatFlags[i] : 0;
                            result.materialFlags.push_back(flags);
                            result.textures.push_back(std::move(t));
                            loaded = true;
                            break;
                        }
                    }
                    for (auto* e : texExts) {
                        auto d = fs.read((tc + e).c_str());
                        if (!d.empty()) {
                            Texture t;
                            if (strcmp(e, ".bm8") == 0) t.loadBM8(d.data(), d.size());
                            else t.load(d.data(), d.size());
                            if (t.loaded) {
                                matSlots[i].texIdx = (int)result.textures.size();
                                uint32_t flags = (i < dtsMatFlags.size()) ? dtsMatFlags[i] : 0;
                                result.materialFlags.push_back(flags);
                                result.textures.push_back(std::move(t));
                                loaded = true;
                                break;
                            }
                        }
                    }
                }
            }
        }

        // Try IFL files for materials without .ifl extension
        for (auto& c : cands) {
            if (loaded) break;
            auto iflData = fs.read((c + ".ifl").c_str());
            if (!iflData.empty()) {
                std::string iflContent(iflData.begin(), iflData.end());
                const auto iflFrames = parseTextureFrameSources(iflContent);
                std::string texName = iflFrames.empty() ? std::string() : iflFrames.front().name;
                if (!texName.empty()) {
                    std::string texLower = texName;
                    for (auto& ch : texLower) ch = (char)std::tolower((unsigned char)ch);
                    size_t iflSlash = c.rfind('/');
                    std::string relativeTexture = iflSlash == std::string::npos
                        ? texLower : c.substr(0, iflSlash + 1) + texLower;
                    std::vector<std::string> texCands = {
                        "textures/" + relativeTexture, relativeTexture,
                        "textures/" + texLower, texLower
                    };
                    for (auto& tc : texCands) {
                        if (loaded) break;
                        auto exactTextureData = fs.read(tc.c_str());
                        if (!exactTextureData.empty()) {
                            Texture t;
                            t.load(exactTextureData.data(), exactTextureData.size());
                            if (t.loaded) {
                                matSlots[i].texIdx = (int)result.textures.size();
                                uint32_t flags = (i < dtsMatFlags.size()) ? dtsMatFlags[i] : 0;
                                result.materialFlags.push_back(flags);
                                result.textures.push_back(std::move(t));
                                loaded = true;
                                break;
                            }
                        }
                        for (auto* e : texExts) {
                            auto d = fs.read((tc + e).c_str());
                            if (!d.empty()) {
                                Texture t;
                                if (strcmp(e, ".bm8") == 0) t.loadBM8(d.data(), d.size());
                                else t.load(d.data(), d.size());
                                if (t.loaded) {
                                    matSlots[i].texIdx = (int)result.textures.size();
                                    uint32_t flags = (i < dtsMatFlags.size()) ? dtsMatFlags[i] : 0;
                                    result.materialFlags.push_back(flags);
                                    result.textures.push_back(std::move(t));
                                    loaded = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }

        // Regular texture files
        if (!loaded) for (auto& c : cands) {
            if (loaded) break;
            for (auto* e : texExts) {
                auto d = fs.read((c + e).c_str());
                if (!d.empty()) {
                    Texture t;
                    if (strcmp(e, ".bm8") == 0) t.loadBM8(d.data(), d.size());
                    else t.load(d.data(), d.size());
                    if (t.loaded) {
                        matSlots[i].texIdx = (int)result.textures.size();
                        uint32_t flags = (i < dtsMatFlags.size()) ? dtsMatFlags[i] : 0;
                        result.materialFlags.push_back(flags);
                        result.textures.push_back(std::move(t));
                        loaded = true;
                        break;
                    }
                }
            }
        }
    }
    } catch (const std::bad_alloc&) {}

    result.materialLightmapIndex.assign(result.materialNames.size(), -1);
    giveEveryMaterialASlot(result, matSlots, dtsMatFlags);

    for (auto& mesh : result.meshes) {
        int mi = mesh.materialIdx;
        if (mi >= 0 && mi < (int)matSlots.size()) mesh.materialIndex = matSlots[mi].texIdx;
    }

    return result;
    } catch (...) { return result; }
}


DTSLoadResult loadDTS(const uint8_t* data, size_t size, const char* name) {
    DTSLoadResult result;
    if (!data || size < 16) return result;
    uint16_t ver = *(const uint16_t*)(data);

    // v15-v18: old sequential format
    if (ver >= 15 && ver <= 18) {
        return loadDTSOld(data, size, name);
    }

    int32_t szAll = *(const int32_t*)(data+4);
    int32_t s16   = *(const int32_t*)(data+8);
    int32_t s8    = *(const int32_t*)(data+12);
    if (ver < 19 || ver > 30 || szAll <= 0 || s16 <= 0 || s8 <= 0 || s8 > szAll || s16 > s8)
        return result;
    Console::instance().printf(LogLevel::Debug, "DTS: '%s' v%u (%zu bytes)", name, ver, size);
    size_t sz32b = (size_t)s16 * 4, sz16b = (size_t)(s8 - s16) * 4, sz8b = (size_t)(szAll - s8) * 4;
    if (16 + sz32b + sz16b + sz8b > size) return result;
    DTSBuf buf;
    buf.buf32 = (const uint32_t*)(data + 16);
    buf.buf16 = (const uint16_t*)(data + 16 + sz32b);
    buf.buf8  = (const uint8_t*)(data + 16 + sz32b + sz16b);
    buf.size32 = sz32b / 4; buf.size16 = sz16b / 2; buf.size8 = sz8b;

    int32_t numNodes = capCount(buf.readS32()), numObjects = capCount(buf.readS32()), numDecals = capCount(buf.readS32());
    int32_t numSubShapes = capCount(buf.readS32()), numIFLs = capCount(buf.readS32());
    int32_t numNodeRot, numNodeTrans, numNodeUScale, numNodeAScale, numNodeArbScale;
    if (ver < 22) {
        int32_t combined = capCount(buf.readS32()) - numNodes;
        if (combined < 0) combined = 0;
        numNodeRot = numNodeTrans = combined;
        numNodeUScale = numNodeAScale = numNodeArbScale = 0;
    } else {
        numNodeRot = capCount(buf.readS32()); numNodeTrans = capCount(buf.readS32());
        numNodeUScale = capCount(buf.readS32()); numNodeAScale = capCount(buf.readS32()); numNodeArbScale = capCount(buf.readS32());
    }
    int32_t numGroundFrames = 0;
    if (ver > 23) numGroundFrames = capCount(buf.readS32());
    int32_t numObjStates = capCount(buf.readS32()), numDecalStates = capCount(buf.readS32()), numTriggers = capCount(buf.readS32());
    int32_t numDetails = capCount(buf.readS32()), numMeshes = capCount(buf.readS32());
    if (numMeshes > 10000) numMeshes = 10000;
    int32_t numSkins = (ver < 23) ? capCount(buf.readS32()) : 0; (void)numSkins;
    int32_t numNames = capCount(buf.readS32());
    // smallestVisibleSize, smallestVisibleDL: derived from the details
    // again when the shape loads (DTSShape::load).
    buf.readS32(); buf.readS32();
    Console::instance().printf(LogLevel::Debug, "DTS: nodes=%d objects=%d meshes=%d details=%d",
        numNodes, numObjects, numMeshes, numDetails);
    buf.checkGuard(); // 0
    // radius, tubeRadius, center, bounds
    result.radius = buf.readF32();
    buf.readF32();
    result.center = buf.readPoint3F();
    result.boundsMin = buf.readPoint3F();
    result.boundsMax = buf.readPoint3F();
    result.hasBounds = result.boundsMax.x >= result.boundsMin.x &&
                       result.boundsMax.y >= result.boundsMin.y &&
                       result.boundsMax.z >= result.boundsMin.z;
    buf.checkGuard(); // 1
    struct DNode { int32_t ni,pi,fo,fc,ns; };
    std::vector<DNode> dtsNodes(numNodes);
    for (int i = 0; i < numNodes; i++) {
        dtsNodes[i].ni = capCount(buf.readS32());
        dtsNodes[i].pi = buf.readS32(); // parentIndex: -1 for root nodes, don't capCount
        dtsNodes[i].fo = capCount(buf.readS32());
        dtsNodes[i].fc = capCount(buf.readS32());
        dtsNodes[i].ns = capCount(buf.readS32());
    }
    buf.checkGuard(); // 2
    struct DObj { int32_t ni,nm,sm,no,ns,fd; };
    std::vector<DObj> dtsObjects(numObjects);
    for (int i = 0; i < numObjects; i++) { dtsObjects[i] = {capCount(buf.readS32()),capCount(buf.readS32()),capCount(buf.readS32()),capCount(buf.readS32()),capCount(buf.readS32()),capCount(buf.readS32())}; }
    buf.checkGuard(); // 3
    for (int i = 0; i < numDecals; i++) for (int j = 0; j < 5; j++) capCount(buf.readS32());
    buf.checkGuard(); // 4
    // IflMaterial: nameIndex, materialSlot, then runtime-only fields.
    std::vector<std::pair<int32_t, int32_t>> iflNameSlots(numIFLs);
    for (int i = 0; i < numIFLs; i++) {
        iflNameSlots[i] = {capCount(buf.readS32()), capCount(buf.readS32())};
        for (int j = 0; j < 3; j++) capCount(buf.readS32());
    }
    buf.checkGuard(); // 5
    result.subShapeFirstNode.clear();
    std::vector<int32_t> subShapeFirstObject(numSubShapes), subShapeNumObjects(numSubShapes);
    for (int i = 0; i < numSubShapes; i++) result.subShapeFirstNode.push_back(capCount(buf.readS32()));
    for (int i = 0; i < numSubShapes; i++) subShapeFirstObject[i] = capCount(buf.readS32());
    for (int i = 0; i < numSubShapes; i++) capCount(buf.readS32());
    buf.checkGuard(); // 6
    for (int i = 0; i < numSubShapes; i++) capCount(buf.readS32());
    for (int i = 0; i < numSubShapes; i++) subShapeNumObjects[i] = capCount(buf.readS32());
    for (int i = 0; i < numSubShapes; i++) capCount(buf.readS32());
    // TSShapeInstance draws and collides a detail with its subshape's
    // objects only.
    auto inSubShape = [&](int32_t subShape, int32_t object) {
        return subShape >= 0 && subShape < numSubShapes && object >= subShapeFirstObject[subShape] &&
               object < subShapeFirstObject[subShape] + subShapeNumObjects[subShape];
    };
    buf.checkGuard(); // 7
    std::vector<QuatF> defRot(numNodes);
    std::vector<Point3F> defTrans(numNodes);
    for (int i = 0; i < numNodes; i++) defRot[i] = buf.readQuat16();
    buf.align8(); // T2 tsShape.cc:708 - align 8-bit buffer after buf16 defaultRotations
    for (int i = 0; i < numNodes; i++) defTrans[i] = buf.readPoint3F();
    std::vector<QuatF> nodeRotations(numNodeRot);
    std::vector<Point3F> nodeTranslations(numNodeTrans);
    std::vector<float> nodeUScales(numNodeUScale);
    std::vector<Point3F> nodeAScales(numNodeAScale);       // scale factors (3 F32 each)
    std::vector<QuatF> nodeAScaleRots(numNodeArbScale);    // scale rotations (Quat16 each)
    for (int i = 0; i < numNodeRot; i++) nodeRotations[i] = buf.readQuat16();
    for (int i = 0; i < numNodeTrans; i++) nodeTranslations[i] = buf.readPoint3F();
    buf.align8(); // matches T2 alloc.align32() before guard (pads 8-bit buffer to 4-byte boundary)
    buf.checkGuard(); // 8 (after defRot, defTrans, nodeTrans, nodeRot per T2 tsShape.cc:726)
    for (int i = 0; i < numNodeUScale; i++) nodeUScales[i] = buf.readF32();
    for (int i = 0; i < numNodeAScale; i++) { Point3F s; s.x = buf.readF32(); s.y = buf.readF32(); s.z = buf.readF32(); nodeAScales[i] = s; }
    for (int i = 0; i < numNodeArbScale; i++) nodeAScaleRots[i] = buf.readQuat16();
    // v>=22: guard 9. NO align8() here — no 8-bit data was read between guard 8
    // and guard 9 (only buf32 and buf16 data). Aligning pos8 would skip guard
    // values 9/10/11 that live in the 8-bit stream, corrupting all subsequent
    // 8-bit reads (encoded normals, etc.).
    if (ver >= 22) buf.checkGuard(); // 9
    // v > 23: ground transforms stored separately (restores what v22/v23 accidentally dropped)
    std::vector<Point3F> groundTranslations;
    std::vector<QuatF> groundRotations;
    if (ver > 23) {
        for (int i = 0; i < numGroundFrames; i++) groundTranslations.push_back(buf.readPoint3F());
        for (int i = 0; i < numGroundFrames; i++) groundRotations.push_back(buf.readQuat16());
        buf.alignS16();
        buf.checkGuard();
    }
    // v < 22: ground transforms adjustment (no-op for our parser)
    // Object states (vis, frameIndex, matFrameIndex per object per frame)
    std::vector<DTSObjectState> objStates(numObjStates);
    for (int i = 0; i < numObjStates; i++) {
        objStates[i].vis = buf.readF32();
        objStates[i].frameIndex = capCount(buf.readS32());
        objStates[i].matFrameIndex = capCount(buf.readS32());
    }
    // The first numObjects states are each object's default state.
    for (int i = 0; i < numObjects && i < numObjStates; ++i)
        result.objectDefaults.push_back({objStates[i].vis, objStates[i].frameIndex, objStates[i].matFrameIndex});
    buf.checkGuard(); // 10
    for (int i = 0; i < numDecalStates; i++) capCount(buf.readS32());
    buf.checkGuard(); // 11
    std::vector<DTSShape::Animation::Trigger> shapeTriggers((size_t)std::max(0, numTriggers));
    for (int i = 0; i < numTriggers; i++) {
        shapeTriggers[i].state = buf.readU32();
        shapeTriggers[i].position = buf.readF32();
    }
    buf.checkGuard(); // 12

    // ─── Detail levels ─────────────────────────────────────────────
    // T2 Detail: nameIndex(S32), subShapeNum(S32), objectDetailNum(S32),
    //            size(F32), averageError(F32), maxError(F32), polyCount(S32)
    // "If size < 0 then the detail level will never be selected by the
    //  standard detail selection process... utility details (collision, etc.)"
    struct DtsDetail { int32_t nameIdx, subShape, objDetail; float size; };
    std::vector<DtsDetail> dtsDetails(numDetails);
    for (int i = 0; i < numDetails; i++) {
        dtsDetails[i].nameIdx = capCount(buf.readS32());
        // A billboard detail has subShapeNum -1 and packs its parameters
        // into objectDetailNum.
        dtsDetails[i].subShape = buf.readS32();
        dtsDetails[i].objDetail = buf.readS32();
        dtsDetails[i].size = buf.readF32();
        buf.readF32(); buf.readF32(); // averageError, maxError
        capCount(buf.readS32()); // polyCount
    }
    buf.checkGuard(); // 13

    // ─── Meshes ──────────────────────────────────────────────────────
    std::vector<std::vector<Point3F>> meshVerts(numMeshes);
    std::vector<std::vector<Point2F>> meshTVerts(numMeshes);
    std::vector<std::vector<Point3F>> meshNorms(numMeshes);

    for (int m = 0; m < numMeshes; m++) {
        // If we've gone past the real meshes (buffer exhausted), stop
        if (buf.pos32 >= buf.size32 && m > 100) break;
        uint32_t meshTypeRaw = buf.readU32();
        uint32_t meshType = meshTypeRaw & 0x7; // TypeMask = Standard|Skin|Decal|Sorted|Null = 7
        if (meshType == DTSMesh_Null) {
            // Null meshes have no data but we must preserve index mapping:
            // detail level meshIndices reference original DTS mesh indices, so
            // result.meshes must have an entry at every index (even empty ones).
            result.meshes.push_back(MeshData());
            result.skins.push_back(SkinInfo());
            continue;
        }
        if (meshType == DTSMesh_Decal) {
            // T2 TSDecalMesh::assemble for v>=19:
            // guard (v<20 only), primitives (sz*2 S16 + sz S32), indices (sz S16),
            // startPrimitive (sz S32), texgenS (sz*4 S32), texgenT (sz*4 S32), materialIndex (S32), guard
            if (ver < 20) { buf.checkGuard(); for (int i = 0; i < 15; i++) buf.readS32(); } // old empty mesh
            int32_t sz = capCount(buf.readS32());
            if (sz > 10000 || sz < 0) sz = 0;
            for (int i = 0; i < sz; i++) { buf.readS16(); buf.readS16(); buf.readS32(); }
            sz = capCount(buf.readS32());
            if (sz > 100000 || sz < 0) sz = 0;
            for (int i = 0; i < sz; i++) buf.readU16();
            if (ver < 20) { for (int i = 0; i < 3; i++) buf.readS32(); buf.checkGuard(); } // old empty mesh end
            sz = capCount(buf.readS32()); // startPrimitive
            for (int i = 0; i < sz; i++) buf.readS32();
            if (ver >= 19) {
                for (int i = 0; i < sz * 4; i++) buf.readS32(); // texgenS
                for (int i = 0; i < sz * 4; i++) buf.readS32(); // texgenT
            }
            buf.readS32(); // materialIndex
            buf.checkGuard();
            // Decal meshes have no renderable geometry but we must preserve
            // index mapping for detail level meshIndices.
            result.meshes.push_back(MeshData());
            result.skins.push_back(SkinInfo());
            continue;
        }

        buf.checkGuard(); // START
        // Safety: break if guard exceeds max possible (14 pre-mesh + 2 per mesh + margin)
        if (buf.guard > 14 + 2 * numMeshes + 100) break;
        int32_t numFrames = capCount(buf.readS32());
        if (numFrames > 100 || numFrames < 1) numFrames = 1;
        int32_t numMatFrames = capCount(buf.readS32());
        if (numMatFrames > 100 || numMatFrames < 1) numMatFrames = 1;
        int32_t parentMesh = buf.readS32(); // -1 means no parent (don't capCount)
        bool shareData = (parentMesh >= 0);
        buf.readPoint3F(); buf.readPoint3F(); buf.readPoint3F(); buf.readF32(); // bounds, center, radius
        int32_t numVerts = capCount(buf.readS32());
        if (numVerts > 10000 || numVerts < 0) { numVerts = 0; }
        // TSMesh::assemble: verts, tverts and normals hold every frame
        // (numFrames x vertsPerFrame, and numMatFrames x vertsPerFrame).
        if (!shareData) {
            meshVerts[m].resize(numVerts);
            for (int i = 0; i < numVerts; i++) meshVerts[m][i] = buf.readPoint3F();
        } else if (parentMesh >= 0 && parentMesh < m) {
            int cc = std::min(numVerts, (int)meshVerts[parentMesh].size());
            meshVerts[m].assign(meshVerts[parentMesh].begin(), meshVerts[parentMesh].begin() + cc);
        }
        int32_t numTVerts = capCount(buf.readS32());
        if (numTVerts > 10000 || numTVerts < 0) { numTVerts = 0; }
        if (!shareData) {
            meshTVerts[m].resize(numTVerts);
            for (int t = 0; t < numTVerts; t++) { meshTVerts[m][t].x = buf.readF32(); meshTVerts[m][t].y = buf.readF32(); }
        } else if (parentMesh >= 0 && parentMesh < m) {
            int cc = std::min(numTVerts, (int)meshTVerts[parentMesh].size());
            meshTVerts[m].assign(meshTVerts[parentMesh].begin(), meshTVerts[parentMesh].begin() + cc);
        }
        // Normals: T2 reads differently based on version
        // v>21: 3*numVerts S32s from buf32 (skip normals) + numVerts S8s from buf8 (encoded)
        // v<=21: 3*numVerts S32s from buf32 only (no encoded normals in buffer)
        if (!shareData && numVerts > 0) {
            meshNorms[m].resize(numVerts);
            for (int i = 0; i < numVerts; i++) meshNorms[m][i] = buf.readPoint3F();
            if (ver > 21) {
                for (int i = 0; i < numVerts; i++) buf.readU8(); // encoded normals (v>21 only)
            }
        } else if (shareData && parentMesh >= 0 && parentMesh < m) {
            int cc = std::min(numVerts, (int)meshNorms[parentMesh].size());
            meshNorms[m].assign(meshNorms[parentMesh].begin(), meshNorms[parentMesh].begin() + cc);
        }
        int32_t numPrimitives = capCount(buf.readS32());
        if (numPrimitives > 10000 || numPrimitives < 0) { numPrimitives = 0; }
        struct Prim { int32_t start, numElements, matIndex; };
        std::vector<Prim> prims(numPrimitives);
        for (int i = 0; i < numPrimitives; i++) { prims[i].start = buf.readS16(); prims[i].numElements = buf.readS16(); }
        for (int i = 0; i < numPrimitives; i++) { prims[i].matIndex = buf.readS32(); }
        int32_t numIndices = capCount(buf.readS32());
        if (numIndices > 100000 || numIndices < 0) { numIndices = 0; }
        std::vector<uint32_t> indices(numIndices);
        for (int i = 0; i < numIndices; i++) indices[i] = buf.readU16();
        int32_t numMerge = capCount(buf.readS32());
        if (numMerge > 10000 || numMerge < 0) { numMerge = 0; }
        for (int i = 0; i < numMerge; i++) buf.readS16();
        int32_t vertsPerFrame = capCount(buf.readS32());
        if (vertsPerFrame <= 0 || vertsPerFrame > numVerts) vertsPerFrame = numVerts;
        uint32_t flags = buf.readU32(); (void)flags;
        buf.checkGuard(); // END
        if (buf.corrupted) break;

        Console::instance().printf(LogLevel::Debug,
            "DTS: mesh[%d] type=%d frames=%d matFrames=%d parent=%d verts=%d tverts=%d prims=%d indices=%d p32=%zu p16=%zu p8=%zu",
            m, meshType, numFrames, numMatFrames, parentMesh, numVerts, numTVerts, numPrimitives, numIndices,
            buf.pos32, buf.pos16, buf.pos8);

        // TSSortedMesh extension (after base TSMesh end guard)
        if (meshType == 3) {
            int32_t numClusters = capCount(buf.readS32());
            if (numClusters > 10000 || numClusters < 0) numClusters = 0;
            for (int i = 0; i < numClusters * 8; i++) buf.readS32(); // clusters
            int32_t sz = capCount(buf.readS32());
            for (int i = 0; i < sz; i++) buf.readS32(); // startCluster
            sz = capCount(buf.readS32());
            for (int i = 0; i < sz; i++) buf.readS32(); // firstVerts
            sz = capCount(buf.readS32());
            for (int i = 0; i < sz; i++) buf.readS32(); // numVerts
            sz = capCount(buf.readS32());
            for (int i = 0; i < sz; i++) buf.readS32(); // firstTVerts
            buf.readS32(); // alwaysWriteDepth
            buf.checkGuard(); // sorted end guard
        }

        // Build MeshData
        MeshData md;
        for (int vi = 0; vi < vertsPerFrame; vi++) {
            Vertex v;
            v.pos = (vi < (int)meshVerts[m].size()) ? meshVerts[m][vi] : Point3F{0,0,0};
            v.normal = (vi < (int)meshNorms[m].size()) ? meshNorms[m][vi] : Point3F{0,1,0};
            v.uv = (vi < (int)meshTVerts[m].size()) ? meshTVerts[m][vi] : Point2F{0,0};
            v.color = {1,1,1,1};
            md.vertices.push_back(v);
        }
        md.numFrames = vertsPerFrame > 0 ? std::max(1, std::min(numFrames, numVerts / vertsPerFrame)) : 1;
        if (md.numFrames > 1) {
            md.frameVertices = meshVerts[m];
            md.frameNormals = meshNorms[m];
        }
        for (auto& p : prims) {
            if (p.numElements < 3 || p.numElements > 10000) continue;
            if (p.start < 0 || p.start >= (int)indices.size()) continue;
            int32_t type = p.matIndex & (3 << 30); // bits 30-31
            if (type == (2 << 30)) {
                // Triangle fan: center vertex is first, fan out
                for (int i = 1; i + 1 < p.numElements; i++) {
                    if (p.start + i + 1 < (int)indices.size()) {
                        md.indices.push_back(indices[p.start]);
                        md.indices.push_back(indices[p.start + i]);
                        md.indices.push_back(indices[p.start + i + 1]);
                    }
                }
            } else if (type == (1 << 30)) {
                // Triangle strip: alternating winding
                for (int i = 0; i + 2 < p.numElements; i++) {
                    if (p.start + i + 2 < (int)indices.size()) {
                        if (i & 1) {
                            md.indices.push_back(indices[p.start + i + 1]);
                            md.indices.push_back(indices[p.start + i]);
                            md.indices.push_back(indices[p.start + i + 2]);
                        } else {
                            md.indices.push_back(indices[p.start + i]);
                            md.indices.push_back(indices[p.start + i + 1]);
                            md.indices.push_back(indices[p.start + i + 2]);
                        }
                    }
                }
            } else {
                // Triangle list (default)
                for (int i = 0; i + 2 < p.numElements; i += 3) {
                    if (p.start + i + 2 < (int)indices.size()) {
                        md.indices.push_back(indices[p.start + i]);
                        md.indices.push_back(indices[p.start + i + 1]);
                        md.indices.push_back(indices[p.start + i + 2]);
                    }
                }
            }
            if (md.indices.size() > 1000000) break; // safety cap
        }
        // Extract material index from first primitive (MaterialMask = 0x0FFFFFFF)
        // T2 matIndex packs: bits 30-31=type, bit 29=Indexed, bit 28=NoMaterial, bits 0-27=material
        {
            int32_t matMask = 0x0FFFFFFF;
            int32_t bestMat = 0, bestCount = 0;
            std::unordered_map<int32_t, int32_t> matCounts;
            for (auto& p : prims) {
                if (p.matIndex & (1 << 28)) continue; // NoMaterial flag
                int32_t mi = p.matIndex & matMask;
                matCounts[mi]++;
            }
            for (auto& [m, c] : matCounts) {
                if (c > bestCount) { bestCount = c; bestMat = m; }
            }
            md.materialIdx = bestCount > 0 ? bestMat : 0;
        }
        md.nodeIndex = -1;
        md.numTVertsPerFrame = vertsPerFrame;
        md.tvertIndices.resize(md.vertices.size());
        for (size_t vi = 0; vi < md.tvertIndices.size(); ++vi)
            md.tvertIndices[vi] = (int32_t)vi;
        // Assign nodeIndex from owning object
        for (int oi = 0; oi < numObjects; oi++) {
            if (m >= dtsObjects[oi].sm && m < dtsObjects[oi].sm + dtsObjects[oi].nm) {
                md.nodeIndex = dtsObjects[oi].no; break;
            }
        }
        result.meshes.push_back(std::move(md));

        // Skin data
        SkinInfo skin;
        if (meshType == DTSMesh_Skin) {
            // Counts are ALWAYS in stream. Data is ONLY in stream when parentMesh < 0.
            // When parentMesh >= 0, data is shared from parent (not in stream at all).
            int32_t sz = capCount(buf.readS32()); // initialVerts count
            if (sz > 10000 || sz < 0) sz = 0;
            if (!shareData) {
                std::vector<Point3F> initV(sz), initN(sz);
                for (int i = 0; i < sz; i++) initV[i] = buf.readPoint3F();
                for (int i = 0; i < sz; i++) initN[i] = buf.readPoint3F();
                for (int i = 0; i < sz; i++) buf.readU8(); // encoded normals
                sz = capCount(buf.readS32()); // initTransforms count
                if (sz > 10000 || sz < 0) sz = 0;
                std::vector<MatrixF> initT(sz);
                for (int i = 0; i < sz; i++) {
                    float cols[4][4];
                    for (int r = 0; r < 4; r++)
                        for (int c = 0; c < 4; c++)
                            cols[c][r] = buf.readF32();
                    memcpy(initT[i].m, cols, sizeof(float)*16);
                }
                sz = capCount(buf.readS32()); // vertexIndex count
                if (sz > 100000 || sz < 0) sz = 0;
                std::vector<int32_t> vertIdx(sz), boneIdx(sz);
                std::vector<float> boneWt(sz);
                for (int i = 0; i < sz; i++) vertIdx[i] = capCount(buf.readS32());
                for (int i = 0; i < sz; i++) boneIdx[i] = capCount(buf.readS32());
                for (int i = 0; i < sz; i++) boneWt[i] = buf.readF32();
                sz = capCount(buf.readS32()); // nodeIndex count
                if (sz > 10000 || sz < 0) sz = 0;
                std::vector<int32_t> nodeIdx(sz);
                for (int i = 0; i < sz; i++) nodeIdx[i] = capCount(buf.readS32());
                buf.checkGuard(); // skin end
                skin.hasSkin = true;
                skin.initialPositions = std::move(initV);
                skin.initialNormals = std::move(initN);
                skin.initialTransforms = std::move(initT);
                skin.vertexIndices = std::move(vertIdx);
                skin.boneIndices = std::move(boneIdx);
                skin.boneWeights = std::move(boneWt);
                skin.nodeIndices = std::move(nodeIdx);
            } else {
                // Data is shared from parent — only counts are in stream, not data
                sz = capCount(buf.readS32()); // initTransforms count
                sz = capCount(buf.readS32()); // vertexIndex count
                sz = capCount(buf.readS32()); // nodeIndex count
                buf.checkGuard(); // skin end
                if (parentMesh >= 0 && parentMesh < (int)result.skins.size())
                    skin = result.skins[parentMesh];
            }
        }
        result.skins.push_back(std::move(skin));
    }
    // ─── Names (from 8-bit buffer) ───────────────────────────────────
    std::vector<std::string> names(numNames);
    for (int i = 0; i < numNames && buf.pos8 < buf.size8; i++) {
        const char* s = (const char*)(buf.buf8 + buf.pos8);
        size_t len = strnlen(s, buf.size8 - buf.pos8);
        names[i] = std::string(s, len);
        buf.pos8 += len + 1;
    }

    // ─── Post-buffer: sequences, materials ────────────────────────────
    size_t postOff = 16 + sz32b + sz16b + sz8b;
    bool postBad = postOff >= size;
    const uint8_t* post = data + (postBad ? size : postOff);
    size_t postRem = postBad ? 0 : (size - postOff);
    auto prS32 = [&]() -> int32_t { if (postRem < 4) { postRem = 0; return 0; } int32_t v; memcpy(&v, post, 4); post+=4; postRem-=4; return v; };
    auto prStr = [&]() -> std::string {
        if (postRem < 1) return "";
        uint8_t len = *post; post++; postRem--;
        if (len == 0) return "";
        if ((size_t)len > postRem) { postRem = 0; return ""; }
        std::string s((const char*)post, len); post += len; postRem -= len; return s;
    };
    DTSPlainReader seqReader(post, postRem);
    const DTSKeyPools pools{&nodeRotations, &nodeTranslations, &nodeUScales, &nodeAScales,
                            &groundTranslations, &groundRotations};

    int32_t numSeqs = capCount(prS32());
    for (int s = 0; s < numSeqs; s++) {
        // Sequence::read(s, readNameIndex=true)
        DTSSequenceHeader seq;
        readDTSSequenceHeader(seqReader, ver, true, seq);
        DTSShape::Animation anim;
        anim.name = (seq.nameIndex >= 0 && seq.nameIndex < (int)names.size())
            ? names[seq.nameIndex] : "seq" + std::to_string(s);
        buildDTSNodeAnimation(anim, seq, pools, [](int32_t node) { return node; });

        buildDTSObjectAnimation(anim, seq, objStates);
        for (int32_t t = 0; t < seq.numTriggers; ++t) {
            const int32_t index = seq.firstTrigger + t;
            if (index >= 0 && index < (int32_t)shapeTriggers.size()) anim.triggers.push_back(shapeTriggers[index]);
        }

        result.animations.push_back(anim);
    }

    // Materials
    if (postRem >= 1) {
        post++; postRem--; // stream type
        int32_t numMats = capCount(prS32());
        result.materialNames.resize(numMats);
        for (int i = 0; i < numMats; i++) result.materialNames[i] = prStr();
        // T2 reads flags, reflectance, bump, detail in SEPARATE loops (not interleaved)
        std::vector<uint32_t> rawFlagsVec(numMats);
        // Flags are a bit set (IflMaterial is bit 27), not a count.
        for (int i = 0; i < numMats; i++) rawFlagsVec[i] = (uint32_t)prS32(); // ALL flags
        for (int i = 0; i < numMats; i++) capCount(prS32()); // ALL reflectance
        for (int i = 0; i < numMats; i++) capCount(prS32()); // ALL bump
        for (int i = 0; i < numMats; i++) capCount(prS32()); // ALL detail
        if (ver > 11) for (int i = 0; i < numMats; i++) capCount(prS32()); // ALL detailScale
        std::vector<int32_t> rawReflectionAmounts(numMats, 0);
        if (ver > 20) for (int i = 0; i < numMats; i++) rawReflectionAmounts[i] = prS32(); // ALL reflectionAmount
        for (int i = 0; i < numMats; i++) {
            uint32_t rawFlags = rawFlagsVec[i];
            // Remap T2 bit layout to our internal flags:
            // T2: S_Wrap=1<<0, T_Wrap=1<<1, Translucent=1<<2, Additive=1<<3,
            //     SelfIlluminating=1<<5, NeverEnvMap=1<<6
            // Ours: Translucent=1, Additive=2, SelfIllum=4, NeverEnvMap=8, SWrap=16, TWrap=32
            uint32_t flags = 0;
            if (rawFlags & (1 << 0)) flags |= 16; // S_Wrap
            if (rawFlags & (1 << 1)) flags |= 32; // T_Wrap
            if (rawFlags & (1 << 2)) flags |= 1;  // Translucent
            if (rawFlags & (1 << 3)) flags |= 2;  // Additive
            if (rawFlags & (1 << 5)) flags |= 4;  // SelfIlluminating
            if (rawFlags & (1 << 6)) flags |= 8;  // NeverEnvMap
            result.materialFlags.push_back(flags);
            result.materialReflectionAmount.push_back(materialReflectionFactor(rawReflectionAmounts[i]));
        }
    }

    // ─── Resolve textures ────────────────────────────────────────────
    for (auto& n : result.materialNames)
        for (auto& c : n) if (c == '\\') c = '/';

    struct MatSlot { int texIdx = -1; };
    std::vector<MatSlot> matSlots(result.materialNames.size());
    auto& fs = Engine::instance().fs();
    static const char* texExts[] = {".bm8", ".png", ".jpg", ".jpeg", ".gif", ".bmp", ".tga", ".dds"};

    // materialFlags was populated from DTS material stream — save per-DTS-material
    std::vector<uint32_t> dtsMatFlags = result.materialFlags;
    std::vector<float> dtsMatReflection = result.materialReflectionAmount;
    result.materialFlags.clear();
    result.materialReflectionAmount.clear();

    try {
    for (size_t i = 0; i < result.materialNames.size(); i++) {
        if (result.materialNames[i].empty()) continue;
        std::string lower = result.materialNames[i];
        for (auto& c : lower) c = (char)std::tolower((unsigned char)c);
        std::string base = lower;
        for (auto* se : skipExts) if (hasExt(base, se)) { base = base.substr(0, base.size() - strlen(se)); break; }
        std::string stripped = base;
        if (stripped.size() > 2 && stripped.back() == 'c') stripped.pop_back();
        std::vector<std::string> cands = {"textures/"+lower, "textures/"+base, "textures/"+stripped, lower, base, stripped};

        bool loaded = false;

        // IFL (Image File List) support
        if (!loaded && lower.size() > 4 && lower.substr(lower.size() - 4) == ".ifl") {
            for (auto* prefix : {"textures/", ""}) {
                if (loaded) break;
                auto iflData = fs.read((prefix + lower).c_str());
                if (iflData.empty()) continue;
                std::string iflContent(iflData.begin(), iflData.end());
                const auto iflFrames = parseTextureFrameSources(iflContent);
                std::string texName = iflFrames.empty() ? std::string() : iflFrames.front().name;
                if (texName.empty()) continue;
                std::string texLower = texName;
                for (auto& c : texLower) c = (char)std::tolower((unsigned char)c);
                size_t iflSlash = lower.rfind('/');
                std::string relativeTexture = iflSlash == std::string::npos
                    ? texLower : lower.substr(0, iflSlash + 1) + texLower;
                std::vector<std::string> texCands = {
                    prefix + relativeTexture, "textures/" + relativeTexture,
                    prefix + texLower, "textures/" + texLower
                };
                for (auto& tc : texCands) {
                    if (loaded) break;
                    auto exactTextureData = fs.read(tc.c_str());
                    if (!exactTextureData.empty()) {
                        Texture t;
                        t.load(exactTextureData.data(), exactTextureData.size());
                        if (t.loaded) {
                            matSlots[i].texIdx = (int)result.textures.size();
                            uint32_t flags = (i < dtsMatFlags.size()) ? dtsMatFlags[i] : 0;
                            result.materialFlags.push_back(flags);
                            result.materialReflectionAmount.push_back(i < dtsMatReflection.size() ? dtsMatReflection[i] : 0.0f);
                            result.textures.push_back(std::move(t));
                            loaded = true;
                            break;
                        }
                    }
                    for (auto* e : texExts) {
                        auto d = fs.read((tc + e).c_str());
                        if (!d.empty()) {
                            Texture t;
                            if (strcmp(e, ".bm8") == 0) t.loadBM8(d.data(), d.size());
                            else t.load(d.data(), d.size());
                            if (t.loaded) {
                                matSlots[i].texIdx = (int)result.textures.size();
                                uint32_t flags = (i < dtsMatFlags.size()) ? dtsMatFlags[i] : 0;
                                result.materialFlags.push_back(flags);
                                result.materialReflectionAmount.push_back(i < dtsMatReflection.size() ? dtsMatReflection[i] : 0.0f);
                                result.textures.push_back(std::move(t));
                                loaded = true;
                                break;
                            }
                        }
                    }
                }
            }
        }

        // Try IFL files first for materials without .ifl extension
        for (auto& c : cands) {
            if (loaded) break;
            auto iflData = fs.read((c + ".ifl").c_str());
            if (!iflData.empty()) {
                std::string iflContent(iflData.begin(), iflData.end());
                const auto iflFrames = parseTextureFrameSources(iflContent);
                std::string texName = iflFrames.empty() ? std::string() : iflFrames.front().name;
                if (!texName.empty()) {
                    std::string texLower = texName;
                    for (auto& ch : texLower) ch = (char)std::tolower((unsigned char)ch);
                    size_t iflSlash = c.rfind('/');
                    std::string relativeTexture = iflSlash == std::string::npos
                        ? texLower : c.substr(0, iflSlash + 1) + texLower;
                    std::vector<std::string> texCands = {
                        "textures/" + relativeTexture, relativeTexture,
                        "textures/" + texLower, texLower
                    };
                    for (auto& tc : texCands) {
                        if (loaded) break;
                        auto exactTextureData = fs.read(tc.c_str());
                        if (!exactTextureData.empty()) {
                            Texture t;
                            t.load(exactTextureData.data(), exactTextureData.size());
                            if (t.loaded) {
                                matSlots[i].texIdx = (int)result.textures.size();
                                uint32_t flags = (i < dtsMatFlags.size()) ? dtsMatFlags[i] : 0;
                                result.materialFlags.push_back(flags);
                                result.materialReflectionAmount.push_back(i < dtsMatReflection.size() ? dtsMatReflection[i] : 0.0f);
                                result.textures.push_back(std::move(t));
                                loaded = true;
                                break;
                            }
                        }
                        for (auto* e : texExts) {
                            auto d = fs.read((tc + e).c_str());
                            if (!d.empty()) {
                                Texture t;
                                if (strcmp(e, ".bm8") == 0) t.loadBM8(d.data(), d.size());
                                else t.load(d.data(), d.size());
                                if (t.loaded) {
                                    matSlots[i].texIdx = (int)result.textures.size();
                                    uint32_t flags = (i < dtsMatFlags.size()) ? dtsMatFlags[i] : 0;
                                    result.materialFlags.push_back(flags);
                                    result.materialReflectionAmount.push_back(i < dtsMatReflection.size() ? dtsMatReflection[i] : 0.0f);
                                    result.textures.push_back(std::move(t));
                                    loaded = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
        if (!loaded && getenv("TORCH_DTS_TEXDIAG") && lower.ends_with("plasmaturret")) {
            Console::instance().printf(LogLevel::Info,
                "DTS TEXDIAG: IFL material '%s' did not resolve",
                result.materialNames[i].c_str());
        }
        // Then try regular texture files
        if (!loaded) for (auto& c : cands) {
            if (loaded) break;
            for (auto* e : texExts) {
                    auto d = fs.read((c + e).c_str());
                    if (!d.empty()) {
                        Texture t;
                        if (strcmp(e, ".bm8") == 0) t.loadBM8(d.data(), d.size());
                        else t.load(d.data(), d.size());
                        if (t.loaded) {
                            matSlots[i].texIdx = (int)result.textures.size();
                            uint32_t flags = (i < dtsMatFlags.size()) ? dtsMatFlags[i] : 0;
                            result.materialFlags.push_back(flags);
                            result.materialReflectionAmount.push_back(i < dtsMatReflection.size() ? dtsMatReflection[i] : 0.0f);
                            result.textures.push_back(std::move(t));
                            loaded = true;
                            break;
                        }
                    }
                }
            }
        }
    } catch (const std::bad_alloc&) {
        Console::instance().printf(LogLevel::Warn, "DTS: OOM loading textures for '%s' (%zu materials)", name, result.materialNames.size());
    }
    result.materialLightmapIndex.assign(result.materialNames.size(), -1);
    giveEveryMaterialASlot(result, matSlots, dtsMatFlags);

    for (auto& mesh : result.meshes) {
        int mi = mesh.materialIdx;
        if (mi >= 0 && mi < (int)matSlots.size()) mesh.materialIndex = matSlots[mi].texIdx;
    }
    if (getenv("TORCH_DTS_TEXDIAG")) {
        Console::instance().printf(LogLevel::Info,
            "DTS TEXDIAG '%s': %zu materials, %zu resolved textures",
            name, result.materialNames.size(), result.textures.size());
        for (size_t i = 0; i < result.materialNames.size(); ++i) {
            int textureIndex = i < matSlots.size() ? matSlots[i].texIdx : -1;
            Console::instance().printf(LogLevel::Info,
                "  material[%zu] '%s' -> texture[%d]",
                i, result.materialNames[i].c_str(), textureIndex);
        }
    }

    // IFL materials: the file name (a name-table entry) and the material
    // slot its frames replace.
    for (const auto& [nameIndex, slot] : iflNameSlots)
        if (nameIndex >= 0 && nameIndex < (int)names.size()) {
            std::string name = names[nameIndex];
            std::replace(name.begin(), name.end(), '\\', '/'); // readIflMaterials fixes slashes
            result.iflMaterials.push_back({name, slot});
        }

    // ─── Build nodes ─────────────────────────────────────────────────
    result.nodes.resize(numNodes);
    for (int i = 0; i < numNodes; i++) {
        result.nodes[i].parentIndex = dtsNodes[i].pi;
        if (dtsNodes[i].ni >= 0 && dtsNodes[i].ni < (int)names.size())
            result.nodes[i].name = names[dtsNodes[i].ni];
        else
            result.nodes[i].name = "node" + std::to_string(i);
    }

    // ─── Build detail levels ──────────────────────────────────────────
    // Debug: log detail level info
    {
        int posCount = 0, negCount = 0;
        for (auto& dl : dtsDetails) {
            if (dl.size >= 0.0f) posCount++; else negCount++;
        }
        Console::instance().printf(LogLevel::Debug,
            "DTS: %d detail levels (%d positive, %d negative), %d objects, %d meshes",
            numDetails, posCount, negCount, numObjects, numMeshes);
    }

    // Store detail levels (only non-utility ones for rendering)
    // Each detail level lists which meshes to render (one per object at objDetail offset)
    // Note: result.meshes[sm + od] maps to original DTS mesh index because
    // Null and Decal meshes push empty entries to preserve index mapping.
    for (auto& dl : dtsDetails) {
        std::string detailName;
        if (dl.nameIdx>=0&&dl.nameIdx<(int)names.size()) detailName=names[dl.nameIdx];
        const bool collisionDetail=DTSDetail::isCollisionDetailName(detailName);
        if (dl.size<0.0f||collisionDetail) {
            // ShapeBaseData finds Collision-N by name in detail order,
            // regardless of size; other negative utility details remain
            // raycast-only and are never drawn.
            DTSLoadResult::UtilityDetail utility;
            utility.name=detailName;
            for (int i = 0; i < numObjects; i++) {
                if (!inSubShape(dl.subShape, i)) continue;
                const int32_t od = dl.objDetail, sm = dtsObjects[i].sm, nm = dtsObjects[i].nm;
                if (od >= 0 && od < nm && sm + od >= 0 && sm + od < (int)result.meshes.size() &&
                    !result.meshes[sm + od].vertices.empty())
                    utility.meshIndices.push_back(sm + od);
            }
            if (collisionDetail) result.collisionDetails.push_back(utility);
            if (dl.size<0.0f) {
                result.utilityDetails.push_back(std::move(utility));
                continue;
            }
        }
        DTSShape::DetailLevel detail;
        detail.size = dl.size;
        detail.meshIndex = dl.objDetail;
        if (dl.subShape < 0) {
            // A billboard (TSLastDetail) is rendered from an image of detail
            // (objectDetailNum >> 19) & 15; without the imposter, draw that
            // detail's meshes.
            const int32_t source = (int32_t)(((uint32_t)dl.objDetail >> 19) & 15);
            if (source < (int32_t)result.details.size())
                detail.meshIndices = result.details[source].meshIndices;
            result.details.push_back(detail);
            continue;
        }
        for (int i = 0; i < numObjects; i++) {
            if (!inSubShape(dl.subShape, i)) continue;
            int32_t od = dl.objDetail;
            int32_t sm = dtsObjects[i].sm;
            int32_t nm = dtsObjects[i].nm;
            if (od >= 0 && od < nm && sm + od >= 0 && sm + od < numMeshes) {
                int32_t meshIdx = sm + od;
                // Skip empty meshes (Null/Decal) — they have no renderable geometry
                if (meshIdx >= 0 && meshIdx < (int)result.meshes.size() && !result.meshes[meshIdx].vertices.empty())
                    detail.meshIndices.push_back(meshIdx);
            }
        }
        result.details.push_back(detail);
    }

    // Fallback: if no non-utility details found, create default
    if (result.details.empty() && !result.meshes.empty()) {
        DTSShape::DetailLevel dl;
        dl.size = 1000.0f;
        dl.meshIndex = 0;
        for (size_t i = 0; i < result.meshes.size(); i++)
            dl.meshIndices.push_back((int32_t)i);
        result.details.push_back(dl);
    }

    // ─── Store object-to-mesh mapping (after filtering) ────────────────
    result.objectStartMesh.resize(numObjects);
    result.objectNumMeshes.resize(numObjects);
    for (int i = 0; i < numObjects; i++) {
        result.objectStartMesh[i] = dtsObjects[i].sm;
        result.objectNumMeshes[i] = dtsObjects[i].nm;
    }

    // ─── Build default transforms ─────────────────────────────────────
    result.defaultTransforms.resize(numNodes);
    result.defaultLocalTransforms.resize(numNodes);
    for (int i = 0; i < numNodes; i++) {
        MatrixF rot = defRot[i].toMatrix();
        MatrixF t; t.identity(); t.setTranslation(defTrans[i]);
        MatrixF local = t * rot;
        result.defaultLocalTransforms[i] = local;
        int p = dtsNodes[i].pi;
        if (p >= 0 && p < i) result.defaultTransforms[i] = result.defaultTransforms[p] * local;
        else result.defaultTransforms[i] = local;
    }

    // Debug: dump node transforms for player/bioderm shapes
    {
        std::string lower = name;
        for (auto& c : lower) c = (char)std::tolower((unsigned char)c);
        if (getenv("TORCH_DTS_DIAG") &&
            (lower.find("bioderm") != std::string::npos || lower.find("player") != std::string::npos || lower.find("turret") != std::string::npos || lower.find("sentry") != std::string::npos || lower.find("station_inv") != std::string::npos)) {
            auto& con = Console::instance();
            con.printf(LogLevel::Info, "DTS DEBUG '%s' (v%d, numNodes=%d):", name, (int)ver, numNodes);
            for (int i = 0; i < std::min(numNodes, 15); i++) {
                MatrixF& m = result.defaultTransforms[i];
                Point3F t = {m.m[0][3], m.m[1][3], m.m[2][3]};
                con.printf(LogLevel::Info,
                    "  node[%d] '%s' parent=%d defRot=(%.4f %.4f %.4f %.4f) defTrans=(%.3f %.3f %.3f) worldT=(%.3f %.3f %.3f)",
                    i, result.nodes[i].name.c_str(), dtsNodes[i].pi,
                    defRot[i].x, defRot[i].y, defRot[i].z, defRot[i].w,
                    defTrans[i].x, defTrans[i].y, defTrans[i].z,
                    t.x, t.y, t.z);
            }
            // Also dump first mesh's vertex range
            if (!result.meshes.empty()) {
                auto& mesh0 = result.meshes[0];
                con.printf(LogLevel::Info, "  mesh[0] node=%d verts=%zu indices=%zu skins=%zu",
                    mesh0.nodeIndex, mesh0.vertices.size(), mesh0.indices.size(),
                    result.skins.size());
                // Count skinned meshes
                int skinnedCount = 0;
                for (size_t si = 0; si < result.skins.size(); si++)
                    if (result.skins[si].hasSkin) skinnedCount++;
                con.printf(LogLevel::Info, "  total skinned meshes: %d, total skins: %zu", skinnedCount, result.skins.size());
            if (!mesh0.vertices.empty()) {
                    Point3F mn{1e9f,1e9f,1e9f}, mx{-1e9f,-1e9f,-1e9f};
                    for (auto& v : mesh0.vertices) {
                        mn.x=fminf(mn.x,v.pos.x); mn.y=fminf(mn.y,v.pos.y); mn.z=fminf(mn.z,v.pos.z);
                        mx.x=fmaxf(mx.x,v.pos.x); mx.y=fmaxf(mx.y,v.pos.y); mx.z=fmaxf(mx.z,v.pos.z);
                    }
                    con.printf(LogLevel::Info, "  mesh[0] bounds: (%.3f,%.3f,%.3f)-(%.3f,%.3f,%.3f) dY=%.3f dZ=%.3f",
                        mn.x,mn.y,mn.z, mx.x,mx.y,mx.z, mx.y-mn.y, mx.z-mn.z);
                }
                // Dump animation names for turret shapes
                if (!result.animations.empty()) {
                    con.printf(LogLevel::Info, "  animations:");
                    for (size_t ai = 0; ai < result.animations.size(); ai++) {
                        con.printf(LogLevel::Info, "    anim[%zu]: '%s' duration=%.3f looping=%d",
                            ai, result.animations[ai].name.c_str(),
                            result.animations[ai].duration, result.animations[ai].looping ? 1 : 0);
                    }
                }
                // Dump all node names for turret shapes
                con.printf(LogLevel::Info, "  nodes:");
                for (size_t ni = 0; ni < result.nodes.size(); ni++) {
                    con.printf(LogLevel::Info, "    node[%zu]: '%s' parent=%d",
                        ni, result.nodes[ni].name.c_str(), result.nodes[ni].parentIndex);
                }
                // Dump detail levels
                con.printf(LogLevel::Info, "  details: %zu", result.details.size());
                for (size_t di = 0; di < result.details.size(); di++) {
                    con.printf(LogLevel::Info, "    detail[%zu] size=%.1f meshIdx=%d meshes=%zu",
                        di, result.details[di].size, result.details[di].meshIndex, result.details[di].meshIndices.size());
                    for (size_t mi = 0; mi < result.details[di].meshIndices.size() && mi < 30; mi++)
                        con.printf(LogLevel::Info, "      mesh[%d] node=%d",
                            result.details[di].meshIndices[mi],
                            (int)result.meshes[result.details[di].meshIndices[mi]].nodeIndex);
                }
            }
        }
    }

    result.loaded = !result.meshes.empty() && !result.nodes.empty();
    result.meshTVerts = std::move(meshTVerts);
    Console::instance().printf(LogLevel::Debug,
        "DTS: loaded '%s' (%zu meshes, %zu textures, %zu nodes, %zu anims)",
        name, result.meshes.size(), result.textures.size(), result.nodes.size(), result.animations.size());

    // Debug dump for weapon_disc
    {
        std::string lower = name;
        for (auto& c : lower) c = (char)std::tolower((unsigned char)c);
        if (getenv("TORCH_DTS_DIAG") &&
            (lower.find("projectile") != std::string::npos || lower.find("weapon_disc") != std::string::npos)) {
            auto& con = Console::instance();
            con.printf(LogLevel::Info, "PROJECTILE DEBUG '%s':", name);
            con.printf(LogLevel::Info, "  Nodes (%zu), Objects (%zu), Meshes (%zu), Details (%zu)",
                result.nodes.size(), result.objectStartMesh.size(), result.meshes.size(), result.details.size());
            for (size_t i = 0; i < result.meshes.size(); i++) {
                auto& m = result.meshes[i];
                if (m.vertices.empty()) {
                    con.printf(LogLevel::Info, "    mesh[%zu] EMPTY node=%d", i, m.nodeIndex);
                    continue;
                }
                Point3F mn{1e9f,1e9f,1e9f}, mx{-1e9f,-1e9f,-1e9f};
                for (auto& v : m.vertices) {
                    if (v.pos.x < mn.x) mn.x = v.pos.x;
                    if (v.pos.y < mn.y) mn.y = v.pos.y;
                    if (v.pos.z < mn.z) mn.z = v.pos.z;
                    if (v.pos.x > mx.x) mx.x = v.pos.x;
                    if (v.pos.y > mx.y) mx.y = v.pos.y;
                    if (v.pos.z > mx.z) mx.z = v.pos.z;
                }
                con.printf(LogLevel::Info, "    mesh[%zu] node=%d verts=%zu indices=%zu mat=%d bounds=(%.3f,%.3f,%.3f)-(%.3f,%.3f,%.3f)",
                    i, m.nodeIndex, m.vertices.size(), m.indices.size(), m.materialIndex,
                    mn.x, mn.y, mn.z, mx.x, mx.y, mx.z);
                // Check for degenerate faces (all indices same vertex)
                int degenCount = 0;
                for (size_t fi = 0; fi + 2 < m.indices.size(); fi += 3) {
                    if (m.indices[fi] == m.indices[fi+1] || m.indices[fi+1] == m.indices[fi+2] || m.indices[fi] == m.indices[fi+2])
                        degenCount++;
                }
                if (degenCount > 0)
                    con.printf(LogLevel::Info, "    mesh[%zu] DEGEN FACES: %d/%zu", i, degenCount, m.indices.size()/3);
            }
            for (size_t i = 0; i < result.details.size(); i++) {
                auto& d = result.details[i];
                con.printf(LogLevel::Info, "    detail[%zu] size=%.1f meshIdx=%d meshIndices=%zu", i, d.size, d.meshIndex, d.meshIndices.size());
            }
        }
    }

    return result;
}

int importDSQ(const uint8_t* data, size_t size, const std::vector<DTSShape::Node>& nodes,
              const std::string& alias, std::vector<DTSShape::Animation>& out) {
    if (!data || size < 8) return -1;
    const uint8_t* cursor = data;
    size_t remaining = size;
    DTSPlainReader r(cursor, remaining);
    const int ver = r.s32() & 0xff;
    if (ver < 19 || ver > 26) {
        Console::instance().printf(LogLevel::Warn,
            "DSQ: unsupported version %d", ver);
        return -1;
    }
    auto lower = [](std::string value) {
        for (char& c : value) c = (char)std::tolower((unsigned char)c);
        return value;
    };

    // Map sequence nodes to shape nodes by name. A name repeated in the
    // sequence maps to the matching later instance in the shape.
    const int32_t numNodes = capCount(r.s32());
    std::vector<int32_t> nodeMap(numNodes, -1);
    std::map<std::string, int> seen;
    int matchedNodes = 0;
    for (int32_t i = 0; i < numNodes; i++) {
        const std::string name = lower(r.name());
        int count = seen[name]++;
        for (size_t j = 0; j < nodes.size(); j++) {
            if (lower(nodes[j].name) == name && count-- == 0) { nodeMap[i] = (int32_t)j; break; }
        }
        if (nodeMap[i] >= 0) ++matchedNodes;
    }
    // Sequences routinely list nodes a base shape lacks (the "mesh N" object
    // entries); that is not worth a warning per node per sequence.
    if (numNodes > matchedNodes)
        Console::instance().printf(LogLevel::Debug,
            "DSQ: %d of %d sequence nodes not in base shape; skipped", numNodes - matchedNodes, (int)numNodes);
    if (numNodes > 0 && matchedNodes == 0) return -1;
    r.s32(); // legacy object count
    r.s32(); // old shape object count

    std::vector<QuatF> rotations;
    std::vector<Point3F> translations;
    std::vector<float> uniformScales;
    std::vector<Point3F> alignedScales;
    std::vector<Point3F> groundTranslations;
    std::vector<QuatF> groundRotations;
    if (ver > 21) {
        int32_t n = capCount(r.s32());
        rotations.resize(n);
        for (auto& q : rotations) q = r.quat16();
        n = capCount(r.s32());
        translations.resize(n);
        for (auto& t : translations) t = r.point3F();
        n = capCount(r.s32());
        uniformScales.resize(n);
        for (auto& v : uniformScales) v = r.f32();
        n = capCount(r.s32());
        alignedScales.resize(n);
        for (auto& v : alignedScales) {
            // Scale factors are magnitudes along the swapped model axes.
            const float x = r.f32(), y = r.f32(), z = r.f32();
            v = {x, z, y};
        }
        n = capCount(r.s32()); // arbitrary scales: rotations, then factors
        for (int32_t i = 0; i < n; i++) r.quat16();
        for (int32_t i = 0; i < n; i++) r.point3F();
        n = capCount(r.s32()); // ground frames: translations, then rotations
        for (int32_t i = 0; i < n; i++) groundTranslations.push_back(r.point3F());
        for (int32_t i = 0; i < n; i++) groundRotations.push_back(r.quat16());
    } else {
        const int32_t n = capCount(r.s32());
        rotations.resize(n);
        translations.resize(n);
        for (int32_t i = 0; i < n; i++) {
            rotations[i] = r.quat16();
            translations[i] = r.point3F();
        }
    }
    const int32_t objectStates = capCount(r.s32());
    for (int32_t i = 0; i < objectStates; i++) { r.f32(); r.s32(); r.s32(); }

    const DTSKeyPools pools{&rotations, &translations, &uniformScales, &alignedScales,
                            &groundTranslations, &groundRotations};
    const int32_t numSequences = capCount(r.s32());
    const size_t first = out.size();
    std::vector<std::pair<int32_t, int32_t>> triggerRanges;
    for (int32_t i = 0; i < numSequences; i++) {
        DTSShape::Animation anim;
        anim.name = r.name();
        DTSSequenceHeader seq;
        readDTSSequenceHeader(r, ver, false, seq);
        if (remaining == 0 && i + 1 < numSequences) break;
        buildDTSNodeAnimation(anim, seq, pools, [&](int32_t node) {
            return node >= 0 && node < (int32_t)nodeMap.size() ? nodeMap[node] : -1;
        });
        out.push_back(std::move(anim));
        triggerRanges.push_back({seq.firstTrigger, seq.numTriggers});
    }
    if (out.size() == first) return -1;
    // TSShape::importSequences: the triggers follow the sequences; each
    // sequence's firstTrigger indexes this list.
    if (remaining >= 4) {
        const int32_t numTriggers = capCount(r.s32());
        std::vector<DTSShape::Animation::Trigger> triggers;
        for (int32_t i = 0; i < numTriggers && remaining >= 8; ++i) {
            DTSShape::Animation::Trigger trigger;
            trigger.state = (uint32_t)r.s32();
            trigger.position = r.f32();
            triggers.push_back(trigger);
        }
        for (size_t i = 0; i < triggerRanges.size() && first + i < out.size(); ++i)
            for (int32_t t = 0; t < triggerRanges[i].second; ++t) {
                const int32_t index = triggerRanges[i].first + t;
                if (index >= 0 && index < (int32_t)triggers.size())
                    out[first + i].triggers.push_back(triggers[index]);
            }
    }
    // TSShapeConstructor: "file.dsq name" renames only the last sequence.
    if (!alias.empty()) out.back().name = alias;
    return (int)(out.size() - first);
}

std::vector<MatrixF> dtsSequencePose(const DTSLoadResult& shape, int sequence, float position) {
    return dtsThreadsPose(shape, {{sequence, position}});
}

template <class Shape>
static std::vector<MatrixF> threadsPose(const Shape& shape, const std::vector<std::pair<int, float>>& threads) {
    const int32_t numNodes = (int32_t)shape.nodes.size();
    std::vector<MatrixF> world(numNodes);
    if (numNodes == 0 || shape.defaultLocalTransforms.size() < (size_t)numNodes) return world;
    for (int32_t i = 0; i < numNodes; ++i) {
        const MatrixF& bind = shape.defaultLocalTransforms[i];
        Point3F bindScale{
            std::sqrt(bind.m[0][0]*bind.m[0][0]+bind.m[1][0]*bind.m[1][0]+bind.m[2][0]*bind.m[2][0]),
            std::sqrt(bind.m[0][1]*bind.m[0][1]+bind.m[1][1]*bind.m[1][1]+bind.m[2][1]*bind.m[2][1]),
            std::sqrt(bind.m[0][2]*bind.m[0][2]+bind.m[1][2]*bind.m[1][2]+bind.m[2][2]*bind.m[2][2])};
        if (bindScale.x<1e-6f) bindScale.x=1.0f;
        if (bindScale.y<1e-6f) bindScale.y=1.0f;
        if (bindScale.z<1e-6f) bindScale.z=1.0f;
        MatrixF bindRotation=bind;
        for (int row=0;row<3;++row) {
            bindRotation.m[row][0]/=bindScale.x;
            bindRotation.m[row][1]/=bindScale.y;
            bindRotation.m[row][2]/=bindScale.z;
        }
        QuatF rot = QuatF::fromMatrix(bindRotation);
        Point3F trans{bind.m[0][3], bind.m[1][3], bind.m[2][3]};
        Point3F scale=bindScale;
        bool animated = false, rotSet = false, transSet = false, scaleSet = false;
        std::vector<std::pair<const DTSShape::Animation*,float>> blendAnimations;
        for (const auto& [sequence, position] : threads) {
            const DTSShape::Animation* anim =
                sequence >= 0 && sequence < (int)shape.animations.size() ? &shape.animations[sequence] : nullptr;
            if (!anim) continue;
            if (anim->blend) {
                blendAnimations.emplace_back(anim,position);
                continue;
            }
            const float t=dtsPositionTime(position,anim->duration,!anim->keyframes.empty());
            // The keyframes bracketing t for this node's rotation and translation.
            const DTSShape::Keyframe *r0 = nullptr, *r1 = nullptr, *t0 = nullptr, *t1 = nullptr,
                                     *s0 = nullptr, *s1 = nullptr;
            for (const auto& k : anim->keyframes) {
                if (k.nodeIndex != i) continue;
                if (k.hasRotation) {
                    if (k.time <= t && (!r0 || k.time >= r0->time)) r0 = &k;
                    if (k.time >= t && (!r1 || k.time <= r1->time)) r1 = &k;
                }
                if (k.hasTranslation) {
                    if (k.time <= t && (!t0 || k.time >= t0->time)) t0 = &k;
                    if (k.time >= t && (!t1 || k.time <= t1->time)) t1 = &k;
                }
                if (k.hasScale) {
                    if (k.time <= t && (!s0 || k.time >= s0->time)) s0 = &k;
                    if (k.time >= t && (!s1 || k.time <= s1->time)) s1 = &k;
                }
            }
            if (r0 && !rotSet) {
                animated = rotSet = true;
                rot = (!r1 || r1 == r0 || std::abs(r1->time - r0->time) < 0.0001f)
                    ? r0->rotation : Math::quatSlerp(r0->rotation, r1->rotation, (t - r0->time) / (r1->time - r0->time));
            }
            if (t0 && !transSet) {
                animated = transSet = true;
                if (!t1 || t1 == t0 || std::abs(t1->time - t0->time) < 0.0001f) {
                    trans = t0->translation;
                } else {
                    const float a = (t - t0->time) / (t1->time - t0->time);
                    trans = {t0->translation.x + a * (t1->translation.x - t0->translation.x),
                             t0->translation.y + a * (t1->translation.y - t0->translation.y),
                             t0->translation.z + a * (t1->translation.z - t0->translation.z)};
                }
            }
            if (s0 && !scaleSet) {
                animated = scaleSet = true;
                if (!s1 || s1 == s0 || std::abs(s1->time - s0->time) < 0.0001f) {
                    scale = s0->scale;
                } else {
                    const float a=(t-s0->time)/(s1->time-s0->time);
                    scale={s0->scale.x+a*(s1->scale.x-s0->scale.x),
                           s0->scale.y+a*(s1->scale.y-s0->scale.y),
                           s0->scale.z+a*(s1->scale.z-s0->scale.z)};
                }
            }
        }
        MatrixF local = bind;
        if (animated) {
            local = rot.toMatrix();
            MatrixF scaleMatrix;
            scaleMatrix.setScale(scale);
            local=local*scaleMatrix;
            local.m[0][3] = trans.x;
            local.m[1][3] = trans.y;
            local.m[2][3] = trans.z;
            local.m[3][3] = 1.0f;
        }
        for (const auto& [blend,position] : blendAnimations) {
            const float t=dtsPositionTime(position,blend->duration,!blend->keyframes.empty());
            const DTSShape::Keyframe *r0=nullptr,*r1=nullptr,*t0=nullptr,*t1=nullptr,*s0=nullptr,*s1=nullptr;
            for (const auto& key:blend->keyframes) {
                if (key.nodeIndex!=i) continue;
                if (key.hasRotation) {
                    if (key.time<=t&&(!r0||key.time>=r0->time)) r0=&key;
                    if (key.time>=t&&(!r1||key.time<=r1->time)) r1=&key;
                }
                if (key.hasTranslation) {
                    if (key.time<=t&&(!t0||key.time>=t0->time)) t0=&key;
                    if (key.time>=t&&(!t1||key.time<=t1->time)) t1=&key;
                }
                if (key.hasScale) {
                    if (key.time<=t&&(!s0||key.time>=s0->time)) s0=&key;
                    if (key.time>=t&&(!s1||key.time<=s1->time)) s1=&key;
                }
            }
            if (!r0&&!t0&&!s0) continue;
            QuatF blendRotation{0,0,0,1};
            Point3F blendTranslation{},blendScale{1,1,1};
            if (r0) blendRotation=(!r1||r1==r0||std::abs(r1->time-r0->time)<0.0001f)
                ? r0->rotation : Math::quatSlerp(r0->rotation,r1->rotation,(t-r0->time)/(r1->time-r0->time));
            if (t0) {
                if (!t1||t1==t0||std::abs(t1->time-t0->time)<0.0001f) blendTranslation=t0->translation;
                else {
                    const float a=(t-t0->time)/(t1->time-t0->time);
                    blendTranslation={t0->translation.x+a*(t1->translation.x-t0->translation.x),
                                      t0->translation.y+a*(t1->translation.y-t0->translation.y),
                                      t0->translation.z+a*(t1->translation.z-t0->translation.z)};
                }
            }
            if (s0) {
                if (!s1||s1==s0||std::abs(s1->time-s0->time)<0.0001f) blendScale=s0->scale;
                else {
                    const float a=(t-s0->time)/(s1->time-s0->time);
                    blendScale={s0->scale.x+a*(s1->scale.x-s0->scale.x),
                                s0->scale.y+a*(s1->scale.y-s0->scale.y),
                                s0->scale.z+a*(s1->scale.z-s0->scale.z)};
                }
            }
            MatrixF blendLocal=blendRotation.toMatrix();
            MatrixF scaleMatrix;
            scaleMatrix.setScale(blendScale);
            blendLocal=blendLocal*scaleMatrix;
            blendLocal.m[0][3]=blendTranslation.x;
            blendLocal.m[1][3]=blendTranslation.y;
            blendLocal.m[2][3]=blendTranslation.z;
            local=local*blendLocal;
        }
        const int32_t parent = shape.nodes[i].parentIndex;
        world[i] = parent >= 0 && parent < i ? world[parent] * local : local;
    }
    return world;
}

std::vector<MatrixF> dtsThreadsPose(const DTSLoadResult& shape, const std::vector<std::pair<int, float>>& threads) {
    return threadsPose(shape, threads);
}

std::vector<MatrixF> dtsThreadsPose(const DTSShape& shape, const std::vector<std::pair<int, float>>& threads) {
    return threadsPose(shape, threads);
}
