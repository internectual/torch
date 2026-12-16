#pragma once
#include "core/math.h"
#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>
#include <unordered_map>
#include "render/dynamic_lighting.h"
#include "render/dif_lighting.h"
#include "game/eye_candy.h"

class DIFLightingInstance;
class FileSystem;

// Native Torque material flags are shared by DTS, DIF, and renderer code.
// They must not live in the diagnostic GLB loader.
enum MaterialFlag : uint32_t {
    MatFlag_None = 0,
    MatFlag_Translucent = 1,
    MatFlag_Additive = 2,
    MatFlag_SelfIlluminating = 4,
    MatFlag_NeverEnvMap = 8,
    MatFlag_SWrap = 16,
    MatFlag_TWrap = 32,
};

struct SkinInfo {
    bool hasSkin = false;
    std::vector<Point3F> initialPositions;
    std::vector<Point3F> initialNormals;
    std::vector<MatrixF> initialTransforms;
    std::vector<int32_t> boneIndices;
    std::vector<float> boneWeights;
    std::vector<int32_t> nodeIndices;
    std::vector<int32_t> vertexIndices;
};

struct RenderConfig {
    int32_t width = 1024;
    int32_t height = 768;
    bool fullscreen = false;
    bool vsync = true;
    float fov = 90.0f; // horizontal degrees, matching Torque's camera FOV
    float nearPlane = 0.1f;
    float farPlane = 1000.0f;
    int32_t maxLights = 8;
    float gamma = 1.0f;
    float detailScale = 1.0f; // texture tiling factor
    bool useNormalMap = false; // enable per-pixel normal mapping
    int32_t shadowMapSize = 2048; // default shadow map resolution
    float fogDensity = -1.0f; // exponential fog density override (-1 = not set)
    ColorF fogColor = {0.5f, 0.6f, 0.7f, 1.0f}; // default fog color
    bool fogColorOverride = false; // true once setFogColor has been used
};

struct Vertex {
    Point3F pos;
    Point3F normal;
    Point2F uv;
    Point2F uv2; // lightmap UV (for DIF interiors)
    ColorF color = {1,1,1,1};
    Point4F leafDetail{0,0,0,-1}; // MapGenius tree GLB _LEAFDETAIL attribute
    Point2F bladeWind{};  // MapGenius tree GLB _BLADEWIND attribute
    // DIF rock seam UV charts: xy is the neighbouring chart UV, z is the
    // normalized distance from its shared edge (1 means outside the blend).
    Point3F difRockChart0{0.0f, 0.0f, 1.0f};
    Point3F difRockChart1{0.0f, 0.0f, 1.0f};
    Point3F difRockChart2{0.0f, 0.0f, 1.0f};
};

struct MeshDrawStats { uint64_t draws = 0, uploads = 0, uniformSends = 0, uniformSkips = 0; };
MeshDrawStats& meshDrawStats();

struct MeshData {
    std::vector<Vertex> vertices;
    // Baseline normals are retained so live rock-edge settings can be
    // recomputed without accumulating changes from the previous angle.
    std::vector<Point3F> originalNormals;
    std::vector<Point3F> frameVertices; // all mesh frames, frame-major
    std::vector<Point3F> frameNormals;  // normals for every frame, frame-major
    int32_t numFrames = 1;
    std::vector<uint32_t> indices;
    std::vector<int32_t> tvertIndices; // per-vertex: original tvert index (for matFrame remapping)
    int32_t numTVertsPerFrame = 0;     // number of tverts per material frame
    uint32_t vao{}, vbo{}, ebo{};
    int32_t materialIndex = -1; // index into DTSShape::materialTextures
    int32_t materialIdx = -1;   // raw material index from GLB file
    int32_t nodeIndex = -1;     // DTS node index (-1 = no node)
    int32_t interiorZone = -1;  // DIF zone owning this mesh; -1 for non-interior meshes
    int32_t originalDIFLightmap = -1, originalDIFAlarmLightmap = -1;
    bool interiorOutsideVisible = false;
    bool interiorFixture = false;
    bool interiorRockBlend = false;
    int interiorRockFamily = 0; // MapGenius rockFamily: badlands=1, lush=2, lava=3
    bool uploaded = false;
    void upload();
    void updateGPU();
    void render();
    void destroy();
    void remapUVs(int32_t matFrame, const std::vector<Point2F>& tverts); // remap UVs based on material frame index
    void setFrame(int32_t frame);
    // The frame / UV set currently in `vertices`, so the per-frame resets skip a rewrite and re-upload.
    int32_t appliedFrame = -1, appliedUvFrame = -1;
    const Point2F* appliedUvSource = nullptr;
    size_t appliedUvCount = 0;
};

