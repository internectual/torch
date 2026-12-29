#pragma once
#include "game/observer_camera_pose.h"
#include "core/math.h"
#include "core/input_parity.h"
#include "audio/audio_system.h"
#include "audio/gsm_codec.h"
#include "render/renderer.h"
#include "game/collision.h"
#include "game/shape_lighting.h"
#include "game/weapon.h"
#include "net/network.h"
#include "game/demo.h"
#include "game/mission_parser.h"
#include "game/death_respawn.h"
#include "game/mission_rules.h"
#include "game/trigger.h"
#include "game/hud.h"
#include "game/hud_parity.h"
#include "game/water_parity.h"
#include "game/debris_physics.h"
#include <vector>
#include <array>
#include <limits>
#include <algorithm>
#include <string>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <map>

class Menu;
struct ScriptMissionObject;
struct ClientMoveIn;
class Game;

struct GameConfig {
    std::string playerName = "Player";
    std::string serverHost = "localhost";
    uint16_t serverPort = T2Protocol::DEFAULT_PORT;
    bool online = false;
    bool dedicated = false;
    // Native defaults; these remain configurable for local movement profiles.
    float moveSpeed = 15.0f;
    float jumpSpeed = 10.0f;
    float jetSpeed = 35.0f;
};

class Player {
public:
    Player();
    ~Player();

    enum AnimState { Stand, Run, Jump, Jet, Death };

    void update(float dt);
    void render();

    Point3F position() const { return pos; }
    Point3F rotation() const { return rot; }
    Point3F velocity() const { return vel; }

    void setPosition(const Point3F& p) {
        if (std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z)) pos = p;
    }
    void setRotation(const Point3F& r) {
        if (!std::isfinite(r.x) || !std::isfinite(r.y) || !std::isfinite(r.z)) return;
        rot = r;
        rot.x = clampCameraPitch(rot.x);
    }
    void setEnergy(float e) {
        if (std::isfinite(e)) eng = std::clamp(e, 0.0f, maxEng);
    }
    void setRepairRate(float rate) {
        if (std::isfinite(rate)) repairRate = std::clamp(rate, 0.0f, 100.0f);
    }
    void setVelocity(const Point3F& v) {
        if (std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z)) vel = v;
    }
    void setOnGround(bool g) { onGround = g; }

    void applyMove(const Point3F& move, bool jump, bool jet, float dt = 1.0f / 60.0f);
    void applyDamage(float amount);
    void respawn();
    void setHealth(float value) {
        if (std::isfinite(value)) hp = std::clamp(value, 0.0f, maxHp);
    }

    float health() const { return hp; }
    float maxHealth() const { return maxHp; }
    void setMaxHealth(float value) {
        if (!std::isfinite(value) || value <= 0.0f) return;
        maxHp = value;
        hp = std::clamp(hp, 0.0f, maxHp);
    }
    float energy() const { return eng; }
    float maxEnergy() const { return maxEng; }
    void setMaxEnergy(float value) {
        if (!std::isfinite(value) || value <= 0.0f) return;
        maxEng = value;
        eng = std::clamp(eng, 0.0f, maxEng);
    }
    float getRepairRate() const { return repairRate; }
    float heat() const { return heatLevel; }
    float armor() const { return arm; }
    int team() const { return teamId; }
    void setTeam(int team) { teamId = team; }
    void setHeat(float value) {
        if (std::isfinite(value)) heatLevel = std::clamp(value, 0.0f, 100.0f);
    }
    bool isDead() const { return hp <= 0; }
    bool isOnGround() const { return onGround; }
    bool jumpWasDown() const { return jumpHeld; }
    void setJumpWasDown(bool value) { jumpHeld = value; }
    float jumpDelay() const { return jumpCooldown; }
    void setJumpDelay(float value) {
        if (std::isfinite(value)) jumpCooldown = std::max(0.0f, value);
    }
    AnimState animState() const { return anim; }

    // Camera
    Point3F cameraPos() const;
    Point3F cameraTarget() const;

    // Weapons
    void selectWeapon(int32_t idx);
    void fireWeapon(bool alt);
    int32_t currentWeapon() const { return curWeapon; }
    const Weapon& weapon(int32_t idx) const { return weapons[idx]; }
    Weapon& weapon(int32_t idx) { return weapons[idx]; }
    int32_t weaponCount() const { return (int32_t)weapons.size(); }
    void weaponCycle(int32_t dir);
    void updateWeaponHud();

    // HUD state
    int32_t kills = 0;
    int32_t deaths = 0;
    float score = 0.0f;
    void recordKill() { ++kills; score += 1.0f; }

    // Animation
    void updateAnimation(float dt, bool jetting);

    // Player model
    DTSShape modelShape;
    bool modelLoaded = false;
    DTSShape weaponShape;
    bool weaponLoaded = false;

private:
    Point3F pos{0, 5, 0};
    Point3F rot{0, 0, 0};
    Point3F vel{0, 0, 0};
    float hp = 100.0f;
    float maxHp = 100.0f;
    float eng = 100.0f;
    float maxEng = 100.0f;
    float repairRate = 0.0f;
    float heatLevel = 0.0f;
    float arm = 0.0f;
    int teamId = 1;
    bool onGround = true;
    bool jumpHeld = false;
    float jumpCooldown = 0.0f;
    float eyeHeight = 1.5f;
    float radius = 0.5f;
    AnimState anim = Stand;
    float animTime = 0;

    // Weapons
    std::vector<Weapon> weapons;
    int32_t curWeapon = 0;
    float fireCooldown = 0;
    float weaponAnimTime = 0;
    bool modelLoadAttempted = false;

    void loadModel();
    void loadWeaponModel();
};

namespace GroundCover { class Pass; }

class World {
public:
    struct PhysicalZoneEffect {
        float velocityMod = 1.0f;
        float gravityMod = 1.0f;
        Point3F appliedForce{};
    };

    World();
    ~World();

    bool load(const char* mapName);
    // The world from mission objects (a parsed .mis or demo scene ghosts).
    bool loadObjects(const char* mapName, const std::string& misPath, std::vector<MisObject> objects);
    // While a demo world loads: the recording's datablocks, which objects
    // carrying a "datablockid" resolve against instead of script datablocks.
    const std::map<uint32_t, ParsedDataBlock>* sceneDataBlocks = nullptr;
    bool isLoaded() const { return loaded; }
    // Terrain-only load (no shapes/materials) — safe for headless dedicated servers
    // that only need authoritative ground heights for collision.
    bool loadTerrain(const char* mapName);
    void cleanupMission();
    void update(float dt);
    void render(const Point3F& cameraPos, float dt = 1.0f / 60.0f);
    // GuiCommanderMap::renderWorld's scene pass: terrain, interiors and
    // water only, unfogged, through the current view and projection.
    void renderCommanderScene(const Point3F& cameraPos) {
        commanderPass = true;
        render(cameraPos, 0.0f);
        commanderPass = false;
    }
    void updateRendererLights(Renderer& renderer) const;

    TerrainBlock* terrain() { return &terrainBlock; }
    Sky* sky() { return &skyBox; }
    const Point3F& spawnPoint() const { return playerSpawn; }
    float waterLevel() const {
        // Zero is a useful no-water default, but it must not also mask a
        // legitimate WaterBlock surface below the world origin.
        float level = 0.0f;
        bool found = false;
        for (const auto& body : waterBodies) {
            if (!waterBodyCanAffectSurface(body.active, body.liquidType)) continue;
            level = found ? std::max(level, body.level) : body.level;
            found = true;
        }
        return found ? level : 0.0f;
    }
    Point3F spawnPointForTeam(int teamId) const;
    bool setWaterLevel(const std::string& target, float level);
    bool setWaterType(const std::string& target, int type);
    bool setWaterOpacity(const std::string& target, float opacity);
    bool setWaterColor(const std::string& target, const ColorF& color);
    bool setSkyColor(const ColorF& color);
    bool setSkyMaterialList(const std::string& materialList);
    // Re-read the cube faces from the current material list and apply
    // useSkyTextures to the live sky (the Sky.materialList / useSkyTextures
    // render-modifier refresh). False when the faces cannot be resolved.
    bool refreshSky(bool useSkyTextures);
    bool setSunDirection(const Point3F& direction);
    // Projected-shadow receivers: terrain and interior triangles inside
    // [lo, hi] that face `lightDir` (normal . lightDir < -0.05).
    void shadowReceiversInBox(const Point3F& lo, const Point3F& hi, const Point3F& lightDir,
                              std::vector<Point3F>& out) const;
    bool setSunColor(const ColorF& color);
    bool setSunAmbient(const ColorF& color);
    bool setFogTransition(float duration, float distance, const ColorF* color = nullptr);
    bool isUnderwater(const Point3F& camera) const {
        for (const auto& body : waterBodies) {
            if (!body.active)
                continue;
            if (!waterBodyContainsHorizontal(camera.x, camera.z, body.originX,
                                             body.originZ, body.sizeX, body.sizeY))
                continue;
            // Non-water liquid types (lava/quicksand) can overlap a normal
            // WaterBlock. They must not hide the underwater filter from a
            // lower water volume merely because their surface is higher.
            if (activeWaterBodySubmergesCamera(body.active, camera.y, body.level,
                                               body.liquidType) &&
                body.liquidType <= 3)
                return true;
        }
        return false;
    }
    PhysicalZoneEffect physicalZoneEffect(const Point3F& position) const;

    // Sun lighting from mission (public for demo playback override)
    Point3F sunLightDir{0.5f, 0.8f, 0.6f};
    ColorF sunColor{1, 1, 1, 1};
    ColorF sunAmbient{0.3f, 0.3f, 0.4f, 1.0f}; // scene ambient light (from Sun.ambient)
    float sunFlareScale = 0.7f, sunFlareIntensity = 1.0f;
    float sunFlareFrontSize = 300.0f, sunFlareBackSize = 450.0f;
    ColorF sunFlareColor{1, 1, 1, 1};
    bool sunLightDirUsed = false;
    bool sunColorUsed = false;

    // Fog from mission
    struct FogParams {
        bool enabled = true;
        ColorF color{0.75f, 0.8f, 0.85f, 1.0f};
        float density = 0.0015f;
        float distance = 666.0f;
        bool transitioning = false;
        float transitionElapsed = 0.0f;
        float transitionDuration = 0.0f;
        float transitionStartDensity = 0.0f;
        float transitionTargetDensity = 0.0f;
        ColorF transitionStartColor{0, 0, 0, 1};
        ColorF transitionTargetColor{0, 0, 0, 1};
    };
    FogParams fog;
    float visibleDistance = 1000.0f;
    struct FogVolume {
        float visibleDistance = 0.0f;
        float minHeight = 0.0f;
        float maxHeight = 0.0f;
        float percentage = 1.0f;
    };
    std::vector<FogVolume> fogVolumes;

    // Sky material list
    std::string skyMaterialList;

    // Mission area bounding box (from MissionArea object in .mis)
    struct MissionAreaParams {
        bool valid = false;
        float x, z, width, height;
    };
    MissionAreaParams missionArea;

    struct ObserverCamera {
        Point3F pos;
        Point3F axis;
        float angleDeg = 0;
    };

    // Datablock InstanceName -> shapeFile path (from .cs scripts + inline .mis datablock defs)
    std::unordered_map<std::string, std::string> datablockShapes;

    // Object management
    struct WorldObject {
        std::string className;
        bool rotate = false; // Item/ItemData rotate: one turn every 3 s
        bool emap = false;   // its datablock's ShapeBaseData::emap
        int teamId = 0;
        Point3F pos;
        Point3F rot; // raw axis-angle: (axisX, axisY, axisZ, angle) but angle stored in angleDeg
        float rotAngleDeg = 0;
        Point3F scale{1,1,1};
        std::string shapeName;
        std::string skinBase;
        bool visible = true;
        std::string label;
        Point3F labelAnchor;
        bool labelAnchorValid = false;
        DTSShape* shape{};
        int interiorDetailLevel = -1;
        float boundsRadius = 0.0f;
        bool translucent = false;
        std::string mountedShapeName;
        DTSShape* mountedShape{};
        std::array<std::string, 8> mountedImages{};
        bool collidable = true;
        bool tsStatic = false; // a TSStatic (StaticTSObjectType)
        bool forceField = false;
        std::vector<uint32_t> forceFieldFrames;
        std::vector<float> forceFieldFrameDurations;
         ColorF forceFieldColor{1, 1, 1, 1};
         ColorF forceFieldPowerOffColor{0, 0, 0, 1};
         float forceFieldBaseTranslucency = 1.0f;
         float forceFieldPowerOffTranslucency = 0.0f;
         float forceFieldFadeMS = 1000.0f;
         float forceFieldFadePosition = 0.0f;
         float forceFieldUMapping = 1.0f;
        float forceFieldVMapping = 1.0f;
        float forceFieldFramesPerSec = 1.0f;
        float forceFieldScrollSpeed = 0.0f;
        bool forceFieldOpen = false;
        // The demo ghost this object stands for, or -1.
        int ghostIndex = -1;
        int forceFieldStateUpdates = -1;
        std::string animName; // empty = static render; non-empty = play this animation
        ShapeLighting::State shapeLight; // getLightingColor probe state
        // An interior's alarm mode and animated lightmaps (created on demand).
        std::shared_ptr<DIFLightingInstance> interiorLight;
        float animTime = 0;
        int zoneManager = -1;
        int interiorZone = -1;
        std::string audioFileName;
        float audioVolume = 1.0f;
        bool audioIs3D = false;
        bool audioIsLooping = false;
        float audioMinDistance = 1.0f;
        float audioMaxDistance = 100.0f;
        int audioLoopCount = -1;
        int audioMinLoopGap = 0;
        int audioMaxLoopGap = 0;
        bool audioEmitter = false;
        bool missionVolume = false;
        float volumeRadius = 0.0f;
        float physicalVelocityMod = 1.0f;
        float physicalGravityMod = 1.0f;
        Point3F physicalForce{};
        bool physicalActive = true;
        bool itemPickup = false;
        bool itemActive = true;
        std::string objectName;
        TriggerPolyhedron trigger;
        bool triggerVolume = false;
        std::unordered_set<std::string> triggerOccupants;
        bool missionObjective = false;
        std::string objectiveMode;
        std::string objectiveTarget;
        int objectiveTargetId = -1;
        float objectiveWeight = 0.0f;
        bool objectiveOffense = false;
        bool objectiveDefense = false;
        float objectiveWeights[4]{};
    };

    void addObject(const WorldObject& obj);
    void resetTriggerTracking();
    bool setMissionObjectEnabled(const std::string& name, bool enabled);
    bool setMissionObjectHidden(const std::string& name, bool hidden);
    bool setMissionObjectPosition(const std::string& name, const Point3F& position);
    bool getMissionObjectPosition(const std::string& name, Point3F& position) const;
    bool setMissionObjectRotation(const std::string& name, const Point3F& axis, float angleDeg);
    bool getMissionObjectRotation(const std::string& name, Point3F& axis, float& angleDeg) const;
    bool setMissionObjectScale(const std::string& name, const Point3F& scale);
    bool setSceneObjectScale(const std::string& name, const Point3F& scale);
    bool getMissionObjectScale(const std::string& name, Point3F& scale) const;
    bool setMissionObjectDetailLevel(const std::string& name,int detailLevel);
    bool getMissionObjectDetailLevel(const std::string& name,int& detailLevel) const;
    bool setMissionObjectInteriorLight(const std::string& name,const std::string& light,bool active);
    bool setMissionObjectSkinBase(const std::string& name,const std::string& skinBase);
    bool setMissionObjectTransform(const std::string& name, const std::string& transform);
    bool getMissionObjectTransform(const std::string& name, std::string& transform) const;
    bool createMissionObjectCopy(const WorldObject& prototype, ScriptMissionObject record);
    bool mountMissionObjectImage(const std::string& name, const std::string& image, int slot);
    bool unmountMissionObjectImage(const std::string& name, int slot);
    bool getMissionObjectImage(const std::string& name, int slot, std::string& image) const;
    bool deleteMissionObject(const std::string& name);
    const std::vector<WorldObject>& objects() const { return worldObjects; }
    const std::vector<AuthoredMissionObjective>& objectives() const { return missionObjectives; }
    const AuthoredNavigationGraph& navigationGraph() const { return navGraph; }
    const std::vector<ObserverCamera>& observerCameras() const { return cameras; }

    struct SceneState {
        Point3F cameraPosition{};
        MatrixF view;
        MatrixF projection;
        std::vector<std::vector<bool>> interiorVisibleZones;
        std::vector<uint8_t> interiorVisibilityComputed;
    };
    const SceneState& sceneState() const { return currentSceneState; }