struct Texture {
    uint32_t id{};
    int32_t width{}, height{};
    int32_t format{};
    bool loaded = false;
    bool hasAlpha = false;
    float alphaZeroRatio = 0.0f;      // fraction of pixels with alpha == 0
    float nearZeroAlphaRatio = 0.0f;  // fraction of pixels with 0 < alpha <= 10
    bool clampToEdge = false;
    // Game textures (not GUI art, which is read back for its bitmap-array cells)
    // may be S3TC-compressed when Options > Textures > Compression is on.
    bool allowCompression = false;
    bool keepGlId = false;          // destroy() keeps the GL texture so a reload preserves its handle
    std::string sourcePath;         // requested path, for reloadTextureCache()
    std::string resolvedAssetPath; // selected original/KTX2/WebP source for companion lookup
    // Retained only for assets needing CPU-side derived maps, such as cloud paint.
    std::vector<uint8_t> decodedRgba;
    void load(const uint8_t* data, size_t size, bool retainDecodedPixels = false);
    bool loadBM8(const uint8_t* data, size_t size);
    void loadRaw(const uint8_t* pixels, int32_t w, int32_t h, int32_t channels);
    bool buildCloudShapeMap(Texture& output) const;
    void setClampToEdge(bool clamp);
    void bind(int32_t unit = 0);
    void destroy();

    // Decode .bm8 to raw RGBA pixels without creating a GL texture
    static bool decodeBM8(const uint8_t* data, size_t size,
                          std::vector<uint8_t>& outPixels,
                          int32_t& outW, int32_t& outH);
};

struct Shader {
    ~Shader();
    uint32_t id{};
    bool loaded = false;
    // Looked up by string_view so a per-draw setUniform("name", ...) allocates no std::string.
    struct NameHash {
        using is_transparent = void;
        size_t operator()(std::string_view v) const { return std::hash<std::string_view>{}(v); }
    };
    std::unordered_map<std::string, int, NameHash, std::equal_to<>> uniformCache;
    // Names are mostly string literals: the pointer finds the entry, the stored name confirms it.
    std::unordered_map<const char*, std::pair<std::string, int>> uniformByPointer;
    int getUniformLoc(const char* name);
    // The value last sent to each location (program state persists), so unchanged per-mesh uniforms are not re-sent.
    struct UniformValue { int kind = 0; float v[4] = {0, 0, 0, 0}; };
    std::unordered_map<int, UniformValue> uniformValues;
    // True when `loc` already holds exactly this value; otherwise records it.
    bool uniformUnchanged(int loc, int kind, float a, float b = 0, float c = 0, float d = 0);
    bool load(const char* vertSrc, const char* fragSrc);
    bool loadFromFiles(const char* vertPath, const char* fragPath);
    void bind();
    void setUniform(const char* name, float v);
    void setUniform(const char* name, const Point2F& v);
    void setUniform(const char* name, const Point3F& v);
    void setUniform(const char* name, const MatrixF& m);
    void setUniform(const char* name, int32_t v);
    void setUniform(const char* name, const ColorF& v);
    void destroy();
};

struct GlyphInfo {
    uint8_t width = 0, height = 0;
    int8_t xOff = 0, yOff = 0;
    uint8_t xAdvance = 0;
};

struct GFTChar {
    uint16_t bitmapIndex{};
    uint8_t xOrigin{}, yOrigin{}, width{}, height{};
    int8_t xOffset{}, yOffset{};
    uint8_t xAdvance{};
};

struct Font {
    uint32_t texture{};
    int32_t charWidth{}, charHeight{};   // max glyph size, font cell height
    int32_t baseLine = 0;                // distance from top of cell to baseline
    int32_t texWidth{}, texHeight{};
    float charUV[256][4]{};
    GlyphInfo glyphs[256]{};
    float defaultScale = 1.0f;
    bool loaded = false;
    bool proportional = false;
    std::string fontName;
    int32_t fontSize = 0;

    uint32_t fontVAO = 0, fontVBO = 0, fontEBO = 0;

    bool load(const uint8_t* data, size_t size);
    bool loadDefault(int size = 8);
    bool loadGFT(const uint8_t* data, size_t size);
    void destroy();
    void render(const char* text, float x, float y, const ColorF& color, float scale = 1.0f, bool exactColor = false, int maxChars = -1);
    Point2F measure(const char* text, float scale = 1.0f);
};

struct DTSShape {
    // DTS shape data
    std::string name;
    std::vector<MeshData> meshes;
    struct DetailLevel {
        float size;
        int32_t meshIndex;
        std::vector<int32_t> meshIndices; // actual mesh indices for this detail level
    };
    std::vector<DetailLevel> details;
    // Collision-N / LOS-N details (negative size): ray casts only.
    struct UtilityDetail { std::string name; std::vector<int32_t> meshIndices; };
    std::vector<UtilityDetail> utilityDetails;
    // Default object state (TSShape::objectStates[object]) where no thread
    // animates the object.
    struct ObjectDefault { float vis = 1.0f; int32_t frame = 0, matFrame = 0; };
    std::vector<ObjectDefault> objectDefaults;
    std::vector<int32_t> subShapeFirstNode; // TSShape::subShapeFirstNode
    // Draw only this object's meshes (a TSPartInstance), or -1 for all.
    int32_t onlyObject = -1;
    struct Node {
        std::string name;
        int32_t parentIndex = -1;
    };
    std::vector<Node> nodes;

    struct Keyframe {
        float time;
        int32_t nodeIndex;
        Point3F translation;
        QuatF rotation;
        Point3F scale;
        bool hasTranslation = true;
        bool hasRotation = true;
        bool hasScale = true;
    };
    struct ObjectKeyframe {
        int32_t objectIndex;
        float time;
        float vis;           // 0.0 = invisible, 1.0 = visible
        int32_t frameIndex;  // mesh frame index
        int32_t matFrameIndex; // material frame index
    };
    struct Animation {
        std::string name;
        float duration;
        bool looping = false;
        bool blend = false;
        std::vector<Keyframe> keyframes;
        std::vector<ObjectKeyframe> objectKeyframes; // vis/frame animation
        std::vector<int32_t> iflMatters; // IFL materials this sequence drives
        float toolBegin = 0.0f;
        // Ground frames (TSShape groundTranslations / groundRotations): the
        // root's motion over the sequence, in shape space.
        std::vector<Point3F> groundTranslations;
        std::vector<QuatF> groundRotations;
        // TSShape::Trigger: state bits (low 5 = trigger number mask, 31 =
        // on, 30 = reverse on backward play) at a sequence position.
        struct Trigger { uint32_t state = 0; float position = 0.0f; };
        std::vector<Trigger> triggers;
    };
    std::vector<Animation> animations;
    // IFL materials (TSShape::readIflMaterials): frames replace one material
    // slot; offTimes are cumulative frame end times in seconds.
    struct IflMaterial {
        std::string name;
        int32_t materialSlot = -1;
        std::vector<uint32_t> frames;
        std::vector<float> offTimes;
    };
    std::vector<IflMaterial> iflMaterials;
    // Whole-shape alpha (cloak) for the next render; below 0.99 every mesh
    // draws translucent.
    float alphaScale = 1.0f;
    // ShapeBase's cloak texture scroll, stepped once per frame.
    static void advanceCloakShift();
    static float cloakShiftU, cloakShiftV;
    // PlayerData action index -> animation index (see PlayerAnimation).
    std::vector<int> actionTable;
    // Node world transforms from the most recent render, for mounting.
    std::vector<MatrixF> animatedNodeWorld;
    // Tribes 2 shape lighting for the next render (see game/shape_lighting.h):
    // mode 0 sun, 1 under a roof, 2 above terrain, with the probed colour.
    struct Lighting {
        int mode = 0;
        ColorF color{1.0f, 1.0f, 1.0f, 1.0f};
    } lighting;
    // TSShape::bounds from the file header (shape space).
    // ShapeBaseData::emap of the object being drawn: environment mapping is
    // off unless the datablock enables it (set by the caller per draw).
    bool emapEnabled = false;
    Point3F headerBoundsMin{}, headerBoundsMax{};
    bool hasHeaderBounds = false;
    // TSShape::radius and center (shape space) and the smallest detail drawn
    // (mSmallestVisibleSize, mSmallestVisibleDL: -1 keeps detail 0 always).
    float shapeRadius = 0.0f;
    Point3F shapeCenter{};
    float smallestVisibleSize = 0.0f;
    int32_t smallestVisibleDL = -1;
    // Bind-pose bounds in shape space (lazily computed).
    Point3F boundsCenter() const;
    float boundsRadius() const;
    mutable bool boundsValid = false;
    mutable Point3F cachedBoundsCenter{};
    mutable float cachedBoundsRadius = 1.0f;
    std::vector<SkinInfo> skins; // parallel to meshes
    std::vector<int32_t> objectStartMesh; // per-object: first mesh index
    std::vector<int32_t> objectNumMeshes; // per-object: number of meshes
    std::vector<MatrixF> defaultTransforms; // per-node bind pose world transforms
    std::vector<MatrixF> defaultLocalTransforms; // per-node bind pose local transforms
    std::vector<std::string> materialNames;
    // Texture slot per material name index (DTS); empty means slot == material index.
    std::vector<int> materialSlots; // original material names (for skin overrides)
    std::vector<Texture> materialTextures;
    std::vector<Texture> materialNormalMaps;
    std::vector<Texture> materialModernBaseColorMaps;
    std::vector<Texture> materialRoughnessMaps;
    std::vector<Texture> materialORMMaps;
    std::vector<Texture> materialWeatheringMaps;
    std::vector<bool> materialRoughnessGreenChannel;
    bool materialCompanionMapsLoaded = false;
    // Non-owning runtime override used by ShapeBase cloak state.
    Texture* cloakTextureOverride = nullptr;
    std::vector<uint32_t> materialFlags; // parallel to materialTextures
    std::vector<float> materialReflectionAmount; // parallel to materialTextures
    std::vector<float> materialMetallic; // parallel to materialTextures
    std::vector<float> materialRoughness; // parallel to materialTextures
    std::vector<std::vector<Point2F>> meshTVerts; // per-mesh: all tvert data (numTVerts * numMatFrames)
    std::vector<Texture> lightmaps;
    std::vector<int16_t> materialLightmapIndex; // per-material: -1 no lightmap, >=0 index into lightmaps[]
    std::vector<int16_t> materialAlarmLightmapIndex; // per-material lightmap in alarm mode (DIF)
    // DIF animated lights and alarm state, shared by every instance.
    DIFLightingData interiorLighting;
    // The instance being drawn (its alarm mode and animated lightmaps);
    // set by the caller per draw, null for the static normal lightmaps.
    const DIFLightingInstance* interiorLightingInstance = nullptr;
    // Set for one world draw; neither the DIF lightmaps nor the shared
    // animated/alarm state are modified by this optional presentation layer.
    bool modernInteriorDraw = false;
    ColorF modernTerrainBounce{0, 0, 0, 0};
    // The lightmap texture a mesh binds in the current lighting mode, 0 for none.
    uint32_t lightmapTexture(const MeshData& mesh) const;
    struct InteriorPlane { Point3F normal; float d = 0.0f; };
    struct InteriorBSPNode { uint16_t planeIndex = 0, frontIndex = 0, backIndex = 0; };
    struct InteriorPortal {
        uint16_t planeIndex = 0;
        uint16_t zoneFront = 0, zoneBack = 0;
        std::vector<Point3F> vertices;
    };
    struct InteriorSurface {
        uint16_t planeIndex = 0, textureIndex = 0;
        uint8_t flags = 0;
        std::vector<uint16_t> zones;
        std::vector<Point3F> vertices;
        bool collisionOnly = false;
    };
    std::vector<InteriorPlane> interiorPlanes;
    std::vector<InteriorBSPNode> interiorBSP;
    std::vector<std::vector<uint16_t>> interiorZoneNeighbors;
    std::vector<InteriorPortal> interiorPortals;
    std::vector<InteriorSurface> interiorSurfaces;
    std::vector<bool> activeInteriorZones;
    bool isInterior = false;
    bool hasDIFRockEdges = false;
    bool difRockNormalsEnabled = false;
    float difRockNormalsAngle = -1.0f;
    bool nativeDTS = false;
    bool loaded = false;
    /// Legacy orientation hook for non-native imported assets. Native DTS is
    /// canonicalized to Y-up by the loader and therefore returns identity.
    bool upConvert = true;
    MatrixF upOrientation() const {
        if (nativeDTS) return MatrixF{};
        return upConvert ? Math::czUpToYUp() : MatrixF{};
    }
    // Hull collision data (from DIF files)
    std::vector<float> collisionVerts;
    std::vector<uint32_t> collisionIndices;
    bool load(const uint8_t* data, size_t size);
    bool loadGLB(const uint8_t* data, size_t size,
                 const std::vector<std::string>* sourceMaterialNames = nullptr);
    void destroy();
    void refreshMaterialCompanionMaps(size_t slot);
    void loadMaterialCompanionMaps();
    int interiorZoneForPoint(const Point3F& point) const;
    void interiorVisibleZones(int zone, const Point3F& camera, const MatrixF& clipTransform,
                              std::vector<bool>& visible) const;
    // Node overrides: per-instance transform modifications (e.g., turret barrel aiming)
    struct NodeOverride {
        int nodeIndex;
        MatrixF transform;
    };
    // A blend sequence layered over the primary sequence at `time` seconds.
    struct BlendThread {
        int animationIndex;
        float time;
    };
    // TSShapeInstance::transitionToSequence: the next animated render blends
    // from this frozen pose of a previous sequence, `weight` being the new
    // sequence's share (0 -> 1 over the transition).
    struct Transition {
        int animationIndex = -1;
        float time = 0.0f;
        float weight = 1.0f;
    } transition;
    // TSShapeInstance::setNodeAnimationState(MaskNodeAllButBlend): the next
    // animated render keeps these nodes at their default transform under
    // every non-blend sequence; blend sequences still apply.
    std::vector<int> maskedNodes;
    // Set around a draw call for an object outside the view: renderAnimationIndex still samples
    // the pose (animatedNodeWorld, which mounted objects read) but submits no meshes.
    bool cullDraw = false;
    // A detail level argument: pick it from the projected size of the shape
    // at the current model matrix and camera (selectDetail).
    static constexpr int32_t SelectDetail = -2;
    // TSShapeInstance::setDetailFromDistance: the detail for the current
    // model matrix, camera, viewport and $pref::TS::detailAdjust; -1 when the
    // shape is below its smallest visible size.
    int32_t selectDetail() const;
    void render(int32_t detailLevel = 0, const NodeOverride* overrides = nullptr, int numOverrides = 0);
    void renderAnimation(const char* animName, float time,
                         const NodeOverride* overrides = nullptr,
                         int numOverrides = 0, int32_t detailLevel = 0);
    void renderAnimationIndex(int animationIndex, float time,
                         const NodeOverride* overrides = nullptr,
                         int numOverrides = 0,
                         const BlendThread* blends = nullptr, int numBlends = 0,
                         int32_t detailLevel = 0);
    bool applySkin(const std::string& skinName);