    float getHeight(float x, float z) const;
    float getTerrainHeight(float x, float z) const;
    // First static-world contact for client projectile/camera segments (Y-up).
    bool castStaticRay(const Point3F& start, const Point3F& end,
                       ProjectilePhysics::RayHit& hit);
    float getFloorHeight(float x, float y, float z) const;
    bool spawnTransformForTeam(int teamId, Point3F& position, Point3F& rotation) const;
    bool isObjectVisible(const WorldObject& obj, const Point3F& cameraPosition) const;
    bool isPositionVisible(const Point3F& torquePosition, const Point3F& cameraPosition) const;
    const CollisionMesh& collision() const { return interiorCollision; }
    std::vector<Projectile>& projectiles() { return projList; }
    void spawnProjectile(const Projectile& p);

    // Particle system (public for demo playback)
    struct Particle {
        Point3F pos;
        Point3F vel;
        float lifetime;
        float maxLifetime;
        float size;
        ColorF color;
        bool active = false;
    };
    std::vector<Particle> particles;
    void spawnExplosion(const Point3F& pos, const ColorF& color, float radius = 2.0f, int count = 20);
    void spawnExplosionEffect(const Point3F& pos,
                              const V12::DecodedDataBlock* projectileData,
                              const V12::DecodedDataBlock* explosionData,
                              const std::map<uint32_t, ParsedDataBlock>* dataBlocks = nullptr,
                              const Point3F& impactNormal = {0, 1, 0}, int tick = 0,
                              bool endedWithDecal = false);
    // Explosion::onAdd of an ExplosionData at `pos` (Y-up); `depth` counts
    // the explosions that led to this one (sub-explosions, debris).
    void spawnExplosionData(const V12::DecodedDataBlock* explosion, uint32_t explosionId,
                            const Point3F& pos, const std::map<uint32_t, ParsedDataBlock>& dataBlocks,
                            const Point3F& impactNormal = {0, 1, 0}, int tick = 0, int depth = 0);
    // ShapeBase::blowUp: the shape's explosion (underwater when submerged) at
    // its world box centre, and its debrisShapeName broken into one debris
    // piece per visible object. `damageDir` is Y-up.
    void blowUpShape(const V12::DecodedDataBlock& shapeData, DTSShape* shape, const MatrixF& renderModel,
                     const Point3F& damageDir, const std::map<uint32_t, ParsedDataBlock>& dataBlocks, int tick);
    void spawnSplashEffect(const Point3F& pos, const V12::DecodedDataBlock& splash,
                           const std::map<uint32_t, ParsedDataBlock>& dataBlocks);
    void spawnTrail(const Point3F& pos, const ColorF& color, float size = 0.2f);
    void updateParticles(float dt);
    void renderParticles();
    Point3F cameraShakeOffset(const Point3F& cameraPosition) const;
    void clearEffects();
    // A mission emitter (ParticleEmissionDummy) at `pos` along `axis` (Y-up).
    void addSceneEmitter(const Point3F& pos, const Point3F& axis,
                         const V12::DecodedDataBlock::ParticleEmitterData& emitter,
                         const V12::DecodedDataBlock::ParticleData& particle);
    // Player::updateActionThread footstep effects (Y-up): a burst of
    // `count` particles within `radius` coloured by the terrain's puff
    // colours, and a footprint decal facing `forward`.
    void addFootPuff(const Point3F& pos, uint32_t emitterRef, float radius, int count,
                     const ColorF colors[2], const std::map<uint32_t, ParsedDataBlock>& dataBlocks);
    void addFootprint(const Point3F& pos, const Point3F& normal, const Point3F& forward, uint32_t decalRef,
                      const std::map<uint32_t, ParsedDataBlock>& dataBlocks);
    // A Lightning object from mission-file fields (get returns "" if unset).
    void addSceneLightning(const std::function<std::string(const char*)>& get);
    void syncForceFieldGhost(int ghostIndex, int state, uint32_t position, int updates);
    // InteriorInstance alarm state from a demo ghost's AlarmMask.
    void syncInteriorAlarmGhost(int ghostIndex, bool alarm);
    // Player::updateWorkingCollisionSet's world polygons in a Torque-space
    // box: terrain, interiors, TSStatic shapes and closed force fields,
    // facing free space.
    // `passes` tells which closed force fields let the mover through.
    void playerTrianglesInBox(const Point3F& min, const Point3F& max,
                              std::vector<PlayerPrediction::Triangle>& out,
                              const std::function<bool(const WorldObject&)>& passes = {}) const;
    // A world object's model matrix as drawn (Y-up, shape frame included).
    MatrixF objectRenderModel(const WorldObject& object) const;
    // The highest liquid surface (Torque z) over a Torque XY, or NaN.
    float waterSurfaceAt(float x, float y) const;
    void setScenePrecipitation(const std::function<std::string(const char*)>& get,
                               const std::function<std::string(const char*)>& data);
    void beginProjectileTrailSync();
    void syncProjectileTrail(int ownerId, const Point3F& pos, const Point3F& velocity,
                             const V12::DecodedDataBlock* projectileData,
                             const std::map<uint32_t, ParsedDataBlock>* dataBlocks);
    void endProjectileTrailSync();
    // Keep a ParticleEmitterData emitting at a moving node this frame.
    bool syncNodeEmitter(int64_t key, uint32_t emitterRef, const Point3F& pos,
                         const Point3F& velocity, const Point3F& axis,
                         const std::map<uint32_t, ParsedDataBlock>& dataBlocks,
                         float emitScale = 1.0f);
    void removeProjectileTrail(int ownerId);

private:
    bool commanderPass = false;
    TerrainBlock terrainBlock;
    std::unique_ptr<GroundCover::Pass> groundCover;
    uint32_t groundCoverSeed = 0;
    Sky skyBox;
    CollisionMesh interiorCollision;

    // Interior render triangles for the shape lighting probe: each keeps its
    // lightmap UVs so the floor colour under a roof can be sampled.
    struct LightProbeTriangle {
        Point2F uv[3];
        uint32_t lightmap = 0; // GL texture id, 0 = no lighting data
        uint32_t alarmLightmap = 0; // the same in alarm mode
        int object = -1; // the interior's worldObjects index
        bool outsideVisible = false;
    };
    std::vector<CollisionTri> lightProbeTris;
    std::vector<LightProbeTriangle> lightProbeInfo;
    CollisionGrid lightProbeGrid;
    struct LightmapPixels { int width = 0, height = 0; std::vector<uint8_t> rgba; };
    std::unordered_map<uint32_t, LightmapPixels> lightmapPixelCache;
    bool sampleInteriorLight(int triangle, const Point3F& point, ShapeLighting::Color& out);
    // Bumped when an interior changes lighting mode: shapes probe again.
    uint32_t interiorLightingVersion = 0;
    DIFLightingInstance& interiorLighting(WorldObject& object);
public:
    // SceneObject::getLightingColor for a shape centred at `center` (Y-up
    // world). Returns false when a roof has no floor beneath it, leaving
    // the previous result standing.
    bool probeShapeLighting(const Point3F& center, int& mode, ShapeLighting::Color& color);
    // Probe if moved, slew, and store the result on the shape for its next
    // render. `renderModel` places the shape in the world.
    void applyShapeLighting(DTSShape& shape, ShapeLighting::State& state,
                            const MatrixF& renderModel, float dtMs);
private:
    std::vector<WorldObject> worldObjects;
    // TSStatic Collision-N hulls (Torque space), built on first use.
    struct StaticObjectHull {
        const DTSShape* shape = nullptr;
        Point3F lo{}, hi{};
        std::vector<PlayerPrediction::Triangle> tris;
    };
    mutable std::vector<StaticObjectHull> tsStaticHulls;
    mutable size_t tsStaticHullObjects = SIZE_MAX;
    // SpawnSphere rotation is per team. A respawn by the opposing team must
    // not change which authored start this team receives next.
    mutable std::unordered_map<int, size_t> spawnCursors;
    std::vector<AuthoredMissionObjective> missionObjectives;
    AuthoredNavigationGraph navGraph;
    mutable SceneState currentSceneState;
    std::vector<ObserverCamera> cameras;
    std::vector<DTSShape> shapes;
    std::vector<Projectile> projList;

    // Temp explosion struct for API compatibility
    struct Explosion {
        Point3F pos;
        float lifetime;
        float maxLifetime;
        float radius;
        ColorF color;
        std::vector<size_t> damagedBots;
    };
    std::vector<Explosion> explosions;