    // Find node index by name (-1 if not found)
    int findNode(const std::string& name) const;
};

inline bool interiorPortalAllowsTraversal(uint16_t planeIndex, uint16_t zoneFront,
                                          uint16_t zoneBack, int currentZone,
                                          const Point3F& camera,
                                          const DTSShape::InteriorPlane& plane) {
    if (zoneFront == zoneBack) return false;
    float side = plane.normal.x * camera.x + plane.normal.y * camera.y +
                 plane.normal.z * camera.z + plane.d;
    if (planeIndex & 0x8000) side = -side;
    if (side == 0.0f) return true;
    const float zoneSide = zoneFront == currentZone ? 1.0f : -1.0f;
    return (side > 0.0f ? 1.0f : -1.0f) == zoneSide;
}

// One mesh draw of the object being drawn, replayed (projected-shadow
// silhouette, shocklance zap) while the mesh still holds its pose.
struct ShadowCaptureDraw {
    MeshData* mesh = nullptr;
    MatrixF model;
    bool translucent = false;
};

struct Sky;

struct TerrainBlock {
    // load() reads only the heightfield (the server's collision copy).
    bool collisionOnly = false;
    uint8_t fileVersion = 0;
    int32_t size{256};
    float heightScale{1.0f};
    float squareSize{8.0f};
    Point3F worldOffset{-1024, 0, 1024};
    std::vector<float> heights;
    // Per-square terrain holes decoded from TerrainBlock.emptySquares.
    std::vector<uint8_t> emptySquares;
    // TerrainEditor Material::Modified and material group values, kept per square.
    std::vector<uint8_t> modifiedSquares, materialGroups;
    // Raw per-square flags from the .ter file. They include terrain attributes
    // beyond the mission's emptySquares override and must survive save/load.
    std::vector<uint8_t> terrainAttributes;
    std::vector<MeshData> meshes;
    struct RenderTile {
        Point3F lo{}, hi{};
        uint32_t firstIndex = 0, indexCount = 0;
    };
    std::vector<RenderTile> renderTiles;

    std::vector<Texture> detailTextures;
    std::vector<std::string> detailTextureSources;
    std::vector<std::string> detailTerrainPaints;
    std::vector<int> detailTerrainDetailKinds; // -1 none, 0 MapGenius lush, 1 desert
    std::vector<int> detailTerrainSnowKinds; // 0 none, 1 full, 2 patches, 3 frost
    std::vector<float> detailGrassHeights; // -1 uses legacy material-name inference
    std::vector<std::string> modernSurfacePaths;
    Texture modernSurfaceAtlas;
    Texture terrainMacroNormal;
    Texture rockMacroNormal;
    bool terrainMacroNormalAttempted = false;
    uint32_t modernSurfaceMask = 0;
    bool modernSurfaceAttempted = false;
    Texture shoreHeights;
    std::array<Point3F, 6> bounceTints{};
    bool bounceTintsReady = false;
    Point3F sampleBounceTint(float wx, float wz);
    float shoreHeightLow = 0.0f, shoreHeightSpan = 1.0f;
    bool prepareShoreHeights();
    void prepareModernSurfaceAtlas();
    // TerrainBlock.detailTexture: one texture drawn over the terrain near the
    // eye after fog, 62 texels per metre across the block.
    uint32_t overlayDetailTexture = 0;
    float overlayDetailTiling[2] = {1.0f, 1.0f};
    std::string overlayDetailSourcePath;
    Texture overlayDetailNormalMap, overlayDetailORMMap;
    bool overlayDetailMapsAttempted = false;
    std::vector<Texture> normalTextures; // optional normal maps per layer
    float detailTilings[6] = {0, 0, 0, 0, 0, 0}; // 0 = use default
    Texture splatMap;   // RGBA: layers 0-3 alpha weights
    Texture splatMap2;  // RGBA: layers 4-5 alpha weights (R,G used)
    std::vector<uint8_t> splatPixels0;
    std::vector<uint8_t> splatPixels1;
    Texture gameGrid;   // MissionArea boundary overlay texture
    Texture lightmap;   // baked self-shadowing NdotL lightmap (computed from heightfield)
    std::vector<uint8_t> lightmapNdotL; // CPU copy of the lightmap, lightmapSize^2
    int lightmapSize = 0;
    // NdotL x shadow in [0,1] under a world point, or -1 outside the terrain.
    float sampleLightmapNdotL(float wx, float wz) const;
    std::vector<std::string> textureNames;
    bool loaded = false;

    // Tile indices in world +X/+Z, inclusive. Only repeat blocks that the
    // mission area actually needs; the central block remains at index zero.
    std::array<int, 4> repeatBlocks{};
    void coverMissionArea(float minX, float minZ, float maxX, float maxZ);
    bool contains(float wx, float wz) const {
        if (size < 2 || squareSize <= 0.0f) return false;
        const float span = size * squareSize;
        return wx >= worldOffset.x + repeatBlocks[0] * span &&
               wx <= worldOffset.x + (repeatBlocks[1] + 1) * span &&
               wz >= worldOffset.z + (repeatBlocks[2] - 1) * span &&
               wz <= worldOffset.z + repeatBlocks[3] * span;
    }

    float sampleHeight(float wx, float wz) const;
    // Heightfield range in world units (SceneGraph::buildFogTexture rows).
    void heightRange(float& lo, float& hi) const {
        lo = hi = 0.0f;
        if (heights.empty()) return;
        const auto [mn, mx] = std::minmax_element(heights.begin(), heights.end());
        lo = *mn * heightScale; hi = *mx * heightScale;
    }
    // Rendered terrain triangles (generateMesh's splits, holes skipped)
    // over the squares touching [minX, maxX] x [minZ, maxZ].
    void appendTrianglesInRect(float minX, float minZ, float maxX, float maxZ,
                               std::vector<Point3F>& out) const;
    void setEmptySquareRuns(const std::vector<uint32_t>& runs);
    void loadMaterialTextures();
    bool buildMaterialMap();
    bool isEmptySquare(float wx, float wz) const;
    // bakeLightmapNow false: the mission bakes once its sun and interiors
    // are known (World::load).
    bool load(const uint8_t* data, size_t size, bool bakeLightmapNow = true);
    bool saveToFile(const std::string& filename) const;
    void reset();
    void generateMesh();
    // `occludedByInterior(world point)`: true when a building stands between
    // the point and the sun (SceneLighting's TerrainProxy::light bakes
    // interior shadows into the terrain lightmap at mission load).
    void bakeLightmap(const std::function<bool(const Point3F&)>& occludedByInterior = {});
    void render(const Point3F& cameraPos, bool fogEnabled = false, const ColorF& fogColor = {0.5f, 0.6f, 0.7f, 1.0f}, float fogDensity = 0.005f, const Point3F* lightDir = nullptr,
                const ColorF* sunColor = nullptr, const ColorF* ambient = nullptr, float fogStart = -1.0f, float fogEnd = -1.0f,
                const Sky* modernSky = nullptr);