    struct EffectParticle {
        Point3F pos{}, vel{}, acc{};
        Point3F orientDir{0, 1, 0};
        float age = 0.0f;
        float lifetime = 1.0f;
        float spin = 0.0f;
        float spinSpeed = 0.0f;
        float size = 1.0f;
        float initialAdvance = -1.0f;
        uint32_t texture = UINT32_MAX;
        size_t textureIndex = 0;
        bool additive = true;
        ColorF color{1, 1, 1, 1};
        bool active = true;
    };
    struct EffectEmitter {
        Point3F pos{};
        // Where the emitter was at the previous update: ParticleEmitter::emitParticles(start, end)
        // places each particle due this frame along start -> end by its emission time.
        Point3F lastEmitPos{};
        bool hasLastEmitPos = false;
        V12::DecodedDataBlock::ParticleEmitterData emitter;
        V12::DecodedDataBlock::ParticleData particle;
        std::vector<EffectParticle> particles;
        float age = 0.0f;
        float delay = 0.0f;
        float nextEmission = 0.0f;
        float lifetime = 0.0f;
        int burstCount = 0;
        uint32_t texture = UINT32_MAX;
        bool burst = false;
        int ownerId = -1;
        bool projectileTrail = false;
        Point3F ownerVelocity{};
        Point3F axis{0, 1, 0};
        uint64_t trailGeneration = 0;
        // Node emitters (jet nozzles) keyed by owner; once no longer synced
        // they stop emitting and are removed when their particles are gone.
        bool nodeEmitter = false;
        int64_t nodeKey = -1;
        // A Debris piece's emitter (Debris::updateEmitters) follows its
        // owner and stops when the piece is deleted.
        uint64_t debrisOwner = 0;
        int debrisSlot = -1;
        bool stopped = false;
        float emitScale = 1.0f; // node emitters: share of the frame they emit over
        // ParticleEmitter::emitParticles(centre, normal, radius, ..., count):
        // a burst placed in a half box of `radialRadius` about the normal,
        // each particle ejected along its own offset. Negative: not radial.
        float radialRadius = -1.0f;
        Point3F radialNormal{0, 1, 0};
        std::vector<uint32_t> textures;
        std::vector<float> textureDurations;
    };
    std::vector<EffectEmitter> effectEmitters;
    uint64_t trailGeneration = 0;
    struct EffectShockwave {
        Point3F pos{};
        V12::DecodedDataBlock::ShockwaveData data;
        float age = 0.0f;
        float radius = 0.0f;
        float velocity = 0.0f;
        float lifetime = 0.0f;
        uint32_t texture = UINT32_MAX;
        uint32_t mapTexture = UINT32_MAX;
        bool drawMapTexture = false;
    };
    std::vector<EffectShockwave> effectShockwaves;

    struct EffectDebris {
        DebrisPhysics::Body body;
        V12::DecodedDataBlock::DebrisData data;
        uint64_t id = 0;             // owner key of its emitters
        float delay = 0.0f;          // until Debris::onAdd (the explosion's explode)
        float tickTime = 0.0f;       // into the current 32 ms tick
        int shapeIndex = -1;         // debrisShapes
        int partObject = -1;         // a broken shape's object (TSPartInstance), else -1
        MatrixF orientation;         // world rotation at launch (Y-up)
        int depth = 0;               // explosions that led to this piece
        const std::map<uint32_t, ParsedDataBlock>* dataBlocks = nullptr;
        bool active = true;
    };
    std::vector<EffectDebris> effectDebris;
    uint64_t nextDebrisId = 0;
    // Debris::onAdd for one piece launched at `pos` with `vel` (Y-up).
    void launchDebris(const V12::DecodedDataBlock::DebrisData& data, const Point3F& pos, const Point3F& vel,
                      int shapeIndex, int partObject, float partRadius, const MatrixF& orientation,
                      float delay, int depth, const std::map<uint32_t, ParsedDataBlock>& dataBlocks,
                      TimelineRandom& random);
    int debrisShapeFor(const std::string& shapeName);
    std::vector<DTSShape> debrisShapes;
    std::unordered_map<std::string, int> debrisShapeIndex; // path -> debrisShapes index (-1: failed)

    // ExplosionData dtsFileName: the explosion's own animated shape.
    struct EffectExplosionShape {
        Point3F pos{};
        int shapeIndex = -1;
        int ambientIndex = -1;
        float age = 0.0f;
        float delay = 0.0f;
        float lifetime = 1.0f;
        float playSpeed = 1.0f;
        float roll = 0.0f;
        bool faceViewer = false;
        std::vector<float> times;
        std::vector<std::array<float, 3>> sizes;
        bool active = true;
    };
    std::vector<EffectExplosionShape> effectExplosionShapes;
    std::vector<DTSShape> explosionShapes;
    std::unordered_map<std::string, int> explosionShapeIndex;

    struct EffectLightning {
        Point3F pos{};
        Point3F scale{1, 1, 1};
        MatrixF rotation;
        float strikeWidth = 1.0f;
        float strikesPerMinute = 0.0f;
        float chanceToHitTarget = 0.0f;
        float strikeRadius = 0.0f;
        float boltStartRadius = 0.0f;
        uint32_t randomSeed = 0x6d2b79f5u;
        uint32_t texture = UINT32_MAX;
        ColorF color{1, 1, 1, 1};
        ColorF fadeColor{1, 1, 1, 1};
        float age = 0.0f;
        float nextStrike = 0.0f;
        Point3F start{}, end{};
        float life = 0.0f;
        float visualAge = -1.0f;
        bool enabled = true;
    };
    std::vector<EffectLightning> effectLightnings;
    bool lightningEnabled = true;
    struct WeatherFlash {
        Point3F origin{};
        ColorF color{1, 1, 1, 1};
        float started = -1.0f;
        float radius = 180.0f;
    };
    WeatherFlash weatherFlash;
    float weatherSnowCover = -1.0f;
    bool scriptedWeatherFlashPending = false;

    struct EffectLight {
        Point3F pos{};
        ColorF color{1.0f, 0.72f, 0.28f, 1.0f};
        float age = 0.0f;
        float delay = 0.0f;
        float lifetime = 0.0f;
        float radius = 0.0f;
    };
    std::vector<EffectLight> effectLights;

    struct EffectCameraShake {
        Point3F pos{};
        std::array<float, 3> frequency{};
        std::array<float, 3> amplitude{};
        float age = 0.0f;
        float delay = 0.0f;
        float duration = 0.0f;
        float radius = 0.0f;
        float falloff = 1.0f;
    };
    std::vector<EffectCameraShake> effectCameraShakes;

    struct EffectDecal {
        Point3F pos{};
        Point3F normal{0, 1, 0};
        // The decal's in-plane up axis: DecalManager::addDecal's direction
        // for footprints, else the fixed decal basis.
        Point3F up{};
        V12::DecodedDataBlock::DecalData data;
        float age = 0.0f;
        float lifetime = 1.0f;
        float size = 1.0f;
        float sizeX = 1.0f;
        float sizeY = 1.0f;
        float angle = 0.0f;
        uint32_t texture = UINT32_MAX;
        std::vector<uint32_t> textures;
        std::vector<float> textureDurations;
        uint32_t frameSeed = 0;
        uint32_t sourceRef = 0;
    };
    std::vector<EffectDecal> effectDecals;

    struct ItemPickup {
        Point3F pos;
        enum Type { Health, Energy, Ammo } type;
         float respawnTimer = 0.0f;
         float amount = 25.0f;
          // Match the native Item datablock fallback when no script
          // datablock can be resolved during mission loading.
          float respawnDelay = 20.0f;
         int worldObjectIndex = -1;
         bool enabled = true;
         bool active = true;
    };
    std::vector<ItemPickup> items;

    Point3F playerSpawn{0, 5, 0};
    bool loaded = false;

public:
    // Precipitation system
    struct PrecipitationDrop {
        Point3F pos;
        Point3F vel;
        bool active = false;
        int cell = 0; // 4x4 atlas cell (Precipitation::setupTexCoords)
    };
    struct PrecipitationState {
        int type = 0;
        float percentage = 1.0f;
        int numDrops = 1024;
        int configuredDrops = 1024;
        // Keep the authored coverage while the script-level enabled toggle
        // temporarily drives the live percentage to zero.
        float configuredPercentage = 1.0f;
        float boxWidth = 200.0f;
        float boxHeight = 100.0f;
        float dropSize = 0.5f;
        // PrecipitationData sizeX/sizeY; zero uses the square dropSize sprite.
        float sizeX = 0.0f, sizeY = 0.0f;
        float minSpeed = 1.5f;
        float maxSpeed = 2.0f;
        bool followCam = true;
        bool useWind = true;
        Point3F origin{};
        ColorF color{0.8f, 0.85f, 0.9f, 0.4f};
        std::vector<uint32_t> textures;
        std::vector<float> textureDurations;
        float textureAge = 0.0f;
        bool active = false;
        bool visible = true;
        bool storming = false;
        int stormSerial = 0;
        int percentageRevision = 0;
        float stormStartPercentage = 1.0f;
        float stormTargetPercentage = 1.0f;
        float stormDuration = 0.0f;
        float stormElapsed = 0.0f;
        uint32_t randomSeed = 0x4d595df4u;
        std::vector<PrecipitationDrop> drops;
    };
    PrecipitationState precipitation;
    void initPrecipitation(const PrecipitationState& state);
    void updatePrecipitation(float dt, const Point3F& camPos);
    void renderPrecipitation();
    bool setPrecipitation(int type, float percentage);
    bool setPrecipitationEnabled(bool enabled);
    bool setPrecipitationType(int type);
    bool setPrecipitationWind(const Point3F& velocity);
    bool setPrecipitationBox(float width, float height);
    bool setLightningEnabled(bool enabled);
    bool strikeLightning();
    void noteWeatherStrike(Point3F position, ColorF color, float radius, float now);

    // Water rendering
    struct WaterState {
        bool active = false;
        std::string name;
        float level = 0.0f;           // Y position of water surface
        ColorF surfaceColor{0.1f, 0.3f, 0.6f, 0.5f};
        float opacity = 0.5f;
        float waveSpeed = 0.5f;
        float waveMagnitude = 0.15f;
        float size = 2048.0f;         // Coverage area
        float originX = -1024.0f;
        float originZ = -1024.0f;
        float sizeX = 2048.0f;
        float sizeY = 2048.0f;
        int liquidType = 1;           // WaterBlock::eOceanWater
        std::vector<uint32_t> surfaceFrames;
        std::vector<float> surfaceFrameDurations;
        std::string surfaceTexturePath;
        int waterBankPreset = 0; // 0 default, 1 swamp, 2 riverSand, 3 wash
        std::vector<uint32_t> shoreFrames;
        std::vector<float> shoreFrameDurations;
        std::vector<uint32_t> envFrames;
        std::vector<float> envFrameDurations;
        float envIntensity = 0.0f;
        float shoreDepth = 0.0f;
        // The engine fluid (fluid::SetInfo): the block's min corner in fluid
        // space (Torque XY + 1024) and extent, removeWetEdges, and the mesh
        // of the accepted 5x5-vertex blocks, built once the terrain is in.
        float fluidX0 = 0.0f, fluidY0 = 0.0f;
        bool removeWetEdges = true;
        bool wireframe = false;
        bool fluidBuilt = false;
        bool fluidHighRes = false;
        float fluidStep4 = 64.0f;
        uint32_t fluidVao = 0, fluidVbo = 0;
        int fluidVertexCount = 0;
        uint32_t bankVao = 0, bankVbo = 0;
        int bankVertexCount = 0;
        float bankBuiltLevel = std::numeric_limits<float>::quiet_NaN();
        float bankBuiltWaveMagnitude = std::numeric_limits<float>::quiet_NaN();
        int bankBuiltPreset = -1;
        int bankBuiltSectorX = std::numeric_limits<int>::min();
        int bankBuiltSectorZ = std::numeric_limits<int>::min();
    };
    WaterState water;
    std::vector<WaterState> waterBodies;
    std::array<Texture, 7> modernWaterDetailMaps;
    bool modernWaterDetailMapsAttempted = false;
    Shader modernWaterBankShader;
    bool modernWaterBankShaderAttempted = false;
    void renderWater(bool modernLighting = false);
    bool toggleWaterWireframe(const std::string& name);

private:
    // Bots (simple AI targets)
    struct Bot {
        Point3F pos{0, 5, 0};
        Point3F startPos{0, 5, 0};
        float health = 100.0f;
        bool alive = true;
        float respawnTimer = 0;
        DTSShape* shape{};
        float patrolOffset = 0;
        float moveYaw = 0;
        float animTime = 0;
        float lastHitTime = -10.0f; // time of last damage (-10 = never)
    };
public:
    std::vector<Bot> bots;
    void spawnBots(int count);
};

inline float spawnYawFromTorqueRotation(const Point3F& axis, float angleDeg) {
    const Point3F forward = Math::torqueCameraForwardToYUp(
        axis, Math::DEG2RAD(angleDeg));
    return std::atan2(forward.x, forward.z);
}

class Game {
public:
    Game();
    ~Game();

    bool init();
    void shutdown();

    void update(float dt);
    void render(float dt);

    // With sceneObjects, the world is built from them (a demo's scene
    // ghosts) rather than from the mission file.
    void startLocalGame(const char* map = nullptr, std::vector<MisObject>* sceneObjects = nullptr);
    // The world a demo's SceneObject ghosts describe, in mission-file form;
    // empty until its TerrainBlock ghost is in.
    std::vector<MisObject> demoSceneObjects() const;
    // Scene effects a demo's ghosts carry with recorded datablocks (mission
    // emitters, lightning, precipitation, force fields), added once the
    // world is loaded.
    void applyDemoSceneEffects();
    // demoParser->getGhostResets() the demo world was built at.
    int demoWorldGhostResets = -1;
    // Watch a retail server as an anonymous observer.
    void connectToServer(const char* host, uint16_t port, std::string expectedMeshPeer = {});
    bool playDemo(const char* path);
    void stopDemoPlayback();
    // The local client of the in-process retail server (localConnect): the
    // demo pipeline reads the connection's packets as a recording being
    // made. Until the scene ghosts are in, the packets are read here; the
    // world then loads from them and playback continues at the live edge.
    void startLiveClient(class GameConnection& connection);
    bool startVoiceCapture(bool local = false);
    void stopVoiceCapture();
    // Every frame, in menus too: the client's move ticks, and before the
    // world the stream's packets.
    void tickLiveClient(float dt);
    // GameConnection::getNextMove: one move per whole tick on the move clock, built from the
    // input already applied this frame.
    void generateLiveMoves();
    bool liveTrigger[2] = {false, false}; // the latest move's fire / alt-fire, for the own weapon images
    bool isLiveClient() const { return demoLive; }
    bool canStartNativeRecording() const;
    bool startNativeRecording(const std::string& path);
    std::string stopNativeRecording();
    bool isNativeRecording() const;
    // Ghost count and the most common classes, for the network trace.
    std::string ghostSummary() const;
    void syncInterpolationVariables();
    void preloadDemoShapes();
    // Player/Item::unpackUpdate: the connection's round trip in 1/64 s units, capped at the class's
    // maxLatencyTicks variable (0 by default: no compensation).
    int latencyTicks(const char* maxTicksVariable) const;
    void disconnectedCleanup();

    GameConfig& config() { return cfg; }
    const GameConfig& config() const { return cfg; }
    Player& player() { return *pl; }
    const Player& player() const { return *pl; }
    World& world() { return *w; }
    bool hasWorld() const { return w != nullptr; }
    bool deleteMissionObjectIfPresent(const std::string& name);
    bool isTestShapeLoaded() const { return testShapeLoaded; }

    // Mapper mode access
    bool isMapperMode() const { return mapperMode; }
    void setMapperMode(bool m) { mapperMode = m; }
    void setFreeCamPos(const Point3F& p) { freeCamPos = p; }
    void setFreeCamTarget(const Point3F& t) {
        freeCamTarget = t;
        freeCameraAngles(t.x - freeCamPos.x, t.y - freeCamPos.y, t.z - freeCamPos.z,
                         demoPlaying, freeCamRot.z, freeCamRot.x);
    }
    Point3F getFreeCamPos() const { return freeCamPos; }
    Point3F getFreeCamTarget() const { return freeCamTarget; }
    void setFreeCamActive(bool a) { freeCamActive = a; }
    bool isFreeCamActive() const { return freeCamActive; }
    void selectMapperObserverCamera(int index);

    enum State {
        MenuScreen,
        Loading,
        Playing,
        Dead,
        Scoreboard
    };

    State state() const { return gameState; }
    void setState(State s) { gameState = s; }
    Connection* activeConnection() const { return activeConn; }
    void togglePauseGame() { gamePaused = !gamePaused; }
    bool isGamePaused() const { return gamePaused; }

    bool isRunning() const { return gameState != MenuScreen; }
    float gameTime() const { return time; }

    // Input handling
    struct InputMove {
        bool forward{}, backward{}, left{}, right{};
        bool jump{}, jet{}, fire{}, altFire{};
        bool reload{};
        bool freeCam{};
        bool demoPause{}, demoStepFrame{}, demoShowEvents{};
        Point3F lookDelta{};
    };