    Point3F lightDir{0.5f, 0.8f, 0.6f}; // normalized: points FROM scene toward sun; used for lightmap+bakeLightmap
};

struct Sky {
    uint32_t cubemap{};
    uint32_t vao{}, vbo{};
    Texture emap;
    bool loaded = false;
    bool useSkyTextures = true;
    // Client prefs (Graphics tab): $pref::SkyOn draws the solid colour
    // instead of the sky textures and hides the clouds; $pref::CloudsOn and
    // $pref::NumCloudLayers limit the cloud layers drawn.
    bool prefSkyOn = true, prefCloudsOn = true;
    int prefCloudLayers = 3;
    ColorF solidColor{0, 0, 0, 1};
    ColorF fogColor{0.5f, 0.5f, 0.5f, 1};
    // MapGenius sky-paint analysis: pivot, exposure strength, shadow fill,
    // and highlight headroom, fitted once from the DML cubemap faces.
    ColorF skyPaintCurve{0.18f, 0.0f, 0.0f, 0.0f};
    bool skyAllowsSyntheticSun = false;
    Point3F skyHorizonMean{}, skyHorizonEast{}, skyHorizonNorth{};
    Point3F solarAirTransmission{1.0f, 1.0f, 1.0f};
    float visibleDistance = 250.0f;
    struct FogVolume { float visibleDistance, minHeight, maxHeight, percentage; };
    std::vector<FogVolume> fogVolumes;
    // $pref::skyRotationSpeed (the t2launch hook's sky rotation): the box
    // turns about the vertical axis; clouds and fog bands stay put.
    EyeCandy::SkyRotation rotation;
    void reset();
    void load(const std::vector<std::string>& faces);
    void render(const MatrixF& view, const MatrixF& proj, float cameraHeight, bool modernLighting,
                int modernSkyMode, Point3F sunDirection, Point3F sunColor,
                Point3F solarColor, Point2F solarRadii);

    // Cloud layers (from DML lines 7-9)
    // Sky cloud layers (Cloud::setPoints / calcAlpha): a 5x5 dome of
    // radius 0.95 visibleDistance around the eye, heights cloudHeightPer
    // (centre), -0.05 (inner ring) and 0.05 (edge), UVs 0..4, alpha
    // 1.3 - d / radius (0 below 0.4, 1 above 0.8).
    struct CloudLayer {
        Texture texture;
        Texture shapeMap;
        float speed = 0.0f;         // cloudSpeedN
        float height = 0.35f;       // cloudHeightPer[N]
        uint32_t vao = 0, vbo = 0, ebo = 0;
        float builtRadius = -1.0f;
    };
    std::vector<CloudLayer> cloudLayers;
    // Sky::windVelocity (Torque x, y): the cloud scroll direction.
    float windX = 0.0f, windY = 0.0f;
    bool cloudLayersVisible = true, fogVolumesVisible = true;
    bool stormFogOn = false, stormFogTransition = false;
    float cloudFadeStart = 1.0f, cloudFadeTarget = 1.0f;
    double cloudFadeStartTime = 0.0, cloudFadeDuration = 0.0;
    float stormFogStart = 1.0f, stormFogTarget = 1.0f;
    double stormFogStartTime = 0.0, stormFogDuration = 0.0;
    bool haveRemoteCloudStorm=false, haveRemoteFogStorm=false;
    int remoteCloudState=-1;
    float remoteCloudDuration=-1.0f, remoteFogTarget=-1.0f, remoteFogDuration=-1.0f;

    float cloudOpacity(double now) const {
        if (cloudFadeDuration<=0.0) return cloudFadeTarget;
        const float t=(float)std::clamp((now-cloudFadeStartTime)/cloudFadeDuration,0.0,1.0);
        return cloudFadeStart+(cloudFadeTarget-cloudFadeStart)*t;
    }
    float stormFogOpacity(double now) const {
        if (stormFogDuration<=0.0) return stormFogTarget;
        const float t=(float)std::clamp((now-stormFogStartTime)/stormFogDuration,0.0,1.0);
        return stormFogStart+(stormFogTarget-stormFogStart)*t;
    }
    void setCloudStorm(bool visible,float duration,double now) {
        cloudFadeStart=cloudOpacity(now);
        cloudFadeTarget=visible?1.0f:0.0f;
        cloudFadeStartTime=now;
        cloudFadeDuration=std::max(0.0f,duration);
        if (cloudFadeDuration==0.0) cloudFadeStart=cloudFadeTarget;
    }
    void setStormFog(float opacity,float duration,double now) {
        stormFogStart=stormFogOpacity(now);
        stormFogTarget=std::clamp(opacity,0.0f,1.0f);
        stormFogStartTime=now;
        stormFogDuration=std::max(0.0f,duration);
        stormFogOn=true;
        stormFogTransition=stormFogDuration>0.0;
        if (stormFogDuration==0.0) stormFogStart=stormFogTarget;
    }
    void stormFogShow(bool show) {
        stormFogOn=show;
        stormFogTransition=false;
        fogVolumesVisible=show;
    }
    struct RealFogVolumeState { float lastPercentage=0.0f,endPercentage=0.0f,speed=0.0f; };
    int32_t realFogEnabled=0;
    float realFogMax=0.0f,realFogMin=0.0f,realFogSpeed=0.0f;
    std::vector<RealFogVolumeState> realFogState;
    void setRealFog(int32_t value,float max,float min,float speed);
    void updateRealFog();
};