    void applyInput(const InputMove& input);
    void resetInputState();
    // The one Player/Item gravity (setGravity, GravityEvent).
    void setGravity(float value);
    float getGravity() const;
    // GameConnection::chaseCam: out of first person, the camera trails by
    // size - 1 frames. True when a new queue was made.
    bool setChaseQueueSize(int size);
    // GameConnection::sendLOSTarget: true when the eye's ray hit something.
    bool sendLOSTarget();
    void setTimeScale(float value);
    float getTimeScale() const { return timeScale; }

    uint32_t moveSeq = 0;
    void dispatchClientCommand(const std::vector<std::string>& raw, const std::vector<bool>& tagged);
    // Sees every server command the client receives (name, tag, template,
    // arguments..., tags expanded) before the scripts do. Vision's feed listens here.
    void setCommandTap(std::function<void(const std::vector<std::string>&)> tap) { commandTap = std::move(tap); }
    void resetLiveMissionState();
    void clearMissionAudio();
    void clearProjectileAudio();

    bool isDemoPlaying() const { return demoPlaying; }
    bool hasReplayViewControls() const { return demoPlaying && !demoLive; }
    void toggleReplayFirstPerson();
    float telemetryViewYaw() const { return renderViewYaw(); }
    bool isDemoPaused() const { return demoPaused; }
    bool isDemoFastForward() const { return demoFastForward || demoJetHeld; }
    float getDemoSpeed() const { return isDemoFastForward() ? std::max(demoPlaybackRate, 4.0f) : demoPlaybackRate; }
    bool demoStepFeedback() const { return demoStepFeedbackTime > 0.0f; }
    bool demoFirstPersonCamActive() const { return demoFirstPersonCam; }
    float getDemoTime() const { return demoTime; }
    // panoramaScreenShot(file, count): `count` frames, each turned 0.75 of the
    // field of view from the last about the camera, saved as file-N.png.
    void startPanorama(const std::string& basePath, int count);
    float getDemoTotalTime() const { return demoTotalTime; }
    bool demoHasPosition() const { return demoHasPos; }
    int getControlGhostIndex() const {
        if (demoPlaying) return controlGhostIndex;
        return serverPlayerGhostSynced ? (int)serverPlayerGhostIndex : -1;
    }
    int getSpectateGhostIndex() const { return spectateGhostIndex; }
    // The ghost an observer Camera control object orbits (OrbitObjectMode),
    // or -1: the player whose health and energy the HUD bars follow.
    // Only while the control object is still that Camera: the mode and
    // orbit are kept from its last packet after a respawn.
    int getObservedGhostIndex() const;
    // The world-box centre (Torque space) of the ghost that owns a target.
    bool targetBoxCenter(int targetId, float out[3]) const;
    // The world-box centre (Torque space) of a live ghost as last drawn.
    bool ghostBoxCenter(int ghostIndex, float out[3]) const;
    // Each demo ghost's mount-node frames as last drawn (world, Y-up).
    struct MountFrames { MatrixF frame[32]; uint32_t valid = 0; };
    std::unordered_map<int, MountFrames> demoMountFrames;
    // Point lights registered by demo ghosts (projectiles, items, images)
    // during the last ghost pass.
    std::vector<DynamicPointLight> demoLights;
    // Each demo ghost's animated "eye" node as last drawn (world, Y-up):
    // Player::getEyeTransform's position.
    std::unordered_map<int, Point3F> demoEyePositions;
    // Each demo ghost's camera node ("cam", else "eye") as last drawn.
    std::unordered_map<int, Point3F> demoCamPositions;
    // Each demo ghost's shape frame (model x upOrientation) as last drawn:
    // Player::getRenderEyeTransform's rotation when mounted.
    std::unordered_map<int, MatrixF> demoShapeFrames;
    // The stock PlayGui/NavHud drawn to a texture from the monitor's eye.
    unsigned viewScreenFbo = 0, viewScreenTexture = 0;
    int viewScreenWidth = 0, viewScreenHeight = 0;
    int viewScreenHudGhost = -1;
    void captureViewScreenHud(int ghostIndex);
    int viewScreenFollowedGhost() const;
    // The world from the followed player's eye, rendered by a second Game::render.
    unsigned viewScreenPictureFbo = 0, viewScreenPicture = 0, viewScreenPictureDepth = 0;
    int viewScreenPictureW = 0, viewScreenPictureH = 0;
    bool viewPassActive_ = false;
    Point3F viewPassEye_{}, viewPassTarget_{};  // Torque space
    int viewPassHide_ = -1;
    bool renderViewScreenPicture(int ghostIndex, const Point3F& eyeYUp, const Point3F& aimTorque);
    // The recorder's mHead.z (freelook yaw) and whether it pilots a vehicle.
    float demoHeadZ = 0.0f;
    bool demoPiloting = false;
    // The recording's $firstPerson (initial block, then info blocks).
    bool demoRecordedFirstPerson = true;
    void applyDemoInfoBlock(const DemoBlock& block);
    // One 32 ms client tick of every demo Player ghost's simulation (the
    // recorder's with this Move block's move).
    void tickDemoPlayers(const DemoBlock& moveBlock);
    void refreshStaticShapeHulls(const GhostTracker& tracker);
    bool hasObservedPlayerRunContact(const Vec3& position, float halfX, float halfY,
                                     float runSurfaceAngle) const;
    // Collision-N hulls of static shape ghosts (Torque space), by ghost index.
    struct StaticShapeHull {
        const DTSShape* shape = nullptr;
        MatrixF model;
        // The live threads (sequence, position) the hull is posed by.
        std::vector<std::pair<int, float>> threads;
        // The collision meshes' node transforms in that pose.
        std::vector<MatrixF> collisionNodes;
        Point3F lo{}, hi{};
        std::vector<PlayerPrediction::Triangle> tris;
    };
    std::unordered_map<int, StaticShapeHull> staticShapeHulls;
    PlayerPrediction::Collision demoPlayerCollision;
    float demoLastPlayerTick = 0.0f;
    bool targetFinderOpen() const { return targetFinderShown; }
    void toggleTargetFinder();
    void closeTargetFinder() { targetFinderShown = false; }
    void selectSpectateTarget(int ghostIndex);
    float getDamageFlash() const { return damageFlash; }
    float getWhiteOut() const { return whiteOut; }
    float getInvincibleEffect() const { return invincibleEffect; }
    void setInvincibleMode(float time, float speed);
    // GameConnection::getBlackOut of the connection to the server.
    float getBlackOut() const;
    void recordDamageFlash(float amount);
    bool isUnderwater() const {
        if (!w) return false;
        return w->isUnderwater(demoPlaying ? demoCameraPos : player().cameraPos());
    }
    void toggleDemoPause();
    void pauseDemo();
    void resumeDemo();
    void toggleDemoEvents() { demoShowEvents = !demoShowEvents; }
    bool demoEventsShown() const { return demoShowEvents; }
    bool demoOrbitCamActive() const { return demoOrbitCam; }
    const std::vector<DemoTimedEvent>& getDemoEventLog() const { return demoEventLog; }
    void requestDemoStep(int blocks = 1) {
        demoStepBlocks = std::max(1, blocks);
        demoStepRequest = true;
        demoStepFeedbackTime = 0.75f;
    }
    const std::vector<Point3F>& getDemoPath() const { return demoPath; }
    void setDemoFastForward(bool v) { demoFastForward = v; }
    void setDemoPlaybackSpeed(float speed);
    void resetDemoEvents();
    void resetDemoHud();
    void resetDemoCamera();
    void resetDemoEffects();
    void resetDemoPresentation();
    bool tryLoadDemoMission(const std::string& mission, bool resetParserState = true);
    DemoParser* getDemoParser() const { return demoParser; }
    // Log prefix: "Net" while the parser decodes a live connection.
    const char* demoLogTag() const { return demoParser && demoParser->isLiveStream() ? "Net" : "Demo"; }
    Menu& menu() { return *mMenu; }
    int getDemoBlocksDone() const { return demoBlocksDone; }
    int getDemoBlocksTotal() const { return demoBlocksTotal; }
    // TSShapeConstructor: import each "file.dsq alias" entry from shapes/
    // and build the shape's player action table.
    // Client-side player animation state, advanced once per 32 ms tick.
    void updateDemoPlayerAnimation(float tickTime, bool silent = false);
    void importShapeSequences(DTSShape& shape, const std::string& shapePath,
                              const std::vector<std::string>& sequences);
    DTSShape* getOrLoadDemoShape(const std::string& className, const std::string& skinName = "",
                                 const std::string& datablockInstance = "");

    // Live ghost accessors for HUD/scoreboard
    bool isConnected() const { return activeConn && activeConn->isConnected(); }
    std::vector<int> getLiveGhostIndices() const { return liveGhosts.getAllIndices(); }
    const GhostEntry* getLiveGhost(int idx) const { return liveGhosts.getGhost(idx); }
    // A live datablock's decoded fields, or null.
    const V12::DecodedDataBlock* liveDatablock(uint32_t id) const {
        auto it = nativeDatablocks.find(id);
        return it == nativeDatablocks.end() ? nullptr : &it->second.decoded;
    }
    struct LiveTeamScore {
        int teamId = 0;
        std::string name;
        int score = 0;
        std::string flagStatus = "home";
        std::string flagCarrier;
    };
    const std::map<int, LiveTeamScore>& getLiveTeamScores() const { return liveTeamScores; }
    bool liveMatchStarted() const { return liveMatchStarted_; }
    bool liveMatchEnded() const { return liveMatchEnded_; }
    const std::string& getLiveMissionName() const { return liveMissionName; }
    const std::string& liveMissionDisplayName() const { return liveMissionDisplayName_; }
    const std::string& liveMissionType() const { return liveMissionType_; }
    const std::vector<std::string>& liveLoadInfoLines() const { return liveLoadInfoLines_; }
    size_t getLiveTargetCount() const { return liveTargets.size(); }
    const V12::ServerEvent::TargetInfo* getLiveTarget(uint16_t id) const {
        auto it = liveTargets.find(id);
        return it == liveTargets.end() ? nullptr : &it->second;
    }
     uint32_t getLiveMissionCrc() const { return liveMissionCrc; }

    void setSensorGroupCount(int count) { sensorGroupCount = std::clamp(count, 0, 32); }
    int getSensorGroupCount() const { return sensorGroupCount; }
    void setSensorGroupListenMask(int group, uint32_t mask) {
        sensorGroupListenMasks[group] = mask;
    }
    uint32_t getSensorGroupListenMask(int group) const {
        auto it = sensorGroupListenMasks.find(group);
        return it == sensorGroupListenMasks.end() ? 0xffffffffu : it->second;
    }
    // TargetInfo::VisibleToSensor of a client target, as the game packets
    // toggle it.
    bool isClientTargetVisible(int targetId) const {
        if (demoParser && (demoLive || demoPlaying)) return demoParser->isTargetVisibleToSensor(targetId);
        return targetId >= 0 && targetId < 512 && (liveTargetVisible[targetId >> 5] >> (targetId & 31) & 1u) != 0;
    }
    bool isSensorGroupTargetVisible(int listenerGroup, int targetGroup) const {
        if (!HudParity::sensorGroupInRange(targetGroup, sensorGroupCount)) return false;
        auto it = sensorGroupListenMasks.find(listenerGroup);
        return it == sensorGroupListenMasks.end() ||
            (targetGroup < 32 && (it->second & (uint32_t(1) << targetGroup)) != 0);
    }

     void setSensorGroupColor(int group, uint32_t targetMask, const ColorF& color) {
         sensorGroupColors[{group, targetMask}] = color;
    }
    const ColorF* getSensorGroupColor(int group, uint32_t targetMask = 1) const {
        auto it = sensorGroupColors.find({group, targetMask});
        return it == sensorGroupColors.end() ? nullptr : &it->second;
    }
    void setSensorGroupFriendlyMask(int group, uint32_t mask) { sensorGroupFriendlyMasks[group] = mask; }
    void setTargetFriendlyMask(int group, uint32_t mask) { setSensorGroupFriendlyMask(group, mask); }
    uint32_t getTargetFriendlyMask(int group) const {
        auto it = sensorGroupFriendlyMasks.find(group);
        return it == sensorGroupFriendlyMasks.end() ? 0 : it->second;
    }
    bool isTargetFriendly(int listenerGroup, int targetGroup) const {
        auto mask = sensorGroupFriendlyMasks.find(listenerGroup);
        if (targetGroup >= 0 && targetGroup < 32 && mask != sensorGroupFriendlyMasks.end())
            return (mask->second & (uint32_t(1) << targetGroup)) != 0;
        return pl && targetGroup >= 0 && targetGroup == player().team();
    }

    // Shape viewer mode
    bool shapeViewerActive = false;
    std::vector<std::string> shapeViewerFiles;
    int shapeViewerIndex = 0;
    DTSShape shapeViewerShape;
    float shapeViewerYaw = 0.6f;
    float shapeViewerPitch = 0.25f;
    float shapeViewerAnimTime = 0;
    bool shapeViewerBoundsInit = false;
    Point3F shapeViewerCenter{0,0,0};
    float shapeViewerFitScale = 1.0f;
    bool shapeViewerAutoCycle = false;
    int shapeViewerCycleDelay = 0;
    int shapeViewerFramesRemaining = 0;

    void enterShapeViewer();
    void shapeViewerNext();
    void shapeViewerPrev();
    void shapeViewerLoadCurrent();
    bool isShapeViewerActive() const { return shapeViewerActive; }

private:
    struct VoicePlayback;
    GameConfig cfg;
    Player* pl{};
    World* w{};
    Menu* mMenu{};
    HUD* hud{};
    State gameState = MenuScreen;
    float time = 0;
    float timeScale = 1.0f;
    float deathTimer = 0.0f;
    bool missionRespawn = true;
    std::vector<SoundSource*> emitterSources;
    std::unordered_map<uint64_t, SoundSource*> shapeBaseSoundSources;
    // Per slot: the SoundMask write revision whose sound was last started.
    std::unordered_map<uint64_t, uint32_t> shapeBaseSoundRevisions;
    struct ShieldImpactRenderState { uint32_t revision=0; float startTime=0.0f; };
    std::unordered_map<int,ShieldImpactRenderState> shieldImpactRenderStates;
    std::unordered_map<int, SoundSource*> demoJetSoundSources; // ghost -> looping jetSound
    struct LivePlayerJet {
        SoundSource* source = nullptr;
        int slot = -1;
        uint32_t soundProfile = 0;
        bool seen = false;
        unsigned frames = 0;
    };
    std::unordered_map<uint64_t, LivePlayerJet> livePlayerJets; // ghost lifetime -> current pulse
    void finishLivePlayerJets(bool clearAll = false);
    struct LiveVehicleJet {
        SoundSource* source = nullptr;
        uint32_t soundProfile = 0;
        int slot = -1, thrust = -1, nozzles = 0, trails = 0;
        bool seen = false, boost = false;
    };
    std::unordered_map<uint64_t, LiveVehicleJet> liveVehicleJets;
    void finishLiveVehicleJets(bool clearAll = false);
    std::unordered_map<int, SoundSource*> demoVehicleWakeSoundSources; // ghost -> looping water wake
    std::unordered_map<uint16_t, SoundSource*> projectileSoundSources;
    std::unordered_map<uint64_t, std::unique_ptr<VoicePlayback>> voicePlaybacks;
    struct VoiceCapture {
        TorchGsm::Encoder encoder;
        std::vector<int16_t> pcm;
        uint8_t stream = 0;
        uint8_t sequence = 0;
        size_t samplesCaptured = 0;
        bool local = false;
    } voiceCapture;
    void processVoiceCapture();
    void clearVoicePlaybacks();
    std::unordered_set<uint64_t> demoAudioEventsPlayed;
    InputMove currentInput;
    bool previousFire = false;
    bool previousAltFire = false;
    bool previousReload = false;
    bool freeCamActive = false;
    Point3F freeCamPos{0, 10, 0};
    Point3F freeCamTarget{0, 10, -1};
    Point3F freeCamRot{0, 0, 0};
    bool mapperMode = false;  // -mapper: no player, free-fly camera only
    Connection* activeConn{};