class Renderer {
public:
    Renderer();
    ~Renderer();

    bool init(void* window);
    void shutdown();

    // Shared by every material loader so menu, DTS, DIF, and terrain textures
    // follow the same runtime asset-format preferences.
    static bool useWebPTextureAssets();
    static bool useKTX2TextureAssets();
    static bool useModernMaterialMaps();
    static bool useModernTreeAssets();
    static bool loadTextureAsset(FileSystem& fs, const char* path, Texture& texture,
                                 std::string* resolvedPath = nullptr,
                                 std::vector<uint8_t>* selectedBytes = nullptr);
    static bool loadTextureCompanionAsset(FileSystem& fs, const std::string& sourcePath,
                                          const char* mapKind, Texture& texture);
    static bool readTextureRenderProfile(FileSystem& fs, const std::string& sourcePath,
                                         std::string& jsonText);

    void beginFrame(const ColorF& clearColor = {0.3f, 0.5f, 0.8f, 1.0f});
    void endFrame();

    void setViewport(int32_t x, int32_t y, int32_t w, int32_t h);
    void setProjection(const MatrixF& proj);
    void setView(const MatrixF& view);
    void setModel(const MatrixF& model);
    const MatrixF& modelMatrix() const;
    const MatrixF& viewMatrix() const { return view; }
    const MatrixF& projectionMatrix() const { return projection; }
    void setCamera(const Point3F& pos, const Point3F& target, const Point3F& up);
    void setDynamicLights(const std::vector<DynamicPointLight>& lights);
    void clearDynamicLights();
    // Establish the state shared by transparent world effects. This is an
    // explicit pass boundary rather than relying on the previous draw call.
    void beginTransparentPass();
    void endTransparentPass();

    void drawMesh(MeshData& mesh, const MatrixF& transform);
    void drawLine(const Point3F& a, const Point3F& b, const ColorF& color);
    void drawLineStrip(const std::vector<Point3F>& points, const ColorF& color);
    void drawBox(const Box3F& box, const ColorF& color);
    void drawFilledQuad(float width, float depth);
    void drawRectFill(const Point3F& a, const Point3F& b, const ColorF& color);
    void drawSprite(const Point3F& pos, float size, const ColorF& color,
                    uint32_t texture = 0, bool additive = false, float angle = 0.0f);
    // V12 oriented particle: U along `direction`, V along
    // cross(camera -> pos, direction); nothing for a zero direction.
    void drawVelocitySprite(const Point3F& pos, float size, const ColorF& color,
                            const Point3F& direction, uint32_t texture = 0, bool additive = false);
    void drawOrientedSprite(const Point3F& pos, float size, const ColorF& color,
                            const Point3F& direction, float angle = 0.0f,
                            uint32_t texture = 0, bool additive = false);
    void drawOrientedSpriteRect(const Point3F& pos, float width, float height, const ColorF& color,
                                const Point3F& direction, float angle, uint32_t texture,
                                float u0, float v0, float u1, float v1, bool additive = false,
                                const Point3F* upAxis = nullptr);
    void drawTexturedQuad(const Point3F& a, const Point3F& b, const Point3F& c,
                          const Point3F& d, uint32_t texture,
                          const ColorF& tint, float u0 = 0.0f, float v0 = 0.0f,
                          float u1 = 1.0f, float v1 = 1.0f, bool additive = true);
    // One textured triangle with a colour per vertex.
    void drawTexturedTriangle(const Point3F p[3], const float uv[3][2], const ColorF colors[3],
                              uint32_t texture, bool additive = true);
    // As drawTexturedQuad, with a colour per corner (a, b, c, d).
    void drawTexturedQuadColors(const Point3F& a, const Point3F& b, const Point3F& c,
                                const Point3F& d, uint32_t texture, const ColorF colors[4],
                                float u0, float v0, float u1, float v1, bool additive = true);
    void drawShockwaveRing(const Point3F& center, float radius, float width,
                           float height, int segments, uint32_t texture,
                           const ColorF& color, float texWrap = 1.0f,
                           bool additive = true, bool renderBottom = false,
                           const Point3F& normal = {0, 1, 0});
    void drawTexturedRect(const Point3F& a, const Point3F& b, uint32_t texture);
    void drawTexturedRectUV(const Point3F& a, const Point3F& b, uint32_t texture, float u0, float v0, float u1, float v1, const ColorF* tint = nullptr);
    void flushSpriteBatch();

    Texture* loadTexture(const char* path, bool clampToEdge = false);
    void clearMissingTextureCache();
    // Options > Textures: re-upload cached game textures with the current compression
    // preference and apply the anisotropy slider to every cached texture.
    void reloadTextureCache();
    // Max anisotropy for $pref::OpenGL::anisotropy (0..1 slider -> 1x..hardware max); 1 if unsupported.
    static float textureAnisotropy();
    // Resolve a direct texture or an existing IFL into renderable frames.
    // Durations are in seconds and are empty when the asset has no timing.
    bool loadTextureFrames(const char* path, std::vector<uint32_t>& frames,
                           std::vector<float>& durations);
    std::string resolvedTextureAssetPath(uint32_t textureId) const;
    bool resolveTextureFrames(const char* path, std::vector<uint32_t>& frames,
                           std::vector<float>& durations);
    Shader* loadShader(const char* vertPath, const char* fragPath);
    void addShader(Shader* shader);
    void addTexture(Texture* tex);

    Font* getFont() { return defaultFont; }
    Font* getFont(const char* name, int size);
    void addFont(Font* font);
    void setFontScale(float scale);
    void renderText(const char* text, float x, float y, const ColorF& color, float scale = 1.0f);

    TerrainBlock* getTerrain() { return terrain; }
    Sky* getSky() { return sky; }
    bool isInitialized() const { return initialized; }

    RenderConfig& config() { return cfg; }
    static constexpr int maxDynamicLights() { return MAX_DYNAMIC_LIGHTS; }
    void onResize(int32_t w, int32_t h);
    bool screenshot(const char* path);
    // Console screenshots are taken just before the next buffer swap, when
    // the back buffer holds the finished frame.
    void queueScreenshot(const std::string& path) { pendingScreenshots.push_back(path); }
    std::function<void(const std::string&)> onScreenshotSaved; // called with the path after a queued shot is written
    void flushQueuedScreenshots();
    std::vector<std::string> pendingScreenshots;
    bool screenshot(const char* path, const char* metaData);
    // Shadow mapping
    bool initShadowMap(int32_t size = 2048);
    void beginShadowPass(const Point3F& lightDir, const Point3F& sceneCenter, float sceneRadius);
    void endShadowPass();
    const MatrixF& shadowMatrix() const { return shadowBiasVP; }
    const MatrixF& lightViewProj() const { return shadowVP; }
    bool shadowEnabled() const { return shadowSize > 0; }
    /// Tab-separated "VENDOR\RENDERER\VERSION\EXTENSIONS" for getVideoDriverInfo()
    /// (populated on the first successful video init).
    const std::string& gpuDriverInfo() const { return gpuInfo; }
    /// True while a valid shadow map is bound for the main pass (set by game.cpp
    /// before the world render, cleared outside gameplay). DTSShape::render uses
    /// this to decide whether shapes should sample the shadow map.
    bool shadowsActive = false;
    /// While set, DTS shapes append their mesh draws here (the object
    /// being drawn: its shadow silhouette and shocklance zap).
    std::vector<ShadowCaptureDraw>* shadowCapture = nullptr;
    /// The 3D scene camera's view-projection (setCamera), for HUD controls
    /// that project world points after the 2D pass has replaced the matrices.
    MatrixF sceneViewProjection;
    bool hasSceneCamera = false;
    uint32_t shadowDepthTex = 0;

    Font* defaultFont{};
    TerrainBlock* terrain{};
    Sky* sky{};
    Shader* defaultShader{};
    Shader* currentShader{};
    MatrixF projection;
    MatrixF view;
    Point3F cameraPos;
    Point3F cameraTarget;
    Point3F sunDir{0.5f, 0.8f, 0.6f};
    std::string gpuInfo;
    std::vector<DynamicPointLight> dynamicLights;
    Texture* lightFalloffTexture = nullptr;

    // Stats
    struct Stats {
        int32_t drawCalls = 0;
        int32_t triangles = 0;
        int32_t textures = 0;
    } stats;

private:
    struct Impl;
    Impl* impl;
    RenderConfig cfg;
    bool initialized = false;

    // Shadow mapping internals
    int32_t shadowSize = 0;
    uint32_t shadowFbo = 0;
    MatrixF shadowVP;           // light's view-projection
    MatrixF shadowBiasVP;       // bias * lightVP (world -> shadow UV)
    MatrixF shadowBiasMatrix;   // bias for NDC -> UV

    // Font cache
    std::unordered_map<std::string, Font*> fontCache;

    void initSpriteVAO();
    void spriteBatchAdd(float* verts, uint32_t texId, bool additive = false);
    void spriteBatchFlush();

    // Sprite batch accumulator
    std::vector<float> spriteBatchBuf;
    uint32_t spriteBatchTex = UINT32_MAX;
    bool spriteBatchAdditive = false;
    bool spriteBatchDepthTest = true;
    bool spriteBatchDepthWrite = true;
    bool spriteBatchBlend = true;
    int spriteBatchCount = 0;
    static constexpr int SPRITE_BATCH_MAX = 512; // max rects per batch
    static constexpr int MAX_DYNAMIC_LIGHTS = 8;

    // Persistent 2D sprite/line rendering (created once to avoid per-frame glGen/glDelete)
    uint32_t spriteVAO = 0, spriteVBO = 0, spriteEBO = 0;
    uint32_t lineVAO = 0, lineVBO = 0;
};