    // Demo playback
    DemoParser* demoParser{};
    std::map<int, DemoParserSnapshot> demoSnapshots;
    // The view (and a Camera control object's position) as it was before the latest move was
    // applied, and that move's tick time: rendering interpolates between the two ticks like
    // Torque's interpolateTick instead of turning in 32 ms steps.
    struct ViewTick {
        float yaw = 0.0f, pitch = 0.0f, headZ = 0.0f;
        Point3F cameraPos{0, 5, 0};
        bool valid = false;
    };
    // The recorder's view at each snapshot, so a seek resumes it.
    struct DemoViewSnapshot {
        int controlGhostIndex = -1;
        float viewYaw = 0.0f, viewPitch = 0.0f;
        bool hasOrientation = false, hasPos = false, authoredCamera = false;
        Point3F cameraPos{}, cameraTarget{};
        float cameraFov = -1.0f;
        int cameraMode = -1, orbitGhost = -1;
        bool recordedFirstPerson = true;
        float headZ = 0.0f;
        bool piloting = false;
        float orbitMinDist = 0.0f, orbitMaxDist = 0.0f;
        Point3F orbitPoint{};
        ViewTick previousTick{};
        float lastViewTick = 0.0f, lastPlayerTick = 0.0f;
        float gravity = -20.0f;
    };
    std::map<int, DemoViewSnapshot> demoViewSnapshots;
    DemoViewSnapshot captureDemoView() const;
    void restoreDemoView(const DemoViewSnapshot& view);
    void applyDemoMotionBlock(const DemoBlock& block, int cursor, bool silent = false);
    DTSShape* resolveDemoGhostShape(GhostEntry& ghost, int index);
    Vec3 demoGhostRenderPosition(GhostEntry& ghost, int index);
    MatrixF demoGhostModel(const GhostEntry& ghost, int index, const DTSShape& shape,
                           const Vec3& pos, bool projectile) const;
    void applyDemoMoveView(const DemoBlock& block);
    void applyDemoPacketView(const PacketData& pd);
    T2Demo::MissionReplacementState demoMissionState;
    bool demoPlaying = false;
    bool demoLive = false;
    int sensorHudPinged = -1, sensorHudJammed = -1; // last values sent to GameConnection::sensorPing/Jammed
    // GameConnection's lock warning, homing warning, target locked and
    // tracking target states, as last sent to their script callbacks.
    bool lockTones[4] = {false, false, false, false};
    void updateLockTones(bool lockWarning, bool homing, bool locked, bool tracking);
    bool liveControlSet = false; // GameConnection::initialControlSet done for this mission
    class GameConnection* liveConnection{};
    std::string liveMissionName;
    float liveMoveClock = 0.0f;
    Point3F liveLookDelta{};
    int livePrevTriggerCount[6]{};
    ClientMoveIn nextLiveMove();
    void clearLiveMoveInput();
    void beginLiveMissionRotation();
    void pumpLiveClient();
    bool startLiveWorld();
    void dispatchLiveLoadingPacket(const PacketData& pd);
    void forwardLiveEvents(const PacketData& pd);
    void answerCrcChallenge(uint32_t seed, uint32_t sequence, bool textures);
    bool gamePaused = false;
    bool demoPaused = false;
    bool demoStepRequest = false;
    int demoStepBlocks = 1;
    bool demoJetHeld = false; // Space key held (fast-forward indicator)
    float demoStepFeedbackTime = 0.0f;
    std::unordered_map<std::string, DTSShape> demoShapeCache;
    DTSShape testShape;
    bool testShapeLoaded = false;
    bool demoFastForward = false;
    float demoPlaybackRate = 1.0f;
    float demoTime = 0;
    float demoTotalTime = 0;
    float demoInterpolationDt = 0;
    int demoPacketsParsed = 0;
    int demoBlocksTotal = 0;
    int demoBlocksDone = 0;
    Point3F demoCameraPos{0, 5, 0};
    Point3F demoCameraTarget{0, 5, -1};
    Point3F demoPrevCameraPos{0, 5, 0};
    Point3F demoPrevCameraTarget{0, 5, -1};
    float demoMoveBlend = 1.0f;
    bool demoHasPos = false;
    bool demoHasOrientation = false;
    float demoViewYaw = 0.0f;
    float demoViewPitch = 0.0f;
    ViewTick demoViewPrevTick;
    float demoLastViewTick = 0.0f;
    float viewBackDelta() const;
    float renderViewYaw() const;
    float renderViewPitch() const;
    float renderHeadZ() const;
    Point3F renderCameraPos() const; // Torque space
    int controlGhostIndex = -1;  // control object ghost index during demo
    int spectateGhostIndex = -1; // spectating a specific ghost (-1 = follow control object)
    bool targetFinderShown = false;
    float damageFlash = -1.0f;  // red screen flash during demo playback
    float whiteOut = -1.0f;     // white screen flash during demo playback
    float invincibleTime = 0.0f, invincibleRemaining = 0.0f;
    float invincibleSpeed = 0.0f, invincibleDelta = 0.0f, invincibleEffect = 0.0f;
    float invincibleFade = 1.0f;
    int invincibleGhostIndex = -1;
    uint32_t invincibleGhostRevision = 0;
    float demoCameraFov = -1.0f; // FOV from demo stream
    std::string panoramaBase;
    int panoramaCount = 0, panoramaIndex = 0;
    // The chase camera's frames (position, target), as a ring.
    struct ChaseQueue {
        std::vector<std::pair<Point3F, Point3F>> frames;
        int head = 0, tail = 0;
    } chaseQueue;
    // The control object's eye as last drawn (Torque space).
    struct ControlEye {
        bool valid = false;
        Point3F position{}, forward{};
    } controlEye;
    bool demoAuthoredCamera = false;
    ObserverCamera::LivePose liveObserverPose;
    ObserverCamera::FrameBlend legacyObserverBlend;
    int legacyObserverBlendGhost = -1;
    // The recorded Camera control object's mode and orbit (Torque space).
    int demoCameraMode = -1;
    int demoOrbitGhost = -1;
    float demoOrbitMinDist = 0.0f, demoOrbitMaxDist = 0.0f;
    Point3F demoOrbitPoint{};
    // Each demo ghost's world-box centre as last drawn (Y-up): the orbit
    // centre of Camera::interpolateTick (getRenderWorldBox().getCenter()).
    struct DemoBoxCenter { uint64_t lifetime; Point3F center; };
    std::unordered_map<int, DemoBoxCenter> demoBoxCenters;
    std::vector<DemoTimedEvent> demoEventLog;
    bool demoShowEvents = false;
    // Orbit camera for demo spectator mode
    bool demoOrbitCam = false;
    // demoObserve: a chase camera behind one ghost (-1 = off).
    int demoObserveGhost = -1;
    float demoObserveDistance = 4.0f, demoObserveHeight = 1.5f;
    // Match-over interval (MissionEnd / debrief) until the next
    // MsgClientReady: the world is held at its final state.
    bool demoMatchEnded = false;
    float demoMatchEndedAt = 0.0f;
    GhostTracker demoEndedGhosts;
    void setDemoMatchEnded(bool ended);
    bool demoFirstPersonCam = false;
    float orbitAngle = 0;
    float orbitDistance = 300.0f;
    float orbitHeight = 150.0f;
    Point3F orbitCenter{};
    bool orbitCenterInit = false;
    std::vector<Point3F> demoPath;
    int demoPathCount = 0;

    // Live spectator
    bool liveSpectateInit = false;
    bool liveSpectateRespawned = false;
    // Authoritative observer orbit, not the local right-click target cycle.
    // Dirty Camera packets set/clear it; compression-only packets do not.
    std::optional<V12::ObserverCameraOrbit> liveCameraOrbit;
    int liveFollowGhostIndex = -1;
    Point3F liveFollowCenter{};
     bool liveFollowCenterInit = false;
    bool previousDemoPause = false;
    bool previousDemoStep = false;
    bool previousDemoEvent = false;
    bool previousObserverCycle = false;

    // Editor mode

    // Projectile trail system

    // Live network ghost tracking
    std::function<void(const std::vector<std::string>&)> commandTap;
    GhostTracker liveGhosts;
    std::map<uint16_t, std::string> nativeDatablockShapes;
    std::map<uint32_t, ParsedDataBlock> nativeDatablocks;
     std::map<uint16_t, V12::ServerEvent::TargetInfo> liveTargets;
     int sensorGroupCount = 32;
     std::map<int, uint32_t> sensorGroupListenMasks;
     std::map<std::pair<int, uint32_t>, ColorF> sensorGroupColors;
     std::map<int, uint32_t> sensorGroupFriendlyMasks;
     std::array<uint32_t, 16> liveTargetVisible{};
    uint32_t liveMissionCrc = 0;
    std::map<int, LiveTeamScore> liveTeamScores;
    bool liveMatchStarted_ = false;
    bool liveMatchEnded_ = false;
    std::string liveMissionDisplayName_;
    std::string liveMissionType_;
    std::vector<std::string> liveLoadInfoLines_;
    // Ghost index assigned by server for this client's player
    uint32_t serverPlayerGhostIndex = 0;
    bool serverPlayerGhostSynced = false;
};
