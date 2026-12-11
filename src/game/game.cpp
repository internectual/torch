#include "sim/engine_classes.h"
#include "game/game.h"
#include "sim/engine_crc.h"
#include "game/live_move.h"
#include "game/voice_stream.h"
#include "audio/gsm_codec.h"
#include "sim/client_targets.h"
#include "sim/nav_graph.h"
#include "sim/sim_state.h"
#include "ai/graph.h"
#include "game/player_animation.h"
#include "game/shape_lighting.h"
#include "game/collision.h"
#include "render/dts_loader.h"
#include "game/crc_challenge.h"
#include "core/frame_telemetry.h"
#include "game/precipitation_parity.h"
#include "game/movement.h"
#include "game/damage_parity.h"
#include "game/vehicle_physics.h"
#include "render/material_parity.h"
#include "render/environment_commands.h"
#include "render/projected_shadows.h"
#include "render/object_cull.h"
#include "render/view_screen.h"
#include "core/hook_options.h"
#include "render/dif_lighting_instance.h"
#include "game/timeline_random.h"
#include "core/timer.h"
#include "game/decal_runtime.h"
#include <GL/glew.h>
#include "game/demo.h"
#include "net/v12_registry.h"
#include "net/v12_ghosts.h"
#include "game/hud.h"
#include "game/eye_candy.h"
#include "game/item_parity.h"
#include "game/link_beam.h"
#include "game/projectile_physics.h"
#include "game/item_physics.h"
#include "game/dts_triggers.h"
#include "net/remote_command.h"
#include "game/material_property_map.h"
#include "game/physics.h"
#include "game/time_scale.h"
#include "game/projectile_audio.h"
#include "game/wind.h"
#include "game/water_parity.h"
#include "game/observer_parity.h"
#include "game/ghost_parity.h"
#include "game/demo_text.h"
#include "game/mission_parser.h"
#include "game/mission_rules.h"
#include "game/mission_discovery.h"
#include "game/objective_parity.h"
#include "game/ctf_runtime.h"
#include "game/trigger.h"
#include "game/animation_parity.h"
#include "sim/game_connection.h"
#include "sim/player.h"
#include "sim/vehicle.h"
#include "game/particle_parity.h"
#include "game/sky_parity.h"
#include <SDL3/SDL.h>
#include "render/renderer.h"
#include "render/modern_interior.h"
#include "render/modern_weather.h"
#include "render/modern_ground_cover.h"
#include "render/modern_canopy.h"
#include "render/modern_lighting.h"
#include "render/world_post.h"
#include "render/fog_math.h"
#include "render/dts_animation.h"
#include "render/texture_frames.h"
#include "render/shader.h"
#include "render/gui_renderer.h"
#include "core/console.h"
#include "core/console_args.h"
#include "core/config.h"
#include "core/engine.h"
#include "core/input_parity.h"
#include "script/torquescript.h"
#include "won/won_json.h"
#include <algorithm>
#include <numeric>
#include "fs/file_system.h"
#include "fs/path_policy.h"
#include <cstdio>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <cctype>
#include <sstream>
#include <fstream>
#include <cstdlib>
#include <chrono>
#include <utility>

template <typename Script>
static bool torchPreferenceBool(Script* script, const char* key, bool defaultValue) {
    if (!script) return defaultValue;
    const auto value = script->getGlobal(key);
    return value.toString().empty() ? defaultValue : value.toBool();
}

template <typename Script>
static float torchPreferenceFloat(Script* script, const char* key, float defaultValue,
                                 float minimum, float maximum) {
    if (!script) return defaultValue;
    const auto value = script->getGlobal(key);
    if (value.toString().empty()) return defaultValue;
    const float parsed = value.toFloat();
    return std::isfinite(parsed) ? std::clamp(parsed, minimum, maximum) : defaultValue;
}

struct DeclaredTreeProfile {
    bool isTree = false;
    bool treeGround = false;
    std::vector<std::string> foliageSlots;
    std::vector<std::string> barkSlots;
};

static DeclaredTreeProfile declaredTreeProfile(const std::string& shapePath) {
    static std::unordered_map<std::string, DeclaredTreeProfile> cache;
    std::string key = shapePath;
    for (char& c : key) {
        if (c == '\\') c = '/';
        c = (char)std::tolower((unsigned char)c);
    }
    if (auto found = cache.find(key); found != cache.end()) return found->second;

    DeclaredTreeProfile profile;
    const size_t slash = shapePath.find_last_of("/\\");
    const std::string leaf = shapePath.substr(slash == std::string::npos ? 0 : slash + 1);
    const size_t dot = leaf.find_last_of('.');
    if (dot == std::string::npos || dot == 0) return cache.emplace(key, profile).first->second;
    const std::string stem = leaf.substr(0, dot);
    const std::string directory = slash == std::string::npos ? std::string() : shapePath.substr(0, slash + 1);
    const std::string companion = directory + "@" + leaf + "/" + stem + ".render.json";
    std::string text;
    if (Engine::instance().fs().readTextFile(companion.c_str(), text) && text.size() <= 64 * 1024) {
        try {
            const auto json = won::Json::parse(text);
            const auto* version = json.find("version");
            const auto* feature = json.find("shapeFeature");
            const bool validVersion = json.isObject() && version &&
                version->type() == won::Json::Type::Number && version->asInt() == 1;
            if (validVersion) {
                profile.isTree = feature && feature->isString() && feature->asString() == "trees";
                if (const auto* ground = json.find("treeGround"); ground && ground->isBool())
                    profile.treeGround = ground->asBool();
                if (const auto* slots = json.find("treeSlots"); slots && slots->isObject()) {
                    for (const auto& [name, role] : slots->members()) {
                        if (!role.isString()) continue;
                        const auto& kind = role.asString();
                        if (kind != "bark" && kind != "foliage" && kind != "wood" &&
                            kind != "crown" && kind != "twigs" && kind != "plant") continue;
                        profile.isTree = true;
                        std::string normalized = name;
                        for (char& c : normalized) {
                            if (c == '\\') c = '/';
                            c = (char)std::tolower((unsigned char)c);
                        }
                        if (normalized.empty()) continue;
                        if (kind == "bark" || kind == "wood")
                            profile.barkSlots.push_back(std::move(normalized));
                        else profile.foliageSlots.push_back(std::move(normalized));
                    }
                }
            }
        } catch (...) {
            profile = {};
        }
    }
    return cache.emplace(key, std::move(profile)).first->second;
}

static bool declaredFoliageSlot(const DeclaredTreeProfile& profile,
                                const std::vector<std::string>& materialNames,
                                const std::vector<Texture>& materialTextures) {
    for (const auto& material : materialNames) {
        std::string normalized = material;
        for (char& c : normalized) {
            if (c == '\\') c = '/';
            c = (char)std::tolower((unsigned char)c);
        }
        const size_t dot = normalized.find_last_of('.');
        if (dot != std::string::npos) normalized.resize(dot);
        for (const auto& slot : profile.foliageSlots)
            if (normalized == slot || normalized.ends_with("/" + slot) || slot.ends_with("/" + normalized))
                return true;
    }
    auto& fs = Engine::instance().fs();
    static std::unordered_map<std::string, bool> textureFoliageProfiles;
    for (const auto& texture : materialTextures) {
        if (texture.resolvedAssetPath.empty()) continue;
        if (auto found = textureFoliageProfiles.find(texture.resolvedAssetPath);
            found != textureFoliageProfiles.end()) {
            if (found->second) return true;
            continue;
        }
        bool foliage = false;
        std::string text;
        if (Renderer::readTextureRenderProfile(fs, texture.resolvedAssetPath, text)) {
            try {
                const auto json = won::Json::parse(text);
                const auto* role = json.find("treePaint");
                if (role && role->isString()) {
                    const auto& value = role->asString();
                    foliage = value == "foliage" || value == "crown" || value == "twigs" || value == "plant";
                }
            } catch (...) {}
            }
        textureFoliageProfiles.emplace(texture.resolvedAssetPath, foliage);
        if (foliage) return true;
    }
    return false;
}

// Skin each cached demo shape already carries (cleared with demoShapeCache).
static std::unordered_map<const DTSShape*, std::string> s_demoSkinApplied;
// A looping state sound (chaingun fire, spinfusor idle...) plays until its image leaves that state.
// Keyed by ghost * 8 + image slot; released on a state change, with its ghost, and with the mission.
// The last two network states of each non-player ghost, for snapshot interpolation.
struct GhostSnapshot {
    bool valid = false;
    Vec3 prev{}, cur{};
    Vec4 prevRot{}, curRot{};
    float curTime = 0.0f, interval = 0.032f;
};
static std::unordered_map<int, GhostSnapshot> s_ghostSnapshots;

// Advance the same render pose for the recorder's mounted camera and for
// the model draw. Calling twice at the same playhead is idempotent.
static void advanceDemoGhostSnapshot(GhostEntry& ghost, int idx, float now) {
    const Vec3 p = ghost.position;
    if (!ghost.hasRendered) {
        ghost.renderPos = p;
        ghost.renderRotation = ghost.rotation;
        ghost.prevPosition = p;
        ghost.spawnTime = now;
        s_ghostSnapshots.erase(idx);
        return;
    }
    auto& snap = s_ghostSnapshots[idx];
    if (!snap.valid) {
        snap = {true, p, p, ghost.rotation, ghost.rotation, now, 0.032f};
        ghost.renderPos = p;
        ghost.renderRotation = ghost.rotation;
        return;
    }

    // Sample the existing segment at this frame's time before retargeting it.
    // Restarting at the pose drawn last frame would freeze an object whenever
    // packets arrive as often as we draw (including accelerated playback).
    const float t = std::clamp((now - snap.curTime) / snap.interval, 0.0f, 1.0f);
    ghost.renderPos = {snap.prev.x + (snap.cur.x - snap.prev.x) * t,
                       snap.prev.y + (snap.cur.y - snap.prev.y) * t,
                       snap.prev.z + (snap.cur.z - snap.prev.z) * t};
    if (ghost.hasRotation) {
        Vec4 a = snap.prevRot, b = snap.curRot;
        if (a.x*b.x + a.y*b.y + a.z*b.z + a.w*b.w < 0.0f)
            b = {-b.x, -b.y, -b.z, -b.w};
        const Vec4 q{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
                     a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t};
        const float len = std::sqrt(q.x*q.x + q.y*q.y + q.z*q.z + q.w*q.w);
        if (len > 1e-6f) ghost.renderRotation = {q.x/len, q.y/len, q.z/len, q.w/len};
    }

    const bool moved = p.x != snap.cur.x || p.y != snap.cur.y || p.z != snap.cur.z ||
        (ghost.hasRotation && (ghost.rotation.x != snap.curRot.x || ghost.rotation.y != snap.curRot.y ||
                               ghost.rotation.z != snap.curRot.z || ghost.rotation.w != snap.curRot.w));
    if (!moved) return;

    const float seen = now - snap.curTime;
    const float jump = std::hypot(std::hypot(p.x - snap.cur.x, p.y - snap.cur.y), p.z - snap.cur.z);
    // Don't glide across the map after a teleport or a long silence.
    if (seen > 0.5f || jump > 60.0f) {
        ghost.renderPos = p;
        ghost.renderRotation = ghost.rotation;
    }
    snap = {true, ghost.renderPos, p, ghost.renderRotation, ghost.rotation,
            now, std::clamp(seen, 0.016f, 0.25f)};
}

static std::unordered_map<int64_t, SoundSource*> s_imageStateSounds;
static std::unordered_map<int64_t, int> s_imageStateIndex;

std::map<std::string, double>& ghostClassCost();

// Mounted weapon shapes, loaded once per path (the first draw of a new weapon used to stall a frame).
static DTSShape* demoWeaponShape(const char* path) {
    static std::unordered_map<std::string, DTSShape> weaponCache;
    auto it = weaponCache.find(path);
    if (it != weaponCache.end()) return it->second.loaded ? &it->second : nullptr;
    auto data = Engine::instance().fs().read(path);
    if (data.empty()) return nullptr;
    auto& entry = weaponCache[path];
    entry.name = path;
    entry.load(data.data(), data.size());
    return entry.loaded ? &entry : nullptr;
}

struct Game::VoicePlayback {
    TorchGsm::Decoder decoder;
    SoundSource* source = nullptr;
    int lastSequence = -1;
    std::chrono::steady_clock::time_point lastReceived = std::chrono::steady_clock::now();
    bool finished = false;
};

static constexpr int kMaxPrecipitationDrops = 65536;

static int parsePrecipitationDropCount(const std::string& text) {
    char* end = nullptr;
    const long value = std::strtol(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != '\0' || value <= 0) return 0;
    return (int)std::min<long>(value, kMaxPrecipitationDrops);
}

static void appendWheelNodeOverrides(GhostEntry& ghost, DTSShape& shape,
                                     const std::map<uint32_t,ParsedDataBlock>& dataBlocks,
                                     const Vec3& renderPosition, const Vec4& renderRotation,
                                     float dt, DTSShape::NodeOverride* overrides,
                                     int& overrideCount, int maxOverrides,
                                     float* wheelRotation);

// Forward declarations

static const char* liveFlagStatus(const std::string& status) {
    switch (CtfRuntime::classifyStatusToken(status)) {
        case CtfRuntime::StatusToken::Home: return "home";
        case CtfRuntime::StatusToken::Field: return "field";
        case CtfRuntime::StatusToken::Held: return "held";
    }
    return "home";
}

// GameBase::onTargetInfoChanged: the ghost shows its target's current info;
// a slot with none (freed, or not sent yet) leaves it blank.
static void applyLiveTargetInfoToGhost(GhostEntry& ghost,
                                       const V12::ServerEvent::TargetInfo* target) {
    ghost.playerName = target && target->hasName ? target->name : std::string();
    ghost.skinName = target && target->hasSkin ? target->skin : std::string();
    ghost.targetType = target && target->hasType ? target->type : std::string();
    if (target && target->hasSensorGroup) ghost.sensorGroup = target->sensorGroup;
    ghost.targetRenderFlags = target && target->hasRenderFlags ? target->renderFlags : 0;
    // Render bit 0x2 marks a CTF flag's target; on a client target it marks
    // the flag's carrier instead (CTFGame.cs).
    ghost.isFlag = (ghost.targetRenderFlags & 0x2) != 0 &&
                   !TargetNames::isClientType(ghost.targetType) &&
                   !ObserverParity::isPlayerClass(ghost.className);
    ghost.flagTeamId = ghost.isFlag ? ghost.sensorGroup : 0;
    if (ghost.isFlag) ghost.teamId = ghost.sensorGroup;
}

// ─── Mission shape helpers ─────────────────────────────────────────
// Read shapeFile values from datablocks created by executed TorqueScript.
static void scanDatablockShapesFromCS(World& world) {
    int found = 0;
    for (const auto& [name, object] : ScriptEngine::instance().objects) {
        if (!object) continue;
        auto shape = object->fields.find("shapeFile");
        if (shape == object->fields.end()) {
            for (auto it = object->fields.begin(); it != object->fields.end(); ++it) {
                std::string fieldName = it->first;
                for (char& c : fieldName)
                    c = (char)std::tolower((unsigned char)c);
                if (fieldName == "shapefile") {
                    shape = it;
                    break;
                }
            }
        }
        if (shape == object->fields.end() || shape->second.toString().empty()) continue;
        std::string path = shape->second.toString();
        if (path.find("shapes/") != 0 && path.find("interiors/") != 0)
            path = "shapes/" + path;
        world.datablockShapes[object->name.empty() ? name : object->name] = path;
        found++;
    }
    Console::instance().printf(LogLevel::Debug, "  loaded datablock shapes from script objects: %d found", found);
}

// Check if a .mis mission object class should be rendered as a shape
static bool isRenderableMissionShape(const std::string& className) {
    // Mission class names are case-insensitive at the console/script layer.
    // Keeping this lookup case-sensitive made custom missions silently omit
    // otherwise valid shape objects when their class spelling differed.
    std::string normalized = className;
    for (char& c : normalized) c = (char)std::tolower((unsigned char)c);
    if (normalized == "interiorinstance" || normalized == "tsstatic" ||
        normalized == "staticshape" || normalized == "scopealwaysshape" ||
        normalized == "turret" || normalized == "item" ||
        normalized == "camera" || normalized == "waypoint" || normalized == "marker" ||
        normalized == "beaconobject" || normalized == "debris" ||
        normalized == "wheeledvehicle" || normalized == "hovervehicle" ||
        normalized == "flyingvehicle" || normalized == "forcefieldbare" ||
        normalized == "sentry" || normalized == "shrike" || normalized == "turbograv" ||
        normalized == "wildcat" || normalized == "shield" || normalized == "vehicle")
        return true;
    // Vehicle subclasses (VehicleData-derived)
    if (normalized.size() > 9 && normalized.compare(normalized.size() - 9, 9, "vehicle") == 0)
        return true;
    if (normalized.size() > 5 && normalized.compare(normalized.size() - 5, 5, "turret") == 0)
        return true;
    return false;
}

static bool isMissionLifecycleObject(const World::WorldObject& object) {
    // Class callbacks also apply to unnamed SimObjects. Only the optional
    // object-specific callback requires an object name.
    return !object.className.empty();
}

static void dispatchMissionLifecycle(const World::WorldObject& object, const char* event) {
    if (!ScriptEngine::exists() || !isMissionLifecycleObject(object)) return;
    auto* ts = ScriptEngine::instance().ts();
    if (!ts) return;

    // Torque resolves an object method before falling back to its class
    // method.  This matters for missions that customize one trigger or item
    // without replacing the shared datablock class callback.
    if (!object.objectName.empty()) {
        const std::string objectCallback = object.objectName + "::" + event;
        if (ts->hasFunction(objectCallback)) {
            ts->callFunction(objectCallback, {VMValue(object.objectName)});
            return;
        }
    }
    const std::string classCallback = object.className + "::" + event;
    if (ts->hasFunction(classCallback))
        ts->callFunction(classCallback, {VMValue(object.objectName)});
}

static const std::string* findDatablockShape(
    const std::unordered_map<std::string, std::string>& shapes,
    const std::string& datablock) {
    auto exact = shapes.find(datablock);
    if (exact != shapes.end()) return &exact->second;
    for (const auto& [name, path] : shapes) {
        if (name.size() != datablock.size()) continue;
        bool equal = true;
        for (size_t i = 0; i < name.size(); i++) {
            if (std::tolower((unsigned char)name[i]) !=
                std::tolower((unsigned char)datablock[i])) {
                equal = false;
                break;
            }
        }
        if (equal) return &path;
    }
    return nullptr;
}

static std::string normalizeShapePath(std::string path) {
    if (!path.empty() && path.back() == '"') path.pop_back();
    if (path.empty()) return {};
    for (char& c : path) {
        if (c == '\\') c = '/';
        c = (char)std::tolower((unsigned char)c);
    }
    if (path.starts_with("shapes/") || path.starts_with("interiors/")) return path;
    return path.ends_with(".dif") ? "interiors/" + path : "shapes/" + path;
}

static std::vector<std::string> terrainAssetCandidates(std::string name) {
    for (char& c : name) if (c == '\\') c = '/';
    std::string lower = name;
    for (char& c : lower) c = (char)std::tolower((unsigned char)c);
    if (!lower.ends_with(".ter")) name += ".ter";
    std::vector<std::string> result{name};
    if (!lower.starts_with("terrains/") && !lower.starts_with("missions/"))
        result.push_back("terrains/" + name);
    return result;
}

static std::vector<uint32_t> parseEmptySquareRuns(const std::string& value) {
    std::vector<uint32_t> runs;
    const char* cursor = value.c_str();
    while (*cursor) {
        char* end = nullptr;
        unsigned long long packed = std::strtoull(cursor, &end, 0);
        if (end == cursor) { ++cursor; continue; }
        if (packed <= 0xffffffffull) runs.push_back((uint32_t)packed);
        cursor = end;
    }
    return runs;
}

static ColorF unpackShockwaveColor(uint32_t packed) {
    return {((packed >> 0) & 0xff) / 255.0f,
            ((packed >> 8) & 0xff) / 255.0f,
            ((packed >> 16) & 0xff) / 255.0f,
            ((packed >> 24) & 0xff) / 255.0f};
}

static ColorF interpolateShockwaveColor(const V12::DecodedDataBlock::ShockwaveData& data,
                                        float normalizedAge) {
    if (data.colors.empty()) return {1, 1, 1, 1};
    const size_t count = std::min(data.colors.size(), data.times.size());
    if (count == 0) return unpackShockwaveColor(data.colors.front());
    if (normalizedAge <= data.times[0]) return unpackShockwaveColor(data.colors[0]);
    for (size_t i = 1; i < count; ++i) {
        if (normalizedAge <= data.times[i]) {
            const float span = data.times[i] - data.times[i - 1];
            const float t = span > 0.0f ? (normalizedAge - data.times[i - 1]) / span : 0.0f;
            const ColorF a = unpackShockwaveColor(data.colors[i - 1]);
            const ColorF b = unpackShockwaveColor(data.colors[i]);
            return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t,
                    a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
        }
    }
    return unpackShockwaveColor(data.colors[count - 1]);
}

static const VMValue* scriptField(const ScriptObject* object, const std::string& wanted) {
    if (!object) return nullptr;
    for (const auto& [name, value] : object->fields) {
        if (name.size() == wanted.size()) {
            bool equal = true;
            for (size_t i = 0; i < name.size(); ++i)
                if (std::tolower((unsigned char)name[i]) !=
                    std::tolower((unsigned char)wanted[i])) { equal = false; break; }
            if (equal) return &value;
        }
    }
    return nullptr;
}

static ScriptObject* findScriptObject(const std::string& name) {
    return ScriptEngine::instance().findObject(name.c_str());
}

static float scriptFloat(const ScriptObject* object, const char* field, float fallback = 0.0f) {
    if (const auto* value = scriptField(object, field)) return value->toFloat();
    return fallback;
}

static bool scriptBool(const ScriptObject* object, const char* field, bool fallback = false) {
    if (const auto* value = scriptField(object, field)) return value->toBool();
    return fallback;
}

static const DTSShape::Animation* findAnimation(const DTSShape& shape,
                                                 const char* wanted) {
    if (!wanted) return nullptr;
    std::string name = wanted;
    for (char& c : name) c = (char)std::tolower((unsigned char)c);
    for (const auto& animation : shape.animations) {
        std::string candidate = animation.name;
        for (char& c : candidate) c = (char)std::tolower((unsigned char)c);
        if (candidate == name) return &animation;
    }
    return nullptr;
}

// Renders a mounted image with its state machine's threads: the state
// sequence, the flash visibility sequence, and the always-running "ambient"
// and "spin" threads (ShapeBaseImageData::preload).
// Players' and vehicles' projected shadows (one pool for the session).
static ProjectedShadows& projectedShadows() {
    static ProjectedShadows pool;
    return pool;
}

// The shocklance zap (Tribes2.exe client zap object FUN_006518a0, as ported
// by t2-mapper shockLance.ts): the struck object's own meshes redrawn 5%
// larger about its origin, additive, no depth write, no fog, with the
// lance's textures cycling ten times a second, projected object-linear at
// 0.25 repeats/m along its longest axis and scrolling (2 age, age), fading
// 1 - age / zapDuration.
struct ShockZapRequest {
    float spawnTime = 0.0f;
    float zapDuration = 0.0f;
    std::vector<uint32_t> textures;
};
static std::unordered_map<int, ShockZapRequest>& shockZapRequests() {
    static std::unordered_map<int, ShockZapRequest> requests;
    return requests;
}

// Frame = round(fmod(age, 1/10) x 10 x 2.9999): texture[0..3] ten times a
// second (the fourth is past the three lightning frames).
static int zapFrameIndex(float age) {
    const float phase = std::fmod(age, 0.1f) * 10.0f;
    return std::clamp((int)std::lround(phase * 2.9999f), 0, 3);
}

static void drawShockZap(Renderer& r, const std::vector<ShadowCaptureDraw>& draws, size_t count,
                         const Point3F& origin, float age, const ShockZapRequest& zap) {
    if (count == 0 || zap.textures.empty() || zap.zapDuration <= 0.0f) return;
    static Shader shader;
    static bool tried = false;
    if (!tried) {
        tried = true;
        shader.load(R"(
#version 330 core
layout(location = 0) in vec3 aPos;
uniform mat4 uMVP;
uniform vec3 uPlaneS;
uniform vec3 uPlaneT;
uniform vec3 uScroll;
out vec2 vUV;
void main() {
    vUV = vec2(dot(uPlaneS, aPos), dot(uPlaneT, aPos)) + uScroll.xy;
    gl_Position = uMVP * vec4(aPos, 1.0);
}
)", R"(
#version 330 core
in vec2 vUV;
out vec4 FragColor;
uniform sampler2D uTexture;
uniform float uAlpha;
void main() { FragColor = vec4(texture(uTexture, vUV).rgb, uAlpha); }
)");
    }
    if (!shader.loaded) return;
    // Texgen planes along the longest Torque axis of the bind-pose meshes:
    // X unless Y is strictly the longest (Z, the height, also selects X).
    Point3F lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    for (size_t i = 0; i < count; ++i)
        for (const auto& v : draws[i].mesh->vertices) {
            lo = {std::min(lo.x, v.pos.x), std::min(lo.y, v.pos.y), std::min(lo.z, v.pos.z)};
            hi = {std::max(hi.x, v.pos.x), std::max(hi.y, v.pos.y), std::max(hi.z, v.pos.z)};
        }
    const float ex = hi.x - lo.x, ey = hi.y - lo.y, ez = hi.z - lo.z;
    const bool alongY = ey > ez && ey > ex;
    constexpr float texgen = 0.25f;
    const Point3F planeS = alongY ? Point3F{0, texgen, 0} : Point3F{texgen, 0, 0};
    const Point3F planeT{0, 0, texgen};
    // 5% larger about the struck object's origin.
    MatrixF toOrigin, scale, back;
    toOrigin.identity(); scale.identity(); back.identity();
    toOrigin.setTranslation(origin);
    scale.m[0][0] = scale.m[1][1] = scale.m[2][2] = 1.05f;
    back.setTranslation({-origin.x, -origin.y, -origin.z});
    const MatrixF zapScale = toOrigin * scale * back;
    const MatrixF viewProj = r.projection * r.view;

    GLboolean depthMask = GL_TRUE;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
    const GLboolean blend = glIsEnabled(GL_BLEND), cull = glIsEnabled(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE);
    glDepthMask(GL_FALSE);
    glDisable(GL_CULL_FACE);
    shader.bind();
    const uint32_t texture = zap.textures[std::min(zap.textures.size() - 1, (size_t)zapFrameIndex(age))];
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture);
    shader.setUniform("uTexture", (int32_t)0);
    shader.setUniform("uAlpha", 1.0f - age / zap.zapDuration);
    shader.setUniform("uPlaneS", planeS);
    shader.setUniform("uPlaneT", planeT);
    shader.setUniform("uScroll", Point3F{2.0f * age, age, 0.0f});
    for (size_t i = 0; i < count; ++i) {
        shader.setUniform("uMVP", viewProj * zapScale * draws[i].model);
        draws[i].mesh->render();
    }
    glDepthMask(depthMask);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    if (!blend) glDisable(GL_BLEND);
    if (cull) glEnable(GL_CULL_FACE);
}

// Torque haze at `dist`: quadratic from fogDistance to visibleDistance.
static float hazeAt(const World& world, float dist) {
    const float start = world.fog.distance, end = world.visibleDistance;
    if (!world.fog.enabled || !(end > start) || dist <= start) return 0.0f;
    if (dist >= end) return 1.0f;
    const float ramp = (dist - start) / (end - start) - 1.0f;
    return std::clamp(1.0f - ramp * ramp, 0.0f, 1.0f);
}

// Static-world ray (interiors and terrain) from a to b in Y-up space, for
// client projectile flight. Terrain hits only a downward crossing of a solid
// square, so rays from inside underground bases and through holes pass.
bool World::castStaticRay(const Point3F& a, const Point3F& b, ProjectilePhysics::RayHit& hit) {
    World& world = *this;
    const Point3F d{b.x - a.x, b.y - a.y, b.z - a.z};
    const float length = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    if (length < 1e-6f) return false;
    const Point3F dir{d.x / length, d.y / length, d.z / length};
    float best = length;
    bool found = false;
    float hitDist; Point3F hitPos, hitNormal;
    if (world.collision().raycast(a, dir, length, hitDist, hitPos, hitNormal) && hitDist <= best) {
        best = hitDist; hit.point = hitPos; hit.normal = hitNormal; found = true;
    }
    const auto* terrain = world.terrain();
    if (terrain && terrain->loaded) {
        auto below = [&](const Point3F& p) {
            // getHeight() also returns the highest interior surface, often a
            // roof above an indoor projectile. Interior faces were already
            // tested by collision().raycast above; only the terrain heightfield
            // belongs in this crossing test.
            return p.y < world.getTerrainHeight(p.x, p.z);
        };
        const float step = 0.5f;
        bool wasBelow = below(a);
        float prev = 0.0f;
        for (float s = std::min(step, best); ; s = std::min(s + step, best)) {
            const Point3F p{a.x + dir.x * s, a.y + dir.y * s, a.z + dir.z * s};
            const bool isBelow = below(p);
            if (isBelow && !wasBelow) {
                float lo = prev, hi = s;
                for (int k = 0; k < 12; ++k) {
                    const float mid = 0.5f * (lo + hi);
                    const Point3F q{a.x + dir.x * mid, a.y + dir.y * mid, a.z + dir.z * mid};
                    (below(q) ? hi : lo) = mid;
                }
                if (hi <= best) {
                    best = hi;
                     hit.point = {a.x + dir.x * hi, a.y + dir.y * hi, a.z + dir.z * hi};
                     hit.normal = terrainNormalFromHeights(
                         world.getTerrainHeight(hit.point.x - 1.0f, hit.point.z), world.getTerrainHeight(hit.point.x + 1.0f, hit.point.z),
                         world.getTerrainHeight(hit.point.x, hit.point.z - 1.0f), world.getTerrainHeight(hit.point.x, hit.point.z + 1.0f));
                    found = true;
                }
                break;
            }
            wasBelow = isBelow;
            prev = s;
            if (s >= best) break;
        }
    }
    if (found) hit.t = best / length;
    return found;
}

static bool castStaticRay(World& world, const Point3F& a, const Point3F& b,
                          ProjectilePhysics::RayHit& hit) {
    return world.castStaticRay(a, b, hit);
}

static float observerEyeClearance(World& world, const Point3F& center,
                                  const Point3F& forward, float minimum, float maximum,
                                  bool* obstruction = nullptr) {
    const float distance = maximum - minimum;
    const Point3F rayEnd{center.x - forward.x * 2.5f * distance,
                         center.y - forward.y * 2.5f * distance,
                         center.z - forward.z * 2.5f * distance};
    ProjectilePhysics::RayHit hit;
    const bool blocked = distance > 0.0f && castStaticRay(world, center, rayEnd, hit);
    const float along = blocked ? (center.x - hit.point.x) * forward.x +
        (center.y - hit.point.y) * forward.y + (center.z - hit.point.z) * forward.z : 0.0f;
    const float dot = blocked ? forward.x * hit.normal.x + forward.y * hit.normal.y +
        forward.z * hit.normal.z : 0.0f;
    if (obstruction) *obstruction = blocked;
    return T2Demo::orbitEyeDistance(minimum, maximum, blocked, along, dot);
}

// ShapeBase::castRay: segment a -> b against each LOS-(i+9) detail (or
// Collision-(i+1) when absent) as last posed; nearest hit parameter in
// [0, 1], or -1. Player::castRay tests the PlayerData box instead (pass its
// Torque boxSize). Rigid meshes follow their node; skinned meshes are already
// in shape space.
static float raycastShape(const DTSShape& shape, const MatrixF& renderModel,
                          const Point3F& a, const Point3F& b, const float* playerBox = nullptr) {
    if (playerBox) {
        // mObjBox: (-x/2, -y/2, 0) .. (x/2, y/2, z) in Torque object space.
        const MatrixF toShape = renderModel.inverse();
        const Point3F sa = toShape.transform(a), sb = toShape.transform(b);
        const Point3F lo = Math::torquePointToYUp({-playerBox[0] * 0.5f, playerBox[1] * 0.5f, 0.0f});
        const Point3F hi = Math::torquePointToYUp({playerBox[0] * 0.5f, -playerBox[1] * 0.5f, playerBox[2]});
        const float mins[3] = {std::min(lo.x, hi.x), std::min(lo.y, hi.y), std::min(lo.z, hi.z)};
        const float maxs[3] = {std::max(lo.x, hi.x), std::max(lo.y, hi.y), std::max(lo.z, hi.z)};
        const float s0[3] = {sa.x, sa.y, sa.z}, s1[3] = {sb.x, sb.y, sb.z};
        float first = 0.0f, last = 1.0f;
        for (int axis = 0; axis < 3; ++axis) {
            const float d = s1[axis] - s0[axis];
            if (std::fabs(d) < 1e-9f) {
                if (s0[axis] < mins[axis] || s0[axis] > maxs[axis]) return -1.0f;
                continue;
            }
            float t0 = (mins[axis] - s0[axis]) / d, t1 = (maxs[axis] - s0[axis]) / d;
            if (t0 > t1) std::swap(t0, t1);
            first = std::max(first, t0);
            last = std::min(last, t1);
            if (last < first) return -1.0f;
        }
        return first;
    }
    const auto& nodeWorld = shape.animatedNodeWorld.size() == shape.nodes.size()
        ? shape.animatedNodeWorld : shape.defaultTransforms;
    auto detailMeshes = [&](const std::string& wanted) -> const std::vector<int32_t>* {
        for (const auto& detail : shape.utilityDetails)
            if (detail.name.size() == wanted.size() &&
                std::equal(detail.name.begin(), detail.name.end(), wanted.begin(),
                           [](char x, char y) { return std::tolower((unsigned char)x) == std::tolower((unsigned char)y); }))
                return &detail.meshIndices;
        return nullptr;
    };
    float best = -1.0f;
    for (int i = 0; i < 8; ++i) {
        const std::vector<int32_t>* meshes = detailMeshes("LOS-" + std::to_string(i + 9));
        if (!meshes) meshes = detailMeshes("Collision-" + std::to_string(i + 1));
        if (!meshes) continue;
        for (int32_t mi : *meshes) {
            if (mi < 0 || mi >= (int)shape.meshes.size()) continue;
            const MeshData& mesh = shape.meshes[mi];
            const bool skinned = mi < (int)shape.skins.size() && shape.skins[mi].hasSkin;
            MatrixF transform = renderModel;
            if (!skinned && mesh.nodeIndex >= 0 && mesh.nodeIndex < (int)nodeWorld.size())
                transform = renderModel * nodeWorld[mesh.nodeIndex];
            std::vector<Point3F> world(mesh.vertices.size());
            for (size_t v = 0; v < mesh.vertices.size(); ++v) world[v] = transform.transform(mesh.vertices[v].pos);
            for (size_t k = 0; k + 2 < mesh.indices.size(); k += 3) {
                const uint32_t i0 = mesh.indices[k], i1 = mesh.indices[k + 1], i2 = mesh.indices[k + 2];
                if (i0 >= world.size() || i1 >= world.size() || i2 >= world.size()) continue;
                const float t = segmentTriangle(a, b, world[i0], world[i1], world[i2]);
                if (t >= 0.0f && (best < 0.0f || t < best)) best = t;
            }
        }
    }
    return best;
}

// The shape's Collision-1..8 details (ShapeBase::buildConvex uses
// mShapeInstance's collisionDetails, never LOS-N), in Torque world space with
// outward face normals, posed by the instance's node transforms
// (ShapeBaseConvex::getPolyList animates the collision detail first).
static void appendShapeCollisionTriangles(const DTSShape& shape, const MatrixF& renderModel,
                                          const std::vector<MatrixF>& nodeWorld,
                                          std::vector<PlayerPrediction::Triangle>& out) {
    auto toTorque = [](const Point3F& p) { return Point3F{p.x, -p.z, p.y}; };
    for (int i = 0; i < 8; ++i) {
        const std::string wanted = "Collision-" + std::to_string(i + 1);
        const DTSShape::UtilityDetail* detail = nullptr;
        for (const auto& d : shape.utilityDetails)
            if (strcasecmp(d.name.c_str(), wanted.c_str()) == 0) { detail = &d; break; }
        if (!detail) continue;
        for (int32_t mi : detail->meshIndices) {
            if (mi < 0 || mi >= (int)shape.meshes.size()) continue;
            const MeshData& mesh = shape.meshes[mi];
            const bool skinned = mi < (int)shape.skins.size() && shape.skins[mi].hasSkin;
            MatrixF transform = renderModel;
            if (!skinned && mesh.nodeIndex >= 0 && mesh.nodeIndex < (int)nodeWorld.size())
                transform = renderModel * nodeWorld[mesh.nodeIndex];
            std::vector<Point3F> world(mesh.vertices.size());
            for (size_t v = 0; v < mesh.vertices.size(); ++v)
                world[v] = toTorque(transform.transform(mesh.vertices[v].pos));
            if (world.empty()) continue;
            // Each collision mesh is a convex hull: its faces point away from
            // the hull's centre, whatever the authored winding.
            Point3F centre{0, 0, 0};
            for (const Point3F& p : world) centre = PlayerPrediction::add(centre, p);
            centre = PlayerPrediction::mul(centre, 1.0f / (float)world.size());
            for (size_t k = 0; k + 2 < mesh.indices.size(); k += 3) {
                const uint32_t i0 = mesh.indices[k], i1 = mesh.indices[k + 1], i2 = mesh.indices[k + 2];
                if (i0 >= world.size() || i1 >= world.size() || i2 >= world.size()) continue;
                const Point3F a = world[i0], b = world[i1], c = world[i2];
                Point3F n = PlayerPrediction::cross(PlayerPrediction::sub(b, a), PlayerPrediction::sub(c, a));
                if (PlayerPrediction::dot(n, PlayerPrediction::sub(a, centre)) < 0) n = PlayerPrediction::mul(n, -1.0f);
                const float len = std::sqrt(PlayerPrediction::dot(n, n));
                if (len < 1e-12f) continue;
                out.push_back({a, b, c, PlayerPrediction::mul(n, 1.0f / len)});
            }
        }
    }
}

// Use the owner's current, fully blended pose. Both replay paths call this
// immediately after drawing that owner; DTS shapes are shared by many ghosts.
static bool mountedImageModel(const MatrixF& ownerModel, const DTSShape& owner,
                                const DTSShape& image, int mountPoint,
                                const V12::DecodedDataBlock* imageData,
                                bool requireNodes, MatrixF& result) {
    MatrixF model = ownerModel;
    int node = owner.findNode("mount" + std::to_string(mountPoint));
    if (node < 0 && mountPoint == 0) node = owner.findNode("rhand");
    const auto& mounts = owner.animatedNodeWorld.size() == owner.defaultTransforms.size()
        ? owner.animatedNodeWorld : owner.defaultTransforms;
    if (node >= 0 && node < (int)mounts.size())
        model = model * mounts[node];
    else if (requireNodes) return false;
    if (imageData && imageData->hasImageOffsetTransform) {
        const auto& offset = imageData->imageOffsetTransform;
        MatrixF affine = Math::torqueQuaternionToYUp({offset.x, offset.y, offset.z, offset.w});
        affine.setTranslation(Math::torquePointToYUp(
            {offset.position.x, offset.position.y, offset.position.z}));
        model = model * affine;
    }
    const int origin = image.findNode("Mountpoint");
    if (origin >= 0 && origin < (int)image.defaultTransforms.size())
        model = model * image.defaultTransforms[origin].inverse();
    else if (requireNodes) return false;
    result = model * image.upOrientation();
    return true;
}

static bool hasPlayerRunContact(const World& world, const Vec3& position,
                                float halfX, float halfY, float runSurfaceAngle) {
    const Point3F feet = Math::torquePointToYUp({position.x, position.y, position.z});
    // Player::findContact uses a footprint. The uphill edge can touch before
    // the center; getFloorHeight includes mission interior collision.
    const float probe = feet.y + 0.5f;
    const float spacing = std::max(0.25f, std::max(halfX, halfY));
    float floor = world.getFloorHeight(feet.x, probe, feet.z);
    if (halfX > 0.0f || halfY > 0.0f)
        for (float sx : {-halfX, halfX})
            for (float sz : {-halfY, halfY})
                floor = std::max(floor, world.getFloorHeight(feet.x + sx, probe, feet.z + sz));
    const Point3F normal = terrainNormalFromHeights(
        world.getFloorHeight(feet.x - spacing, probe, feet.z),
        world.getFloorHeight(feet.x + spacing, probe, feet.z),
        world.getFloorHeight(feet.x, probe, feet.z - spacing),
        world.getFloorHeight(feet.x, probe, feet.z + spacing), spacing);
    return PlayerAnimation::hasRunContact(feet.y, floor, normal.y, runSurfaceAngle);
}

static void applyPlayerPoseTransition(DTSShape& shape, GhostEntry& player, int index,
                                      float sampleTime, float now) {
    if (player.animLastIndex >= 0 && player.animLastIndex != index &&
        now >= player.animChangedAt && player.animLastIndex < (int)shape.animations.size()) {
        player.animPrevIndex = player.animLastIndex;
        player.animPrevTime = player.animLastTime;
        player.animChangedAt = now;
    }
    if (now < player.animChangedAt) player.animPrevIndex = -1;
    player.animLastIndex = index;
    player.animLastTime = sampleTime;
    const float weight = std::clamp((now - player.animChangedAt) / 0.25f, 0.0f, 1.0f);
    shape.transition = {};
    if (player.animPrevIndex >= 0 && weight < 1.0f)
        shape.transition = {player.animPrevIndex, player.animPrevTime, weight};
}

static void renderMountedImage(DTSShape& shape, const WeaponImage::Animation& animation,
                               float now) {
    std::vector<DTSShape::BlendThread> threads;
    auto duration = [&](int index) {
        return index >= 0 && index < (int)shape.animations.size()
            ? shape.animations[index].duration : 0.0f;
    };
    auto addThread = [&](const WeaponImage::Thread& thread, bool flash) {
        if (!thread.valid() || thread.sequence >= (int)shape.animations.size()) return;
        const auto& clip = shape.animations[thread.sequence];
        const float scale = thread.scaleSequence >= 0 ? duration(thread.scaleSequence) : -1.0f;
        const float position = WeaponImage::threadPosition(
            thread, now, clip.duration, !flash && clip.looping, scale);
        threads.push_back({thread.sequence, position * clip.duration});
    };
    if (animation.valid()) {
        addThread(animation.anim(), false);
        addThread(animation.flash(), true);
    }
    auto named = [&](const char* name) -> int {
        const DTSShape::Animation* found = findAnimation(shape, name);
        return found ? (int)(found - shape.animations.data()) : -1;
    };
    const int ambient = named("ambient");
    if (ambient >= 0 && duration(ambient) > 0.0f) {
        const float since = animation.valid() ? std::max(0.0f, now - animation.mountedAt()) : now;
        threads.push_back({ambient, std::fmod(since, duration(ambient))});
    }
    const int spin = named("spin");
    if (spin >= 0 && duration(spin) > 0.0f && animation.valid()) {
        const float time = std::fmod(animation.spinTime(now), duration(spin));
        threads.push_back({spin, time < 0.0f ? time + duration(spin) : time});
    }
    if (threads.empty()) {
        shape.animatedNodeWorld.clear(); // bind pose; the shape is shared
        shape.render(DTSShape::SelectDetail);
        return;
    }
    const DTSShape::BlendThread primary = threads.front();
    shape.renderAnimationIndex(primary.animationIndex, primary.time, nullptr, 0,
                               threads.size() > 1 ? threads.data() + 1 : nullptr,
                               (int)threads.size() - 1, DTSShape::SelectDetail);
}


static std::string defaultMissionAnimation(const DTSShape* shape) {
    if (!shape || !shape->loaded) return {};
    // Torque's client-side ambient thread runs for mission ShapeBase objects.
    // Prefer it over arbitrary sequence 0; sequence 0 may be an activation
    // sequence whose time-zero pose intentionally hides part of the object.
    if (findAnimation(*shape, "ambient")) return "ambient";
    if (findAnimation(*shape, "power")) return "power";
    return {};
}

// Resolve the shape file path for a mission object. The mission or its
// datablock must identify the asset; class-name guesses are not faithful.
static std::string resolveShapePath(const MisObject& obj,
                                    const std::unordered_map<std::string, std::string>& datablockShapes) {
    std::string shape = getProp(obj.props, "shapename");
    if (!shape.empty()) {
        return normalizeShapePath(shape);
    }
    shape = getProp(obj.props, "interiorFile");
    if (!shape.empty()) {
        return normalizeShapePath(shape);
    }
    // Try datablock InstanceName lookup
    std::string db = getProp(obj.props, "datablock");
    if (!db.empty()) {
        // Property values may have trailing quotes from parser
        if (!db.empty() && db.back() == '"') db.pop_back();
        if (const auto* path = findDatablockShape(datablockShapes, db))
            return *path;
    }
    return "";
}

// ─── Sound helpers ────────────────────────────────────────────────
static void playChatBeep() {
    static SoundBuffer* beepBuf = nullptr;
    static SoundSource* beepSrc = nullptr;
    static AudioSystem* beepAudio = nullptr;
    static bool tried = false;
    auto& audio = Engine::instance().audio();
    if (beepAudio != &audio ||
        (beepBuf && !audio.isBufferAlive(beepBuf)) ||
        (beepSrc && !audio.isSourceAlive(beepSrc))) {
        beepBuf = nullptr;
        beepSrc = nullptr;
        tried = false;
        beepAudio = &audio;
    }
    if (!audio.isInitialized()) return;
    if (!tried) {
        tried = true;
        // Generate a 440Hz sine wave beep as WAV
        int sampleRate = 22050;
        int duration = 150; // ms
        int numSamples = sampleRate * duration / 1000;
        int dataSize = numSamples * 2; // 16-bit mono
        // Build WAV header
        struct WavHeader {
            char riff[4] = {'R','I','F','F'};
            uint32_t fileSize;
            char wave[4] = {'W','A','V','E'};
            char fmt[4] = {'f','m','t',' '};
            uint32_t fmtSize = 16;
            uint16_t audioFmt = 1; // PCM
            uint16_t channels = 1;
            uint32_t sampleRate;
            uint32_t byteRate;
            uint16_t blockAlign = 2;
            uint16_t bitsPerSample = 16;
            char dataHdr[4] = {'d','a','t','a'};
            uint32_t dataSize;
        };
        WavHeader hdr;
        hdr.sampleRate = sampleRate;
        hdr.byteRate = sampleRate * 2;
        hdr.dataSize = dataSize;
        hdr.fileSize = 36 + dataSize;
        std::vector<uint8_t> wav(sizeof(hdr) + dataSize);
        memcpy(wav.data(), &hdr, sizeof(hdr));
        // Generate sine wave samples
        int16_t* samples = (int16_t*)(wav.data() + sizeof(hdr));
        for (int i = 0; i < numSamples; i++) {
            float t = (float)i / sampleRate;
            float env = 1.0f - (float)i / numSamples; // fade out
            samples[i] = (int16_t)(sinf(t * 440.0f * 6.28318f) * 8000.0f * env);
        }
        // Apply fade-in
        for (int i = 0; i < 200 && i < numSamples; i++)
            samples[i] = (int16_t)(samples[i] * ((float)i / 200.0f));

        beepBuf = new SoundBuffer;
        if (!beepBuf->loadWav(wav.data(), wav.size())) {
            delete beepBuf;
            beepBuf = nullptr;
        }
    }
    if (!beepBuf) return;
    // Reuse a single source for all chat beeps instead of leaking one per call.
    if (!beepSrc) beepSrc = audio.createSource(true);
    if (beepSrc) {
        beepSrc->setVolume(0.3f);
        beepSrc->stop();
        beepSrc->play(beepBuf);
    }
}
#include <unistd.h>
#include <algorithm>
#include <unordered_map>
#include <set>

// ─── 3D to screen projection ─────────────────────────────────
// Screen-space drawing inside the 3D pass: labels projected with
// worldToScreen are pixel coordinates, and Font/drawBox use whatever
// projection is active, so switch to the HUD's pixel ortho for the scope.
struct ScreenSpace2D {
    Renderer& r;
    MatrixF savedProjection, savedView;
    explicit ScreenSpace2D(Renderer& renderer)
        : r(renderer), savedProjection(renderer.projectionMatrix()), savedView(renderer.viewMatrix()) {
        MatrixF ortho;
        ortho.identity();
        ortho.m[0][0] = 2.0f / (float)std::max(1, r.config().width);
        ortho.m[1][1] = -2.0f / (float)std::max(1, r.config().height);
        ortho.m[0][3] = -1.0f;
        ortho.m[1][3] = 1.0f;
        r.setProjection(ortho);
        MatrixF id;
        id.identity();
        r.setView(id);
    }
    ~ScreenSpace2D() {
        r.flushSpriteBatch();
        r.setProjection(savedProjection);
        r.setView(savedView);
    }
};

static Point3F worldToScreen(const Point3F& worldPos, const MatrixF& view, const MatrixF& proj, int screenW, int screenH) {
    const float* v = &view.m[0][0];
    float cx = worldPos.x*v[0]+worldPos.y*v[1]+worldPos.z*v[2]+v[3];
    float cy = worldPos.x*v[4]+worldPos.y*v[5]+worldPos.z*v[6]+v[7];
    float cz = worldPos.x*v[8]+worldPos.y*v[9]+worldPos.z*v[10]+v[11];
    float cw = worldPos.x*v[12]+worldPos.y*v[13]+worldPos.z*v[14]+v[15];
    const float* p = &proj.m[0][0];
    float nx = cx*p[0]+cy*p[1]+cz*p[2]+cw*p[3];
    float ny = cx*p[4]+cy*p[5]+cz*p[6]+cw*p[7];
    float nz = cx*p[8]+cy*p[9]+cz*p[10]+cw*p[11];
    float nw = cx*p[12]+cy*p[13]+cz*p[14]+cw*p[15];
    if (nw == 0) return {-999, -999, 0};
    float invW = 1.0f / nw;
    return {(nx*invW*0.5f+0.5f)*screenW, (-ny*invW*0.5f+0.5f)*screenH, nz*invW};
}

static bool parseLiveIndex(const std::string& text, int& value) {
    if (text.empty()) return false;
    char* end = nullptr;
    const long parsed = std::strtol(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != '\0' || parsed < 0 || parsed >= 1024) return false;
    value = (int)parsed;
    return true;
}

static bool botFloorContact(const World& world, const Point3F& position,
                            float& floorY, Point3F& normal) {
    floorY = world.getFloorHeight(position.x, position.y, position.z);
    normal = {0.0f, 1.0f, 0.0f};
    const auto& collision = world.collision();
    float rayT = 0.0f;
    Point3F point{};
    if (collision.loaded && collision.raycast(
            {position.x, position.y + 0.2f, position.z}, {0, -1, 0},
            2.0f, rayT, point, normal) && normal.y >= 0.55f) {
        floorY = point.y;
        return true;
    }

    constexpr float sampleSpacing = 0.25f;
    const float left = world.getHeight(position.x - sampleSpacing, position.z);
    const float right = world.getHeight(position.x + sampleSpacing, position.z);
    const float back = world.getHeight(position.x, position.z - sampleSpacing);
    const float front = world.getHeight(position.x, position.z + sampleSpacing);
    if (left <= -1.0e9f || right <= -1.0e9f ||
        back <= -1.0e9f || front <= -1.0e9f || floorY <= -1.0e9f)
        return false;
    normal = terrainNormalFromHeights(left, right, back, front, sampleSpacing);
    return normal.y >= 0.55f;
}

// Forward declarations for demo ghost shape helpers
static bool isRenderableGhostClass(const std::string& className);
static bool isEffectOnlyGhostClass(const std::string& className);
// MathUtils::createOrientFromDir for a Torque-space velocity: y along it, z as
// near world up as it allows, as a Y-up model rotation. False when still.
static bool projectileOrientation(const Vec3& velocity, MatrixF& out) {
    const float length = std::sqrt(velocity.x * velocity.x + velocity.y * velocity.y + velocity.z * velocity.z);
    if (!(length > 1e-4f)) return false;
    const Point3F j{velocity.x / length, velocity.y / length, velocity.z / length};
    Point3F i{j.y, -j.x, 0.0f}; // j x (0, 0, 1)
    float il = std::sqrt(i.x * i.x + i.y * i.y);
    if (il < 1e-4f) { i = {1.0f, 0.0f, 0.0f}; il = 1.0f; }
    i = {i.x / il, i.y / il, 0.0f};
    const Point3F k{i.y * j.z - i.z * j.y, i.z * j.x - i.x * j.z, i.x * j.y - i.y * j.x};
    MatrixF torque;
    torque.identity();
    torque.m[0][0] = i.x; torque.m[0][1] = j.x; torque.m[0][2] = k.x;
    torque.m[1][0] = i.y; torque.m[1][1] = j.y; torque.m[1][2] = k.y;
    torque.m[2][0] = i.z; torque.m[2][1] = j.z; torque.m[2][2] = k.z;
    const MatrixF toYUp = Math::czUpToYUp();
    out = toYUp * torque * toYUp.inverse();
    return true;
}

Player::Player() {
    for (int i = 0; i < gWeaponCount; i++) {
        Weapon w;
        w.type = i;
        w.ammo = weaponInitialAmmo(gWeaponTable[i]);
        w.fireTimer = 0;
        w.reloadTimer = 0;
        w.firing = false;
        w.reloading = false;
        weapons.push_back(w);
    }
}
Player::~Player() {}

void Player::update(float dt) {
    // Do not let a stalled frame turn passive PlayerData repair into a
    // multi-second heal. Normal one-second script timing remains intact, but
    // extreme render hitches are bounded like the rest of simulation state.
    if (std::isfinite(dt) && dt > 1.0f) dt = 1.0f;
    if (hp > 0) {
        hp = applyRepairRate(hp, repairRate, dt, maxHp);
    }
}

void Player::loadModel() {
    if (modelLoaded) return;

    auto& fs = Engine::instance().fs();
    auto* ts = ScriptEngine::instance().ts();
    if (!ts) return;

    const std::string currentName = ts->getGlobal("$pref::Player::Current").toString();
    const std::string profile = ts->getGlobal(
        "$pref::Player[" + currentName + "]").toString();
    // Without a warrior the client connects with empty fields and
    // GameConnection::onConnect falls back to a Human Male (below).

    auto field = [](const std::string& value, int index) {
        size_t start = 0;
        for (int i = 0; i < index; i++) {
            start = value.find('\t', start);
            if (start == std::string::npos) return std::string();
            start++;
        }
        size_t end = value.find('\t', start);
        return value.substr(start, end == std::string::npos ? std::string::npos : end - start);
    };
    auto word = [](const std::string& value, int index) {
        size_t start = 0;
        for (int i = 0; i <= index; i++) {
            start = value.find_first_not_of(" \t", start);
            if (start == std::string::npos) return std::string();
            size_t end = value.find_first_of(" \t", start);
            if (i == index) return value.substr(start, end == std::string::npos ? std::string::npos : end - start);
            start = end == std::string::npos ? value.size() : end;
        }
        return std::string();
    };
    const std::string raceGender = field(profile, 1);
    const std::string sex = word(raceGender, 1).empty() ? "Male" : word(raceGender, 1);
    const std::string race = word(raceGender, 0).empty() ? "Human" : word(raceGender, 0);
    const std::string armorSize = ts->getGlobal("$DefaultPlayerArmor").toString().empty()
        ? "Light" : ts->getGlobal("$DefaultPlayerArmor").toString();
    if (!ts->hasFunction("getArmorDatablock")) {
        Console::instance().printf(LogLevel::Error,
            "Player: script armor resolver is not loaded");
        return;
    }

            static uint32_t resolverId = 0;
    const std::string resolverName =
        "__torch_player_resolver_" + std::to_string(++resolverId);
    auto* resolver = new ScriptObject;
    resolver->name = resolverName;
    resolver->fields["race"] = VMValue(race);
    resolver->fields["sex"] = VMValue(sex);
    ScriptEngine::instance().addObject(resolver);
    std::string datablockName;
    if (race == "Bioderm")
        datablockName = armorSize + "MaleBiodermArmor";
    else
        datablockName = armorSize + sex + race + "Armor";
    if (!ScriptEngine::instance().findObject(datablockName.c_str())) {
        datablockName = ts->callFunction(
            "getArmorDatablock", {VMValue(resolverName), VMValue(armorSize)}).toString();
    }
    ScriptEngine::instance().removeObject(resolver);
    delete resolver;

    ScriptObject* datablock = ScriptEngine::instance().findObject(datablockName.c_str());
    if (!datablock) {
        Console::instance().printf(LogLevel::Warn,
            "Player: PlayerData '%s' unavailable; using stock armor path", datablockName.c_str());
        const std::string size = armorSize == "Medium" || armorSize == "Heavy" ? armorSize : "Light";
        const std::string gender = sex == "Female" ? "female" : "male";
        const std::string racePrefix = race == "Bioderm" ? "bioderm_" : "";
        const std::string path = "shapes/" + racePrefix +
            std::string(size == "Light" ? "light" : size == "Medium" ? "medium" : "heavy") +
            "_" + gender + ".dts";
        auto data = fs.read(path.c_str());
        if (!data.empty() && modelShape.load(data.data(), data.size())) {
            modelShape.name = path;
            const std::string skin = field(profile, 2);
            if (!skin.empty()) modelShape.applySkin(skin);
            modelLoaded = true;
            auto weaponData = fs.read("shapes/weapon_disc.dts");
            if (!weaponData.empty()) {
            weaponShape.name = "shapes/weapon_disc.dts";
                weaponLoaded = weaponShape.load(weaponData.data(), weaponData.size());
                loadWeaponModel();
            }
        }
        return;
    }
    if (const auto* maxDamage = scriptField(datablock, "maxDamage"))
        setMaxHealth(maxDamage->toFloat());
    if (const auto* maxEnergy = scriptField(datablock, "maxEnergy"))
        setMaxEnergy(maxEnergy->toFloat());
    // PlayerData owns the passive ShapeBase repair rate. Without loading this
    // authored field, repair stations and custom armor profiles can never
    // restore health even though the simulation tick applies the rate.
    if (const auto* repair = scriptField(datablock, "repairRate"))
        setRepairRate(repair->toFloat());
    auto shapeField = datablock->fields.find("shapeFile");
    if (shapeField == datablock->fields.end()) {
        for (auto it = datablock->fields.begin();
             it != datablock->fields.end(); ++it) {
            std::string fieldName = it->first;
            for (char& c : fieldName)
                c = (char)tolower((unsigned char)c);
            if (fieldName == "shapefile") { shapeField = it; break; }
        }
    }
    if (shapeField == datablock->fields.end() || shapeField->second.toString().empty()) {
        Console::instance().printf(LogLevel::Error,
            "Player: resolved PlayerData has no shapeFile");
        return;
    }

    const std::string path = normalizeShapePath(shapeField->second.toString());
    auto data = fs.read(path.c_str());
    if (!data.empty()) {
        modelShape.name = path;
        if (modelShape.load(data.data(), data.size())) {
            modelLoaded = true;
            Console::instance().printf(LogLevel::Info,
                "Player: loaded script-selected model '%s'", path.c_str());
            auto weaponData = fs.read("shapes/weapon_disc.dts");
            if (!weaponData.empty()) {
                weaponShape.name = "shapes/weapon_disc.dts";
                weaponLoaded = weaponShape.load(weaponData.data(), weaponData.size());
            }
            loadWeaponModel();
            return;
        }
    }
    Console::instance().printf(LogLevel::Error,
        "Player: native script-selected DTS model '%s' could not be loaded",
        path.c_str());
}

void Player::loadWeaponModel() {
    // A loadout can temporarily have no usable slot (for example while a
    // respawn inventory is being rebuilt). Do not retain the previous model
    // or let render() index the old selection.
    weaponLoaded = false;
    if (curWeapon < 0 || curWeapon >= (int32_t)weapons.size()) return;
    if (weapons[curWeapon].type < 0 || weapons[curWeapon].type >= gWeaponCount) return;
    std::string itemName = gWeaponTable[weapons[curWeapon].type].name;
    if (itemName == "Spinfusor") itemName = "Disc";
    else if (itemName == "PlasmaGun") itemName = "Plasma";
    else if (itemName == "RepairTool") itemName = "RepairTool";

    auto* item = ScriptEngine::instance().findObject(itemName.c_str());
    std::string path;
    if (item) {
        auto shapeField = item->fields.find("shapeFile");
        if (shapeField != item->fields.end())
            path = normalizeShapePath(shapeField->second.toString());
    }
    if (path.empty()) {
        auto shape = Engine::instance().game().world().datablockShapes.find(itemName);
        if (shape != Engine::instance().game().world().datablockShapes.end())
            path = normalizeShapePath(shape->second);
    }
    if (path.empty()) return;
    auto data = Engine::instance().fs().read(path.c_str());
    if (data.empty()) return;
    DTSShape candidate;
    candidate.name = path;
    if (!candidate.load(data.data(), data.size())) return;
    weaponShape = std::move(candidate);
    weaponLoaded = true;
    weaponAnimTime = 0.0f;
}

void Player::updateAnimation(float dt, bool jetting) {
    const float animationDt = animationDelta(dt);
    animTime += animationDt;
    weaponAnimTime += animationDt;

    AnimState newAnim;
    if (hp <= 0) {
        newAnim = Death;
    } else if (jetting && !onGround) {
        newAnim = Jet;
    } else if (!onGround) {
        newAnim = Jump;
    } else if (fabsf(vel.x) > 0.5f || fabsf(vel.z) > 0.5f) {
        newAnim = Run;
    } else {
        newAnim = Stand;
    }

    if (newAnim != anim) {
        anim = newAnim;
        animTime = 0;
    }
}

void Player::render() {
    loadModel();

    if (modelLoaded) {
        auto& r = Engine::instance().renderer();
        auto& game = Engine::instance().game();
        const bool firstPerson = game.state() == Game::Playing &&
            !game.isMapperMode() && !game.isDemoPlaying() && !game.isFreeCamActive();

        // Build model transform
        MatrixF model;
        Point3F ax = {0, 1, 0};
        model.setRotationAxis(ax, -rot.z);
        if (modelShape.nativeDTS) model = model * Math::nativeDtsFrame();
        model.setTranslation(pos);

        if (!firstPerson) {
            r.setModel(model * modelShape.upOrientation());
            const char* animNames[] = { "stand", "run", "jump", "jet", "death" };
            const char* altNames[]  = { "idle",  "run", "jump", "jet", "die"   };
            int idx = (int)anim;
            if (idx >= 0 && idx <= 4) {
                // Torque animation names are case-insensitive.  Custom player
                // shapes commonly capitalize sequence names differently from
                // the stock model, so exact matching incorrectly selected the
                // fallback sequence (or rendered the bind pose).
                const auto* animation = findAnimation(modelShape, animNames[idx]);
                modelShape.renderAnimation(animation ? animation->name.c_str() : altNames[idx],
                                           animTime, nullptr, 0, DTSShape::SelectDetail);
            } else {
                modelShape.render(DTSShape::SelectDetail);
            }
        }

        if (weaponLoaded && curWeapon >= 0 &&
            curWeapon < (int32_t)weapons.size()) {
            int weaponMount = weaponShape.findNode("Mountpoint");
            if (weaponMount < 0) weaponMount = weaponShape.findNode("mount0");
            MatrixF weaponModel;
            if (firstPerson) {
                weaponModel = r.viewMatrix().inverse();
                Point3F camera = r.cameraPos;
                Point3F right = weaponModel.transform({1, 0, 0});
                right.x -= camera.x; right.y -= camera.y; right.z -= camera.z;
                Point3F forward = {r.cameraTarget.x - camera.x,
                                   r.cameraTarget.y - camera.y,
                                   r.cameraTarget.z - camera.z};
                float length = std::sqrt(forward.x * forward.x + forward.y * forward.y + forward.z * forward.z);
                if (length > 0.0001f) {
                    forward.x /= length; forward.y /= length; forward.z /= length;
                }
                Point3F weaponPos = {camera.x + forward.x * 0.55f + right.x * 0.35f,
                                     camera.y + forward.y * 0.55f + right.y * 0.35f - 0.18f,
                                     camera.z + forward.z * 0.55f + right.z * 0.35f};
                weaponModel.setTranslation(weaponPos);
                weaponModel = weaponModel * Math::nativeDtsFrame();
            } else {
                int playerMount = modelShape.findNode("Mount0");
                if (playerMount < 0) playerMount = modelShape.findNode("Mount1");
                weaponModel = model;
                if (playerMount >= 0 && weaponMount >= 0 &&
                    playerMount < (int)modelShape.defaultTransforms.size() &&
                    weaponMount < (int)weaponShape.defaultTransforms.size()) {
                    weaponModel = model * modelShape.defaultTransforms[playerMount] *
                        weaponShape.defaultTransforms[weaponMount].inverse();
                }
            }
            r.setModel(weaponModel);
            const Weapon& currentWeaponState = weapons[curWeapon];
            const char* animationNames[] = {
                currentWeaponState.reloading ? "reload" :
                    (currentWeaponState.fireTimer > 0.0f ? "fire" : "idle"),
                "ambient", "spin", "discSpin", "stand"
            };
            const DTSShape::Animation* animation = nullptr;
            for (const char* name : animationNames) {
                animation = findAnimation(weaponShape, name);
                if (animation) break;
            }
            if (animation)
                weaponShape.renderAnimation(animation->name.c_str(), weaponAnimTime, nullptr, 0,
                                            DTSShape::SelectDetail);
            else
                weaponShape.render(DTSShape::SelectDetail);
        }
    }
}

void Player::applyMove(const Point3F& move, bool jump, bool jet, float dt) {
    if (isDead()) return;
    Game::InputMove input;
    input.left = move.x < -0.001f;
    input.right = move.x > 0.001f;
    input.backward = move.y < -0.001f;
    input.forward = move.y > 0.001f;
    input.jump = jump;
    input.jet = jet;
    Physics physics;
    physics.update(this, std::max(0.0f, dt), input);
}

void Player::selectWeapon(int32_t idx) {
    if (idx >= 0 && idx < (int32_t)weapons.size() && weaponIsSelectable(weapons[idx])) {
        if (idx != curWeapon && curWeapon >= 0 && curWeapon < (int32_t)weapons.size()) {
            // Weapon changes interrupt reloads rather than completing them in
            // the background while another weapon is equipped.
            cancelWeaponReload(weapons[curWeapon].reloading,
                               weapons[curWeapon].reloadTimer);
            // Firing is also image-local. Keep the old weapon from showing a
            // stale muzzle/fire sequence when it is selected again before its
            // cooldown has elapsed.
            cancelWeaponFirePresentation(weapons[curWeapon].firing);
        }
        curWeapon = idx;
        weapons[curWeapon].firing = false;
        if (weaponNeedsReloadOnSelect(weapons[curWeapon])) {
            const WeaponData& data = gWeaponTable[weapons[curWeapon].type];
            beginWeaponReload(weapons[curWeapon].reloading,
                              weapons[curWeapon].reloadTimer,
                              weapons[curWeapon].firing,
                              weapons[curWeapon].fireTimer,
                              data.reloadTime);
        }
        loadWeaponModel();
        if (auto* hud = Engine::instance().guiRenderer().findControl("weaponsHud")) {
            if (weapons[curWeapon].type < 0 || weapons[curWeapon].type >= gWeaponCount) return;
            std::string nativeName = gWeaponTable[weapons[curWeapon].type].name;
            if (nativeName == "Spinfusor") nativeName = "Disc";
            else if (nativeName == "PlasmaGun") nativeName = "Plasma";
            else if (nativeName == "ELF") nativeName = "ELFGun";
            hud->activeHudSlot = -1;
            for (size_t slot = 0; slot < hud->hudSlots.size(); ++slot) {
                hud->hudSlots[slot].active = hud->hudSlots[slot].name == nativeName;
                if (hud->hudSlots[slot].active) {
                    hud->hudSlots[slot].amount = weapons[curWeapon].ammo;
                    hud->activeHudSlot = (int)slot;
                }
            }
        }
    }
}

void Player::updateWeaponHud() {
    if (curWeapon < 0 || curWeapon >= (int32_t)weapons.size()) return;
    auto* hud = Engine::instance().guiRenderer().findControl("weaponsHud");
    if (!hud) return;
    if (weapons[curWeapon].type < 0 || weapons[curWeapon].type >= gWeaponCount) return;
    std::string nativeName = gWeaponTable[weapons[curWeapon].type].name;
    if (nativeName == "Spinfusor") nativeName = "Disc";
    else if (nativeName == "PlasmaGun") nativeName = "Plasma";
    else if (nativeName == "ELF") nativeName = "ELFGun";
    // The stock HUD has exactly one active weapon slot. Remote HUD updates
    // can leave an older slot active, so clear it before refreshing ammo.
    hud->activeHudSlot = -1;
    for (size_t slot = 0; slot < hud->hudSlots.size(); ++slot) {
        hud->hudSlots[slot].active = hud->hudSlots[slot].name == nativeName;
        if (hud->hudSlots[slot].active) {
            hud->hudSlots[slot].amount = weapons[curWeapon].ammo;
            hud->activeHudSlot = (int)slot;
        }
    }
}

void Player::fireWeapon(bool alt) {
    if (isDead()) return;
    if (curWeapon < 0 || curWeapon >= (int32_t)weapons.size()) return;
    Weapon& w = weapons[curWeapon];
    if (w.type < 0 || w.type >= gWeaponCount) return;
    const WeaponData& wd = gWeaponTable[w.type];
    if (!weaponFireModeAllowed(wd, alt)) return;
    if (!w.canFire(eng)) return;

    // A zero-length camera ray can occur while the view is being rebuilt.
    // Do not consume energy/ammo or start the fire cooldown without a shot.
    Point3F cpos = cameraPos();
    Point3F target = cameraTarget();
    Point3F dir = {target.x - cpos.x, target.y - cpos.y, target.z - cpos.z};
    if (!weaponAimUsable(dir)) return;

    eng -= wd.energyCost;
    w.fireTimer = wd.fireRate;
    w.firing = true;
    weaponAnimTime = 0.0f;

    const float dlen = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
    dir.x /= dlen; dir.y /= dlen; dir.z /= dlen;

    Projectile p;
    p.pos = computeProjectileSpawn(cpos, dir);
    p.previousPos = p.pos;
    // Physical projectiles inherit the shooter's momentum in Tribes 2.  If
    // this is omitted, firing while skiing or jetting makes rounds visibly
    // lag behind the player and changes their range relative to the server.
    p.vel = projectileLaunchVelocity(dir, wd.speed, vel);
    p.type = wd.projectileType;
    p.damage = wd.damage;
    p.splashRadius = wd.splashRadius;
    p.lifetime = 5.0f;
    p.active = true;
    p.ownerId = 0;
    // Projectile effects are datablock-owned.  The selected slot is only a
    // loadout position and can differ from the weapon type when a loadout is
    // reordered; using it here plays the wrong impact sound (or none at all).
    p.weaponType = weaponEffectType(w);

    if (wd.projectileType == ProjectileType::Hitscan) {
        p.lifetime = 2.0f;
        // A rifle trace must cover its full range this tick. Advancing it at
        // 500 units/second made fast targets and nearby walls appear one or
        // more frames late, unlike the native hitscan weapons.
        p.pos = hitscanEndpoint(p.previousPos, dir);
        p.vel = {0.0f, 0.0f, 0.0f};
    }

    Engine::instance().game().world().spawnProjectile(p);

    // Play fire sound
    loadWeaponSounds(w);
    if (w.fireSound) {
        auto& audio = Engine::instance().audio();
        auto* src = audio.createSource();
        if (src) {
            // Keep fire audio at the muzzle. Hitscan projectiles move their
            // current position to the trace endpoint during spawn setup.
            src->setPosition(p.previousPos);
            src->positional = true;
            src->setVolume(0.5f);
            src->play(w.fireSound);
            // Sources auto-clean via audio system update
        }
    }

    if (wd.maxAmmo > 0) {
        w.ammo--;
        if (w.ammo <= 0) w.ammo = 0;
        // Finite weapon datablocks use their reload time when the magazine is
        // exhausted.  Without starting this timer, weapons with a reloadTime
        // could fire their last round once and then remain permanently empty.
        if (weaponNeedsReload(wd, w.ammo)) {
            beginWeaponReload(w.reloading, w.reloadTimer, w.firing, w.fireTimer,
                              wd.reloadTime);
        }
    }
    updateWeaponHud();
}

void Player::weaponCycle(int32_t dir) {
    if (weapons.empty()) return;
    int32_t next = nextSelectableWeapon(weapons, curWeapon, dir);
    selectWeapon(next);
}

void Player::applyDamage(float amount) {
    // A dead ShapeBase cannot take a second lethal hit before respawn.
    if (hp <= 0.0f) return;
    // Native damage paths only accept finite values.  Letting a malformed
    // script or network update store NaN here makes every later health
    // comparison false and leaves the player visibly alive but unkillable.
    if (!isValidDamageAmount(amount)) return;
    if (amount < 0) {
        // Healing
        hp -= amount; // amount is negative, so this adds
        if (hp > maxHp) hp = maxHp;
        return;
    }
    if (Engine::instance().hasGame())
        Engine::instance().game().recordDamageFlash(amount);
    if (arm > 0) {
        applyArmorDamage(hp, arm, amount);
        if (hp <= 0.0f) {
            hp = 0.0f;
            deaths++;
        }
    } else {
        hp -= amount;
        if (hp <= 0.0f) {
            hp = 0.0f;
            deaths++;
        }
    }
}

float Game::getBlackOut() const { return liveConnection ? liveConnection->getBlackOut() : 0.0f; }

void Game::recordDamageFlash(float amount) {
    damageFlash = std::max(damageFlash, damageFlashForAmount(amount, pl->maxHealth()));
}

void Game::setInvincibleMode(float duration, float speed) {
    if (!std::isfinite(duration) || !std::isfinite(speed)) return;
    invincibleTime = std::max(0.0f, duration);
    invincibleRemaining = invincibleTime;
    invincibleSpeed = std::max(0.0f, speed);
    invincibleDelta = invincibleSpeed;
    invincibleEffect = 0.0f;
    invincibleFade = 1.0f;
}

void Player::respawn() {
    hp = maxHp;
    eng = maxEng;
    // repairRate belongs to the authored PlayerData, not to one life.
    heatLevel = 0.0f;
    arm = 0.0f;
    vel = {0,0,0};
    // A new ShapeBase life starts in its stand sequence. Leaving the death
    // state here renders the previous death pose until the next animation tick.
    anim = Stand;
    animTime = 0.0f;
    // SpawnSphere carries the initial facing direction as well as the position.
    // Resetting yaw to zero makes rotated team starts face the wrong objective.
    Point3F spawnRotation{};
    if (Engine::instance().hasGame()) {
        if (!Engine::instance().game().world().spawnTransformForTeam(
                teamId, pos, spawnRotation)) {
            pos = Engine::instance().game().world().spawnPointForTeam(teamId);
            spawnRotation = {};
        }
    }
    rot = spawnRotation;
    pos.y += 1.0f;
    onGround = false;
    // Respawn starts a fresh movement state; the previous jump cooldown must
    // not suppress the first jump of the new life.
    jumpHeld = false;
    jumpCooldown = 0.0f;
    // Loadouts are allowed to contain unavailable or invalid slots.  Native
    // respawn equips the first usable weapon rather than leaving the player on
    // an empty slot that cannot fire or be represented by the HUD.
    curWeapon = -1;
    for (auto& weapon : weapons) {
        weapon.ammo = weapon.type >= 0 && weapon.type < gWeaponCount
            ? weaponInitialAmmo(gWeaponTable[weapon.type]) : 0;
        weapon.fireTimer = 0.0f;
        weapon.reloadTimer = 0.0f;
        weapon.firing = false;
        weapon.reloading = false;
    }
    for (size_t index = 0; index < weapons.size(); ++index) {
        if (weaponIsSelectable(weapons[index])) {
            curWeapon = static_cast<int32_t>(index);
            break;
        }
    }
    if (Engine::instance().hasGame()) {
        loadWeaponModel();
        updateWeaponHud();
    }
}

Point3F Player::cameraPos() const {
    return {pos.x, pos.y + eyeHeight, pos.z};
}

Point3F Player::cameraTarget() const {
    float cx = pos.x + std::sin(rot.z) * std::cos(rot.x);
    float cy = pos.y + eyeHeight + std::sin(rot.x);
    float cz = pos.z + std::cos(rot.z) * std::cos(rot.x);
    return {cx, cy, cz};
}

World::World() {}
World::~World() {
    for(auto& texture:modernWaterDetailMaps) texture.destroy();
    if (SDL_GL_GetCurrentContext()) for (auto& body : waterBodies) {
        if (body.bankVbo) glDeleteBuffers(1, &body.bankVbo);
        if (body.bankVao) glDeleteVertexArrays(1, &body.bankVao);
    }
}

Point3F World::spawnPointForTeam(int teamId) const {
    Point3F position{}, rotation{};
    if (spawnTransformForTeam(teamId, position, rotation)) return position;
    return playerSpawn;
}

bool World::spawnTransformForTeam(int teamId, Point3F& position,
                                  Point3F& rotation) const {
    // SpawnSphere positions are retained in their authored Torque frame on
    // WorldObjects, so convert only after selecting the team-compatible one.
    // Stock missions commonly author several spheres per team. Reusing the
    // first one makes every respawn visibly stack at the same location.
    for (int pass = 0; pass < 2; ++pass) {
        std::vector<const WorldObject*> candidates;
        for (const auto& object : worldObjects) {
            if (!missionClassIs(object.className, "SpawnSphere")) continue;
            const bool wanted = pass == 0 ? object.teamId == teamId : object.teamId == 0;
            if (wanted) candidates.push_back(&object);
        }
        if (!candidates.empty()) {
            size_t& cursor = spawnCursors[teamId];
            const WorldObject* selected = candidates[cursor % candidates.size()];
            ++cursor;
            position = Math::torquePointToYUp(selected->pos);
            // Player yaw uses the same +Z-forward convention as cameraTarget.
            rotation = {0.0f, 0.0f,
                        spawnYawFromTorqueRotation(selected->rot,
                                                   selected->rotAngleDeg)};
            return true;
        }
    }
    return false;
}

static int findWaterBody(const std::vector<World::WaterState>& bodies,
                         const std::string& target) {
    if (target.empty()) {
        for (size_t i = 0; i < bodies.size(); ++i)
            if (bodies[i].active) return (int)i;
        return -1;
    }
    char* end = nullptr;
    const long index = std::strtol(target.c_str(), &end, 10);
    if (end != target.c_str() && *end == '\0' && index >= 0) {
        int ordinal = 0;
        for (size_t i = 0; i < bodies.size(); ++i) {
            if (waterBodyOrdinalMatches(bodies[i].active, ordinal, (int)index))
                return (int)i;
            if (bodies[i].active) ++ordinal;
        }
    }
    for (size_t i = 0; i < bodies.size(); ++i)
        if (bodies[i].active && waterBodyNameMatches(bodies[i].name, target))
            return (int)i;
    return -1;
}

static bool isLegacyWaterBody(const std::vector<World::WaterState>& bodies,
                              int index) {
    if (index < 0 || index >= (int)bodies.size() || !bodies[index].active)
        return false;
    for (int i = 0; i < index; ++i)
        if (bodies[i].active) return false;
    return true;
}

bool World::setWaterLevel(const std::string& target, float level) {
    const int index = findWaterBody(waterBodies, target);
    if (index < 0 || !applyWaterLevel(waterBodies[index].level, level)) return false;
    if (isLegacyWaterBody(waterBodies, index)) water = waterBodies[index];
    return true;
}

bool World::setWaterType(const std::string& target, int type) {
    const int index = findWaterBody(waterBodies, target);
    if (index < 0 || type < 0 || type > 7) return false;
    waterBodies[index].liquidType = type;
    if (isLegacyWaterBody(waterBodies, index)) water.liquidType = type;
    return true;
}

bool World::setWaterOpacity(const std::string& target, float opacity) {
    const int index = findWaterBody(waterBodies, target);
    if (index < 0 || !applyWaterOpacity(waterBodies[index].opacity, opacity)) return false;
    waterBodies[index].surfaceColor.a = opacity;
    if (isLegacyWaterBody(waterBodies, index)) water = waterBodies[index];
    return true;
}

bool World::setWaterColor(const std::string& target, const ColorF& color) {
    // Water color also carries the authored surface opacity. Reject the whole
    // value before changing RGB so malformed alpha cannot make the renderer
    // silently discard the surface.
    if (!validEnvironmentColor(color)) return false;
    const int index = findWaterBody(waterBodies, target);
    if (index < 0 || !applyWaterColor(waterBodies[index].surfaceColor, color.r, color.g, color.b)) return false;
    waterBodies[index].surfaceColor.a = color.a;
    waterBodies[index].opacity = color.a;
    if (isLegacyWaterBody(waterBodies, index)) water = waterBodies[index];
    return true;
}

bool World::setSkyColor(const ColorF& color) {
    if (!validEnvironmentColor(color)) return false;
    skyBox.solidColor = color;
    skyBox.useSkyTextures = false;
    return true;
}

bool World::setSkyMaterialList(const std::string& materialList) {
    if (materialList.empty() || materialList.find("..") != std::string::npos ||
        materialList.find('\\') != std::string::npos || materialList.front() == '/')
        return false;
    skyMaterialList = materialList;
    return true;
}

bool World::refreshSky(bool useSkyTextures) {
    skyBox.useSkyTextures = useSkyTextures;
    if (skyMaterialList.empty()) return false;
    auto& fs = Engine::instance().fs();
    auto dml = fs.read(("textures/" + skyMaterialList).c_str());
    if (dml.empty()) dml = fs.read(skyMaterialList.c_str());
    if (dml.empty()) return false;
    const auto entries = parseSkyMaterialList(std::string((const char*)dml.data(), dml.size()));
    if (entries.faces.size() < 6) return false;
    static const char* exts[] = {"", ".png", ".jpg", ".bm8"};
    std::vector<std::string> faces;
    for (const auto& name : entries.faces) {
        std::string found;
        for (const char* prefix : {"textures/", ""}) {
            for (const char* ext : exts) {
                const std::string path = prefix + name + ext;
                if (!fs.read(path.c_str()).empty()) { found = path; break; }
            }
            if (!found.empty()) break;
        }
        if (found.empty()) return false;
        faces.push_back(found);
    }
    skyBox.load(faces);
    return true;
}

void World::shadowReceiversInBox(const Point3F& lo, const Point3F& hi, const Point3F& lightDir,
                                 std::vector<Point3F>& out) const {
    auto facing = [&](const Point3F& n) {
        return n.x * lightDir.x + n.y * lightDir.y + n.z * lightDir.z < ShadowProjection::ReceiverFacing;
    };
    auto inBox = [&](const Point3F& a, const Point3F& b, const Point3F& c) {
        return std::max({a.x, b.x, c.x}) >= lo.x && std::min({a.x, b.x, c.x}) <= hi.x &&
               std::max({a.y, b.y, c.y}) >= lo.y && std::min({a.y, b.y, c.y}) <= hi.y &&
               std::max({a.z, b.z, c.z}) >= lo.z && std::min({a.z, b.z, c.z}) <= hi.z;
    };
    if (terrainBlock.loaded) {
        std::vector<Point3F> tris;
        terrainBlock.appendTrianglesInRect(lo.x, lo.z, hi.x, hi.z, tris);
        for (size_t i = 0; i + 2 < tris.size(); i += 3) {
            const Point3F &a = tris[i], &b = tris[i + 1], &c = tris[i + 2];
            if (!inBox(a, b, c)) continue;
            // Terrain winding faces up; its normal is (c - a) x (b - a).
            const Point3F e1{c.x - a.x, c.y - a.y, c.z - a.z}, e2{b.x - a.x, b.y - a.y, b.z - a.z};
            Point3F n{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
            if (n.y < 0.0f) n = {-n.x, -n.y, -n.z};
            const float len = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
            if (len < 1e-8f || !facing({n.x / len, n.y / len, n.z / len})) continue;
            out.insert(out.end(), {a, b, c});
        }
    }
    const CollisionGrid& grid = lightProbeGrid;
    if (grid.resX > 0 && grid.resZ > 0 && !lightProbeTris.empty()) {
        const int cx0 = std::max(0, (int)std::floor((lo.x - grid.minX) / grid.cellW));
        const int cx1 = std::min(grid.resX - 1, (int)std::floor((hi.x - grid.minX) / grid.cellW));
        const int cz0 = std::max(0, (int)std::floor((lo.z - grid.minZ) / grid.cellH));
        const int cz1 = std::min(grid.resZ - 1, (int)std::floor((hi.z - grid.minZ) / grid.cellH));
        std::vector<int> seen;
        for (int cz = cz0; cz <= cz1; ++cz)
            for (int cx = cx0; cx <= cx1; ++cx)
                for (int ti : grid.cells[(size_t)cz * grid.resX + cx]) seen.push_back(ti);
        std::sort(seen.begin(), seen.end());
        seen.erase(std::unique(seen.begin(), seen.end()), seen.end());
        for (int ti : seen) {
            const CollisionTri& tri = lightProbeTris[ti];
            if (!facing(tri.normal) || !inBox(tri.v0, tri.v1, tri.v2)) continue;
            out.insert(out.end(), {tri.v0, tri.v1, tri.v2});
        }
    }
}

bool World::setSunDirection(const Point3F& direction) {
    if (!validSunDirection(direction)) return false;
    const float length = std::sqrt(direction.x * direction.x + direction.y * direction.y + direction.z * direction.z);
    sunLightDir = {direction.x / length, direction.y / length, direction.z / length};
    sunLightDirUsed = true;
    return true;
}

bool World::setSunColor(const ColorF& color) {
    if (!validEnvironmentColor(color)) return false;
    sunColor = color;
    sunColorUsed = true;
    return true;
}

bool World::setSunAmbient(const ColorF& color) {
    if (!validEnvironmentColor(color)) return false;
    sunAmbient = color;
    return true;
}

bool World::setFogTransition(float duration, float distance, const ColorF* color) {
    if (!std::isfinite(duration) || duration < 0.0f ||
        !std::isfinite(distance) || distance <= 0.0f) return false;
    const float targetDensity = 1.0f / distance;
    if (color && !validEnvironmentColor(*color)) return false;
    fog.transitionStartDensity = fog.density;
    fog.transitionTargetDensity = targetDensity;
    fog.transitionStartColor = fog.color;
    fog.transitionTargetColor = color ? *color : fog.color;
    fog.transitionElapsed = 0.0f;
    fog.transitionDuration = duration;
    fog.transitioning = duration > 0.0f;
    fog.enabled = true;
    if (!fog.transitioning) {
        fog.density = targetDensity;
        fog.distance = distance;
        fog.color = fog.transitionTargetColor;
    }
    return true;
}

void World::cleanupMission() {
    spawnCursors.clear();
    if (auto* ts = Engine::instance().script().ts()) {
        if (loaded || !ScriptEngine::instance().missionObjects().empty())
            ts->dispatchMissionCallback("onMissionEnd", {});
        const auto missionObjects = Engine::instance().script().missionObjects();
        std::vector<std::string> order;
        for (const auto& object : missionObjects)
            if (object.parentName.empty()) {
                auto part = Engine::instance().script().missionDeletionOrder(object.name);
                order.insert(order.end(), part.begin(), part.end());
            }
        for (const auto& name : order) {
            auto it = std::find_if(missionObjects.begin(), missionObjects.end(),
                [&name](const ScriptMissionObject& object) { return object.name == name; });
            if (it != missionObjects.end()) {
                WorldObject callbackObject;
                callbackObject.className = it->className;
                callbackObject.objectName = it->name;
                dispatchMissionLifecycle(callbackObject, "onRemove");
            }
        }
        // Cancel only mission-owned work. Global timers must survive mission
        // teardown, while callbacks scheduled by onRemove must not escape it.
        ScriptEngine::instance().cancelMissionEvents();
    }
    ScriptEngine::instance().clearMissionObjects();
    clearEffects();
    groundCover.reset();
    terrainBlock.reset();
    skyBox.reset();
    Engine::instance().renderer().clearMissingTextureCache();
    if (SDL_GL_GetCurrentContext()) {
        for (auto& shape : shapes) {
            for (auto& mesh : shape.meshes) mesh.destroy();
            for (auto& texture : shape.materialTextures) texture.destroy();
            for (auto& texture : shape.lightmaps) texture.destroy();
        }
        for (auto& shape : debrisShapes) {
            for (auto& mesh : shape.meshes) mesh.destroy();
            for (auto& texture : shape.materialTextures) texture.destroy();
            for (auto& texture : shape.lightmaps) texture.destroy();
        }
    }
    worldObjects.clear();
    tsStaticHullObjects = SIZE_MAX;
    // Pickups are mission-owned too. Leaving them behind makes a subsequent
    // mission retain stale items even though its scene graph was replaced.
    items.clear();
    missionObjectives.clear();
    navGraph = {};
    interiorCollision = {};
    lightProbeTris.clear();
    lightProbeInfo.clear();
    lightProbeGrid = {};
    lightmapPixelCache.clear();
    currentSceneState = {};
    cameras.clear();
    shapes.clear();
    debrisShapes.clear();
    debrisShapeIndex.clear();
    projList.clear();
    fogVolumes.clear();
    skyMaterialList.clear();
    fog = {};
    visibleDistance = 1000.0f;
    sunLightDir = {0.5f, 0.8f, 0.6f};
    sunColor = {1, 1, 1, 1};
    sunAmbient = {0.3f, 0.3f, 0.4f, 1.0f};
    sunFlareScale = 0.7f; sunFlareIntensity = 1.0f;
    sunFlareFrontSize = 300.0f; sunFlareBackSize = 450.0f; sunFlareColor = {1,1,1,1};
    sunLightDirUsed = false;
    sunColorUsed = false;
    missionArea = {};
    precipitation = {};
    lightningEnabled = true;
    setTorchWindVelocity({});
    water = {};
    if (SDL_GL_GetCurrentContext())
        for (auto& body : waterBodies) {
            if (body.fluidVbo) glDeleteBuffers(1, &body.fluidVbo);
            if (body.fluidVao) glDeleteVertexArrays(1, &body.fluidVao);
            if (body.bankVbo) glDeleteBuffers(1, &body.bankVbo);
            if (body.bankVao) glDeleteVertexArrays(1, &body.bankVao);
        }
    waterBodies.clear();
    loaded = false;
    auto& config = Engine::instance().renderer().config();
    config.fogDensity = -1.0f;
    config.fogColorOverride = false;
}

bool Game::deleteMissionObjectIfPresent(const std::string& name) {
    if (!w) return false;
    for (const auto& object : w->objects())
        if (object.objectName == name) return w->deleteMissionObject(name);
    return false;
}

bool World::load(const char* mapName) {
    Console::instance().printf(LogLevel::Info, "Loading map: %s", mapName);

    // Do not destroy the live mission until the replacement can be read.
    if (mapName && !TorchPath::isSafeLogicalPath(mapName)) return false;
    const std::string requestedMission = missionLoadPath(mapName ? mapName : "");
    if (requestedMission.empty() || !TorchPath::isSafeLogicalPath(requestedMission.c_str())) {
        Console::instance().printf(LogLevel::Error, "Rejected unsafe mission reference: %s",
                                   mapName ? mapName : "");
        return false;
    }
    auto& fs = Engine::instance().fs();
    std::string misPath;
    std::string misData;
    if (!resolveMissionFile(fs, requestedMission, misPath, misData)) {
        Console::instance().printf(LogLevel::Warn,
            "Mission unavailable; preserving current world: %s", requestedMission.c_str());
        return false;
    }
    auto parsedObjects = parseMisFile(misData);
    if (parsedObjects.empty()) {
        Console::instance().printf(LogLevel::Warn,
            "Mission contains no objects: %s", misPath.c_str());
        return false;
    }
    return loadObjects(mapName, misPath, std::move(parsedObjects));
}

// Builds the world from mission objects: a parsed .mis, or the scene a demo's
// SceneObject ghosts describe.
bool World::loadObjects(const char* mapName, const std::string& misPath,
                        std::vector<MisObject> parsedObjects) {
    if (parsedObjects.empty()) return false;
    auto& fs = Engine::instance().fs();

    cleanupMission();

    // Mission-owned effects must not survive a V12 scene replacement.  Do not
    // clear the whole scheduler here: global script timers outlive missions.
    clearEffects();

    // A mission load replaces the native scene graph. Do not let static world
    // geometry or terrain from the previous mission survive a transition.
    groundCover.reset();
    groundCoverSeed = GroundCover::missionSeed(mapName ? mapName : misPath.c_str());
    terrainBlock.reset();
    skyBox.reset();
    if (SDL_GL_GetCurrentContext()) {
        for (auto& shape : shapes) {
            for (auto& mesh : shape.meshes) mesh.destroy();
            for (auto& texture : shape.materialTextures) texture.destroy();
            for (auto& texture : shape.lightmaps) texture.destroy();
        }
        for (auto& shape : debrisShapes) {
            for (auto& mesh : shape.meshes) mesh.destroy();
            for (auto& texture : shape.materialTextures) texture.destroy();
            for (auto& texture : shape.lightmaps) texture.destroy();
        }
    }
    shapes.clear();
    debrisShapes.clear();
    debrisShapeIndex.clear();
    worldObjects.clear();
    tsStaticHullObjects = SIZE_MAX;
    missionObjectives.clear();
    navGraph = {};
    interiorCollision = {};
    lightProbeTris.clear();
    lightProbeInfo.clear();
    lightProbeGrid = {};
    lightmapPixelCache.clear();
    currentSceneState = {};
    cameras.clear();
    fogVolumes.clear();
    // Sky and precipitation are mission-owned state.  Reset every field before
    // parsing the next mission; V12 creates a fresh environment object here.
    skyMaterialList.clear();
    skyBox.fogColor = {0.75f, 0.8f, 0.85f, 1.0f};
    skyBox.visibleDistance = 1000.0f;
    skyBox.solidColor = {0, 0, 0, 1};
    skyBox.useSkyTextures = true;
    fog = {};
    auto& fogConfig = Engine::instance().renderer().config();
    fogConfig.fogDensity = -1.0f;
    fogConfig.fogColorOverride = false;
    visibleDistance = 1000.0f;
    sunLightDir = {0.5f, 0.8f, 0.6f};
    sunColor = {1, 1, 1, 1};
    sunAmbient = {0.3f, 0.3f, 0.4f, 1.0f};
    sunFlareScale = 0.7f; sunFlareIntensity = 1.0f;
    sunFlareFrontSize = 300.0f; sunFlareBackSize = 450.0f; sunFlareColor = {1,1,1,1};
    sunLightDirUsed = false;
    sunColorUsed = false;
    setTorchWindVelocity({});
    missionArea = {};
    precipitation = {};
    lightningEnabled = true;
    water = {};
    if (SDL_GL_GetCurrentContext())
        for (auto& body : waterBodies) {
            if (body.fluidVbo) glDeleteBuffers(1, &body.fluidVbo);
            if (body.fluidVao) glDeleteVertexArrays(1, &body.fluidVao);
            if (body.bankVbo) glDeleteBuffers(1, &body.bankVbo);
            if (body.bankVao) glDeleteVertexArrays(1, &body.bankVao);
        }
    waterBodies.clear();
    playerSpawn = {0, 5, 0};
    loaded = false;

    // Cloud layer properties (populated from Sky object if .mis available)
    // Sky constructor defaults (cloudHeightPer, cloudSpeed1..3).
    float cloudHeights[3] = {0.35f, 0.25f, 0.2f};
    float cloudSpeeds[3] = {0.0001f, 0.0002f, 0.0003f};
    bool missionHasTerrainBlock = false;

    if (!parsedObjects.empty()) {
        Console::instance().printf(LogLevel::Info, "Found mission: %s (%zu objects)", misPath.c_str(),
            parsedObjects.size());

        auto objects = std::move(parsedObjects);

        std::vector<ScriptMissionObject> missionObjects;
        missionObjects.reserve(objects.size());
        for (const auto& object : objects) {
            if (object.objName.empty()) continue;
            ScriptMissionObject record;
            record.className = object.className;
            record.name = object.objName;
            record.parentName = object.parentName;
            for (const auto& property : object.props)
                record.fields[property.name] = VMValue(property.value);
            missionObjects.push_back(std::move(record));
        }
        ScriptEngine::instance().setMissionObjects(std::move(missionObjects), true);

        if (const MisObject* graph = findObject(objects, "NavigationGraph"))
            navGraph = authoredNavigationGraph(*graph);
        for (const auto& object : objects)
            if (missionClassEquals(object.className, "AIObjective"))
                missionObjectives.push_back(authoredMissionObjective(object));
        Console::instance().printf(LogLevel::Info, "  navigation graph: %s, objectives: %zu",
            navGraph.graphFile.empty() ? "none" : navGraph.graphFile.c_str(), missionObjectives.size());

        for (const auto& obj : objects) {
            if (!missionClassEquals(obj.className, "Camera")) continue;
            std::string dataBlock = getProp(obj.props, "datablock");
            for (char& c : dataBlock)
                c = (char)std::tolower((unsigned char)c);
            if (dataBlock != "observer") continue;

            ObserverCamera camera;
            camera.pos = parsePos(getProp(obj.props, "position"));
            float values[4] = {0, 0, 1, 0};
            const std::string rotation = getProp(obj.props, "rotation");
            if (sscanf(rotation.c_str(), "%f %f %f %f",
                       &values[0], &values[1], &values[2], &values[3]) >= 3) {
                camera.axis = {values[0], values[1], values[2]};
                camera.angleDeg = values[3];
            }
            cameras.push_back(camera);
        }
        Console::instance().printf(LogLevel::Info,
            "  observer cameras: %zu", cameras.size());

        // Find TerrainBlock
        MisObject* terrainObj = findObject(objects, "TerrainBlock");
        if (terrainObj) {
            missionHasTerrainBlock = true;
            std::string terrainFile = getProp(terrainObj->props, "terrainfile");
            Console::instance().printf(LogLevel::Info, "  terrain file: '%s'", terrainFile.c_str());

            // Try loading the .ter file from various paths
            const std::vector<std::string> terPaths = terrainAssetCandidates(terrainFile);

            // Read terrain positioning
            std::string sqStr = getProp(terrainObj->props, "squaresize");
            if (!sqStr.empty()) terrainBlock.squareSize = (float)std::atof(sqStr.c_str());
            terrainBlock.setEmptySquareRuns(
                parseEmptySquareRuns(getProp(terrainObj->props, "emptysquares")));
            Console::instance().printf(LogLevel::Debug, "  terrain squareSize: %.1f", terrainBlock.squareSize);
            std::string hsStr = getProp(terrainObj->props, "heightscale");
            if (!hsStr.empty()) terrainBlock.heightScale = (float)std::atof(hsStr.c_str());
            std::string posStr = getProp(terrainObj->props, "position");
            if (!posStr.empty()) {
                float px, py, pz;
                if (sscanf(posStr.c_str(), "%f %f %f", &px, &py, &pz) == 3) {
                    terrainBlock.worldOffset = {px, pz, -py};
                    Console::instance().printf(LogLevel::Debug, "  terrain position: %.1f %.1f %.1f", px, py, pz);
                }
            }

            for (auto& tp : terPaths) {
                auto terData = fs.read(tp.c_str());
                if (!terData.empty()) {
                    Console::instance().printf(LogLevel::Info, "  loaded terrain: %s", tp.c_str());
                    terrainBlock.load(terData.data(), terData.size(), false);
                    break;
                }
            }

            // TerrainBlock.detailTexture (e.g. "details/lushdet1").
            terrainBlock.overlayDetailTexture = 0;
            terrainBlock.overlayDetailSourcePath.clear();
            terrainBlock.overlayDetailMapsAttempted = false;
            if (SDL_GL_GetCurrentContext()) {
                terrainBlock.overlayDetailNormalMap.destroy();
                terrainBlock.overlayDetailORMMap.destroy();
            }
            {
                const std::string detailName = getProp(terrainObj->props, "detailtexture");
                std::vector<uint32_t> frames;
                std::vector<float> durations;
                if (!detailName.empty() &&
                    Engine::instance().renderer().loadTextureFrames(detailName.c_str(), frames, durations) &&
                    !frames.empty()) {
                    GLint w = 0, h = 0;
                    glBindTexture(GL_TEXTURE_2D, frames.front());
                    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
                    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
                    glBindTexture(GL_TEXTURE_2D, 0);
                    if (w > 0 && h > 0) {
                        const float blockSize = terrainBlock.squareSize * 256.0f;
                        terrainBlock.overlayDetailTexture = frames.front();
                        terrainBlock.overlayDetailSourcePath =
                            Engine::instance().renderer().resolvedTextureAssetPath(frames.front());
                        terrainBlock.overlayDetailTiling[0] = blockSize * 62.0f / (float)w;
                        terrainBlock.overlayDetailTiling[1] = blockSize * 62.0f / (float)h;
                        Console::instance().printf(LogLevel::Info, "  terrain detail texture: %s (%dx%d)",
                                                   detailName.c_str(), w, h);
                    }
                }
            }

            if (!terrainBlock.loaded)
                Console::instance().printf(LogLevel::Warn,
                    "Terrain: required asset '%s' could not be resolved", terrainFile.c_str());
        }

        // Load GameGrid texture for mission area boundary rendering
        {
            auto gridData = fs.read("textures/special/GameGrid.png");
            if (!gridData.empty()) {
                terrainBlock.gameGrid.load(gridData.data(), gridData.size());
                if (!terrainBlock.gameGrid.loaded)
                    Console::instance().printf(LogLevel::Warn, "Failed to load GameGrid.png");
            }
        }

        // Find Sky
        MisObject* skyObj = findObject(objects, "Sky");
        if (skyObj) {
            skyMaterialList = getProp(skyObj->props, "materialList");
            Console::instance().printf(LogLevel::Info, "  has Sky object, materialList: '%s'", skyMaterialList.c_str());

            // Parse fog from Sky
            std::string fogStr = getProp(skyObj->props, "fogcolor");
            if (!fogStr.empty()) {
                float fr, fg, fb;
                if (sscanf(fogStr.c_str(), "%f %f %f", &fr, &fg, &fb) >= 3) {
                    fog.color = {fr, fg, fb, 1.0f};
                    fog.enabled = true;
                }
            }
            std::string visibleDist = getProp(skyObj->props, "visibledistance");
            if (!visibleDist.empty()) visibleDistance = std::max(0.0f, (float)std::atof(visibleDist.c_str()));
            skyBox.visibleDistance = visibleDistance;
            skyBox.fogColor = fog.color;
            std::string windStr = getProp(skyObj->props, "windVelocity");
            if (!windStr.empty()) {
                float wx, wy, wz;
                if (sscanf(windStr.c_str(), "%f %f %f", &wx, &wy, &wz) == 3) {
                    setTorchWindVelocity(Math::torquePointToYUp({wx, wy, wz}));
                    skyBox.windX = wx;
                    skyBox.windY = wy;
                }
            }
            std::string fogDist = getProp(skyObj->props, "fogdistance");
            if (!fogDist.empty()) {
                float distance = (float)std::atof(fogDist.c_str());
                if (applyFogDistance(fog.distance, fog.density, distance))
                    fog.enabled = true;
            }
            std::string useSkyTextures = getProp(skyObj->props, "useskytextures");
            if (!useSkyTextures.empty())
                skyBox.useSkyTextures = std::atoi(useSkyTextures.c_str()) != 0;
            for (int i = 1; i <= 3; ++i) {
                const std::string volume = getProp(
                    skyObj->props, ("fogVolume" + std::to_string(i)).c_str());
                 float distance = 0.0f, minHeight = 0.0f, maxHeight = 0.0f, percentage = 1.0f;
                 if (sscanf(volume.c_str(), "%f %f %f %f", &distance, &minHeight,
                            &maxHeight, &percentage) >= 3 && distance > 0.0f &&
                     percentage >= 0.0f && percentage <= 1.0f &&
                     maxHeight > minHeight) {
                     fogVolumes.push_back({distance, minHeight, maxHeight, percentage});
                }
            }
            skyBox.fogVolumes.clear();
            for (const auto& volume : fogVolumes)
                skyBox.fogVolumes.push_back({volume.visibleDistance, volume.minHeight,
                                             volume.maxHeight, 1.0f});
            std::string solidColor = getProp(skyObj->props, "skysolidcolor");
            if (!solidColor.empty()) {
                float sr, sg, sb;
                if (sscanf(solidColor.c_str(), "%f %f %f", &sr, &sg, &sb) >= 3)
                    skyBox.solidColor = {sr, sg, sb, 1.0f};
            }
            skyBox.fogColor = fog.color;
            // setFogDensity / setFogColor console overrides take precedence over
            // the mission's Sky fog values.
            auto& fogCfg = Engine::instance().renderer().config();
            if (fogCfg.fogDensity >= 0.0f) {
                fog.density = fogCfg.fogDensity;
                fog.distance = (fogCfg.fogDensity > 0.0f) ? 1.0f / fogCfg.fogDensity : 0.0f;
                fog.enabled = true;
            }
            if (fogCfg.fogColorOverride) {
                fog.color = fogCfg.fogColor;
                fog.enabled = true;
            }
            Console::instance().printf(LogLevel::Debug, "  fog: enabled=%d color=(%.2f %.2f %.2f) density=%.4f dist=%.0f",
                fog.enabled, fog.color.r, fog.color.g, fog.color.b, fog.density, fog.distance);

            // Read cloud layer properties
            for (int ci = 0; ci < 3; ci++) {
                std::string hKey = "cloudheightper[" + std::to_string(ci) + "]";
                std::string hStr = getProp(skyObj->props, hKey.c_str());
                if (!hStr.empty()) cloudHeights[ci] = (float)std::atof(hStr.c_str());
                std::string sKey = "cloudspeed" + std::to_string(ci + 1);
                std::string sStr = getProp(skyObj->props, sKey.c_str());
                if (!sStr.empty()) cloudSpeeds[ci] = (float)std::atof(sStr.c_str());
            }
        }

        // Parse Sun from mission for dynamic lighting
        MisObject* sunObj = findObject(objects, "Sun");
        if (sunObj) {
            std::string azStr = getProp(sunObj->props, "azimuth");
            std::string elStr = getProp(sunObj->props, "elevation");
            std::string colStr = getProp(sunObj->props, "color");
            std::string dirStr = getProp(sunObj->props, "direction");
            float tdx, tdy, tdz;
            if (!dirStr.empty() && sscanf(dirStr.c_str(), "%f %f %f", &tdx, &tdy, &tdz) == 3) {
                // Sun::direction is the Torque-space direction light travels;
                // sunLightDir points from the scene toward the sun.
                const Point3F travel = Math::torquePointToYUp({tdx, tdy, tdz});
                if (setSunDirection({-travel.x, -travel.y, -travel.z}))
                    Console::instance().printf(LogLevel::Debug, "  sun: direction=(%.3f %.3f %.3f)", tdx, tdy, tdz);
            } else if (!azStr.empty() && !elStr.empty()) {
                float azimuth = (float)std::atof(azStr.c_str()) * (3.14159f / 180.0f);
                float elevation = (float)std::atof(elStr.c_str()) * (3.14159f / 180.0f);
                sunLightDir.x = cosf(elevation) * sinf(azimuth);
                sunLightDir.y = sinf(elevation);
                sunLightDir.z = cosf(elevation) * cosf(azimuth);
                sunLightDirUsed = true;
                Console::instance().printf(LogLevel::Debug, "  sun: azimuth=%.0f elevation=%.0f dir=(%.2f %.2f %.2f)",
                    std::atof(azStr.c_str()), std::atof(elStr.c_str()), sunLightDir.x, sunLightDir.y, sunLightDir.z);
            }
            if (!colStr.empty()) {
                float r, g, b;
                if (sscanf(colStr.c_str(), "%f %f %f", &r, &g, &b) == 3 &&
                    validEnvironmentColor({r, g, b, 1.0f})) {
                    sunColor = {r, g, b, 1.0f};
                    sunColorUsed = true;
                }
            }
            auto readFlareScalar = [&](const char* key, float fallback) {
                const std::string value = getProp(sunObj->props, key);
                if (value.empty()) return fallback;
                const float parsed = std::strtof(value.c_str(), nullptr);
                return std::isfinite(parsed) ? parsed : fallback;
            };
            sunFlareScale = readFlareScalar("lensFlareScale", 0.7f);
            sunFlareIntensity = readFlareScalar("lensFlareIntensity", 1.0f);
            sunFlareFrontSize = readFlareScalar("frontFlareSize", 300.0f);
            sunFlareBackSize = readFlareScalar("backFlareSize", 450.0f);
            const std::string flare = getProp(sunObj->props, "flareColor");
            float fr=1.0f, fg=1.0f, fb=1.0f, fa=1.0f;
            if (!flare.empty() && sscanf(flare.c_str(), "%f %f %f %f", &fr, &fg, &fb, &fa) >= 3 &&
                validEnvironmentColor({fr,fg,fb,fa})) sunFlareColor = {fr,fg,fb,fa};
            std::string ambStr = getProp(sunObj->props, "ambient");
            if (!ambStr.empty()) {
                float ar = 0.0f, ag = 0.0f, ab = 0.0f;
                if (sscanf(ambStr.c_str(), "%f %f %f", &ar, &ag, &ab) == 3 &&
                    std::isfinite(ar) && std::isfinite(ag) && std::isfinite(ab)) {
                    sunAmbient = {ar, ag, ab, 1.0f};
                }
            }

            // Terrain baked lightmap uses the mission sun direction
            // (baked once the interiors are in place, below)
            if (sunLightDirUsed && terrainBlock.loaded)
                terrainBlock.lightDir = sunLightDir;
        }

        // Parse MissionArea from mission (for boundary visualization)
        for (auto& obj : objects) {
            // Mission object class names are case-insensitive in Torque.
            // Keep the boundary overlay working for missions authored with a
            // different class spelling, just like the other mission passes.
            if (!missionClassEquals(obj.className, "MissionArea")) continue;
                std::string areaStr = getProp(obj.props, "area");
                if (!areaStr.empty()) {
                    float ax, ay, aw, ah;
                    if (sscanf(areaStr.c_str(), "%f %f %f %f", &ax, &ay, &aw, &ah) == 4) {
                        // T2: x=east, y=north/south, z=up → engine: x=east, y=up, z=south
                        missionArea.valid = true;
                        missionArea.x = ax;
                        missionArea.z = -ay;  // T2 y → engine Z (negated: north↔south)
                        missionArea.width = aw;
                        missionArea.height = ah;
                        Console::instance().printf(LogLevel::Info,
                            "  mission area: x=%.0f z=%.0f w=%.0f h=%.0f",
                            missionArea.x, missionArea.z, missionArea.width, missionArea.height);
                    }
                }
                break;
        }

        if (terrainObj && missionArea.valid && missionLower(getProp(terrainObj->props, "tile")) != "false" &&
            getProp(terrainObj->props, "tile") != "0") {
            terrainBlock.coverMissionArea(missionArea.x, missionArea.z - missionArea.height,
                                         missionArea.x + missionArea.width, missionArea.z);
        }

        // Parse Precipitation from mission
        for (auto& obj : objects) {
            if (missionClassEquals(obj.className, "Precipitation")) {
                const std::string dataBlockName = missionLower(getProp(obj.props, "dataBlock"));
                const ScriptObject* dataBlock = nullptr;
                for (const auto& [objectName, object] : ScriptEngine::instance().objects)
                    if (object && !dataBlockName.empty() && missionLower(objectName) == dataBlockName &&
                        missionLower(object->className) == "precipitationdata") { dataBlock = object; break; }
                setScenePrecipitation([&](const char* field) { return getProp(obj.props, field); },
                    [&](const char* wanted) -> std::string {
                        if (dataBlock)
                            for (const auto& [key, value] : dataBlock->fields)
                                if (missionLower(key) == wanted) return value.toString();
                        return {};
                    });
                break;
            }
        }

        // Parse every WaterBlock. WaterBlock positions are the lower-left
        // corner of the fluid region, not the center of the rendered plane.
        for (auto& obj : objects) {
            if (missionClassEquals(obj.className, "WaterBlock")) {
                 WaterState body;
                 body.name = obj.objName;
                float scaleZ = 0.0f;
                std::string scaleStr = getProp(obj.props, "scale");
                if (!scaleStr.empty()) {
                    float sx, sy, sz;
                    if (sscanf(scaleStr.c_str(), "%f %f %f", &sx, &sy, &sz) >= 3) {
                        scaleZ = sz;
                        body.sizeX = std::max(0.0f, sx);
                        body.sizeY = std::max(0.0f, sy);
                        body.size = std::max(body.sizeX, body.sizeY);
                    }
                }
                std::string posStr = getProp(obj.props, "position");
                 if (!posStr.empty()) {
                     float px, py, pz;
                     if (sscanf(posStr.c_str(), "%f %f %f", &px, &py, &pz) == 3 &&
                         std::isfinite(px) && std::isfinite(py) && std::isfinite(pz) &&
                         body.sizeX > 0.0f && body.sizeY > 0.0f) {
                        body.originX = px;
                        body.originZ = waterOriginZ(py, body.sizeY);
                        // WaterBlock::UpdateFluidRegion: fluid space is +1024.
                        body.fluidX0 = px + 1024.0f;
                        body.fluidY0 = py + 1024.0f;
                        body.level = pz + scaleZ;
                        body.active = true;
                    }
                 }
                 std::string liquidType = getProp(obj.props, "liquidType");
                 int parsedLiquidType = body.liquidType;
                 if (!liquidType.empty() && !parseWaterType(liquidType, parsedLiquidType)) {
                     Console::instance().printf(LogLevel::Warn,
                         "WaterBlock '%s': rejected liquidType '%s'", obj.objName.c_str(), liquidType.c_str());
                     continue;
                 }
                 body.liquidType = parsedLiquidType;
                 std::string liquidLower = liquidType;
                 for (char& c : liquidLower) c = (char)std::tolower((unsigned char)c);
                 if (liquidLower.find("lava") != std::string::npos)
                    body.surfaceColor = {0.75f, 0.12f, 0.02f, body.opacity};
                std::string waveMagnitude = getProp(obj.props, "waveMagnitude");
                if (!waveMagnitude.empty())
                    body.waveMagnitude = std::max(0.0f, (float)std::atof(waveMagnitude.c_str()));
                // These are the native WaterBlock fields; baseColor/opacity are
                // not the surface material controls used by the original engine.
                std::string colorStr = getProp(obj.props, "surfaceColor");
                 if (!colorStr.empty()) {
                     float cr, cg, cb;
                     ColorF parsedColor{};
                     if (sscanf(colorStr.c_str(), "%f %f %f", &cr, &cg, &cb) == 3 &&
                         applyWaterColor(parsedColor, cr, cg, cb)) {
                         body.surfaceColor = {cr, cg, cb, body.opacity};
                     } else {
                         Console::instance().printf(LogLevel::Warn,
                             "WaterBlock '%s': rejected surfaceColor '%s'", obj.objName.c_str(), colorStr.c_str());
                         continue;
                     }
                 }
                std::string opacityStr = getProp(obj.props, "surfaceOpacity");
                if (opacityStr.empty()) opacityStr = getProp(obj.props, "opacity");
                 if (!opacityStr.empty()) {
                     const float opacity = (float)std::atof(opacityStr.c_str());
                     if (!applyWaterOpacity(body.opacity, opacity)) {
                         Console::instance().printf(LogLevel::Warn,
                             "WaterBlock '%s': rejected opacity '%s'", obj.objName.c_str(), opacityStr.c_str());
                         continue;
                     }
                     body.surfaceColor.a = body.opacity;
                }
                auto& renderer = Engine::instance().renderer();
                const std::string surfaceTexture = getProp(obj.props, "surfaceTexture");
                body.surfaceTexturePath = surfaceTexture;
                if (!surfaceTexture.empty()) {
                    renderer.loadTextureFrames(surfaceTexture.c_str(), body.surfaceFrames,
                                               body.surfaceFrameDurations);
                    if (!body.surfaceFrames.empty()) {
                        const std::string resolved = renderer.resolvedTextureAssetPath(body.surfaceFrames.front());
                        std::string profileText;
                        if (Renderer::readTextureRenderProfile(Engine::instance().fs(), resolved, profileText)) {
                            try {
                                const auto profile = won::Json::parse(profileText);
                                if (profile.isObject()) {
                                    const auto* bank = profile.find("waterBank");
                                    if (bank && bank->isString()) {
                                        if (bank->asString() == "swamp") body.waterBankPreset = 1;
                                        else if (bank->asString() == "riverSand") body.waterBankPreset = 2;
                                        else if (bank->asString() == "wash") body.waterBankPreset = 3;
                                    }
                                }
                            } catch (...) {}
                        }
                    }
                }
                const std::string shoreTexture = getProp(obj.props, "shoreTexture");
                if (!shoreTexture.empty())
                    renderer.loadTextureFrames(shoreTexture.c_str(), body.shoreFrames,
                                               body.shoreFrameDurations);
                const std::string envTexture = getProp(obj.props, "envMapTexture");
                if (!envTexture.empty()) {
                    renderer.loadTextureFrames(envTexture.c_str(), body.envFrames,
                                               body.envFrameDurations);
                }
                const std::string envIntensity = getProp(obj.props, "envMapIntensity");
                if (!envIntensity.empty()) body.envIntensity = std::max(0.0f, (float)std::atof(envIntensity.c_str()));
                const std::string removeWetEdges = getProp(obj.props, "removeWetEdges");
                if (!removeWetEdges.empty()) body.removeWetEdges = std::atoi(removeWetEdges.c_str()) != 0;
                const std::string shoreDepth = getProp(obj.props, "shoreDepth");
                if (!shoreDepth.empty()) body.shoreDepth = std::max(0.0f, (float)std::atof(shoreDepth.c_str()));
                if (body.active) {
                    waterBodies.push_back(body);
                    // Keep the legacy summary fields useful to callers that
                    // only need the first authored surface.
                    if (!water.active) water = body;
                    Console::instance().printf(LogLevel::Info, "  WaterBlock: level=%.1f size=%.0f opacity=%.2f",
                        body.level, body.size, body.opacity);
                }
            }
        }

        // Collect all unique shape names referenced in the mission
        std::vector<std::string> shapeNames;
        auto addShapeName = [&](const std::string& n) {
            if (n.empty()) return;
            std::string clean = n;
            // Clean trailing quote from mis parsing
            if (!clean.empty() && clean.back() == '"') clean.pop_back();
            // Strip directory prefix so the loader can add the correct one
             clean = normalizeShapePath(clean);
            if (clean.empty()) return;
            bool found = false;
            for (auto& s : shapeNames) if (s == clean) { found = true; break; }
            if (!found) shapeNames.push_back(clean);
        };

        // Scan TorqueScript .cs files for datablock definitions (InstanceName -> shapeFile)
        scanDatablockShapesFromCS(*this);

        // Also extract inline datablock definitions from the .mis file itself
        // (datablock ClassName(InstanceName) { shapeFile = "path" })
        for (auto& obj : objects) {
            std::string shapeFile = getProp(obj.props, "shapefile");
            if (!shapeFile.empty()) {
                // obj.objName is the InstanceName
                std::string fullPath = shapeFile;
                if (fullPath.find("shapes/") != 0 && fullPath.find("interiors/") != 0)
                    fullPath = "shapes/" + fullPath;
                datablockShapes[obj.objName] = fullPath;
                addShapeName(fullPath);
            }
        }

        // Collect shape paths for all renderable mission objects
        // (TSStatic, InteriorInstance, StaticShape, Turret, Item, Camera, etc.)
        for (auto& obj : objects) {
            if (!isRenderableMissionShape(obj.className) &&
                !missionClassIs(obj.className, "ForceFieldBare")) continue;
            std::string shapePath = resolveShapePath(obj, datablockShapes);
            if (!shapePath.empty()) addShapeName(shapePath);
            if (missionClassIs(obj.className, "Turret")) {
                std::string barrel = getProp(obj.props, "initialbarrel");
                if (const auto* barrelPath = findDatablockShape(datablockShapes, barrel))
                    addShapeName(*barrelPath);
            }
        }

        // Load all unique shapes
        for (auto& shapeName : shapeNames) {
            DTSShape shape;
            shape.name = shapeName;

             std::string lowerShapeName = shapeName;
             for (char& c : lowerShapeName) c = (char)std::tolower((unsigned char)c);
             shape.isInterior = lowerShapeName.ends_with(".dif");

             std::vector<uint8_t> shapeData = Engine::instance().fs().read(shapeName.c_str());
             if (!shapeData.empty()) shape.load(shapeData.data(), shapeData.size());

    if (shape.loaded) {
        Console::instance().printf(LogLevel::Debug, "  loaded world shape: %s", shapeName.c_str());
            } else {
                    Console::instance().printf(LogLevel::Warn, "World asset not loaded: %s", shapeName.c_str());
            }

            shapes.push_back(std::move(shape));
        }

        // V12 chooses a team-compatible authored sphere. Sort by authored name
        // rather than file order so equivalent missions spawn deterministically.
        if (const MisObject* spawn = selectAuthoredSpawn(objects, 1)) {
            playerSpawn = authoredMissionWorldPosition(authoredMissionMarker(*spawn));
            Console::instance().printf(LogLevel::Debug, "  spawn point: (%.1f, %.1f, %.1f)",
                                        playerSpawn.x, playerSpawn.y, playerSpawn.z);
        }

        // Build collision mesh from DIF interior shapes
        // Prefer hull collision data when available (more accurate)
        // Collision mesh is built after world objects are placed (see below)

        // Place objects from mission, mapping to loaded shapes
        for (auto& obj : objects) {
             if (missionClassIs(obj.className, "AudioEmitter")) {
                WorldObject emitter;
                emitter.pos = parsePos(getProp(obj.props, "position"));
                emitter.audioEmitter = true;
                emitter.audioFileName = getProp(obj.props, "filename");
                const std::string volume = getProp(obj.props, "volume");
                const std::string is3D = getProp(obj.props, "is3D");
                const std::string looping = getProp(obj.props, "isLooping");
                const std::string minDistance = getProp(obj.props, "minDistance");
                const std::string maxDistance = getProp(obj.props, "maxDistance");
                if (!volume.empty()) emitter.audioVolume = (float)std::atof(volume.c_str());
                if (!is3D.empty()) emitter.audioIs3D = std::atoi(is3D.c_str()) != 0;
                if (!looping.empty()) emitter.audioIsLooping = std::atoi(looping.c_str()) != 0;
                if (!minDistance.empty()) emitter.audioMinDistance = (float)std::atof(minDistance.c_str());
                if (!maxDistance.empty()) emitter.audioMaxDistance = (float)std::atof(maxDistance.c_str());
                const std::string loopCount = getProp(obj.props, "loopCount");
                const std::string minLoopGap = getProp(obj.props, "minLoopGap");
                const std::string maxLoopGap = getProp(obj.props, "maxLoopGap");
                if (!loopCount.empty()) emitter.audioLoopCount = std::atoi(loopCount.c_str());
                if (!minLoopGap.empty()) emitter.audioMinLoopGap = std::atoi(minLoopGap.c_str());
                if (!maxLoopGap.empty()) emitter.audioMaxLoopGap = std::atoi(maxLoopGap.c_str());
                addObject(emitter);
                continue;
            }
             if (missionClassIs(obj.className, "Marker") ||
                  missionClassIs(obj.className, "MissionMarker") ||
                  missionClassIs(obj.className, "SpawnSphere") ||
                  missionClassIs(obj.className, "Trigger") ||
                  missionClassIs(obj.className, "PhysicalZone")) {
                WorldObject marker;
                  marker.className = obj.className;
                  const AuthoredMissionMarker authored = authoredMissionMarker(obj);
                  marker.teamId = authored.teamId;
                  marker.objectName = obj.objName;
                  marker.pos = authored.position;
                  marker.rot = authored.rotation;
                  marker.rotAngleDeg = authored.rotationAngleDeg;
                  marker.scale = authored.scale;
                  marker.label = authored.label;
                  // Markers are mapper guides, never world collision geometry.
                   marker.collidable = false;
                   marker.visible = authoredVisible(obj);
                   if (missionClassIs(obj.className, "Trigger") ||
                       missionClassIs(obj.className, "PhysicalZone")) {
                      std::string pointsText = getProp(obj.props, "polyhedron");
                     if (pointsText.empty()) pointsText = getProp(obj.props, "pointList");
                     if (pointsText.empty()) pointsText = getProp(obj.props, "points");
                     const auto numbers = triggerNumbers(pointsText);
                     std::vector<Point3F> localPoints;
                     for (size_t i = 0; i + 2 < numbers.size(); i += 3)
                         localPoints.push_back({numbers[i], numbers[i + 1], numbers[i + 2]});
                      if (localPoints.size() >= 4)
                          marker.trigger = triggerFromVertices(localPoints);
                      else
                          marker.trigger = triggerUnitBox();
                     marker.triggerVolume = true;
                 }
                  marker.missionVolume = missionClassIs(obj.className, "Trigger") ||
                                         missionClassIs(obj.className, "PhysicalZone");
                  if (missionClassIs(obj.className, "SpawnSphere")) marker.volumeRadius = authored.radius;
                  if (missionClassIs(obj.className, "PhysicalZone")) {
                    const std::string velocity = getProp(obj.props, "velocityMod");
                    const std::string gravity = getProp(obj.props, "gravityMod");
                    const std::string force = getProp(obj.props, "appliedForce");
                     if (!velocity.empty())
                         marker.physicalVelocityMod = std::clamp((float)std::atof(velocity.c_str()), -40.0f, 40.0f);
                     if (!gravity.empty())
                         marker.physicalGravityMod = std::clamp((float)std::atof(gravity.c_str()), -40.0f, 40.0f);
                    if (sscanf(force.c_str(), "%f %f %f", &marker.physicalForce.x,
                               &marker.physicalForce.y, &marker.physicalForce.z) != 3)
                        marker.physicalForce = {};
                     const std::string active = getProp(obj.props, "active");
                     if (!active.empty()) marker.physicalActive = std::atoi(active.c_str()) != 0;
                       marker.triggerVolume = true;
                 }
                 addObject(marker);
                 continue;
             }
              if (missionClassIs(obj.className, "AIObjective")) {
                 const AuthoredMissionObjective authored = authoredMissionObjective(obj);
                 WorldObject objective;
                 objective.className = obj.className;
                 objective.objectName = obj.objName;
                 objective.pos = authored.marker.position;
                 objective.rot = authored.marker.rotation;
                 objective.rotAngleDeg = authored.marker.rotationAngleDeg;
                 objective.scale = authored.marker.scale;
                 objective.teamId = authored.marker.teamId;
                 objective.label = authored.marker.label;
                 objective.missionObjective = true;
                 objective.objectiveMode = authored.mode;
                 objective.objectiveTarget = authored.targetObject;
                 objective.objectiveTargetId = authored.targetObjectId;
                  objective.objectiveWeight = authored.weight[0];
                  for (int i = 0; i < 4; ++i) objective.objectiveWeights[i] = authored.weight[i];
                  objective.objectiveOffense = authored.offense;
                  objective.objectiveDefense = authored.defense;
                  objective.collidable = false;
                 objective.visible = authoredVisible(obj);
                 addObject(objective);
                 continue;
             }
            // Skip infrastructure / non-renderable classes (handled elsewhere)
             if (missionClassIs(obj.className, "SimGroup") ||
                 missionClassIs(obj.className, "MissionArea") ||
                 missionClassIs(obj.className, "TerrainBlock") ||
                 missionClassIs(obj.className, "Sky") ||
                 missionClassIs(obj.className, "Sun") ||
                 missionClassIs(obj.className, "WaterBlock") ||
                 missionClassIs(obj.className, "AudioEmitter") ||
                 missionClassIs(obj.className, "MissionMarker") ||
                 missionClassIs(obj.className, "SpawnSphere") ||
                 missionClassIs(obj.className, "NavigationGraph") ||
                 missionClassIs(obj.className, "AIObjective") ||
                 missionClassIs(obj.className, "Trigger") ||
                 missionClassIs(obj.className, "PhysicalZone") ||
                 missionClassIs(obj.className, "Precipitation") ||
                 missionClassIs(obj.className, "ParticleEmitter") ||
                 missionClassIs(obj.className, "ParticleEmissionDummy") ||
                 missionClassIs(obj.className, "Explosion") ||
                 missionClassIs(obj.className, "Lightning"))
                 continue;

            if (!isRenderableMissionShape(obj.className) &&
                !missionClassIs(obj.className, "ForceFieldBare")) continue;

             WorldObject wo;
             wo.objectName = obj.objName;
             wo.tsStatic = missionClassIs(obj.className, "TSStatic");
             wo.pos = parsePos(getProp(obj.props, "position"));
             wo.visible = authoredVisible(obj);
            {
                std::string rotStr = getProp(obj.props, "rotation");
                float vals[4] = {0,0,1,0};
                int count = sscanf(rotStr.c_str(), "%f %f %f %f", &vals[0], &vals[1], &vals[2], &vals[3]);
                if (count >= 3) {
                    wo.rot = {vals[0], vals[1], vals[2]};
                    wo.rotAngleDeg = (count >= 4) ? vals[3] : 0;
                }
            }
            {
                std::string scaleStr = getProp(obj.props, "scale");
                if (!scaleStr.empty()) {
                    float sx, sy, sz;
                    if (sscanf(scaleStr.c_str(), "%f %f %f", &sx, &sy, &sz) == 3)
                        wo.scale = {sx, sy, sz};
                }
            }
              wo.shapeName = resolveShapePath(obj, datablockShapes);
              wo.shapeName = normalizeShapePath(wo.shapeName);
              wo.skinBase = getProp(obj.props,"skinBase");
              if (wo.skinBase.empty()&&missionClassIs(obj.className,"InteriorInstance")) wo.skinBase="base";
              wo.animName = authoredSequence(obj);
             if (const auto* emap = scriptField(findScriptObject(getProp(obj.props, "datablock")), "emap"))
                 wo.emap = emap->toBool();
             if (missionClassIs(obj.className, "Item")) {
                 // The object's own rotate field, else its ItemData's.
                 std::string rotate = getProp(obj.props, "rotate");
                 if (rotate.empty())
                     if (const auto* field = scriptField(findScriptObject(getProp(obj.props, "datablock")), "rotate"))
                         rotate = field->toString();
                 wo.rotate = rotate == "1" || rotate == "true";
             }
             if (missionClassIs(obj.className, "InteriorInstance"))
                 if (const std::string ghost = getProp(obj.props, "ghostindex"); !ghost.empty())
                     wo.ghostIndex = std::atoi(ghost.c_str());
             if (missionClassIs(obj.className, "WayPoint")) {
                wo.label = getProp(obj.props, "name");
                wo.collidable = false;
            }
              if (missionClassIs(obj.className, "ForceFieldBare")) {
                 wo.forceField = true;
                 wo.translucent = true;
                if (const std::string ghost = getProp(obj.props, "ghostindex"); !ghost.empty())
                    wo.ghostIndex = std::atoi(ghost.c_str());
                // A demo's ForceFieldBareData comes from the recording.
                const V12::DecodedDataBlock* recorded = nullptr;
                if (sceneDataBlocks) {
                    auto it = sceneDataBlocks->find((uint32_t)std::atoi(getProp(obj.props, "datablockid").c_str()));
                    if (it != sceneDataBlocks->end() && it->second.decoded.hasForceField)
                        recorded = &it->second.decoded;
                }
                std::deque<VMValue> recordedValues;
                const ScriptObject* datablockObject = recorded ? nullptr
                    : findScriptObject(getProp(obj.props, "datablock"));
                auto datablockField = [&](const char* name) -> const VMValue* {
                    if (!recorded) return scriptField(datablockObject, name);
                    const std::string field = name;
                    auto value = [&](const std::string& v) {
                        recordedValues.push_back(VMValue(v));
                        return &recordedValues.back();
                    };
                    auto number = [&](double v) { char b[32]; snprintf(b, sizeof(b), "%g", v); return value(b); };
                    auto color = [&](const std::array<float, 4>& c) {
                        char b[96]; snprintf(b, sizeof(b), "%g %g %g %g", c[0], c[1], c[2], c[3]); return value(b); };
                    if (field == "color") return color(recorded->forceFieldColor);
                    if (field == "powerOffColor") return color(recorded->forceFieldPowerOffColor);
                    if (field == "baseTranslucency") return number(recorded->forceFieldBaseTranslucency);
                    if (field == "powerOffTranslucency") return number(recorded->forceFieldPowerOffTranslucency);
                    if (field == "fadeMS") return number(recorded->forceFieldFadeMS);
                    if (field == "umapping") return number(recorded->forceFieldUMapping);
                    if (field == "vmapping") return number(recorded->forceFieldVMapping);
                    if (field == "framesPerSec") return number(recorded->forceFieldFramesPerSec);
                    if (field == "scrollSpeed") return number(recorded->forceFieldScrollSpeed);
                    if (field == "numFrames") return number(recorded->forceFieldNumFrames);
                    for (size_t i = 0; i < recorded->forceFieldTextures.size(); ++i)
                        if (field == "texture[" + std::to_string(i) + "]")
                            return recorded->forceFieldTextures[i].empty() ? nullptr : value(recorded->forceFieldTextures[i]);
                    return nullptr;
                };
                const std::string color = datablockField("color")
                    ? datablockField("color")->toString() : "";
                float cr, cg, cb;
                if (sscanf(color.c_str(), "%f %f %f", &cr, &cg, &cb) >= 3)
                    wo.forceFieldColor = {cr, cg, cb, 1.0f};
                 if (datablockField("baseTranslucency"))
                     wo.forceFieldBaseTranslucency = datablockField("baseTranslucency")->toFloat();
                 const std::string powerOffColor = datablockField("powerOffColor")
                     ? datablockField("powerOffColor")->toString() : "";
                 float pr, pg, pb;
                 if (sscanf(powerOffColor.c_str(), "%f %f %f", &pr, &pg, &pb) >= 3)
                     wo.forceFieldPowerOffColor = {pr, pg, pb, 1.0f};
                 if (datablockField("powerOffTranslucency"))
                     wo.forceFieldPowerOffTranslucency = datablockField("powerOffTranslucency")->toFloat();
                 if (datablockField("fadeMS"))
                     wo.forceFieldFadeMS = std::max(0.0f, datablockField("fadeMS")->toFloat());
                if (datablockField("umapping"))
                    wo.forceFieldUMapping = datablockField("umapping")->toFloat();
                if (datablockField("vmapping"))
                    wo.forceFieldVMapping = datablockField("vmapping")->toFloat();
                if (datablockField("framesPerSec"))
                    wo.forceFieldFramesPerSec = datablockField("framesPerSec")->toFloat();
                if (datablockField("scrollSpeed"))
                    wo.forceFieldScrollSpeed = datablockField("scrollSpeed")->toFloat();
                const int frameCount = datablockField("numFrames")
                    ? std::clamp((int)datablockField("numFrames")->toFloat(), 1, 64) : 1;
                for (int frame = 0; frame < frameCount; ++frame) {
                    const std::string fieldName = "texture[" + std::to_string(frame) + "]";
                    const VMValue* texture = datablockField(fieldName.c_str());
                    if (!texture) continue;
                    std::vector<float> durations;
                    std::vector<uint32_t> loadedFrames;
                    Engine::instance().renderer().loadTextureFrames(
                        texture->toString().c_str(), loadedFrames, durations);
                    wo.forceFieldFrames.insert(wo.forceFieldFrames.end(), loadedFrames.begin(), loadedFrames.end());
                    if (wo.forceFieldFrameDurations.empty())
                        wo.forceFieldFrameDurations = std::move(durations);
                }
                 const std::string open = getProp(obj.props, "fieldopen");
                 wo.forceFieldOpen = !open.empty() && std::atoi(open.c_str()) != 0;
                 wo.forceFieldFadePosition = wo.forceFieldOpen ? wo.forceFieldFadeMS : 0.0f;
                  wo.boundsRadius = std::sqrt(wo.scale.x * wo.scale.x +
                                              wo.scale.y * wo.scale.y +
                                              wo.scale.z * wo.scale.z) * 0.5f;
              }
            std::string datablock = getProp(obj.props, "datablock");
            std::string datablockLower = datablock;
            for (char& c : datablockLower)
                c = (char)std::tolower((unsigned char)c);
            if (missionClassIs(obj.className, "Item") && datablockLower == "flag") {
                const int team = CtfRuntime::missionFlagTeam(obj.objName);
                std::string teamName;
                if (auto* ts = ScriptEngine::instance().ts()) {
                    teamName = ts->getGlobal(
                        "$Host::teamName[" + std::to_string(team) + "]").toString();
                }
                if (teamName.empty())
                    teamName = team == 2 ? "Inferno" : "Storm";
                wo.label = teamName + " Flag";
                if (Engine::instance().game().isMapperMode())
                    wo.animName.clear();
            }
             wo.collidable = authoredCollidable(obj, !missionClassIs(obj.className, "Item"));
             wo.itemPickup = missionClassIs(obj.className, "Item");
             if (missionClassIs(obj.className, "WayPoint")) wo.collidable = false;

            // Find matching shape
            for (auto& s : shapes) {
                if (s.name == wo.shapeName) {
                    wo.shape = &s;
                    // The DTS sequence owns default object visibility and
                    // assembled geometry for mission shapes such as turrets
                    // and stations. Use its native default sequence in all
                    // world modes; do not infer an animation name externally.
                    if (wo.animName.empty()) wo.animName = defaultMissionAnimation(wo.shape);
                    if (Engine::instance().game().isMapperMode() && !wo.animName.empty()) {
                        if (const auto* animation = findAnimation(*wo.shape, wo.animName.c_str()))
                            wo.animTime = animation->looping
                                ? animation->duration * 0.5f
                                : animation->duration;
                    }
                    break;
                }
            }
             if (missionClassIs(obj.className, "Turret")) {
                wo.mountedShapeName = getProp(obj.props, "initialbarrel");
                const auto* barrelPath = findDatablockShape(datablockShapes, wo.mountedShapeName);
                std::string mountedPath = barrelPath ? *barrelPath : "";
                if (!mountedPath.empty()) {
                    std::string name = mountedPath;
                     name = normalizeShapePath(name);
                    for (auto& s : shapes)
                        if (s.name == name) { wo.mountedShape = &s; break; }
                }
                Console::instance().printf(LogLevel::Info,
                    "  turret mount: base=%s barrel=%s resolved=%s loaded=%s mount0=%d mountpoint=%d",
                    wo.shapeName.c_str(), wo.mountedShapeName.c_str(), mountedPath.c_str(),
                    wo.mountedShape && wo.mountedShape->loaded ? "yes" : "no",
                     wo.shape ? wo.shape->findNode("mount0") : -1,
                     wo.mountedShape ? wo.mountedShape->findNode("Mountpoint") : -1);
                Console::instance().printf(LogLevel::Info,
                    "  turret transform axis=(%.3f %.3f %.3f) angle=%.1f",
                    wo.rot.x, wo.rot.y, wo.rot.z, wo.rotAngleDeg);
            }
            if (wo.shapeName.find("station_inv") != std::string::npos)
                Console::instance().printf(LogLevel::Info,
                    "  station transform axis=(%.3f %.3f %.3f) angle=%.1f",
                    wo.rot.x, wo.rot.y, wo.rot.z, wo.rotAngleDeg);
            addObject(wo);
            if (wo.shape) {
                Console::instance().printf(LogLevel::Info, "  placed: %s (%s) at (%.1f, %.1f, %.1f)",
                    wo.shapeName.c_str(), obj.className.c_str(), wo.pos.x, wo.pos.y, wo.pos.z);
            } else if (!wo.shapeName.empty()) {
                Console::instance().printf(LogLevel::Debug, "  placed (no shape): %s (%s) at (%.1f, %.1f, %.1f)",
                    wo.shapeName.c_str(), obj.className.c_str(), wo.pos.x, wo.pos.y, wo.pos.z);
            }
        }

        // Mission particle dummies and lightning are runtime effects, not
        // renderable shapes. Resolve their authored datablocks from the
        // already executed TorqueScript object table.
        auto loadParticle = [&](const ScriptObject* object,
                                V12::DecodedDataBlock::ParticleData& particle) {
            if (!object) return false;
            particle.dragCoefficient = scriptFloat(object, "dragCoefficient");
            particle.windCoefficient = scriptFloat(object, "windCoefficient");
            particle.gravityCoefficient = scriptFloat(object, "gravityCoefficient");
            particle.inheritedVelFactor = scriptFloat(object, "inheritedVelFactor");
            particle.constantAcceleration = scriptFloat(object, "constantAcceleration");
            particle.lifetimeMS = (uint32_t)std::max(0.0f, scriptFloat(object, "lifetimeMS"));
            particle.lifetimeVarianceMS = (uint32_t)std::max(0.0f, scriptFloat(object, "lifetimeVarianceMS"));
            particle.spinSpeed = scriptFloat(object, "spinSpeed");
            particle.spinRandomMin = scriptFloat(object, "spinRandomMin");
            particle.spinRandomMax = scriptFloat(object, "spinRandomMax");
            particle.useInvAlpha = scriptBool(object, "useInvAlpha");
            if (const auto* texture = scriptField(object, "textureName"))
                particle.textures.push_back(texture->toString());
            for (int i = 0; i < 8; ++i) {
                const std::string suffix = "[" + std::to_string(i) + "]";
                const auto* color = scriptField(object, "colors" + suffix);
                const auto* size = scriptField(object, "sizes" + suffix);
                const auto* time = scriptField(object, "times" + suffix);
                if (!color && !size && !time) break;
                V12::DecodedDataBlock::ParticleKey key;
                if (color) sscanf(color->toString().c_str(), "%f %f %f %f", &key.red, &key.green, &key.blue, &key.alpha);
                if (size) key.size = size->toFloat();
                if (time) key.time = time->toFloat();
                 // Mission scripts use metres; network datablocks use size/50.
                 key.size /= 50.0f;
                 particle.keys.push_back(key);
            }
            return !particle.textures.empty() || !particle.keys.empty();
        };
        auto loadEmitter = [&](const ScriptObject* object, EffectEmitter& emitter) {
            if (!object) return false;
            emitter.emitter.ejectionPeriodMS = (uint32_t)std::max(1.0f, scriptFloat(object, "ejectionPeriodMS", 1));
            emitter.emitter.periodVariance = (uint32_t)std::max(0.0f, scriptFloat(object, "periodVarianceMS"));
            emitter.emitter.ejectionVelocity = (uint32_t)std::lround(std::max(0.0f, scriptFloat(object, "ejectionVelocity")) * 100.0f);
            emitter.emitter.velocityVariance = (uint32_t)std::lround(std::max(0.0f, scriptFloat(object, "velocityVariance")) * 100.0f);
            emitter.emitter.ejectionOffset = (uint32_t)std::lround(std::max(0.0f, scriptFloat(object, "ejectionOffset")) * 100.0f);
            emitter.emitter.thetaMin = (uint32_t)std::max(0.0f, scriptFloat(object, "thetaMin"));
            emitter.emitter.thetaMax = (uint32_t)std::max(0.0f, scriptFloat(object, "thetaMax"));
            emitter.emitter.phiReferenceVel = (uint32_t)std::max(0.0f, scriptFloat(object, "phiReferenceVel"));
            emitter.emitter.phiVariance = (uint32_t)std::max(0.0f, scriptFloat(object, "phiVariance"));
            emitter.emitter.orientParticles = scriptBool(object, "orientParticles");
            emitter.emitter.orientOnVelocity = scriptBool(object, "orientOnVelocity");
            emitter.emitter.useEmitterSizes = scriptBool(object, "useEmitterSizes");
            emitter.emitter.useEmitterColors = scriptBool(object, "useEmitterColors");
            emitter.emitter.lifetimeMS = (uint32_t)std::max(0.0f, scriptFloat(object, "lifetimeMS"));
            emitter.emitter.lifetimeVarianceMS = (uint32_t)std::max(0.0f, scriptFloat(object, "lifetimeVarianceMS"));
            const auto* particle = scriptField(object, "particles");
            return particle && loadParticle(findScriptObject(particle->toString()), emitter.particle);
        };
        for (const auto& obj : objects) {
             if (missionClassIs(obj.className, "ParticleEmissionDummy") ||
                 missionClassIs(obj.className, "ParticleEmitter")) {
                std::string name = getProp(obj.props, "emitter");
                if (name.empty()) name = getProp(obj.props, "datablock");
                EffectEmitter emitter;
                if (!loadEmitter(findScriptObject(name), emitter)) continue;
                emitter.pos = Math::torquePointToYUp(parsePos(getProp(obj.props, "position")));
                Point3F axis{0, 0, 1}; float angle = 0.0f;
                sscanf(getProp(obj.props, "rotation").c_str(), "%f %f %f %f", &axis.x, &axis.y, &axis.z, &angle);
                emitter.axis = Math::torqueRotationToYUp(axis, -Math::DEG2RAD(angle))
                    .transformNormal(Math::torquePointToYUp({0, 0, 1}));
                const float length = std::sqrt(emitter.axis.x * emitter.axis.x + emitter.axis.y * emitter.axis.y + emitter.axis.z * emitter.axis.z);
                if (length > 0.0001f) { emitter.axis.x /= length; emitter.axis.y /= length; emitter.axis.z /= length; }
                for (const auto& textureName : emitter.particle.textures) {
                    std::vector<uint32_t> frames; std::vector<float> durations;
                    Engine::instance().renderer().loadTextureFrames(textureName.c_str(), frames, durations);
                    emitter.textures.insert(emitter.textures.end(), frames.begin(), frames.end());
                    emitter.textureDurations.insert(emitter.textureDurations.end(), durations.begin(), durations.end());
                }
                if (!emitter.textures.empty()) emitter.texture = emitter.textures.front();
                effectEmitters.push_back(std::move(emitter));
             } else if (missionClassIs(obj.className, "Lightning")) {
                addSceneLightning([&](const char* field) { return getProp(obj.props, field); });
            }
        }
        if (!effectEmitters.empty() || !effectLightnings.empty())
            Console::instance().printf(LogLevel::Info, "  mission effects: %zu particle emitters, %zu lightning objects",
                                       effectEmitters.size(), effectLightnings.size());

        // Register static objects with the interior zone that contains them.
        // This is the small SceneGraph equivalent of InteriorInstance::scopeObject.
        for (size_t managerIndex = 0; managerIndex < worldObjects.size(); managerIndex++) {
            auto& manager = worldObjects[managerIndex];
            if (!manager.shape || !manager.shape->loaded || !manager.shape->isInterior ||
                manager.shape->interiorBSP.empty()) continue;
            MatrixF managerModel;
            if (manager.rotAngleDeg != 0 && (manager.rot.x != 0 || manager.rot.y != 0 || manager.rot.z != 0)) {
                Point3F axis = manager.rot;
                const float length = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
                if (length > 0.0001f) {
                    axis.x /= length; axis.y /= length; axis.z /= length;
                    managerModel = Math::torqueRotationToYUp(axis, -Math::DEG2RAD(manager.rotAngleDeg));
                }
            }
            managerModel.setTranslation({manager.pos.x, manager.pos.z, -manager.pos.y});
            if (manager.scale.x != 1.0f || manager.scale.y != 1.0f || manager.scale.z != 1.0f)
                managerModel = managerModel * Math::torqueScaleToYUp(manager.scale);
            managerModel = managerModel * manager.shape->upOrientation();
            const MatrixF inverseManager = managerModel.inverse();
            for (auto& object : worldObjects) {
                if (&object == &manager || object.zoneManager >= 0 || !object.shape) continue;
                const Point3F worldPosition{object.pos.x, object.pos.z, -object.pos.y};
                const int zone = manager.shape->interiorZoneForPoint(inverseManager.transform(worldPosition));
                if (zone >= 0) {
                    object.zoneManager = (int)managerIndex;
                    object.interiorZone = zone;
                }
            }
        }

        // Track pickups separately from their visual. Native Item shapes are
        // rendered as WorldObjects, while shape-less items use the proxy below.
        for (auto& obj : objects) {
             if (!missionClassIs(obj.className, "Item")) continue;
            std::string db = getProp(obj.props, "datablock");
            std::string posStr = getProp(obj.props, "position");

             Point3F itemPos = parsePos(posStr);
             const ItemKind kind = classifyItemKind(db);
             if (kind == ItemKind::None)
                 continue;
             ItemPickup::Type type = kind == ItemKind::Health ? ItemPickup::Health
                 : kind == ItemKind::Energy ? ItemPickup::Energy : ItemPickup::Ammo;

              ItemPickup item;
              item.pos = itemWorldPosition(itemPos);
             item.type = type;
             // The generic ItemPickup default is the health/energy amount.
             // Ammo datablocks use the smaller native fallback even when the
             // script datablock is unavailable entirely.
             item.amount = defaultItemPickupAmount(kind);
              if (ScriptObject* script = ScriptEngine::instance().findObject(db.c_str())) {
                  auto number = [&](const char* field, float fallback) {
                      // Torque datablock fields are case-insensitive.  Do not
                      // make custom ItemData spellings fall back to stock
                      // values merely because their key capitalization differs.
                      const auto* value = scriptField(script, field);
                      return value ? value->toFloat() : fallback;
                  };
                  item.amount = itemPickupAmount(kind, number("amount", item.amount));
                  item.respawnDelay = itemRespawnDelay(
                      number("respawnTime", number("respawn", item.respawnDelay)));
             }
             for (size_t i = 0; i < worldObjects.size(); ++i) {
                 auto& wo = worldObjects[i];
                  if (wo.itemPickup && std::abs(wo.pos.x - itemPos.x) < 0.01f &&
                      std::abs(wo.pos.y - itemPos.y) < 0.01f &&
                      std::abs(wo.pos.z - itemPos.z) < 0.01f) {
                      item.worldObjectIndex = (int)i;
                      item.active = wo.itemActive;
                      break;
                  }
             }
            items.push_back(item);
            Console::instance().printf(LogLevel::Debug, "  item (box): %s at (%.1f, %.1f, %.1f)",
                db.c_str(), item.pos.x, item.pos.y, item.pos.z);
        }

        // Build collision mesh from world objects with per-object transforms applied
        {
            std::vector<float> allVerts;
            std::vector<uint32_t> allIndices;
            uint32_t vertBase = 0;
            std::vector<float> fieldVerts;
            std::vector<uint32_t> fieldIndices;

            for (auto& wo : worldObjects) {
                if (!wo.collidable) continue;
                if (wo.forceField) {
                    MatrixF xform;
                    if (wo.rotAngleDeg != 0 && (wo.rot.x != 0 || wo.rot.y != 0 || wo.rot.z != 0)) {
                        Point3F axis = wo.rot;
                        const float length = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
                        if (length > 0.0001f) {
                            axis.x /= length; axis.y /= length; axis.z /= length;
                            xform = Math::torqueRotationToYUp(axis, -Math::DEG2RAD(wo.rotAngleDeg));
                        }
                    }
                    xform = xform * Math::torqueScaleToYUp(wo.scale);
                    xform.setTranslation(Math::torquePointToYUp(wo.pos));
                    const Point3F corners[8] = {
                        {0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0},
                        {0, 0, 1}, {1, 0, 1}, {1, 1, 1}, {0, 1, 1}
                    };
                    const uint32_t faces[] = {
                        0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6,
                        0, 4, 5, 0, 5, 1, 3, 2, 6, 3, 6, 7,
                        0, 3, 7, 0, 7, 4, 1, 5, 6, 1, 6, 2
                    };
                    const uint32_t base = (uint32_t)fieldVerts.size() / 3;
                    for (const auto& corner : corners) {
                        // The unit box is in Torque object space.
                        const Point3F v = xform.transform(Math::torquePointToYUp(corner));
                        fieldVerts.insert(fieldVerts.end(), {v.x, v.y, v.z});
                    }
                    for (const auto index : faces) fieldIndices.push_back(base + index);
                    continue;
                }
                if (!wo.shape || !wo.shape->loaded || !wo.shape->isInterior) continue;

                // Build transform matrix for this object (same as render code)
                MatrixF xform;
                xform.identity();
                if (wo.rotAngleDeg != 0 && (wo.rot.x != 0 || wo.rot.y != 0 || wo.rot.z != 0)) {
                    Point3F axis = wo.rot;
                    float len = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
                    if (len > 0.0001f) {
                        axis.x /= len; axis.y /= len; axis.z /= len;
                        xform = Math::torqueRotationToYUp(axis, -Math::DEG2RAD(wo.rotAngleDeg));
                    }
                }
                if (wo.scale.x != 1.0f || wo.scale.y != 1.0f || wo.scale.z != 1.0f) {
                    xform = xform * Math::torqueScaleToYUp(wo.scale);
                }
                xform.setTranslation(Math::torquePointToYUp(wo.pos));
                // DIF collision vertices remain in their native Torque frame.
                MatrixF fullXform = xform * Math::czUpToYUp();

                auto addCollisionVerts = [&](const std::vector<float>& cVerts, const std::vector<uint32_t>& cIndices) {
                    uint32_t base = vertBase;
                    for (size_t i = 0; i + 2 < cVerts.size(); i += 3) {
                        Point3F v = {cVerts[i], cVerts[i+1], cVerts[i+2]};
                        Point3F tv = fullXform.transform(v);
                        allVerts.push_back(tv.x);
                        allVerts.push_back(tv.y);
                        allVerts.push_back(tv.z);
                    }
                    for (auto idx : cIndices) allIndices.push_back(base + idx);
                    vertBase += (uint32_t)cVerts.size() / 3;
                };

                // Render triangles carry the lightmap data the shape lighting
                // probe samples under a roof, in both lighting modes.
                const int objectIndex = (int)(&wo - worldObjects.data());
                for (const auto& mesh : wo.shape->meshes) {
                    auto lightmapId = [&](const std::vector<int16_t>& indices) -> uint32_t {
                        const int index = mesh.materialIdx >= 0 && mesh.materialIdx < (int)indices.size()
                            ? indices[mesh.materialIdx] : -1;
                        return index >= 0 && index < (int)wo.shape->lightmaps.size() &&
                            wo.shape->lightmaps[index].loaded ? wo.shape->lightmaps[index].id : 0u;
                    };
                    for (size_t k = 0; k + 2 < mesh.indices.size(); k += 3) {
                        const auto& a = mesh.vertices[mesh.indices[k]];
                        const auto& b = mesh.vertices[mesh.indices[k + 1]];
                        const auto& c = mesh.vertices[mesh.indices[k + 2]];
                        CollisionTri tri;
                        tri.v0 = fullXform.transform(a.pos);
                        tri.v1 = fullXform.transform(b.pos);
                        tri.v2 = fullXform.transform(c.pos);
                        const Point3F e1{tri.v1.x - tri.v0.x, tri.v1.y - tri.v0.y, tri.v1.z - tri.v0.z};
                        const Point3F e2{tri.v2.x - tri.v0.x, tri.v2.y - tri.v0.y, tri.v2.z - tri.v0.z};
                        Point3F n{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
                        const float len = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
                        if (len < 1e-8f) continue;
                        tri.normal = {n.x / len, n.y / len, n.z / len};
                        lightProbeTris.push_back(tri);
                        LightProbeTriangle info;
                        info.uv[0] = a.uv2; info.uv[1] = b.uv2; info.uv[2] = c.uv2;
                        info.lightmap = lightmapId(wo.shape->materialLightmapIndex);
                        info.alarmLightmap = lightmapId(wo.shape->materialAlarmLightmapIndex);
                        info.object = objectIndex;
                        info.outsideVisible = mesh.interiorOutsideVisible;
                        lightProbeInfo.push_back(info);
                    }
                }

                if (!wo.shape->collisionVerts.empty() && !wo.shape->collisionIndices.empty()) {
                    addCollisionVerts(wo.shape->collisionVerts, wo.shape->collisionIndices);
                } else {
                    for (auto& mesh : wo.shape->meshes) {
                        std::vector<float> vData;
                        std::vector<uint32_t> iData;
                        for (auto& v : mesh.vertices) {
                            vData.push_back(v.pos.x);
                            vData.push_back(v.pos.y);
                            vData.push_back(v.pos.z);
                        }
                        for (auto idx : mesh.indices) iData.push_back(idx);
                        addCollisionVerts(vData, iData);
                    }
                }
            }

            if (!lightProbeTris.empty()) lightProbeGrid.build(lightProbeTris);
            // Mission lighting: the sun swept over the heightfield, with the
            // interiors as occluders (TerrainProxy::light).
            if (terrainBlock.loaded) {
                std::function<bool(const Point3F&)> occluder;
                Point3F lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
                for (const auto& tri : lightProbeTris)
                    for (const Point3F* v : {&tri.v0, &tri.v1, &tri.v2}) {
                        lo = {std::min(lo.x, v->x), std::min(lo.y, v->y), std::min(lo.z, v->z)};
                        hi = {std::max(hi.x, v->x), std::max(hi.y, v->y), std::max(hi.z, v->z)};
                    }
                Point3F L = sunLightDir;
                const float len = std::sqrt(L.x * L.x + L.y * L.y + L.z * L.z);
                if (!lightProbeTris.empty() && len > 0.0f && L.y > 0.0f) {
                    L = {L.x / len, L.y / len, L.z / len};
                    occluder = [this, lo, hi, L](const Point3F& p) {
                        // Above every roof nothing can shade the point.
                        if (p.y > hi.y) return false;
                        // Only rays that meet the interiors' union box are cast.
                        float t0 = 0.0f, t1 = (hi.y - p.y) / L.y + 1.0f;
                        const float o[3] = {p.x, p.y, p.z}, d[3] = {L.x, L.y, L.z};
                        const float bmin[3] = {lo.x, lo.y, lo.z}, bmax[3] = {hi.x, hi.y, hi.z};
                        for (int a = 0; a < 3; ++a) {
                            if (std::fabs(d[a]) < 1e-8f) {
                                if (o[a] < bmin[a] || o[a] > bmax[a]) return false;
                                continue;
                            }
                            float n = (bmin[a] - o[a]) / d[a], f = (bmax[a] - o[a]) / d[a];
                            if (n > f) std::swap(n, f);
                            t0 = std::max(t0, n); t1 = std::min(t1, f);
                            if (t0 > t1) return false;
                        }
                        float t; Point3F pos, normal;
                        return lightProbeGrid.raycast(lightProbeTris, p, L, (hi.y - p.y) / L.y + 1.0f, t, pos, normal);
                    };
                }
                terrainBlock.bakeLightmap(occluder);
            }
            if (!allIndices.empty() || !fieldIndices.empty()) {
                interiorCollision.addMesh(allVerts.data(), (int)allVerts.size(), allIndices.data(), (int)allIndices.size());
                interiorCollision.addMesh(fieldVerts.data(), (int)fieldVerts.size(), fieldIndices.data(),
                                          (int)fieldIndices.size(), true);
                interiorCollision.build();
                Console::instance().printf(LogLevel::Info, "Collision mesh built: %zu triangles", interiorCollision.triangles.size());
            }
        }

    } else {
        Console::instance().printf(LogLevel::Warn, "No mission file found for '%s', skipping terrain/sky/fog setup", mapName);
    }

    // Generate terrain only if we have a real mission (skip for missing .mis in demo playback)
    if (missionHasTerrainBlock && !terrainBlock.loaded) {
        terrainBlock.load(nullptr, 0);
    }

    // Load sky from mission materialList
    std::vector<std::string> skyFaces;
    std::string emapPath;
    std::vector<std::string> cloudPaths;
    if (!skyMaterialList.empty()) {
        // Try to load the DML file
        std::string dmlPath = "textures/" + skyMaterialList;
        Console::instance().printf(LogLevel::Debug, "  reading DML: %s", dmlPath.c_str());
        auto dmlData = fs.read(dmlPath.c_str());
        Console::instance().printf(LogLevel::Debug, "  DML read returned %zu bytes", dmlData.size());
        if (dmlData.empty()) {
            dmlPath = skyMaterialList;
            Console::instance().printf(LogLevel::Debug, "  trying DML: %s", dmlPath.c_str());
            dmlData = fs.read(dmlPath.c_str());
            Console::instance().printf(LogLevel::Debug, "  DML read returned %zu bytes", dmlData.size());
        }
        if (!dmlData.empty()) {
            std::string dmlContent((const char*)dmlData.data(), dmlData.size());
            // Parse all lines from DML: first 6 = cubemap faces, 7th = emap,
            // 8-10 = cloud layers. Comments and blanks do not consume slots.
            const auto entries = parseSkyMaterialList(dmlContent);
            const auto& faceNames = entries.faces;
            emapPath = entries.environment;
            cloudPaths = entries.clouds;

            Console::instance().printf(LogLevel::Debug, "  DML face names (%zu):", faceNames.size());
            for (auto& fn : faceNames) Console::instance().printf(LogLevel::Debug, "    '%s'", fn.c_str());

            if (faceNames.size() >= 6) {
                // A material list may name a face with its extension
                // (Starfallen.dml); the name as written comes first.
                std::vector<std::string> exts = {"", ".png", ".jpg", ".bm8"};
                for (auto& fn : faceNames) {
                    bool found = false;
                    for (auto& ext : exts) {
                        std::string texPath = "textures/" + fn + ext;
                        Console::instance().printf(LogLevel::Debug, "  trying: %s", texPath.c_str());
                        auto test = fs.read(texPath.c_str());
                        if (!test.empty()) {
                            Console::instance().printf(LogLevel::Debug, "  FOUND: %s (%zu bytes)", texPath.c_str(), test.size());
                            skyFaces.push_back(texPath);
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        for (auto& ext : exts) {
                            std::string texPath = fn + ext;
                            Console::instance().printf(LogLevel::Debug, "  trying (no prefix): %s", texPath.c_str());
                            auto test = fs.read(texPath.c_str());
                            if (!test.empty()) {
                                Console::instance().printf(LogLevel::Debug, "  FOUND: %s (%zu bytes)", texPath.c_str(), test.size());
                                skyFaces.push_back(texPath);
                                found = true;
                                break;
                            }
                        }
                    }
                    if (!found) {
                        Console::instance().printf(LogLevel::Debug, "  NOT FOUND: %s", fn.c_str());
                        skyFaces.clear(); break;
                    }
                }
            } else {
                Console::instance().printf(LogLevel::Warn, "  DML has < 6 face names (%zu)", faceNames.size());
            }
        }
    }

    if (skyFaces.size() < 6 && !skyMaterialList.empty())
        Console::instance().printf(LogLevel::Error, "Sky: materialList '%s' could not be resolved", skyMaterialList.c_str());

    if (skyFaces.size() >= 6) {
        skyBox.load(skyFaces);
        Console::instance().printf(LogLevel::Info, "  sky loaded from: %s", skyMaterialList.c_str());

        const std::vector<std::string> exts = {".png", ".jpg", ".bm8"};
        // Load environment map (sphere map) from DML line 7
        if (!emapPath.empty()) {
            std::string emapFullPath;
            // Try textures/<path>.<ext> first
            for (auto& ext : exts) {
                std::string p = "textures/" + emapPath + ext;
                Console::instance().printf(LogLevel::Debug, "  trying emap: %s", p.c_str());
                auto ed = fs.read(p.c_str());
                if (!ed.empty()) {
                    emapFullPath = p;
                    skyBox.emap.load(ed.data(), ed.size());
                    Console::instance().printf(LogLevel::Info, "  emap loaded: %s (%zu bytes)", p.c_str(), ed.size());
                    break;
                }
            }
            if (emapFullPath.empty()) {
                // Try without textures/ prefix
                for (auto& ext : exts) {
                    std::string p = emapPath + ext;
                    Console::instance().printf(LogLevel::Debug, "  trying emap (no prefix): %s", p.c_str());
                    auto ed = fs.read(p.c_str());
                    if (!ed.empty()) {
                        skyBox.emap.load(ed.data(), ed.size());
                        Console::instance().printf(LogLevel::Info, "  emap loaded: %s (%zu bytes)", p.c_str(), ed.size());
                        break;
                    }
                }
            }
            if (!skyBox.emap.loaded) {
                Console::instance().printf(LogLevel::Warn,
                    "  native environment map not found: %s", emapPath.c_str());
            }

        }

        // Cloud layers are independent of the optional environment map.
        // Stock DML files commonly omit the emap while still defining clouds.
        for (size_t ci = 0; ci < cloudPaths.size() && ci < 3; ci++) {
            Sky::CloudLayer layer;
            layer.speed = cloudSpeeds[ci];
            layer.height = cloudHeights[ci];

            bool found = false;
            for (auto& ext : exts) {
                std::string texPath = "textures/" + cloudPaths[ci] + ext;
                auto td = fs.read(texPath.c_str());
                if (!td.empty()) {
                    layer.texture.load(td.data(), td.size(), true);
                    if (layer.texture.loaded) {
                        layer.texture.buildCloudShapeMap(layer.shapeMap);
                        std::vector<uint8_t>().swap(layer.texture.decodedRgba);
                        Console::instance().printf(LogLevel::Info, "  cloud layer %zu loaded: %s", ci, texPath.c_str());
                        found = true;
                        break;
                    }
                }
            }
            if (!found) {
                for (auto& ext : exts) {
                    std::string texPath = cloudPaths[ci] + ext;
                    auto td = fs.read(texPath.c_str());
                    if (!td.empty()) {
                        layer.texture.load(td.data(), td.size(), true);
                        if (layer.texture.loaded) {
                            layer.texture.buildCloudShapeMap(layer.shapeMap);
                            std::vector<uint8_t>().swap(layer.texture.decodedRgba);
                            Console::instance().printf(LogLevel::Info, "  cloud layer %zu loaded: %s", ci, texPath.c_str());
                            found = true;
                            break;
                        }
                    }
                }
            }
            if (!found) {
                Console::instance().printf(LogLevel::Debug, "  cloud layer %zu NOT FOUND: %s", ci, cloudPaths[ci].c_str());
            }
            skyBox.cloudLayers.push_back(std::move(layer));
        }
    } else {
        Console::instance().printf(LogLevel::Info, "Sky: the mission names no material list");
    }

    loaded = true;
    Console::instance().printf(LogLevel::Info, "Map loaded: %s", mapName);
    if (auto* ts = Engine::instance().script().ts())
        ts->dispatchMissionCallback("onMissionStart", {VMValue(mapName ? mapName : "")});
    return true;
}

bool World::loadTerrain(const char* mapName) {
    // Headless terrain-only loader: parse the mission, find the TerrainBlock, and
    // load just the heightfield. Avoids shape/material/GL loading so a dedicated
    // server can register an authoritative ground-height callback.
    auto& fs = Engine::instance().fs();
    std::string misPath;
    std::string misData;
    if (!resolveMissionFile(fs, mapName ? mapName : "", misPath, misData)) return false;

    auto objects = parseMisFile(misData);
    MisObject* terrainObj = findObject(objects, "TerrainBlock");
    if (!terrainObj) return false;

    std::string terrainFile = getProp(terrainObj->props, "terrainfile");
    std::string sqStr = getProp(terrainObj->props, "squaresize");
    if (!sqStr.empty()) terrainBlock.squareSize = (float)std::atof(sqStr.c_str());
    terrainBlock.setEmptySquareRuns(
        parseEmptySquareRuns(getProp(terrainObj->props, "emptysquares")));
    std::string hsStr = getProp(terrainObj->props, "heightscale");
    if (!hsStr.empty()) terrainBlock.heightScale = (float)std::atof(hsStr.c_str());
    std::string posStr = getProp(terrainObj->props, "position");
    if (!posStr.empty()) {
        float px, py, pz;
        if (sscanf(posStr.c_str(), "%f %f %f", &px, &py, &pz) == 3)
            terrainBlock.worldOffset = {px, pz, -py};
    }

    const std::vector<std::string> terPaths = terrainAssetCandidates(terrainFile);
    for (auto& tp : terPaths) {
        auto terData = fs.read(tp.c_str());
        if (!terData.empty()) { terrainBlock.load(terData.data(), terData.size()); break; }
    }
    if (!terrainBlock.loaded)
        Console::instance().printf(LogLevel::Warn,
            "Server: required terrain asset '%s' could not be resolved", terrainFile.c_str());
    if (terrainBlock.loaded)
        Console::instance().printf(LogLevel::Info, "Server terrain loaded from '%s'", mapName);
    else
        return false;

    // Server needs MissionArea for boundary checks
    MisObject* maObj = findObject(objects, "MissionArea");
    if (maObj) {
        std::string areaStr = getProp(maObj->props, "area");
        if (!areaStr.empty()) {
            float ax, ay, aw, ah;
            if (sscanf(areaStr.c_str(), "%f %f %f %f", &ax, &ay, &aw, &ah) == 4) {
                missionArea.valid = true;
                missionArea.x = ax;
                missionArea.z = -ay;
                missionArea.width = aw;
                missionArea.height = ah;
            }
            // Load GameGrid texture
            auto gridData = fs.read("textures/special/GameGrid.png");
            if (!gridData.empty()) {
                terrainBlock.gameGrid.load(gridData.data(), gridData.size());
            }
        }
    }

    return terrainBlock.loaded;
}

void World::update(float dt) {
    // Keep all world-owned timers on the same bounded simulation tick as
    // movement and projectiles.  Without this, a paused/invalid frame can
    // poison effect timers, while a hitch can teleport bots and animation.
    dt = precipitationDelta(dt);
    if (dt <= 0.0f) return;
    if (fog.transitioning) {
        fog.transitionElapsed = std::min(fog.transitionElapsed + std::max(0.0f, dt),
                                          fog.transitionDuration);
        const float t = fog.transitionDuration > 0.0f
            ? fog.transitionElapsed / fog.transitionDuration : 1.0f;
        fog.density = Math::lerp(fog.transitionStartDensity,
                                 fog.transitionTargetDensity, t);
        fog.color = {
            Math::lerp(fog.transitionStartColor.r, fog.transitionTargetColor.r, t),
            Math::lerp(fog.transitionStartColor.g, fog.transitionTargetColor.g, t),
            Math::lerp(fog.transitionStartColor.b, fog.transitionTargetColor.b, t),
            Math::lerp(fog.transitionStartColor.a, fog.transitionTargetColor.a, t)};
        fog.distance = fog.density > 0.0f ? 1.0f / fog.density : 0.0f;
        if (t >= 1.0f) fog.transitioning = false;
    }
    auto managerModel = [](const WorldObject& manager) {
        MatrixF model;
        if (manager.rotAngleDeg != 0 && (manager.rot.x != 0 || manager.rot.y != 0 || manager.rot.z != 0)) {
            Point3F axis = manager.rot;
            const float length = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
            if (length > 0.0001f) {
                axis.x /= length; axis.y /= length; axis.z /= length;
                model = Math::torqueRotationToYUp(axis, -Math::DEG2RAD(manager.rotAngleDeg));
            }
        }
        model.setTranslation({manager.pos.x, manager.pos.z, -manager.pos.y});
        if (manager.scale.x != 1.0f || manager.scale.y != 1.0f || manager.scale.z != 1.0f)
            model = model * Math::torqueScaleToYUp(manager.scale);
        return model * manager.shape->upOrientation();
    };
    for (size_t objectIndex = 0; objectIndex < worldObjects.size(); objectIndex++) {
        auto& object = worldObjects[objectIndex];
        if (!object.shape) continue;
        object.interiorZone = -1;
        if (object.zoneManager >= 0 && object.zoneManager < (int)worldObjects.size() &&
            worldObjects[object.zoneManager].shape && worldObjects[object.zoneManager].shape->isInterior) {
            auto& manager = worldObjects[object.zoneManager];
            const Point3F local = managerModel(manager).inverse().transform(
                {object.pos.x, object.pos.z, -object.pos.y});
            object.interiorZone = manager.shape->interiorZoneForPoint(local);
            if (object.interiorZone >= 0) continue;
        }
        object.zoneManager = -1;
        for (size_t managerIndex = 0; managerIndex < worldObjects.size(); managerIndex++) {
            if (managerIndex == objectIndex) continue;
            auto& manager = worldObjects[managerIndex];
            if (!manager.shape || !manager.shape->loaded || !manager.shape->isInterior ||
                manager.shape->interiorBSP.empty()) continue;
            const Point3F local = managerModel(manager).inverse().transform(
                {object.pos.x, object.pos.z, -object.pos.y});
            const int zone = manager.shape->interiorZoneForPoint(local);
            if (zone >= 0) {
                object.zoneManager = (int)managerIndex;
                object.interiorZone = zone;
                break;
            }
        }
    }

    // Trigger callbacks are local scene behavior.  Network ghost creation and
    // deletion remain owned by the protocol; only already-visible player ghosts
    // participate here, so this cannot manufacture network state.
    if (!Engine::instance().game().isMapperMode()) {
        auto transformTrigger = [](const WorldObject& object, const Point3F& local) {
            Point3F axis = object.rot;
            const float length = std::sqrt(axis.x*axis.x + axis.y*axis.y + axis.z*axis.z);
            MatrixF rotation;
            if (length > 0.0001f) {
                axis.x /= length; axis.y /= length; axis.z /= length;
                rotation = Math::torqueRotationToYUp(axis, -Math::DEG2RAD(object.rotAngleDeg));
            }
            const Point3F converted = triggerLocalPointToYUp(local, object.scale);
            const Point3F rotated = rotation.transform(converted);
            return Point3F{rotated.x + Math::torquePointToYUp(object.pos).x,
                           rotated.y + Math::torquePointToYUp(object.pos).y,
                           rotated.z + Math::torquePointToYUp(object.pos).z};
        };
        auto dispatch = [](const WorldObject& trigger, const char* event,
                           const std::string& actor) {
            auto* ts = ScriptEngine::instance().ts();
            if (!ts) return;
            const std::string names[] = {trigger.objectName + "::" + event,
                                         trigger.className + "::" + event};
            for (const auto& name : names) {
                if (name.size() <= std::strlen(event) + 2 || !ts->hasFunction(name)) continue;
                ts->callFunction(name, {VMValue(trigger.objectName), VMValue(actor)});
                break;
            }
        };
        std::vector<std::pair<std::string, Point3F>> actors;
        const Point3F player = Engine::instance().game().player().position();
        if (triggerActorIsActive(!Engine::instance().game().player().isDead()))
            actors.push_back({"Player", player});
        for (int index : Engine::instance().game().getLiveGhostIndices()) {
            const GhostEntry* ghost = Engine::instance().game().getLiveGhost(index);
             // MPBs and AIPlayers derive from Player in stock Tribes 2.  They
             // must participate in mission trigger volumes just like a human
             // player; filtering on the exact base class makes bot/vehicle
             // missions silently miss onEnter/onLeave callbacks.
              if (!ghost || !ObserverParity::isPositionReady(ghost->hasPosition) ||
                  !ObserverParity::isPlayerTarget(
                      ghost->className, ghost->damageState)) continue;
             // Trigger evaluation runs before the render interpolation pass.
             // Using renderPos here leaves remote players at their previous
             // (often zero) position for one or more frames, so mission
             // triggers fail to fire reliably in multiplayer.
              actors.push_back({std::to_string(index),
                                triggerNetworkPointToYUp({ghost->position.x,
                                                         ghost->position.y,
                                                         ghost->position.z})});
        }
         for (auto& trigger : worldObjects) {
             if (!trigger.triggerVolume) continue;
            std::vector<Point3F> transformed;
            transformed.reserve(trigger.trigger.vertices.size());
            for (const auto& vertex : trigger.trigger.vertices)
                transformed.push_back(transformTrigger(trigger, vertex));
            const TriggerPolyhedron worldHull = triggerFromVertices(transformed);
            std::unordered_set<std::string> current;
              const bool active = !missionClassIs(trigger.className, "PhysicalZone") ||
                                  trigger.physicalActive;
             for (const auto& actor : actors) {
                 const bool inside = active && worldHull.contains(actor.second);
                 if (inside) current.insert(actor.first);
             }
              const auto transitions = triggerTransitions(trigger.triggerOccupants, current);
              for (const auto& actor : transitions.entered) dispatch(trigger, "onEnter", actor);
              for (const auto& actor : transitions.left) dispatch(trigger, "onLeave", actor);
              trigger.triggerOccupants = std::move(current);
          }
      }

    // Update item pickups
    for (auto& item : items) {
        // Script deactivation is persistent; only advance respawn state for
        // items that are currently enabled by their mission object.
        if (!item.enabled) continue;
        if (!item.active) {
            if (itemRespawnReady(item.respawnTimer, dt)) {
                item.active = true;
                if (item.worldObjectIndex >= 0 && item.worldObjectIndex < (int)worldObjects.size())
                    worldObjects[item.worldObjectIndex].itemActive = true;
            } else {
                item.respawnTimer -= dt;
            }
            continue;
        }

        // Check player proximity
        auto& game = Engine::instance().game();
        const bool missionVisible = item.worldObjectIndex < 0 ||
            item.worldObjectIndex >= (int)worldObjects.size() ||
            worldObjects[item.worldObjectIndex].visible;
        if (!itemCanBeCollected(item.enabled, item.active, missionVisible)) continue;
        // Dead ShapeBases cannot collect items; otherwise a health pickup is
        // consumed even though applyDamage intentionally ignores dead players.
        if (game.isMapperMode() || game.player().isDead()) continue;
        const Point3F& ppos = game.player().position();
        float dx = item.pos.x - ppos.x;
        float dy = item.pos.y - ppos.y;
        float dz = item.pos.z - ppos.z;
        float dist = sqrtf(dx * dx + dy * dy + dz * dz);

        if (itemWithinPickupRange(dist)) {
            const ItemKind kind = item.type == ItemPickup::Health ? ItemKind::Health :
                item.type == ItemPickup::Energy ? ItemKind::Energy : ItemKind::Ammo;
            int32_t currentWeapon = game.player().currentWeapon();
            float current = 0.0f;
            float maximum = 0.0f;
            bool hasAmmoWeapon = false;
            if (kind == ItemKind::Health) {
                current = game.player().health();
                // PlayerData::maxDamage is the ShapeBase health cap.  Health
                // items must use the authored armor maximum, not the stock
                // 100-point default, or high-health armor can never refill.
                maximum = game.player().maxHealth();
            } else if (kind == ItemKind::Energy) {
                current = game.player().energy();
                maximum = game.player().maxEnergy();
            } else if (currentWeapon >= 0 && currentWeapon < (int32_t)game.player().weaponCount()) {
                const int weaponType = game.player().weapon(currentWeapon).type;
                if (weaponType >= 0 && weaponType < gWeaponCount &&
                    weaponAcceptsAmmoPickup(gWeaponTable[weaponType])) {
                    hasAmmoWeapon = true;
                    current = (float)game.player().weapon(currentWeapon).ammo;
                    maximum = (float)gWeaponTable[weaponType].maxAmmo;
                }
            }
            if (!itemPickupWouldApply(kind, current, item.amount, maximum) ||
                (kind == ItemKind::Ammo && !hasAmmoWeapon)) continue;

            item.active = false;
            item.respawnTimer = item.respawnDelay;
            if (item.worldObjectIndex >= 0 && item.worldObjectIndex < (int)worldObjects.size())
                worldObjects[item.worldObjectIndex].itemActive = false;

            switch (item.type) {
                case ItemPickup::Health:
                    game.player().applyDamage(-item.amount); // negative = heal
                    break;
                case ItemPickup::Energy:
                    game.player().setEnergy(applyItemAmount(ItemKind::Energy, game.player().energy(),
                                                             item.amount, game.player().maxEnergy()));
                    break;
                case ItemPickup::Ammo: {
                    int32_t cw = currentWeapon;
                    if (cw >= 0 && cw < (int32_t)game.player().weaponCount()) {
                        const int weaponType = game.player().weapon(cw).type;
                        const float maxAmmo = weaponType >= 0 && weaponType < gWeaponCount
                            ? (float)gWeaponTable[weaponType].maxAmmo : 0.0f;
                        game.player().weapon(cw).ammo = (int)applyItemAmount(
                            ItemKind::Ammo, (float)game.player().weapon(cw).ammo, item.amount, maxAmmo);
                    }
                    // Keep each weapon slot's reserve independent.  Updating
                    // every active slot made a pickup overwrite unrelated
                    // weapon counters with the currently selected weapon's
                    // ammo.
                    game.player().updateWeaponHud();
                    break;
                }
            }

            Console::instance().printf(LogLevel::Debug, "Picked up item at (%.1f, %.1f, %.1f)",
                item.pos.x, item.pos.y, item.pos.z);
        }
    }

    // Update explosions
    for (auto& e : explosions) {
        e.lifetime -= dt;
        e.radius += dt * 4.0f;
    }
    explosions.erase(
        std::remove_if(explosions.begin(), explosions.end(),
            [](const Explosion& e) { return e.lifetime <= 0; }),
        explosions.end()
    );

    // Update projectiles
    for (auto& p : projList) {
        if (!p.active) continue;
        updateProjectile(p, dt);
        if (!p.active) continue;

        // Spawn trail particles
        // Native projectile emitters are time based, not rand() based.
        {
            ColorF trailColor;
            switch (p.type) {
                case ProjectileType::Disc:    trailColor = {1.0f, 0.6f, 0.1f, 0.6f}; break;
                case ProjectileType::Bolt:    trailColor = {0.2f, 0.8f, 1.0f, 0.6f}; break;
                case ProjectileType::Grenade:
                case ProjectileType::Mortar:  trailColor = {0.3f, 1.0f, 0.3f, 0.6f}; break;
                default:                      trailColor = {1.0f, 1.0f, 0.5f, 0.6f}; break;
            }
            spawnTrail(p.pos, trailColor, 0.15f);
        }

        // Check dynamic bot targets along the full movement segment before
        // terrain/interior collision. Direct hits consume the projectile and
        // do not receive a second full splash-damage application.
        bool directImpact = false;
        int directBotIndex = -1;
        float directHitT = 1.0f;
        Projectile worldProbe = p;
        float probeGround = 0.0f;
        Point3F probeNormal{0, 1, 0};
        const bool probeImpact = checkProjectileCollision(worldProbe, probeGround, probeNormal);
        const float segmentDx = p.pos.x - p.previousPos.x;
        const float segmentDy = p.pos.y - p.previousPos.y;
        const float segmentDz = p.pos.z - p.previousPos.z;
        const float segmentLengthSq = segmentDx * segmentDx + segmentDy * segmentDy + segmentDz * segmentDz;
        const float probeDx = worldProbe.pos.x - p.previousPos.x;
        const float probeDy = worldProbe.pos.y - p.previousPos.y;
        const float probeDz = worldProbe.pos.z - p.previousPos.z;
        const float probeLengthSq = probeDx * probeDx + probeDy * probeDy + probeDz * probeDz;
        const bool worldBlocksBots = probeImpact ||
            (segmentLengthSq > 1.0e-6f && probeLengthSq + 1.0e-4f < segmentLengthSq);
        const float worldHitT = segmentLengthSq > 1.0e-6f
            ? std::clamp(std::sqrt(probeLengthSq / segmentLengthSq), 0.0f, 1.0f) : 1.0f;
        for (size_t botIndex = 0; botIndex < bots.size(); ++botIndex) {
            auto& bot = bots[botIndex];
            if (!bot.alive) continue;
            float hitT = 0.0f;
            // Bots use the same ShapeBase capsule bounds as network players.
            // The old sphere-only test made shots grazing a player's head or
            // feet miss locally even though the authoritative path accepted
            // them.
            if (!segmentPlayerHit(p.previousPos, p.pos, bot.pos, hitT)) continue;
            if (worldBlocksBots && hitT > worldHitT + 1.0e-4f) continue;
            // Resolve the first target along the sweep, not the first target
            // in mission/object insertion order. This matters when several
            // players line up behind one another.
            if (directImpact && hitT >= directHitT) continue;
            directImpact = true;
            directHitT = hitT;
            directBotIndex = (int)botIndex;
        }
        if (directImpact) {
            auto& bot = bots[(size_t)directBotIndex];
            p.pos = {p.previousPos.x + (p.pos.x - p.previousPos.x) * directHitT,
                     p.previousPos.y + (p.pos.y - p.previousPos.y) * directHitT,
                     p.previousPos.z + (p.pos.z - p.previousPos.z) * directHitT};
            if (isValidDamageAmount(p.damage)) {
                bot.health = applySignedDamage(bot.health, p.damage);
                if (bot.health <= 0.0f) {
                    bot.health = 0.0f;
                    bot.alive = false;
                     bot.respawnTimer = DeathRespawn::RespawnDelay;
                    Engine::instance().game().player().recordKill();
                } else {
                    bot.lastHitTime = Engine::instance().game().gameTime();
                }
            }
        }

        float groundH = 0;
        Point3F impactNormal{0, 1, 0};
        if (directImpact)
            markProjectileImpact(p);
        if (directImpact || checkProjectileCollision(p, groundH, impactNormal)) {
                if (impactNormal.y > 0.5f)
                    spawnTrail(p.pos, {0.45f, 0.42f, 0.35f, 0.55f}, 0.25f);
                // Spawn explosion effect
                ColorF expColor;
                switch (p.type) {
                    case ProjectileType::Disc:    expColor = {1.0f, 0.6f, 0.1f, 1.0f}; break;
                    case ProjectileType::Bolt:    expColor = {0.2f, 0.8f, 1.0f, 1.0f}; break;
                    case ProjectileType::Grenade:
                    case ProjectileType::Mortar:  expColor = {0.3f, 1.0f, 0.3f, 1.0f}; break;
                    default:                      expColor = {1.0f, 1.0f, 0.5f, 1.0f}; break;
                }
                Explosion exp;
                exp.pos = p.pos;
                exp.lifetime = 0.5f;
                exp.maxLifetime = 0.5f;
                exp.radius = 1.0f;
                exp.color = expColor;
                explosions.push_back(exp);
                // Spawn particles
                spawnExplosion(p.pos, expColor, 1.5f, 25);

                // Play explosion sound
                if (p.weaponType >= 0 && p.weaponType < gWeaponCount) {
                    auto& audio = Engine::instance().audio();
                    const WeaponData& wd = gWeaponTable[p.weaponType];
                    if (wd.explosionSoundPath) {
                        auto* snd = audio.loadSound(wd.explosionSoundPath);
                        if (snd) {
                            auto* src = audio.createSource();
                            if (src) {
                                src->setPosition(p.pos);
                                src->positional = true;
                                src->setVolume(0.7f);
                                src->play(snd);
                            }
                        }
                    }
                }

                markProjectileImpact(p);
            }

            // Apply splash damage near impact
             if (p.hasImpacted && p.splashRadius > 0) {
            auto& game = Engine::instance().game();
            if (!game.isMapperMode()) {  // No player in mapper mode
             const Point3F& ppos = game.player().position();
             float dx = p.pos.x - ppos.x;
             float dy = p.pos.y - ppos.y;
              float dz = p.pos.z - ppos.z;
               float dist = sqrtf(dx * dx + dy * dy + dz * dz);
               const auto& collision = game.world().collision();
               const bool visible = projectileSplashCanReach(
                   collision.loaded, !collision.loaded ||
                       collision.lineOfSight(p.pos, ppos));
               if (dist < p.splashRadius && visible) {
                   game.player().applyDamage(projectileSplashEffect(
                       p.damage, dist, p.splashRadius));
                   if (p.damage > 0.0f) {
                       const Point3F impulse = projectileSplashImpulse(
                           ppos, p.pos, dist, p.splashRadius);
                       Point3F velocity = game.player().velocity();
                       velocity.x += impulse.x;
                       velocity.y += impulse.y;
                       velocity.z += impulse.z;
                       game.player().setVelocity(velocity);
                   }
              }
            } // end mapper mode guard
            // Splash damage bots
            for (size_t botIndex = 0; botIndex < game.world().bots.size(); ++botIndex) {
                auto& b = game.world().bots[botIndex];
                if (!b.alive) continue;
                if ((int)botIndex == directBotIndex) continue;
                float bdx = p.pos.x - b.pos.x;
                 float bdy = p.pos.y - b.pos.y;
                  float bdz = p.pos.z - b.pos.z;
                  float bdist = sqrtf(bdx*bdx + bdy*bdy + bdz*bdz);
                  const auto& collision = game.world().collision();
                  const bool visible = projectileSplashCanReach(
                      collision.loaded, !collision.loaded ||
                          collision.lineOfSight(p.pos, b.pos));
                  if (bdist < p.splashRadius && visible) {
                      const float splashDamage = projectileSplashEffect(
                          p.damage, bdist, p.splashRadius);
                     if (isValidDamageAmount(p.damage)) {
                         b.health = applySignedDamage(b.health, splashDamage);
                         if (b.health <= 0) {
                              b.health = 0;
                              b.alive = false;
                               b.respawnTimer = DeathRespawn::RespawnDelay;
                              game.player().recordKill();
                          } else {
                              b.lastHitTime = Engine::instance().game().gameTime();
                          }
                      }
                }
            }
        }

        // Hitscan weapons have already represented their complete trace this
        // tick. Retire a miss as well as a hit so open-air rifle fire does not
        // leave a visible endpoint/trail alive for its fallback lifetime.
        if (projectileResolvesThisTick(p.type)) p.active = false;
    }

    // Remove inactive projectiles
    projList.erase(
        std::remove_if(projList.begin(), projList.end(),
            [](const Projectile& p) { return !p.active || p.hasImpacted; }),
        projList.end()
    );

    // Update bots
    if (!Engine::instance().game().isMapperMode()) {
    auto& player = Engine::instance().game().player();
    Point3F ppos = player.position();
    for (auto& b : bots) {
        if (b.alive) {
            float dx = ppos.x - b.pos.x;
            float dz = ppos.z - b.pos.z;
            float distToPlayer = sqrtf(dx*dx + dz*dz); (void)distToPlayer;
            float timeSinceHit = dt > 0 ? (Engine::instance().game().gameTime() - b.lastHitTime) : 999.0f;

            if (timeSinceHit < 2.0f && b.health < 70) {
                // Flee from player when low health and recently hit
                float fleeAngle = atan2f(-dx, -dz);
                b.moveYaw = fleeAngle;
                b.pos.x += sinf(fleeAngle) * dt * 6.0f;
                b.pos.z += cosf(fleeAngle) * dt * 6.0f;
            } else if (timeSinceHit < 4.0f) {
                // Recently hit: face player and strafe
                float faceAngle = atan2f(dx, dz);
                b.moveYaw = faceAngle;
                float strafeAngle = faceAngle + 1.57f;
                b.pos.x += sinf(strafeAngle) * dt * 4.0f;
                b.pos.z += cosf(strafeAngle) * dt * 4.0f;
            } else {
                // Patrol: move in a circle around start position
                b.patrolOffset += dt * 2.0f;
                b.pos.x = b.startPos.x + sinf(b.patrolOffset) * 8.0f;
                b.pos.z = b.startPos.z + cosf(b.patrolOffset) * 8.0f;
                b.moveYaw = b.patrolOffset + 3.14159f;
            }
            // AIPlayers are ShapeBases too. Resolve their patrol/strafe move
            // against loaded interiors so bots cannot walk through walls while
            // the local player is correctly blocked by the same collision mesh.
            const auto& collisionMesh = this->collision();
            if (collisionMesh.loaded) {
                Point3F pushOut{};
                if (collisionMesh.sphereCollide(b.pos, 0.5f, pushOut)) {
                    b.pos.x += pushOut.x;
                    b.pos.y += pushOut.y;
                    b.pos.z += pushOut.z;
                }
            }
            // Match player grounding on ramps and interior floors. A scalar
            // floor + 0.5 clamp makes bots float on slopes and ignores the
            // walkable-normal test used by the native controller.
            float floor = 0.0f;
            Point3F floorNormal{};
            if (botFloorContact(*this, b.pos, floor, floorNormal)) {
                const float contactY = Movement::contactHeight(floor, 0.5f, floorNormal);
                if (b.pos.y < contactY) b.pos.y = contactY;
            }
            b.animTime += dt;
        } else {
            b.respawnTimer -= dt;
            if (b.respawnTimer <= 0) {
                b.health = 100.0f;
                b.alive = true;
                b.pos = b.startPos;
                DeathRespawn::resetBotMotion(b.patrolOffset, b.moveYaw,
                                              b.animTime, b.lastHitTime);
            }
        }
    }
    } // end mapper mode guard for bots

    // Advance animation time for world objects
    for (auto& obj : worldObjects) {
        if (!obj.animName.empty() && obj.shape && obj.shape->loaded)
            obj.animTime += dt;
        if (obj.forceField) {
            const float target = obj.forceFieldOpen ? obj.forceFieldFadeMS : 0.0f;
            const float step = std::max(dt, 0.0f) * 1000.0f;
            if (obj.forceFieldFadePosition < target)
                obj.forceFieldFadePosition = std::min(target, obj.forceFieldFadePosition + step);
            else if (obj.forceFieldFadePosition > target)
                obj.forceFieldFadePosition = std::max(target, obj.forceFieldFadePosition - step);
        }
    }

    // Update particles
    updateParticles(dt);

    // Update precipitation
    if (precipitation.active) {
        Point3F camPos = Engine::instance().renderer().cameraPos;
        updatePrecipitation(dt, camPos);
    }
}

void World::updateRendererLights(Renderer& renderer) const {
    std::vector<DynamicPointLight> lights;
    lights.reserve(effectLights.size());
    for (const auto& source : effectLights) {
        const float fade = dynamicLightFade(source.age, source.delay, source.lifetime);
        if (fade <= 0.0f) continue;
        lights.push_back({source.pos.x, source.pos.y, source.pos.z,
                          source.color.r * fade, source.color.g * fade,
                          source.color.b * fade, source.radius});
    }
    renderer.setDynamicLights(lights);
}

// Precipitation from its object fields (`get`) and its PrecipitationData
// fields (`data`, lower-case names).
void World::setScenePrecipitation(const std::function<std::string(const char*)>& get,
                                  const std::function<std::string(const char*)>& data) {
    const PrecipitationState& previous=precipitation;
    PrecipitationState ps;
    std::string s;
    // Native V12 names; retain the newer names as aliases.
    s = get("maxNumDrops");
    if (s.empty()) s = get("numDrops");
     if (!s.empty()) ps.numDrops = parsePrecipitationDropCount(s);
     ps.configuredDrops = ps.numDrops;
     s = get("type"); if (!s.empty()) ps.type = std::atoi(s.c_str());
     s = get("percentage"); if (!s.empty()) ps.percentage = (float)std::atof(s.c_str());
    s = get("maxRadius");
    if (!s.empty()) ps.boxWidth = std::max(1.0f, (float)std::atof(s.c_str()) * 2.0f);
    s = get("boxWidth"); if (!s.empty()) ps.boxWidth = (float)std::atof(s.c_str());
    s = get("boxHeight"); if (!s.empty()) ps.boxHeight = (float)std::atof(s.c_str());
    s = get("dropSize"); if (!s.empty()) ps.dropSize = (float)std::atof(s.c_str());
    s = get("minVelocity");
    if (s.empty()) s = get("minSpeed");
    if (!s.empty()) ps.minSpeed = (float)std::atof(s.c_str());
    s = get("maxVelocity");
    if (s.empty()) s = get("maxSpeed");
    if (!s.empty()) ps.maxSpeed = (float)std::atof(s.c_str());
    // minVelocity/maxVelocity are metres per 32 Hz tick: 1.25..4 is 40..128 m/s.
    if (!get("minVelocity").empty()) ps.minSpeed *= 32.0f;
    if (!get("maxVelocity").empty()) ps.maxSpeed *= 32.0f;
    s = get("position");
    if (!s.empty()) ps.origin = Math::torquePointToYUp(parsePos(s));
    s = get("color1");
    if (!s.empty()) {
        float r, g, b, a = ps.color.a;
        if (sscanf(s.c_str(), "%f %f %f %f", &r, &g, &b, &a) >= 3)
            ps.color = {r, g, b, a};
    }
    s = get("followCam");
    if (!s.empty()) ps.followCam = (std::atoi(s.c_str()) != 0);
    s = get("stormShow");
    if (!s.empty()) ps.visible = std::atoi(s.c_str()) != 0;
    ps.percentageRevision=std::atoi(get("percentageRevision").c_str());
    const int stormSerial=std::atoi(get("stormSerial").c_str());
    // A negative end percentage is the object's "no storm" default (the
    // initial StormMask update carries -1 / 0): it must not zero the rain.
    const bool stormActive=!get("stormEndPercentage").empty()&&std::atof(get("stormEndPercentage").c_str())>=0.0;
    if (stormSerial>0&&!stormActive) ps.stormSerial=stormSerial;
    else if (stormSerial>0) {
        const float target=std::clamp((float)std::atof(get("stormEndPercentage").c_str()),0.0f,1.0f);
        const float duration=std::max(0.0f,(float)std::atof(get("stormTime").c_str()));
        const float packetElapsed=std::max(0.0f,(float)std::atof(get("stormCurrentTime").c_str())/32.0f);
        ps.stormSerial=stormSerial;
        if (stormSerial==previous.stormSerial) {
            ps.storming=previous.storming;
            ps.stormStartPercentage=previous.stormStartPercentage;
            ps.stormTargetPercentage=previous.stormTargetPercentage;
            ps.stormDuration=previous.stormDuration;
            ps.stormElapsed=previous.stormElapsed;
            if (ps.storming) {
                const float fraction=ps.stormDuration>0.0f
                    ? std::clamp(ps.stormElapsed/ps.stormDuration,0.0f,1.0f) : 1.0f;
                ps.percentage=ps.stormStartPercentage+
                    (ps.stormTargetPercentage-ps.stormStartPercentage)*fraction;
                if (fraction>=1.0f) ps.storming=false;
            } else if (previous.stormDuration>0.0f) {
                ps.percentage=previous.stormTargetPercentage;
            }
        } else {
            ps.stormStartPercentage=previous.active
                ? (previous.storming?previous.stormTargetPercentage:previous.percentage) : ps.percentage;
            ps.stormTargetPercentage=target;
            ps.stormDuration=duration;
            ps.stormElapsed=packetElapsed;
            ps.storming=packetElapsed<duration;
            const float fraction=duration>0.0f?std::clamp(packetElapsed/duration,0.0f,1.0f):1.0f;
            ps.percentage=ps.stormStartPercentage+(target-ps.stormStartPercentage)*fraction;
            if (!ps.storming) ps.percentage=target;
        }
    }
    s = get("useWind");
    if (!s.empty()) ps.useWind = (std::atoi(s.c_str()) != 0);
    // PrecipitationData (scripts/weather.cs) owns the drop
    // material list and quad size.
    if (std::string v = data("sizex"); !v.empty()) ps.sizeX = (float)std::atof(v.c_str());
    if (std::string v = data("sizey"); !v.empty()) ps.sizeY = (float)std::atof(v.c_str());
    if (std::string v = data("type"); !v.empty() && get("type").empty()) ps.type = std::atoi(v.c_str());
    // PrecipitationData::onAdd clamps sizes to (0, 20].
    if (ps.sizeX <= 0.0f || ps.sizeX > 20.0f) ps.sizeX = 1.0f;
    if (ps.sizeY <= 0.0f || ps.sizeY > 20.0f) ps.sizeY = 1.0f;
    if (const std::string dml = data("materiallist"); !dml.empty()) {
        auto& fs = Engine::instance().fs();
        std::string content = fs.readText(("textures/" + dml).c_str());
        if (content.empty()) content = fs.readText(dml.c_str());
        std::stringstream lines(content);
        std::string material;
        while (std::getline(lines, material)) {
            while (!material.empty() && std::isspace((unsigned char)material.back()))
                material.pop_back();
            if (material.empty()) continue;
            std::vector<float> durations;
            Engine::instance().renderer().loadTextureFrames(
                material.c_str(), ps.textures, durations);
            ps.textureDurations = std::move(durations);
            break; // drops use the list's first material
        }
    }
    s = get("textureName");
    if (s.empty()) s = get("texture");
    if (!s.empty() && ps.textures.empty()) {
        std::vector<float> durations;
        Engine::instance().renderer().loadTextureFrames(
            s.c_str(), ps.textures, durations);
        ps.textureDurations = std::move(durations);
    }
    if (ps.numDrops > 0 && ps.maxSpeed > 0) {
        ps.active = true;
        precipitation = ps;
        precipitation.configuredDrops = ps.numDrops;
        if (!setPrecipitation(ps.type, ps.percentage)) precipitation = {};
        Console::instance().printf(LogLevel::Info, "  Precipitation: %d drops, box=%.0fx%.0f, speed=%.1f-%.1f",
            precipitation.numDrops, precipitation.boxWidth, precipitation.boxHeight,
            precipitation.minSpeed, precipitation.maxSpeed);
    }
}

// ForceFieldBare::setClientState from a demo ghost's StateChangeMask:
// Open and Opening head to fadeMS, Closing and Closed to 0; an Opening or
// Closing update also carries the current position.
void World::syncForceFieldGhost(int ghostIndex, int state, uint32_t position, int updates) {
    for (auto& object : worldObjects) {
        if (!object.forceField || object.ghostIndex != ghostIndex ||
            object.forceFieldStateUpdates == updates) continue;
        object.forceFieldStateUpdates = updates;
        object.forceFieldOpen = state == 0 || state == 1;
        if (state == 0) object.forceFieldFadePosition = object.forceFieldFadeMS;
        else if (state == 3) object.forceFieldFadePosition = 0.0f;
        else object.forceFieldFadePosition = std::clamp((float)position, 0.0f, object.forceFieldFadeMS);
    }
}

DIFLightingInstance& World::interiorLighting(WorldObject& object) {
    if (!object.interiorLight)
        object.interiorLight = std::make_shared<DIFLightingInstance>(
            Engine::instance().hasGame()?Engine::instance().game().gameTime():0.0);
    return *object.interiorLight;
}

void World::syncInteriorAlarmGhost(int ghostIndex, bool alarm) {
    for (auto& object : worldObjects) {
        if (object.ghostIndex != ghostIndex || !object.shape || !object.shape->isInterior ||
            !object.shape->interiorLighting.hasAlarmState) continue;
        if (interiorLighting(object).setAlarm(*object.shape, alarm, Engine::instance().game().gameTime())) {
            Console::instance().printf(LogLevel::Debug, "InteriorInstance ghost %d '%s': alarm %s",
                                       ghostIndex, object.shapeName.c_str(), alarm ? "on" : "off");
            // Power transitions change the lighting of shapes standing still.
            ++interiorLightingVersion;
        }
    }
}

void World::playerTrianglesInBox(const Point3F& min, const Point3F& max,
                                 std::vector<PlayerPrediction::Triangle>& out,
                                 const std::function<bool(const WorldObject&)>& passes) const {
    auto toTorque = [](const Point3F& p) { return Point3F{p.x, -p.z, p.y}; };
    auto push = [&](const Point3F& a, const Point3F& b, const Point3F& c, Point3F n) {
        const float len = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
        if (len < 1e-12f) return;
        out.push_back({a, b, c, {n.x / len, n.y / len, n.z / len}});
    };
    // Torque box to Y-up extents.
    const float minX = min.x, maxX = max.x, minZ = -max.y, maxZ = -min.y;
    // Terrain: a heightfield's collision face points up.
    if (terrainBlock.loaded) {
        std::vector<Point3F> tris;
        terrainBlock.appendTrianglesInRect(minX, minZ, maxX, maxZ, tris);
        for (size_t i = 0; i + 2 < tris.size(); i += 3) {
            const Point3F a = toTorque(tris[i]), b = toTorque(tris[i + 1]), c = toTorque(tris[i + 2]);
            if (std::max({a.z, b.z, c.z}) < min.z || std::min({a.z, b.z, c.z}) > max.z) continue;
            Point3F n = PlayerPrediction::cross(PlayerPrediction::sub(b, a), PlayerPrediction::sub(c, a));
            if (n.z < 0) n = PlayerPrediction::mul(n, -1.0f);
            push(a, b, c, n);
        }
    }
    // Interiors: the collision hulls' faces point toward free space.
    const auto& mesh = interiorCollision;
    const auto& grid = mesh.grid;
    if (mesh.loaded && grid.resX > 0 && grid.resZ > 0) {
        auto cell = [&](float v, float lo, float w, int res) {
            return std::clamp((int)std::floor((v - lo) / w), 0, res - 1);
        };
        const int ix0 = cell(minX, grid.minX, grid.cellW, grid.resX), ix1 = cell(maxX, grid.minX, grid.cellW, grid.resX);
        const int iz0 = cell(minZ, grid.minZ, grid.cellH, grid.resZ), iz1 = cell(maxZ, grid.minZ, grid.cellH, grid.resZ);
        std::vector<int> seen;
        for (int iz = iz0; iz <= iz1; ++iz)
            for (int ix = ix0; ix <= ix1; ++ix)
                for (int ti : grid.cells[(size_t)iz * grid.resX + ix]) {
                    if (std::find(seen.begin(), seen.end(), ti) != seen.end()) continue;
                    seen.push_back(ti);
                    const auto& t = mesh.triangles[ti];
                    // Force fields come from the live objects below.
                    if (t.forceField) continue;
                    const Point3F a = toTorque(t.v0), b = toTorque(t.v1), c = toTorque(t.v2);
                    if (std::max({a.x, b.x, c.x}) < min.x || std::min({a.x, b.x, c.x}) > max.x ||
                        std::max({a.y, b.y, c.y}) < min.y || std::min({a.y, b.y, c.y}) > max.y ||
                        std::max({a.z, b.z, c.z}) < min.z || std::min({a.z, b.z, c.z}) > max.z) continue;
                    push(a, b, c, toTorque(t.normal));
                }
    }
    // TSStatic shapes (StaticTSObjectType): their Collision-N meshes.
    if (tsStaticHullObjects != worldObjects.size()) {
        tsStaticHullObjects = worldObjects.size();
        tsStaticHulls.clear();
        for (const auto& object : worldObjects) {
            if (!object.tsStatic || !object.collidable || !object.shape || !object.shape->loaded) continue;
            StaticObjectHull hull;
            hull.shape = object.shape;
            appendShapeCollisionTriangles(*object.shape, objectRenderModel(object), object.shape->defaultTransforms,
                                          hull.tris);
            if (hull.tris.empty()) continue;
            hull.lo = {1e30f, 1e30f, 1e30f};
            hull.hi = {-1e30f, -1e30f, -1e30f};
            for (const auto& t : hull.tris)
                for (const Point3F& p : {t.a, t.b, t.c}) {
                    hull.lo = {std::min(hull.lo.x, p.x), std::min(hull.lo.y, p.y), std::min(hull.lo.z, p.z)};
                    hull.hi = {std::max(hull.hi.x, p.x), std::max(hull.hi.y, p.y), std::max(hull.hi.z, p.z)};
                }
            tsStaticHulls.push_back(std::move(hull));
        }
    }
    for (const auto& hull : tsStaticHulls) {
        if (hull.hi.x < min.x || hull.lo.x > max.x || hull.hi.y < min.y || hull.lo.y > max.y ||
            hull.hi.z < min.z || hull.lo.z > max.z) continue;
        out.insert(out.end(), hull.tris.begin(), hull.tris.end());
    }
    // Closed force fields: their box, faces outward.
    for (const auto& object : worldObjects) {
        if (!object.forceField || object.forceFieldOpen || (passes && passes(object))) continue;
        MatrixF rotation;
        if (object.rotAngleDeg != 0 && (object.rot.x != 0 || object.rot.y != 0 || object.rot.z != 0)) {
            Point3F axis = object.rot;
            const float length = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
            if (length > 0.0001f) {
                axis = {axis.x / length, axis.y / length, axis.z / length};
                rotation = Math::torqueRotationToYUp(axis, -Math::DEG2RAD(object.rotAngleDeg));
            }
        }
        const MatrixF box = rotation * Math::torqueScaleToYUp(object.scale);
        const Point3F origin = Math::torquePointToYUp(object.pos);
        Point3F corner[8];
        Point3F lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
        for (int i = 0; i < 8; ++i) {
            // The unit box is in Torque object space.
            const Point3F y = box.transform(Math::torquePointToYUp(
                {(float)(i & 1), (float)((i >> 1) & 1), (float)((i >> 2) & 1)}));
            corner[i] = toTorque({origin.x + y.x, origin.y + y.y, origin.z + y.z});
            lo = {std::min(lo.x, corner[i].x), std::min(lo.y, corner[i].y), std::min(lo.z, corner[i].z)};
            hi = {std::max(hi.x, corner[i].x), std::max(hi.y, corner[i].y), std::max(hi.z, corner[i].z)};
        }
        if (hi.x < min.x || lo.x > max.x || hi.y < min.y || lo.y > max.y || hi.z < min.z || lo.z > max.z) continue;
        const Point3F centre = PlayerPrediction::mul(PlayerPrediction::add(lo, hi), 0.5f);
        static const int faces[12][3] = {{0, 4, 6}, {0, 6, 2}, {1, 3, 7}, {1, 7, 5}, {0, 1, 5}, {0, 5, 4},
                                         {2, 6, 7}, {2, 7, 3}, {0, 2, 3}, {0, 3, 1}, {4, 5, 7}, {4, 7, 6}};
        for (const auto& f : faces) {
            const Point3F a = corner[f[0]], b = corner[f[1]], c = corner[f[2]];
            Point3F n = PlayerPrediction::cross(PlayerPrediction::sub(b, a), PlayerPrediction::sub(c, a));
            if (PlayerPrediction::dot(n, PlayerPrediction::sub(a, centre)) < 0) n = PlayerPrediction::mul(n, -1.0f);
            push(a, b, c, n);
        }
    }
}

MatrixF World::objectRenderModel(const WorldObject& object) const {
    MatrixF model;
    if (object.rotAngleDeg != 0 && (object.rot.x != 0 || object.rot.y != 0 || object.rot.z != 0)) {
        Point3F axis = object.rot;
        const float len = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
        if (len > 0.0001f) {
            axis = {axis.x / len, axis.y / len, axis.z / len};
            model = Math::torqueRotationToYUp(axis, -Math::DEG2RAD(object.rotAngleDeg));
        }
    }
    model.setTranslation({object.pos.x, object.pos.z, -object.pos.y});
    if (object.scale.x != 1.0f || object.scale.y != 1.0f || object.scale.z != 1.0f)
        model = model * Math::torqueScaleToYUp(object.scale);
    if (object.shape && object.shape->nativeDTS) model = model * Math::nativeDtsFrame();
    return object.shape ? model * object.shape->upOrientation() : model;
}

float World::waterSurfaceAt(float x, float y) const {
    float best = std::numeric_limits<float>::quiet_NaN();
    for (const auto& body : waterBodies) {
        if (!waterBodyCanAffectSurface(body.active, body.liquidType)) continue;
        if (!waterBodyContainsHorizontal(x, -y, body.originX, body.originZ, body.sizeX, body.sizeY)) continue;
        if (!(body.level <= best)) best = body.level;
    }
    return best;
}

void World::addSceneLightning(const std::function<std::string(const char*)>& get) {
    EffectLightning lightning;
    lightning.pos = Math::torquePointToYUp(parsePos(get("position")));
    lightning.scale = parsePos(get("scale"));
    if (get("scale").empty()) lightning.scale = {1, 1, 1};
    Point3F axis{0, 0, 1}; float angle = 0.0f;
    sscanf(get("rotation").c_str(), "%f %f %f %f", &axis.x, &axis.y, &axis.z, &angle);
    lightning.rotation = Math::torqueRotationToYUp(axis, -Math::DEG2RAD(angle));
    auto value = [&](const char* field, float fallback) { const auto s = get(field); return s.empty() ? fallback : (float)std::atof(s.c_str()); };
    lightning.strikeWidth = value("strikeWidth", 1.0f);
    lightning.strikesPerMinute = value("strikesPerMinute", 0.0f);
    lightning.strikeRadius = value("strikeRadius", 0.0f);
    lightning.boltStartRadius = value("boltStartRadius", 0.0f);
    lightning.chanceToHitTarget = value("chanceToHitTarget", 0.0f);
    auto color = [&](const char* field, ColorF fallback) { float r, g, b, a; const auto s = get(field); return sscanf(s.c_str(), "%f %f %f %f", &r, &g, &b, &a) >= 3 ? ColorF{r, g, b, a} : fallback; };
    lightning.color = color("color", lightning.color);
    lightning.fadeColor = color("fadeColor", lightning.fadeColor);
    lightning.nextStrike = lightning.strikesPerMinute > 0.0f ? 60.0f / lightning.strikesPerMinute : 0.0f;
    effectLightnings.push_back(std::move(lightning));
}

void World::addFootPuff(const Point3F& pos, uint32_t emitterRef, float radius, int count,
                        const ColorF colors[2], const std::map<uint32_t, ParsedDataBlock>& dataBlocks) {
    auto find = [&](uint32_t id) -> const V12::DecodedDataBlock* {
        auto it = dataBlocks.find(id);
        return it == dataBlocks.end() ? nullptr : &it->second.decoded;
    };
    const auto* emitterBlock = find(emitterRef);
    if (!emitterBlock || !emitterBlock->hasEmitter || emitterBlock->emitter.particleRefs.empty()) return;
    const auto* particleBlock = find(emitterBlock->emitter.particleRefs.front());
    if (!particleBlock || !particleBlock->hasParticle) return;
    EffectEmitter emitter;
    emitter.pos = pos;
    emitter.axis = {0, 1, 0};
    emitter.emitter = emitterBlock->emitter;
    emitter.particle = particleBlock->particle;
    // ParticleEmitter::setColors: the terrain's two puff colours, then
    // transparent white.
    emitter.emitter.useEmitterColors = true;
    emitter.emitter.colors.assign(4, {});
    for (int i = 0; i < 4; ++i) {
        const ColorF c = i < 2 ? colors[i] : ColorF{1, 1, 1, 0};
        emitter.emitter.colors[i].red = c.r;
        emitter.emitter.colors[i].green = c.g;
        emitter.emitter.colors[i].blue = c.b;
        emitter.emitter.colors[i].alpha = c.a;
    }
    for (const auto& textureName : emitter.particle.textures) {
        std::vector<uint32_t> frames; std::vector<float> durations;
        Engine::instance().renderer().loadTextureFrames(textureName.c_str(), frames, durations);
        emitter.textures.insert(emitter.textures.end(), frames.begin(), frames.end());
        emitter.textureDurations.insert(emitter.textureDurations.end(), durations.begin(), durations.end());
    }
    if (!emitter.textures.empty()) emitter.texture = emitter.textures.front();
    emitter.burst = true;
    emitter.burstCount = std::clamp(count, 0, 512);
    emitter.radialRadius = std::max(0.0f, radius);
    emitter.radialNormal = {0, 1, 0};
    emitter.nextEmission = -1.0f;
    if (effectEmitters.size() < 4096) effectEmitters.push_back(std::move(emitter));
}

// A client boolean pref; unset counts as on (the engine default).
static bool prefEnabled(const char* name) {
    auto* ts = Engine::instance().script().ts();
    if (!ts) return true;
    const std::string value = ts->getGlobal(name).toString();
    return value.empty() || std::atoi(value.c_str()) != 0 || strcasecmp(value.c_str(), "true") == 0;
}

// DecalManager prefs (the Graphics tab's decal options): decals drawn at all,
// how many are kept (the oldest goes first) and how long each lasts, ms.
struct DecalPrefs { bool on = true; int max = 256; float timeout = 5.0f; };
static DecalPrefs decalPrefs() {
    DecalPrefs prefs;
    auto* ts = Engine::instance().script().ts();
    if (!ts) return prefs;
    auto value = [&](const char* name) { return ts->getGlobal(name).toString(); };
    if (const std::string on = value("$pref::decalsOn"); !on.empty()) prefs.on = std::atoi(on.c_str()) != 0;
    if (const std::string max = value("$pref::Decal::maxNumDecals"); !max.empty()) prefs.max = std::max(0, std::atoi(max.c_str()));
    if (const std::string timeout = value("$pref::Decal::decalTimeout"); !timeout.empty())
        prefs.timeout = std::max(1, std::atoi(timeout.c_str())) / 1000.0f;
    return prefs;
}

void World::addFootprint(const Point3F& pos, const Point3F& normal, const Point3F& forward, uint32_t decalRef,
                         const std::map<uint32_t, ParsedDataBlock>& dataBlocks) {
    auto it = dataBlocks.find(decalRef);
    if (it == dataBlocks.end() || !it->second.decoded.hasDecal || it->second.decoded.decal.texture.empty()) return;
    const auto& data = it->second.decoded.decal;
    EffectDecal decal;
    decal.data = data;
    decal.sourceRef = decalRef;
    const DecalBasis basis = makeDecalBasis(pos, normal);
    decal.pos = basis.position;
    decal.normal = basis.normal;
    decal.up = forward;
    decal.sizeX = std::max(0.001f, std::fabs(data.sizeX));
    decal.sizeY = std::max(0.001f, std::fabs(data.sizeY));
    // DecalManager::addDecal: every decal lasts $pref::Decal::decalTimeout;
    // a full manager drops its oldest; a zero limit keeps none.
    const DecalPrefs prefs = decalPrefs();
    if (prefs.max == 0) return;
    decal.lifetime = prefs.timeout;
    Engine::instance().renderer().loadTextureFrames(data.texture.c_str(), decal.textures, decal.textureDurations);
    if (!decal.textures.empty()) decal.texture = decal.textures.front();
    while ((int)effectDecals.size() >= prefs.max) effectDecals.erase(effectDecals.begin());
    effectDecals.push_back(std::move(decal));
}

void World::addSceneEmitter(const Point3F& pos, const Point3F& axis,
                            const V12::DecodedDataBlock::ParticleEmitterData& emitterData,
                            const V12::DecodedDataBlock::ParticleData& particle) {
    EffectEmitter emitter;
    emitter.pos = pos;
    emitter.axis = axis;
    emitter.emitter = emitterData;
    emitter.particle = particle;
    for (const auto& textureName : emitter.particle.textures) {
        std::vector<uint32_t> frames; std::vector<float> durations;
        Engine::instance().renderer().loadTextureFrames(textureName.c_str(), frames, durations);
        emitter.textures.insert(emitter.textures.end(), frames.begin(), frames.end());
        emitter.textureDurations.insert(emitter.textureDurations.end(), durations.begin(), durations.end());
    }
    if (!emitter.textures.empty()) emitter.texture = emitter.textures.front();
    effectEmitters.push_back(std::move(emitter));
}

void World::render(const Point3F& cameraPos, float dt) {
    static float forceFieldTime = 0.0f;
    // ForceField animation is simulation-time driven in Torque. Using a fixed
    // increment per render makes frames and UV scrolling run at the wrong rate
    // on non-60 Hz displays and continue while the game is paused.
    if (std::isfinite(dt) && dt > 0.0f)
        forceFieldTime += std::min(dt, 0.1f);
    if (!loaded) return;

    auto& r = Engine::instance().renderer();

    // Diagnostic only: queued GL work otherwise gets charged to whatever
    // later call stalls first. Never enable this for frame-rate measurements.
    static const bool profileGl = std::getenv("TORCH_PROFILE_SYNC_GL") != nullptr;
    const auto& game = Engine::instance().game();
    const bool profileDemo = profileGl && game.isDemoPlaying() && !commanderPass;
    double passStart = 0.0, skyMs = 0.0, terrainMs = 0.0;
    if (profileDemo) {
        glFinish();
        passStart = Timer::now();
    }


    currentSceneState.cameraPosition = cameraPos;
    currentSceneState.view = r.view;
    currentSceneState.projection = r.projection;
    currentSceneState.interiorVisibleZones.clear();
    currentSceneState.interiorVisibilityComputed.clear();

    // Render sky first (behind everything, depth writes off); the commander
    // map's pass (renderScene(TerrainObjectType | InteriorObjectType |
    // WaterObjectType)) has none.
    auto* lightingScript = Engine::instance().script().ts();
    const bool modernLighting = !commanderPass && lightingScript &&
        lightingScript->getGlobal("$pref::Torch::ModernLighting").toBool();
    const float sunStrength = modernLighting
        ? torchPreferenceFloat(lightingScript, "$pref::Torch::SunStrength", 1.5f, 0.0f, 2.0f) : 1.0f;
    const float skyStrength = modernLighting
        ? torchPreferenceFloat(lightingScript, "$pref::Torch::SkyStrength", 1.5f, 0.0f, 2.0f) : 1.0f;
    int modernSkyMode = modernLighting ? 2 : 0;
    if (modernLighting) {
        const auto mode = lightingScript->getGlobal("$pref::Torch::SkyRendering").toString();
        if (mode == "original") modernSkyMode = 0;
        else if (mode == "exposure") modernSkyMode = 1;
    }
    const float fogShadowStrength = modernLighting
        ? torchPreferenceFloat(lightingScript, "$pref::Torch::FogShadowStrength", 0.5f, 0.0f, 1.0f) : 0.5f;
    const float fogVariation = modernLighting
        ? torchPreferenceFloat(lightingScript, "$pref::Torch::FogVariation", 0.5f, 0.0f, 1.0f) : 0.5f;
    const float sunHazeStrength = modernLighting
        ? torchPreferenceFloat(lightingScript, "$pref::Torch::SunHazeStrength", 0.5f, 0.0f, 1.0f) : 0.0f;
    const float exteriorLightmapFill = modernLighting
        ? torchPreferenceFloat(lightingScript, "$pref::Torch::ExteriorLightmapFill", 1.0f, 0.0f, 2.0f) : 1.0f;
    const float exteriorFixtureGlow = modernLighting
        ? torchPreferenceFloat(lightingScript, "$pref::Torch::ExteriorFixtureGlow", 0.5f, 0.0f, 2.0f) : 0.5f;
    const bool modernTrees = modernLighting &&
        torchPreferenceBool(lightingScript, "$pref::Torch::ModernTrees", true);
    const bool modernCanopies = ModernCanopy::allowed(modernTrees,
        modernTrees && torchPreferenceBool(lightingScript, ModernCanopy::preference, true),
        commanderPass, game.isLiveClient() || game.isConnected());
    const float modernClock = ModernLighting::sceneSeconds(game.isDemoPlaying(), game.isLiveClient(),
                                                            game.gameTime(), game.getDemoTime());
    const bool modernWeather = modernLighting &&
        torchPreferenceBool(lightingScript, "$pref::Torch::WeatherSurfaces", true);
    const bool modernRain = modernWeather &&
        torchPreferenceBool(lightingScript, "$pref::Torch::ModernRain", true);
    const bool modernLightning = modernWeather &&
        torchPreferenceBool(lightingScript, "$pref::Torch::ModernLightning", true);
    const bool shadowedFog = modernLighting && fog.enabled && !game.isMapperMode() &&
        r.shadowsActive && r.shadowDepthTex &&
        torchPreferenceBool(lightingScript, "$pref::Torch::ShadowedFog", true);
    const float wet = modernRain
        ? ModernWeather::rainCoverage(precipitation.active, precipitation.visible,
                                      precipitation.type, precipitation.percentage) : 0.0f;
    Point3F flashPosition{}, flashColor{};
    float flashRadius = 180.0f, flashScore = 0.0f;
    auto flash = [&](Point3F pos, ColorF color, float radius, float amount) {
        if (!std::isfinite(color.r) || !std::isfinite(color.g) || !std::isfinite(color.b)) return;
        const float score = amount * ModernWeather::flashFalloff(pos, cameraPos, radius * 1.6f);
        if (score <= flashScore) return;
        flashScore = score;
        flashPosition = pos;
        flashRadius = radius;
        flashColor = {0.23f * amount * std::clamp(color.r, 0.0f, 1.0f),
                      0.23f * amount * std::clamp(color.g, 0.0f, 1.0f),
                      0.23f * amount * std::clamp(color.b, 0.0f, 1.0f)};
    };
    // Script-triggered strikes can arrive between the simulation and
    // render clocks. Start the display pulse on the first eligible frame
    // instead of letting a slow frame consume it before it can be drawn.
    if (scriptedWeatherFlashPending && !commanderPass) {
        weatherFlash.started = game.gameTime();
        scriptedWeatherFlashPending = false;
    }
    if (modernLightning && lightningEnabled) {
        if (weatherFlash.started >= 0.0f)
            flash(weatherFlash.origin, weatherFlash.color, weatherFlash.radius,
                  ModernWeather::flashEnvelope(game.gameTime() - weatherFlash.started));
        if (!game.isDemoPlaying() && !game.isLiveClient()) {
            for (const auto& bolt : effectLightnings) {
                if (!bolt.enabled || bolt.life <= 0.0f) continue;
                Point3F origin{bolt.end.x, bolt.end.y + 16.0f, bolt.end.z};
                // Light the ground beneath the visible bolt, without changing
                // its stock endpoints. The sky pulse reaches across the storm,
                // not merely across its authored target-selection radius.
                if (terrainBlock.loaded && terrainBlock.contains(origin.x, origin.z))
                    origin.y = terrainBlock.sampleHeight(origin.x, origin.z) + 16.0f;
                const float span = std::max(std::fabs(bolt.scale.x), std::fabs(bolt.scale.y));
                flash(origin, bolt.color, std::clamp(140.0f + 0.36f * span, 120.0f, 440.0f),
                      ModernWeather::flashEnvelope(0.12f - bolt.life));
            }
        }
    }
    if (shadowedFog) {
        glActiveTexture(GL_TEXTURE5);
        glBindTexture(GL_TEXTURE_2D, r.shadowDepthTex);
        glActiveTexture(GL_TEXTURE0);
    }
    for (auto* program : {ShaderManager::getDefaultShader(), ShaderManager::getTerrainShader(),
                          ShaderManager::getWaterShader()}) {
        if (!program) continue;
        program->bind();
        program->setUniform("uShadowMap", (int32_t)5);
        program->setUniform("uShadowedFog", (int32_t)shadowedFog);
        program->setUniform("uFogShadowStrength", fogShadowStrength * 2.0f);
        program->setUniform("uFogVariation", fogVariation);
        program->setUniform("uSunHazeStrength", sunHazeStrength);
        if (shadowedFog) program->setUniform("uShadowMatrix", r.shadowMatrix());
        program->setUniform("uWeatherWet", wet);
        program->setUniform("uWeatherFlash", flashColor);
        if (flashScore > 0.0f) {
            program->setUniform("uWeatherFlashOrigin", flashPosition);
            program->setUniform("uWeatherFlashRadius", flashRadius);
        }
    }
    if (auto* sky = ShaderManager::getSkyShader()) {
        sky->bind();
        sky->setUniform("uSkyFlash", flashScore * 0.12f);
    }
    if (!commanderPass) {
    glDepthMask(GL_FALSE);
    skyBox.fogColor = fog.color;
    skyBox.visibleDistance = visibleDistance;
    skyBox.prefSkyOn = prefEnabled("$pref::SkyOn");
    skyBox.prefCloudsOn = prefEnabled("$pref::CloudsOn");
    if (auto* ts = Engine::instance().script().ts()) {
        const std::string layers = ts->getGlobal("$pref::NumCloudLayers").toString();
        skyBox.prefCloudLayers = layers.empty() ? 3 : std::atoi(layers.c_str());
    }
    skyBox.fogVolumes.clear();
    for (const auto& volume : fogVolumes)
        skyBox.fogVolumes.push_back({volume.visibleDistance, volume.minHeight,
                                     volume.maxHeight, volume.percentage});
    const Point3F skySunDirection = sunLightDirUsed ? sunLightDir : Point3F{0.5f, 0.8f, 0.6f};
    const Point3F skySunColor{sunColor.r * sunStrength, sunColor.g * sunStrength, sunColor.b * sunStrength};
    auto flareToLinear = [](float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); };
    const float flarePower = std::max(0.0f, sunFlareIntensity) * std::max(0.0f, sunFlareColor.a);
    const Point3F solarColor{skySunColor.x * flareToLinear(sunFlareColor.r) * flarePower,
                             skySunColor.y * flareToLinear(sunFlareColor.g) * flarePower,
                             skySunColor.z * flareToLinear(sunFlareColor.b) * flarePower};
    const float flareScale = std::max(0.0f, sunFlareScale) / 0.7f;
    const Point2F solarRadii{
        0.00465f * std::min(6.0f, flareScale * std::max(0.0f, sunFlareFrontSize) / 300.0f),
        0.055f * std::min(4.0f, flareScale * std::max(0.0f, sunFlareBackSize) / 450.0f)};
    skyBox.render(r.view, r.projection, cameraPos.y, modernLighting, modernSkyMode,
                  skySunDirection, skySunColor, solarColor, solarRadii);
    glDepthMask(GL_TRUE);
    }

    if (profileDemo) {
        glFinish();
        const double now = Timer::now();
        skyMs = (now - passStart) * 1000.0;
        passStart = now;
    }

    // Haze runs from the Sky's fogDistance to visibleDistance; fog volumes add
    // their own band fog in the shader.
    const float effectiveFogStart = fog.distance;
    const float effectiveFogEnd = visibleDistance;

    // Render terrain
    if (terrainBlock.loaded) {
        ShaderManager::getTerrainShader()->bind();
        Point3F terrainLight = sunLightDirUsed ? sunLightDir : Point3F{0.5f, 0.7f, 0.5f};
        bool mapperNoFog = Engine::instance().game().isMapperMode() || commanderPass;
        ColorF scaledSun = sunColor;
        scaledSun.r *= sunStrength; scaledSun.g *= sunStrength; scaledSun.b *= sunStrength;
        ColorF scaledAmbient = sunAmbient;
        scaledAmbient.r *= skyStrength; scaledAmbient.g *= skyStrength; scaledAmbient.b *= skyStrength;
        terrainBlock.render(cameraPos, fog.enabled && !mapperNoFog, fog.color, fog.density, &terrainLight,
                            &scaledSun, &scaledAmbient, effectiveFogStart, effectiveFogEnd,
                            modernLighting ? &skyBox : nullptr);
        const bool coverRequested = modernLighting &&
            torchPreferenceBool(lightingScript, "$pref::Torch::GroundCover", true);
        if (GroundCover::allowed(modernLighting, coverRequested, commanderPass,
                                game.isLiveClient() || game.isConnected())) {
            if (!groundCover) groundCover = std::make_unique<GroundCover::Pass>(groundCoverSeed);
            std::vector<GroundCover::TreeRoot> treeRoots;
            std::vector<GroundCover::BankZone> swampBanks;
            for(const auto& body:waterBodies) {
                if(!waterBodyCanAffectSurface(body.active,body.liquidType)||body.waterBankPreset!=1)continue;
                float x,z,sx,sz;
                waterBodyRenderBounds(body.originX,body.originZ,body.sizeX,body.sizeY,x,z,sx,sz);
                swampBanks.push_back({x,z,sx,sz,body.level});
            }
            for (const auto& object : worldObjects) {
                if (!object.tsStatic || !object.visible || object.shapeName.empty()) continue;
                const auto treeProfile=declaredTreeProfile(object.shapeName);
                if (!treeProfile.treeGround) continue;
                // Mission positions use Torque's Z-up frame; terrain and
                // foliage use the renderer's Y-up frame (x, z, -y).
                float rootX=object.pos.x, rootZ=-object.pos.y;
                float radius=object.boundsRadius>0.0f?object.boundsRadius*0.16f:2.6f;
                float stemRadius=0.35f;
                uint32_t barkTexture=0;
                std::array<float,8> rootContour{};
                std::array<Point2F,8> barkUV{};
                if(object.shape && object.shape->loaded && !treeProfile.barkSlots.empty()) {
                    MatrixF placement;
                    if(object.rotAngleDeg!=0.0f && (object.rot.x!=0.0f||object.rot.y!=0.0f||object.rot.z!=0.0f)) {
                        Point3F axis=object.rot;
                        const float length=std::sqrt(axis.x*axis.x+axis.y*axis.y+axis.z*axis.z);
                        if(length>0.0001f) {
                            axis={axis.x/length,axis.y/length,axis.z/length};
                            placement=Math::torqueRotationToYUp(axis,-Math::DEG2RAD(object.rotAngleDeg));
                        }
                    }
                    placement.setTranslation({object.pos.x,object.pos.z,-object.pos.y});
                    if(object.scale.x!=1.0f||object.scale.y!=1.0f||object.scale.z!=1.0f)
                        placement=placement*Math::torqueScaleToYUp(object.scale);
                    if(object.shape->nativeDTS) placement=placement*Math::nativeDtsFrame();
                    placement=placement*object.shape->upOrientation();
                    std::vector<Point3F> trunkPoints;
                    std::vector<Point2F> trunkUVs;
                    for(const auto& mesh:object.shape->meshes) {
                        int material=mesh.materialIdx>=0?mesh.materialIdx:mesh.materialIndex;
                        if(material<0||material>=(int)object.shape->materialNames.size()) continue;
                        std::string name=object.shape->materialNames[(size_t)material];
                        for(char& c:name){if(c=='\\')c='/';c=(char)std::tolower((unsigned char)c);}
                        const size_t slash=name.find_last_of('/');
                        if(slash!=std::string::npos) name.erase(0,slash+1);
                        const size_t dot=name.find_last_of('.');
                        if(dot!=std::string::npos) name.resize(dot);
                        bool trunk=false;
                        for(const auto& slot:treeProfile.barkSlots) {
                            std::string expected=slot;
                            const size_t s=expected.find_last_of('/');
                            if(s!=std::string::npos) expected.erase(0,s+1);
                            const size_t d=expected.find_last_of('.');
                            if(d!=std::string::npos) expected.resize(d);
                            if(name==expected){trunk=true;break;}
                        }
                        if(!trunk) continue;
                        if(!barkTexture&&mesh.materialIndex>=0&&
                           mesh.materialIndex<(int)object.shape->materialTextures.size()) {
                            const auto& texture=object.shape->materialTextures[(size_t)mesh.materialIndex];
                            if(texture.loaded)barkTexture=texture.id;
                        }
                        MatrixF node;
                        if(mesh.nodeIndex>=0&&mesh.nodeIndex<(int)object.shape->defaultTransforms.size())
                            node=object.shape->defaultTransforms[(size_t)mesh.nodeIndex];
                        for(const auto& vertex:mesh.vertices) {
                            trunkPoints.push_back(placement.transform(node.transform(vertex.pos)));
                            trunkUVs.push_back(vertex.uv);
                        }
                    }
                    if(trunkPoints.size()>=3) {
                        float low=trunkPoints.front().y, high=low;
                        for(const auto& p:trunkPoints){low=std::min(low,p.y);high=std::max(high,p.y);}
                        const float footBand=std::max(0.12f,(high-low)*0.08f);
                        Point3F center{};size_t count=0;
                        for(const auto& p:trunkPoints)if(p.y<=low+footBand){center.x+=p.x;center.z+=p.z;++count;}
                        if(count) {
                            center.x/=count;center.z/=count;rootX=center.x;rootZ=center.z;radius=0.0f;
                            for(const auto& p:trunkPoints)if(p.y<=low+footBand)
                                radius=std::max(radius,std::hypot(p.x-center.x,p.z-center.z));
                            const float phase=rootX*0.03f+rootZ*0.017f;
                            for(size_t pointIndex=0;pointIndex<trunkPoints.size();++pointIndex) {
                                const auto& p=trunkPoints[pointIndex];
                                if(p.y>low+footBand)continue;
                                float angle=std::atan2(p.z-rootZ,p.x-rootX)-phase;
                                while(angle<0.0f)angle+=6.2831853f;
                                while(angle>=6.2831853f)angle-=6.2831853f;
                                const size_t bin=std::min<size_t>(7,(size_t)(angle*(8.0f/6.2831853f)));
                                const float extent=std::hypot(p.x-rootX,p.z-rootZ);
                                if(extent>rootContour[bin]) {
                                    rootContour[bin]=extent;
                                    if(pointIndex<trunkUVs.size())barkUV[bin]=trunkUVs[pointIndex];
                                }
                            }
                            for(size_t i=0;i<rootContour.size();++i)
                                if(rootContour[i]<=0.05f) {
                                    rootContour[i]=radius*0.72f;
                                    barkUV[i]={0.5f,0.5f};
                                }
                            float stemSum=0.0f;size_t stemCount=0;
                            for(const auto& p:trunkPoints)
                                if(p.y>=low+0.8f&&p.y<=low+2.0f) {
                                    stemSum+=std::hypot(p.x-rootX,p.z-rootZ);++stemCount;
                                }
                            if(stemCount)stemRadius=std::clamp(stemSum/(float)stemCount,0.16f,0.85f);
                        }
                    }
                }
                treeRoots.push_back({rootX,rootZ,std::clamp(radius,0.55f,4.8f),rootContour,barkUV,stemRadius,barkTexture});
            }
            ColorF air[3]{};
            for (size_t i = 0; i < 3 && i < fogVolumes.size(); ++i) {
                const auto& band = fogVolumes[i];
                if (fogVolumeIsUsable({band.visibleDistance, band.minHeight, band.maxHeight, band.percentage}))
                    air[i] = {band.visibleDistance > 0.0f ? 1.0f / band.visibleDistance : 0.0f,
                              band.minHeight, band.maxHeight, std::clamp(band.percentage, 0.0f, 1.0f)};
            }
            float windLength = std::hypot(skyBox.windX, skyBox.windY);
            Point2F breeze{0.4f, 0.13f};
            if (windLength > 1e-3f && std::isfinite(windLength)) {
                const float gain = std::min(windLength, 1.8f) / windLength;
                breeze = {skyBox.windX * gain, -skyBox.windY * gain};
            }
            groundCover->draw(r, terrainBlock, cameraPos, terrainLight, sunAmbient, sunColor,
                              fog.enabled && !mapperNoFog, fog.color, effectiveFogStart,
                              effectiveFogEnd, air, breeze,
                              modernClock,
                              treeRoots,
                              swampBanks,
                              [&](Point3F at) {
                // No decorative cover inside lakes or through DIF floors.
                if (waterSurfaceAt(at.x, -at.z) >= at.y - 0.12f) return true;
                if (lightProbeTris.empty()) return false;
                float hitTime;
                Point3F hit, normal;
                return lightProbeGrid.raycast(lightProbeTris, {at.x, at.y + 0.08f, at.z},
                                             {0, 1, 0}, 14.0f, hitTime, hit, normal);
            });
        }
    }

    if (profileDemo) {
        glFinish();
        terrainMs = (Timer::now() - passStart) * 1000.0;
        Console::instance().printf(LogLevel::Info,
            "GL profile at %.3fs: sky %.3f ms, terrain %.3f ms",
            game.getDemoTime(), skyMs, terrainMs);
    }

    // Render world objects with default shader
    auto* defShader = ShaderManager::getDefaultShader();
    defShader->bind();
    defShader->setUniform("uCamPos", cameraPos);
    for (int i = 0; i < 3; ++i) {
        ColorF packed{};
        if (!commanderPass && i < (int)fogVolumes.size() && fogVolumes[i].visibleDistance > 0.0f) {
            const auto& volume = fogVolumes[i];
            packed = {1.0f / volume.visibleDistance, volume.minHeight,
                       volume.maxHeight, volume.percentage};
        }
        defShader->setUniform((std::string("uFogVolume") + std::to_string(i)).c_str(), packed);
    }
    // Volume fog rows span the terrain height range, each centred half a
    // step up (SceneGraph::buildFogTexture); no terrain, no rows.
    float fogRowBase = 0.0f, fogRowStep = 0.0f;
    if (terrain() && terrain()->loaded) {
        float lo, hi;
        terrain()->heightRange(lo, hi);
        fogRowStep = std::max(0.0f, (hi - lo) / 64.0f);
        fogRowBase = lo + fogRowStep * 0.5f;
    }
    defShader->setUniform("uFogRowBase", fogRowBase);
    defShader->setUniform("uFogRowStep", fogRowStep);
    defShader->setUniform("uExteriorLightmapFill", exteriorLightmapFill);
    defShader->setUniform("uExteriorFixtureGlow", exteriorFixtureGlow);

    // Apply fog
    const bool mapperNoFog = Engine::instance().game().isMapperMode() || commanderPass;
    defShader->setUniform("uFogEnabled", (int32_t)(fog.enabled && !mapperNoFog ? 1 : 0));
    if (fog.enabled) {
        defShader->setUniform("uFogColor", Point3F{fog.color.r, fog.color.g, fog.color.b});
        defShader->setUniform("uFogDensity", fog.density);
        defShader->setUniform("uFogStart", effectiveFogStart);
        defShader->setUniform("uFogEnd", effectiveFogEnd);
    }

    // Apply sun lighting direction from mission data (or default for demo/procedural)
    if (sunLightDirUsed) {
        defShader->setUniform("uLightDir", sunLightDir);
        defShader->setUniform("uSunColor", Point3F{sunColor.r * sunStrength, sunColor.g * sunStrength, sunColor.b * sunStrength});
        defShader->setUniform("uAmbient", Point3F{sunAmbient.r * skyStrength, sunAmbient.g * skyStrength, sunAmbient.b * skyStrength});
    } else {
        // Default sun: 45 degrees elevation, from upper-right
        defShader->setUniform("uLightDir", Point3F{0.5f, 0.7f, 0.5f});
        defShader->setUniform("uSunColor", Point3F{sunStrength, sunStrength, sunStrength});
        defShader->setUniform("uAmbient", Point3F{sunAmbient.r * skyStrength, sunAmbient.g * skyStrength, sunAmbient.b * skyStrength});
    }

    // The fixed indoor shape light (installLights), toward the light.
    {
        const Point3F towardLight = Math::torquePointToYUp({
            -ShapeLighting::InteriorDirection[0], -ShapeLighting::InteriorDirection[1],
            -ShapeLighting::InteriorDirection[2]});
        defShader->setUniform("uShapeInteriorDir", towardLight);
    }

    // Bind environment map from sky (for reflections on shapes)
    if (skyBox.emap.loaded) {
        skyBox.emap.bind(2);
        defShader->setUniform("uEnvMap", (int32_t)2);
    }

    std::vector<WorldObject*> renderQueue;
    renderQueue.reserve(worldObjects.size());
    // Optional: skip plain static shapes outside the view frustum (client-only,
    // off by default; hook.render.object_cull).
    std::optional<TerrainClip::Frustum> cullFrustum;
    if (!commanderPass && HookOptions::instance().getBool("render.object_cull")) {
        const MatrixF cullClip = r.projection * r.view;
        cullFrustum.emplace(cullClip.m);
    }
    for (auto& obj : worldObjects) {
        // Hidden SceneObjects must not contribute any render pass. ForceField
        // geometry is drawn outside the normal shape branch below, so the
        // later shape visibility check cannot suppress it.
        if (!obj.visible) continue;
        if (commanderPass) {
            if (obj.shape && obj.shape->isInterior) renderQueue.push_back(&obj);
            continue;
        }
        if (Engine::instance().game().isMapperMode() || obj.boundsRadius <= 0.0f) {
            renderQueue.push_back(&obj);
            continue;
        }
        const Point3F position{obj.pos.x, obj.pos.z, -obj.pos.y};
        const float dx = position.x - cameraPos.x;
        const float dy = position.y - cameraPos.y;
        const float dz = position.z - cameraPos.z;
        const float scale = std::max({std::fabs(obj.scale.x), std::fabs(obj.scale.y),
                                      std::fabs(obj.scale.z), 1.0f});
        // Only plain static shapes: interiors have their own zone culling, and
        // labelled, spinning, pickup, force-field and translucent objects do
        // work in the draw loop that must keep running.
        if (cullFrustum && obj.shape && obj.shape->loaded && !obj.shape->isInterior &&
            !obj.forceField && !obj.rotate && !obj.itemPickup && !obj.translucent &&
            obj.label.empty() &&
            ObjectCull::outsideSphere(*cullFrustum, position,
                                      ObjectCull::paddedRadius(obj.boundsRadius, scale)))
            continue;
        if (dx * dx + dy * dy + dz * dz <=
            std::pow(Engine::instance().renderer().config().farPlane + obj.boundsRadius * scale, 2.0f))
            renderQueue.push_back(&obj);
    }
    std::stable_sort(renderQueue.begin(), renderQueue.end(),
        [&](const WorldObject* left, const WorldObject* right) {
            if (left->translucent != right->translucent)
                return !left->translucent;
            const Point3F leftPos{left->pos.x, left->pos.z, -left->pos.y};
            const Point3F rightPos{right->pos.x, right->pos.z, -right->pos.y};
            const float ldx = leftPos.x - cameraPos.x;
            const float ldy = leftPos.y - cameraPos.y;
            const float ldz = leftPos.z - cameraPos.z;
            const float rdx = rightPos.x - cameraPos.x;
            const float rdy = rightPos.y - cameraPos.y;
            const float rdz = rightPos.z - cameraPos.z;
            return ldx * ldx + ldy * ldy + ldz * ldz >
                   rdx * rdx + rdy * rdy + rdz * rdz;
        });
    bool waterRendered = false;
    for (auto* object : renderQueue) {
        auto& obj = *object;
        // Opaque geometry must populate depth before the water surface. Keep
        // translucent world geometry on the far side of this boundary.
        if (!waterRendered && obj.translucent) {
            r.flushSpriteBatch();
            renderWater(modernLighting);
            waterRendered = true;
        }
        if (obj.itemPickup && !obj.itemActive) continue;
        // Objects inside an interior are scoped by its visible zones. An
        // interior culls its own zones (activeInteriorZones below); its origin
        // lying in a zone the camera cannot see must not hide all of it.
        const bool isInterior = obj.shape && obj.shape->isInterior;
        if (!Engine::instance().game().isMapperMode() && !isInterior &&
            !isObjectVisible(obj, cameraPos))
            continue;
        if (obj.shape && obj.shape->loaded) {
             if (!obj.visible) continue;
             const bool mapperMarker = Engine::instance().game().isMapperMode() &&
                  (missionClassIs(obj.className, "Marker") ||
                   missionClassIs(obj.className, "MissionMarker") ||
                   missionClassIs(obj.className, "SpawnSphere") ||
                   missionClassIs(obj.className, "Trigger") ||
                   missionClassIs(obj.className, "PhysicalZone") ||
                   missionClassIs(obj.className, "WayPoint") ||
                   missionClassIs(obj.className, "AIObjective"));
            if (mapperMarker) {
                glDisable(GL_DEPTH_TEST);
                glDepthMask(GL_FALSE);
            }
            MatrixF model;
            if (obj.rotAngleDeg != 0 && (obj.rot.x != 0 || obj.rot.y != 0 || obj.rot.z != 0)) {
                // Convert the complete Torque-frame rotation. Applying the
                // basis change to the matrix preserves arbitrary axis-angle
                // rotations without modifying the native DTS model frame.
                Point3F axis = obj.rot;
                float len = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
                if (len > 0.0001f) {
                    axis.x /= len; axis.y /= len; axis.z /= len;
                    model = Math::torqueRotationToYUp(axis, -Math::DEG2RAD(obj.rotAngleDeg));
                }
            }
            if (obj.rotate) {
                // A rotating Item turns once every 3 s about its up axis.
                MatrixF spin;
                spin.setRotationAxis({0, 1, 0},
                    std::fmod(Engine::instance().game().gameTime() / 3.0f, 1.0f) * 2.0f * Math::PI);
                model = spin * model;
            }
            // Convert position from T2 Z-up to Y-up: (x,y,z) -> (x, z, -y)
            Point3F pos = {obj.pos.x, obj.pos.z, -obj.pos.y};
            model.setTranslation(pos);
            // Apply non-unit scale if present
            if (obj.scale.x != 1.0f || obj.scale.y != 1.0f || obj.scale.z != 1.0f) {
                model = model * Math::torqueScaleToYUp(obj.scale);
            }
            if (obj.shape->nativeDTS) {
                // Native DTS vertices use (x,z,y), while mission coordinates
                // use the proper Z-up-to-Y-up basis (x,z,-y).
                model = model * Math::nativeDtsFrame();
            }
            if (!obj.label.empty()) {
                Point3F mn{1e30f, 1e30f, 1e30f};
                Point3F mx{-1e30f, -1e30f, -1e30f};
                std::vector<int32_t> labelMeshes;
                if (!obj.shape->details.empty() &&
                    !obj.shape->details[0].meshIndices.empty()) {
                    labelMeshes = obj.shape->details[0].meshIndices;
                } else {
                    labelMeshes.resize(obj.shape->meshes.size());
                    std::iota(labelMeshes.begin(), labelMeshes.end(), 0);
                }
                for (int32_t meshIndex : labelMeshes) {
                    if (meshIndex < 0 || meshIndex >= (int32_t)obj.shape->meshes.size())
                        continue;
                    const auto& mesh = obj.shape->meshes[meshIndex];
                    MatrixF node = (mesh.nodeIndex >= 0 &&
                                    mesh.nodeIndex < (int)obj.shape->defaultTransforms.size())
                        ? obj.shape->defaultTransforms[mesh.nodeIndex]
                        : MatrixF();
                    for (const auto& vertex : mesh.vertices) {
                        Point3F point = node.transform(vertex.pos);
                        mn.x = std::min(mn.x, point.x);
                        mn.y = std::min(mn.y, point.y);
                        mn.z = std::min(mn.z, point.z);
                        mx.x = std::max(mx.x, point.x);
                        mx.y = std::max(mx.y, point.y);
                        mx.z = std::max(mx.z, point.z);
                    }
                }
                const float flagHeight = mx.y - mn.y;
                obj.labelAnchor = model.transform({
                    (mn.x + mx.x) * 0.5f, mn.y + flagHeight,
                    (mn.z + mx.z) * 0.5f});
                obj.labelAnchorValid = mn.x < mx.x || mn.y < mx.y || mn.z < mx.z;
            }
            r.setModel(model * obj.shape->upOrientation());
            obj.shape->emapEnabled = obj.emap;
            obj.shape->activeInteriorZones.clear();
            if (obj.shape->isInterior && !Engine::instance().game().isMapperMode() &&
                !obj.shape->interiorBSP.empty()) {
                const MatrixF renderModel = model * obj.shape->upOrientation();
                const Point3F localCamera = renderModel.inverse().transform(cameraPos);
                const int zone = obj.shape->interiorZoneForPoint(localCamera);
                obj.shape->interiorVisibleZones(zone, localCamera,
                                                r.projection * r.view * renderModel,
                                                obj.shape->activeInteriorZones);
            }
            std::vector<std::pair<size_t,Texture>> interiorSkinRestore;
            if (obj.shape->isInterior&&!obj.skinBase.empty()) {
                std::string base=obj.skinBase;
                for (char& c:base) c=(char)std::tolower((unsigned char)c);
                if (base=="base") base="blnd";
                const size_t materialCount=std::min(obj.shape->materialNames.size(),
                                                    obj.shape->materialTextures.size());
                static const char* extensions[]={".png",".bm8",".jpg",".jpeg",".gif",".bmp",".tga",".dds"};
                for (size_t i=0;i<materialCount;++i) {
                    std::string material=obj.shape->materialNames[i];
                    if (material.size()<5) continue;
                    std::string suffix=material.substr(material.size()-5);
                    for (char& c:suffix) c=(char)std::tolower((unsigned char)c);
                    if (suffix!=".blnd") continue;
                    std::string alternate=material.substr(0,material.size()-5)+"."+base;
                    std::vector<std::string> paths{alternate,"textures/"+alternate};
                    bool replaced=false;
                    for (const std::string& path:paths) {
                        for (const char* extension:extensions) {
                            const auto bytes=Engine::instance().fs().read((path+extension).c_str());
                            if (bytes.empty()) continue;
                            Texture texture;
                            if (std::strcmp(extension,".bm8")==0) texture.loadBM8(bytes.data(),bytes.size());
                            else texture.load(bytes.data(),bytes.size());
                            if (!texture.loaded) continue;
                            interiorSkinRestore.emplace_back(i,obj.shape->materialTextures[i]);
                            obj.shape->materialTextures[i]=std::move(texture);
                            replaced=true;
                            break;
                        }
                        if (replaced) break;
                    }
                }
            }
            if (!obj.shape->isInterior)
                applyShapeLighting(*obj.shape, obj.shapeLight, model * obj.shape->upOrientation(),
                                   dt * 1000.0f);
            if (obj.shape->isInterior && obj.shape->interiorLighting.animated()) {
                DIFLightingInstance& lighting = interiorLighting(obj);
                lighting.prepare(*obj.shape, Engine::instance().game().gameTime());
                obj.shape->interiorLightingInstance = &lighting;
            }
            if (obj.shape->isInterior) {
                obj.shape->modernInteriorDraw = modernLighting;
                obj.shape->modernTerrainBounce = {0, 0, 0, 0};
                if (modernLighting && terrainBlock.loaded) {
                    // Sample around the footprint so a building's own baked
                    // shadow doesn't black out the light from adjacent ground.
                    const float offset = std::clamp(obj.shape->boundsRadius() * 0.7f, 6.0f, 36.0f);
                    const Point3F neighbors[] = {{offset,0,0}, {-offset,0,0}, {0,0,offset}, {0,0,-offset}};
                    ColorF bounce{0, 0, 0, 0};
                    int count = 0;
                    for (const auto& d : neighbors) {
                        const float x = pos.x + d.x, z = pos.z + d.z;
                        if (!terrainBlock.contains(x, z) || terrainBlock.isEmptySquare(x, z)) continue;
                        const ColorF sample = ModernInterior::terrainBounce(terrainBlock.sampleBounceTint(x, z),
                            terrainBlock.sampleHeight(x, z), terrainBlock.sampleLightmapNdotL(x, z), sunColor, sunAmbient);
                        bounce.r += sample.r; bounce.g += sample.g; bounce.b += sample.b; bounce.a += sample.a;
                        ++count;
                    }
                    if (count) obj.shape->modernTerrainBounce = {bounce.r / count, bounce.g / count,
                                                                  bounce.b / count, bounce.a / count};
                }
            }
            // Draw declared and stock tree shapes with their original
            // transform/culling/LOD. No collision, animation thread or ghost
            // state is changed; the shader scope ends before the next object.
            ColorF canopy{};
            const auto treeProfile = declaredTreeProfile(obj.shapeName);
            if (modernCanopies && obj.tsStatic && obj.shape->hasHeaderBounds &&
                obj.animName.empty() && (ModernCanopy::nativeLushTree(obj.shapeName) || treeProfile.isTree) &&
                (std::any_of(obj.shape->materialNames.begin(), obj.shape->materialNames.end(),
                             ModernCanopy::nativeFoliageSlot) ||
                 declaredFoliageSlot(treeProfile, obj.shape->materialNames, obj.shape->materialTextures))) {
                canopy = ModernCanopy::drawParams(model * obj.shape->upOrientation(),
                    obj.shape->headerBoundsMin, obj.shape->headerBoundsMax, getTorchWindVelocity(), modernClock);
            }
            if (canopy.a > 0.0f) {
                defShader->bind();
                defShader->setUniform("uModernCanopy", canopy);
                defShader->setUniform("uModernCanopyTime", modernClock);
            }
            const int requestedDetail=obj.interiorDetailLevel>=0?obj.interiorDetailLevel:DTSShape::SelectDetail;
            if (!obj.animName.empty())
                obj.shape->renderAnimation(obj.animName.c_str(), obj.animTime, nullptr, 0,
                                           requestedDetail);
            else
                obj.shape->render(requestedDetail);
            if (canopy.a > 0.0f) {
                defShader->bind();
                defShader->setUniform("uModernCanopy", ColorF{});
            }
            obj.shape->interiorLightingInstance = nullptr;
            obj.shape->modernInteriorDraw = false;
            for (auto& [index,texture]:interiorSkinRestore) {
                obj.shape->materialTextures[index].destroy();
                obj.shape->materialTextures[index]=std::move(texture);
            }
            obj.shape->activeInteriorZones.clear();
            if (mapperMarker) {
                glDepthMask(GL_TRUE);
                glEnable(GL_DEPTH_TEST);
            }

            // TurretImageData is a separate DTS shape mounted at the turret's
            // mount0 node. Align its Mountpoint back to that node, matching
            // Torque's mounted-image transform instead of drawing only the
            // turret base.
            if (obj.mountedShape && obj.mountedShape->loaded) {
                // Mounted images are lit with their owner (ShapeBase renders
                // them inside its own light set).
                obj.mountedShape->lighting = obj.shape->lighting;
                int mountNode = obj.shape->findNode("mount0");
                int pointNode = obj.mountedShape->findNode("Mountpoint");
                if (pointNode < 0) pointNode = obj.mountedShape->findNode("mountPoint");
                if (pointNode < 0) pointNode = obj.mountedShape->findNode("mount0");
                if (mountNode >= 0 && mountNode < (int)obj.shape->defaultTransforms.size() &&
                    pointNode >= 0 && pointNode < (int)obj.mountedShape->defaultTransforms.size()) {
                    MatrixF mountedModel = model * obj.shape->defaultTransforms[mountNode] *
                        obj.mountedShape->defaultTransforms[pointNode].inverse();
                    // Mounted images use their native mountpoint frame; the
                    // ordinary DTS shape correction must not be applied again.
                    r.setModel(mountedModel);
                    if (Engine::instance().game().isMapperMode()) {
                        const DTSShape::Animation* settled =
                            findAnimation(*obj.mountedShape, "deploy");
                        if (!settled) settled = findAnimation(*obj.mountedShape, "visibility");
                        if (settled)
                            obj.mountedShape->renderAnimation(
                                settled->name.c_str(), settled->duration, nullptr, 0,
                                DTSShape::SelectDetail);
                        else
                            obj.mountedShape->render(DTSShape::SelectDetail);
                    } else {
                        obj.mountedShape->render(DTSShape::SelectDetail);
                    }
                } else {
                    Console::instance().printf(LogLevel::Error,
                        "Mounted shape '%s' has no compatible native mount frames",
                        obj.mountedShape->name.c_str());
                }
            }
        }
         if (obj.forceField) {
            MatrixF fieldModel;
            if (obj.rotAngleDeg != 0 && (obj.rot.x != 0 || obj.rot.y != 0 || obj.rot.z != 0)) {
                Point3F axis = obj.rot;
                const float length = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
                if (length > 0.0001f) {
                    axis.x /= length; axis.y /= length; axis.z /= length;
                    fieldModel = Math::torqueRotationToYUp(axis, -Math::DEG2RAD(obj.rotAngleDeg));
                }
            }
            fieldModel = fieldModel * Math::torqueScaleToYUp(obj.scale);
            fieldModel.setTranslation(Math::torquePointToYUp(obj.pos));
             const Point3F corners[8] = {
                 {0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0},
                 {0, 0, 1}, {1, 0, 1}, {1, 1, 1}, {0, 1, 1}
            };
            Point3F transformed[8];
            // The unit box is in Torque object space (+y is Y-up -z).
            for (int i = 0; i < 8; ++i) transformed[i] = fieldModel.transform(Math::torquePointToYUp(corners[i]));
            const float fieldAlpha = obj.forceFieldFadeMS > 0.0f
                ? std::clamp(1.0f - obj.forceFieldFadePosition / obj.forceFieldFadeMS, 0.0f, 1.0f)
                : (obj.forceFieldOpen ? 0.0f : 1.0f);
            // ForceFieldBare renders every face of its box additively and
            // double-sided.
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE);
            const GLboolean cullWasEnabled = glIsEnabled(GL_CULL_FACE);
            glDisable(GL_CULL_FACE);
            glDepthMask(GL_FALSE);
              if (fieldAlpha > 0.0f && !obj.forceFieldFrames.empty()) {
                 const size_t frame = obj.forceFieldFrameDurations.size() == obj.forceFieldFrames.size()
                     ? textureFrameIndex(obj.forceFieldFrameDurations,
                                         obj.forceFieldFrames.size(), forceFieldTime)
                     : (obj.forceFieldFramesPerSec > 0.0f
                         ? (size_t)(forceFieldTime * obj.forceFieldFramesPerSec) % obj.forceFieldFrames.size()
                         : 0);
                const float u = obj.forceFieldUMapping;
                const float v = obj.forceFieldVMapping;
                const float scroll = forceFieldTime * obj.forceFieldScrollSpeed;
                 const ColorF tint = {
                     obj.forceFieldPowerOffColor.r +
                         (obj.forceFieldColor.r - obj.forceFieldPowerOffColor.r) * fieldAlpha,
                     obj.forceFieldPowerOffColor.g +
                         (obj.forceFieldColor.g - obj.forceFieldPowerOffColor.g) * fieldAlpha,
                     obj.forceFieldPowerOffColor.b +
                         (obj.forceFieldColor.b - obj.forceFieldPowerOffColor.b) * fieldAlpha,
                     obj.forceFieldPowerOffTranslucency +
                         (obj.forceFieldBaseTranslucency - obj.forceFieldPowerOffTranslucency) * fieldAlpha};
                // ForceFieldBare::renderObject: the colour fades to the fog
                // colour (alpha 0) by the fog at the field's distance.
                ColorF fieldTint = tint;
                if (!Engine::instance().game().isMapperMode()) {
                    const Point3F centre = fieldModel.transform({0.5f, 0.5f, 0.5f});
                    const float dx = centre.x - cameraPos.x, dy = centre.y - cameraPos.y, dz = centre.z - cameraPos.z;
                    const float fogAmount = hazeAt(*this, std::sqrt(dx * dx + dy * dy + dz * dz));
                    fieldTint = {tint.r + (fog.color.r - tint.r) * fogAmount, tint.g + (fog.color.g - tint.g) * fogAmount,
                                 tint.b + (fog.color.b - tint.b) * fogAmount, tint.a * (1.0f - fogAmount)};
                }
                const uint32_t texture = obj.forceFieldFrames[frame];
                r.drawTexturedQuad(transformed[0], transformed[1], transformed[2], transformed[3], texture, fieldTint, 0, scroll, u, v + scroll);
                r.drawTexturedQuad(transformed[4], transformed[7], transformed[6], transformed[5], texture, fieldTint, 0, scroll, u, v + scroll);
                r.drawTexturedQuad(transformed[0], transformed[4], transformed[5], transformed[1], texture, fieldTint, 0, scroll, u, v + scroll);
                r.drawTexturedQuad(transformed[3], transformed[2], transformed[6], transformed[7], texture, fieldTint, 0, scroll, u, v + scroll);
                r.drawTexturedQuad(transformed[0], transformed[3], transformed[7], transformed[4], texture, fieldTint, 0, scroll, u, v + scroll);
                r.drawTexturedQuad(transformed[1], transformed[5], transformed[6], transformed[2], texture, fieldTint, 0, scroll, u, v + scroll);
            }
            glDepthMask(GL_TRUE);
            if (cullWasEnabled) glEnable(GL_CULL_FACE);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glDisable(GL_BLEND);
        }

        // MissionMarker is only in the runtime scene while editing in the
        // original engine.  Mapper mode is Torch's editor equivalent, so
        // show the authored marker and volume bounds there without changing
        // gameplay collision semantics.
        if (Engine::instance().game().isMapperMode() &&
            (missionClassIs(obj.className, "Marker") ||
             missionClassIs(obj.className, "MissionMarker") ||
             missionClassIs(obj.className, "SpawnSphere") ||
             missionClassIs(obj.className, "Trigger") ||
             missionClassIs(obj.className, "PhysicalZone") ||
             missionClassIs(obj.className, "AIObjective"))) {
            const Point3F center = Math::torquePointToYUp(obj.pos);
            MatrixF markerModel;
            Point3F axis = obj.rot;
            const float axisLength = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
            if (axisLength > 0.0001f) {
                axis.x /= axisLength; axis.y /= axisLength; axis.z /= axisLength;
                markerModel = Math::torqueRotationToYUp(axis, -Math::DEG2RAD(obj.rotAngleDeg));
            }
            markerModel = markerModel * Math::torqueScaleToYUp(obj.scale);
            markerModel.setTranslation(center);
            if (missionClassIs(obj.className, "SpawnSphere")) {
                constexpr int segments = 24;
                for (int i = 0; i < segments; ++i) {
                    const float a = Math::PI * 2.0f * (float)i / segments;
                    const float b = Math::PI * 2.0f * (float)(i + 1) / segments;
                    const Point3F first = markerModel.transform({std::cos(a) * obj.volumeRadius,
                                                                  0, std::sin(a) * obj.volumeRadius});
                    const Point3F second = markerModel.transform({std::cos(b) * obj.volumeRadius,
                                                                   0, std::sin(b) * obj.volumeRadius});
                    r.drawLine(first, second,
                               {0.3f, 1.0f, 0.3f, 0.8f});
                }
            } else if (obj.missionVolume) {
                if (missionClassIs(obj.className, "Trigger") && obj.trigger.vertices.size() >= 4) {
                    Point3F axis = obj.rot;
                    const float length = std::sqrt(axis.x*axis.x + axis.y*axis.y + axis.z*axis.z);
                    MatrixF rotation;
                    if (length > 0.0001f) {
                        axis.x /= length; axis.y /= length; axis.z /= length;
                        rotation = Math::torqueRotationToYUp(axis, -Math::DEG2RAD(obj.rotAngleDeg));
                    }
                    const Point3F center = Math::torquePointToYUp(obj.pos);
                    std::vector<Point3F> vertices;
                    for (const auto& local : obj.trigger.vertices) {
                        const Point3F scaled{local.x * obj.scale.x, local.y * obj.scale.z,
                                             local.z * obj.scale.y};
                        const Point3F rotated = rotation.transform(Math::torquePointToYUp(scaled));
                        vertices.push_back({center.x + rotated.x, center.y + rotated.y, center.z + rotated.z});
                    }
                    for (size_t i = 0; i < vertices.size(); ++i)
                        for (size_t j = i + 1; j < vertices.size(); ++j) {
                            int shared = 0;
                            for (const auto& plane : obj.trigger.planes) {
                                const auto distance = [&](const Point3F& p) {
                                    return plane.x*p.x + plane.y*p.y + plane.z*p.z + plane.w;
                                };
                                if (std::fabs(distance(obj.trigger.vertices[i])) < 0.001f &&
                                    std::fabs(distance(obj.trigger.vertices[j])) < 0.001f) ++shared;
                            }
                            if (shared >= 2) r.drawLine(vertices[i], vertices[j], {1.0f, 0.7f, 0.2f, 0.8f});
                        }
                    continue;
                }
                 const Point3F half{0.5f, 0.5f, 0.5f};
                 const Point3F corners[8] = {
                     markerModel.transform({-half.x,-half.y,-half.z}), markerModel.transform({half.x,-half.y,-half.z}),
                     markerModel.transform({half.x,half.y,-half.z}), markerModel.transform({-half.x,half.y,-half.z}),
                     markerModel.transform({-half.x,-half.y,half.z}), markerModel.transform({half.x,-half.y,half.z}),
                     markerModel.transform({half.x,half.y,half.z}), markerModel.transform({-half.x,half.y,half.z})};
                constexpr int edges[12][2] = {{0,1},{1,2},{2,3},{3,0},{4,5},{5,6},
                                              {6,7},{7,4},{0,4},{1,5},{2,6},{3,7}};
                 const ColorF color = missionClassIs(obj.className, "Trigger")
                    ? ColorF{1.0f, 0.7f, 0.2f, 0.8f}
                    : ColorF{0.2f, 0.7f, 1.0f, 0.8f};
                for (const auto& edge : edges)
                    r.drawLine(corners[edge[0]], corners[edge[1]], color);
            } else {
                r.drawLine(center, markerModel.transform({0, 1, 0}),
                            missionClassIs(obj.className, "AIObjective")
                               ? ColorF{1.0f, 0.3f, 0.8f, 0.9f}
                               : ColorF{1.0f, 1.0f, 0.2f, 0.9f});
            }
        }
    }
    if (commanderPass) {
        if (!waterRendered) {
            r.flushSpriteBatch();
            renderWater(modernLighting);
        }
        return;
    }

        // Render mission area boundary (grid lines) in mapper mode
    if (missionArea.valid && Engine::instance().game().isMapperMode()) {
        // T2 GameGrid.png color: yellowish-green
        ColorF gridCol{1.0f, 1.0f, 0.2f, 1.0f};  // bright yellow (GameGrid color)

        float gx0 = missionArea.x;
        float gz_north = missionArea.z;
        float gx1 = gx0 + missionArea.width;
        float gz_south = gz_north - missionArea.height;

        // Only visible when camera is within 100m of the boundary
        float camX = cameraPos.x, camZ = cameraPos.z;
        float distToLeft = std::abs(camX - gx0);
        float distToRight = std::abs(camX - gx1);
        float distToTop = std::abs(camZ - gz_north);
        float distToBottom = std::abs(camZ - gz_south);
        float minDist = std::min({distToLeft, distToRight, distToTop, distToBottom});
        if (minDist > 100.0f) goto skip_grid;

        auto& r = Engine::instance().renderer();
        float gridSize = 64.0f;

        // Set up visible line rendering
        glEnable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);  // don't occlude other geometry
        glDisable(GL_CULL_FACE);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        GLfloat oldLineWidth;
        glGetFloatv(GL_LINE_WIDTH, &oldLineWidth);
        glLineWidth(3.0f);

        // Get terrain heights at the four corners
        float hNW = terrainBlock.sampleHeight(gx0, gz_north);
        float hNE = terrainBlock.sampleHeight(gx1, gz_north);
        float hSW = terrainBlock.sampleHeight(gx0, gz_south);
        float hSE = terrainBlock.sampleHeight(gx1, gz_south);
        float maxHeight = std::max({hNW, hNE, hSW, hSE});
        float ceilingH = maxHeight + 150.0f;

        // Draw grid lines on each wall (north/south/east/west) + ceiling perimeter
        // Using GameGrid.png color (T2 yellowish-green), no floor (terrain is ground)

        // North wall: vertical lines + horizontal lines at terrain/ceiling height
        for (float gx = gx0; gx <= gx1; gx += gridSize) {
            float frac = (gx - gx0) / missionArea.width;
            float h = hNW + frac * (hNE - hNW);
            r.drawLine(Point3F{gx, h, gz_north}, Point3F{gx, ceilingH, gz_north}, gridCol);
        }
        // South wall
        for (float gx = gx0; gx <= gx1; gx += gridSize) {
            float frac = (gx - gx0) / missionArea.width;
            float h = hSW + frac * (hSE - hSW);
            r.drawLine(Point3F{gx, h, gz_south}, Point3F{gx, ceilingH, gz_south}, gridCol);
        }
        // West wall
        for (float gz = gz_south; gz <= gz_north; gz += gridSize) {
            float frac = (gz - gz_south) / missionArea.height;
            float h = hSW + frac * (hNW - hSW);
            r.drawLine(Point3F{gx0, h, gz}, Point3F{gx0, ceilingH, gz}, gridCol);
        }
        // East wall
        for (float gz = gz_south; gz <= gz_north; gz += gridSize) {
            float frac = (gz - gz_south) / missionArea.height;
            float h = hSE + frac * (hNE - hSE);
            r.drawLine(Point3F{gx1, h, gz}, Point3F{gx1, ceilingH, gz}, gridCol);
        }
        // Ceiling perimeter (top edges of north/south/east/west walls)
        r.drawLine(Point3F{gx0, ceilingH, gz_north}, Point3F{gx1, ceilingH, gz_north}, gridCol);
        r.drawLine(Point3F{gx0, ceilingH, gz_south}, Point3F{gx1, ceilingH, gz_south}, gridCol);
        r.drawLine(Point3F{gx0, ceilingH, gz_north}, Point3F{gx0, ceilingH, gz_south}, gridCol);
        r.drawLine(Point3F{gx1, ceilingH, gz_north}, Point3F{gx1, ceilingH, gz_south}, gridCol);
        // Ceiling grid lines
        for (float gx = gx0 + gridSize; gx < gx1; gx += gridSize)
            r.drawLine(Point3F{gx, ceilingH, gz_north}, Point3F{gx, ceilingH, gz_south}, gridCol);
        for (float gz = gz_south + gridSize; gz < gz_north; gz += gridSize)
            r.drawLine(Point3F{gx0, ceilingH, gz}, Point3F{gx1, ceilingH, gz}, gridCol);

        // Restore GL state
        glLineWidth(oldLineWidth);
        glDisable(GL_BLEND);
        glDepthMask(GL_TRUE);
    }
skip_grid:


    if (!waterRendered) {
        r.flushSpriteBatch();
        renderWater(modernLighting);
    }

    // Render projectiles as sprites after the water transition.
    for (auto& p : projList) {
        if (!p.active) continue;
        ColorF col;
        switch (p.type) {
            case ProjectileType::Disc:    col = {1.0f, 0.6f, 0.1f, 1.0f}; break;
            case ProjectileType::Bolt:    col = {0.2f, 0.8f, 1.0f, 1.0f}; break;
            case ProjectileType::Grenade:
            case ProjectileType::Mortar:  col = {0.3f, 1.0f, 0.3f, 1.0f}; break;
            default:                      col = {1,1,1,1};    break;
        }
        r.drawSprite(p.pos, 0.3f, col);
    }

    // Render explosion sprites with bright center
    for (auto& e : explosions) {
        float t = e.lifetime / e.maxLifetime;
        float size = e.radius * (1.0f + (1.0f - t) * 2.0f);
        // Hot white core (shrinks over time)
        float coreSize = size * 0.3f * t;
        r.drawSprite(e.pos, coreSize, {1.0f, 1.0f, 0.9f, t * 0.8f});
        // Colored fireball (expands, fades)
        r.drawSprite(e.pos, size * 0.5f, {e.color.r, e.color.g, e.color.b, t * 0.4f});
    }
    for (const auto& light : effectLights) {
        const float fade = dynamicLightFade(light.age, light.delay, light.lifetime);
        if (fade <= 0.0f) continue;
        r.drawSprite(light.pos, light.radius * (0.65f + 0.35f * fade),
                     {1.0f, 0.72f, 0.28f, 0.28f * fade});
    }

    // All remaining effects share an explicit depth-tested, depth-read-only
    // state. Their batches cannot leak additive blending into later passes.
    r.beginTransparentPass();
    renderParticles();
    renderPrecipitation();
    r.endTransparentPass();

    // Render bots
    auto* shader = ShaderManager::getDefaultShader();
    if (shader) shader->bind();
    for (auto& b : bots) {
        if (!b.alive) continue;
        if (!b.shape) {
            // Load shape on first render
            auto& fs = Engine::instance().fs();
            for (auto* p : {"shapes/bioderm_light.dts", "shapes/bioderm_medium.dts", "shapes/bioderm_heavy.dts"}) {
                auto d = fs.read(p);
                if (!d.empty()) {
                    DTSShape* s = new DTSShape;
                    s->name = "bot";
                    if (s->load(d.data(), d.size())) {
                        b.shape = s;
                        break;
                    }
                    delete s;
                }
            }
        }
        if (b.shape && b.shape->loaded) {
            MatrixF model;
            Point3F ax = {0, 1, 0};
            model.setRotationAxis(ax, b.moveYaw);
            model.setTranslation(b.pos);
            Engine::instance().renderer().setModel(model * b.shape->upOrientation());
            shader->setUniform("uUseTexture", (int32_t)0);
            shader->setUniform("uUseLightmap", (int32_t)0);
            b.shape->render(DTSShape::SelectDetail);
        }
        // Health bar above bot
        {
            auto& ren = Engine::instance().renderer();
            auto* font = ren.getFont();
            if (font) {
                Point3F above = {b.pos.x, b.pos.y + 2.5f, b.pos.z};
                Point3F screen = worldToScreen(above, ren.viewMatrix(),
                    ren.projectionMatrix(), ren.config().width, ren.config().height);
                if (screen.z > 0 && screen.x >= 0 && screen.x <= ren.config().width && screen.y >= 0 && screen.y <= ren.config().height) {
                    ScreenSpace2D screenSpace(ren);
                    float barW = 40, barH = 5;
                    float by = screen.y - 15;
                    Engine::instance().renderer().drawBox({{screen.x - barW/2 - 1, by - 1, 0},
                        {screen.x + barW/2 + 1, by + barH + 1, 0}}, {0,0,0,0.5f});
                    float hp = std::max(0.0f, b.health / 100.0f);
                    ColorF hc = hp > 0.5f ? ColorF{0,1,0,0.9f} : hp > 0.25f ? ColorF{1,1,0,0.9f} : ColorF{1,0,0,0.9f};
                    Engine::instance().renderer().drawBox({{screen.x - barW/2, by, 0},
                        {screen.x - barW/2 + barW * hp, by + barH, 0}}, hc);
                }
            }
        }
    }
}

void World::spawnBots(int count) {
    bots.clear();
    for (int i = 0; i < count; i++) {
        Bot b;
        b.startPos = {20.0f + (i % 5) * 15.0f, 5.0f, 20.0f + (i / 5) * 15.0f};
        b.pos = b.startPos;
        b.health = 100.0f;
        b.patrolOffset = i * 0.5f;
        b.moveYaw = 0;
        bots.push_back(b);
    }
    Console::instance().printf(LogLevel::Info, "Spawned %d bots", count);
}

void World::addObject(const WorldObject& obj) {
    WorldObject stored = obj;
    if (stored.shape && stored.shape->loaded && stored.boundsRadius <= 0.0f) {
        float radiusSquared = 0.0f;
        for (const auto& mesh : stored.shape->meshes) {
            for (const auto& vertex : mesh.vertices) {
                const float lengthSquared = vertex.pos.x * vertex.pos.x +
                    vertex.pos.y * vertex.pos.y + vertex.pos.z * vertex.pos.z;
                radiusSquared = std::max(radiusSquared, lengthSquared);
            }
        }
        stored.boundsRadius = std::sqrt(radiusSquared);
    }
    if (stored.shape) {
        stored.translucent = std::any_of(
            stored.shape->materialFlags.begin(), stored.shape->materialFlags.end(),
            [](uint32_t flags) {
                return (flags & (MatFlag_Translucent | MatFlag_Additive)) != 0;
            });
    }
    worldObjects.push_back(std::move(stored));
    const auto& added = worldObjects.back();
    dispatchMissionLifecycle(added, "onAdd");
}

void World::resetTriggerTracking() {
    for (auto& object : worldObjects)
        object.triggerOccupants.clear();
}

static std::string resolveMissionObjectName(const std::string& value);

bool World::setMissionObjectEnabled(const std::string& name, bool enabled) {
    const std::string resolvedName = resolveMissionObjectName(name);
    for (auto& object : worldObjects) {
        if (object.objectName != resolvedName) continue;
        if (missionClassIs(object.className, "PhysicalZone")) {
            object.physicalActive = enabled;
            triggerVolumeChanged(object.triggerOccupants);
            return true;
        }
        if (missionClassIs(object.className, "ForceFieldBare")) {
            object.forceFieldOpen = !enabled;
            return true;
        }
        if (missionClassIs(object.className, "Item")) {
            object.itemActive = enabled;
            // Item pickups have a separate runtime record used by the
            // collection loop. Keep it in lockstep with the mission object;
            // otherwise deactivate() only hides the shape while the player
            // can still collect the item.
            for (auto& item : items) {
                if (item.worldObjectIndex < 0 ||
                    item.worldObjectIndex >= (int)worldObjects.size() ||
                     &worldObjects[item.worldObjectIndex] != &object)
                    continue;
                item.enabled = enabled;
                if (!enabled) {
                    item.active = false;
                } else {
                    item.active = itemActiveAfterEnable(item.active, item.respawnTimer);
                    if (item.active) item.respawnTimer = 0.0f;
                }
                object.itemActive = item.active;
            }
            return true;
        }
        return false;
    }
    return false;
}

bool World::setMissionObjectHidden(const std::string& name, bool hidden) {
    const std::string resolved = resolveMissionObjectName(name);
    for (auto& object : worldObjects) {
        if (object.objectName != resolved) continue;
        if (!missionObjectCanBeHidden(object.className)) return false;
        object.visible = !hidden;
        return true;
    }
    return false;
}

static bool supportsMissionTransform(const World::WorldObject& object) {
    // All authored scene objects have a transform in Torque, including
    // volumes and markers that do not render a DTS shape.
    return !object.objectName.empty() && object.className != "AudioEmitter";
}

static std::string resolveMissionObjectName(const std::string& value) {
    char* end = nullptr;
    const long id = std::strtol(value.c_str(), &end, 10);
    if (end && *end == '\0' && id > 0) {
        for (const auto& object : ScriptEngine::instance().missionObjects())
            if (object.id == id) return object.name;
    }
    for (const auto& object : ScriptEngine::instance().missionObjects())
        if (missionObjectNameIs(object.name, value)) return object.name;
    return value;
}

bool World::setMissionObjectPosition(const std::string& name, const Point3F& position) {
    if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z)) return false;
    const std::string resolved = resolveMissionObjectName(name);
    for (auto& object : worldObjects) {
        if (object.objectName != resolved) continue;
        if (!supportsMissionTransform(object)) return false;
        object.pos = position;
        if (object.triggerVolume) triggerVolumeChanged(object.triggerOccupants);
        // Item pickups keep a converted runtime position separate from the
        // authored WorldObject transform. Keep both in sync when scripts move
        // an item, otherwise its mesh and collection volume diverge.
        if (missionClassIs(object.className, "Item")) {
            for (auto& item : items) {
                if (item.worldObjectIndex < 0 ||
                    item.worldObjectIndex >= (int)worldObjects.size() ||
                    &worldObjects[item.worldObjectIndex] != &object)
                    continue;
                item.pos = itemWorldPosition(position);
            }
        }
        return true;
    }
    return false;
}

bool World::getMissionObjectPosition(const std::string& name, Point3F& position) const {
    const std::string resolved = resolveMissionObjectName(name);
    for (const auto& object : worldObjects) {
        if (object.objectName != resolved) continue;
        if (!supportsMissionTransform(object)) return false;
        position = object.pos;
        return true;
    }
    return false;
}

bool World::setMissionObjectRotation(const std::string& name, const Point3F& axis, float angleDeg) {
    if (!std::isfinite(axis.x) || !std::isfinite(axis.y) || !std::isfinite(axis.z) || !std::isfinite(angleDeg)) return false;
    const std::string resolved = resolveMissionObjectName(name);
    for (auto& object : worldObjects) {
        if (object.objectName != resolved) continue;
        if (!supportsMissionTransform(object)) return false;
        object.rot = axis;
        object.rotAngleDeg = angleDeg;
        if (object.triggerVolume) triggerVolumeChanged(object.triggerOccupants);
        return true;
    }
    return false;
}

bool World::getMissionObjectRotation(const std::string& name, Point3F& axis, float& angleDeg) const {
    const std::string resolved = resolveMissionObjectName(name);
    for (const auto& object : worldObjects) {
        if (object.objectName != resolved) continue;
        if (!supportsMissionTransform(object)) return false;
        axis = object.rot;
        angleDeg = object.rotAngleDeg;
        return true;
    }
    return false;
}

bool World::setMissionObjectScale(const std::string& name, const Point3F& scale) {
    if (!std::isfinite(scale.x) || !std::isfinite(scale.y) || !std::isfinite(scale.z) ||
        scale.x == 0.0f || scale.y == 0.0f || scale.z == 0.0f) return false;
    const std::string resolved = resolveMissionObjectName(name);
    for (auto& object : worldObjects) {
        if (object.objectName != resolved) continue;
        if (!supportsMissionTransform(object)) return false;
        object.scale = scale;
        if (object.triggerVolume) triggerVolumeChanged(object.triggerOccupants);
        return true;
    }
    return false;
}

bool World::setSceneObjectScale(const std::string& name,const Point3F& scale) {
    if (!std::isfinite(scale.x)||!std::isfinite(scale.y)||!std::isfinite(scale.z)) return false;
    const std::string resolved=resolveMissionObjectName(name);
    for (auto& object:worldObjects) {
        if (object.objectName!=resolved||!supportsMissionTransform(object)) continue;
        object.scale=scale;
        if (object.triggerVolume) triggerVolumeChanged(object.triggerOccupants);
        return true;
    }
    return false;
}

bool World::getMissionObjectScale(const std::string& name, Point3F& scale) const {
    const std::string resolved = resolveMissionObjectName(name);
    for (const auto& object : worldObjects) {
        if (object.objectName != resolved) continue;
        if (!supportsMissionTransform(object)) return false;
        scale = object.scale;
        return true;
    }
    return false;
}

bool World::setMissionObjectDetailLevel(const std::string& name,int detailLevel) {
    if (detailLevel<0) return false;
    const std::string resolved=resolveMissionObjectName(name);
    for (auto& object:worldObjects) {
        if (object.objectName!=resolved||!missionClassIs(object.className,"InteriorInstance")||!object.shape) continue;
        if (detailLevel>=(int)object.shape->details.size()) return false;
        object.interiorDetailLevel=detailLevel;
        return true;
    }
    return false;
}

bool World::getMissionObjectDetailLevel(const std::string& name,int& detailLevel) const {
    const std::string resolved=resolveMissionObjectName(name);
    for (const auto& object:worldObjects) {
        if (object.objectName==resolved&&missionClassIs(object.className,"InteriorInstance")&&object.shape) {
            detailLevel=object.interiorDetailLevel>=0?object.interiorDetailLevel:0;
            return true;
        }
    }
    return false;
}

bool World::setMissionObjectInteriorLight(const std::string& name,const std::string& light,bool active) {
    const std::string resolved=resolveMissionObjectName(name);
    for (auto& object:worldObjects) {
        if (object.objectName!=resolved||!missionClassIs(object.className,"InteriorInstance")||
            !object.shape||!object.shape->isInterior) continue;
        const double now=Engine::instance().hasGame()?Engine::instance().game().gameTime():0.0;
        if (interiorLighting(object).setLightActive(*object.shape,light,active,now)) {
            ++interiorLightingVersion;
            return true;
        }
        return false;
    }
    return false;
}

bool World::setMissionObjectSkinBase(const std::string& name,const std::string& skinBase) {
    const std::string resolved=resolveMissionObjectName(name);
    for (auto& object:worldObjects) {
        if (object.objectName!=resolved||!missionClassIs(object.className,"InteriorInstance")) continue;
        if (strcasecmp(object.skinBase.c_str(),skinBase.c_str())==0) return false;
        object.skinBase=skinBase;
        return true;
    }
    return false;
}

bool World::setMissionObjectTransform(const std::string& name, const std::string& transform) {
    float values[7]{};
    const char* cursor = transform.c_str();
    for (float& value : values) {
        while (std::isspace(static_cast<unsigned char>(*cursor))) ++cursor;
        char* end = nullptr;
        value = std::strtof(cursor, &end);
        if (end == cursor) return false;
        cursor = end;
    }
    while (std::isspace(static_cast<unsigned char>(*cursor))) ++cursor;
    if (*cursor != '\0') return false;
    for (float value : values) if (!std::isfinite(value)) return false;
    const std::string resolved = resolveMissionObjectName(name);
    for (auto& object : worldObjects) {
        if (object.objectName != resolved) continue;
        if (!supportsMissionTransform(object)) return false;
        object.pos = {values[0], values[1], values[2]};
        if (object.triggerVolume) triggerVolumeChanged(object.triggerOccupants);
        // setTransform is also a supported script path for moving Item
        // objects. Keep the pickup volume aligned with the rendered item just
        // as setMissionObjectPosition does.
        if (missionClassIs(object.className, "Item")) {
            for (auto& item : items) {
                if (item.worldObjectIndex < 0 ||
                    item.worldObjectIndex >= (int)worldObjects.size() ||
                    &worldObjects[item.worldObjectIndex] != &object)
                    continue;
                item.pos = itemWorldPosition(object.pos);
            }
        }
        object.rot = {values[3], values[4], values[5]};
        object.rotAngleDeg = values[6];
        return true;
    }
    return false;
}

bool World::getMissionObjectTransform(const std::string& name, std::string& transform) const {
    const std::string resolved = resolveMissionObjectName(name);
    for (const auto& object : worldObjects) {
        if (object.objectName != resolved) continue;
        if (!supportsMissionTransform(object)) return false;
        char value[160];
        snprintf(value, sizeof(value), "%g %g %g %g %g %g %g",
                 object.pos.x, object.pos.y, object.pos.z,
                 object.rot.x, object.rot.y, object.rot.z, object.rotAngleDeg);
        transform = value;
        return true;
    }
    return false;
}

bool World::createMissionObjectCopy(const WorldObject& prototype, ScriptMissionObject record) {
    if (record.name.empty() || record.className.empty() ||
        missionClassIs(record.className,"AudioEmitter") ||
        missionClassIs(record.className,"TerrainBlock") ||
        missionClassIs(record.className,"InteriorInstance") ||
        missionClassIs(record.className,"WaterBlock")) return false;
    auto field=[&](const char* wanted,const char* fallback) {
        for (const auto& [key,value]:record.fields)
            if (missionRulesLower(key)==missionRulesLower(wanted)) return value.toString();
        return std::string(fallback);
    };
    WorldObject copy=prototype;
    copy.objectName=record.name;
    copy.className=record.className;
    copy.pos=parsePos(field("position","0 0 0"));
    float rotation[4]={0,0,1,0};
    std::sscanf(field("rotation","0 0 1 0").c_str(),"%f %f %f %f",
                &rotation[0],&rotation[1],&rotation[2],&rotation[3]);
    copy.rot={rotation[0],rotation[1],rotation[2]};
    copy.rotAngleDeg=rotation[3];
    copy.scale={1,1,1};
    const std::string scaleText=field("scale","1 1 1");
    std::sscanf(scaleText.c_str(),"%f %f %f",&copy.scale.x,&copy.scale.y,&copy.scale.z);
    copy.triggerOccupants.clear();
    copy.interiorLight.reset();
    copy.animTime=0.0f;
    const int newIndex=(int)worldObjects.size();
    ItemPickup pickup;
    bool copyPickup=false;
    if (prototype.itemPickup) {
        for (const auto& item:items) {
            if (item.worldObjectIndex<0||item.worldObjectIndex>=(int)worldObjects.size()) continue;
            if (worldObjects[(size_t)item.worldObjectIndex].objectName!=prototype.objectName) continue;
            pickup=item;
            pickup.worldObjectIndex=newIndex;
            pickup.pos=itemWorldPosition(copy.pos);
            pickup.respawnTimer=0.0f;
            pickup.enabled=true;
            pickup.active=true;
            copyPickup=true;
            break;
        }
    }
    const int missionId=ScriptEngine::instance().addMissionObjectRecord(std::move(record));
    if (!missionId) return false;
    addObject(copy);
    if (copyPickup) items.push_back(std::move(pickup));
    return true;
}

bool World::mountMissionObjectImage(const std::string& name, const std::string& image, int slot) {
    if (image.empty() || slot < 0 || slot >= 8) return false;
    const std::string resolved = resolveMissionObjectName(name);
    for (auto& object : worldObjects) {
        if (object.objectName != resolved) continue;
        const std::string lowerClass = missionRulesLower(object.className);
        if (!missionClassIs(object.className, "Turret") && !lowerClass.ends_with("turret") &&
            !missionClassIs(object.className, "Vehicle") &&
            !lowerClass.ends_with("vehicle")) return false;
        object.mountedImages[slot] = image;
        if (slot == 0) object.mountedShapeName = image;
        if (auto* ts = ScriptEngine::instance().ts()) {
            const std::string callback = object.className + "::onMount";
            if (ts->hasFunction(callback))
                 ts->callFunction(callback, {VMValue(resolved), VMValue(image), VMValue(slot)});
        }
        return true;
    }
    return false;
}

bool World::unmountMissionObjectImage(const std::string& name, int slot) {
    if (slot < 0 || slot >= 8) return false;
    const std::string resolved = resolveMissionObjectName(name);
    for (auto& object : worldObjects) {
        if (object.objectName != resolved) continue;
        const std::string lowerClass = missionRulesLower(object.className);
        if (!missionClassIs(object.className, "Turret") && !lowerClass.ends_with("turret") &&
            !missionClassIs(object.className, "Vehicle") &&
            !lowerClass.ends_with("vehicle")) return false;
        const std::string image = object.mountedImages[slot];
        object.mountedImages[slot].clear();
        if (slot == 0) {
            object.mountedShapeName.clear();
            object.mountedShape = nullptr;
        }
        if (auto* ts = ScriptEngine::instance().ts()) {
            const std::string callback = object.className + "::onUnmount";
            if (ts->hasFunction(callback))
                 ts->callFunction(callback, {VMValue(resolved), VMValue(image), VMValue(slot)});
        }
        return true;
    }
    return false;
}

bool World::getMissionObjectImage(const std::string& name, int slot, std::string& image) const {
    if (slot < 0 || slot >= 8) return false;
    const std::string resolved = resolveMissionObjectName(name);
    for (const auto& object : worldObjects) {
        if (object.objectName != resolved) continue;
        const std::string lowerClass = missionRulesLower(object.className);
        if (!missionClassIs(object.className, "Turret") && !lowerClass.ends_with("turret") &&
            !missionClassIs(object.className, "Vehicle") && !lowerClass.ends_with("vehicle")) return false;
        image = object.mountedImages[slot];
        return true;
    }
    return false;
}

bool World::deleteMissionObject(const std::string& name) {
    if (name.empty()) return false;
    const std::string resolved = resolveMissionObjectName(name);
    auto it = std::find_if(worldObjects.begin(), worldObjects.end(),
        [&resolved](const WorldObject& object) { return object.objectName == resolved; });
    if (it == worldObjects.end()) return false;
    if (auto* ts = ScriptEngine::instance().ts())
        // Console APIs accept either an object name or its numeric ID. Event
        // ownership and trigger occupants are keyed by the canonical name;
        // using the original numeric token leaves callbacks from a deleted
        // mission object alive until their original deadline.
        ts->cancelEventsForObject(resolved);
    dispatchMissionLifecycle(*it, "onRemove");
    const int removedIndex = (int)std::distance(worldObjects.begin(), it);
    items.erase(std::remove_if(items.begin(), items.end(),
        [removedIndex](const ItemPickup& item) {
            return item.worldObjectIndex == removedIndex;
        }), items.end());
    worldObjects.erase(it);
    ScriptEngine::instance().removeMissionObjectRecord(resolved);
    for (auto& item : items)
        if (item.worldObjectIndex > removedIndex) --item.worldObjectIndex;
    for (auto& object : worldObjects) object.triggerOccupants.erase(resolved);
    return true;
}

void Game::selectMapperObserverCamera(int index) {
    if (!mapperMode || index < 1 || index > (int)w->observerCameras().size())
        return;
    const auto& camera = w->observerCameras()[index - 1];
    freeCamPos = Math::torquePointToYUp(camera.pos);
    MatrixF rotation = Math::torqueRotationToYUp(
        camera.axis, -Math::DEG2RAD(camera.angleDeg));
    Point3F forward = rotation.transform({0, 0, -1});
    freeCamTarget = {
        freeCamPos.x + forward.x * 100.0f,
        freeCamPos.y + forward.y * 100.0f,
        freeCamPos.z + forward.z * 100.0f,
    };
    setFreeCamTarget(freeCamTarget);
    Console::instance().printf(LogLevel::Info,
        "Mapper: using observer camera %d", index);
}

void World::spawnProjectile(const Projectile& p) {
    projList.push_back(p);
}


bool World::sampleInteriorLight(int triangle, const Point3F& point, ShapeLighting::Color& out) {
    if (triangle < 0 || triangle >= (int)lightProbeInfo.size()) return false;
    const LightProbeTriangle& info = lightProbeInfo[triangle];
    const CollisionTri& tri = lightProbeTris[triangle];
    // The interior's current mode picks the lightmap; animated lights are
    // not sampled (the base image).
    const bool alarm = info.object >= 0 && info.object < (int)worldObjects.size() &&
        worldObjects[info.object].interiorLight && worldObjects[info.object].interiorLight->alarm();
    const uint32_t lightmap = alarm ? info.alarmLightmap : info.lightmap;
    if (!lightmap) return false;
    auto cached = lightmapPixelCache.find(lightmap);
    if (cached == lightmapPixelCache.end()) {
        LightmapPixels pixels;
        glBindTexture(GL_TEXTURE_2D, lightmap);
        GLint w = 0, h = 0;
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
        if (w > 0 && h > 0 && w <= 4096 && h <= 4096) {
            pixels.width = w;
            pixels.height = h;
            pixels.rgba.resize((size_t)w * h * 4);
            glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.rgba.data());
        }
        glBindTexture(GL_TEXTURE_2D, 0);
        cached = lightmapPixelCache.emplace(lightmap, std::move(pixels)).first;
    }
    const LightmapPixels& px = cached->second;
    if (px.width <= 0) return false;
    // Barycentric lightmap UV at the hit point.
    const Point3F v0{tri.v1.x - tri.v0.x, tri.v1.y - tri.v0.y, tri.v1.z - tri.v0.z};
    const Point3F v1{tri.v2.x - tri.v0.x, tri.v2.y - tri.v0.y, tri.v2.z - tri.v0.z};
    const Point3F v2{point.x - tri.v0.x, point.y - tri.v0.y, point.z - tri.v0.z};
    auto dot = [](const Point3F& a, const Point3F& b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
    const float d00 = dot(v0, v0), d01 = dot(v0, v1), d11 = dot(v1, v1);
    const float d20 = dot(v2, v0), d21 = dot(v2, v1);
    const float denom = d00 * d11 - d01 * d01;
    float wb = 0.0f, wc = 0.0f;
    if (std::fabs(denom) > 1e-12f) {
        wb = (d11 * d20 - d01 * d21) / denom;
        wc = (d00 * d21 - d01 * d20) / denom;
    }
    const float wa = 1.0f - wb - wc;
    const float u = info.uv[0].x * wa + info.uv[1].x * wb + info.uv[2].x * wc;
    const float v = info.uv[0].y * wa + info.uv[1].y * wb + info.uv[2].y * wc;
    // Bilinear, clamped to the edge, as the lightmap sampler.
    const float fx = std::clamp(u * px.width - 0.5f, 0.0f, (float)(px.width - 1));
    const float fy = std::clamp(v * px.height - 0.5f, 0.0f, (float)(px.height - 1));
    const int x0 = (int)fx, y0 = (int)fy;
    const int x1 = std::min(x0 + 1, px.width - 1), y1 = std::min(y0 + 1, px.height - 1);
    const float tx = fx - x0, ty = fy - y0;
    float channel[3];
    for (int c = 0; c < 3; ++c) {
        auto at = [&](int x, int y) { return (float)px.rgba[((size_t)y * px.width + x) * 4 + c]; };
        channel[c] = ((at(x0, y0) * (1 - tx) + at(x1, y0) * tx) * (1 - ty) +
                      (at(x0, y1) * (1 - tx) + at(x1, y1) * tx) * ty) / 255.0f;
    }
    out = {channel[0], channel[1], channel[2]};
    if (info.outsideVisible) {
        // Outside-visible surfaces add clamp(sun*NdotL + ambient).
        const float len = std::sqrt(dot(sunLightDir, sunLightDir));
        const float nDotL = len > 0.0f ? std::max(dot(tri.normal, sunLightDir) / len, 0.0f) : 0.0f;
        out.r = std::min(1.0f, out.r + std::min(1.0f, sunColor.r * nDotL + sunAmbient.r));
        out.g = std::min(1.0f, out.g + std::min(1.0f, sunColor.g * nDotL + sunAmbient.g));
        out.b = std::min(1.0f, out.b + std::min(1.0f, sunColor.b * nDotL + sunAmbient.b));
    }
    return true;
}

bool World::probeShapeLighting(const Point3F& center, int& mode, ShapeLighting::Color& color) {
    const float reach = ShapeLighting::ProbeReach;
    float t = 0.0f;
    Point3F hit{}, normal{};
    int triangle = -1;
    if (!lightProbeTris.empty() &&
        lightProbeGrid.raycast(lightProbeTris, center, {0, 1, 0}, reach, t, hit, normal, &triangle)) {
        // Under a roof: the interior lighting at the floor below.
        triangle = -1;
        if (!lightProbeGrid.raycast(lightProbeTris, center, {0, -1, 0}, reach, t, hit, normal, &triangle))
            return false;
        // Interiors without lighting data light shapes white.
        if (!sampleInteriorLight(triangle, hit, color)) color = {1.0f, 1.0f, 1.0f};
        mode = ShapeLighting::Interior;
        return true;
    }
    const float ndotl = terrainBlock.loaded ? terrainBlock.sampleLightmapNdotL(center.x, center.z) : -1.0f;
    if (ndotl >= 0.0f && terrainBlock.contains(center.x, center.z)) {
        color = ShapeLighting::terrainTexelLighting(ndotl, {sunColor.r, sunColor.g, sunColor.b},
                                                    {sunAmbient.r, sunAmbient.g, sunAmbient.b});
        mode = ShapeLighting::Terrain;
        return true;
    }
    mode = ShapeLighting::Sun;
    color = {1.0f, 1.0f, 1.0f};
    return true;
}

void World::applyShapeLighting(DTSShape& shape, ShapeLighting::State& state,
                               const MatrixF& renderModel, float dtMs) {
    const Point3F center = renderModel.transform(shape.boundsCenter());
    if (ShapeLighting::needsProbe(state, center.x, center.y, center.z) ||
        state.interiorLightingVersion != interiorLightingVersion) {
        state.interiorLightingVersion = interiorLightingVersion;
        int mode = state.mode;
        ShapeLighting::Color color = state.target;
        if (probeShapeLighting(center, mode, color))
            ShapeLighting::recordProbe(state, center.x, center.y, center.z, mode, color);
        else
            state.hasProbe = true, state.lastX = center.x, state.lastY = center.y, state.lastZ = center.z;
    }
    ShapeLighting::advance(state, dtMs);
    shape.lighting.mode = state.mode;
    shape.lighting.color = state.mode == ShapeLighting::Sun
        ? ColorF{1.0f, 1.0f, 1.0f, 1.0f}
        : ColorF{state.color.r, state.color.g, state.color.b, 1.0f};
}

float World::getHeight(float x, float z) const {
    // First check interior collision (buildings, etc.)
    if (interiorCollision.loaded) {
        float interiorH = interiorCollision.getHeight(x, z);
        if (interiorH > -1e9f) return interiorH;
    }

    return getTerrainHeight(x,z);
}

float World::getTerrainHeight(float x,float z) const {
    if (!terrainBlock.loaded || terrainBlock.heights.empty() ||
        !terrainBlock.contains(x, z) ||
        terrainBlock.isEmptySquare(x, z)) return -1e9f;

    return terrainBlock.sampleHeight(x, z);
}

float World::getFloorHeight(float x, float y, float z) const {
    if (interiorCollision.loaded) {
        const float interior = interiorCollision.getFloorHeight(x, y, z);
        if (interior > -1e9f) return interior;
    }
    if (!terrainBlock.loaded || terrainBlock.heights.empty() ||
        !terrainBlock.contains(x, z) || terrainBlock.isEmptySquare(x, z))
        return -1e9f;
    // A floor query must remain valid while an actor is penetrating the
    // surface.  Rejecting terrain above the query point makes a player that
    // crosses the terrain in one tick lose its floor and fall through it.
    // Callers already distinguish a floor from a ceiling by the query
    // direction/state, so return the authored terrain height unconditionally.
    return terrainBlock.sampleHeight(x, z);
}

World::PhysicalZoneEffect World::physicalZoneEffect(const Point3F& position) const {
    PhysicalZoneEffect result;
    for (const auto& object : worldObjects) {
        if (!missionClassIs(object.className, "PhysicalZone") || !object.physicalActive)
            continue;

        // Mission positions/scales are authored in T2's Z-up frame.  World
        // movement uses Y-up, and the existing mapper volume visualization
        // uses the same axis conversion.
        const Point3F center = Math::torquePointToYUp(object.pos);
        if (!transformedTriggerContains(object.trigger, position, center,
                                        object.scale, object.rot, object.rotAngleDeg))
            continue;

        result.velocityMod *= physicalZoneModifier(object.physicalVelocityMod);
        result.gravityMod *= physicalZoneModifier(object.physicalGravityMod);
        const Point3F force = physicalZoneForceToYUp(
            object.physicalForce, object.rot, object.rotAngleDeg);
        result.appliedForce.x += force.x;
        result.appliedForce.y += force.y;
        result.appliedForce.z += force.z;
    }
    return result;
}

void Game::setTimeScale(float value) {
    timeScale = GameTime::clampScale(value);
}

// ─── Particle System ──────────────────────────────────────────

void World::spawnExplosion(const Point3F& pos, const ColorF& color, float radius, int count) {
    // 1. Central bright flash (short-lived)
    {
        Particle p;
        p.pos = pos;
        p.vel = {0, 0, 0};
        p.lifetime = 0.15f;
        p.maxLifetime = 0.15f;
        p.size = radius * 0.8f;
        p.color = {1.0f, 0.95f, 0.8f, 1.0f};
        p.active = true;
        if (particles.size() < 1000) particles.push_back(p);
    }
    // 2. Fireball particles (orange/red, medium life)
    int fireCount = count / 2;
    for (int i = 0; i < fireCount; i++) {
        Particle p;
        float theta = ((float)std::rand() / RAND_MAX) * 3.14159f * 2.0f;
        float phi = ((float)std::rand() / RAND_MAX) * 3.14159f;
        float speed = ((float)std::rand() / RAND_MAX) * radius * 4.0f;
        p.pos = pos;
        p.vel = {sinf(phi) * cosf(theta) * speed, fabsf(cosf(phi)) * speed * 0.8f, sinf(phi) * sinf(theta) * speed};
        p.lifetime = 0.3f + ((float)std::rand() / RAND_MAX) * 0.4f;
        p.maxLifetime = p.lifetime;
        p.size = 0.3f + ((float)std::rand() / RAND_MAX) * 0.5f;
        // Vary from bright yellow to deep orange
        float t = (float)std::rand() / RAND_MAX;
        p.color = {1.0f, 0.4f + t * 0.5f, t * 0.2f, 1.0f};
        p.active = true;
        if (particles.size() < 1000) particles.push_back(p);
    }
    // 3. Smoke particles (dark, slower, longer-lived)
    int smokeCount = count / 3;
    for (int i = 0; i < smokeCount; i++) {
        Particle p;
        float theta = ((float)std::rand() / RAND_MAX) * 3.14159f * 2.0f;
        float phi = ((float)std::rand() / RAND_MAX) * 3.14159f * 0.5f;
        float speed = ((float)std::rand() / RAND_MAX) * radius * 1.5f;
        p.pos = pos;
        p.vel = {sinf(phi) * cosf(theta) * speed, fabsf(cosf(phi)) * speed * 0.5f + 1.0f, sinf(phi) * sinf(theta) * speed};
        p.lifetime = 0.6f + ((float)std::rand() / RAND_MAX) * 0.8f;
        p.maxLifetime = p.lifetime;
        p.size = 0.5f + ((float)std::rand() / RAND_MAX) * 0.8f;
        p.color = {0.3f, 0.3f, 0.3f, 0.6f};
        p.active = true;
        if (particles.size() < 1000) particles.push_back(p);
    }
}

void World::spawnExplosionEffect(const Point3F& pos,
                                 const V12::DecodedDataBlock* projectileData,
                                 const V12::DecodedDataBlock* explosionData,
                                 const std::map<uint32_t, ParsedDataBlock>* dataBlocks,
                                 const Point3F& impactNormal, int tick, bool endedWithDecal) {
    static constexpr size_t maxEffectInstances = 4096;
    if (!projectileData || !dataBlocks) return;
    const auto find = [&](uint32_t id) -> const V12::DecodedDataBlock* {
        auto it = dataBlocks->find(id);
        return it == dataBlocks->end() ? nullptr : &it->second.decoded;
    };
    if (endedWithDecal) for (uint32_t ref : projectileData->projectileDecalRefs) {
        const auto* block = find(ref);
        if (!block || !block->hasDecal || block->decal.texture.empty()) continue;
        const DecalBasis basis = makeDecalBasis(pos, impactNormal);
        bool duplicate = false;
        for (const auto& existing : effectDecals) {
            if (existing.sourceRef == ref && decalIsDuplicate(basis,
                    makeDecalBasis(existing.pos, existing.normal), ref)) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            EffectDecal decal;
            decal.data = block->decal;
            decal.sourceRef = ref;
            decal.normal = basis.normal;
            decal.pos = basis.position;
            decal.up = basis.bitangent;
            decal.sizeX = std::max(0.001f, std::fabs(block->decal.sizeX));
            decal.sizeY = std::max(0.001f, std::fabs(block->decal.sizeY));
            const DecalPrefs prefs = decalPrefs();
            if (prefs.max == 0) break;
            decal.lifetime = prefs.timeout;
            decal.frameSeed = ref * 2654435761u ^ (uint32_t)std::lround(pos.x * 100.0f) ^
                (uint32_t)std::lround(pos.y * 100.0f) ^ (uint32_t)std::lround(pos.z * 100.0f);
            if (block->decal.randomize) decal.angle = (decal.frameSeed / 4294967296.0f) * Math::PI * 2.0f;
            Engine::instance().renderer().loadTextureFrames(
                block->decal.texture.c_str(), decal.textures, decal.textureDurations);
            if (!decal.textures.empty()) decal.texture = decal.textures.front();
            while ((int)effectDecals.size() >= prefs.max) effectDecals.erase(effectDecals.begin());
            effectDecals.push_back(std::move(decal));
        }
        break;
    }
    const V12::DecodedDataBlock* selectedExplosion = explosionData;
    uint32_t selectedExplosionId = projectileData->projectileExplosionRef;
    if (projectileData->projectileUnderwaterExplosionRef != 0) {
        float highestWaterLevel = -std::numeric_limits<float>::infinity();
        for (const auto& body : waterBodies) {
            if (!waterBodyCanAffectSurface(body.active, body.liquidType)) continue;
            if (!waterBodyContainsHorizontal(pos.x, pos.z, body.originX,
                                             body.originZ, body.sizeX, body.sizeY))
                continue;
            if (body.level > highestWaterLevel &&
                body.level - pos.y >= projectileData->projectileDepthTolerance) {
                selectedExplosion = find(projectileData->projectileUnderwaterExplosionRef);
                selectedExplosionId = projectileData->projectileUnderwaterExplosionRef;
                highestWaterLevel = body.level;
            }
        }
    }
    if (!selectedExplosion || !selectedExplosion->hasExplosion) return;
    spawnExplosionData(selectedExplosion, selectedExplosionId, pos, *dataBlocks, impactNormal, tick);
}

void World::spawnExplosionData(const V12::DecodedDataBlock* explosion, uint32_t explosionId,
                               const Point3F& pos, const std::map<uint32_t, ParsedDataBlock>& dataBlocks,
                               const Point3F& impactNormal, int tick, int depth) {
    static constexpr size_t maxEffectInstances = 4096;
    if (!explosion || !explosion->hasExplosion) return;
    const auto find = [&](uint32_t id) -> const V12::DecodedDataBlock* {
        auto it = dataBlocks.find(id);
        return it == dataBlocks.end() ? nullptr : &it->second.decoded;
    };
    const auto addEmitter = [&](uint32_t emitterId, bool burst, int burstCount,
                                float effectLifetime, float effectDelay, const Point3F& origin,
                                TimelineRandom& random, float radialRadius = -1.0f) {
        const auto* emitterBlock = find(emitterId);
        if (!emitterBlock || !emitterBlock->hasEmitter || emitterBlock->emitter.particleRefs.empty()) return;
        const auto* particleBlock = find(emitterBlock->emitter.particleRefs.front());
        if (!particleBlock || !particleBlock->hasParticle) return;
        EffectEmitter emitter;
        emitter.pos = origin;
        emitter.emitter = emitterBlock->emitter;
        emitter.particle = particleBlock->particle;
        for (const std::string& name : emitter.particle.textures) {
            std::vector<uint32_t> frames;
            std::vector<float> durations;
            Engine::instance().renderer().loadTextureFrames(name.c_str(), frames, durations);
            if (durations.empty() && !frames.empty()) durations.assign(frames.size(), 1.0f);
            emitter.textures.insert(emitter.textures.end(), frames.begin(), frames.end());
            emitter.textureDurations.insert(emitter.textureDurations.end(), durations.begin(), durations.end());
        }
        if (!emitter.textures.empty()) emitter.texture = emitter.textures.front();
        emitter.burst = burst;
        emitter.burstCount = std::max(0, burstCount);
        emitter.radialRadius = radialRadius;
        emitter.radialNormal = impactNormal;
        emitter.delay = effectDelay;
        emitter.age = -effectDelay;
        if (effectLifetime > 0.0f) {
            emitter.lifetime = effectLifetime;
        } else {
            const float emitterLifetimeMS = (float)emitter.emitter.lifetimeMS +
                (float)random.intInclusive(emitter.emitter.lifetimeVarianceMS);
            emitter.lifetime = std::max(0.0f, emitterLifetimeMS / 1000.0f);
        }
        emitter.nextEmission = burst ? -1.0f : 0.0f;
        emitter.particles.reserve((size_t)std::min(burstCount, 512));
        if (effectEmitters.size() < maxEffectInstances)
            effectEmitters.push_back(std::move(emitter));
    };
    std::vector<const V12::DecodedDataBlock*> explosionStack;
    // Explosion::onAdd at `addTick`, `startDelay` seconds after this call
    // (a sub-explosion's onAdd runs when its parent explodes).
    std::function<void(const V12::DecodedDataBlock*, uint32_t, int, const Point3F&, int, float)> spawnGraph;
    spawnGraph = [&](const V12::DecodedDataBlock* block, uint32_t blockId, int depth, const Point3F& origin,
                     int addTick, float startDelay) {
        if (!block || !block->hasExplosion || depth > 4) return;
        if (std::find(explosionStack.begin(), explosionStack.end(), block) != explosionStack.end()) return;
        explosionStack.push_back(block);
        const auto& effect = block->explosion;
        const Point3F effectOrigin = origin;
        const Point3F torqueOrigin{origin.x, -origin.z, origin.y};
        const int density = std::clamp(effect.particleDensity, 0, 512);
        // The explosion's own shape and its "ambient" sequence.
        int shapeIndex = -1;
        if (!effect.shape.empty()) {
            const std::string path = normalizeShapePath(effect.shape);
            if (auto cached = explosionShapeIndex.find(path); cached != explosionShapeIndex.end()) {
                shapeIndex = cached->second;
            } else {
                auto shapeData = Engine::instance().fs().read(path.c_str());
                DTSShape shape;
                shape.name = path;
                if (!shapeData.empty() && shape.load(shapeData.data(), shapeData.size())) {
                    shapeIndex = (int)explosionShapes.size();
                    explosionShapes.push_back(std::move(shape));
                }
                explosionShapeIndex[path] = shapeIndex;
            }
        }
        int ambientIndex = -1;
        float ambientDuration = 0.0f;
        if (shapeIndex >= 0) {
            const auto& anims = explosionShapes[shapeIndex].animations;
            for (size_t i = 0; i < anims.size(); ++i) {
                if (missionLower(anims[i].name) != "ambient") continue;
                ambientIndex = (int)i;
                ambientDuration = anims[i].duration;
                break;
            }
        }
        // Explosion::onAdd: delay and lifetime +- randI() % (2v + 1) - v;
        // explode() replaces the lifetime with the ambient duration /
        // |playSpeed|. Both count from onAdd; processTick explodes once the
        // delay has passed and deletes at the lifetime, so an explosion whose
        // lifetime ends while it is still waiting is never seen.
        TimelineRandom random = timelineRandom({(double)blockId, (double)addTick, torqueOrigin.x,
                                                torqueOrigin.y, torqueOrigin.z});
        const int delayMS = std::max(0, effect.delayMS + random.intInclusive(effect.delayVarianceMS));
        const int armedLifetimeMS = effect.lifetimeMS + random.intInclusive(effect.lifetimeVarianceMS);
        const int lifetimeMS = ambientDuration > 0.0f && effect.playSpeed != 0.0f
            ? (int)std::lround(ambientDuration / std::fabs(effect.playSpeed) * 1000.0f) : armedLifetimeMS;
        const int explodeTicks = delayMS > 0 ? delayMS / 32 + 1 : 0;
        const int armedLifetimeTicks = std::max(1, (armedLifetimeMS + 31) / 32);
        if (explodeTicks > 0 && explodeTicks >= armedLifetimeTicks) {
            explosionStack.pop_back();
            return;
        }
        const float explodeAt = (float)explodeTicks * 0.032f;       // after onAdd
        const float lifetime = std::max(0.0f, (float)lifetimeMS / 1000.0f);  // from onAdd
        const float effectDelay = startDelay + explodeAt;
        // Emitters are fed for as long as the explosion lives after exploding.
        const float effectLifetime = std::max(0.0f, lifetime - explodeAt);
        // Retail ExplosionData sends only a hasLight flag; its light colors
        // and radii are not networked and default to a zero radius, so a
        // client explosion casts no light.
        if (shapeIndex >= 0 && effectExplosionShapes.size() < maxEffectInstances) {
            EffectExplosionShape instance;
            instance.pos = effectOrigin;
            instance.shapeIndex = shapeIndex;
            // The instance clock runs from its own onAdd.
            instance.age = -startDelay;
            instance.delay = explodeAt;
            instance.playSpeed = effect.playSpeed;
            instance.faceViewer = effect.faceViewer;
            instance.times = effect.times;
            instance.sizes = effect.sizes;
            instance.lifetime = lifetime;
            instance.ambientIndex = ambientIndex;
            instance.roll = random() * 2.0f * Math::PI;
            effectExplosionShapes.push_back(std::move(instance));
        }
        if (effect.shakeCamera && effectCameraShakes.size() < maxEffectInstances) {
            EffectCameraShake shake;
            shake.pos = effectOrigin;
            shake.frequency = effect.shakeFrequency;
            shake.amplitude = effect.shakeAmplitude;
            shake.delay = effectDelay;
            shake.duration = std::max(0.0f, effect.shakeDuration);
            shake.radius = std::max(0.0f, effect.shakeRadius);
            shake.falloff = std::max(0.0f, effect.shakeFalloff);
            effectCameraShakes.push_back(shake);
        }
        if (effect.debrisRef) {
            // Explosion::launchDebris: debrisNum +- debrisNumVariance pieces
            // from 0.5 above the explosion, each along randomDir(normal,
            // theta, phi) at debrisVelocity +- debrisVelocityVariance.
            const auto* debrisBlock = find(effect.debrisRef);
            if (debrisBlock && debrisBlock->hasDebris) {
                const auto& data = debrisBlock->debris;
                const int debrisCount = std::max(0, effect.debrisNum + random.intInclusive(effect.debrisNumVariance));
                const Point3F launchPos{effectOrigin.x, effectOrigin.y + 0.5f, effectOrigin.z};
                const int shapeIndex = debrisShapeFor(data.shape);
                for (int debrisIndex = 0; debrisIndex < debrisCount &&
                     effectDebris.size() < maxEffectInstances; ++debrisIndex) {
                    const Point3F dir = DebrisPhysics::randomDir(impactNormal,
                        (float)effect.debrisThetaMin, (float)effect.debrisThetaMax,
                        (float)effect.debrisPhiMin, (float)effect.debrisPhiMax, random);
                    const float speed = effect.debrisVelocity +
                        (random() * 2.0f - 1.0f) * effect.debrisVelocityVariance;
                    launchDebris(data, launchPos, {dir.x * speed, dir.y * speed, dir.z * speed}, shapeIndex,
                                 -1, 0.2f, MatrixF{}, effectDelay, depth, dataBlocks, random);
                }
            }
        }
        if (effect.particleEmitterRef)
            // Explosion::explode: particleDensity particles within
            // particleRadius about the impact normal.
            addEmitter(effect.particleEmitterRef, true, density, effectLifetime, effectDelay, effectOrigin, random,
                       std::max(0.0f, effect.particleRadius));
        for (uint32_t ref : effect.emitterRefs)
            if (ref) addEmitter(ref, false, 0, effectLifetime, effectDelay, effectOrigin, random);
        if (effect.shockwaveRef) {
            const auto* shockwaveBlock = find(effect.shockwaveRef);
            if (shockwaveBlock && shockwaveBlock->hasShockwave) {
                EffectShockwave shockwave;
                shockwave.pos = effectOrigin;
                shockwave.data = shockwaveBlock->shockwave;
                const float delay = (float)shockwave.data.delayMS +
                    (float)random.intInclusive(shockwave.data.delayVariance);
                shockwave.age = -(effectDelay + std::max(0.0f, delay / 1000.0f));
                shockwave.velocity = shockwave.data.velocity;
                const float shockLifetime = (float)shockwave.data.lifetimeMS +
                    (float)random.intInclusive(shockwave.data.lifetimeVariance);
                shockwave.lifetime = std::max(0.001f, shockLifetime / 1000.0f);
                if (!shockwave.data.textures.empty()) {
                    std::vector<uint32_t> frames;
                    std::vector<float> durations;
                    Engine::instance().renderer().loadTextureFrames(
                        shockwave.data.textures.front().c_str(), frames, durations);
                    if (!frames.empty()) shockwave.texture = frames.front();
                }
                if (shockwave.data.textures.size() > 1) {
                    std::vector<uint32_t> frames;
                    std::vector<float> durations;
                    Engine::instance().renderer().loadTextureFrames(
                        shockwave.data.textures[1].c_str(), frames, durations);
                    if (!frames.empty()) shockwave.mapTexture = frames.front();
                }
                if (effectShockwaves.size() < maxEffectInstances)
                    effectShockwaves.push_back(std::move(shockwave));
            }
        }
        // Explosion::explode adds the sub-explosions; each one's onAdd
        // scatters it by its `offset` along a random direction in the
        // hemisphere above the impact (the normal taken as up).
        const int explodeTick = addTick + explodeTicks;
        TimelineRandom subRandom = timelineRandom({(double)blockId, (double)explodeTick, torqueOrigin.x,
                                                   torqueOrigin.y, torqueOrigin.z});
        for (uint32_t ref : effect.subExplosionRefs) {
            if (effectEmitters.size() >= maxEffectInstances &&
                effectShockwaves.size() >= maxEffectInstances) break;
            const auto* sub = find(ref);
            if (!sub || !sub->hasExplosion) continue;
            Point3F subOrigin = effectOrigin;
            const float offset = sub->explosion.offset;
            if (std::fabs(offset) > 1e-4f) {
                const float dx = subRandom() * 2.0f - 1.0f, dy = subRandom() * 2.0f - 1.0f, dz = subRandom();
                float len = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (len <= 0.0f) len = 1.0f;
                const Point3F shift = Math::torquePointToYUp({dx / len * offset, dy / len * offset, dz / len * offset});
                subOrigin = {subOrigin.x + shift.x, subOrigin.y + shift.y, subOrigin.z + shift.z};
            }
            spawnGraph(sub, ref, depth + 1, subOrigin, explodeTick, effectDelay);
        }
        explosionStack.pop_back();
    };
    spawnGraph(explosion, explosionId, depth, pos, tick, 0.0f);
}

int World::debrisShapeFor(const std::string& shapeName) {
    const std::string path = normalizeShapePath(shapeName);
    if (path.empty()) return -1;
    auto cached = debrisShapeIndex.find(path);
    if (cached == debrisShapeIndex.end()) {
        int index = -1;
        auto shapeData = Engine::instance().fs().read(path.c_str());
        DTSShape shape;
        shape.name = path;
        if (!shapeData.empty() && shape.load(shapeData.data(), shapeData.size())) {
            index = (int)debrisShapes.size();
            debrisShapes.push_back(std::move(shape));
        } else {
            Console::instance().printf(LogLevel::Warn, "Debris: unable to load shape '%s'", path.c_str());
        }
        cached = debrisShapeIndex.emplace(path, index).first;
    }
    return cached->second;
}

void World::launchDebris(const V12::DecodedDataBlock::DebrisData& data, const Point3F& pos, const Point3F& vel,
                         int shapeIndex, int partObject, float partRadius, const MatrixF& orientation,
                         float delay, int depth, const std::map<uint32_t, ParsedDataBlock>& dataBlocks,
                         TimelineRandom& random) {
    EffectDebris debris;
    debris.body = DebrisPhysics::init(data, pos, vel, partRadius, random);
    debris.data = data;
    debris.id = ++nextDebrisId;
    debris.delay = std::max(0.0f, delay);
    debris.shapeIndex = shapeIndex;
    debris.partObject = partObject;
    debris.orientation = orientation;
    debris.depth = depth;
    debris.dataBlocks = &dataBlocks;
    // Debris::onAdd: emitters[0] and [1], with emitter sizes {1, 2, 3} and
    // {0, 1, 2} where the emitter takes its sizes from the instance.
    for (int slot = 0; slot < 2; ++slot) {
        const uint32_t ref = data.emitterRefs[slot];
        auto emitterBlock = ref ? dataBlocks.find(ref) : dataBlocks.end();
        if (emitterBlock == dataBlocks.end() || !emitterBlock->second.decoded.hasEmitter ||
            emitterBlock->second.decoded.emitter.particleRefs.empty()) continue;
        auto particleBlock = dataBlocks.find(emitterBlock->second.decoded.emitter.particleRefs.front());
        if (particleBlock == dataBlocks.end() || !particleBlock->second.decoded.hasParticle) continue;
        EffectEmitter emitter;
        emitter.debrisOwner = debris.id;
        emitter.debrisSlot = slot;
        emitter.pos = pos;
        emitter.emitter = emitterBlock->second.decoded.emitter;
        if (emitter.emitter.useEmitterSizes)
            emitter.emitter.sizes = slot == 0 ? std::vector<float>{1.0f, 2.0f, 3.0f}
                                              : std::vector<float>{0.0f, 1.0f, 2.0f};
        emitter.particle = particleBlock->second.decoded.particle;
        emitter.age = -debris.delay;
        emitter.delay = debris.delay;
        emitter.nextEmission = 0.0f;
        emitter.stopped = debris.delay > 0.0f;
        for (const std::string& name : emitter.particle.textures) {
            std::vector<uint32_t> frames;
            std::vector<float> durations;
            Engine::instance().renderer().loadTextureFrames(name.c_str(), frames, durations);
            if (durations.empty() && !frames.empty()) durations.assign(frames.size(), 1.0f);
            emitter.textures.insert(emitter.textures.end(), frames.begin(), frames.end());
            emitter.textureDurations.insert(emitter.textureDurations.end(), durations.begin(), durations.end());
        }
        if (!emitter.textures.empty()) emitter.texture = emitter.textures.front();
        effectEmitters.push_back(std::move(emitter));
    }
    effectDebris.push_back(std::move(debris));
}

void World::blowUpShape(const V12::DecodedDataBlock& shapeData, DTSShape* shape, const MatrixF& renderModel,
                        const Point3F& damageDir, const std::map<uint32_t, ParsedDataBlock>& dataBlocks, int tick) {
    // The world box centre: mObjBox (TSShape::bounds) under the transform.
    Point3F localCenter{0, 0, 0};
    if (shape) {
        localCenter = shape->boundsCenter();
        if (shape->hasHeaderBounds) {
            const Point3F& lo = shape->headerBoundsMin;
            const Point3F& hi = shape->headerBoundsMax;
            localCenter = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
        }
    }
    const Point3F center = renderModel.transform(localCenter);
    uint32_t explosionRef = shapeData.shapeExplosionRef;
    if (shapeData.shapeUnderwaterExplosionRef) {
        const float level = waterSurfaceAt(center.x, -center.z);
        if (std::isfinite(level) && level > center.y) explosionRef = shapeData.shapeUnderwaterExplosionRef;
    }
    if (explosionRef) {
        auto explosion = dataBlocks.find(explosionRef);
        if (explosion != dataBlocks.end())
            spawnExplosionData(&explosion->second.decoded, explosionRef, center, dataBlocks, damageDir, tick);
    }
    // TSPartInstance::breakShape of debrisShapeName: one piece per visible
    // object under the first subshape, each launched within 50 degrees of
    // the damage direction. Without a debris datablock the pieces use
    // DebrisData's defaults.
    if (shapeData.debrisShape.empty()) return;
    const int shapeIndex = debrisShapeFor(shapeData.debrisShape);
    if (shapeIndex < 0) return;
    const DTSShape& debrisShape = debrisShapes[shapeIndex];
    V12::DecodedDataBlock::DebrisData data;
    if (shapeData.shapeDebrisRef) {
        auto block = dataBlocks.find(shapeData.shapeDebrisRef);
        if (block != dataBlocks.end() && block->second.decoded.hasDebris) data = block->second.decoded.debris;
    }
    // The world rotation without the shape's own up conversion.
    MatrixF orientation = renderModel * (shape ? shape->upOrientation() : MatrixF{}).inverse();
    orientation.setTranslation({0, 0, 0});
    TimelineRandom random = timelineRandom({(double)shapeData.shapeExplosionRef, (double)tick,
                                            center.x, center.y, center.z});
    const int root = debrisShape.subShapeFirstNode.empty() ? -1 : debrisShape.subShapeFirstNode.front();
    const auto& nodeWorld = debrisShape.defaultTransforms;
    for (size_t object = 0; object < debrisShape.objectStartMesh.size(); ++object) {
        if (object < debrisShape.objectDefaults.size() && debrisShape.objectDefaults[object].vis < 0.01f) continue;
        const int first = debrisShape.objectStartMesh[object];
        const int count = object < debrisShape.objectNumMeshes.size() ? debrisShape.objectNumMeshes[object] : 0;
        // The object's highest detail mesh: the first of its meshes drawn by
        // detail 0.
        int meshIndex = -1;
        if (!debrisShape.details.empty())
            for (int32_t mi : debrisShape.details.front().meshIndices)
                if (mi >= first && mi < first + count) { meshIndex = mi; break; }
        if (meshIndex < 0 || meshIndex >= (int)debrisShape.meshes.size()) continue;
        const MeshData& mesh = debrisShape.meshes[meshIndex];
        if (mesh.vertices.empty()) continue;
        int node = mesh.nodeIndex;
        while (node >= 0 && node != root && node < (int)debrisShape.nodes.size())
            node = debrisShape.nodes[node].parentIndex;
        if (node < 0 || node != root) continue;
        const MatrixF toShape = mesh.nodeIndex >= 0 && mesh.nodeIndex < (int)nodeWorld.size()
            ? nodeWorld[mesh.nodeIndex] : MatrixF{};
        Point3F lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
        for (const auto& vertex : mesh.vertices) {
            const Point3F p = toShape.transform(vertex.pos);
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
        }
        // TSPartInstance's radius: half the box diagonal, halved again.
        const float radius = 0.25f * std::sqrt((hi.x - lo.x) * (hi.x - lo.x) + (hi.y - lo.y) * (hi.y - lo.y) +
                                               (hi.z - lo.z) * (hi.z - lo.z));
        const Point3F dir = DebrisPhysics::randomDir(damageDir, 0.0f, 50.0f, 0.0f, 360.0f, random);
        if (effectDebris.size() >= 4096) break;
        launchDebris(data, center, dir, shapeIndex, (int)object, radius, orientation, 0.0f, 0, dataBlocks, random);
    }
}

void World::spawnSplashEffect(const Point3F& inputPos,
                              const V12::DecodedDataBlock& splashBlock,
                              const std::map<uint32_t, ParsedDataBlock>& dataBlocks) {
    if (!splashBlock.hasSplash) return;
    const auto find = [&](uint32_t id) -> const V12::DecodedDataBlock* {
        auto it = dataBlocks.find(id);
        return it == dataBlocks.end() ? nullptr : &it->second.decoded;
    };
    Point3F pos = inputPos;
    bool onWater = false;
    float highestWaterLevel = -std::numeric_limits<float>::infinity();
    for (const auto& body : waterBodies) {
        if (!waterBodyCanAffectSurface(body.active, body.liquidType)) continue;
        if (waterBodyContainsHorizontal(pos.x, pos.z, body.originX,
                                        body.originZ, body.sizeX, body.sizeY) &&
            body.level > highestWaterLevel) {
            pos.y = body.level;
            onWater = true;
            highestWaterLevel = body.level;
        }
    }
    if (!onWater) {
        const float terrain = getHeight(pos.x, pos.z);
        if (terrain > -1e8f) pos.y = terrain;
    }

    const auto& data = splashBlock.splash;
    EffectShockwave ring;
    ring.pos = pos;
    ring.data.delayMS = data.delayMS;
    ring.data.delayVariance = data.delayVarianceMS;
    ring.data.lifetimeMS = data.ringLifetime > 0.0f ? (int32_t)data.ringLifetime : data.lifetimeMS;
    ring.data.lifetimeVariance = data.lifetimeVarianceMS;
    ring.data.width = std::fabs(data.width * data.scale.x);
    ring.data.height = data.height * data.scale.y;
    ring.data.velocity = data.velocity * data.scale.x;
    ring.data.acceleration = data.acceleration * data.scale.x;
    ring.data.texWrap = data.texWrap * data.texFactor;
    ring.data.numSegments = (int)data.numSegments;
    ring.data.renderBottom = false;
    ring.radius = data.startRadius * data.scale.x;
    ring.velocity = ring.data.velocity;
    const float delay = (float)data.delayMS +
        ((float)std::rand() / RAND_MAX * 2.0f - 1.0f) * data.delayVarianceMS;
    ring.age = -std::max(0.0f, delay / 1000.0f);
    const float lifetime = data.ringLifetime > 0.0f ? data.ringLifetime : (float)data.lifetimeMS;
    ring.lifetime = std::max(0.001f, lifetime / 1000.0f);
    ring.data.colors = data.colors;
    ring.data.times = data.times;
    for (const auto& textureName : data.textures) {
        std::vector<uint32_t> frames;
        std::vector<float> durations;
        Engine::instance().renderer().loadTextureFrames(textureName.c_str(), frames, durations);
        if (!frames.empty()) {
            if (ring.texture == UINT32_MAX) ring.texture = frames.front();
            else if (ring.mapTexture == UINT32_MAX) ring.mapTexture = frames.front();
        }
    }
    ring.drawMapTexture = ring.mapTexture != UINT32_MAX;
    if (effectShockwaves.size() < 4096) effectShockwaves.push_back(std::move(ring));

    for (uint32_t emitterId : data.emitterRefs) {
        const auto* emitterBlock = find(emitterId);
        if (!emitterBlock || !emitterBlock->hasEmitter || emitterBlock->emitter.particleRefs.empty()) continue;
        const auto* particleBlock = find(emitterBlock->emitter.particleRefs.front());
        if (!particleBlock || !particleBlock->hasParticle || effectEmitters.size() >= 4096) continue;
        EffectEmitter emitter;
        emitter.pos = pos;
        emitter.emitter = emitterBlock->emitter;
        emitter.particle = particleBlock->particle;
        emitter.burst = false;
        emitter.lifetime = std::max(0.001f, data.lifetimeMS / 1000.0f);
        emitter.age = -std::max(0.0f, delay / 1000.0f);
        for (const auto& name : emitter.particle.textures) {
            std::vector<uint32_t> frames;
            std::vector<float> durations;
            Engine::instance().renderer().loadTextureFrames(name.c_str(), frames, durations);
            emitter.textures.insert(emitter.textures.end(), frames.begin(), frames.end());
            emitter.textureDurations.insert(emitter.textureDurations.end(), durations.begin(), durations.end());
        }
        if (!emitter.textures.empty()) emitter.texture = emitter.textures.front();
        effectEmitters.push_back(std::move(emitter));
    }
    if (data.explosionRef) {
        const auto* explosionData = find(data.explosionRef);
        if (explosionData && explosionData->hasExplosion) {
            V12::DecodedDataBlock projectileData;
            projectileData.projectileExplosionRef = data.explosionRef;
            spawnExplosionEffect(pos, &projectileData, explosionData, &dataBlocks);
        }
    }
}

void World::clearEffects() {
    particles.clear();
    explosions.clear();
    effectEmitters.clear();
    effectShockwaves.clear();
    effectDebris.clear();
    effectExplosionShapes.clear();
    effectDecals.clear();
    effectLightnings.clear();
    weatherFlash = {};
    scriptedWeatherFlashPending = false;
    effectLights.clear();
    effectCameraShakes.clear();
}

void World::beginProjectileTrailSync() { ++trailGeneration; }

void World::syncProjectileTrail(int ownerId, const Point3F& pos, const Point3F& velocity,
                                const V12::DecodedDataBlock* projectileData,
                                const std::map<uint32_t, ParsedDataBlock>* dataBlocks) {
    if (!projectileData || !dataBlocks || !projectileData->projectileBaseEmitterRef) return;
    auto find = [&](uint32_t id) -> const V12::DecodedDataBlock* {
        auto it = dataBlocks->find(id);
        return it == dataBlocks->end() ? nullptr : &it->second.decoded;
    };
    const auto* emitterBlock = find(projectileData->projectileBaseEmitterRef);
    if (!emitterBlock || !emitterBlock->hasEmitter || emitterBlock->emitter.particleRefs.empty()) return;
    const auto* particleBlock = find(emitterBlock->emitter.particleRefs.front());
    if (!particleBlock || !particleBlock->hasParticle) return;
    auto it = std::find_if(effectEmitters.begin(), effectEmitters.end(),
        [ownerId](const EffectEmitter& e) { return e.projectileTrail && e.ownerId == ownerId; });
    if (it == effectEmitters.end()) {
        EffectEmitter emitter;
        emitter.pos = pos; emitter.ownerVelocity = velocity; emitter.ownerId = ownerId;
        emitter.projectileTrail = true; emitter.emitter = emitterBlock->emitter;
        emitter.particle = particleBlock->particle; emitter.nextEmission = 0.0f;
        emitter.axis = velocity;
        const float axisLength = std::sqrt(emitter.axis.x * emitter.axis.x +
            emitter.axis.y * emitter.axis.y + emitter.axis.z * emitter.axis.z);
        if (axisLength > 0.0001f) {
            emitter.axis.x /= axisLength; emitter.axis.y /= axisLength; emitter.axis.z /= axisLength;
        } else emitter.axis = {0, 1, 0};
        for (const std::string& name : emitter.particle.textures) {
            std::vector<uint32_t> frames;
            std::vector<float> durations;
            Engine::instance().renderer().loadTextureFrames(name.c_str(), frames, durations);
            if (durations.empty() && !frames.empty()) durations.assign(frames.size(), 1.0f);
            emitter.textures.insert(emitter.textures.end(), frames.begin(), frames.end());
            emitter.textureDurations.insert(emitter.textureDurations.end(), durations.begin(), durations.end());
        }
        if (!emitter.textures.empty()) emitter.texture = emitter.textures.front();
        if (getenv("TORCH_PROJ_TRACE")) {
            const auto& e = emitter.emitter; const auto& pd = emitter.particle;
            fprintf(stderr, "TRAIL owner=%d period=%d var=%d vel=%d theta=%g-%g orient=%d/%d life=%d inv=%d keys=%zu tex=%s drag=%g grav=%g inh=%g\n",
                    ownerId, (int)e.ejectionPeriodMS, (int)e.periodVariance, (int)e.ejectionVelocity, (double)e.thetaMin,
                    (double)e.thetaMax, (int)e.orientParticles, (int)e.orientOnVelocity, (int)pd.lifetimeMS,
                    (int)pd.useInvAlpha, pd.keys.size(), pd.textures.empty() ? "" : pd.textures[0].c_str(),
                    (double)pd.dragCoefficient, (double)pd.gravityCoefficient, (double)pd.inheritedVelFactor);
            for (const auto& k : pd.keys)
                fprintf(stderr, "  key t=%.2f rgba=%.2f,%.2f,%.2f,%.2f size=%.2f\n", k.time, k.red, k.green, k.blue, k.alpha, k.size * 50.0f);
        }
        effectEmitters.push_back(std::move(emitter));
        it = std::prev(effectEmitters.end());
    } else {
        it->pos = pos; it->ownerVelocity = velocity;
        it->axis = velocity;
        const float axisLength = std::sqrt(it->axis.x * it->axis.x +
            it->axis.y * it->axis.y + it->axis.z * it->axis.z);
        if (axisLength > 0.0001f) {
            it->axis.x /= axisLength; it->axis.y /= axisLength; it->axis.z /= axisLength;
        }
    }
    it->trailGeneration = trailGeneration;
}

void World::endProjectileTrailSync() {
    for (auto& e : effectEmitters)
        if (e.nodeEmitter && e.trailGeneration != trailGeneration) e.stopped = true;
    effectEmitters.erase(std::remove_if(effectEmitters.begin(), effectEmitters.end(),
        [this](const EffectEmitter& e) {
            return (e.projectileTrail && e.trailGeneration != trailGeneration) ||
                   (e.nodeEmitter && e.stopped && e.particles.empty());
        }),
        effectEmitters.end());
}

// Use a disjoint range from direct-demo emitters and slots within each
// native ghost lifetime. A recycled wire slot cannot carry a trail into a new actor.
static int64_t liveJetEmitterKey(uint64_t lifetime) {
    return -16 * (int64_t)lifetime;
}

bool World::syncNodeEmitter(int64_t key, uint32_t emitterRef, const Point3F& pos,
                            const Point3F& velocity, const Point3F& axis,
                            const std::map<uint32_t, ParsedDataBlock>& dataBlocks,
                            float emitScale) {
    auto it = std::find_if(effectEmitters.begin(), effectEmitters.end(),
        [key](const EffectEmitter& e) { return e.nodeEmitter && !e.stopped && e.nodeKey == key; });
    if (it == effectEmitters.end()) {
        auto emitterBlock = dataBlocks.find(emitterRef);
        if (emitterBlock == dataBlocks.end() || !emitterBlock->second.decoded.hasEmitter ||
            emitterBlock->second.decoded.emitter.particleRefs.empty()) return false;
        auto particleBlock = dataBlocks.find(emitterBlock->second.decoded.emitter.particleRefs.front());
        if (particleBlock == dataBlocks.end() || !particleBlock->second.decoded.hasParticle) return false;
        EffectEmitter emitter;
        emitter.nodeEmitter = true;
        emitter.nodeKey = key;
        emitter.emitter = emitterBlock->second.decoded.emitter;
        emitter.particle = particleBlock->second.decoded.particle;
        emitter.nextEmission = 0.0f;
        for (const std::string& name : emitter.particle.textures) {
            std::vector<uint32_t> frames;
            std::vector<float> durations;
            Engine::instance().renderer().loadTextureFrames(name.c_str(), frames, durations);
            if (durations.empty() && !frames.empty()) durations.assign(frames.size(), 1.0f);
            emitter.textures.insert(emitter.textures.end(), frames.begin(), frames.end());
            emitter.textureDurations.insert(emitter.textureDurations.end(), durations.begin(), durations.end());
        }
        if (!emitter.textures.empty()) emitter.texture = emitter.textures.front();
        effectEmitters.push_back(std::move(emitter));
        it = std::prev(effectEmitters.end());
    }
    it->pos = pos;
    it->ownerVelocity = velocity;
    it->emitScale = emitScale;
    const float length = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
    it->axis = length > 1e-4f ? Point3F{axis.x / length, axis.y / length, axis.z / length}
                              : Point3F{0, 1, 0};
    it->trailGeneration = trailGeneration;
    return true;
}

void World::removeProjectileTrail(int ownerId) {
    effectEmitters.erase(std::remove_if(effectEmitters.begin(), effectEmitters.end(),
        [ownerId](const EffectEmitter& e) { return e.projectileTrail && e.ownerId == ownerId; }),
        effectEmitters.end());
}

void World::spawnTrail(const Point3F& pos, const ColorF& color, float size) {
    Particle p;
    p.pos = pos;
    p.vel = {0, 0, 0};
    p.lifetime = 0.3f;
    p.maxLifetime = 0.3f;
    p.size = size;
    p.color = color;
    p.color.a = 0.5f;
    p.active = true;
    if (particles.size() < 1000) particles.push_back(p);
}

void World::updateParticles(float dt) {
    if (!particleTickIsUsable(dt)) return;
    for (auto& p : particles) {
        if (!p.active) continue;
        p.lifetime = particleLifetimeAfterTick(p.lifetime, dt);
        if (p.lifetime <= 0) { p.active = false; continue; }
        if (!std::isfinite(p.maxLifetime) || p.maxLifetime <= 0.0f) {
            p.active = false;
            continue;
        }
        p.vel.y -= 5.0f * dt; // gravity
        p.pos.x += p.vel.x * dt;
        p.pos.y += p.vel.y * dt;
        p.pos.z += p.vel.z * dt;
        p.size += dt * 0.5f; // expand
        float t = p.lifetime / p.maxLifetime;
        p.color.a = std::clamp(std::isfinite(t) ? t : 0.0f, 0.0f, 1.0f); // fade out
    }
    // Remove dead particles
    particles.erase(std::remove_if(particles.begin(), particles.end(),
        [](const Particle& p) { return !p.active; }), particles.end());

    for (auto& shape : effectExplosionShapes) {
        shape.age += dt;
        if (shape.age >= shape.lifetime) shape.active = false;
    }
    effectExplosionShapes.erase(std::remove_if(effectExplosionShapes.begin(), effectExplosionShapes.end(),
        [](const EffectExplosionShape& shape) { return !shape.active; }), effectExplosionShapes.end());

    // Debris::processTick in 32 ms ticks: the ray is the static world
    // (terrain and interiors; force fields are not in the mask) plus water
    // unless the datablock ignores it.
    {
        const float gravity = debrisGravityAcceleration(Engine::instance().game().getGravity(), 1.0f);
        struct PendingExplosion { uint32_t ref; Point3F pos; int depth; const std::map<uint32_t, ParsedDataBlock>* blocks; };
        std::vector<PendingExplosion> pending;
        for (auto& debris : effectDebris) {
            if (!debris.active) continue;
            float advance = dt;
            if (debris.delay > 0.0f) {
                debris.delay -= dt;
                if (debris.delay > 0.0f) continue;
                advance = -debris.delay;
                debris.delay = 0.0f;
            }
            const bool water = !debris.data.ignoreWater;
            const ProjectilePhysics::CastRay cast = [&](const Point3F& a, const Point3F& b,
                                                        ProjectilePhysics::RayHit& hit) {
                bool found = castStaticRay(a, b, hit);
                if (water) {
                    // Crossing a liquid surface downward.
                    const float level = waterSurfaceAt(b.x, -b.z);
                    if (std::isfinite(level) && a.y >= level && b.y < level && a.y != b.y) {
                        const float t = (a.y - level) / (a.y - b.y);
                        if (!found || t < hit.t) {
                            hit.t = t;
                            hit.point = {a.x + (b.x - a.x) * t, level, a.z + (b.z - a.z) * t};
                            hit.normal = {0, 1, 0};
                            found = true;
                        }
                    }
                }
                return found;
            };
            debris.tickTime += advance;
            while (debris.active && debris.tickTime >= DebrisPhysics::TickSeconds) {
                debris.tickTime -= DebrisPhysics::TickSeconds;
                debris.body.age += DebrisPhysics::TickSeconds;
                if (debris.body.age >= debris.body.lifetime) { debris.active = false; break; }
                if (DebrisPhysics::step(debris.body, debris.data, gravity, cast) ==
                        DebrisPhysics::StepResult::MaxBounce && debris.data.explodeOnMaxBounce) {
                    if (debris.data.explosionRef && debris.dataBlocks)
                        pending.push_back({debris.data.explosionRef, debris.body.pos, debris.depth + 1,
                                           debris.dataBlocks});
                    debris.active = false;
                }
            }
            // Debris::updateEmitters: emit along -velocity from the piece.
            const Point3F& v = debris.body.vel;
            const float speed = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
            const Point3F axis = speed > 1e-6f ? Point3F{-v.x / speed, -v.y / speed, -v.z / speed} : Point3F{0, 1, 0};
            for (auto& emitter : effectEmitters) {
                if (emitter.debrisOwner != debris.id) continue;
                emitter.pos = debris.body.pos;
                emitter.ownerVelocity = v;
                emitter.axis = axis;
                emitter.stopped = !debris.active;
            }
        }
        effectDebris.erase(std::remove_if(effectDebris.begin(), effectDebris.end(),
            [](const EffectDebris& debris) { return !debris.active; }), effectDebris.end());
        for (const auto& explosion : pending) {
            auto block = explosion.blocks->find(explosion.ref);
            if (block != explosion.blocks->end())
                spawnExplosionData(&block->second.decoded, explosion.ref, explosion.pos, *explosion.blocks,
                                   {0, 1, 0}, 0, explosion.depth);
        }
    }

    auto random01 = []() { return (float)std::rand() / (float)RAND_MAX; };
    // ParticleEmitter::emitParticles scales the time it emits over by
    // 1 / $pref::ParticleDensity (the Graphics tab's particle density slider):
    // the same as a longer ejection period.
    float particleDensity = 1.0f;
    if (auto* ts = Engine::instance().script().ts()) {
        const std::string value = ts->getGlobal("$pref::ParticleDensity").toString();
        if (!value.empty()) particleDensity = (float)std::atof(value.c_str());
    }
    if (!(particleDensity > 0.01f)) particleDensity = 1.0f;
    for (auto& emitter : effectEmitters) {
        const float previousAge = emitter.age;
        // emitParticles(..., dt * scale): a contrail emits over part of the frame.
        emitter.age += emitter.nodeEmitter ? dt * emitter.emitScale : dt;
        if (emitter.age < 0.0f) continue;
        auto emitOne = [&](float ageOffset, const Point3F& axis, const Point3F& base) {
            EffectParticle p;
            const float theta = Math::DEG2RAD(emitter.emitter.thetaMin + random01() *
                (emitter.emitter.thetaMax - emitter.emitter.thetaMin));
            // phiReferenceVel is angular velocity in degrees/sec. Variance is
            // sampled from [0, variance], as in ParticleSystem.ts.
            const float phi = Math::DEG2RAD(emitter.age * emitter.emitter.phiReferenceVel +
                random01() * emitter.emitter.phiVariance);

            // Start along the emitter axis, then apply theta and phi. The
            // perpendicular basis matches ParticleSystem.ts for arbitrary axes.
            Point3F axisX = std::fabs(axis.z) < 0.9f
                ? Point3F{axis.y, -axis.x, 0}
                : Point3F{-axis.z, 0, axis.x};
            const float axisXLength = std::sqrt(axisX.x * axisX.x + axisX.y * axisX.y + axisX.z * axisX.z);
            if (axisXLength > 0.0001f) {
                axisX.x /= axisXLength; axisX.y /= axisXLength; axisX.z /= axisXLength;
            } else axisX = {1, 0, 0};
            Point3F dir{
                axis.x * std::cos(theta) + axisX.x * std::sin(theta),
                axis.y * std::cos(theta) + axisX.y * std::sin(theta),
                axis.z * std::cos(theta) + axisX.z * std::sin(theta)
            };
            const float cosPhi = std::cos(phi), sinPhi = std::sin(phi);
            const Point3F cross{
                axis.y * dir.z - axis.z * dir.y,
                axis.z * dir.x - axis.x * dir.z,
                axis.x * dir.y - axis.y * dir.x
            };
            const float dot = dir.x * axis.x + dir.y * axis.y + dir.z * axis.z;
            dir = {
                dir.x * cosPhi + cross.x * sinPhi + axis.x * dot * (1.0f - cosPhi),
                dir.y * cosPhi + cross.y * sinPhi + axis.y * dot * (1.0f - cosPhi),
                dir.z * cosPhi + cross.z * sinPhi + axis.z * dot * (1.0f - cosPhi)
            };
            const float speed = ((float)emitter.emitter.ejectionVelocity +
                (random01() * 2.0f - 1.0f) * emitter.emitter.velocityVariance) / 100.0f;
            p.pos = base;
            p.pos.x += dir.x * (float)emitter.emitter.ejectionOffset / 100.0f;
            p.pos.y += dir.y * (float)emitter.emitter.ejectionOffset / 100.0f;
            p.pos.z += dir.z * (float)emitter.emitter.ejectionOffset / 100.0f;
            p.vel = {dir.x * speed, dir.y * speed, dir.z * speed};
            if (emitter.projectileTrail || emitter.nodeEmitter || emitter.debrisOwner) {
                p.vel.x += emitter.ownerVelocity.x * emitter.particle.inheritedVelFactor;
                p.vel.y += emitter.ownerVelocity.y * emitter.particle.inheritedVelFactor;
                p.vel.z += emitter.ownerVelocity.z * emitter.particle.inheritedVelFactor;
            }
            p.orientDir = p.vel;
            const float lifeMS = (float)emitter.particle.lifetimeMS +
                (random01() * 2.0f - 1.0f) * emitter.particle.lifetimeVarianceMS;
            p.lifetime = std::max(0.001f, lifeMS / 1000.0f);
            p.size = emitter.particle.keys.empty() ? 1.0f : emitter.particle.keys.front().size * 50.0f;
            p.texture = emitter.texture;
            p.textureIndex = 0;
            if (!emitter.textures.empty()) p.texture = emitter.textures.front();
            p.additive = !emitter.particle.useInvAlpha;
            if (!emitter.particle.keys.empty()) {
                const auto& k = emitter.particle.keys.front();
                p.color = {k.red, k.green, k.blue, k.alpha};
            }
            p.acc = {p.vel.x * emitter.particle.constantAcceleration,
                     p.vel.y * emitter.particle.constantAcceleration,
                     p.vel.z * emitter.particle.constantAcceleration};
            const float spinRandom = emitter.particle.spinRandomMin +
                ((float)std::rand() / RAND_MAX) *
                    (emitter.particle.spinRandomMax - emitter.particle.spinRandomMin);
            p.spinSpeed = emitter.particle.spinSpeed + spinRandom;
            if (!emitter.emitter.overrideAdvances && ageOffset > 0.0f) {
                // Match ParticleSystem.ts: particles emitted part-way through
                // a frame receive the remaining frame advance immediately.
                p.initialAdvance = std::max(0.0f, dt - ageOffset);
                if (p.initialAdvance >= p.lifetime) p.active = false;
            }
            if (emitter.particles.size() < 4096)
                emitter.particles.push_back(p);
        };
        if (emitter.burst && emitter.nextEmission < 0.0f) {
            if (emitter.radialRadius >= 0.0f) {
                Point3F az = emitter.radialNormal;
                const float azLen = std::sqrt(az.x * az.x + az.y * az.y + az.z * az.z);
                az = azLen > 1e-6f ? Point3F{az.x / azLen, az.y / azLen, az.z / azLen} : Point3F{0, 1, 0};
                const Point3F ref = std::fabs(az.y) < 0.98f ? Point3F{0, 1, 0} : Point3F{0, 0, -1};
                auto crossN = [](const Point3F& a, const Point3F& b) {
                    Point3F c{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
                    const float l = std::sqrt(c.x * c.x + c.y * c.y + c.z * c.z);
                    return l > 1e-6f ? Point3F{c.x / l, c.y / l, c.z / l} : Point3F{1, 0, 0};
                };
                const Point3F ay = crossN(az, ref), ax = crossN(az, ay);
                const float r = emitter.radialRadius;
                for (int i = 0; i < emitter.burstCount; ++i) {
                    const float u = r * (1.0f - 2.0f * random01()), v = r * (1.0f - 2.0f * random01());
                    const float w = r * random01();
                    const Point3F offset{ax.x * u + ay.x * v + az.x * w, ax.y * u + ay.y * v + az.y * w,
                                         ax.z * u + ay.z * v + az.z * w};
                    const float l = std::sqrt(offset.x * offset.x + offset.y * offset.y + offset.z * offset.z);
                    const Point3F axis = l > 1e-6f ? Point3F{offset.x / l, offset.y / l, offset.z / l} : az;
                    emitOne(0.0f, axis, {emitter.pos.x + offset.x, emitter.pos.y + offset.y, emitter.pos.z + offset.z});
                }
            } else {
                for (int i = 0; i < emitter.burstCount; ++i) emitOne(0.0f, emitter.axis, emitter.pos);
            }
            emitter.nextEmission = 0.0f;
        } else if (!emitter.burst && !emitter.stopped) {
            // A long frame can cross more than one ejection period. Torque
            // emits each due particle rather than dropping overdue emissions.
            const Point3F start = emitter.hasLastEmitPos ? emitter.lastEmitPos : emitter.pos;
            const float span = emitter.age - previousAge;
            while (emitter.age >= emitter.nextEmission &&
                   (emitter.lifetime <= 0.0f || emitter.nextEmission <= emitter.lifetime)) {
                const float ageOffset = std::max(0.0f, emitter.age - emitter.nextEmission);
                // ParticleEmitter::emitParticles(start, end): a particle due part-way
                // through the frame starts part-way along the emitter's path.
                const float f = span > 1e-6f ? std::clamp(1.0f - ageOffset / span, 0.0f, 1.0f) : 1.0f;
                const Point3F base{start.x + (emitter.pos.x - start.x) * f,
                                   start.y + (emitter.pos.y - start.y) * f,
                                   start.z + (emitter.pos.z - start.z) * f};
                emitOne(ageOffset, emitter.axis, base);
                const float period = std::max(0.001f,
                    ((float)emitter.emitter.ejectionPeriodMS +
                     (random01() * 2.0f - 1.0f) * emitter.emitter.periodVariance) / 1000.0f) * particleDensity;
                emitter.nextEmission += period;
                if (emitter.nextEmission > emitter.age && previousAge < 0.0f) break;
                if (emitter.particles.size() >= 4096) break;
            }
        }
        if (!emitter.hasLastEmitPos && emitter.nodeEmitter && emitter.nodeKey < 0) {
            const auto lifetime = static_cast<uint64_t>((15 - emitter.nodeKey) / 16);
            const int channel = (int)(emitter.nodeKey - liveJetEmitterKey(lifetime));
            if (channel <= 1 && getenv("TORCH_LIVE_JET_TRACE"))
                fprintf(stderr, "LIVE JET particles life=%llu count=%zu textures=%zu at=%.3f,%.3f,%.3f\n",
                        (unsigned long long)lifetime, emitter.particles.size(), emitter.textures.size(),
                        emitter.pos.x, emitter.pos.y, emitter.pos.z);
            if (channel >= 2 && getenv("TORCH_LIVE_VEHICLE_JET_TRACE"))
                fprintf(stderr, "LIVE VEHICLE FX particles life=%llu channel=%d count=%zu textures=%zu "
                        "at=%.3f,%.3f,%.3f axis=%.3f,%.3f,%.3f\n", (unsigned long long)lifetime,
                        channel, emitter.particles.size(), emitter.textures.size(),
                        emitter.pos.x, emitter.pos.y, emitter.pos.z,
                        emitter.axis.x, emitter.axis.y, emitter.axis.z);
        }
        emitter.lastEmitPos = emitter.pos;
        emitter.hasLastEmitPos = true;
        for (auto& p : emitter.particles) {
            if (!p.active) continue;
            const float particleDt = p.initialAdvance >= 0.0f
                ? std::exchange(p.initialAdvance, -1.0f) : dt;
            p.age += particleDt;
            if (p.age >= p.lifetime) { p.active = false; continue; }
            p.vel.x += p.acc.x * particleDt; p.vel.y += p.acc.y * particleDt; p.vel.z += p.acc.z * particleDt;
            const float drag = std::max(0.0f, 1.0f - emitter.particle.dragCoefficient * particleDt);
            p.vel.x *= drag; p.vel.y *= drag; p.vel.z *= drag;
            const Point3F wind = windAcceleration(emitter.particle.windCoefficient);
            p.vel.x += wind.x * particleDt;
            p.vel.y += wind.y * particleDt;
            p.vel.z += wind.z * particleDt;
            p.vel.y -= emitter.particle.gravityCoefficient * 9.81f * particleDt;
            p.pos.x += p.vel.x * particleDt; p.pos.y += p.vel.y * particleDt; p.pos.z += p.vel.z * particleDt;
            if (emitter.emitter.orientOnVelocity) p.orientDir = p.vel;
            p.spin += p.spinSpeed * particleDt;
            const float t = p.age / p.lifetime;
            if (!emitter.textures.empty()) {
                p.textureIndex = textureFrameIndex(emitter.textureDurations,
                                                    emitter.textures.size(), p.age);
                p.texture = emitter.textures[p.textureIndex];
            }
            if (emitter.particle.keys.size() >= 2) {
                std::vector<float> keyTimes;
                keyTimes.reserve(emitter.particle.keys.size());
                for (const auto& key : emitter.particle.keys) keyTimes.push_back(key.time);
                const ParticleKeyInterpolation interpolation =
                    particleKeyInterpolation(t, keyTimes);
                const auto& a = emitter.particle.keys[interpolation.lower];
                const auto& b = emitter.particle.keys[interpolation.upper];
                const float f = interpolation.fraction;
                const auto& colorA = emitter.emitter.useEmitterColors &&
                    emitter.emitter.colors.size() > interpolation.lower
                    ? emitter.emitter.colors[interpolation.lower] : a;
                const auto& colorB = emitter.emitter.useEmitterColors &&
                    emitter.emitter.colors.size() > interpolation.upper
                    ? emitter.emitter.colors[interpolation.upper] : b;
                p.color = {colorA.red + (colorB.red - colorA.red) * f,
                           colorA.green + (colorB.green - colorA.green) * f,
                           colorA.blue + (colorB.blue - colorA.blue) * f,
                           colorA.alpha + (colorB.alpha - colorA.alpha) * f};
                const float sizeA = emitter.emitter.useEmitterSizes &&
                    emitter.emitter.sizes.size() > interpolation.lower
                    ? emitter.emitter.sizes[interpolation.lower] : a.size * 50.0f;
                const float sizeB = emitter.emitter.useEmitterSizes &&
                    emitter.emitter.sizes.size() > interpolation.upper
                    ? emitter.emitter.sizes[interpolation.upper] : b.size * 50.0f;
                p.size = sizeA + (sizeB - sizeA) * f;
            }
        }
        emitter.particles.erase(std::remove_if(emitter.particles.begin(), emitter.particles.end(),
            [](const EffectParticle& p) { return !p.active; }), emitter.particles.end());
    }
    effectEmitters.erase(std::remove_if(effectEmitters.begin(), effectEmitters.end(),
        [this](const EffectEmitter& e) {
            if (e.debrisOwner) {
                if (!e.stopped || !e.particles.empty()) return false;
                // A delayed piece's emitter waits for its launch.
                return std::none_of(effectDebris.begin(), effectDebris.end(),
                    [&](const EffectDebris& d) { return d.id == e.debrisOwner; });
            }
            return (e.burst && e.age >= 0.0f && e.particles.empty()) ||
                   (!e.burst && e.lifetime > 0.0f && e.age > e.lifetime);
        }),
        effectEmitters.end());
    for (auto& shockwave : effectShockwaves) {
        const float previousAge = shockwave.age;
        shockwave.age += dt;
        if (shockwave.age < 0.0f) continue;
        // Only the portion after the delay may advance the wave.
        const float activeDt = previousAge < 0.0f
            ? std::min(dt, shockwave.age) : dt;
        shockwave.velocity += shockwave.data.acceleration * activeDt;
        shockwave.radius += shockwave.velocity * activeDt;
    }
    effectShockwaves.erase(std::remove_if(effectShockwaves.begin(), effectShockwaves.end(),
        [](const EffectShockwave& shockwave) {
            const float lifetime = shockwave.lifetime > 0.0f ? shockwave.lifetime :
                std::max(0.001f, shockwave.data.lifetimeMS / 1000.0f);
            return shockwave.age >= lifetime;
        }), effectShockwaves.end());
    for (auto& light : effectLights) light.age += dt;
    effectLights.erase(std::remove_if(effectLights.begin(), effectLights.end(),
        [](const EffectLight& light) { return light.age >= light.delay + light.lifetime; }),
        effectLights.end());
    for (auto& shake : effectCameraShakes) shake.age += dt;
    effectCameraShakes.erase(std::remove_if(effectCameraShakes.begin(), effectCameraShakes.end(),
        [](const EffectCameraShake& shake) { return shake.age >= shake.delay + shake.duration; }),
        effectCameraShakes.end());
    for (auto& lightning : effectLightnings) {
        if (lightning.strikesPerMinute <= 0.0f) continue;
        lightning.age += dt;
        if (lightning.life > 0.0f) lightning.life -= dt;
        if (lightning.age < lightning.nextStrike) continue;
        lightning.age = 0.0f;
        lightning.nextStrike = 60.0f / lightning.strikesPerMinute;
        auto random01 = [&]() {
            lightning.randomSeed = lightning.randomSeed * 1664525u + 1013904223u;
            return (lightning.randomSeed >> 8) * (1.0f / 16777216.0f);
        };
        const Point3F localStart{
            (random01() - 0.5f) * lightning.scale.x,
            lightning.scale.y * 0.5f,
            (random01() - 0.5f) * lightning.scale.z};
        const Point3F localEnd{
            localStart.x + (random01() * 2.0f - 1.0f) * lightning.strikeRadius,
            -lightning.scale.y * 0.5f,
            localStart.z + (random01() * 2.0f - 1.0f) * lightning.strikeRadius};
        const Point3F torqueStart = Math::torquePointToYUp(localStart);
        const Point3F torqueEnd = Math::torquePointToYUp(localEnd);
        lightning.start = {lightning.pos.x + lightning.rotation.transformNormal(torqueStart).x,
                           lightning.pos.y + lightning.rotation.transformNormal(torqueStart).y,
                           lightning.pos.z + lightning.rotation.transformNormal(torqueStart).z};
        lightning.end = {lightning.pos.x + lightning.rotation.transformNormal(torqueEnd).x,
                         lightning.pos.y + lightning.rotation.transformNormal(torqueEnd).y,
                         lightning.pos.z + lightning.rotation.transformNormal(torqueEnd).z};
        lightning.life = 0.12f;
    }
    for (auto& decal : effectDecals) decal.age += dt;
    effectDecals.erase(std::remove_if(effectDecals.begin(), effectDecals.end(),
        [](const EffectDecal& decal) { return decal.age >= decal.lifetime; }), effectDecals.end());
}

Point3F World::cameraShakeOffset(const Point3F& cameraPosition) const {
    Point3F result{};
    for (const auto& shake : effectCameraShakes) {
        const float elapsed = shake.age - shake.delay;
        if (elapsed < 0.0f || shake.duration <= 0.0f) continue;
        const float dx = cameraPosition.x - shake.pos.x;
        const float dy = cameraPosition.y - shake.pos.y;
        const float dz = cameraPosition.z - shake.pos.z;
        const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (shake.radius > 0.0f && distance >= shake.radius) continue;
        const float proximity = shake.radius > 0.0f
            ? std::pow(std::clamp(1.0f - distance / shake.radius, 0.0f, 1.0f), shake.falloff)
            : 1.0f;
        const float fade = std::clamp(1.0f - elapsed / shake.duration, 0.0f, 1.0f) * proximity;
        result.x += std::sin(elapsed * shake.frequency[0] * 6.2831853f) * shake.amplitude[0] * fade;
        result.y += std::sin(elapsed * shake.frequency[1] * 6.2831853f + 1.7f) * shake.amplitude[1] * fade;
        result.z += std::sin(elapsed * shake.frequency[2] * 6.2831853f + 3.1f) * shake.amplitude[2] * fade;
    }
    return result;
}

// SceneGraph scopes an object into every zone its world box overlaps: it is
// drawn when any of them is visible. Test the box's centre and corners
// (Torque space): a force field's box spans position + rotation x scale, a
// shape's its bounds sphere around its origin.
bool World::isObjectVisible(const WorldObject& obj, const Point3F& cameraPosition) const {
    std::vector<Point3F> points;
    if (obj.forceField) {
        MatrixF rotation;
        if (obj.rotAngleDeg != 0 && (obj.rot.x != 0 || obj.rot.y != 0 || obj.rot.z != 0)) {
            Point3F axis = obj.rot;
            const float length = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
            if (length > 0.0001f) {
                axis = {axis.x / length, axis.y / length, axis.z / length};
                rotation = Math::torqueRotationToYUp(axis, -Math::DEG2RAD(obj.rotAngleDeg));
            }
        }
        const MatrixF box = rotation * Math::torqueScaleToYUp(obj.scale);
        const Point3F origin = Math::torquePointToYUp(obj.pos);
        for (int i = 0; i < 9; ++i) {
            const Point3F local = i == 8 ? Point3F{0.5f, 0.5f, 0.5f}
                : Point3F{(float)(i & 1), (float)((i >> 1) & 1), (float)((i >> 2) & 1)};
            const Point3F yUp = box.transform(Math::torquePointToYUp(local)); // as the force-field pass places it
            points.push_back({origin.x + yUp.x, -(origin.z + yUp.z), origin.y + yUp.y});
        }
    } else {
        points.push_back(obj.pos);
        const float radius = obj.boundsRadius * std::max({std::fabs(obj.scale.x), std::fabs(obj.scale.y),
                                                          std::fabs(obj.scale.z), 1.0f});
        if (radius > 0.0f)
            for (int i = 0; i < 8; ++i)
                points.push_back({obj.pos.x + ((i & 1) ? radius : -radius),
                                  obj.pos.y + ((i & 2) ? radius : -radius),
                                  obj.pos.z + ((i & 4) ? radius : -radius)});
    }
    for (const Point3F& point : points)
        if (isPositionVisible(point, cameraPosition)) return true;
    return false;
}

bool World::isPositionVisible(const Point3F& torquePosition, const Point3F& cameraPosition) const {
    const Point3F worldPosition{torquePosition.x, torquePosition.z, -torquePosition.y};
    const auto& renderer = Engine::instance().renderer();
    if (currentSceneState.interiorVisibleZones.size() != worldObjects.size()) {
        currentSceneState.interiorVisibleZones.resize(worldObjects.size());
        currentSceneState.interiorVisibilityComputed.assign(worldObjects.size(), 0);
    }
    for (size_t managerIndex = 0; managerIndex < worldObjects.size(); managerIndex++) {
        const auto& manager = worldObjects[managerIndex];
        if (!manager.shape || !manager.shape->loaded || !manager.shape->isInterior ||
            manager.shape->interiorBSP.empty()) continue;
        MatrixF model;
        if (manager.rotAngleDeg != 0 && (manager.rot.x != 0 || manager.rot.y != 0 || manager.rot.z != 0)) {
            Point3F axis = manager.rot;
            const float length = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
            if (length > 0.0001f) {
                axis.x /= length; axis.y /= length; axis.z /= length;
                model = Math::torqueRotationToYUp(axis, -Math::DEG2RAD(manager.rotAngleDeg));
            }
        }
        model.setTranslation({manager.pos.x, manager.pos.z, -manager.pos.y});
        if (manager.scale.x != 1.0f || manager.scale.y != 1.0f || manager.scale.z != 1.0f)
            model = model * Math::torqueScaleToYUp(manager.scale);
        model = model * manager.shape->upOrientation();
        const MatrixF inverse = model.inverse();
        const int objectZone = manager.shape->interiorZoneForPoint(inverse.transform(worldPosition));
        if (objectZone < 0) continue;
        if (!currentSceneState.interiorVisibilityComputed[managerIndex]) {
            const Point3F localCamera = inverse.transform(cameraPosition);
            const int cameraZone = manager.shape->interiorZoneForPoint(localCamera);
            if (cameraZone >= 0)
                manager.shape->interiorVisibleZones(cameraZone, localCamera,
                    renderer.projection * renderer.view * model,
                    currentSceneState.interiorVisibleZones[managerIndex]);
            currentSceneState.interiorVisibilityComputed[managerIndex] = 1;
        }
        const auto& visible = currentSceneState.interiorVisibleZones[managerIndex];
        return visible.empty() || (objectZone < (int)visible.size() && visible[objectZone]);
    }
    return true;
}

void World::renderParticles() {
    auto& r = Engine::instance().renderer();
    auto* debrisShader = ShaderManager::getDefaultShader();
    if (debrisShader) debrisShader->bind();
    for (const auto& debris : effectDebris) {
        if (debris.delay > 0.0f || debris.shapeIndex < 0 || debris.shapeIndex >= (int)debrisShapes.size() ||
            !debrisShapes[debris.shapeIndex].loaded) continue;
        DTSShape& shape = debrisShapes[debris.shapeIndex];
        // Between the last two ticks; spin X then Z in object space.
        const DebrisPhysics::Body& b = debris.body;
        const float f = std::clamp(debris.tickTime / DebrisPhysics::TickSeconds, 0.0f, 1.0f);
        const Point3F pos{b.prevPos.x + (b.pos.x - b.prevPos.x) * f, b.prevPos.y + (b.pos.y - b.prevPos.y) * f,
                          b.prevPos.z + (b.pos.z - b.prevPos.z) * f};
        const float rotX = b.prevRotX + (b.rotX - b.prevRotX) * f;
        const float rotZ = b.prevRotZ + (b.rotZ - b.prevRotZ) * f;
        MatrixF model = debris.orientation *
            Math::torqueRotationToYUp({0, 0, 1}, Math::DEG2RAD(rotZ)) *
            Math::torqueRotationToYUp({1, 0, 0}, Math::DEG2RAD(rotX));
        model.setTranslation(pos);
        r.setModel(model * shape.upOrientation());
        if (debrisShader) {
            debrisShader->setUniform("uUseTexture", (int32_t)1);
            debrisShader->setUniform("uUseLightmap", (int32_t)0);
        }
        // DebrisData::fade: the last second fades out.
        shape.alphaScale = debris.data.fade ? std::clamp(b.lifetime - b.age, 0.0f, 1.0f) : 1.0f;
        shape.onlyObject = debris.partObject;
        shape.animatedNodeWorld.clear();
        shape.render(DTSShape::SelectDetail);
        shape.onlyObject = -1;
        shape.alphaScale = 1.0f;
    }
    for (auto& instance : effectExplosionShapes) {
        if (instance.age < instance.delay || instance.shapeIndex < 0 ||
            instance.shapeIndex >= (int)explosionShapes.size()) continue;
        DTSShape& shape = explosionShapes[instance.shapeIndex];
        if (!shape.loaded) continue;
        // Size keyframes over the whole lifetime (Explosion::processTick).
        std::array<float, 3> size{1.0f, 1.0f, 1.0f};
        const auto& times = instance.times;
        const auto& sizes = instance.sizes;
        if (!sizes.empty()) {
            const float t = instance.lifetime > 0.0f
                ? std::clamp(instance.age / instance.lifetime, 0.0f, 1.0f) : 1.0f;
            size = sizes.back();
            if (times.size() == sizes.size() && t <= times.front()) size = sizes.front();
            for (size_t i = 0; i + 1 < sizes.size() && i + 1 < times.size(); ++i) {
                if (t >= times[i] && t <= times[i + 1]) {
                    const float span = times[i + 1] - times[i];
                    const float f = span > 0.0f ? (t - times[i]) / span : 0.0f;
                    for (int c = 0; c < 3; ++c)
                        size[c] = sizes[i][c] + (sizes[i + 1][c] - sizes[i][c]) * f;
                    break;
                }
            }
        }
        MatrixF orient;
        orient.identity();
        if (instance.faceViewer) {
            // Point the explosion's +Z at the camera, then roll about it.
            Point3F fwd{r.cameraPos.x - instance.pos.x, r.cameraPos.y - instance.pos.y,
                        r.cameraPos.z - instance.pos.z};
            const float len = std::sqrt(fwd.x * fwd.x + fwd.y * fwd.y + fwd.z * fwd.z);
            if (len > 1e-4f) {
                fwd = {fwd.x / len, fwd.y / len, fwd.z / len};
                Point3F up{0, 1, 0};
                if (std::fabs(fwd.y) > 0.999f) up = {1, 0, 0};
                Point3F right{up.y * fwd.z - up.z * fwd.y, up.z * fwd.x - up.x * fwd.z,
                              up.x * fwd.y - up.y * fwd.x};
                const float rl = std::sqrt(right.x * right.x + right.y * right.y + right.z * right.z);
                right = {right.x / rl, right.y / rl, right.z / rl};
                up = {fwd.y * right.z - fwd.z * right.y, fwd.z * right.x - fwd.x * right.z,
                      fwd.x * right.y - fwd.y * right.x};
                orient.m[0][0] = right.x; orient.m[0][1] = up.x; orient.m[0][2] = fwd.x;
                orient.m[1][0] = right.y; orient.m[1][1] = up.y; orient.m[1][2] = fwd.y;
                orient.m[2][0] = right.z; orient.m[2][1] = up.z; orient.m[2][2] = fwd.z;
            }
            MatrixF roll;
            roll.setRotationAxis({0, 0, 1}, instance.roll);
            orient = orient * roll;
        }
        MatrixF translate, scale, flip;
        translate.identity();
        translate.setTranslation(instance.pos);
        scale.identity();
        scale.setScale({size[0], size[1], size[2]});
        // Explosion::prepModelView faces the shape opposite to projectiles;
        // the native frame keeps that facing without mirroring the shape.
        flip = Math::nativeDtsFrame();
        r.setModel(translate * orient * scale * flip * shape.upOrientation());
        if (debrisShader) {
            debrisShader->setUniform("uUseTexture", (int32_t)1);
            debrisShader->setUniform("uUseLightmap", (int32_t)0);
        }
        const float elapsed = std::max(0.0f, instance.age - instance.delay);
        if (instance.ambientIndex >= 0)
            shape.renderAnimationIndex(instance.ambientIndex, elapsed * instance.playSpeed,
                                       nullptr, 0, nullptr, 0, DTSShape::SelectDetail);
        else
            shape.render(DTSShape::SelectDetail);
    }
    std::vector<size_t> decalOrder(effectDecals.size());
    std::iota(decalOrder.begin(), decalOrder.end(), 0);
    std::stable_sort(decalOrder.begin(), decalOrder.end(), [&](size_t a, size_t b) {
        return effectDecals[a].data.renderPriority > effectDecals[b].data.renderPriority;
    });
    // DecalManager::renderDecal: nothing with decals off; full alpha for three
    // quarters of the timeout, then a fade over the last quarter.
    if (!decalPrefs().on) decalOrder.clear();
    for (size_t index : decalOrder) {
        const auto& decal = effectDecals[index];
        const float alpha = decal.age <= decal.lifetime * 0.75f ? 1.0f
            : std::clamp(1.0f - (decal.age - decal.lifetime * 0.75f) / (decal.lifetime * 0.25f), 0.0f, 1.0f);
        size_t frame = decalTextureFrame(decal.textureDurations, decal.textures.size(), decal.age,
                                          decal.lifetime, decal.data.randomize, decal.frameSeed);
        uint32_t texture = decal.textures.empty() ? 0 : decal.textures[frame];
        const uint32_t rows = std::max(1u, decal.data.textureRows), cols = std::max(1u, decal.data.textureCols);
        const uint32_t atlasFrame = decal.data.randomize ? decal.frameSeed % (rows * cols) :
            std::min<uint32_t>((uint32_t)(decal.age / std::max(0.001f, decal.lifetime) * rows * cols), rows * cols - 1);
        const float u0 = (atlasFrame % cols) / (float)cols, u1 = (atlasFrame % cols + 1) / (float)cols;
        const float v0 = (atlasFrame / cols) / (float)rows, v1 = (atlasFrame / cols + 1) / (float)rows;
        // Decals keep a world-fixed orientation (not toward the camera).
        const Point3F up = decal.up.x != 0.0f || decal.up.y != 0.0f || decal.up.z != 0.0f
            ? decal.up : makeDecalBasis(decal.pos, decal.normal).bitangent;
        r.drawOrientedSpriteRect(decal.pos, decal.sizeX, decal.sizeY, {1, 1, 1, alpha}, decal.normal,
                                 decal.angle, texture, u0, v0, u1, v1, false, &up);
    }
    for (auto& p : particles) {
        if (!p.active) continue;
        r.drawSprite(p.pos, p.size, p.color);
    }
    for (const auto& emitter : effectEmitters) {
        for (const auto& p : emitter.particles) {
            if (p.active) {
                // Oriented particles lie along their direction; billboards
                // spin (spinSpeed is degrees per second).
                if (emitter.emitter.orientParticles)
                    r.drawVelocitySprite(p.pos, p.size, p.color, p.orientDir, p.texture, p.additive);
                else
                    r.drawSprite(p.pos, p.size, p.color, p.texture, p.additive, p.spin * Math::PI / 180.0f);
            }
        }
    }
    for (const auto& shockwave : effectShockwaves) {
        if (shockwave.age < 0.0f) continue;
        const int segments = std::max(4, std::min(shockwave.data.numSegments, 128));
        const float life = shockwave.lifetime > 0.0f ? shockwave.lifetime :
            std::max(0.001f, shockwave.data.lifetimeMS / 1000.0f);
        ColorF color = interpolateShockwaveColor(shockwave.data,
            std::clamp(shockwave.age / life, 0.0f, 1.0f));
        color.a *= std::clamp(1.0f - shockwave.age / life, 0.0f, 1.0f);
        Point3F shockwaveCenter = shockwave.pos;
        Point3F shockwaveNormal{0, 1, 0};
        if (shockwave.data.mapToTerrain) {
            const float terrainHeight = getHeight(shockwaveCenter.x, shockwaveCenter.z);
            if (terrainHeight <= -1e8f) continue;
            shockwaveCenter.y = terrainHeight;
        }
        if (shockwave.data.orientToNormal) {
            const float eps = 0.5f;
            const float hx = getHeight(shockwaveCenter.x + eps, shockwaveCenter.z) -
                             getHeight(shockwaveCenter.x - eps, shockwaveCenter.z);
            const float hz = getHeight(shockwaveCenter.x, shockwaveCenter.z + eps) -
                             getHeight(shockwaveCenter.x, shockwaveCenter.z - eps);
            shockwaveNormal = {hx * -0.5f, 1.0f, hz * -0.5f};
        }
        const uint32_t texture = shockwave.data.mapToTerrain && shockwave.mapTexture != UINT32_MAX
            ? shockwave.mapTexture : shockwave.texture;
        r.drawShockwaveRing(shockwaveCenter, shockwave.radius, shockwave.data.width,
                            shockwave.data.height, segments, texture, color,
                             shockwave.data.texWrap, true, shockwave.data.renderBottom,
                             shockwaveNormal);
        if (shockwave.drawMapTexture && shockwave.mapTexture != UINT32_MAX) {
            ColorF foamColor = color;
            foamColor.a *= 0.35f;
            r.drawShockwaveRing(shockwaveCenter, shockwave.radius,
                                shockwave.data.width * 1.02f, shockwave.data.height,
                                segments, shockwave.mapTexture, foamColor,
                                shockwave.data.texWrap, false,
                                shockwave.data.renderBottom, shockwaveNormal);
        }
    }
    for (const auto& lightning : effectLightnings) {
        if (!lightningEnabled || !lightning.enabled || lightning.life <= 0.0f) continue;
        const float fade = std::clamp(lightning.life / 0.12f, 0.0f, 1.0f);
        const ColorF color{
            lightning.fadeColor.r + (lightning.color.r - lightning.fadeColor.r) * fade,
            lightning.fadeColor.g + (lightning.color.g - lightning.fadeColor.g) * fade,
            lightning.fadeColor.b + (lightning.color.b - lightning.fadeColor.b) * fade,
            lightning.fadeColor.a + (lightning.color.a - lightning.fadeColor.a) * fade};
        r.drawLine(lightning.start, lightning.end, color);
    }
}

// ─── Precipitation System ─────────────────────────────────────

void World::initPrecipitation(const PrecipitationState& state) {
    precipitation.randomSeed = state.randomSeed;
    precipitation.textureAge = 0.0f;
    const int dropCount = std::clamp(state.numDrops, 0, kMaxPrecipitationDrops);
    precipitation.drops.resize((size_t)dropCount);
    float halfW = state.boxWidth * 0.5f;
    float halfD = state.boxWidth * 0.5f;
    auto nextRandom = [&]() {
        precipitation.randomSeed = precipitation.randomSeed * 1664525u + 1013904223u;
        return (precipitation.randomSeed >> 8) * (1.0f / 16777216.0f);
    };
    for (auto& d : precipitation.drops) {
        d.pos.x = state.origin.x + nextRandom() * state.boxWidth - halfW;
        d.pos.y = state.origin.y + nextRandom() * state.boxHeight;
        d.pos.z = state.origin.z + nextRandom() * state.boxWidth - halfD;
        float speed = state.minSpeed + nextRandom() * (state.maxSpeed - state.minSpeed);
        const Point3F wind = state.useWind ? getTorchWindVelocity() : Point3F{};
        d.vel = {wind.x, -speed + wind.y, wind.z};
        d.cell = std::min(15, (int)(nextRandom() * 16.0f));
        d.active = true;
    }
}

bool World::setPrecipitation(int type, float percentage) {
    if (type < 0 || type > 7 || !std::isfinite(percentage) || percentage < 0.0f || percentage > 1.0f)
        return false;
    precipitation.type = type;
    if (percentage > 0.0f)
        precipitation.configuredPercentage = percentage;
    precipitation.percentage = percentage;
    if (percentage == 0.0f) {
        precipitation.active = false;
        precipitation.drops.clear();
        return true;
    }
    precipitation.active = true;
    precipitation.numDrops = std::max(1, (int)std::lround(precipitation.configuredDrops * percentage));
    initPrecipitation(precipitation);
    return true;
}

bool World::setPrecipitationEnabled(bool enabled) {
    return setPrecipitation(precipitation.type,
                             enabled ? precipitation.configuredPercentage : 0.0f);
}

bool World::setPrecipitationType(int type) {
    return setPrecipitation(type, precipitation.percentage);
}

bool World::setPrecipitationWind(const Point3F& velocity) {
    if (!std::isfinite(velocity.x) || !std::isfinite(velocity.y) || !std::isfinite(velocity.z)) return false;
    const Point3F oldWind = getTorchWindVelocity();
    setTorchWindVelocity(velocity);
    if (precipitation.active && precipitation.useWind)
        for (auto& drop : precipitation.drops)
            drop.vel = precipitationWindAdjustedVelocity(drop.vel, oldWind, velocity);
    return true;
}

bool World::setPrecipitationBox(float width, float height) {
    if (!std::isfinite(width) || !std::isfinite(height) || width <= 0.0f || height <= 0.0f) return false;
    precipitation.boxWidth = width;
    precipitation.boxHeight = height;
    if (precipitation.active) initPrecipitation(precipitation);
    return true;
}

void World::noteWeatherStrike(Point3F position, ColorF color, float radius, float now) {
    if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z) ||
        !std::isfinite(now) || !std::isfinite(radius)) return;
    weatherFlash = {position, color, now, std::clamp(radius, 60.0f, 440.0f)};
}

bool World::setLightningEnabled(bool enabled) {
    lightningEnabled = enabled;
    if (!enabled) {
        for (auto& lightning : effectLightnings) lightning.life = 0.0f;
        weatherFlash = {};
        scriptedWeatherFlashPending = false;
    }
    return true;
}

bool World::strikeLightning() {
    if (!lightningEnabled || effectLightnings.empty()) return false;
    bool struck = false;
    for (auto& lightning : effectLightnings) {
        if (!lightning.enabled) continue;
        lightning.age = lightning.nextStrike;
        lightning.nextStrike = 0.0f;
        if (!struck) {
            Point3F origin = lightning.pos;
            if (terrainBlock.loaded && terrainBlock.contains(origin.x, origin.z))
                origin.y = terrainBlock.sampleHeight(origin.x, origin.z) + 16.0f;
            const float span = std::max(std::fabs(lightning.scale.x), std::fabs(lightning.scale.y));
            noteWeatherStrike(origin, lightning.color, 140.0f + 0.36f * span, 0.0f);
            scriptedWeatherFlashPending = true;
        }
        struck = true;
    }
    return struck;
}

void World::updatePrecipitation(float dt, const Point3F& camPos) {
    if (!precipitation.active || precipitation.drops.empty()) return;
    dt = precipitationDelta(dt);
    if (dt <= 0.0f) return;
    // The precipitation volume follows the camera vertically as well as
    // horizontally. Mission object positions are often at world origin, far
    // below the player's altitude on mountainous maps.
    if (precipitation.followCam && std::isfinite(camPos.y)) {
        const float newOriginY = camPos.y - precipitation.boxHeight * 0.5f;
        const float deltaY = newOriginY - precipitation.origin.y;
        for (auto& drop : precipitation.drops) drop.pos.y += deltaY;
        precipitation.origin.y = newOriginY;
    }
    if (precipitation.storming) {
        precipitation.stormElapsed+=dt;
        float fraction=precipitation.stormDuration>0.0f
            ? std::clamp(precipitation.stormElapsed/precipitation.stormDuration,0.0f,1.0f) : 1.0f;
        if (precipitation.stormElapsed+1e-6f>=precipitation.stormDuration) fraction=1.0f;
        const float percentage=precipitation.stormStartPercentage+
            (precipitation.stormTargetPercentage-precipitation.stormStartPercentage)*fraction;
        if (precipitation.stormElapsed+1e-6f>=precipitation.stormDuration) {
            precipitation.stormElapsed=precipitation.stormDuration;
            precipitation.storming=false;
        }
        if (std::fabs(percentage-precipitation.percentage)>1e-5f) {
            precipitation.percentage=percentage;
            if (percentage<=0.0f) {
                precipitation.active=false;
                precipitation.drops.clear();
                precipitation.numDrops=0;
            } else {
                precipitation.active=true;
                const int desired=std::clamp((int)std::lround(
                    precipitation.configuredDrops*percentage),1,kMaxPrecipitationDrops);
                precipitation.numDrops=desired;
                const size_t oldCount=precipitation.drops.size();
                precipitation.drops.resize((size_t)desired);
                auto nextRandom=[&]() {
                    precipitation.randomSeed=precipitation.randomSeed*1664525u+1013904223u;
                    return (precipitation.randomSeed>>8)*(1.0f/16777216.0f);
                };
                const float halfWidth=precipitation.boxWidth*0.5f;
                for (size_t i=std::min(oldCount,precipitation.drops.size());i<precipitation.drops.size();++i) {
                    auto& drop=precipitation.drops[i];
                    drop.pos.x=precipitation.origin.x+nextRandom()*precipitation.boxWidth-halfWidth;
                    drop.pos.y=precipitation.origin.y+nextRandom()*precipitation.boxHeight;
                    drop.pos.z=precipitation.origin.z+nextRandom()*precipitation.boxWidth-halfWidth;
                    const float speed=precipitation.minSpeed+
                        nextRandom()*(precipitation.maxSpeed-precipitation.minSpeed);
                    const Point3F wind=precipitation.useWind?getTorchWindVelocity():Point3F{};
                    drop.vel={wind.x,-speed+wind.y,wind.z};
                    drop.cell=std::min(15,(int)(nextRandom()*16.0f));
                    drop.active=true;
                }
            }
        }
    }
    precipitation.textureAge += dt;

    float boxY = precipitation.origin.y + precipitation.boxHeight;

    for (auto& d : precipitation.drops) {
        if (!d.active) continue;
        // Wind advects drops in all three axes; only moving Y makes weather
        // appear vertical even though the authored wind is replicated locally.
        d.pos = precipitationAdvancedPosition(d.pos, d.vel, dt);
        // Reset drop when it falls below the box
        if (d.pos.y < precipitation.origin.y - 5.0f) {
            d.pos.y = boxY;
            precipitation.randomSeed = precipitation.randomSeed * 1664525u + 1013904223u;
            float random = (precipitation.randomSeed >> 8) * (1.0f / 16777216.0f);
            float speed = precipitation.minSpeed + random * (precipitation.maxSpeed - precipitation.minSpeed);
            const Point3F wind = precipitation.useWind ? getTorchWindVelocity() : Point3F{};
            d.vel = {wind.x, -speed + wind.y, wind.z};
        }
    }

    // If following camera, re-center drops around camera
    if (precipitation.followCam) {
        for (auto& d : precipitation.drops) {
            if (!d.active) continue;
            d.pos.x = precipitationRecenterCoordinate(
                d.pos.x, camPos.x, precipitation.boxWidth);
            d.pos.z = precipitationRecenterCoordinate(
                d.pos.z, camPos.z, precipitation.boxWidth);
        }
    }
}

void World::renderPrecipitation() {
    if (!precipitation.active || !precipitation.visible || precipitation.drops.empty()) return;
    if (auto* ts = Engine::instance().script().ts()) {
        const VMValue preference = ts->getGlobal("$pref::precipitationOn");
        if (!preference.toString().empty() && !preference.toBool()) return;
    }
    auto& r = Engine::instance().renderer();
    ColorF dropColor = precipitation.color;
    uint32_t texture = 0;
    if (!precipitation.textures.empty()) {
        const size_t frame = textureFrameIndex(precipitation.textureDurations,
                                               precipitation.textures.size(),
                                               precipitation.textureAge);
        texture = precipitation.textures[frame];
    }
    if (texture && precipitation.sizeX > 0.0f && precipitation.sizeY > 0.0f) {
        // Precipitation::renderObject: camera-facing sizeX x sizeY quads, each
        // drop using one cell of the 4x4 drop atlas, alpha blended.
        const MatrixF& view = r.viewMatrix();
        const Point3F right{view.m[0][0], view.m[0][1], view.m[0][2]};
        const Point3F up{view.m[1][0], view.m[1][1], view.m[1][2]};
        const float hx = precipitation.sizeX * 0.5f, hy = precipitation.sizeY * 0.5f;
        for (auto& d : precipitation.drops) {
            if (!d.active) continue;
            const Point3F rx{right.x * hx, right.y * hx, right.z * hx};
            const Point3F uy{up.x * hy, up.y * hy, up.z * hy};
            const Point3F a{d.pos.x - rx.x - uy.x, d.pos.y - rx.y - uy.y, d.pos.z - rx.z - uy.z};
            const Point3F b{d.pos.x + rx.x - uy.x, d.pos.y + rx.y - uy.y, d.pos.z + rx.z - uy.z};
            const Point3F c{d.pos.x + rx.x + uy.x, d.pos.y + rx.y + uy.y, d.pos.z + rx.z + uy.z};
            const Point3F e{d.pos.x - rx.x + uy.x, d.pos.y - rx.y + uy.y, d.pos.z - rx.z + uy.z};
            const float u0 = (float)(d.cell % 4) * 0.25f, v0 = (float)(d.cell / 4) * 0.25f;
            r.drawTexturedQuad(a, b, c, e, texture, dropColor, u0, v0 + 0.25f, u0 + 0.25f, v0, false);
        }
        return;
    }
    // Without a drop material the engine has nothing to draw.
    if (!texture) return;
    for (auto& d : precipitation.drops) {
        if (!d.active) continue;
        r.drawSprite(d.pos, precipitation.dropSize, dropColor, texture);
    }
}

static std::vector<float> buildWaterBankVertices(const TerrainBlock& terrain,
                                                  const World::WaterState& body,
                                                  float centerX,float centerZ) {
    if(!terrain.loaded||body.sizeX==0.0f||body.sizeY==0.0f)return {};
    float x0,z0,sx,sz;
    waterBodyRenderBounds(body.originX,body.originZ,body.sizeX,body.sizeY,x0,z0,sx,sz);
    constexpr float waterRepeat=2048.0f;
    const float shiftX=waterRepeat*std::round((centerX-(x0+sx*0.5f))/waterRepeat);
    const float shiftZ=waterRepeat*std::round((centerZ-(z0+sz*0.5f))/waterRepeat);
    x0+=shiftX;z0+=shiftZ;
    // Match MapGenius's 80 m shoreline pass plus the 16 m sector half-width.
    constexpr float bankRange=96.0f;
    const float minX=std::max(x0,centerX-bankRange),maxX=std::min(x0+sx,centerX+bankRange);
    const float minZ=std::max(z0,centerZ-bankRange),maxZ=std::min(z0+sz,centerZ+bankRange);
    if(minX>=maxX||minZ>=maxZ)return {};
    const float wave=2.0f*std::fabs(body.waveMagnitude)*0.25f;
    const int preset=body.waterBankPreset==2&&body.liquidType!=2?0:body.waterBankPreset;
    const float below=preset==2?1.6f:preset==1?1.15f:wave;
    const float above=preset==2?0.18f:preset==1?0.94f:0.035f;
    std::vector<Point3F> triangles;
    terrain.appendTrianglesInRect(minX,minZ,maxX,maxZ,triangles);
    std::vector<float> vertices;
    std::vector<Point3F> polygon;
    auto clip=[&](const std::vector<Point3F>& input,float height,bool abovePlane) {
        polygon.clear();
        if(input.empty())return;
        Point3F previous=input.back();
        bool previousInside=abovePlane?previous.y>=height:previous.y<=height;
        for(const auto& current:input) {
            const bool currentInside=abovePlane?current.y>=height:current.y<=height;
            if(previousInside!=currentInside) {
                const float denom=current.y-previous.y;
                const float t=std::fabs(denom)>1e-8f?(height-previous.y)/denom:0.0f;
                polygon.push_back({previous.x+t*(current.x-previous.x),height,
                                   previous.z+t*(current.z-previous.z)});
            }
            if(currentInside)polygon.push_back(current);
            previous=current;previousInside=currentInside;
        }
    };
    const float low=body.level-wave-below,high=body.level+wave+above;
    for(size_t i=0;i+2<triangles.size();i+=3) {
        std::vector<Point3F> source{triangles[i],triangles[i+1],triangles[i+2]};
        clip(source,low,true);
        if(polygon.size()<3)continue;
        std::vector<Point3F> first=polygon;
        clip(first,high,false);
        if(polygon.size()<3)continue;
        for(size_t j=1;j+1<polygon.size();++j)
            for(const auto& p:{polygon[0],polygon[j],polygon[j+1]})
                vertices.insert(vertices.end(),{p.x,p.y,p.z});
    }
    return vertices;
}

static const char* waterBankVert=R"(
#version 330 core
layout(location=0) in vec3 aPosition;
uniform mat4 uProjection;
uniform mat4 uView;
out vec3 vBankPoint;
void main(){vBankPoint=aPosition;gl_Position=uProjection*uView*vec4(aPosition,1.0);}
)";

static const char* waterBankFrag=R"(
#version 330 core
in vec3 vBankPoint;
uniform int uWaterBank;
uniform float uWaterLevel;
uniform float uBankSeconds;
uniform float uWaveMagnitude;
uniform float uOpacity;
uniform vec3 uCamPos;
uniform vec3 uSunDir;
uniform vec3 uSunColor;
uniform vec3 uAmbient;
uniform vec3 uFogColor;
uniform float uFogStart,uFogEnd;
uniform bool uFogEnabled;
uniform sampler2D uShoreDebris,uShoreFoam,uSwampFilm,uSwampNormal;
uniform bool uShoreDebrisEnabled,uShoreFoamEnabled,uSwampFilmEnabled,uSwampNormalEnabled;
out vec4 FragColor;
float bankHash(vec2 cell){
 vec3 h=fract(cell.xyx*vec3(0.1031,0.11369,0.13787));
 h+=dot(h,h.yzx+19.19);return fract((h.x+h.y)*h.z);
}
float bankPatch(vec2 p){
 vec2 cell=floor(p),w=fract(p);w=w*w*(3.0-2.0*w);
 return mix(mix(bankHash(cell),bankHash(cell+vec2(1,0)),w.x),
            mix(bankHash(cell+vec2(0,1)),bankHash(cell+vec2(1)),w.x),w.y);
}
vec3 swampMud(vec2 p,float footprint){
 float hummock=bankPatch(p*1.62);vec2 bent=p+vec2(0.13,-0.18)*hummock;
 float clod=bankPatch(bent*5.1),grit=bankPatch(bent*18.3+vec2(3.5,1.8));
 float sand=mix(bankPatch(p*61.0),0.5,smoothstep(0.005,0.024,footprint));
 float crown=smoothstep(0.34,0.68,0.46*hummock+0.38*clod+0.16*grit);
 float height=0.074*crown+0.028*clod+0.016*grit+0.005*sand;
 return vec3(crown,0.44*clod+0.32*grit+0.24*sand,height);
}
float swampDeposit(vec2 p,float aboveMean,float grade,vec3 mud){
 float inlet=bankPatch(p*0.28+vec2(3.8,6.2));
 float tongue=bankPatch(p*1.05+vec2(1.8,-1.3)*inlet);
 float field=0.53*inlet+0.30*tongue+0.17*mud.x;
 float margin=3.3*(field-0.40)+0.29*(mud.y-0.5),uphill=aboveMean/grade;
 float edge=1.0-smoothstep(margin-0.21,margin+0.12,uphill);
 float gaps=smoothstep(0.31,0.55,field+0.09*clamp(-uphill,0.0,1.0));
 return edge*gaps*(1.0-smoothstep(0.56,0.94,aboveMean))*
        (1.0-smoothstep(0.62,1.15,-aboveMean));
}
void main(){
 float dist=length(vBankPoint-uCamPos);
 if(dist>80.0)discard;
 float above=vBankPoint.y-uWaterLevel;
 vec2 p=vBankPoint.xz;
 float phaseA=(-p.y+1024.0)*0.05+uBankSeconds;
 float phaseB=(p.x+1024.0)*0.05+uBankSeconds;
 vec2 wave=uWaveMagnitude*0.25*vec2(sin(phaseA)+sin(phaseB),cos(phaseA)+cos(phaseB));
 float gap=wave.x-above;
 vec3 dx=dFdx(vBankPoint),dy=dFdy(vBankPoint);
 vec3 n=normalize(cross(dx,dy));if(n.y<0.0)n=-n;
 vec3 color;float alpha;
 if(uWaterBank==1){
   float footprint=max(length(dx.xz),length(dy.xz));
   vec3 mud=swampMud(p,footprint);
   vec3 raised=cross(dx+vec3(0.0,dFdx(mud.z),0.0),dy+vec3(0.0,dFdy(mud.z),0.0));
   n=normalize(raised)*sign(raised.y);
   vec2 gradient=-n.xz/max(abs(n.y),1e-5);
   float grade=clamp(length(gradient),0.12,1.5);
   float deposit=swampDeposit(p,above,grade,mud);
   vec2 uv=p*0.21+vec2(3.8,6.2);
   vec3 film=uSwampFilmEnabled?texture(uSwampFilm,uv).rgb:vec3(0.5,0.39,0.25);
   float grit=smoothstep(0.20,0.78,mud.y);
   vec3 earth=mix(vec3(0.135,0.091,0.055),vec3(0.41,0.315,0.205),0.68*grit+0.32*mud.x);
   float moss=smoothstep(0.43,0.73,0.55*bankPatch(p*0.83+vec2(7.4,2.8))+0.45*mud.y)*
              smoothstep(-0.14,0.18,-above-mud.z);
   vec3 mossColor=mix(vec3(0.115,0.14,0.055),vec3(0.255,0.27,0.115),grit);
   color=mix(earth,mossColor,0.85*moss);
   color*=0.82+0.32*film.g;
   if(uSwampNormalEnabled){vec2 slope=texture(uSwampNormal,uv).rg*2.0-1.0;n=normalize(n+vec3(slope.x,0.0,slope.y)*0.16);}
   alpha=0.96*uOpacity*deposit*(1.0-smoothstep(52.0,80.0,dist));
 }else if(uWaterBank==2){
   float grain=bankPatch(p*5.4),hummock=bankPatch(p*0.91);
   float grade=clamp(length(-n.xz/max(abs(n.y),1e-5)),0.075,1.5);
   float seam=(hummock-0.5)*0.52+(grain-0.5)*0.12;
   float margin=0.33+0.65*bankPatch(p*0.49)+0.20*grain;
   float shoreDistance=gap/grade+seam;
   float damp=(1.0-smoothstep(0.04,margin,shoreDistance))*
              (1.0-smoothstep(0.055,0.18,gap))*(1.0-smoothstep(1.0,1.6,gap));
   color=mix(vec3(0.43,0.34,0.22),vec3(0.24,0.20,0.14),damp)*(0.92+0.12*grain);
   alpha=0.73*uOpacity*damp*(1.0-smoothstep(56.0,80.0,dist));
 }else{
   float grade=clamp(length(-n.xz/max(abs(n.y),1e-5)),0.05,1.9);
   float shoreDistance=gap/grade;
   if(shoreDistance>6.0)discard;
   float eddy=bankPatch(p*0.32),grit=bankPatch(p*2.3);
   float pocket=smoothstep(0.12,0.86,eddy*0.77+grit*0.23);
   const vec2 cs=vec2(0.5403023,0.8414710);
   float earlier=dot(wave,vec2(cs.x,-cs.y));
   float high=max(wave.x,earlier),amplitude=length(wave);
   if(wave.y<0.0&&dot(wave,cs.yx)>=0.0)high=amplitude;
   float retained=min(0.60*(high-wave.x),0.22*grade);
   float washGap=gap+retained;
   if(washGap< -0.035)discard;
   float fringe=min(0.035,grade*(0.105+0.035*grit));
   float stranded=smoothstep(-fringe,0.0,washGap);
   vec2 carry=vec2(-n.x,-n.z)/max(abs(n.y),1e-5)*((wave.x+retained)/
              (dot(vec2(n.x,n.z),vec2(n.x,n.z))/(max(abs(n.y),1e-5)*max(abs(n.y),1e-5))+0.055));
   carry/=1.0+length(carry)/1.35;
   vec2 carried=p-carry*(1.0-smoothstep(0.5,5.0,abs(shoreDistance)));
   float density=(1.0-smoothstep(0.12,1.5+4.2*pocket,max(shoreDistance,0.0)))*
                 (0.46+0.54*pocket)*(1.0-smoothstep(2.1,4.0,gap));
   float strandedWeight=smoothstep(0.0,fringe,-gap);
   float incidence=max(dot(normalize(n),normalize(uSunDir)),0.0);
   vec2 bank=p+(vec2(-n.x,-n.z)/max(abs(n.y),1e-5))*
             (gap/max(0.0025,dot(vec2(n.x,n.z),vec2(n.x,n.z))/(max(abs(n.y),1e-5)*max(abs(n.y),1e-5))));
   float bend=bankPatch(0.74*bank+vec2(2.8,1.6));
   vec2 arcs=sin(vec2(dot(bank,vec2(2.7,2.1)),dot(bank,vec2(-2.3,3.4)))+vec2(5.2,3.7)*bend);
   float sweep=clamp(0.48+dot(arcs,vec2(0.30,0.22))+0.21*(bend-0.5),0.0,1.0);
   float center=mix(-0.58*fringe/grade,0.66,sweep);
   float width=0.13+0.20*pocket+0.085*grit;
   vec2 uv=(carried+vec2(0.12*eddy,0.075*grit))/1.12;
   vec3 cells=uShoreFoamEnabled?texture(uShoreFoam,uv).rgb:vec3(0.5);
   float across=shoreDistance-center+0.12*(cells.b-0.5);
   float outside=1.0-smoothstep(0.0,width,across);
   float rim=smoothstep(-1.45*width,0.0,across);
   float contact=smoothstep(-fringe,0.0,gap);
   float fresh=1.0-smoothstep(0.0,retained+fringe,-gap);
   float deposit=mix(0.40*stranded*fresh,1.0,contact);
   float white=smoothstep(0.36,1.02,cells.r*0.87+cells.g*0.72);
   float film=clamp(0.13*cells.b+0.80*cells.r+0.48*cells.g,0.0,1.0);
   alpha=outside*deposit*(0.075+0.16*film+rim*(0.10+0.52*film));
   float innerDistance=shoreDistance+0.45*retained/grade;
   if(innerDistance<0.36){
     float tuft=bankPatch(bank*3.8+vec2(1.9*bend,0.8*bend));
     float cut=smoothstep(0.32,0.73,0.66*tuft+0.34*grit);
     float lip=mix(-0.9*fringe/grade,0.22,cut)+0.06*(0.5-cells.b);
     float edge=innerDistance-lip;
     alpha*=mix(0.16,1.0,smoothstep(-0.050,0.085,edge));
     float band=1.0-smoothstep(0.025,0.11,abs(edge));
     float close=1.0-smoothstep(0.010,0.035,max(length(dx),length(dy)));
     if(uShoreFoamEnabled){
       vec3 fine=texture(uShoreFoam,carried*2.65+vec2(0.37,0.81)).rgb;
       float clusters=smoothstep(0.24,0.76,0.72*fine.b+0.28*cells.b);
       float bubbles=(0.60*fine.g+0.40*fine.r*fine.r)*clusters*band*close*contact;
       alpha+=(1.0-alpha)*bubbles;
       white=mix(white,min(1.0,0.59+fine.g),bubbles/max(alpha,0.0001));
     }
   }
   vec3 pigment=mix(vec3(0.30,0.24,0.16),vec3(0.96,0.94,0.77),0.49+0.32*white);
   vec4 debris=uShoreDebrisEnabled?texture(uShoreDebris,carried*0.61+vec2(uBankSeconds*0.004,0.0)):
                vec4(0.32,0.26,0.17,0.0);
   color=mix(pigment,debris.rgb,clamp(density*stranded*debris.a,0.0,0.65));
   alpha*=uOpacity*(1.0-smoothstep(48.0,80.0,dist));
 }
 float light=clamp(uAmbient.r*0.65+uAmbient.g*0.25+max(dot(n,normalize(uSunDir)),0.0)*0.22,0.22,1.0);
 color*=mix(vec3(light),uSunColor*light,0.18);
 if(uFogEnabled&&uFogEnd>uFogStart)color=mix(uFogColor,color,1.0-smoothstep(uFogStart,uFogEnd,dist));
 if(alpha<0.005)discard;
 FragColor=vec4(color*alpha,alpha);
}
)";

void World::renderWater(bool modernLighting) {
    if (waterBodies.empty()) return;

    auto* settingsScript = Engine::instance().script().ts();
    const bool modernWaterEnabled = modernLighting &&
        torchPreferenceBool(settingsScript, "$pref::Torch::ModernWater", true);
    const float sunStrength = modernLighting
        ? torchPreferenceFloat(settingsScript, "$pref::Torch::SunStrength", 1.5f, 0.0f, 2.0f) : 1.0f;
    const float skyStrength = modernLighting
        ? torchPreferenceFloat(settingsScript, "$pref::Torch::SkyStrength", 1.5f, 0.0f, 2.0f) : 1.0f;

    auto& r = Engine::instance().renderer();
    // Keep the stock compositor and water waves on the platform clock.
    // Only the added reflection ripples and shoreline swash are replay-timed.
    const auto& game = Engine::instance().game();
    const float seconds = game.gameTime();
    const Point3F cam = r.cameraPos;
    // The eye in fluid space: Torque XY + 1024.
    const Point3F eye{cam.x + 1024.0f, -cam.z + 1024.0f, cam.y};

    auto* waterShdr = ShaderManager::getWaterShader();
    if (!waterShdr) return;
    if(modernWaterEnabled&&!modernWaterDetailMapsAttempted) {
        modernWaterDetailMapsAttempted=true;
        static const char* paths[]={"textures/liquidtiles/ripples.webp",
            "textures/liquidtiles/shore-debris.webp","textures/liquidtiles/shore-foam.webp",
            "textures/liquidtiles/swamp-film.webp","textures/liquidtiles/swamp-normal.webp",
            "textures/liquidtiles/swamp-floating-leaves.webp","textures/liquidtiles/swamp-floating-slopes.webp"};
        auto& fs=Engine::instance().fs();
        for(size_t i=0;i<modernWaterDetailMaps.size();++i)
            Renderer::loadTextureAsset(fs,paths[i],modernWaterDetailMaps[i]);
    }
    if (modernWaterEnabled && !modernWaterBankShaderAttempted) {
        modernWaterBankShaderAttempted = true;
        modernWaterBankShader.load(waterBankVert, waterBankFrag);
    }
    waterShdr->bind();
    waterShdr->setUniform("uProjection", r.projection);
    waterShdr->setUniform("uView", r.view);
    waterShdr->setUniform("uCamPos", cam);
    waterShdr->setUniform("uSeconds", seconds);
    if (modernWaterEnabled)
        waterShdr->setUniform("uModernSeconds", ModernLighting::sceneSeconds(game.isDemoPlaying(),
            game.isLiveClient(), seconds, game.getDemoTime()));
    waterShdr->setUniform("uEye", eye);
    waterShdr->setUniform("uWaterSky", (int32_t)2);
    waterShdr->setUniform("uShoreHeights", (int32_t)3);
    static const char* mapUniforms[]={"uRippleNormal","uShoreDebris","uShoreFoam",
        "uSwampFilm","uSwampNormal","uFloatingLeaves","uFloatingSlopes"};
    // Unit 5 belongs to uShadowMap (sampler2DShadow). Keep the debris
    // sampler2D on a different unit so WebGL does not reject the water draw.
    static constexpr int mapUnits[]={4,11,6,7,8,9,10};
    for(size_t i=0;i<modernWaterDetailMaps.size();++i) {
        const int unit=mapUnits[i];
        modernWaterDetailMaps[i].bind(unit);
        waterShdr->setUniform(mapUniforms[i],unit);
        waterShdr->setUniform((std::string(mapUniforms[i])+"Enabled").c_str(),
                              (int32_t)modernWaterDetailMaps[i].loaded);
    }
    glActiveTexture(GL_TEXTURE0);
    const bool reflectSky = modernWaterEnabled && skyBox.loaded && skyBox.cubemap &&
                            skyBox.useSkyTextures && skyBox.prefSkyOn;
    const Point3F waterSunDir = sunLightDirUsed ? sunLightDir : Point3F{0.5f, 0.8f, 0.6f};
    const Point3F waterSunLight{sunColor.r*sunStrength,sunColor.g*sunStrength,sunColor.b*sunStrength};
    auto flareToLinear = [](float c) { return c <= 0.04045f ? c/12.92f : std::pow((c+0.055f)/1.055f,2.4f); };
    const float flarePower=std::max(0.0f,sunFlareIntensity)*std::max(0.0f,sunFlareColor.a);
    const Point3F waterSolarColor{waterSunLight.x*flareToLinear(sunFlareColor.r)*flarePower,
                                  waterSunLight.y*flareToLinear(sunFlareColor.g)*flarePower,
                                  waterSunLight.z*flareToLinear(sunFlareColor.b)*flarePower};
    const float flareScale=std::max(0.0f,sunFlareScale)/0.7f;
    const Point2F waterSolarRadii{
        0.00465f*std::min(6.0f,flareScale*std::max(0.0f,sunFlareFrontSize)/300.0f),
        0.055f*std::min(4.0f,flareScale*std::max(0.0f,sunFlareBackSize)/450.0f)};
    const std::string skyMode=settingsScript?settingsScript->getGlobal("$pref::Torch::SkyRendering").toString():"";
    const bool allowWaterSolar=reflectSky&&skyBox.skyAllowsSyntheticSun&&modernWaterEnabled&&skyMode!="original"&&skyMode!="exposure";
    if (reflectSky) {
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_CUBE_MAP, skyBox.cubemap);
        waterShdr->setUniform("uReflectionRotation",
            Point2F{std::cos(skyBox.rotation.angle), std::sin(skyBox.rotation.angle)});
    }
    waterShdr->setUniform("uReflectSky", (int32_t)reflectSky);
    waterShdr->setUniform("uWaterSunDir", waterSunDir);
    waterShdr->setUniform("uWaterSolarColor", waterSolarColor);
    waterShdr->setUniform("uWaterSolarAirTransmission", skyBox.solarAirTransmission);
    waterShdr->setUniform("uWaterSkyPaintCurve", skyBox.skyPaintCurve);
    waterShdr->setUniform("uWaterSolarRadii", waterSolarRadii);
    waterShdr->setUniform("uWaterAllowSolar", (int32_t)allowWaterSolar);
    const bool shoreHeights = modernWaterEnabled && terrainBlock.prepareShoreHeights();
    if (shoreHeights) {
        terrainBlock.shoreHeights.bind(3);
        waterShdr->setUniform("uTerrainGrid",
            Point3F{terrainBlock.worldOffset.x, terrainBlock.worldOffset.z, terrainBlock.squareSize});
        waterShdr->setUniform("uHeightDecode",
            Point2F{terrainBlock.shoreHeightLow, terrainBlock.shoreHeightSpan});
        const float span = terrainBlock.size * terrainBlock.squareSize;
        const auto& blocks = terrainBlock.repeatBlocks;
        waterShdr->setUniform("uShoreBounds",
            ColorF{terrainBlock.worldOffset.x + blocks[0] * span,
                   terrainBlock.worldOffset.z + (blocks[2] - 1) * span,
                   terrainBlock.worldOffset.x + (blocks[1] + 1) * span,
                   terrainBlock.worldOffset.z + blocks[3] * span});
    }
    waterShdr->setUniform("uUseShoreHeights", (int32_t)shoreHeights);
    glActiveTexture(GL_TEXTURE0);
    for (int i = 0; i < 3; ++i) {
        ColorF packed{};
        if (i < (int)fogVolumes.size() && fogVolumes[i].visibleDistance > 0.0f) {
            const auto& volume = fogVolumes[i];
            packed = {1.0f / volume.visibleDistance, volume.minHeight,
                      volume.maxHeight, volume.percentage};
        }
        waterShdr->setUniform((std::string("uFogVolume") + std::to_string(i)).c_str(), packed);
    }
    {
        float rowBase = 0.0f, rowStep = 0.0f;
        if (terrain() && terrain()->loaded) {
            float lo, hi;
            terrain()->heightRange(lo, hi);
            rowStep = std::max(0.0f, (hi - lo) / 64.0f);
            rowBase = lo + rowStep * 0.5f;
        }
        waterShdr->setUniform("uFogRowBase", rowBase);
        waterShdr->setUniform("uFogRowStep", rowStep);
    }
    const bool renderFog = fog.enabled && !Engine::instance().game().isMapperMode();
    waterShdr->setUniform("uFogEnabled", (int32_t)(renderFog ? 1 : 0));
    if (renderFog) {
        waterShdr->setUniform("uFogColor", Point3F{fog.color.r, fog.color.g, fog.color.b});
        waterShdr->setUniform("uFogStart", fog.distance);
        waterShdr->setUniform("uFogEnd", visibleDistance);
    }

    GLboolean cullWasOn = glIsEnabled(GL_CULL_FACE);
    GLboolean depthTestWasOn = glIsEnabled(GL_DEPTH_TEST);
    GLboolean blendWasOn = glIsEnabled(GL_BLEND);
    GLboolean depthWriteWasOn = GL_TRUE;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depthWriteWasOn);
    GLint blendSrcRGB, blendDstRGB, blendSrcAlpha, blendDstAlpha;
    GLint polygonMode[2]={GL_FILL,GL_FILL};
    glGetIntegerv(GL_BLEND_SRC_RGB, &blendSrcRGB);
    glGetIntegerv(GL_BLEND_DST_RGB, &blendDstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &blendSrcAlpha);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &blendDstAlpha);
    glGetIntegerv(GL_POLYGON_MODE,polygonMode);
    glEnable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    // The shader composites the four fluid passes: out = color + dst * keep.
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glDepthMask(GL_FALSE); // fluidRender.cc

    for (auto& body : waterBodies) {
        // WaterBlock also represents non-liquid volumes (for example fog or
        // damage regions).  They affect neither the native water surface nor
        // its rendered material.
        if (!waterBodyCanAffectSurface(body.active, body.liquidType)) continue;
        if (body.surfaceFrames.empty()) continue;
        glPolygonMode(GL_FRONT_AND_BACK,body.wireframe?GL_LINE:GL_FILL);
        const FluidInfo info = fluidSetInfo(body.fluidX0, body.fluidY0, body.sizeX, body.sizeY);
        if (!body.fluidBuilt) {
            // The accepted blocks' 5x5 vertices, in fluid space (one rep).
            const float* heights = terrainBlock.loaded && terrainBlock.heights.size() >= 256 * 256
                ? terrainBlock.heights.data() : nullptr;
            const auto accept = fluidAcceptMask(info, body.level, body.waveMagnitude,
                                                body.removeWetEdges, heights);
            std::vector<float> vertices;
            const float step = info.step4 / 4.0f;
            for (int by = 0; by < info.blocksY; ++by)
                for (int bx = 0; bx < info.blocksX; ++bx) {
                    if (!accept[(size_t)by * info.blocksX + bx]) continue;
                    const float x0 = info.squareX0 * 8.0f + bx * info.step4;
                    const float y0 = info.squareY0 * 8.0f + by * info.step4;
                    for (int y = 0; y < 4; ++y)
                        for (int x = 0; x < 4; ++x) {
                            const float ax = x0 + x * step, ay = y0 + y * step;
                            const float quad[6][2] = {{ax, ay}, {ax + step, ay}, {ax + step, ay + step},
                                                      {ax, ay}, {ax + step, ay + step}, {ax, ay + step}};
                            for (const auto& v : quad) { vertices.push_back(v[0]); vertices.push_back(v[1]); }
                        }
                }
            body.fluidVertexCount = (int)(vertices.size() / 2);
            if (body.fluidVertexCount > 0) {
                glGenVertexArrays(1, &body.fluidVao);
                glGenBuffers(1, &body.fluidVbo);
                glBindVertexArray(body.fluidVao);
                glBindBuffer(GL_ARRAY_BUFFER, body.fluidVbo);
                glBufferData(GL_ARRAY_BUFFER, vertices.size() * sizeof(float), vertices.data(), GL_STATIC_DRAW);
                glEnableVertexAttribArray(0);
                glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), nullptr);
                glBindVertexArray(0);
            }
            body.fluidBuilt = true;
            body.fluidHighRes = info.highRes;
            body.fluidStep4 = info.step4;
        }
        if (body.fluidVertexCount <= 0) continue;

        int waterBank = body.waterBankPreset;
        if (waterBank == 2 && body.liquidType != 2) waterBank = 0;
        if (modernWaterEnabled && terrainBlock.loaded && waterBank > 0 &&
            modernWaterBankShader.loaded) {
            const int bankSectorX=(int)std::floor(cam.x/32.0f);
            const int bankSectorZ=(int)std::floor(cam.z/32.0f);
            if (body.bankBuiltLevel != body.level ||
                body.bankBuiltWaveMagnitude != body.waveMagnitude || body.bankBuiltPreset != waterBank ||
                body.bankBuiltSectorX != bankSectorX || body.bankBuiltSectorZ != bankSectorZ) {
                if (body.bankVbo) glDeleteBuffers(1, &body.bankVbo);
                if (body.bankVao) glDeleteVertexArrays(1, &body.bankVao);
                body.bankVao = body.bankVbo = 0;
                const float bankCenterX=(bankSectorX+0.5f)*32.0f;
                const float bankCenterZ=(bankSectorZ+0.5f)*32.0f;
                auto vertices = buildWaterBankVertices(terrainBlock, body,bankCenterX,bankCenterZ);
                body.bankVertexCount = (int)(vertices.size() / 3);
                if (body.bankVertexCount > 0) {
                    glGenVertexArrays(1, &body.bankVao);
                    glGenBuffers(1, &body.bankVbo);
                    glBindVertexArray(body.bankVao);
                    glBindBuffer(GL_ARRAY_BUFFER, body.bankVbo);
                    glBufferData(GL_ARRAY_BUFFER, vertices.size() * sizeof(float), vertices.data(), GL_STATIC_DRAW);
                    glEnableVertexAttribArray(0);
                    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), nullptr);
                    glBindVertexArray(0);
                }
                body.bankBuiltLevel = body.level;
                body.bankBuiltWaveMagnitude = body.waveMagnitude;
                body.bankBuiltPreset = waterBank;
                body.bankBuiltSectorX = bankSectorX;
                body.bankBuiltSectorZ = bankSectorZ;
            }
            if (body.bankVertexCount > 0) {
                auto& bank = modernWaterBankShader;
                bank.bind();
                bank.setUniform("uProjection", r.projection);
                bank.setUniform("uView", r.view);
                bank.setUniform("uWaterBank", (int32_t)waterBank);
                bank.setUniform("uWaterLevel", body.level);
                bank.setUniform("uWaveMagnitude", body.waveMagnitude);
                bank.setUniform("uOpacity", std::clamp(body.opacity,0.0f,1.0f));
                bank.setUniform("uBankSeconds", ModernLighting::sceneSeconds(game.isDemoPlaying(),
                    game.isLiveClient(), seconds, game.getDemoTime()));
                bank.setUniform("uCamPos", cam);
                bank.setUniform("uSunDir", sunLightDir);
                bank.setUniform("uSunColor", Point3F{sunColor.r * sunStrength, sunColor.g * sunStrength, sunColor.b * sunStrength});
                bank.setUniform("uAmbient", Point3F{sunAmbient.r * skyStrength, sunAmbient.g * skyStrength, sunAmbient.b * skyStrength});
                bank.setUniform("uFogEnabled", (int32_t)(renderFog ? 1 : 0));
                bank.setUniform("uFogColor", Point3F{fog.color.r, fog.color.g, fog.color.b});
                bank.setUniform("uFogStart", fog.distance);
                bank.setUniform("uFogEnd", visibleDistance);
                const char* bankMaps[]={"uShoreDebris","uShoreFoam","uSwampFilm","uSwampNormal"};
                const size_t bankIndices[]={1,2,3,4};
                for (size_t i=0;i<4;++i) {
                    const int unit=bankIndices[i]==1?11:4+(int)bankIndices[i];
                    modernWaterDetailMaps[bankIndices[i]].bind(unit);
                    bank.setUniform(bankMaps[i], unit);
                    bank.setUniform((std::string(bankMaps[i])+"Enabled").c_str(),
                                    (int32_t)modernWaterDetailMaps[bankIndices[i]].loaded);
                }
                glBindVertexArray(body.bankVao);
                glDrawArrays(GL_TRIANGLES, 0, body.bankVertexCount);
                glBindVertexArray(0);
                waterShdr->bind();
                glActiveTexture(GL_TEXTURE0);
            }
        }

        // fluid::SetInfo clamps opacity and environment intensity to [0, 1].
        const float opacity = std::clamp(body.opacity, 0.0f, 1.0f);
        const float waveFactor = body.waveMagnitude * 0.25f;
        const float surfaceAtEye = body.level +
            (std::sin(eye.x * 0.05f + seconds) + std::sin(eye.y * 0.05f + seconds)) * waveFactor;
        // Lava, quicksand, wireframe inspection, and underwater views retain
        // the original compositor. These additions never affect fluid state.
        const bool modernWater = modernWaterEnabled && body.liquidType >= 0 && body.liquidType <= 3
                                 && !body.wireframe && eye.z > surfaceAtEye && opacity > 0.0f;
        waterShdr->setUniform("uModernWater", (int32_t)modernWater);
        waterShdr->setUniform("uWaterBank", waterBank);
        if (modernWater)
            waterShdr->setUniform("uShoreWidth", body.shoreDepth > 0.0f
                ? std::clamp(body.shoreDepth, 0.75f, 8.0f) : 2.5f);
        waterShdr->setUniform("uSurfaceZ", body.level);
        waterShdr->setUniform("uWaveFactor", waveFactor);
        waterShdr->setUniform("uOpacity", opacity);
        waterShdr->setUniform("uSurfaceAtEye", surfaceAtEye);
        waterShdr->setUniform("uStep1", body.fluidStep4 / 4.0f);
        waterShdr->setUniform("uStep2", body.fluidStep4 / 2.0f);
        const size_t frame = textureFrameIndex(body.surfaceFrameDurations, body.surfaceFrames.size(), seconds);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, body.surfaceFrames[frame]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        waterShdr->setUniform("uBaseTexture", (int32_t)0);
        waterShdr->setUniform("uUseEnvMap", (int32_t)(body.envFrames.empty() ? 0 : 1));
        if (!body.envFrames.empty()) {
            const size_t envFrame = textureFrameIndex(body.envFrameDurations, body.envFrames.size(), seconds);
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, body.envFrames[envFrame]);
            waterShdr->setUniform("uEnvMap", (int32_t)1);
            waterShdr->setUniform("uEnvIntensity", std::clamp(body.envIntensity, 0.0f, 1.0f));
            glActiveTexture(GL_TEXTURE0);
        }
        // fluid::RunQuadTree: the nine reps around the eye's rep.
        const int repI = fluidRepIndex(eye.x), repJ = fluidRepIndex(eye.y);
        glBindVertexArray(body.fluidVao);
        for (int j = repJ - 1; j <= repJ + 1; ++j)
            for (int i = repI - 1; i <= repI + 1; ++i) {
                waterShdr->setUniform("uRepOffset", Point2F{i * 2048.0f, j * 2048.0f});
                glDrawArrays(GL_TRIANGLES, 0, body.fluidVertexCount);
            }
        glBindVertexArray(0);
    }

    if (cullWasOn) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    if (depthTestWasOn) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (blendWasOn) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    glDepthMask(depthWriteWasOn);
    glBlendFuncSeparate((GLenum)blendSrcRGB, (GLenum)blendDstRGB,
                        (GLenum)blendSrcAlpha, (GLenum)blendDstAlpha);
    glPolygonMode(GL_FRONT,(GLenum)polygonMode[0]);
    glPolygonMode(GL_BACK,(GLenum)polygonMode[1]);
}

bool World::toggleWaterWireframe(const std::string& name) {
    for (auto& body:waterBodies) {
        if (strcasecmp(body.name.c_str(),name.c_str())!=0) continue;
        body.wireframe=!body.wireframe;
        if (!water.name.empty()&&strcasecmp(water.name.c_str(),body.name.c_str())==0) water.wireframe=body.wireframe;
        return true;
    }
    return false;
}

Game::Game() : pl(new Player), w(new World) {
    mMenu = new Menu;
    hud = new HUD;
}
Game::~Game() {
    clearVoicePlaybacks();
    clearProjectileAudio();
    if (pl) { pl->modelShape.destroy(); pl->weaponShape.destroy(); }
    testShape.destroy();
    shapeViewerShape.destroy();
    for (auto& [key, shape] : demoShapeCache) shape.destroy();
    delete pl; delete w; delete hud;
}

void Game::clearProjectileAudio() {
    auto& audio = Engine::instance().audio();
    for (auto& [index, source] : projectileSoundSources) audio.releaseSource(source);
    projectileSoundSources.clear();
}

void Game::clearVoicePlaybacks() {
    auto& audio = Engine::instance().audio();
    for (auto& [key, playback] : voicePlaybacks)
        if (playback && playback->source) audio.releasePcmStream(playback->source);
    voicePlaybacks.clear();
}

static void applyReplayHudControls(GuiRenderer& gui, const DemoParser& parser) {
    auto applySlots = [](GuiControl* control, const auto& state, int active,
                         const auto& bitmaps, const std::string& background,
                         const std::string& highlight, const std::string& infinite,
                         const std::vector<int>* order,
                         const std::map<int, std::string>* names) {
        if (!control) return;
        if (control->hudSlots.size() < 32) control->hudSlots.resize(32);
        for (auto& slot : control->hudSlots) {
            slot.visible = false;
            slot.active = false;
            slot.bitmap.clear();
        }
        control->activeHudSlot = -1;
        size_t displaySlot = 0;
        auto setSlot = [&](int index, int amount) {
            if (displaySlot >= control->hudSlots.size()) return;
            auto& hudSlot = control->hudSlots[displaySlot];
            hudSlot.amount = amount;
            auto bitmap = bitmaps.find(index);
            if (bitmap != bitmaps.end()) hudSlot.bitmap = bitmap->second;
            if (names) {
                auto name = names->find(index);
                hudSlot.name = name != names->end() ? name->second : std::string();
            }
            hudSlot.visible = true;
            hudSlot.active = index == active;
            if (hudSlot.active) control->activeHudSlot = (int)displaySlot;
            ++displaySlot;
        };
        std::unordered_set<int> assigned;
        if (order) {
            for (int index : *order) {
                auto slot = state.find(index);
                if (slot == state.end() || !assigned.insert(index).second) continue;
                setSlot(index, slot->second);
            }
        }
        for (const auto& [index, amount] : state) {
            if (!assigned.insert(index).second) continue;
            setSlot(index, amount);
        }
        control->fields["backgroundBitmap"] = background;
        control->fields["highlightBitmap"] = highlight;
        control->fields["infiniteAmmoBitmap"] = infinite;
    };
    const auto& weaponHud = parser.getWeaponsHud();
    applySlots(gui.findControl("weaponsHud"), weaponHud.slots,
                weaponHud.activeIndex, weaponHud.bitmaps,
                weaponHud.backgroundBitmap, weaponHud.highlightBitmap,
                weaponHud.infiniteAmmoBitmap, &weaponHud.slotOrder,
                &weaponHud.itemNames);
    const auto& inventoryHud = parser.getInventoryHud();
    applySlots(gui.findControl("inventoryHud"), inventoryHud.slots, inventoryHud.activeIndex,
                inventoryHud.bitmaps, inventoryHud.backgroundBitmap, inventoryHud.highlightBitmap,
                inventoryHud.infiniteAmountBitmap, &inventoryHud.slotOrder, nullptr);
    const auto& pack = parser.getBackpackHud();
    if (auto* frame = gui.findControl("backpackFrame")) {
        frame->visible = pack.active;
        if (auto* object = frame->scriptObject()) object->fields["pack"] = VMValue(pack.active);
    }
    if (auto* text = gui.findControl("backpackText")) {
        text->text = pack.text;
        text->visible = pack.active && atoi(pack.text.c_str()) != 0;
    }
    if (auto* icon = gui.findControl("backpackIcon")) {
        icon->visible = pack.active;
        icon->bitmap = pack.active ? pack.bitmap : "";
        if (auto* object = icon->scriptObject()) object->fields["bitmap"] = VMValue(icon->bitmap);
    }
    if (auto* dashboard = gui.findControl("dashboardHud"))
        dashboard->visible = parser.getVehicleHud().dashboardVisible;
    if (auto* vehicleWeapon = gui.findControl("vWeaponsBox")) {
        vehicleWeapon->visible = parser.getVehicleHud().dashboardVisible;
        vehicleWeapon->activeHudSlot = parser.getVehicleHud().activeWeapon;
    }
    if (auto* ammo = gui.findControl("ammoHud"))
        ammo->text = parser.getAmmoHud().count < 0
            ? std::string() : std::to_string(parser.getAmmoHud().count);
}

bool Game::init() {
    Console::instance().printf(LogLevel::Info, "Game initialized");

    // Register game console commands
    auto& con = Console::instance();
    con.addCommand("startLocal", [this](int32_t argc, const char* const* argv) {
        startLocalGame();
    });
    con.addCommand("selectWeaponSlot", [this](int32_t argc, const char* const* argv) {
        if (argc > 1) player().selectWeapon(atoi(argv[1]));
    }, "selectWeaponSlot <index> - script-owned weapon selection bridge");
    con.addCommand("cycleWeapon", [this](int32_t argc, const char* const* argv) {
        if (argc > 1 && strcmp(argv[1], "prev") == 0) player().weaponCycle(-1);
        else player().weaponCycle(1);
    }, "cycleWeapon <next|prev> - script-owned weapon cycling bridge");
    con.addCommand("setFov", [this](int32_t argc, const char* const* argv) {
        if (argc > 1) {
            const float fov = (float)atof(argv[1]);
            Engine::instance().renderer().config().fov = fov > 1.0f && fov < 180.0f ? fov : 90.0f;
        }
    }, "setFov <degrees> - script-owned camera FOV bridge");

    con.addCommand("watchServer", [this](int32_t argc, const char* const* argv) {
        std::string host;
        uint16_t port = 0;
        if (argc < 2 || !parseConsoleHostPort(argv[1], host, port)) {
            Console::instance().printf(LogLevel::Warn, "Usage: watchServer <host:port>");
            return;
        }
        connectToServer(host.c_str(), port);
    }, "watchServer <host:port> - connect as an anonymous observer");

    con.addCommand("loadMission", [this](int32_t argc, const char* const* argv) {
        if (argc < 2) {
            Console::instance().printf(LogLevel::Warn, "Usage: loadMission <name>");
            return;
        }
        const std::string mission = missionLoadPath(argv[1]);
        if (mission.empty()) {
            Console::instance().printf(LogLevel::Warn, "Invalid mission: %s", argv[1]);
            return;
        }
        startLocalGame(mission.c_str());
    }, "loadMission <name> - Load and start a mission");

    con.addCommand("startMission", [this](int32_t, const char* const*) {
        if (gameState == Loading || gameState == Playing) return;
        startLocalGame();
    }, "startMission - Start the selected mission");

    con.addCommand("playdemo", [this](int32_t argc, const char* const* argv) {
        if (argc < 2) { Console::instance().printf(LogLevel::Warn, "Usage: playdemo <path>"); return; }
        playDemo(argv[1]);
    }, "playdemo <path> - Load and play a Tribes 2 demo file");
    con.addCommand("pauseDemo", [this](int32_t, const char* const*) { pauseDemo(); },
        "pauseDemo - Pause demo playback");
    con.addCommand("resumeDemo", [this](int32_t, const char* const*) { resumeDemo(); },
        "resumeDemo - Resume demo playback");
    con.addCommand("mapperCamera", [this](int32_t argc, const char* const* argv) {
        if (argc < 2) return;
        selectMapperObserverCamera(atoi(argv[1]));
    }, "mapperCamera <n> - select authored observer camera n (mapper mode)");
    con.addCommand("setFreeCamera", [this](int32_t argc, const char* const* argv) {
        if (!LiveMovePolicy::shouldAllowCameraCommand(demoLive, mapperMode, isConnected())) {
            Console::instance().printf(LogLevel::Warn,
                "setFreeCamera: not available while connected to a game");
            return;
        }
        if (argc < 7) {
            Console::instance().printf(LogLevel::Warn,
                "Usage: setFreeCamera px py pz tx ty tz (Torch world, Y up; Torque space during demos)");
            return;
        }
        const Point3F pos{(float)atof(argv[1]), (float)atof(argv[2]), (float)atof(argv[3])};
        const Point3F target{(float)atof(argv[4]), (float)atof(argv[5]), (float)atof(argv[6])};
        setFreeCamActive(true);
        setFreeCamPos(pos);
        setFreeCamTarget(target);
    }, "setFreeCamera px py pz tx ty tz - place the free camera (Torch world, Y up; Torque space during demos)");
    con.addCommand("demoObserve", [this](int32_t argc, const char* const* argv) {
        demoObserveGhost = argc > 1 ? atoi(argv[1]) : -1;
        if (argc > 2) demoObserveDistance = (float)atof(argv[2]);
        if (argc > 3) demoObserveHeight = (float)atof(argv[3]);
        if (demoObserveGhost >= 0) { freeCamActive = false; demoOrbitCam = false; demoFirstPersonCam = false; }
    }, "demoObserve ghost [distance] [height] - chase camera behind a demo ghost (-1 turns it off)");
    con.addCommand("toggleTargetFinder", [this](int32_t, const char* const*) {
        toggleTargetFinder();
    }, "toggleTargetFinder - Show or hide the observer and recording target list");
    con.addCommand("demoSpectate", [this](int32_t argc, const char* const* argv) {
        if (argc > 1) selectSpectateTarget(atoi(argv[1]));
    }, "demoSpectate ghost - first-person view from a demo ghost");
    con.addCommand("toggleDemoOrbit", [this](int32_t, const char* const*) {
        if (demoLive || !T2Demo::canToggleOrbitCamera(demoPlaying)) return;
        demoFirstPersonCam = false;
        demoOrbitCam = !demoOrbitCam;
        freeCamActive = false;
    }, "toggleDemoOrbit - Toggle the demo orbit camera (F2)");
    con.addCommand("stepDemo", [this](int32_t argc, const char* const* argv) {
        const int blocks = argc > 1 ? std::max(1, atoi(argv[1])) : 1;
        requestDemoStep(blocks);
    }, "stepDemo [blocks] - Process demo blocks while paused");
    con.addCommand("setDemoSpeed", [this](int32_t argc, const char* const* argv) {
        if (argc < 2) {
            Console::instance().printf(LogLevel::Warn, "Usage: setDemoSpeed <0.1..8>");
            return;
        }
        setDemoPlaybackSpeed((float)atof(argv[1]));
    }, "setDemoSpeed <rate> - Set demo playback speed");
    con.addCommand("resetDemoEvents", [this](int32_t, const char* const*) { resetDemoEvents(); },
        "resetDemoEvents - Clear the demo event log");
    con.addCommand("resetDemoHud", [this](int32_t, const char* const*) { resetDemoHud(); },
        "resetDemoHud - Clear demo HUD state");
    con.addCommand("resetDemoCamera", [this](int32_t, const char* const*) { resetDemoCamera(); },
        "resetDemoCamera - Return demo camera control to the recording");
    con.addCommand("resetDemoEffects", [this](int32_t, const char* const*) { resetDemoEffects(); },
        "resetDemoEffects - Clear demo audio, trails, flashes, and effects");
    con.addCommand("resetDemo", [this](int32_t, const char* const*) { resetDemoPresentation(); },
        "resetDemo - Reset demo events, HUD, camera, and effects");
    con.addCommand("seekDemoBlock", [this](int32_t argc, const char* const* argv) {
        if (!demoParser || demoLive || argc < 2) return;
        const int target = std::clamp(atoi(argv[1]), 0, demoParser->getBlockCount());
        // Clear presentation state before restoring parser state. Resetting
        // after restore would erase the HUD/timeline state captured in the
        // selected snapshot.
        resetDemoPresentation();
        if (demoParser) demoParser->consumeExplosions();
        auto snapshot = demoSnapshots.upper_bound(target);
        if (snapshot != demoSnapshots.begin()) {
            --snapshot;
            if (!demoParser->restoreSnapshot(snapshot->second)) {
                Console::instance().printf(LogLevel::Warn, "seekDemoBlock: snapshot restore failed");
                return;
            }
            auto view = demoViewSnapshots.find(snapshot->first);
            if (view != demoViewSnapshots.end()) restoreDemoView(view->second);
        } else {
            demoParser->reset();
        }
        // Replay to the target the way playback reads blocks, so the
        // recorder's control object, view and camera are those of the
        // target block rather than of the snapshot.
        if (target < demoParser->getBlockCursor()) {
            demoParser->reset();
            resetDemoCamera();
        }
        demoTime = demoParser->playbackCursorTime(demoParser->getBlockCursor());
        if (!T2Demo::MissionReplacementState::sameMission(
                demoParser->currentMission(), demoMissionState.loadedMission))
            tryLoadDemoMission(demoParser->currentMission(), false);
        while (demoParser->getBlockCursor() < target) {
            std::unique_ptr<DemoBlock> block(demoParser->nextBlock());
            if (!block) {
                Console::instance().printf(LogLevel::Warn,
                    "seekDemoBlock: unable to seek to block %d", target);
                return;
            }
            const int cursor = demoParser->getBlockCursor();
            demoTime = demoParser->playbackCursorTime(cursor);
            const std::string previousMission = demoParser->currentMission();
            demoParser->setCurrentBlock(block->index);
            applyDemoMotionBlock(*block, cursor, true);
            if (block->type == T2Demo::BlockTypeSendPacket) {
                demoParser->onSendPacketTrigger();
            } else if (block->type == T2Demo::BlockTypePacket) {
                const auto packet = demoParser->parsePacket(block->data.data(), block->data.size(), block->index);
                for (const auto& event : packet.events)
                    if (event.hasGravity) setGravity(event.gravity);
                applyDemoPacketView(packet);
                demoParser->consumeBlowUps();
                demoParser->consumeExplosions();
            }
            if (demoParser->currentMission() != previousMission)
                tryLoadDemoMission(demoParser->currentMission());
        }
        demoParser->consumeExplosions();
        // resetDemoPresentation cleared the effects: re-add the scene's.
        applyDemoSceneEffects();
        demoBlocksDone = target;
        demoTime = demoParser->playbackCursorTime(target);
        // A seek may cross a mission change in either direction.
        if (!T2Demo::MissionReplacementState::sameMission(
                demoParser->currentMission(), demoMissionState.loadedMission))
            tryLoadDemoMission(demoParser->currentMission(), false);
        // A paused seek never enters the regular playback HUD pass.
        applyReplayHudControls(Engine::instance().guiRenderer(), *demoParser);
        demoInterpolationDt = 0.0f;
        demoMoveBlend = 1.0f;
        demoPathCount = 0;
        Console::instance().printf(LogLevel::Info,
            "Demo seeked to block %d", target);
    }, "seekDemoBlock <index> - seek parser state to a demo block");
    con.addCommand("seekDemoTime", [this](int32_t argc, const char* const* argv) {
        if (!demoParser || demoLive || argc < 2) return;
        // The block that completes the target 32 ms move tick.
        const int block = demoParser->playbackCursorAt((float)std::max(0.0, atof(argv[1])));
        Console::instance().execute(("seekDemoBlock(" + std::to_string(block) + ")").c_str());
    }, "seekDemoTime <seconds> - seek to a demo time");

    con.addCommand("listdemos", [this](int32_t argc, const char* const* argv) {
        auto& fs = Engine::instance().fs();
        std::vector<std::string> files;
        // Tribes 2 stores recorded demos as .rec files.  Looking for the
        // obsolete .demo suffix made the native recordings directory appear
        // empty even though playdemo could open those files.
        fs.listFiles("*.rec", files);
        if (files.empty()) {
            Console::instance().printf(LogLevel::Info, "No demo files found (*.rec)");
        } else {
            Console::instance().printf(LogLevel::Info, "Demo files (%zu):", files.size());
            for (auto& f : files)
                Console::instance().printf(LogLevel::Info, "  %s", f.c_str());
        }
    }, "listdemos - List available demo files");

    con.addCommand("testshape", [this](int32_t argc, const char* const* argv) {
        if (argc < 2) { Console::instance().printf(LogLevel::Warn, "Usage: testshape <dts_path>"); return; }
        auto& fs = Engine::instance().fs();
        auto data = fs.read(argv[1]);
        if (data.empty()) {
            Console::instance().printf(LogLevel::Warn, "testshape: file not found: %s", argv[1]);
            return;
        }
        testShape.destroy();
        testShape = DTSShape{};
        testShape.name = argv[1];
        if (!testShape.load(data.data(), data.size())) {
            Console::instance().printf(LogLevel::Warn, "testshape: failed to load shape");
            testShape.destroy();
            testShape = DTSShape{};
            return;
        }
        testShapeLoaded = true;
        Console::instance().printf(LogLevel::Info, "testshape: loaded '%s' (%zu meshes, %zu nodes, %zu anims)",
            argv[1], testShape.meshes.size(), testShape.nodes.size(), testShape.animations.size());
        if (!testShape.animations.empty()) {
            Console::instance().printf(LogLevel::Info, "  animations:");
            for (auto& a : testShape.animations)
                Console::instance().printf(LogLevel::Info, "    %s (%.1fs)", a.name.c_str(), a.duration);
        }
    }, "testshape <path> - Load and display a native DTS shape");

    // ── Shape Viewer ─────────────────────────────────────────────────────
    con.addCommand("shapeviewer", [this](int32_t, const char* const*) {
        enterShapeViewer();
    }, "shapeviewer - Browse all .dts shapes from the data paths");

    con.addCommand("sv_next", [this](int32_t, const char* const*) {
        if (!shapeViewerActive) { Console::instance().printf(LogLevel::Warn, "shapeviewer not active"); return; }
        shapeViewerNext();
    }, "sv_next - Next shape in shape viewer");

    con.addCommand("sv_prev", [this](int32_t, const char* const*) {
        if (!shapeViewerActive) { Console::instance().printf(LogLevel::Warn, "shapeviewer not active"); return; }
        shapeViewerPrev();
    }, "sv_prev - Previous shape in shape viewer");

    return true;
}

static void resetGameplayGui(GuiRenderer& gui) {
    for (const char* name : {"weaponsHud", "inventoryHud"}) {
        if (auto* control = gui.findControl(name)) {
            for (auto& slot : control->hudSlots) {
                slot.visible = false;
                slot.active = false;
                slot.bitmap.clear();
                slot.amount = 0;
            }
            control->activeHudSlot = -1;
        }
    }
    if (auto* control = gui.findControl("backpackFrame")) control->visible = false;
    if (auto* control = gui.findControl("backpackText")) {
        control->text.clear();
        control->visible = false;
    }
    if (auto* control = gui.findControl("backpackIcon")) {
        control->bitmap.clear();
        control->visible = false;
    }
    if (auto* control = gui.findControl("dashboardHud")) control->visible = false;
    if (auto* control = gui.findControl("vWeaponsBox")) {
        control->visible = false;
        control->activeHudSlot = -1;
    }
    if (auto* control = gui.findControl("ammoHud")) control->text.clear();
    if (auto* taskList = Engine::instance().script().findObject("TaskList")) {
        taskList->fields["currentTaskClient"] = VMValue("");
        taskList->fields["currentAIObjective"] = VMValue("");
        taskList->fields["currentTaskIsTeam"] = VMValue("0");
        taskList->fields["currentTaskDescription"] = VMValue("");
    }
}

void Game::shutdown() {
    if (activeConn) {
        activeConn->disconnect();
        Engine::instance().network().destroyConnection(activeConn);
        activeConn = nullptr;
    }
    if (w) w->cleanupMission();
    if (pl) { pl->modelShape.destroy(); pl->weaponShape.destroy(); }
    testShape.destroy();
    shapeViewerShape.destroy();
    for (auto& [key, shape] : demoShapeCache) shape.destroy();
    demoShapeCache.clear();
    s_demoSkinApplied.clear();
    delete mMenu;
    mMenu = nullptr;
    clearMissionAudio();
}

void Game::clearMissionAudio() {
    // Mission teardown: shapes are reloaded, so cached hulls go too.
    staticShapeHulls.clear();
    auto& audio = Engine::instance().audio();
    for (auto& [key, source] : shapeBaseSoundSources)
        if (source) audio.releaseSource(source);
    shapeBaseSoundSources.clear();
    for (auto& [ghost, source] : demoJetSoundSources) audio.releaseSource(source);
    demoJetSoundSources.clear();
    finishLivePlayerJets(true);
    finishLiveVehicleJets(true);
    for (auto& [key, source] : s_imageStateSounds) audio.releaseSource(source);
    s_imageStateSounds.clear();
    s_imageStateIndex.clear();
    s_ghostSnapshots.clear();
    demoBoxCenters.clear();
    demoMountFrames.clear();
    demoEyePositions.clear();
    demoShapeFrames.clear();
    demoCamPositions.clear();
    for (auto& [ghost, source] : demoVehicleWakeSoundSources) audio.releaseSource(source);
    demoVehicleWakeSoundSources.clear();
    audio.setUnderwater(false);
    audio.clearEnvironmentState();
    for (auto* source : emitterSources) audio.releaseSource(source);
    emitterSources.clear();
}

// Ghost-sourced sound diagnostics: the first lines of a session say which ghost a sound comes from, whether
// its profile exists and is positional, and how far it is from the listener. Capped so it cannot flood the log.
static bool ghostSoundTraceBudget(bool footstep = false) {
    // Part of the network trace (netTrace = 1 in torch.cfg / TORCH_NET_TRACE).
    static const bool traceOn = getenv("TORCH_NET_TRACE") != nullptr;
    if (!traceOn) return false;
    static int remaining = 300, footstepRemaining = 200; // footsteps are frequent: keep them from hiding the rest
    int& budget = footstep ? footstepRemaining : remaining;
    return budget > 0 && budget-- > 0;
}
static void traceGhostSound(const char* what, int ghost, int observed, int control, uint32_t profileId,
                            const std::map<uint32_t, ParsedDataBlock>& blocks, const Point3F& pos,
                            const Point3F& listener) {
    if (!ghostSoundTraceBudget(std::strcmp(what, "footstep") == 0)) return;
    auto it = blocks.find(profileId);
    const bool found = it != blocks.end();
    const float dx = pos.x - listener.x, dy = pos.y - listener.y, dz = pos.z - listener.z;
    Console::instance().printf(LogLevel::Info,
        "AUDIO %s ghost=%d observed=%d control=%d profile=%u file=%s 3d=%d dist=%.1f pos=(%.1f %.1f %.1f)",
        what, ghost, observed, control, profileId, found ? it->second.decoded.audioFilename.c_str() : "<missing>",
        found ? (int)it->second.decoded.audioIs3D : -1, std::sqrt(dx * dx + dy * dy + dz * dz),
        pos.x, pos.y, pos.z);
}
// A ghost's sound position (render space, y up): its prediction when it has
// one (the control player's ghost is not sent positions), else its position.
static bool demoPlayerJetting(const GhostEntry& g, int index, int controlIndex) {
    // Own ghost updates take the control shortcut, which never supplies the
    // MoveMask jet flag. The recorder's actual moves drive its jet state.
    if (index == controlIndex && g.prediction.initialized)
        return !g.prediction.mounted && g.prediction.jetting;
    return g.jetting;
}

static Point3F ghostSoundPosition(const GhostEntry& g) {
    const Point3F p = g.prediction.initialized ? g.prediction.position
                                               : Point3F{g.position.x, g.position.y, g.position.z};
    return Math::torquePointToYUp(p);
}
static void traceGhostSoundNote(const char* fmt, int a, int b, int c) {
    if (!ghostSoundTraceBudget()) return;
    char line[200];
    snprintf(line, sizeof(line), fmt, a, b, c);
    Console::instance().printf(LogLevel::Info, "AUDIO %s", line);
}

static SoundSource* playNativeAudioProfile(AudioSystem& audio,
    const std::map<uint32_t, ParsedDataBlock>& blocks, uint32_t profileId,
    const Point3F& position, bool forceLoop = false, bool persistent = false) {
    if (!profileId || !audio.config().enabled || audio.config().sfxVolume <= 0.0f)
        return nullptr;
    auto it = blocks.find(profileId);
    if (it == blocks.end() || it->second.decoded.audioFilename.empty()) return nullptr;
    const auto& profile = it->second.decoded;
    std::string path = profile.audioFilename;
    if (path.rfind("audio/", 0) != 0) path = "audio/" + path;
    auto* buffer = audio.loadSound(path.c_str());
    auto* source = buffer ? audio.createSource(persistent) : nullptr;
    if (!source) return nullptr;
    source->setVolume(profile.audioVolume * audio.config().masterVolume * audio.config().sfxVolume);
    if (profile.audioIs3D) {
        source->setPosition(position);
        source->setDistance(profile.audioMinDistance, profile.audioMaxDistance);
    }
    source->setLooping(forceLoop || profile.audioLooping);
    if (!forceLoop && profile.audioLooping)
        source->setLoopSchedule(profile.audioLoopCount, profile.audioMinLoopGapMs,
                                profile.audioMaxLoopGapMs, profileId);
    source->play(buffer);
    return source;
}

// Use the pose drawn this frame, not the bind pose or another actor's
// animated nodes. Live identities reserve the negative node-key range.
static int syncPlayerJetNozzles(World& world, const DTSShape& shape, const MatrixF& model,
                               int64_t firstKey, uint32_t emitterRef, const Point3F& velocity,
                               const std::map<uint32_t, ParsedDataBlock>& blocks) {
    if (!emitterRef || shape.animatedNodeWorld.size() != shape.nodes.size()) return 0;
    int active = 0;
    int nozzle = 0;
    for (const char* name : {"jetnozzle0", "jetnozzle1"}) {
        const int node = shape.findNode(name);
        if (node >= 0) {
            const MatrixF frame = model * shape.animatedNodeWorld[node];
            active += world.syncNodeEmitter(firstKey + nozzle, emitterRef,
                {frame.m[0][3], frame.m[1][3], frame.m[2][3]}, velocity,
                {frame.m[0][2], frame.m[1][2], frame.m[2][2]}, blocks);
        }
        ++nozzle;
    }
    return active;
}

static void appendVehicleJetThreads(const DTSShape& shape, GhostEntry& pose, int direction,
                                    bool jetting, float dt, float now,
                                    DTSShape::BlendThread* layers, int& count) {
    auto drive = [&](VehicleJets::Direction& state, bool active, const char* on, const char* loop) {
        const auto* activate = findAnimation(shape, on);
        const auto* maintain = findAnimation(shape, loop);
        if (!activate && !maintain) return;
        VehicleJets::step(state, active, dt, activate ? activate->duration : 0.0f,
                          maintain != nullptr, now);
        if (activate && count < 4)
            layers[count++] = {(int)(activate - shape.animations.data()),
                               state.activatePosition * activate->duration};
        if (state.maintaining && maintain && count < 4)
            layers[count++] = {(int)(maintain - shape.animations.data()),
                               std::max(0.0f, now - state.maintainStart)};
    };
    drive(pose.jetBack, VehicleJets::backActive(direction), "activateback", "maintainback");
    drive(pose.jetBottom, VehicleJets::bottomActive(direction, jetting), "activatebot", "maintainbot");
}

struct VehicleJetEmissions {
    int boost = 0, trails = 0;
    float forwardSpeed = 0.0f, trailScale = 0.0f;
};

static VehicleJetEmissions syncVehicleJetNozzles(
    World& world, const DTSShape& shape, const MatrixF& model, int64_t firstKey,
    const GhostEntry& ghost, const Vec4& rotation, const V12::DecodedDataBlock& data,
    const std::map<uint32_t, ParsedDataBlock>& blocks) {
    VehicleJetEmissions emitted;
    if (data.vehicleJetEmitters.empty() || shape.animatedNodeWorld.size() != shape.nodes.size())
        return emitted;
    const Point3F torqueVelocity = VehiclePhysics::vehicleGhostLinearVelocity(
        ghost.hasLinearMomentum ? Point3F{ghost.linearMomentum.x, ghost.linearMomentum.y,
                                         ghost.linearMomentum.z} : Point3F{});
    const Point3F velocity = Math::torquePointToYUp(torqueVelocity);
    auto syncAt = [&](const char* name, uint32_t emitterRef, int code, float scale) {
        const int node = shape.findNode(name);
        if (node < 0 || !emitterRef) return false;
        const MatrixF frame = model * shape.animatedNodeWorld[node];
        return world.syncNodeEmitter(firstKey + code, emitterRef,
            {frame.m[0][3], frame.m[1][3], frame.m[2][3]}, velocity,
            {frame.m[0][2], frame.m[1][2], frame.m[2][2]}, blocks, scale);
    };
    const int direction = ghost.thrustDirection;
    if (ghost.vehicleJetting && direction >= 0 && direction < 3 &&
        direction < (int)data.vehicleJetEmitters.size())
        for (int k = 0; k < 2; ++k)
            emitted.boost += syncAt(VehicleJets::NozzleNodes[direction][k],
                                    data.vehicleJetEmitters[direction], 2 + direction * 2 + k, 1.0f);
    if (data.isFlyingVehicleData && data.vehicleJetEmitters.size() > 3) {
        const QuatF q(rotation.x, rotation.y, rotation.z, rotation.w);
        const Point3F forward = Math::torqueQuaternionMatrix(q).transformNormal({0, 1, 0});
        emitted.forwardSpeed = std::fabs(torqueVelocity.x * forward.x +
            torqueVelocity.y * forward.y + torqueVelocity.z * forward.z);
        emitted.trailScale = VehicleJets::contrailScale(emitted.forwardSpeed,
            data.vehicleMinTrailSpeed, data.vehicleMaxForwardSpeed);
        if (emitted.trailScale > 0.0f)
            for (int k = 0; k < 4; ++k)
                emitted.trails += syncAt(VehicleJets::ContrailNodes[k], data.vehicleJetEmitters[3],
                                         8 + k, emitted.trailScale);
    }
    return emitted;
}

void Game::finishLiveVehicleJets(bool clearAll) {
    auto& audio = Engine::instance().audio();
    for (auto it = liveVehicleJets.begin(); it != liveVehicleJets.end();) {
        auto& fx = it->second;
        if (!clearAll && fx.seen) {
            fx.seen = false;
            ++it;
            continue;
        }
        if (fx.source) audio.releaseSource(fx.source);
        if (const char* trace = getenv("TORCH_LIVE_VEHICLE_JET_TRACE"); trace && fx.slot == atoi(trace))
            fprintf(stderr, "LIVE VEHICLE FX retire slot=%d life=%llu\n", fx.slot,
                    (unsigned long long)it->first);
        it = liveVehicleJets.erase(it);
    }
}

void Game::finishLivePlayerJets(bool clearAll) {
    auto& audio = Engine::instance().audio();
    for (auto it = livePlayerJets.begin(); it != livePlayerJets.end();) {
        auto& jet = it->second;
        if (!clearAll && jet.seen) {
            jet.seen = false;
            ++it;
            continue;
        }
        if (getenv("TORCH_LIVE_JET_TRACE"))
            fprintf(stderr, "LIVE JET stop slot=%d life=%llu frames=%u sound=%d\n",
                    jet.slot, (unsigned long long)it->first, jet.frames, jet.source != nullptr);
        if (jet.source) audio.releaseSource(jet.source);
        it = livePlayerJets.erase(it);
    }
}

bool Game::startVoiceCapture(bool local) {
    stopVoiceCapture();
    auto& audio = Engine::instance().audio();
    if (!voiceCapture.encoder.reset() || !audio.initCapture(8000, 1024)) return false;
    if (!audio.startCapture()) {
        audio.destroyCapture();
        return false;
    }
    voiceCapture.local = local;
    voiceCapture.stream = (uint8_t)((voiceCapture.stream + 1) & 3);
    voiceCapture.sequence = 0;
    voiceCapture.pcm.clear();
    voiceCapture.samplesCaptured = 0;
    return true;
}

void Game::stopVoiceCapture() {
    auto& audio = Engine::instance().audio();
    if (!audio.isCapturing()) return;
    std::array<int16_t, 2048> samples{};
    while (const size_t count = audio.captureSamples(samples.data(), samples.size())) {
        const size_t accepted = VoiceStream::acceptedCaptureSamples(voiceCapture.samplesCaptured, count);
        // captureGainScale is applied once, in AudioSystem::captureSamples.
        voiceCapture.pcm.insert(voiceCapture.pcm.end(), samples.begin(), samples.begin() + accepted);
        voiceCapture.samplesCaptured += accepted;
    }
    audio.stopCapture();
    if (voiceCapture.local) {
        if (!voiceCapture.pcm.empty())
            audio.playPcm16(voiceCapture.pcm.data(), voiceCapture.pcm.size(), 8000,
                            audio.config().masterVolume);
    } else if (activeConn && activeConn->isConnected()) {
        activeConn->sendVoiceEvent(voiceCapture.sequence++ & 0x7f, 3,
                                   voiceCapture.stream, true, {});
    }
    voiceCapture.pcm.clear();
}

void Game::processVoiceCapture() {
    auto& capture = voiceCapture;
    if (capture.local) return;
    auto* connection = activeConnection();
    if (!connection || !connection->isConnected()) return;
    while (capture.pcm.size() >= TorchGsm::SamplesPerFrame) {
        std::array<uint8_t, TorchGsm::EncodedBytesPerFrame> frame{};
        if (!capture.encoder.encode(capture.pcm.data(), frame)) break;
        connection->sendVoiceEvent(capture.sequence++ & 0x7f, 3, capture.stream,
                                   false, {frame});
        capture.pcm.erase(capture.pcm.begin(),
                          capture.pcm.begin() + TorchGsm::SamplesPerFrame);
    }
}

void Game::update(float dt) {
    generateLiveMoves();
    auto& audio = Engine::instance().audio();
    audio.advance(dt);
    const auto voiceNow = std::chrono::steady_clock::now();
    for (auto it = voicePlaybacks.begin(); it != voicePlaybacks.end();) {
        auto& playback = *it->second;
        if (!playback.finished && voiceNow - playback.lastReceived > std::chrono::seconds(2)) {
            playback.finished = true;
            if (playback.source) audio.finishPcmStream(playback.source);
        }
        if (playback.finished && (!playback.source || audio.pcmStreamDrained(playback.source))) {
            if (playback.source) audio.releasePcmStream(playback.source);
            it = voicePlaybacks.erase(it);
        } else {
            ++it;
        }
    }
    if (audio.isCapturing()) {
        auto& capture = voiceCapture;
        std::array<int16_t, 2048> samples{};
        while (const size_t count = audio.captureSamples(samples.data(), samples.size())) {
            const size_t accepted = VoiceStream::acceptedCaptureSamples(capture.samplesCaptured, count);
            // captureGainScale is applied once, in AudioSystem::captureSamples.
            voiceCapture.pcm.insert(voiceCapture.pcm.end(), samples.begin(), samples.begin() + accepted);
            capture.samplesCaptured += accepted;
        }
        processVoiceCapture();
        if (capture.samplesCaptured >= VoiceStream::MaxCaptureSamples)
            stopVoiceCapture();
    }
    // Pause is a simulation boundary, not just a presentation flag.  Keep
    // audio/UI processing alive, but do not advance clocks, damage flashes,
    // physics, projectiles, or respawn timers while the local game is paused.
    if (gamePaused) return;
    demoStepFeedbackTime = std::max(0.0f, demoStepFeedbackTime - std::max(0.0f, dt));
    const float simulationDt = GameTime::scaledDelta(dt, timeScale);
    time += demoPlaying ? std::max(0.0f, dt) : simulationDt;
    const float feedbackDt = demoPlaying ? std::max(0.0f, dt) : simulationDt;
    // ShapeBase::processTick: SB::DFDec and SB::WODec (0.007) per 32 ms tick.
    if (damageFlash > 0.0f) damageFlash = std::max(0.0f, damageFlash - feedbackDt * (0.007f / 0.032f));
    if (whiteOut > 0.0f) whiteOut = std::max(0.0f, whiteOut - feedbackDt * (0.007f / 0.032f));
    if (invincibleRemaining > 0.0f) {
        if (invincibleEffect >= 0.3f * invincibleFade + 0.05f && invincibleDelta > 0.0f)
            invincibleDelta = -invincibleSpeed;
        else if (invincibleEffect <= 0.05f && invincibleDelta < 0.0f) {
            invincibleDelta = invincibleSpeed;
            invincibleFade = invincibleTime > 0.0f ? invincibleRemaining / invincibleTime : 1.0f;
        }
        invincibleEffect += invincibleDelta;
        invincibleRemaining = std::max(0.0f, invincibleRemaining - feedbackDt);
    } else {
        invincibleEffect = 0.0f;
    }

    if (gameState == Playing || LiveMovePolicy::shouldAdvanceLivePlaybackInShell(
            gameState == MenuScreen, demoLive, demoPlaying)) {
        // ─── Demo playback ──────────────────────────────────────
        if (demoPlaying) {
            // A replacement can arrive before its mission asset is mounted.
            // Retry it without touching the currently rendered presentation.
            if (!demoMissionState.pendingMission.empty() && demoParser &&
                demoParser->currentMission() == demoMissionState.pendingMission)
                tryLoadDemoMission(demoMissionState.pendingMission);
            if (demoPaused && !demoStepRequest) {
                demoJetHeld = false;
                demoInterpolationDt = 0.0f;
                return;
            }
            const bool stepDemo = demoStepRequest;
            const int stepBlocks = stepDemo ? std::max(1, demoStepBlocks) : 0;
            // A live connection runs in real time.
            const float playbackRate = demoLive ? 1.0f
                : (demoFastForward || currentInput.jet) ? std::max(demoPlaybackRate, 4.0f) : demoPlaybackRate;
            Engine::instance().audio().setPlaybackRate(playbackRate);
            if (demoLive) {
                // The recording ends at what the connection has delivered.
                demoBlocksTotal = demoParser->getBlockCount();
                demoTotalTime = demoParser->playbackCursorTime(demoBlocksTotal);
            }
            const float playbackDt = stepDemo
                ? std::max(0.0f, demoParser->playbackCursorTime(
                      std::min(demoBlocksDone + std::min(stepBlocks, 500), demoBlocksTotal)) - demoTime)
                : dt * playbackRate;
            if (demoLive) {
                // Torque renders the last tick interpolated forward by the time since it
                // (interpolateTick backDelta = 1 - elapsed / tick): the playhead is the newest
                // move's tick plus the move clock's remainder, so it advances every frame instead
                // of stalling against the 32 ms edge until the next move is generated.
                const float previous = demoTime;
                demoTime = T2Demo::liveRenderTime(demoTotalTime, liveMoveClock, previous);
                demoInterpolationDt = std::max(0.0f, demoTime - previous);
            } else {
                demoInterpolationDt = playbackDt;
                const float shotPrev = demoTime;
                demoTime = std::min(demoTime + playbackDt, demoTotalTime);
                // The engine calls demoPlaybackUpdate(ms) after each time
                // step of a playback (the playback dialog's clock and bar).
                if (auto* ts = Engine::instance().script().ts(); ts && ts->isFunction("demoPlaybackUpdate") &&
                    ScriptEngine::instance().findObject("DemoPlayback_CurTime"))
                    ts->callFunction("demoPlaybackUpdate", {VMValue((int)(demoTime * 1000.0f))});
                if (const char* shots = getenv("TORCH_SHOT_TIMES")) { // TEMP: screenshots at demo times
                    for (const char* s = shots; *s;) {
                        char* end = nullptr;
                        const float at = strtof(s, &end);
                        if (end == s) break;
                        if (shotPrev < at && demoTime >= at) {
                            char name[64];
                            snprintf(name, sizeof(name), "shot_%.2f.png", at);
                            Engine::instance().renderer().queueScreenshot(
                                std::string(Console::instance().getStringVariable("outputDir", "")) + "/" + name);
                        }
                        s = *end == ',' ? end + 1 : end;
                    }
                }
            }
            int blocksThisFrame;
            if (demoStepRequest) {
                blocksThisFrame = std::min(stepBlocks, 500);
                demoStepRequest = false;
                demoStepBlocks = 1;
            } else if (!demoLive && (demoFastForward || currentInput.jet)) {
                demoJetHeld = currentInput.jet;
                // Use the same playhead-to-block conversion as normal
                // playback. Integer truncation here used to stall 4x playback
                // whenever a frame represented less than one block.
                const int targetDone = demoParser->playbackCursorAt(demoTime);
                blocksThisFrame = targetDone - demoBlocksDone;
            } else {
                demoJetHeld = false;
                // Match real-time: catch up to target position
                int targetDone = demoParser->playbackCursorAt(demoTime);
                blocksThisFrame = targetDone - demoBlocksDone;
            }
            // Blocks after the final Move tick belong to no later tick; drain
            // them once the clock reaches the end so playback completes.
            if (!stepDemo && demoTime >= demoTotalTime)
                blocksThisFrame = std::max(blocksThisFrame, 500);
            if (blocksThisFrame < 0) blocksThisFrame = 0;
            if (blocksThisFrame > 500) blocksThisFrame = 500;

            for (int i = 0; i < blocksThisFrame; i++) {
                DemoBlock* block = demoParser->nextBlock();
                if (!block && demoLive) break;
                if (!block) {
                    Console::instance().printf(LogLevel::Info,
                        "Demo playback complete: %d blocks in %.1f seconds",
                        demoBlocksDone, demoTime);
                    stopDemoPlayback();
                    return;
                }
                demoBlocksDone++;
                const float blockTime = demoParser->playbackEventTime(demoBlocksDone - 1);
                const std::string previousMission = demoParser->currentMission();
                demoParser->setCurrentBlock(demoBlocksDone - 1);
                const bool missionChanged = demoParser->currentMission() != previousMission;
                const std::string requestedMission = demoParser->currentMission();

                applyDemoMotionBlock(*block, demoBlocksDone);

                // Parse packet blocks (GameState, ghost updates, events)
                if (block->type == T2Demo::BlockTypeSendPacket) {
                    demoParser->onSendPacketTrigger();
                } else if (block->type == T2Demo::BlockTypePacket) {
                    PacketData pd = demoParser->parsePacket(block->data.data(), block->data.size(), demoBlocksDone - 1);
                    // GhostConnection::readPacket: a ghost the client cannot read is
                    // "Invalid packet." and the connection drops (handled by the net
                    // interface), instead of a frozen world on a desynced stream.
                    if (demoLive && liveConnection && liveConnection->packetError.empty() &&
                        !demoParser->getParseFault().empty())
                        liveConnection->packetError = "Invalid packet.";
                    if (demoLive && getenv("TORCH_NET_TRACE") && !pd.events.empty()) {
                        // The events a server packet carried (by class), to see how far a join's transfer gets.
                        static int traced = 0;
                        std::map<std::string, int> counts;
                        for (const auto& ev : pd.events) ++counts[ev.eventName.empty() ? "class " + std::to_string(ev.classId) : ev.eventName];
                        std::string text;
                        for (const auto& [name, count] : counts) text += (text.empty() ? "" : ", ") + name + " x" + std::to_string(count);
                        if (traced++ < 300)
                            Console::instance().printf(LogLevel::Info, "NET packet %zu bytes: %s", block->data.size(), text.c_str());
                    }
                    if (demoLive && std::any_of(pd.events.begin(), pd.events.end(), [](const auto& ev) {
                            return ev.classId == T2Demo::NetEventClassFirst + 9 &&
                                   ev.arguments.size() > 2 && ev.arguments[0] == "MissionStartPhase1";
                        })) {
                        beginLiveMissionRotation();
                        dispatchLiveLoadingPacket(pd);
                        delete block;
                        return;
                    }
                    if (w) {
                        const auto& tracker=demoParser->getGhostTracker();
                        for (int index:tracker.getAllIndices()) {
                            const GhostEntry* ghost=tracker.getGhost(index);
                            if (!ghost||!ghostClassIs(ghost->className,"Precipitation")) continue;
                            auto prop=[&](const char* name) -> std::string {
                                for (const auto& [key,value]:ghost->sceneProps) if (key==name) return value;
                                return {};
                            };
                            const int serial=std::atoi(prop("stormSerial").c_str());
                            const int percentageRevision=std::atoi(prop("percentageRevision").c_str());
                            const bool visible=prop("stormShow").empty()||std::atoi(prop("stormShow").c_str())!=0;
                            if (serial==w->precipitation.stormSerial&&
                                percentageRevision==w->precipitation.percentageRevision&&
                                visible==w->precipitation.visible) continue;
                            const auto& blocks=demoParser->getInitialBlock().dataBlocks;
                            const auto dataBlock=ghost->hasDatablock?blocks.find(ghost->datablockId):blocks.end();
                            const V12::DecodedDataBlock* data=dataBlock==blocks.end()?nullptr:&dataBlock->second.decoded;
                            w->setScenePrecipitation(prop,[&](const char* field) -> std::string {
                                if (!data||!data->hasPrecipitation) return {};
                                const std::string name=field;
                                if (name=="sizex") return std::to_string(data->precipitationSizeX);
                                if (name=="sizey") return std::to_string(data->precipitationSizeY);
                                if (name=="type") return std::to_string(data->precipitationType);
                                if (name=="materiallist") return data->precipitationMaterialList;
                                return {};
                            });
                        }
                    }
                    if (demoLive) forwardLiveEvents(pd);
                    // Collect chat/server events for the event pane
                    for (size_t eventIndex = 0; eventIndex < pd.events.size(); ++eventIndex) {
                        const auto& ev = pd.events[eventIndex];
                        // GravityEvent::process: the server connection's
                        // gravity becomes the client's.
                        if (ev.hasGravity) setGravity(ev.gravity);
                        if (w && ev.lightningSource >= 0) {
                            const auto& ghosts = demoParser->getGhostTracker();
                            const auto* storm = ghosts.getGhost(ev.lightningSource);
                            if (storm && ghostClassIs(storm->className, "Lightning")) {
                                auto field = [&](const char* fieldName) -> std::string {
                                    for (const auto& [key, value] : storm->sceneProps)
                                        if (key == fieldName) return value;
                                    return {};
                                };
                                const std::string location = field("position");
                                if (!location.empty()) {
                                    const Point3F extent = parsePos(field("scale"));
                                    Point3F strike = ModernWeather::strikeOrigin(
                                        Math::torquePointToYUp(parsePos(location)), extent,
                                        ev.lightningX, ev.lightningY);
                                    if (w->terrain()->contains(strike.x, strike.z))
                                        strike.y = w->terrain()->sampleHeight(strike.x, strike.z) + 16.0f;
                                    const auto* target = ev.lightningTarget >= 0
                                        ? ghosts.getGhost(ev.lightningTarget) : nullptr;
                                    if (target && target->hasPosition) {
                                        strike = Math::torquePointToYUp({target->renderPos.x,
                                            target->renderPos.y, target->renderPos.z});
                                        strike.y += 12.0f;
                                    }
                                    ColorF color{0.84f, 0.90f, 1.0f, 1.0f};
                                    const auto paint = field("color");
                                    if (!paint.empty()) std::sscanf(paint.c_str(), "%f %f %f", &color.r, &color.g, &color.b);
                                    w->noteWeatherStrike(strike, color, 140.0f + 0.36f * std::max(extent.x, extent.y),
                                                         gameTime());
                                }
                            }
                        }
                        // Handle audio events
                        if (ev.directAudioProfile && ev.audioProfileId >= 0) {
                            auto& audio = Engine::instance().audio();
                            const uint64_t eventKey = demoAudioEventKey(
                                demoBlocksDone - 1, static_cast<int>(eventIndex), ev);
                            if (!demoAudioEventsPlayed.insert(eventKey).second) continue;
                            // The AudioProfile datablock streamed in the demo
                            // names the sound and its description.
                            const Point3F position = ev.hasAudioPosition
                                ? Math::torquePointToYUp({ev.audioPosition.x, ev.audioPosition.y,
                                                          ev.audioPosition.z})
                                : Point3F{};
                            playNativeAudioProfile(audio, demoParser->getInitialBlock().dataBlocks,
                                                   static_cast<uint32_t>(ev.audioProfileId), position);
                            continue;
                        }
                        // MissionEnd (GameConnection::endMission) ends the match;
                        // the next mission's MsgClientReady drops back in. The
                        // debrief messages only fill DebriefGui and can arrive
                        // during play.
                        if (ev.classId == T2Demo::NetEventClassFirst + 9 && !ev.arguments.empty()) {
                            const std::string& command = ev.arguments[0];
                            const std::string type = ev.arguments.size() > 1 ? ev.arguments[1] : "";
                            if (command == "MissionEnd") {
                                setDemoMatchEnded(true);
                                if (demoLive) clearLiveMoveInput();
                            } else if (command == "ServerMessage" && type == "MsgClientReady")
                                setDemoMatchEnded(false);
                            if (demoLive && command != "ServerMessage")
                                demoParser->handleHudRemoteCommand(command, ev.arguments);
                            dispatchClientCommand(ev.rawArguments, ev.taggedArguments);
                        }
                        if (ev.message.empty()) continue;
                        std::string displayText = ev.message;
                        if (ev.classId == T2Demo::NetEventClassFirst + 9 &&
                            !ev.arguments.empty()) {
                            const std::string& command = ev.arguments[0];
                            // clientCmdServerMessage(%type, %msg, ...) and
                            // clientCmdChatMessage(%sender, %voice, %pitch, %msg, ...).
                            if ((command == "ServerMessage" || command == "ChatMessage") &&
                                ev.arguments.size() >= (command == "ServerMessage" ? 3u : 5u)) {
                                const size_t templateIndex = command == "ServerMessage" ? 2 : 4;
                                // The event pane formats the template as sent.
                                const auto& raw = ev.rawArguments.size() == ev.arguments.size()
                                    ? ev.rawArguments : ev.arguments;
                                std::vector<std::string> values(raw.begin() + templateIndex + 1, raw.end());
                                displayText = formatDemoRemoteText(raw[templateIndex], values);
                            } else if (command != "ServerMessage" && command != "ChatMessage") {
                                // HUD-only remote commands are state changes, not chat entries.
                                continue;
                            }
                        }
                        // Score and state messages carry no text.
                        if (displayText.empty()) continue;
                        DemoTimedEvent te;
                        te.time = blockTime;
                        te.text = displayText;
                        te.ghostIndex = -1;
                        if (ev.classId == T2Demo::NetEventClassFirst + 22) {
                            te.type = 0; // chat message
                        } else if (ev.classId == T2Demo::NetEventClassFirst + 9) {
                            te.type = (!ev.arguments.empty() && ev.arguments[0] == "ChatMessage")
                                ? 0 : 1; // server command or chat remote
                        } else {
                            te.type = 2; // system
                        }
                        // Try to find source player ghost for chat messages
                        if (te.type == 0 && !pd.ghosts.empty()) {
                            te.ghostIndex = pd.ghosts[0].index;
                        }
                        demoEventLog.push_back(te);
                        if (demoEventLog.size() > 200)
                            demoEventLog.erase(demoEventLog.begin(), demoEventLog.begin() +
                                               (demoEventLog.size() - 200));
                    }
                    applyDemoPacketView(pd);
                    // GameState is sparse; an omitted effect must not erase the
                    // previous effect before its normal client-side decay.
                    if (pd.gameState.hasDamageFlash)
                        damageFlash = pd.gameState.damageFlash;
                    if (pd.gameState.hasWhiteOut)
                        whiteOut = pd.gameState.whiteOut;

                    // Consume pending explosions from projectile parsers
                    auto explosions = demoParser->consumeExplosions();
                    for (auto& exp : explosions) {
                        if (exp.alreadyShown) continue;
                        Point3F expPos = Math::torquePointToYUp({exp.position.x, exp.position.y, exp.position.z});
                        Point3F expNormal = Math::torquePointToYUp({exp.normal.x, exp.normal.y, exp.normal.z});
                        const V12::DecodedDataBlock* projectileData = nullptr;
                        const V12::DecodedDataBlock* explosionData = nullptr;
                        const auto& dataBlocks = demoParser->getInitialBlock().dataBlocks;
                         auto projectileIt = dataBlocks.find((uint32_t)exp.projectileDataBlockId);
                         if (projectileIt != dataBlocks.end()) {
                             projectileData = &projectileIt->second.decoded;
                             auto explosionIt = dataBlocks.find(projectileData->projectileExplosionRef);
                             if (explosionIt != dataBlocks.end())
                                 explosionData = &explosionIt->second.decoded;
                         }
                        // The move tick the explosion lands on seeds its cosmetic randomness.
                         w->spawnExplosionEffect(expPos, projectileData, explosionData, &dataBlocks, expNormal,
                                                (int)std::floor(demoTime / 0.032f), exp.endedWithDecal);
                    }
                    for (const auto& blowUp : demoParser->consumeBlowUps()) {
                        const GhostEntry* g = demoParser->getGhostTracker().getGhost(blowUp.ghostIndex);
                        if (!g || !g->hasDatablock || !g->hasRenderModel) continue;
                        const auto& dataBlocks = demoParser->getInitialBlock().dataBlocks;
                        auto block = dataBlocks.find((uint32_t)g->datablockId);
                        if (block == dataBlocks.end()) continue;
                        w->blowUpShape(block->second.decoded, g->shape, g->renderModel,
                                       Math::torquePointToYUp({blowUp.normal.x, blowUp.normal.y, blowUp.normal.z}),
                                       dataBlocks, (int)std::floor(demoTime / 0.032f));
                    }

                }
                // Parse and apply this block's events before replacing the
                // world. A missing mission must not drop its CRC, chat, or
                // ghost updates; a successful replacement then clears the
                // mission-owned presentation transactionally.
                if (missionChanged)
                    tryLoadDemoMission(requestedMission);
                delete block;
                if (demoPlaying && demoParser && (demoBlocksDone % 500) == 0) {
                    demoSnapshots[demoBlocksDone] = demoParser->captureSnapshot();
                    demoViewSnapshots[demoBlocksDone] = captureDemoView();
                }
            }

            if (demoPlaying && demoParser)
                applyReplayHudControls(Engine::instance().guiRenderer(), *demoParser);

            // Debug: ghost stats every ~500 blocks
            if (demoPlaying && demoParser && (demoBlocksDone % 500) == 0 && demoBlocksDone > 0) {
                const GhostTracker& gt = demoParser->getGhostTracker();
                Console::instance().printf(LogLevel::Debug, "Blocks: %d, Ghosts: %d", demoBlocksDone, gt.size());
                if (gt.size() > 0) {
                    int withPos = 0;
                    for (int i : gt.getAllIndices()) {
                        auto* g = gt.getGhost(i);
                        if (g) {
                            if (ObserverParity::isPositionReady(g->hasPosition)) {
                                withPos++;
                                Console::instance().printf(LogLevel::Debug, "  HAS POS: Ghost[%d] class=%d '%s' pos=(%.1f %.1f %.1f)",
                                    i, g->classId, g->className.c_str(), g->position.x, g->position.y, g->position.z);
                            }
                        }
                    }
                    Console::instance().printf(LogLevel::Debug, "Ghosts: %d total, %d with pos", gt.size(), withPos);
                }
            }

            // Engine::run owns the title for live sessions, including the
            // startup mode and FPS. Only local recordings show block progress.
            if (!demoLive) {
                const int pct = demoBlocksTotal > 0 ? (demoBlocksDone * 100 / demoBlocksTotal) : 0;
                char title[128];
                snprintf(title, sizeof(title), "Torch - Demo [%d%%] %d/%d blocks %d packets",
                    pct, demoBlocksDone, demoBlocksTotal, demoPacketsParsed);
                Engine::instance().platform().setTitle(title);
            }

            // Advance interpolation blend (smooth over ~150ms)
            if (demoMoveBlend < 1.0f) {
                demoMoveBlend = std::min(demoMoveBlend + demoInterpolationDt * 6.0f, 1.0f);
            }

            // Free camera toggle during demos (F1)
            static bool prevDemoFreeCam = false;
            if (currentInput.freeCam && !prevDemoFreeCam && !demoLive) {
                freeCamActive = !freeCamActive;
                if (freeCamActive) {
                    freeCamPos = demoHasPos ? demoCameraPos : pl->cameraPos();
                    // Also take its direction, or the old one would return.
                    setFreeCamTarget(demoHasPos ? demoCameraTarget : pl->cameraTarget());
                }
            }
            prevDemoFreeCam = currentInput.freeCam;
            if (freeCamActive) {
                 float camSpeed = 50.0f * dt * freeCameraMoveScale(
                     currentInput.forward, currentInput.backward,
                     currentInput.left, currentInput.right,
                     currentInput.jump, currentInput.jet);
                // This camera is in Torque space (z up), converted when drawn.
                float yaw = freeCamRot.z;
                float pitch = freeCamRot.x;
                yaw += currentInput.lookDelta.y; // mouse right turns toward screen right
                pitch -= currentInput.lookDelta.x;
                if (pitch > 1.5f) pitch = 1.5f;
                if (pitch < -1.5f) pitch = -1.5f;
                freeCamRot = {pitch, 0, yaw};
                const FreeCamBasis basis = freeCameraBasis(yaw, pitch, true);
                const float ahead = (currentInput.forward ? 1.0f : 0.0f) - (currentInput.backward ? 1.0f : 0.0f);
                const float side = (currentInput.right ? 1.0f : 0.0f) - (currentInput.left ? 1.0f : 0.0f);
                const float lift = (currentInput.jump ? 1.0f : 0.0f) - (currentInput.jet ? 1.0f : 0.0f);
                freeCamPos.x += (basis.forward[0] * ahead + basis.right[0] * side + basis.up[0] * lift) * camSpeed;
                freeCamPos.y += (basis.forward[1] * ahead + basis.right[1] * side + basis.up[1] * lift) * camSpeed;
                freeCamPos.z += (basis.forward[2] * ahead + basis.right[2] * side + basis.up[2] * lift) * camSpeed;
                freeCamTarget = {freeCamPos.x + basis.forward[0], freeCamPos.y + basis.forward[1],
                                 freeCamPos.z + basis.forward[2]};
                    } else if (demoOrbitCam) {
                float orbitSpeed = 60.0f * dt;
                bool orbitInput = currentInput.left || currentInput.right;
                if (currentInput.left) orbitAngle -= orbitSpeed;
                else if (currentInput.right) orbitAngle += orbitSpeed;
                // Auto-rotate when no input (gentle spin to show the scene)
                if (!orbitInput) orbitAngle += dt * 8.0f;
                 if (currentInput.forward) orbitDistance = std::max(20.0f, orbitDistance - 50.0f * dt);
                if (currentInput.backward) orbitDistance = std::min(2000.0f, orbitDistance + 50.0f * dt);
                if (currentInput.jump) orbitHeight = std::min(500.0f, orbitHeight + 30.0f * dt);
                 if (currentInput.jet) orbitHeight = std::max(20.0f, orbitHeight - 30.0f * dt);
             }
            auto& demoKeys = Engine::instance().platform().input().keysDown;
            static bool prevDemoF2 = false;
            // Replay-viewer camera binds never apply to a live (-online / LAN) session:
            // F2 there belongs to the game's own score screen.
            const bool demoF2 = !demoLive && demoKeys[SCANCODE_F2];
            if (demoF2 && !prevDemoF2) {
                demoOrbitCam = !demoOrbitCam;
                demoFirstPersonCam = false;
                orbitCenterInit = false;
            }
            prevDemoF2 = demoF2;

            auto& audio = Engine::instance().audio();
            if (audio.config().enabled) {
                // The listener is the camera the scene is drawn from (render space, y up). The demo
                // camera fields are Torque space and, for a player, only the control packet's
                // compression point; using them put every positional sound in the wrong place.
                const auto& view = Engine::instance().renderer();
                // The free camera is kept in Torque space during playback (the renderer converts it
                // the same way), so convert it here or sounds are measured from the wrong place.
                const Point3F camPos = freeCamActive ? Math::torquePointToYUp(freeCamPos) : view.cameraPos;
                const Point3F camTarget = freeCamActive ? Math::torquePointToYUp(freeCamTarget) : view.cameraTarget;
                Point3F forward = {camTarget.x - camPos.x, camTarget.y - camPos.y,
                                   camTarget.z - camPos.z};
                const float length = std::sqrt(forward.x * forward.x + forward.y * forward.y +
                                               forward.z * forward.z);
                if (length > 0.0001f) {
                    forward.x /= length; forward.y /= length; forward.z /= length;
                }
                audio.update(camPos, {0, 0, 0}, forward, {0, 1, 0},
                             w && w->isUnderwater(camPos));
            }
            // The world's effects (particles, explosions, debris, weather)
            // run on the demo clock and hold still once the match ends.
            if (w) w->update(demoMatchEnded ? 0.0f : demoInterpolationDt);
            return; // skip normal game logic during demo playback
        }

        // Demo playback has its own clock; normal simulation honors the
        // TorqueScript time scale from this point onward.
        dt = simulationDt;

        // Mapper mode: free-fly camera only, no player gameplay
        if (mapperMode) {
            if (freeCamActive) {
                 float camSpeed = 50.0f * dt * freeCameraMoveScale(
                     currentInput.forward, currentInput.backward,
                     currentInput.left, currentInput.right,
                     currentInput.jump, currentInput.jet);
                // Speed multipliers: Shift = 3x, Ctrl = 0.25x
                auto& plat = Engine::instance().platform();
                auto& keys = plat.input().keysDown;
                if (keys[SCANCODE_LSHIFT] || keys[SCANCODE_RSHIFT]) camSpeed *= 3.0f;
                if (keys[SCANCODE_LCTRL] || keys[SCANCODE_RCTRL]) camSpeed *= 0.25f;
                float yaw = freeCamRot.z;
                float pitch = freeCamRot.x;
                yaw -= currentInput.lookDelta.y;        // mouse right turns toward screen right
                pitch -= currentInput.lookDelta.x;      // mouse Y (vert) → pitch
                if (pitch > 1.5f) pitch = 1.5f;
                if (pitch < -1.5f) pitch = -1.5f;
                freeCamRot = {pitch, 0, yaw};
                Point3F fwd = {std::sin(yaw) * std::cos(pitch), std::sin(pitch), std::cos(yaw) * std::cos(pitch)};
                Point3F right = {-std::cos(yaw), 0, std::sin(yaw)}; // fwd x up: screen right
                if (currentInput.forward) { freeCamPos.x += fwd.x * camSpeed; freeCamPos.y += fwd.y * camSpeed; freeCamPos.z += fwd.z * camSpeed; }
                if (currentInput.backward) { freeCamPos.x -= fwd.x * camSpeed; freeCamPos.y -= fwd.y * camSpeed; freeCamPos.z -= fwd.z * camSpeed; }
                if (currentInput.left) { freeCamPos.x -= right.x * camSpeed; freeCamPos.z -= right.z * camSpeed; }
                if (currentInput.right) { freeCamPos.x += right.x * camSpeed; freeCamPos.z += right.z * camSpeed; }
                if (currentInput.jump) freeCamPos.y += camSpeed;
                if (currentInput.jet) freeCamPos.y -= camSpeed;
                freeCamTarget = {freeCamPos.x + fwd.x, freeCamPos.y + fwd.y, freeCamPos.z + fwd.z};
            }
            // World simulation belongs to the same scaled clock as movement.
            // Using the raw frame delta here made projectiles, item respawns,
            // and fog transitions ignore local time dilation.
            w->update(simulationDt);
            // Update audio listener from camera
            auto& audio = Engine::instance().audio();
            if (audio.config().enabled) {
                Point3F fwd = {std::sin(freeCamRot.z) * std::cos(freeCamRot.x), std::sin(freeCamRot.x), std::cos(freeCamRot.z) * std::cos(freeCamRot.x)};
                audio.update(freeCamPos, {0,0,0}, fwd, {0,1,0}, w->isUnderwater(freeCamPos));
            }
            return;
        }

        // F1 toggle for free camera (edge-triggered)
        static bool prevFreeCam = false;
        if (LiveMovePolicy::shouldToggleLocalFreeCamera(isLiveClient()) &&
            currentInput.freeCam && !prevFreeCam) {
            freeCamActive = !freeCamActive;
            if (freeCamActive) {
                freeCamPos = pl->cameraPos();
                freeCamTarget = pl->cameraTarget();
                freeCamRot = pl->rotation();
            }
        }
        prevFreeCam = currentInput.freeCam;

        auto& plat = Engine::instance().platform();
        // Tribes 2 maps the mouse wheel to weapon cycling during normal play.
        // Keep free-camera scrolling local to that tool instead of
        // changing the player's loadout while inspecting a mission.
        if (!freeCamActive && !pl->isDead() &&
            plat.input().mouseWheel != 0) {
            const int direction = plat.input().mouseWheel > 0 ? 1 : -1;
            // A coalesced SDL event is normally only a few notches; cap a
            // malformed accumulated value so input cannot stall the frame.
            const int steps = std::min(mouseWheelSteps(plat.input().mouseWheel), 32);
            for (int step = 0; step < steps; ++step)
                pl->weaponCycle(direction);
        }

        if (freeCamActive) {
            // Move free camera using WASD + mouse
             float camSpeed = 50.0f * dt * freeCameraMoveScale(
                 currentInput.forward, currentInput.backward,
                 currentInput.left, currentInput.right,
                 currentInput.jump, currentInput.jet);
            float yaw = freeCamRot.z;
            float pitch = freeCamRot.x;

            // Mouse look
            yaw -= currentInput.lookDelta.y; // mouse right turns toward screen right
            pitch -= currentInput.lookDelta.x;
            if (pitch > 1.5f) pitch = 1.5f;
            if (pitch < -1.5f) pitch = -1.5f;
            freeCamRot = {pitch, 0, yaw};

            // Direction vectors
            Point3F fwd = {std::sin(yaw) * std::cos(pitch), std::sin(pitch), std::cos(yaw) * std::cos(pitch)};
            Point3F right = {-std::cos(yaw), 0, std::sin(yaw)}; // fwd x up: screen right

            if (currentInput.forward) { freeCamPos.x += fwd.x * camSpeed; freeCamPos.y += fwd.y * camSpeed; freeCamPos.z += fwd.z * camSpeed; }
            if (currentInput.backward) { freeCamPos.x -= fwd.x * camSpeed; freeCamPos.y -= fwd.y * camSpeed; freeCamPos.z -= fwd.z * camSpeed; }
            if (currentInput.left) { freeCamPos.x -= right.x * camSpeed; freeCamPos.z -= right.z * camSpeed; }
            if (currentInput.right) { freeCamPos.x += right.x * camSpeed; freeCamPos.z += right.z * camSpeed; }
            if (currentInput.jump) freeCamPos.y += camSpeed;
            if (currentInput.jet) freeCamPos.y -= camSpeed;

            freeCamTarget = {freeCamPos.x + fwd.x, freeCamPos.y + fwd.y, freeCamPos.z + fwd.z};
        } else {
            // Update physics
            Physics physics;
            physics.update(pl, simulationDt, currentInput);
            // ShapeBase repairRate is processed once per simulation tick. Keep
            // this separate from movement so scripted repair works while the
            // player is standing still as well as while moving.
            pl->update(simulationDt);

            // Update player animation state
            // Match movement's jetting state.  A held jet key is not enough:
            // once energy is depleted the native player falls back to the
            // jump animation instead of continuing to show the jet effect.
            pl->updateAnimation(simulationDt, currentInput.jet && pl->energy() > 0.0f);

            // Update weapon timers
            for (int i = 0; i < pl->weaponCount(); i++) {
                const_cast<Weapon&>(pl->weapon(i)).updateTimers(simulationDt);
            }
            pl->updateWeaponHud();

            // Fire weapon
            const int32_t currentWeapon = pl->currentWeapon();
            const bool validWeapon = currentWeapon >= 0 &&
                currentWeapon < pl->weaponCount() &&
                pl->weapon(currentWeapon).type >= 0 &&
                pl->weapon(currentWeapon).type < gWeaponCount;
            const WeaponData* currentWeaponData = validWeapon
                ? &gWeaponTable[pl->weapon(currentWeapon).type] : nullptr;
            const int triggerMode = currentWeaponData ? weaponTriggerMode(
                *currentWeaponData, currentInput.fire, currentInput.altFire,
                previousFire, previousAltFire) : 0;
            if (triggerMode == 1) {
                pl->fireWeapon(false);
            } else if (triggerMode == 2) {
                pl->fireWeapon(true);
            }
            // Consume the trigger sample after the simulation tick. Input can
            // be sampled less often than update() (for example during a
            // catch-up frame); leaving this edge state untouched would make a
            // held semi-automatic trigger fire once per catch-up tick.
            previousFire = currentInput.fire;
            previousAltFire = currentInput.altFire;

            // Send the move to the server
            if (cfg.online && activeConn && activeConn->state() >= Connection::Connected) {
                uint32_t thisSeq = ++moveSeq;

                V12::ClientMove nativeMove;
                nativeMove.x = (currentInput.right ? 1.0f : 0.0f) -
                                (currentInput.left ? 1.0f : 0.0f);
                nativeMove.y = (currentInput.forward ? 1.0f : 0.0f) -
                                (currentInput.backward ? 1.0f : 0.0f);
                nativeMove.z = (currentInput.jump ? 1.0f : 0.0f) -
                                (currentInput.jet ? 1.0f : 0.0f);
                nativeMove.yaw = currentInput.lookDelta.y;
                nativeMove.pitch = currentInput.lookDelta.x;
                nativeMove.trigger[0] = currentInput.fire;
                nativeMove.trigger[1] = currentInput.altFire;
                nativeMove.trigger[2] = currentInput.reload;
                activeConn->sendNativeMove(thisSeq, nativeMove);
            }

            // Reload
            if (buttonPressed(currentInput.reload, previousReload)) {
                int32_t cw = pl->currentWeapon();
                if (cw >= 0 && cw < pl->weaponCount()) {
                    auto& weapon = const_cast<Weapon&>(pl->weapon(cw));
                    if (weapon.type >= 0 && weapon.type < gWeaponCount &&
                        weaponCanStartReload(gWeaponTable[weapon.type], weapon.ammo) &&
                        !weapon.reloading) {
                        beginWeaponReload(weapon.reloading, weapon.reloadTimer,
                                          weapon.firing, weapon.fireTimer,
                                          gWeaponTable[weapon.type].reloadTime);
                    }
                }
            }
        }

        // Death check (deaths tracked in Player::applyDamage)
        if (pl->health() <= 0 && gameState == Playing) {
            deathTimer = 0.0f;
            currentInput = {};
            w->projectiles().clear();
            setState(Dead);
        }

        // Update world (projectiles, etc.)
        w->update(simulationDt);

        // Update audio listener from camera
        auto& audio = Engine::instance().audio();
        if (audio.config().enabled) {
            Point3F camPos = freeCamActive ? freeCamPos : pl->cameraPos();
            Point3F camTarget = freeCamActive ? freeCamTarget : pl->cameraTarget();
            Point3F forward = {camTarget.x - camPos.x, camTarget.y - camPos.y, camTarget.z - camPos.z};
            float flen = std::sqrt(forward.x * forward.x + forward.y * forward.y + forward.z * forward.z);
            if (flen > 0.0001f) { forward.x /= flen; forward.y /= flen; forward.z /= flen; }
            Point3F up = {0, 1, 0};
            audio.update(camPos, pl->velocity(), forward, up, w->isUnderwater(camPos));
        }
    } else if (gameState == Dead) {
        // Spectator mode when online
        if (cfg.online && activeConn && activeConn->isConnected()) {
             // The observer owns no local actor to step, but the world
             // particles still need to age and emit on the client clock.
             if (w) w->updateParticles(simulationDt);
             auto isSpectatable = [this](int index) {
                 const GhostEntry* ghost = liveGhosts.getGhost(index);
                 if (!ghost) return false;
                  const bool sensorVisible = isClientTargetVisible(ghost->targetId);
                  return ObserverParity::isSpectatableTarget(
                      ghost->className, ghost->damageState, sensorVisible);
             };
            auto spectatableIndices = liveGhosts.getAllIndices();
            spectatableIndices.erase(
                std::remove_if(spectatableIndices.begin(), spectatableIndices.end(),
                    [&](int index) {
                        return !isSpectatable(index) ||
                               (uint32_t)index == serverPlayerGhostIndex;
                    }),
                spectatableIndices.end());
            const auto* authoredCamera = serverPlayerGhostSynced
                ? liveGhosts.getGhost(serverPlayerGhostIndex) : nullptr;
            const bool keepServerCamera = spectateGhostIndex < 0 &&
                authoredCamera && authoredCamera->hasCameraEuler;
             if (!keepServerCamera && !spectatableIndices.empty() &&
                (!liveSpectateInit ||
                 std::find(spectatableIndices.begin(), spectatableIndices.end(),
                           spectateGhostIndex) == spectatableIndices.end())) {
                // Native observers already receive the server's current target;
                // use it before falling back to stable ghost order.
                int initial = -1;
                const int control = ObserverParity::controlGhostIndex(
                    activeConn->observerControlGhost());
                if (std::find(spectatableIndices.begin(), spectatableIndices.end(),
                              control) != spectatableIndices.end())
                    initial = control;
                if (initial < 0) initial = spectatableIndices.front();
                 liveSpectateInit = true;
                 freeCamActive = false;
                 spectateGhostIndex = initial;
                 liveFollowGhostIndex = -1;
                 liveFollowCenterInit = false;
             }
            // Cycle ghosts with the observer right mouse action / R key.
            static bool prevCycle = false;
            bool cycleNow = observerCyclePressed(currentInput.reload, currentInput.altFire);
            if (cycleNow && !prevCycle) {
                if (!spectatableIndices.empty()) {
                    int cur = 0;
                    for (size_t i = 0; i < spectatableIndices.size(); i++)
                        if (spectatableIndices[i] == spectateGhostIndex) { cur = (int)i; break; }
                     cur = (cur + 1) % (int)spectatableIndices.size();
                     spectateGhostIndex = spectatableIndices[cur];
                     liveFollowGhostIndex = -1;
                     liveFollowCenterInit = false;
                }
            }
            prevCycle = cycleNow;

            // Toggle free cam
            static bool prevFree = false;
            if (currentInput.freeCam && !prevFree) {
                freeCamActive = !freeCamActive;
                if (freeCamActive) {
                    // Enter free camera from the current view. Resetting to
                    // world origin makes a live observer visibly teleport
                    // across the map when toggling the camera.
                    freeCamPos = pl->cameraPos();
                    freeCamTarget = pl->cameraTarget();
                    freeCamRot = pl->rotation();
                }
            }
            prevFree = currentInput.freeCam;

            // Free cam movement
            if (freeCamActive) {
                float pitch = freeCamRot.x, yaw = freeCamRot.z;
                pitch -= currentInput.lookDelta.x;
                if (pitch > 1.5f) pitch = 1.5f;
                if (pitch < -1.5f) pitch = -1.5f;
                yaw = freeCameraYaw(yaw, currentInput.lookDelta.y);
                freeCamRot = {pitch, 0, yaw};
                 float camSpeed = 30.0f * dt * freeCameraMoveScale(
                     currentInput.forward, currentInput.backward,
                     currentInput.left, currentInput.right,
                     currentInput.jump, currentInput.jet);
                Point3F fwd = {sinf(yaw)*cosf(pitch), sinf(pitch), cosf(yaw)*cosf(pitch)};
                Point3F right = {-cosf(yaw), 0, sinf(yaw)}; // fwd x up: screen right
                if (currentInput.forward) { freeCamPos.x += fwd.x*camSpeed; freeCamPos.y += fwd.y*camSpeed; freeCamPos.z += fwd.z*camSpeed; }
                if (currentInput.backward) { freeCamPos.x -= fwd.x*camSpeed; freeCamPos.y -= fwd.y*camSpeed; freeCamPos.z -= fwd.z*camSpeed; }
                if (currentInput.left) { freeCamPos.x -= right.x*camSpeed; freeCamPos.z -= right.z*camSpeed; }
                if (currentInput.right) { freeCamPos.x += right.x*camSpeed; freeCamPos.z += right.z*camSpeed; }
                if (currentInput.jump) freeCamPos.y += camSpeed;
                if (currentInput.jet) freeCamPos.y -= camSpeed;
                freeCamTarget = {freeCamPos.x + fwd.x, freeCamPos.y + fwd.y, freeCamPos.z + fwd.z};
            }
        } else {
            // Offline: auto-respawn after delay
            // Respawn is simulation state too.  Using wall-clock dt here made
            // offline deaths ignore the active Torque time scale while all
            // other gameplay timers honored it.
            deathTimer += simulationDt;
            if (missionRespawn && deathTimer >= DeathRespawn::RespawnDelay) {
                deathTimer = 0.0f;
                 liveSpectateInit = false;
                liveFollowGhostIndex = -1;
                liveFollowCenterInit = false;
                pl->respawn();
                // A new life starts with fresh weapon trigger edges. Keep the
                // current input held so a trigger can fire on the next tick,
                // but do not let the previous life suppress semi-auto fire.
                previousFire = false;
                previousAltFire = false;
                previousReload = false;
                setState(Playing);
            }
        }
    }
}

static Point3F demoShapeBoundsCenter(const DTSShape& shape) {
    if (!shape.hasHeaderBounds) return shape.boundsCenter();
    const Point3F& lo = shape.headerBoundsMin;
    const Point3F& hi = shape.headerBoundsMax;
    return {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
}

Vec3 Game::demoGhostRenderPosition(GhostEntry& ghost, int index) {
    const float now = demoMatchEnded ? demoMatchEndedAt : demoTime;
    advanceDemoGhostSnapshot(ghost, index, now);
    // Player::interpolateTick draws between the last two simulation ticks.
    if (ObserverParity::isPlayerClass(ghost.className) && ghost.prediction.initialized &&
        ghost.mountObject < 0) {
        const float backDelta = std::clamp(1.0f - (now - demoLastPlayerTick) / 0.032f, 0.0f, 1.0f);
        const Point3F pos = PlayerPrediction::renderPosition(ghost.prediction, backDelta);
        ghost.renderPos = {pos.x, pos.y, pos.z};
        ghost.velocity = {ghost.prediction.velocity.x, ghost.prediction.velocity.y, ghost.prediction.velocity.z};
        if (index != controlGhostIndex) {
            const float half = PlayerPrediction::renderYaw(ghost.prediction, backDelta) * 0.5f;
            ghost.renderRotation = {0.0f, 0.0f, std::sin(half), std::cos(half)};
        }
    }
    return ghost.renderPos;
}

MatrixF Game::demoGhostModel(const GhostEntry& ghost, int index, const DTSShape& shape,
                             const Vec3& pos, bool projectile) const {
    MatrixF model;
    const bool player = ObserverParity::isPlayerClass(ghost.className);
    // The recorder turns with its moves, not with the Player ghost's rotation.
    if (player && index == controlGhostIndex && demoHasOrientation && ghost.mountObject < 0) {
        const float half = renderViewYaw() * 0.5f;
        model = Math::torqueQuaternionToYUp(QuatF(0.0f, 0.0f, std::sin(half), std::cos(half)));
    } else if (ghost.hasRotation) {
        const auto& q = ghost.renderRotation;
        model = Math::torqueQuaternionToYUp(QuatF(q.x, q.y, q.z, q.w));
    } else if (projectile && projectileOrientation(ghost.velocity, model)) {
        // Projectile::prepRenderImage faces along its velocity.
    } else if (ghost.isMoving || player) {
        model.setRotationAxis({0, 1, 0}, -ghost.moveYaw);
    } else {
        model.identity();
    }
    if (shape.nativeDTS) model = model * Math::nativeDtsFrame();
    if (projectile && ghost.hasProjectileScale)
        model.setScale({ghost.projectileScale.x, ghost.projectileScale.y, ghost.projectileScale.z});
    model.setTranslation(Math::torquePointToYUp({pos.x, pos.y, pos.z}));
    return model;
}

DTSShape* Game::resolveDemoGhostShape(GhostEntry& ghost, int index) {
    // Player armor can replace the datablock without changing the ghost index.
    std::string ref = ghost.shapeName;
    if (ghost.hasDatablock && demoParser) {
        const auto& blocks = demoParser->getInitialBlock().dataBlocks;
        auto block = blocks.find((uint32_t)ghost.datablockId);
        if (block != blocks.end() && !block->second.decoded.shapeFile.empty())
            ref = normalizeShapePath(block->second.decoded.shapeFile);
    }
    const int id = ghost.hasDatablock ? ghost.datablockId : -1;
    if (ghost.shape && ghost.renderedDatablockId == id &&
        ghost.renderedSkinName == ghost.skinName && ghost.renderedShapeRef == ref)
        return ghost.shape;
    if (ghost.renderedDatablockId >= 0 && ghost.renderedDatablockId != id)
        Console::instance().printf(LogLevel::Debug,
            "Demo ghost[%d] armor datablock %d -> %d, shape '%s'",
            index, ghost.renderedDatablockId, id, ref.c_str());
    ghost.shape = getOrLoadDemoShape(ghost.className, ghost.skinName, ref);
    ghost.renderedDatablockId = id;
    ghost.renderedSkinName = ghost.skinName;
    ghost.renderedShapeRef = ref;
    ghost.skinApplied = false;
    ghost.footClip = nullptr;
    ghost.footPhase = 0.0f;
    ghost.footState = 0;
    ghost.threadAnimTime = 0.0f;
    return ghost.shape;
}

// The recorder's seat is part of the vehicle's simulation pose. Compute it
// from the same authored mount node for packet processing and camera drawing.
// In particular, packet processing must work without ever drawing a frame.
static MatrixF demoVehicleFrame(const DTSShape* shape, bool hasRotation, const Vec4& q,
                                const Vec3& position) {
    MatrixF frame = hasRotation
        ? Math::torqueQuaternionToYUp(QuatF(q.x, q.y, q.z, q.w))
        : MatrixF{};
    if (shape && shape->nativeDTS) frame = frame * Math::nativeDtsFrame();
    frame.setTranslation(Math::torquePointToYUp({position.x, position.y, position.z}));
    return frame;
}

static std::optional<MatrixF> demoVehicleSeat(const DTSShape& shape, int mountNode,
                                              bool hasRotation, const Vec4& q,
                                              const Vec3& position) {
    const int node = shape.findNode(("mount" + std::to_string(mountNode)).c_str());
    if (node < 0 || node >= static_cast<int>(shape.defaultTransforms.size())) return std::nullopt;
    return demoVehicleFrame(&shape, hasRotation, q, position) *
        shape.upOrientation() * shape.defaultTransforms[node];
}

void Game::startPanorama(const std::string& basePath, int count) {
    panoramaBase = basePath;
    panoramaIndex = 0;
    panoramaCount = std::max(0, count);
}

void Game::render(float dt) {
    if (gameState != Playing && gameState != Dead && !testShapeLoaded && !shapeViewerActive) return;

    auto& eng = Engine::instance();
    auto& r = eng.renderer();
    // SceneGraph::renderScene: the Graphics tab's visible distance slider,
    // $pref::VisibleDistanceMod clamped to 0.5..1, scales the frame's
    // visible and fog distances. The Sky's own values are restored after.
    struct VisibleDistanceScope {
        World* world = nullptr;
        float visible = 0.0f, fogDistance = 0.0f;
        ~VisibleDistanceScope() {
            if (world) { world->visibleDistance = visible; world->fog.distance = fogDistance; }
        }
    } visibleScope;
    if (w) {
        float mod = 1.0f;
        if (auto* ts = eng.script().ts()) {
            const std::string value = ts->getGlobal("$pref::VisibleDistanceMod").toString();
            if (!value.empty()) mod = (float)std::atof(value.c_str());
        }
        if (!(mod <= 1.0f)) mod = 1.0f;
        if (mod < 0.5f) mod = 0.5f;
        if (mod < 1.0f) {
            visibleScope = {w, w->visibleDistance, w->fog.distance};
            w->visibleDistance *= mod;
            w->fog.distance *= mod;
        }
    }
    if (demoParser&&r.sky) {
        const GhostEntry* skyGhost=nullptr;
        for (int index:demoParser->getGhostTracker().getAllIndices())
            if (const GhostEntry* ghost=demoParser->getGhostTracker().getGhost(index);
                ghost&&ghost->className=="Sky") { skyGhost=ghost; break; }
        if (skyGhost) {
            auto prop=[&](const char* name) -> const std::string* {
                for (const auto& [key,value]:skyGhost->sceneProps) if (key==name) return &value;
                return nullptr;
            };
            auto number=[&](const char* name,float fallback) {
                const std::string* value=prop(name);
                return value?std::strtof(value->c_str(),nullptr):fallback;
            };
            auto boolean=[&](const char* name,bool fallback) {
                const std::string* value=prop(name);
                return value?(!strcasecmp(value->c_str(),"true")||std::atof(value->c_str())!=0.0):fallback;
            };
            r.sky->cloudLayersVisible=boolean("stormCloudsOn",r.sky->cloudLayersVisible);
            r.sky->stormFogShow(boolean("stormFogOn",r.sky->fogVolumesVisible));
            const float now=static_cast<float>(gameTime());
            const float cloudState=number("stormCloudState",-1.0f);
            const float cloudDuration=number("stormCloudTime",-1.0f);
            if (cloudState>=0.0f&&(!r.sky->haveRemoteCloudStorm||r.sky->remoteCloudState!=(int)cloudState||
                                   r.sky->remoteCloudDuration!=cloudDuration)) {
                const bool visible=cloudState==1.0f?true:cloudState==2.0f?false:r.sky->cloudLayersVisible;
                r.sky->setCloudStorm(visible,std::max(0.0f,cloudDuration),now);
                r.sky->remoteCloudState=(int)cloudState;
                r.sky->remoteCloudDuration=cloudDuration;
                r.sky->haveRemoteCloudStorm=true;
            }
            const float fogTarget=number("stormFogEndPercentage",-1.0f);
            const float fogDuration=number("stormFogTime",-1.0f);
            if (fogTarget>=0.0f&&(!r.sky->haveRemoteFogStorm||r.sky->remoteFogTarget!=fogTarget||
                                  r.sky->remoteFogDuration!=fogDuration)) {
                const float current=number("stormFogPercentage",r.sky->stormFogOpacity(now));
                const float elapsed=number("stormFogElapsed",0.0f)*0.001f;
                r.sky->stormFogStart=std::clamp(current,0.0f,1.0f);
                r.sky->stormFogTarget=std::clamp(fogTarget,0.0f,1.0f);
                r.sky->stormFogDuration=std::max(0.0f,fogDuration);
                r.sky->stormFogStartTime=now-elapsed;
                r.sky->haveRemoteFogStorm=true;
                r.sky->remoteFogTarget=fogTarget;
                r.sky->remoteFogDuration=fogDuration;
            }
            r.sky->setRealFog((int32_t)number("realFog",0.0f),number("realFogMax",0.0f),
                              number("realFogMin",0.0f),number("realFogSpeed",0.0f));
        }
    }
    auto applyShapeBaseAudio = [&](GhostEntry& ghost, int ghostIndex, const Vec3& position,
                                   const std::map<uint32_t, ParsedDataBlock>& blocks) {
        auto& audio = eng.audio();
        if (viewPassActive_ || !audio.isInitialized()) return;
        for (int slot = 0; slot < 4; ++slot) {
            const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(ghostIndex)) << 3) |
                                 static_cast<uint64_t>(slot);
            const auto& state = ghost.soundThreads[slot];
            auto it = shapeBaseSoundSources.find(key);
            if (!state.valid || !state.playing || state.profileId < 0) {
                if (it != shapeBaseSoundSources.end()) {
                    audio.releaseSource(it->second);
                    shapeBaseSoundSources.erase(it);
                }
                continue;
            }
            // ShapeBase::updateAudioState stops the slot's sound and plays the
            // written profile on every SoundMask write. A slot whose source
            // was dropped (restore, remount) without a newer write resumes
            // only a looping profile; a one-shot already played.
            auto started = shapeBaseSoundRevisions.find(key);
            const bool newWrite = started == shapeBaseSoundRevisions.end() || state.revision > started->second;
            if (!newWrite) {
                if (it != shapeBaseSoundSources.end()) {
                    it->second->setPosition(Math::torquePointToYUp({position.x, position.y, position.z}));
                    continue;
                }
                auto profile = blocks.find((uint32_t)state.profileId);
                if (profile == blocks.end() || !profile->second.decoded.audioLooping) continue;
            } else {
                shapeBaseSoundRevisions[key] = state.revision;
            }
            if (it != shapeBaseSoundSources.end()) {
                audio.releaseSource(it->second);
                shapeBaseSoundSources.erase(it);
            }
            {
                auto* source = playNativeAudioProfile(audio, blocks, (uint32_t)state.profileId,
                    Math::torquePointToYUp({position.x, position.y, position.z}), false, true);
                if (!source) continue;
                it = shapeBaseSoundSources.emplace(key, source).first;
            }
            it->second->setPosition(Math::torquePointToYUp({position.x, position.y, position.z}));
        }
    };
    // ShapeBase's ShieldImpactRenderImage (retail 0x830759c): a hit on a
    // shielded object glows for shieldEffectLifetimeMS with alpha
    // (1 + t)(1 - t) x strength, t = age / life. With $pref::useOldShieldEffect
    // the shape is drawn again, grown from 1.1 to 1.3 times, in the
    // special/shieldmap texture; otherwise a textured sphere 0.8 times the
    // shape's radius (times shieldEffectScale) shimmers around it, added on.
    auto drawShieldImpact = [&](int ghostIndex,const GhostEntry& ghost,const MatrixF& model,
                                DTSShape& shape,float now,const V12::DecodedDataBlock* data,
                                const std::function<void()>& redraw) {
        if (!ghost.hasShield||!ghost.shieldRevision) return;
        auto& effect=shieldImpactRenderStates[ghostIndex];
        if (effect.revision!=ghost.shieldRevision) {
            effect.revision=ghost.shieldRevision;
            effect.startTime=now;
        }
        const float lifetime=std::max(0.001f,(data?data->shieldEffectLifetimeMS:300)*0.001f);
        const float age=now-effect.startTime;
        if (age<0.0f||age>=lifetime) return;
        const float t=age/lifetime;
        const float alpha=std::min(1.0f,(1.0f+t)*(1.0f-t)*std::max(0.0f,ghost.shieldLevel));
        if (!(alpha>0.0f)) return;
        Texture* shieldMap=r.loadTexture("textures/special/shieldmap.png");
        if (!shieldMap||!shieldMap->loaded) return;
        bool oldEffect=false;
        if (auto* ts=Engine::instance().script().ts())
            oldEffect=ts->getGlobal("$pref::useOldShieldEffect").toBool();
        const MatrixF shapeModel=model*shape.upOrientation();
        if (oldEffect) {
            const float grow=1.1f+0.2f*t;
            MatrixF scaled=shapeModel;
            for (int row=0;row<3;++row)
                for (int col=0;col<3;++col) scaled.m[row][col]*=grow;
            r.setModel(scaled);
            Texture* const savedOverride=shape.cloakTextureOverride;
            const float savedAlpha=shape.alphaScale;
            shape.cloakTextureOverride=shieldMap;
            shape.alphaScale=alpha;
            redraw();
            shape.cloakTextureOverride=savedOverride;
            shape.alphaScale=savedAlpha;
            r.setModel(shapeModel);
            return;
        }
        // The effect's sphere: rings of the unit sphere; texture coordinates
        // twice the base mapping, shimmered by sin waves that drift with age.
        constexpr int rings=8,segments=16;
        const std::array<float,3> scale=data?data->shieldEffectScale:std::array<float,3>{1.0f,1.0f,1.0f};
        const float radius=std::max(0.2f,shape.boundsRadius())*0.8f;
        const Point3F center=shape.boundsCenter();
        const float drift=age*0.2f,phase=age*6.0f;
        auto vertex=[&](int ring,int seg,Point3F& out,float uv[2]) {
            const float theta=Math::PI*(float)ring/rings,phi=2.0f*Math::PI*(float)seg/segments;
            const Point3F unit{std::sin(theta)*std::cos(phi),std::sin(theta)*std::sin(phi),std::cos(theta)};
            out=shapeModel.transform({center.x+unit.x*radius*scale[0],center.y+unit.y*radius*scale[1],
                                      center.z+unit.z*radius*scale[2]});
            const float u=(float)seg/segments,v=(float)ring/rings;
            uv[0]=2.0f*(u+drift+0.02f*std::sin(62.831853f*u+phase));
            uv[1]=2.0f*(v+drift+0.02f*std::sin(62.831853f*v+phase));
        };
        const ColorF colors[3]={{1,1,1,alpha},{1,1,1,alpha},{1,1,1,alpha}};
        for (int ring=0;ring<rings;++ring)
            for (int seg=0;seg<segments;++seg) {
                Point3F a,b,c,d;
                float ua[2],ub[2],uc[2],ud[2];
                vertex(ring,seg,a,ua);
                vertex(ring,seg+1,b,ub);
                vertex(ring+1,seg+1,c,uc);
                vertex(ring+1,seg,d,ud);
                const Point3F first[3]={a,b,c},second[3]={a,c,d};
                const float firstUV[3][2]={{ua[0],ua[1]},{ub[0],ub[1]},{uc[0],uc[1]}};
                const float secondUV[3][2]={{ua[0],ua[1]},{uc[0],uc[1]},{ud[0],ud[1]}};
                r.drawTexturedTriangle(first,firstUV,colors,shieldMap->id,true);
                r.drawTexturedTriangle(second,secondUV,colors,shieldMap->id,true);
            }
    };
    r.beginFrame({0.3f, 0.5f, 0.8f, 1.0f});
    DTSShape::advanceCloakShift();

    // The observer camera runs before the model pass. A vehicle sampled here
    // must not be interpolated again when the model and its seats are drawn.
    std::array<bool, T2Demo::MaxGhostCount> livePoseSampled{};
    auto sampleLivePose = [&](GhostEntry& ghost, int idx) -> Vec3 {
        auto* g = &ghost;
        if (idx < 0 || idx >= static_cast<int>(livePoseSampled.size()) || livePoseSampled[idx])
            return g->hasRendered ? g->renderPos : g->position;
        livePoseSampled[idx] = true;
        const Vec3 p = g->position;
        if (!g->hasRendered) {
            g->renderPos = p;
            g->renderRotation = g->rotation;
            g->prevPosition = p;
            g->hasRendered = true;
        } else {
            float lerpFactor = 1.0f - expf(-12.0f * dt);
            g->renderPos.x += (p.x - g->renderPos.x) * lerpFactor;
            g->renderPos.y += (p.y - g->renderPos.y) * lerpFactor;
            g->renderPos.z += (p.z - g->renderPos.z) * lerpFactor;

            // Interpolate rotation
            if (g->hasRotation) {
                Vec4 target = g->rotation;
                float dot = g->renderRotation.x * target.x +
                            g->renderRotation.y * target.y +
                            g->renderRotation.z * target.z +
                            g->renderRotation.w * target.w;
                if (dot < 0) { target.x = -target.x; target.y = -target.y; target.z = -target.z; target.w = -target.w; }
                g->renderRotation.x += (target.x - g->renderRotation.x) * lerpFactor;
                g->renderRotation.y += (target.y - g->renderRotation.y) * lerpFactor;
                g->renderRotation.z += (target.z - g->renderRotation.z) * lerpFactor;
                g->renderRotation.w += (target.w - g->renderRotation.w) * lerpFactor;
                float invLen = 1.0f / sqrtf(g->renderRotation.x * g->renderRotation.x +
                                             g->renderRotation.y * g->renderRotation.y +
                                             g->renderRotation.z * g->renderRotation.z +
                                             g->renderRotation.w * g->renderRotation.w);
                g->renderRotation.x *= invLen; g->renderRotation.y *= invLen;
                g->renderRotation.z *= invLen; g->renderRotation.w *= invLen;
            }
        }
        return g->renderPos;
    };
    const auto demoMountedSeat = [&](const GhostTracker& tracker, const GhostEntry& rider) -> std::optional<MatrixF> {
        if (rider.mountObject < 0 || rider.mountNode < 0 || rider.mountNode >= 32) return std::nullopt;
        const auto* parent = tracker.getGhost(rider.mountObject);
        if (!parent || !parent->hasPosition || !ObserverParity::isVehicleClass(parent->className))
            return std::nullopt;
        auto& vehicle = *const_cast<GhostEntry*>(parent);
        const Vec3 at = demoGhostRenderPosition(vehicle, rider.mountObject);
        if (const auto* shape = resolveDemoGhostShape(vehicle, rider.mountObject))
            return demoVehicleSeat(*shape, rider.mountNode, vehicle.hasRotation, vehicle.renderRotation, at);
        return std::nullopt;
    };
    const auto liveMountedSeat = [&](const GhostEntry& rider) -> std::optional<MatrixF> {
        if (rider.mountObject < 0 || rider.mountNode < 0 || rider.mountNode >= 32) return std::nullopt;
        auto* vehicle = liveGhosts.getMutableGhost(rider.mountObject);
        if (!vehicle || !vehicle->hasPosition || !ObserverParity::isVehicleClass(vehicle->className))
            return std::nullopt;
        const Vec3 at = sampleLivePose(*vehicle, rider.mountObject);
        if (!vehicle->shape) vehicle->shape = getOrLoadDemoShape(vehicle->className, vehicle->skinName, vehicle->shapeName);
        if (vehicle->shape)
            return demoVehicleSeat(*vehicle->shape, rider.mountNode, vehicle->hasRotation, vehicle->renderRotation, at);
        return std::nullopt;
    };

    Point3F camPos, camTarget;
    bool cameraCoordinatesConverted = false;
    const GhostTracker* cameraDemoGhosts = demoPlaying && demoParser
        ? (demoMatchEnded ? &demoEndedGhosts : &demoParser->getGhostTracker()) : nullptr;
    const GhostEntry* observed = cameraDemoGhosts && demoObserveGhost >= 0
        ? cameraDemoGhosts->getGhost(demoObserveGhost) : nullptr;
    const auto observedSeat = observed ? demoMountedSeat(*cameraDemoGhosts, *observed) : std::nullopt;
    static const bool traceObserverSeat = std::getenv("TORCH_OBSERVER_SEAT_TRACE") != nullptr;
    std::optional<MatrixF> tracedCameraSeat;
    int tracedRider = -1;
    auto traceSeat = [&](int rider, const MatrixF& seat) {
        if (traceObserverSeat) {
            tracedCameraSeat = seat;
            tracedRider = rider;
        }
    };
    if (observed && (observedSeat || ObserverParity::isPositionReady(observed->hasPosition))) {
        if (observedSeat) traceSeat(demoObserveGhost, *observedSeat);
        // Torque space, converted below with the other demo cameras.
        const Vec3 p = observedSeat
            ? Vec3{observedSeat->m[0][3], -observedSeat->m[2][3], observedSeat->m[1][3]}
            : demoGhostRenderPosition(*const_cast<GhostEntry*>(observed), demoObserveGhost);
        const float yaw = observed->bodyYaw;
        camPos = {p.x - sinf(yaw) * demoObserveDistance, p.y - cosf(yaw) * demoObserveDistance,
                  p.z + demoObserveHeight};
        camTarget = {p.x, p.y, p.z + 1.2f};
    } else if (freeCamActive) {
        camPos = freeCamPos;
        camTarget = freeCamTarget;
    } else if (cfg.online && gameState == Dead && !demoPlaying && activeConn && activeConn->isConnected()) {
        const auto* authoredCamera = serverPlayerGhostSynced
            ? liveGhosts.getGhost(serverPlayerGhostIndex) : nullptr;
        const auto* followed = liveGhosts.getGhost(spectateGhostIndex);
        const auto seat = followed ? liveMountedSeat(*followed) : std::nullopt;
        const bool followingVehicle = followed && followed->hasPosition && ObserverParity::isVehicleClass(followed->className);
        if (followed && (seat || followed->hasPosition)) {
            const Vec3 pos = seat ? Vec3{seat->m[0][3], -seat->m[2][3], seat->m[1][3]}
                : followingVehicle ? sampleLivePose(*const_cast<GhostEntry*>(followed), spectateGhostIndex)
                : followed->position;
            const Point3F targetPos{pos.x, pos.y, pos.z};
            if (seat || followingVehicle || liveFollowGhostIndex != spectateGhostIndex || !liveFollowCenterInit) {
                liveFollowGhostIndex = spectateGhostIndex;
                liveFollowCenter = targetPos;
                liveFollowCenterInit = true;
            }
            const float alpha = 1.0f - std::exp(-10.0f * std::max(dt, 0.0f));
            liveFollowCenter.x += (targetPos.x - liveFollowCenter.x) * alpha;
            liveFollowCenter.y += (targetPos.y - liveFollowCenter.y) * alpha;
            liveFollowCenter.z += (targetPos.z - liveFollowCenter.z) * alpha;
            const auto& p = liveFollowCenter;
            camPos = Math::torquePointToYUp({p.x, p.y - 6.0f, p.z + 4.0f});
            camTarget = Math::torquePointToYUp({p.x, p.y, p.z + 2.0f});
        } else if (authoredCamera && authoredCamera->hasPosition && authoredCamera->hasCameraEuler) {
            if (legacyObserverBlendGhost != static_cast<int>(serverPlayerGhostIndex)) {
                legacyObserverBlend.reset();
                legacyObserverBlendGhost = serverPlayerGhostIndex;
            }
            const auto& p = authoredCamera->position;
            const auto pose = legacyObserverBlend.sample({{p.x,p.y,p.z},
                authoredCamera->cameraEuler.z,authoredCamera->cameraEuler.x},dt,0.064f);
            const Vec3 fwd = T2Demo::cameraDirectionFromYawPitch(pose.yaw,pose.pitch);
            camPos = Math::torquePointToYUp(pose.position);
            const auto forward = Math::torquePointToYUp({fwd.x, fwd.y, fwd.z});
            if (liveCameraOrbit && !liveCameraOrbit->observeThrough && w) {
                const auto& orbit = *liveCameraOrbit;
                std::optional<Point3F> center;
                if (!orbit.target) {
                    center = Math::torquePointToYUp({orbit.point.x, orbit.point.y, orbit.point.z});
                } else if (auto* pivot = liveGhosts.getMutableGhost(*orbit.target)) {
                    const auto pivotSeat = liveMountedSeat(*pivot);
                    if (pivotSeat || pivot->hasPosition) {
                        const Vec3 at = pivotSeat ? Vec3{pivotSeat->m[0][3], -pivotSeat->m[2][3], pivotSeat->m[1][3]}
                            : sampleLivePose(*pivot, *orbit.target);
                        const Point3F pivotPos = Math::torquePointToYUp({at.x, at.y, at.z});
                        center = pivotPos;
                        if (pivot->shape && pivot->shape->loaded) {
                            // Same local bounds and model frame as the live draw.
                            const auto& shape = *pivot->shape;
                            Point3F local = shape.boundsCenter();
                            if (shape.hasHeaderBounds)
                                local = {(shape.headerBoundsMin.x + shape.headerBoundsMax.x) * 0.5f,
                                         (shape.headerBoundsMin.y + shape.headerBoundsMax.y) * 0.5f,
                                         (shape.headerBoundsMin.z + shape.headerBoundsMax.z) * 0.5f};
                            MatrixF model;
                            if (pivot->hasRotation) {
                                const auto& q = pivot->hasRendered ? pivot->renderRotation : pivot->rotation;
                                model = Math::torqueQuaternionToYUp(QuatF(q.x, q.y, q.z, q.w));
                            }
                            if (shape.nativeDTS) model = model * Math::nativeDtsFrame();
                            model.setTranslation(pivotPos);
                            center = ((pivotSeat ? *pivotSeat : model) * shape.upOrientation()).transform(local);
                        } else if (ObserverParity::isPlayerClass(pivot->className)) {
                            center->y += 1.0f;
                        }
                    }
                }
                if (!center && orbit.target && std::getenv("TORCH_LIVE_ORBIT_TRACE")) {
                    const auto* pivot = liveGhosts.getGhost(*orbit.target);
                    fprintf(stderr, "LIVE_ORBIT_WAIT target=%d ghost=%d position=%d\n",
                            int(*orbit.target), int(pivot != nullptr), int(pivot && pivot->hasPosition));
                }
                if (center) {
                    bool blocked = false;
                    const float eye = observerEyeClearance(*w, *center, forward,
                        orbit.minimum, orbit.maximum, &blocked);
                    camPos = {center->x - forward.x * eye, center->y - forward.y * eye, center->z - forward.z * eye};
                    if (std::getenv("TORCH_LIVE_ORBIT_TRACE"))
                        fprintf(stderr, "LIVE_ORBIT target=%d min=%.3f max=%.3f current=%.3f eye=%.3f blocked=%d center=%.3f,%.3f,%.3f\n",
                            orbit.target ? int(*orbit.target) : -1, orbit.minimum, orbit.maximum,
                            orbit.current, eye, int(blocked), center->x, center->y, center->z);
                }
            }
            camTarget = {camPos.x + forward.x, camPos.y + forward.y, camPos.z + forward.z};
        } else {
            camPos = {0, 10, 0};
            camTarget = {0, 10, -1};
        }
    } else if (demoPlaying && (demoHasPos || demoFirstPersonCam)) {
        // Orbit camera for spectator mode
        if (demoFirstPersonCam) {
            if (demoHasPos && demoAuthoredCamera) {
                const bool livePoseReady = demoLive && liveObserverPose.ready();
                static const bool traceLiveObserver = std::getenv("TORCH_OBSERVER_CAMERA_TRACE")!=nullptr;
                static const bool observerBaseline = std::getenv("TORCH_OBSERVER_CAMERA_BASELINE")!=nullptr;
                const ObserverCamera::Pose pose = livePoseReady && !observerBaseline
                    ? liveObserverPose.sample(dt)
                    : ObserverCamera::Pose{renderCameraPos(), renderViewYaw(), renderViewPitch()};
                if (livePoseReady && traceLiveObserver)
                    fprintf(stderr,"OBSERVER_CAMERA time=%.5f mode=%d pos=%.5f,%.5f,%.5f yaw=%.6f pitch=%.6f\n",
                            demoTime,demoCameraMode,pose.position.x,pose.position.y,pose.position.z,pose.yaw,pose.pitch);
                camPos = pose.position;
                camTarget = demoCameraTarget;
                // Camera::interpolateTick: orbit modes centre on the orbit
                // object's render world box (or the orbit point), turn by
                // mRot and pull back per validateEyePoint.
                const Vec3 forwardT = T2Demo::cameraDirectionFromYawPitch(pose.yaw, pose.pitch);
                const Point3F forward = Math::torquePointToYUp({forwardT.x, forwardT.y, forwardT.z});
                const Point3F* center = nullptr;
                Point3F orbitCenter;
                if (demoCameraMode == T2Demo::CameraOrbitObject) {
                    const auto& tracker = demoMatchEnded ? demoEndedGhosts : demoParser->getGhostTracker();
                    if (const auto* target = tracker.getGhost(demoOrbitGhost); target) {
                        const auto targetSeat = demoMountedSeat(tracker, *target);
                        if (targetSeat || ObserverParity::isPositionReady(target->hasPosition)) {
                            auto box = demoBoxCenters.find(demoOrbitGhost);
                            const bool currentBox = box != demoBoxCenters.end() &&
                                                    box->second.lifetime == target->lifetime;
                            if (targetSeat) {
                                auto& rider = *const_cast<GhostEntry*>(target);
                                if (const auto* shape = resolveDemoGhostShape(rider, demoOrbitGhost))
                                    orbitCenter = (*targetSeat * shape->upOrientation()).transform(demoShapeBoundsCenter(*shape));
                                else
                                    orbitCenter = targetSeat->transform({0.0f, 1.0f, 0.0f});
                            } else if (ObserverParity::isVehicleClass(target->className)) {
                                auto& vehicle = *const_cast<GhostEntry*>(target);
                                const Vec3 at = demoGhostRenderPosition(vehicle, demoOrbitGhost);
                                if (const auto* shape = resolveDemoGhostShape(vehicle, demoOrbitGhost)) {
                                    const MatrixF model = demoGhostModel(vehicle, demoOrbitGhost, *shape, at, false);
                                    orbitCenter = (model * shape->upOrientation()).transform(demoShapeBoundsCenter(*shape));
                                } else {
                                    orbitCenter = Math::torquePointToYUp({at.x, at.y, at.z});
                                }
                            } else if (ObserverParity::isPlayerClass(target->className) && target->mountObject < 0) {
                                // Use the same pose and bounds as this frame's draw. An index can
                                // refer to a box from the future after seek, and even a fresh cached
                                // box does not yet exist on the first frame after that seek.
                                auto& player = *const_cast<GhostEntry*>(target);
                                const Vec3 pos = demoGhostRenderPosition(player, demoOrbitGhost);
                                if (const DTSShape* shape = resolveDemoGhostShape(player, demoOrbitGhost)) {
                                    const MatrixF model = demoGhostModel(player, demoOrbitGhost, *shape, pos, false);
                                    orbitCenter = (model * shape->upOrientation()).transform(demoShapeBoundsCenter(*shape));
                                } else {
                                    orbitCenter = Math::torquePointToYUp({pos.x, pos.y, pos.z + 1.0f});
                                }
                            } else if (currentBox) {
                                orbitCenter = box->second.center;
                            } else {
                                // Mounted and other targets without a box yet still get pull-back.
                                const Vec3& pos = target->position;
                                orbitCenter = Math::torquePointToYUp({pos.x, pos.y, pos.z + 1.0f});
                            }
                            center = &orbitCenter;
                        }
                    }
                } else if (demoCameraMode == T2Demo::CameraOrbitPoint) {
                    orbitCenter = Math::torquePointToYUp(demoOrbitPoint);
                    center = &orbitCenter;
                }
                if (center && w) {
                    const float eyeDistance = observerEyeClearance(
                        *w, *center, forward, demoOrbitMinDist, demoOrbitMaxDist);
                    camPos = {center->x - forward.x * eyeDistance, center->y - forward.y * eyeDistance,
                              center->z - forward.z * eyeDistance};
                } else {
                    camPos = Math::torquePointToYUp(pose.position);
                }
                if (const char* trace = std::getenv("TORCH_DEMO_ORBIT_TRACE");
                    trace && demoBlocksDone == std::atoi(trace) && demoCameraMode == T2Demo::CameraOrbitObject) {
                    const auto* g = demoParser->getGhostTracker().getGhost(demoOrbitGhost);
                    fprintf(stderr, "DEMO_ORBIT block=%d target=%d life=%llu pos=%.4f,%.4f,%.4f center=%.4f,%.4f,%.4f camera=%.4f,%.4f,%.4f\n",
                            demoBlocksDone, demoOrbitGhost, (unsigned long long)(g ? g->lifetime : 0),
                            g ? g->position.x : 0, g ? g->position.y : 0, g ? g->position.z : 0,
                            center ? center->x : 0, center ? center->y : 0, center ? center->z : 0,
                            camPos.x, camPos.y, camPos.z);
                }
                camTarget = {camPos.x + forward.x * 10.0f, camPos.y + forward.y * 10.0f,
                             camPos.z + forward.z * 10.0f};
                cameraCoordinatesConverted = true;
                // A Camera's eye is its own (interpolated) transform.
                controlEye = {true, {camPos.x, -camPos.z, camPos.y}, {forwardT.x, forwardT.y, forwardT.z}};
            } else {
                camPos = pl ? pl->cameraPos() : Point3F{0, 6, 0};
                camTarget = pl ? pl->cameraTarget() : Point3F{0, 6, 1};
                bool cameraGhostUsed = false;
            // First-person camera: position at spectated ghost's eye level, look in facing direction
            int fpIdx = (spectateGhostIndex >= 0) ? spectateGhostIndex : controlGhostIndex;
            if (fpIdx >= 0 && demoParser) {
                const GhostEntry* g = cameraDemoGhosts ? cameraDemoGhosts->getGhost(fpIdx) : nullptr;
                const auto mountedSeat = g ? demoMountedSeat(*cameraDemoGhosts, *g) : std::nullopt;
                if (g && (mountedSeat || ObserverParity::isPositionReady(g->hasPosition))) {
                    if (mountedSeat) traceSeat(fpIdx, *mountedSeat);
                    const Vec3& position = g->hasRendered ? g->renderPos : g->position;
                    if (ghostClassIs(g->className, "Camera") && g->hasCameraEuler) {
                        const float pitch = g->cameraEuler.x;
                        const float yaw = g->cameraEuler.z;
                        // Torque space (z up): forward from yaw about z, pitch down.
                        camPos = {position.x, position.y, position.z};
                        camTarget = {position.x + std::sin(yaw) * std::cos(pitch) * 10.0f,
                                     position.y + std::cos(yaw) * std::cos(pitch) * 10.0f,
                                     position.z - std::sin(pitch) * 10.0f};
                        cameraGhostUsed = true;
                        if (fpIdx == controlGhostIndex && spectateGhostIndex < 0)
                            controlEye = {true, camPos, {std::sin(yaw) * std::cos(pitch), std::cos(yaw) * std::cos(pitch),
                                                         -std::sin(pitch)}};
                    } else if (demoLive && fpIdx == controlGhostIndex && g->hasTurretAim &&
                               isTurretGhostClass(g->className)) {
                        const auto& blocks = demoParser->getInitialBlock().dataBlocks;
                        const auto db = blocks.find(g->datablockId);
                        const auto* data = db == blocks.end() ? nullptr : &db->second.decoded;
                        const float lo = data ? data->turretThetaMin : 45.0f;
                        const float hi = data ? data->turretThetaMax : 135.0f;
                        const auto local = ObserverParity::turretDirection(
                            data ? data->turretPrimaryAxis : 2, Math::DEG2RAD(g->turretPhi*360.0f),
                            Math::DEG2RAD(lo+(hi-lo)*g->turretTheta));
                        const MatrixF rotation = g->hasRotation ? Math::torqueQuaternionMatrix(
                            QuatF(g->rotation.x,g->rotation.y,g->rotation.z,g->rotation.w)) : MatrixF{};
                        const Point3F aim=rotation.transformNormal({local[0],local[1],local[2]});
                        camPos = {position.x,position.y,position.z+1.4f};
                        if (g->shape) {
                            int eye = g->shape->findNode("eye");
                            if (eye < 0) eye = g->shape->findNode("mount0");
                            if (eye >= 0 && eye < (int)g->shape->defaultTransforms.size()) {
                                const auto mount = demoVehicleFrame(g->shape,g->hasRotation,g->rotation,position) *
                                    g->shape->upOrientation() * g->shape->defaultTransforms[eye];
                                const Point3F p = mount.transform({0,0,0});
                                camPos = {p.x,-p.z,p.y};
                            }
                        }
                        // Move out of the mount housing so the optic sees the world.
                        camPos = {camPos.x+aim.x*.55f,camPos.y+aim.y*.55f,camPos.z+aim.z*.55f};
                        camTarget = {camPos.x+aim.x*10.0f,camPos.y+aim.y*10.0f,camPos.z+aim.z*10.0f};
                        cameraGhostUsed = true;
                        controlEye = {true,camPos,aim};
                        if (getenv("TORCH_DEMO_CONTROL_TRACE"))
                            Console::instance().printf(LogLevel::Info,"Live turret optic ghost=%d aim=(%.3f %.3f %.3f)",fpIdx,aim.x,aim.y,aim.z);
                    } else {
                        // The player's eye (t2-mapper DEFAULT_EYE_HEIGHT) looking along
                        // body yaw + head yaw and head pitch.
                        float maxLookAngle = 0.0f;
                        if (g->hasDatablock) {
                            const auto& blocks = demoParser->getInitialBlock().dataBlocks;
                            auto data = blocks.find((uint32_t)g->datablockId);
                            if (data != blocks.end()) maxLookAngle = data->second.decoded.playerMaxLookAngle;
                        }
                        Point3F aim = playerAimDirection(g->bodyYaw, g->headYaw, g->headPitch, maxLookAngle);
                        std::optional<MatrixF> recorderSeat = mountedSeat;
                        if (!recorderSeat && fpIdx == controlGhostIndex && spectateGhostIndex < 0 &&
                            g->mountObject >= 0 && g->mountNode >= 0 && g->mountNode < 32) {
                            const auto* vehicle = cameraDemoGhosts->getGhost(g->mountObject);
                            if (vehicle && vehicle->hasPosition && ObserverParity::isVehicleClass(vehicle->className))
                                recorderSeat = demoVehicleFrame(vehicle->shape, vehicle->hasRotation,
                                                                vehicle->renderRotation, vehicle->renderPos);
                        }
                        // The recorder's own view comes from its moves, not ghost updates.
                        if (fpIdx == controlGhostIndex && spectateGhostIndex < 0 && demoHasOrientation) {
                            // Player::getRenderEyeTransform: the render
                            // transform (the seat's mount frame when mounted)
                            // turned by mHead.z then mHead.x.
                            const auto frame = demoShapeFrames.find(fpIdx);
                            if (recorderSeat || (g->mountObject >= 0 && frame != demoShapeFrames.end())) {
                                const Vec3 local = T2Demo::cameraDirectionFromYawPitch(renderHeadZ(), renderViewPitch());
                                const MatrixF eyeFrame = recorderSeat
                                    ? *recorderSeat * (g->shape ? g->shape->upOrientation() : MatrixF{})
                                    : frame->second;
                                // The DTS loader's local frame is Torque's with y and z swapped.
                                const Point3F world = eyeFrame.transformNormal({local.x, local.z, local.y});
                                const float len = std::sqrt(world.x * world.x + world.y * world.y + world.z * world.z);
                                if (len > 1e-6f) aim = {world.x / len, -world.z / len, world.y / len};
                            } else {
                                const Vec3 view = T2Demo::cameraDirectionFromYawPitch(renderViewYaw() + renderHeadZ(),
                                                                                      renderViewPitch());
                                aim = {view.x, view.y, view.z};
                            }
                        }
                        // The animated eye node (as last drawn), else the
                        // default eye height.
                        camPos = {position.x, position.y, position.z + 2.1f};
                        if (auto eyeIt = demoEyePositions.find(fpIdx); eyeIt != demoEyePositions.end()) {
                            camPos = {eyeIt->second.x, -eyeIt->second.z, eyeIt->second.y};
                            // Player::getRenderEyeTransform reads this frame's
                            // render transform. The eye was posed with the body
                            // as last drawn, so carry it onto the body as it is
                            // drawn this frame (Player::interpolateTick).
                            const auto frame = demoShapeFrames.find(fpIdx);
                            if (fpIdx == controlGhostIndex && spectateGhostIndex < 0 && demoHasOrientation &&
                                g->mountObject < 0 && g->prediction.initialized && g->shape &&
                                frame != demoShapeFrames.end()) {
                                const float now = demoMatchEnded ? demoMatchEndedAt : demoTime;
                                const float backDelta =
                                    std::clamp(1.0f - (now - demoLastPlayerTick) / 0.032f, 0.0f, 1.0f);
                                const Point3F body = PlayerPrediction::renderPosition(g->prediction, backDelta);
                                const float half = renderViewYaw() * 0.5f;
                                MatrixF model = Math::torqueQuaternionToYUp(
                                    QuatF(0.0f, 0.0f, std::sin(half), std::cos(half)));
                                if (g->shape->nativeDTS) model = model * Math::nativeDtsFrame();
                                model.setTranslation(Math::torquePointToYUp(body));
                                const Point3F eye = (model * g->shape->upOrientation())
                                    .transform(frame->second.inverse().transform(eyeIt->second));
                                camPos = {eye.x, -eye.z, eye.y};
                            }
                        }
                        if (recorderSeat) {
                            // The controlled vehicle receives poses even when
                            // the pilot is culled. Use the current mount frame
                            // for the local eye in live play as well as playback.
                            Point3F localEye{0.0f, 1.7f, 0.0f};
                            if (auto oldFrame = demoShapeFrames.find(fpIdx);
                                oldFrame != demoShapeFrames.end() && demoEyePositions.count(fpIdx)) {
                                localEye = oldFrame->second.inverse().transform(demoEyePositions.at(fpIdx));
                            } else if (g->shape) {
                                const int node = g->shape->findNode("eye");
                                if (node >= 0 && node < static_cast<int>(g->shape->defaultTransforms.size()))
                                    localEye = g->shape->defaultTransforms[node].transform({0.0f, 0.0f, 0.0f});
                            }
                            const MatrixF eyeFrame = *recorderSeat * (g->shape ? g->shape->upOrientation() : MatrixF{});
                            const Point3F eye = eyeFrame.transform(localEye);
                            camPos = {eye.x, -eye.z, eye.y};
                            if (fpIdx == controlGhostIndex && spectateGhostIndex < 0 && getenv("TORCH_DEMO_CONTROL_TRACE"))
                                Console::instance().printf(LogLevel::Info,
                                    demoLive ? "Live cockpit eye at %.3fs: (%.2f %.2f %.2f)"
                                             : "Recorder cockpit eye at %.3fs: (%.2f %.2f %.2f)",
                                    demoTime, camPos.x, camPos.y, camPos.z);
                        }
                        camTarget = {camPos.x + aim.x * 10.0f, camPos.y + aim.y * 10.0f, camPos.z + aim.z * 10.0f};
                        cameraGhostUsed = true;
                        // The control object's eye (getEyeTransform), before
                        // any third-person camera offset.
                        if (fpIdx == controlGhostIndex && spectateGhostIndex < 0)
                            controlEye = {true, camPos, aim};
                        // ShapeBase::getCameraTransform at camera position 1
                        // (third person): (cameraMaxDist - cameraMinDist)
                        // behind the camera node along the eye's forward, cut
                        // short by a ray (collision.t less a tenth of the
                        // approach), all the way back to the eye at zero.
                        const auto camNode = demoCamPositions.find(fpIdx);
                        if (!demoRecordedFirstPerson && fpIdx == controlGhostIndex && spectateGhostIndex < 0 &&
                            g->mountObject < 0 && camNode != demoCamPositions.end() && w) {
                            float minDist = 0.2f, maxDist = 0.0f;
                            if (g->hasDatablock) {
                                const auto& blocks = demoParser->getInitialBlock().dataBlocks;
                                auto data = blocks.find((uint32_t)g->datablockId);
                                if (data != blocks.end()) {
                                    minDist = data->second.decoded.cameraMinDist;
                                    maxDist = data->second.decoded.cameraMaxDist;
                                }
                            }
                            // ShapeBaseData::preload: at least half the shape's y extent.
                            if (g->shape && g->shape->hasHeaderBounds)
                                maxDist = std::max(maxDist, (g->shape->headerBoundsMax.y - g->shape->headerBoundsMin.y) * 0.5f);
                            const Point3F eyeYUp = Math::torquePointToYUp(camPos);
                            const Point3F forward = Math::torquePointToYUp(aim);
                            const float back = maxDist - minDist;
                            const Point3F vec{-forward.x * back, -forward.y * back, -forward.z * back};
                            const Point3F sp = camNode->second;
                            Point3F ep{sp.x + vec.x, sp.y + vec.y, sp.z + vec.z};
                            ProjectilePhysics::RayHit hit;
                            if (back > 0.0f && castStaticRay(*w, sp, ep, hit)) {
                                const float adj = (-(vec.x * hit.normal.x + vec.y * hit.normal.y + vec.z * hit.normal.z) /
                                                   back) * 0.1f;
                                const float newPos = std::max(0.0f, hit.t - adj);
                                ep = newPos == 0.0f ? eyeYUp
                                     : Point3F{sp.x + vec.x * newPos, sp.y + vec.y * newPos, sp.z + vec.z * newPos};
                            }
                            camPos = ep;
                            camTarget = {ep.x + forward.x * 10.0f, ep.y + forward.y * 10.0f, ep.z + forward.z * 10.0f};
                            cameraCoordinatesConverted = true;
                        }
                    }
                }
            }
                if (!cameraGhostUsed && w && !w->observerCameras().empty()) {
                const auto& observer = w->observerCameras().front();
                camPos = Math::torquePointToYUp(observer.pos);
                const Point3F forward = Math::torqueCameraForwardToYUp(
                    observer.axis, Math::DEG2RAD(observer.angleDeg));
                camTarget = {camPos.x + forward.x * 10.0f,
                             camPos.y + forward.y * 10.0f,
                             camPos.z + forward.z * 10.0f};
                cameraCoordinatesConverted = true;
                }
            }
        } else if (T2Demo::shouldUseOrbitCamera(demoPlaying, demoOrbitCam)) {
            Point3F targetPos = demoCameraPos;
            // If spectating a specific ghost, track its position
            if (spectateGhostIndex >= 0 && demoParser) {
                const GhostEntry* g = demoParser->getGhostTracker().getGhost(spectateGhostIndex);
                if (g && ObserverParity::isPositionReady(g->hasPosition))
                    targetPos = {g->position.x, g->position.y, g->position.z};
            }
            // Initialize orbit center from target position
            if (!orbitCenterInit) {
                orbitCenter = targetPos;
                orbitCenterInit = true;
            }
            // Smoothly track the target
            float trackSpeed = 0.02f;
            orbitCenter.x += (targetPos.x - orbitCenter.x) * trackSpeed;
            orbitCenter.y += (targetPos.y + 20.0f - orbitCenter.y) * trackSpeed;
            orbitCenter.z += (targetPos.z - orbitCenter.z) * trackSpeed;
            float rad = orbitAngle * (3.14159f / 180.0f);
            camPos.x = orbitCenter.x + sinf(rad) * orbitDistance;
            camPos.z = orbitCenter.z + cosf(rad) * orbitDistance;
            camPos.y = orbitCenter.y + orbitHeight;
            camTarget = orbitCenter;
            camTarget.y += 10.0f; // look slightly above center
        } else if (demoMoveBlend < 1.0f) {
            float t = demoMoveBlend;
            camPos.x = demoPrevCameraPos.x + (demoCameraPos.x - demoPrevCameraPos.x) * t;
            camPos.y = demoPrevCameraPos.y + (demoCameraPos.y - demoPrevCameraPos.y) * t;
            camPos.z = demoPrevCameraPos.z + (demoCameraPos.z - demoPrevCameraPos.z) * t;
            camTarget.x = demoPrevCameraTarget.x + (demoCameraTarget.x - demoPrevCameraTarget.x) * t;
            camTarget.y = demoPrevCameraTarget.y + (demoCameraTarget.y - demoPrevCameraTarget.y) * t;
            camTarget.z = demoPrevCameraTarget.z + (demoCameraTarget.z - demoPrevCameraTarget.z) * t;
        } else {
            camPos = demoCameraPos;
            camTarget = demoCameraTarget;
        }
    } else if (eng.hasPreviewCam()) {
        camPos = eng.getPreviewCamPos();
        camTarget = eng.getPreviewCamTarget();
    } else if (pl) {
        camPos = pl->cameraPos();
        camTarget = pl->cameraTarget();
    } else {
        camPos = {0, 6, 0};
        camTarget = {0, 6, 1};
    }
    // Apply camera shake
    // The view-screen pass renders from a player's eye: Torque-space camera, no shake.
    if (viewPassActive_) {
        camPos = viewPassEye_;
        camTarget = viewPassTarget_;
        // Orbit, chase and authored cameras above mark their position as already Y-up; this one
        // is Torque space and must still be converted below.
        if (!getenv("TORCH_VIEWSCREEN_NOFIX")) cameraCoordinatesConverted = false;
    }
    const Point3F nativeShake = w && !viewPassActive_ ? w->cameraShakeOffset(camPos) : Point3F{};
    Point3F finalCam = {camPos.x + nativeShake.x,
                        camPos.y + nativeShake.y,
                        camPos.z + nativeShake.z};
    bool cameraOverride = false;
    // Diagnostic camera override for mapper analysis (TORCH_CAM=px,py,pz,tx,ty,tz)
    if (const char* camOv = getenv("TORCH_CAM")) {
        float v[6] = {0,0,0,0,0,0};
        sscanf(camOv, "%f,%f,%f,%f,%f,%f", &v[0],&v[1],&v[2],&v[3],&v[4],&v[5]);
        finalCam = {v[0], v[1], v[2]};
        camTarget = {v[3], v[4], v[5]};
        cameraOverride = true;
    }
    if (demoPlaying && !cameraOverride && !cameraCoordinatesConverted) {
        finalCam = Math::torquePointToYUp(finalCam);
        camTarget = Math::torquePointToYUp(camTarget);
    }
    // GameConnection::getControlCameraTransform: out of first person (and
    // not on a first-person-only object), the view is the oldest frame of
    // the chase queue; the queue moves on only when time passes.
    if (demoPlaying && !viewPassActive_ && !cameraOverride && !chaseQueue.frames.empty() && !demoRecordedFirstPerson) {
        bool firstPersonOnly = false;
        if (const GhostEntry* control = demoParser && controlGhostIndex >= 0
                ? demoParser->getGhostTracker().getGhost(controlGhostIndex) : nullptr;
            control && control->hasDatablock) {
            const auto& blocks = demoParser->getInitialBlock().dataBlocks;
            auto data = blocks.find((uint32_t)control->datablockId);
            firstPersonOnly = data != blocks.end() && data->second.decoded.shapeFirstPersonOnly;
        }
        if (!firstPersonOnly) {
            const int size = (int)chaseQueue.frames.size();
            chaseQueue.frames[chaseQueue.head] = {finalCam, camTarget};
            finalCam = chaseQueue.frames[chaseQueue.tail].first;
            camTarget = chaseQueue.frames[chaseQueue.tail].second;
            if (dt != 0.0f) {
                if (++chaseQueue.head >= size) chaseQueue.head = 0;
                if (chaseQueue.head == chaseQueue.tail && ++chaseQueue.tail >= size) chaseQueue.tail = 0;
            }
        }
    }
    // Apply FOV from demo stream if available. The free camera is the viewer's
    // own, so it keeps their FOV rather than the recording's zoom.
    float savedFov = r.config().fov;
    if (demoPlaying && !viewPassActive_ && !freeCamActive && demoCameraFov > 0 && demoCameraFov < 180) {
        r.config().fov = demoCameraFov;
    }
    // panoramaScreenShot: this frame looks yaw = 0.75 x fov x (i - count / 2)
    // from the normal view, and is saved as <file>-<i>.png.
    if (panoramaIndex < panoramaCount) {
        const float yaw = 0.75f * Math::DEG2RAD(r.config().fov) * (float)(panoramaIndex - panoramaCount / 2);
        const Point3F d{camTarget.x - finalCam.x, camTarget.y - finalCam.y, camTarget.z - finalCam.z};
        const float c = std::cos(yaw), sn = std::sin(yaw);
        camTarget = {finalCam.x + d.x * c + d.z * sn, camTarget.y, finalCam.z - d.x * sn + d.z * c};
        r.queueScreenshot(panoramaBase + "-" + std::to_string(panoramaIndex) + ".png");
        if (++panoramaIndex >= panoramaCount) panoramaCount = panoramaIndex = 0;
    }
    r.setCamera(finalCam, camTarget, {0, 1, 0});
    if (!demoPlaying && gameState == Dead && isConnected() && eng.audio().config().enabled) {
        // Native spectators listen at the actual authored/free camera, not
        // at the parked local Player used to launch the spectator view.
        Point3F forward{camTarget.x - finalCam.x, camTarget.y - finalCam.y,
                        camTarget.z - finalCam.z};
        const float length = std::sqrt(forward.x * forward.x + forward.y * forward.y +
                                       forward.z * forward.z);
        if (length > 1e-4f) forward = {forward.x / length, forward.y / length, forward.z / length};
        else forward = {0, 0, -1};
        eng.audio().update(finalCam, {0, 0, 0}, forward, {0, 1, 0}, w && w->isUnderwater(finalCam));
    }
    r.config().fov = savedFov; // restore for HUD rendering

    // Render phases for the frame telemetry: each mark closes the phase before it.
    static const bool profileGl = std::getenv("TORCH_PROFILE_SYNC_GL") != nullptr;
    const bool profileDemo = profileGl && demoPlaying;
    if (profileDemo) glFinish();
    double zoneAt = Timer::now();
    const auto zoneMark = [&](FrameTelemetry::Zone zone) {
        if (viewPassActive_) return;
        if (profileDemo) glFinish();
        const double now = Timer::now();
        FrameTelemetry::get().zone(zone, (now - zoneAt) * 1000.0);
        zoneAt = now;
    };

    // Shadow pass and scene rendering — skip in shape viewer / test shape
    // mode, and when no GameTSCtrl is on the canvas (the commander screen
    // replaces PlayGui).
    // The stock server attaches its commander Camera as our control object.
    // Reuse that replicated view, only after the server has accepted it.
    const bool commanderFeed = demoLive && demoPlaying && demoHasPos && eng.hasGuiRenderer() &&
                               eng.guiRenderer().commanderTvAttached();
    const bool worldShown = commanderFeed || mapperMode || !eng.hasGuiRenderer() ||
                            eng.guiRenderer().contentShowsWorld();
    if (!shapeViewerActive && !testShapeLoaded && worldShown) {
        const char* dynShadows = Console::instance().getStringVariable("enableDynamicShadows", "1");
        if (!viewPassActive_) r.shadowsActive = false;
        if (!viewPassActive_ && r.shadowEnabled() && (!dynShadows || atoi(dynShadows) != 0)) {
            // Compute scene bounds from terrain
            Point3F sceneCenter = {0, 0, 0};
            float sceneRadius = 500.0f;
            auto* tb = w->terrain();
            if (tb && tb->loaded) {
                sceneCenter.x = tb->worldOffset.x + tb->size * tb->squareSize * 0.5f;
                sceneCenter.z = tb->worldOffset.z - tb->size * tb->squareSize * 0.5f;
                float maxH = 0;
                for (auto h : tb->heights) if (h > maxH) maxH = h;
                sceneCenter.y = maxH * 0.5f;
                sceneRadius = tb->size * tb->squareSize * 0.8f;
        }
        Point3F lightDir = r.sunDir;
        float llen = std::sqrt(lightDir.x * lightDir.x + lightDir.y * lightDir.y + lightDir.z * lightDir.z);
        if (llen > 0) { lightDir.x /= llen; lightDir.y /= llen; lightDir.z /= llen; }

        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LESS);
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        r.beginShadowPass(lightDir, sceneCenter, sceneRadius);

        // Render shadow casters with shadow depth shader
        auto* shadowShader = ShaderManager::getShadowShader();
        if (shadowShader) {
            shadowShader->bind();

            // Render terrain
            auto* tb2 = w->terrain();
            if (tb2 && tb2->loaded) {
                for (auto& mesh : tb2->meshes) {
                    shadowShader->setUniform("uLightMVP", r.lightViewProj());
                    mesh.render();
                }
            }

            // Interiors cast (same transform as World::render). DTS shapes
            // never enter the sun shadow map: players and vehicles cast
            // projected shadows instead.
            for (auto& obj : w->objects()) {
                if (!obj.shape || !obj.shape->loaded || !obj.shape->isInterior) continue;
                MatrixF model;
                if (obj.rotAngleDeg != 0 && (obj.rot.x != 0 || obj.rot.y != 0 || obj.rot.z != 0)) {
                    Point3F axis = obj.rot;
                    float len = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
                    if (len > 0.0001f) {
                        axis.x /= len; axis.y /= len; axis.z /= len;
                        model = Math::torqueRotationToYUp(axis, -Math::DEG2RAD(obj.rotAngleDeg));
                    }
                }
                model.setTranslation(Math::torquePointToYUp(obj.pos));
                if (obj.scale.x != 1.0f || obj.scale.y != 1.0f || obj.scale.z != 1.0f) {
                    model = model * Math::torqueScaleToYUp(obj.scale);
                }
                MatrixF mvp = r.lightViewProj() * model * obj.shape->upOrientation();
                shadowShader->setUniform("uLightMVP", mvp);
                for (auto& mesh : obj.shape->meshes)
                    mesh.render();
            }
        }

        r.endShadowPass();

        // Bind shadow map to texture unit 5 and set uniforms for main pass
        float shadowStrength = 1.0f;
        {
            auto* defShader = ShaderManager::getDefaultShader();
            defShader->bind();
            glActiveTexture(GL_TEXTURE5);
            glBindTexture(GL_TEXTURE_2D, r.shadowDepthTex);
            defShader->setUniform("uShadowMap", (int32_t)5);
            defShader->setUniform("uShadowStrength", shadowStrength);
            defShader->setUniform("uShadowMatrix", r.shadowMatrix());

        }
        r.shadowsActive = true;
    }
    else if (!viewPassActive_) {
        r.shadowsActive = false;
    }

    zoneMark(FrameTelemetry::Shadow);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
    w->updateRendererLights(r);
    // Demo ghost lights, as gathered by the last ghost pass.
    if (demoPlaying && !demoLights.empty()) {
        auto lights = r.dynamicLights;
        lights.insert(lights.end(), demoLights.begin(), demoLights.end());
        r.setDynamicLights(lights);
    }
    if (!demoPlaying && activeConn && activeConn->isConnected()) {
        auto lights = r.dynamicLights;
        for (int idx : liveGhosts.getAllIndices()) {
            const GhostEntry* ghost = liveGhosts.getGhost(idx);
            if (!ghost || ghost->className.empty() ||
                ghost->className.find("Projectile") == std::string::npos ||
                !ghost->hasDatablock) continue;
            const auto dataIt = nativeDatablocks.find(ghost->datablockId);
            if (dataIt == nativeDatablocks.end() || !dataIt->second.decoded.projectileHasLight)
                continue;
            const auto& data = dataIt->second.decoded;
            const auto color = Engine::instance().audio().isUnderwater() &&
                               data.projectileHasUnderwaterLightColor
                ? data.projectileUnderwaterLightColor : data.projectileLightColor;
            const Point3F projectilePos = Math::torquePointToYUp(
                {ghost->renderPos.x, ghost->renderPos.y, ghost->renderPos.z});
            lights.push_back({projectilePos.x, projectilePos.y, projectilePos.z,
                              color[0], color[1], color[2], data.projectileLightRadius});
        }
        r.setDynamicLights(lights);
    }
    w->render(finalCam, dt);
    if (mapperMode && gNavGraph) {
        for (int32_t i = 0; i < gNavGraph->numNodesAll(); ++i) {
            GraphNode* node = gNavGraph->lookupNode(i);
            if (!node || !node->test(GraphNode::Render0)) continue;
            const ColorF color = node->indoor() ? ColorF{1.0f, 0.55f, 0.15f, 0.9f}
                                                : ColorF{0.15f, 1.0f, 0.55f, 0.9f};
            r.drawSprite(Math::torquePointToYUp(node->location()), 0.22f, color);
            GraphEdgeArray edges = node->getEdges(nullptr);
            while (GraphEdge* edge = edges++) {
                if (edge->mDest <= i || edge->mDest >= gNavGraph->numNodesAll()) continue;
                GraphNode* neighbor = gNavGraph->lookupNode(edge->mDest);
                if (!neighbor || !neighbor->test(GraphNode::Render0)) continue;
                const ColorF edgeColor = edge->isJetting() ? ColorF{0.8f, 0.45f, 1.0f, 0.8f}
                                                            : ColorF{0.85f, 0.9f, 1.0f, 0.65f};
                r.drawLine(Math::torquePointToYUp(node->location()),
                           Math::torquePointToYUp(neighbor->location()), edgeColor);
            }
            if (node->indoor()) {
                const GraphVolume& volume = gNavGraph->fetchVolume(node, true);
                const size_t wallCount = volume.mCount >= 2 ? (size_t)(volume.mCount - 2) : 0;
                if (wallCount >= 3 && volume.mCorners.size() == wallCount * 2) {
                    for (size_t wall = 0; wall < wallCount; ++wall) {
                        const size_t next = (wall + 1) % wallCount;
                        const Point3F floorA = Math::torquePointToYUp(volume.mCorners[wall]);
                        const Point3F floorB = Math::torquePointToYUp(volume.mCorners[next]);
                        const Point3F ceilingA = Math::torquePointToYUp(volume.mCorners[wall + wallCount]);
                        const Point3F ceilingB = Math::torquePointToYUp(volume.mCorners[next + wallCount]);
                        r.drawLine(floorA, floorB, color);
                        r.drawLine(ceilingA, ceilingB, color);
                        r.drawLine(floorA, ceilingA, color);
                    }
                }
            }
        }
    }
    if (pl && !freeCamActive && !demoPlaying && !testShapeLoaded) pl->render();
    } // end if (!shapeViewerActive && !testShapeLoaded)

    if (worldShown && (mapperMode || gameState == Playing)) {
        auto* font = r.getFont();
        if (font) {
            for (const auto& obj : w->objects()) {
                if (obj.label.empty()) continue;
                 if ((missionClassIs(obj.className, "Marker") ||
                      missionClassIs(obj.className, "MissionMarker") ||
                      missionClassIs(obj.className, "SpawnSphere") ||
                      missionClassIs(obj.className, "AIObjective")) && !mapperMode)
                    continue;
                Point3F anchor = obj.labelAnchorValid
                    ? obj.labelAnchor
                    : Math::torquePointToYUp(obj.pos);
                Point3F screen = worldToScreen(anchor, r.viewMatrix(),
                    r.projectionMatrix(), r.config().width, r.config().height);
                if (screen.z < -1.0f || screen.z > 1.0f ||
                    screen.x < 0 || screen.x > r.config().width ||
                    screen.y < 0 || screen.y > r.config().height)
                    continue;
                 ColorF labelColor{1, 1, 1, 1};
                  if (obj.missionObjective)
                      labelColor = objectiveMarkerColor(obj.teamId, pl ? pl->team() : 0, mapperMode);
                 ScreenSpace2D screenSpace(r);
                 font->render(obj.label.c_str(), screen.x - 35, screen.y - 12,
                     labelColor, 1.0f);
            }
        }
    }

    // The live watcher uses the stock HUD. Only show a screen-space
    // connection notice while waiting for the first replicated objects.
    if (worldShown && cfg.online && activeConn && activeConn->isConnected() && liveGhosts.size() == 0) {
        if (auto* font = r.getFont()) {
            ScreenSpace2D screenSpace(r);
            font->render("Receiving game data...", 20, 100, {1, 1, 0, 1}, 2.0f);
        }
    }

    // Render test shape (loaded via testshape command)
    if (testShapeLoaded && testShape.loaded) {
        auto* defShader = ShaderManager::getDefaultShader();
        defShader->bind();
        auto& plat = Engine::instance().platform();

        // Compute model bounds once to frame the camera
        static bool boundsInit = false;
        static Point3F center{0,0,0};
        static float fitScale = 1.0f;
        if (!boundsInit) {
            Point3F mn{1e9f,1e9f,1e9f}, mx{-1e9f,-1e9f,-1e9f};
            for (auto& m : testShape.meshes)
                for (auto& v : m.vertices) {
                    if (v.pos.x < mn.x) mn.x = v.pos.x;
                    if (v.pos.y < mn.y) mn.y = v.pos.y;
                    if (v.pos.z < mn.z) mn.z = v.pos.z;
                    if (v.pos.x > mx.x) mx.x = v.pos.x;
                    if (v.pos.y > mx.y) mx.y = v.pos.y;
                    if (v.pos.z > mx.z) mx.z = v.pos.z;
                }
            center = {(mn.x+mx.x)*0.5f, (mn.y+mx.y)*0.5f, (mn.z+mx.z)*0.5f};
            float dx = mx.x-mn.x, dy = mx.y-mn.y, dz = mx.z-mn.z;
            float radius = 0.5f * std::sqrt(dx*dx+dy*dy+dz*dz);
            fitScale = (radius > 1e-3f) ? (1.0f / radius) : 1.0f;
            boundsInit = true;
        }

        static float viewYaw = 0.6f, viewPitch = 0.25f;
        if (plat.input().mouseButtons[1]) {
            viewYaw   += plat.input().mouseDeltaX * 0.005f;
            viewPitch += plat.input().mouseDeltaY * 0.005f;
            if (viewPitch > 1.5f) viewPitch = 1.5f;
            if (viewPitch < -1.5f) viewPitch = -1.5f;
        }
        MatrixF ry; ry.setRotationY(viewYaw);
        MatrixF rx; rx.setRotationX(viewPitch);
        MatrixF sc; sc.setScale({fitScale, fitScale, fitScale});
        MatrixF tr; tr.setTranslation({-center.x, -center.y, -center.z});
        MatrixF model = ry * rx * (testShape.nativeDTS ? Math::nativeDtsFrame() : MatrixF{}) *
                        testShape.upOrientation() * sc * tr;
        r.setModel(model);

        // Framing camera looking at the (now origin-centered, unit-radius) model
        r.setCamera({0, 0, 2.6f}, {0, 0, 0}, {0, 1, 0});

        testShape.render(0);
    }

    // Render shape viewer (shapeviewer command)
    if (shapeViewerActive && shapeViewerShape.loaded) {
        auto* defShader = ShaderManager::getDefaultShader();
        defShader->bind();
        auto& plat = Engine::instance().platform();

        // Compute model bounds to frame the camera (reset when shape changes)
        // For skeletal models, transform vertices through node world transforms
        if (!shapeViewerBoundsInit) {
            Point3F mn{1e9f,1e9f,1e9f}, mx{-1e9f,-1e9f,-1e9f};
            const auto& nodeWorld = shapeViewerShape.defaultTransforms;
            // Only use detail level 0 meshes for bounds computation
            std::vector<int32_t> boundMeshes;
            if (!shapeViewerShape.details.empty() && !shapeViewerShape.details[0].meshIndices.empty()) {
                boundMeshes = shapeViewerShape.details[0].meshIndices;
            } else {
                boundMeshes.resize(shapeViewerShape.meshes.size());
                for (int32_t i = 0; i < (int32_t)boundMeshes.size(); i++) boundMeshes[i] = i;
            }
            for (int32_t mi : boundMeshes) {
                if (mi < 0 || mi >= (int32_t)shapeViewerShape.meshes.size()) continue;
                auto& m = shapeViewerShape.meshes[mi];
                // Get the node world transform for this mesh
                MatrixF nodeXform;
                nodeXform.identity();
                if (m.nodeIndex >= 0 && m.nodeIndex < (int)nodeWorld.size())
                    nodeXform = nodeWorld[m.nodeIndex];
                // Sample a fraction of vertices for bounds (avoid scanning all)
                int step = std::max(1, (int)m.vertices.size() / 16);
                for (size_t vi = 0; vi < m.vertices.size(); vi += step) {
                    Point3F wp = nodeXform.transform(m.vertices[vi].pos);
                    if (wp.x < mn.x) mn.x = wp.x;
                    if (wp.y < mn.y) mn.y = wp.y;
                    if (wp.z < mn.z) mn.z = wp.z;
                    if (wp.x > mx.x) mx.x = wp.x;
                    if (wp.y > mx.y) mx.y = wp.y;
                    if (wp.z > mx.z) mx.z = wp.z;
                }
            }
            shapeViewerCenter = {(mn.x+mx.x)*0.5f, (mn.y+mx.y)*0.5f, (mn.z+mx.z)*0.5f};
            float dx = mx.x-mn.x, dy = mx.y-mn.y, dz = mx.z-mn.z;
            float radius = 0.5f * std::sqrt(dx*dx+dy*dy+dz*dz);
            shapeViewerFitScale = (radius > 1e-3f) ? (1.0f / radius) : 1.0f;
            shapeViewerBoundsInit = true;
        }

        // Mouse orbit (left button)
        if (plat.input().mouseButtons[1]) {
            shapeViewerYaw   += plat.input().mouseDeltaX * 0.005f;
            shapeViewerPitch += plat.input().mouseDeltaY * 0.005f;
            if (shapeViewerPitch > 1.5f) shapeViewerPitch = 1.5f;
            if (shapeViewerPitch < -1.5f) shapeViewerPitch = -1.5f;
        }
        // SV_YAW/SV_PITCH (radians) fix the orbit for scripted captures.
        if (const char* svYaw = getenv("SV_YAW")) shapeViewerYaw = (float)atof(svYaw);
        if (const char* svPitch = getenv("SV_PITCH")) shapeViewerPitch = (float)atof(svPitch);
        MatrixF ry; ry.setRotationY(shapeViewerYaw);
        MatrixF rx; rx.setRotationX(shapeViewerPitch);
        MatrixF sc; sc.setScale({shapeViewerFitScale, shapeViewerFitScale, shapeViewerFitScale});
        MatrixF tr; tr.setTranslation({-shapeViewerCenter.x, -shapeViewerCenter.y, -shapeViewerCenter.z});
        // Orbit in Y-up: ry*rx rotate in Y-up, then C converts Z-up->Y-up (if needed), then sc*tr center/scale in Z-up
        MatrixF model = ry * rx * (shapeViewerShape.nativeDTS ? Math::nativeDtsFrame() : MatrixF{}) *
                        shapeViewerShape.upOrientation() * sc * tr;
        r.setModel(model);

        r.setCamera({0, 0, 2.6f}, {0, 0, 0}, {0, 1, 0});

        bool animated = false;
        const char* svAnim = getenv("SV_ANIM");
        const char* svStatic = getenv("SV_STATIC");
        if (!svStatic && !shapeViewerShape.animations.empty()) {
            // Allow selecting a specific animation via SV_ANIM env var
            int animIdx = 0;
            if (svAnim) {
                for (size_t ai = 0; ai < shapeViewerShape.animations.size(); ai++)
                    if (shapeViewerShape.animations[ai].name == svAnim) { animIdx = (int)ai; break; }
            }
            const auto& anim = shapeViewerShape.animations[animIdx];
            float animTime = shapeViewerAnimTime;
            if (const char* svTime = getenv("SV_TIME"))
                animTime = atof(svTime) * anim.duration;
            // SV_BLEND="name:position,..." layers blend sequences at a
            // normalized position, e.g. look:0 for an upward aim.
            std::vector<DTSShape::BlendThread> svBlends;
            if (const char* svBlend = getenv("SV_BLEND")) {
                std::stringstream list(svBlend);
                std::string item;
                while (std::getline(list, item, ',')) {
                    const size_t colon = item.find(':');
                    const std::string name = item.substr(0, colon);
                    const float position = colon == std::string::npos ? 0.5f
                        : (float)atof(item.c_str() + colon + 1);
                    if (const auto* clip = findAnimation(shapeViewerShape, name.c_str()))
                        svBlends.push_back({(int)(clip - shapeViewerShape.animations.data()),
                                            std::clamp(position, 0.0f, 1.0f) * clip->duration});
                }
            }
            shapeViewerShape.renderAnimationIndex((int)(&anim - shapeViewerShape.animations.data()),
                animationSampleTime(animTime, anim.duration, anim.looping), nullptr, 0,
                svBlends.data(), (int)svBlends.size());
            animated = true;
            shapeViewerAnimTime += dt;
        }
        if (!animated) shapeViewerShape.render(0);
        // Auto-screenshot + exit on first frame (for headless testing)
        if (const char* svShot = getenv("SV_SHOT")) {
            Engine::instance().renderer().screenshot(svShot);
            Console::instance().printf(LogLevel::Info, "SV shot saved: %s", svShot);
            Engine::instance().quit();
        }

        // HUD overlay
        auto* font = r.getFont();
        if (font) {
            char buf[256];
            snprintf(buf, sizeof(buf), "[%d/%zu] %s", shapeViewerIndex + 1, shapeViewerFiles.size(),
                shapeViewerFiles[shapeViewerIndex].c_str());
            font->render(buf, 20, 20, {1, 1, 0, 1}, 1.5f);

            if (!shapeViewerShape.animations.empty()) {
                for (size_t ai = 0; ai < shapeViewerShape.animations.size(); ai++) {
                    const auto& a = shapeViewerShape.animations[ai];
                    snprintf(buf, sizeof(buf), "Anim[%zu]: %s (%.1fs)%s", ai, a.name.c_str(), a.duration,
                        (svAnim && a.name == svAnim) ? " <<<" : "");
                    font->render(buf, 20, 45 + (int)ai * 25, {0.7f, 0.9f, 1, 1}, 1.2f);
                }
            }
            snprintf(buf, sizeof(buf), "Left/Right: cycle  Mouse: orbit  Esc: exit");
            font->render(buf, 20, 65, {0.5f, 0.7f, 0.8f, 1}, 1.0f);
        }
    }

    zoneMark(FrameTelemetry::World);
    // Render demo ghost objects as 3D shapes
    if (demoPlaying && demoParser) {
        // Ensure default shader is bound for ghost rendering
        auto* defShader = ShaderManager::getDefaultShader();
        if (defShader) defShader->bind();

        const GhostTracker& gt = demoMatchEnded ? demoEndedGhosts : demoParser->getGhostTracker();
        std::vector<int> indices = gt.getAllIndices();
        ObserverParity::orderMountParentsFirst<T2Demo::MaxGhostCount>(indices, [&](int i) {
            return gt.getGhost(i)->mountObject;
        });
        // Never let a child consume a seat saved on an earlier draw or seek.
        for (auto& [_, mounts] : demoMountFrames) mounts.valid = 0;
        w->beginProjectileTrailSync();
        // The client's own impact: play the projectile's explosion where its simulated
        // flight ended and hide it. The server's explosion for the same flight is then
        // skipped (DemoPendingExplosion::alreadyShown).
        auto clientExplodeProjectile = [&](GhostEntry& ghost, const V12::DecodedDataBlock& data,
                                           const Point3F& posYUp, const Point3F& normalYUp) {
            ghost.clientExploded = true;
            ghost.exploded = true;
            if (demoMatchEnded) return;
            const auto& dataBlocks = demoParser->getInitialBlock().dataBlocks;
            auto explosionIt = dataBlocks.find(data.projectileExplosionRef);
            const V12::DecodedDataBlock* explosionData =
                explosionIt != dataBlocks.end() ? &explosionIt->second.decoded : nullptr;
            w->spawnExplosionEffect(posYUp, &data, explosionData, &dataBlocks, normalYUp,
                                    (int)std::floor(demoTime / 0.032f), true);
        };
        demoLights.clear();
        // Class totals are consumed only by the opt-in network trace.
        // Plain replay and frame timing need just the encompassing render zone.
        static const bool traceGhostCosts = std::getenv("TORCH_NET_TRACE") != nullptr;
        for (int idx : indices) {
            const GhostEntry* g = gt.getGhost(idx);
            r.shadowCapture = nullptr;
            if (!g) continue;
            if (viewPassActive_ && idx == viewPassHide_) continue;  // their own view has no body in it
            struct ClassTimer {
                const GhostEntry* ghost; int index; bool enabled;
                double start = enabled ? Timer::now() : 0.0;
                double worstMs = 0.0; const char* worstStage = "(tail)"; double stageAt = start;
                ~ClassTimer() {
                    if (!enabled) return;
                    const double now = Timer::now();
                    const double total = (now - start) * 1000.0;
                    ghostClassCost()[ghost->className] += total;
                    if (total > 80.0) {
                        const double tail = (now - stageAt) * 1000.0;
                        if (tail > worstMs) { worstMs = tail; worstStage = "(after last mark)"; }
                        Console::instance().printf(LogLevel::Info,
                            "NET slow ghost draw: %s idx %d shape '%s' skin '%s' %.0f ms (slowest stage '%s' %.0f ms)",
                            ghost->className.c_str(), index, ghost->shapeName.c_str(), ghost->skinName.c_str(),
                            total, worstStage, worstMs);
                    }
                }
            } classTimer{g, idx, traceGhostCosts};
            const bool stagePlayer = g->className == "Player";
            const auto stageMark = [&](const char* stageName) {
                if (!traceGhostCosts) return;
                const double t = Timer::now();
                const double spanMs = (t - classTimer.stageAt) * 1000.0;
                if (spanMs > classTimer.worstMs) { classTimer.worstMs = spanMs; classTimer.worstStage = stageName; }
                classTimer.stageAt = t;
                if (stagePlayer) ghostClassCost()[std::string("P.") + stageName] += spanMs;
            };
            if (ghostClassIs(g->className, "ForceFieldBare")) {
                w->syncForceFieldGhost(idx, g->forceFieldState, g->forceFieldPosition,
                                       g->forceFieldStateUpdates);
                continue;
            }
            if (ghostClassIs(g->className, "InteriorInstance"))
                w->syncInteriorAlarmGhost(idx, g->interiorAlarm);

            // Resolve player name from skin name if not already set
            if (g->playerName.empty() && !g->skinName.empty()) {
                const std::string& pn = demoParser->getPlayerNameForSkin(g->skinName);
                if (!pn.empty()) {
                    GhostEntry* mg = const_cast<GhostEntry*>(g);
                    mg->playerName = pn;
                }
            }
            Vec3 p = g->position;
            const bool mounted = g->mountObject >= 0 && g->mountNode >= 0 && g->mountNode < 32;
            const auto mounts = mounted ? demoMountFrames.find(g->mountObject) : demoMountFrames.end();
            const bool hasCurrentSeat = mounts != demoMountFrames.end() && (mounts->second.valid & (1u << g->mountNode));
            if (!hasCurrentSeat && !ObserverParity::isPositionReady(g->hasPosition)) continue;
            if (mounted && !hasCurrentSeat) {
                const auto* parent = gt.getGhost(g->mountObject);
                if (parent && ObserverParity::isVehicleClass(parent->className))
                    continue;
            }

            // Skip world-level objects already rendered by World
            if (!isRenderableGhostClass(g->className)) continue;

            // Interpolate position for smooth rendering (applies to both shape and fallback paths)
            GhostEntry* mg = const_cast<GhostEntry*>(g);
            if (idx == controlGhostIndex && mg->hasInvincible &&
                (invincibleGhostIndex != idx || invincibleGhostRevision != mg->invincibleRevision)) {
                invincibleGhostIndex = idx;
                invincibleGhostRevision = mg->invincibleRevision;
                setInvincibleMode(mg->invincibleTime, mg->invincibleSpeed);
            }
            Vec3 rp = demoGhostRenderPosition(*mg, idx);
            if (idx == controlGhostIndex && getenv("TORCH_POS_TRACE"))
                fprintf(stderr, "POS %.3f %.3f %.3f %.3f server %.3f %.3f %.3f vel %.2f %.2f %.2f\n", demoTime, rp.x, rp.y, rp.z, p.x, p.y, p.z,
                        mg->velocity.x, mg->velocity.y, mg->velocity.z);
            // LinearProjectile::createSegments / interpolateTick: the ghost
            // carries its initial position and direction; the client flies it
            // at the dry (or, fired underwater, wet) muzzle speed plus the
            // shooter's excess velocity, from currTick, along one segment cut
            // at the first world hit or the lifetime.
            if (mg->hasLinearFlight && g->hasDatablock && !g->exploded) {
                const auto& blocks = demoParser->getInitialBlock().dataBlocks;
                auto block = blocks.find((uint32_t)g->datablockId);
                if (block != blocks.end()) {
                    const auto& data = block->second.decoded;
                    if (!mg->linearSegmentValid) {
                        const Point3F startYUp = Math::torquePointToYUp(
                            {mg->linearStart.x, mg->linearStart.y, mg->linearStart.z});
                        const bool wetStart = w && w->isUnderwater(startYUp);
                        const float speed = wetStart && data.projectileWetVelocity > 0.0f
                            ? data.projectileWetVelocity : data.projectileDryVelocity;
                        mg->linearVelocity = {mg->linearDir.x * speed + mg->linearExcess.x,
                                              mg->linearDir.y * speed + mg->linearExcess.y,
                                              mg->linearDir.z * speed + mg->linearExcess.z};
                        const float lifetime = std::max(0.0f, data.projectileLifetimeMS / 1000.0f);
                        const Point3F velYUp = Math::torquePointToYUp(
                            {mg->linearVelocity.x, mg->linearVelocity.y, mg->linearVelocity.z});
                        const float vlen = std::sqrt(velYUp.x * velYUp.x + velYUp.y * velYUp.y + velYUp.z * velYUp.z);
                        float endTime = lifetime;
                        mg->linearEndsInHit = false;
                        mg->linearEndPoint = {startYUp.x + velYUp.x * lifetime, startYUp.y + velYUp.y * lifetime,
                                              startYUp.z + velYUp.z * lifetime};
                        if (vlen > 1e-4f && w) {
                            ProjectilePhysics::RayHit hit;
                            if (castStaticRay(*w, startYUp, mg->linearEndPoint, hit)) {
                                endTime = hit.t * lifetime;
                                mg->linearEndsInHit = true;
                                mg->linearEndPoint = hit.point;
                                mg->linearEndNormal = hit.normal;
                            }
                        }
                        mg->linearEndTime = endTime;
                        mg->linearSegmentValid = true;
                        if (getenv("TORCH_PROJ_TRACE"))
                            fprintf(stderr, "LSEG t=%.3f idx=%d start=%.1f,%.1f,%.1f dir=%.3f,%.3f,%.3f excess=%.1f,%.1f,%.1f speed=%.1f life=%.2f end=%.3f currTick=%d hit=%d at=%.1f,%.1f,%.1f n=%.2f,%.2f,%.2f ground=%.1f\n",
                                    demoTime, idx, mg->linearStart.x, mg->linearStart.y, mg->linearStart.z,
                                    mg->linearDir.x, mg->linearDir.y, mg->linearDir.z, mg->linearExcess.x,
                                    mg->linearExcess.y, mg->linearExcess.z, speed, lifetime, endTime, (int)mg->linearCurrTick,
                                    (int)mg->linearEndsInHit, mg->linearEndPoint.x, mg->linearEndPoint.y, mg->linearEndPoint.z,
                                    mg->linearEndNormal.x, mg->linearEndNormal.y, mg->linearEndNormal.z,
                                    w ? w->getHeight(startYUp.x, startYUp.z) : 0.0f);
                        // A fresh initial update (possibly a reused ghost index).
                        mg->spawnTime = demoMatchEnded ? demoMatchEndedAt : demoTime;
                        mg->flareSpikes.clear();
                    }
                    const float now = demoMatchEnded ? demoMatchEndedAt : demoTime;
                    const float age = mg->linearCurrTick * 0.032f + std::max(0.0f, now - mg->spawnTime);
                    const float t = std::min(age, mg->linearEndTime);
                    rp = {mg->linearStart.x + mg->linearVelocity.x * t,
                          mg->linearStart.y + mg->linearVelocity.y * t,
                          mg->linearStart.z + mg->linearVelocity.z * t};
                    mg->renderPos = rp;
                    mg->velocity = mg->linearVelocity;
                    // LinearProjectile::processTick: reaching the segment's end explodes the
                    // projectile on the client (at the hit, or at death with explodeOnDeath)
                    // instead of holding it there until the server's explosion arrives.
                    if (age >= mg->linearEndTime && !mg->clientExploded &&
                        (mg->linearEndsInHit || data.projectileExplodeOnDeath)) {
                        clientExplodeProjectile(*mg, data, mg->linearEndPoint, mg->linearEndNormal);
                        continue;
                    }
                }
            }
            // GrenadeProjectile::processTick for grenades, mortar shells,
            // energy bolts and flares (seekers coast without gravity): fly the last transmitted state per
            // 32 ms tick with gravity x gravityMod, bouncing off the static
            // world until armed; the first armed contact stops it (the server
            // sends the explosion and bounce corrections).
            if (mg->hasBallistic && g->hasDatablock && !g->exploded && w) {
                const auto& blocks = demoParser->getInitialBlock().dataBlocks;
                auto block = blocks.find((uint32_t)g->datablockId);
                if (block != blocks.end()) {
                    const auto& data = block->second.decoded;
                    const float now = demoMatchEnded ? demoMatchEndedAt : demoTime;
                    if (mg->ballisticFresh) {
                        if (!mg->ballisticStopped && mg->ballisticTime == 0.0f)
                            mg->ballisticAgeTicks = mg->ballisticCurrTick;
                        mg->ballisticPos = Math::torquePointToYUp(
                            {mg->ballisticSentPos.x, mg->ballisticSentPos.y, mg->ballisticSentPos.z});
                        mg->ballisticVel = Math::torquePointToYUp(
                            {mg->ballisticSentVel.x, mg->ballisticSentVel.y, mg->ballisticSentVel.z});
                        mg->ballisticPrevPos = mg->ballisticPos;
                        mg->ballisticTime = now;
                        mg->ballisticStopped = false;
                        mg->ballisticFresh = false;
                    }
                    // The engine floors arming at 250 ms, in whole ticks.
                    const int armedTick = (int)std::ceil(std::max(250, data.grenadeArmingDelayMS) / 32.0f);
                    const ProjectilePhysics::CastRay cast = [&](const Point3F& a, const Point3F& b,
                                                                 ProjectilePhysics::RayHit& hit) {
                        return castStaticRay(*w, a, b, hit);
                    };
                    int guard = 0;
                    // Simulate one tick ahead of the playhead and draw between the last two
                    // ticks, so the shell (and its trail emitter) moves every frame.
                    while (!mg->ballisticStopped && now >= mg->ballisticTime && guard++ < 64) {
                        mg->ballisticPrevPos = mg->ballisticPos;
                        mg->ballisticStopped = !ProjectilePhysics::stepBallistic(
                            mg->ballisticPos, mg->ballisticVel,
                            mg->ballisticCoast ? 0.0f : getGravity() * data.grenadeGravityMod,
                            data.grenadeElasticity, data.grenadeFriction,
                            mg->ballisticCoast || mg->ballisticAgeTicks > armedTick, cast,
                            &mg->ballisticContactNormal);
                        mg->ballisticTime += ProjectilePhysics::TickSeconds;
                        ++mg->ballisticAgeTicks;
                    }
                    if (guard >= 64) mg->ballisticTime = now + ProjectilePhysics::TickSeconds; // long pause: resync
                    // GrenadeProjectile: the first armed contact explodes the shell on the client
                    // once the playhead reaches the tick it hit on.
                    if (mg->ballisticStopped && now >= mg->ballisticTime && !mg->clientExploded) {
                        clientExplodeProjectile(*mg, data, mg->ballisticPos, mg->ballisticContactNormal);
                        continue;
                    }
                    const float tickT =
                        std::clamp(1.0f - (mg->ballisticTime - now) / ProjectilePhysics::TickSeconds, 0.0f, 1.0f);
                    const Point3F& a = mg->ballisticPrevPos;
                    const Point3F& b = mg->ballisticPos;
                    const Point3F drawn{a.x + (b.x - a.x) * tickT, a.y + (b.y - a.y) * tickT, a.z + (b.z - a.z) * tickT};
                    const Point3F torque{drawn.x, -drawn.z, drawn.y};
                    rp = {torque.x, torque.y, torque.z};
                    mg->renderPos = rp;
                    mg->velocity = {mg->ballisticVel.x, -mg->ballisticVel.z, mg->ballisticVel.y};
                }
            }

            // Item::processTick: a thrown or dropped item falls and bounces
            // on the client from each position update until it rests;
            // interpolateTick draws it between its last two ticks.
            if (ghostClassIs(g->className, "Item") && g->hasDatablock && g->mountObject < 0 && w) {
                const auto& blocks = demoParser->getInitialBlock().dataBlocks;
                auto block = blocks.find((uint32_t)g->datablockId);
                const float now = demoMatchEnded ? demoMatchEndedAt : demoTime;
                if (mg->itemSimUpdate != g->itemPositionUpdates) {
                    mg->itemSimUpdate = g->itemPositionUpdates;
                    mg->itemSimPos = mg->itemSimPrevPos = g->position;
                    mg->itemSimVel = g->itemVelocity;
                    mg->itemSimAtRest = g->itemAtRest || g->itemStatic;
                    // Item::unpackUpdate: step forward the connection's latency (maxLatencyTicks) at once;
                    // the tick loop below runs the backlog this frame.
                    mg->itemSimTime = now - (mg->itemSimAtRest ? 0 : latencyTicks("$Item::maxLatencyTicks")) *
                                                ItemPhysics::TickSeconds;
                }
                if (block != blocks.end() && g->itemPositionUpdates > 0) {
                    const auto& data = block->second.decoded;
                    if (!mg->itemSimAtRest && !g->itemStatic && mg->fadeVal > 0.0f) {
                        ItemPhysics::Params params;
                        params.gravityMod = data.itemGravityMod;
                        params.maxVelocity = data.itemMaxVelocity;
                        params.friction = data.itemFriction;
                        params.elasticity = data.itemElasticity;
                        params.sticky = data.itemSticky;
                        if (g->shape && g->shape->hasHeaderBounds) {
                            const Point3F& lo = g->shape->headerBoundsMin;
                            const Point3F& hi = g->shape->headerBoundsMax;
                            const float cx = (lo.x + hi.x) * 0.5f, cy = (lo.y + hi.y) * 0.5f;
                            params.topCentre = Math::torquePointToYUp({cx, cy, hi.z});
                            params.bottomCentre = Math::torquePointToYUp({cx, cy, lo.z});
                            params.halfExtents = {(hi.x - lo.x) * 0.5f, (hi.z - lo.z) * 0.5f,
                                                  (hi.y - lo.y) * 0.5f};
                        }
                        const ProjectilePhysics::CastRay cast = [&](const Point3F& a, const Point3F& b,
                                                                     ProjectilePhysics::RayHit& hit) {
                            return castStaticRay(*w, a, b, hit);
                        };
                        Point3F pos = Math::torquePointToYUp(
                            {mg->itemSimPos.x, mg->itemSimPos.y, mg->itemSimPos.z});
                        Point3F vel = Math::torquePointToYUp(
                            {mg->itemSimVel.x, mg->itemSimVel.y, mg->itemSimVel.z});
                        int guard = 0;
                        while (!mg->itemSimAtRest && now - mg->itemSimTime >= ItemPhysics::TickSeconds &&
                               guard++ < 64) {
                            mg->itemSimPrevPos = mg->itemSimPos;
                            const auto zone = w->physicalZoneEffect(pos);
                            params.gravityMod = data.itemGravityMod * zone.gravityMod;
                            params.appliedForce = zone.appliedForce;
                            mg->itemSimAtRest = ItemPhysics::step(pos, vel, params, cast);
                            mg->itemSimPos = {pos.x, -pos.z, pos.y};
                            mg->itemSimVel = {vel.x, -vel.z, vel.y};
                            mg->itemSimTime += ItemPhysics::TickSeconds;
                        }
                        if (guard >= 64) mg->itemSimTime = now; // long pause: resync the clock
                    }
                    const float t = mg->itemSimAtRest ? 1.0f
                        : std::clamp((now - mg->itemSimTime) / ItemPhysics::TickSeconds, 0.0f, 1.0f);
                    rp = {mg->itemSimPrevPos.x + (mg->itemSimPos.x - mg->itemSimPrevPos.x) * t,
                          mg->itemSimPrevPos.y + (mg->itemSimPos.y - mg->itemSimPrevPos.y) * t,
                          mg->itemSimPrevPos.z + (mg->itemSimPos.z - mg->itemSimPrevPos.z) * t};
                    mg->renderPos = rp;
                }
            }

              const bool isProjectile = isProjectileGhostClass(g->className) ||
                  ghostClassIs(g->className, "TracerProjectile");
              // LinearProjectile::processTick hides a spent projectile until
              // its ghost is deleted.
              if (isProjectile && g->exploded) continue;
             const V12::DecodedDataBlock* visualData = nullptr;
             if (isProjectile && g->hasDatablock) {
                 const auto& dataBlocks = demoParser->getInitialBlock().dataBlocks;
                 auto projectileIt = dataBlocks.find((uint32_t)g->datablockId);
                  if (projectileIt != dataBlocks.end()) {
                      const auto& projectileData = projectileIt->second.decoded;
                      visualData = &projectileData;
                      if (getenv("TORCH_PROJ_TRACE"))
                          fprintf(stderr, "PROJ t=%.3f idx=%d %s db=%d shape=%s mat=%d rp=%.1f,%.1f,%.1f lin=%d bal=%d cam=%.1f,%.1f,%.1f\n",
                                  demoTime, idx, g->className.c_str(), g->datablockId, projectileData.shapeFile.c_str(),
                                  (int)projectileData.projectileMaterial, rp.x, rp.y, rp.z, (int)mg->hasLinearFlight,
                                  (int)mg->hasBallistic, r.cameraPos.x, r.cameraPos.y, r.cameraPos.z);
                     if (projectileData.hasProjectileScale) {
                         mg->projectileScale = {
                             std::isfinite(projectileData.projectileScale.x) && projectileData.projectileScale.x > 0.0f
                                 ? projectileData.projectileScale.x : 1.0f,
                             std::isfinite(projectileData.projectileScale.y) && projectileData.projectileScale.y > 0.0f
                                 ? projectileData.projectileScale.y : 1.0f,
                             std::isfinite(projectileData.projectileScale.z) && projectileData.projectileScale.z > 0.0f
                                 ? projectileData.projectileScale.z : 1.0f};
                         mg->hasProjectileScale = true;
                     } else {
                         mg->projectileScale = {1.0f, 1.0f, 1.0f};
                         mg->hasProjectileScale = false;
                     }
                     w->syncProjectileTrail(idx, Math::torquePointToYUp({rp.x, rp.y, rp.z}),
                        Math::torquePointToYUp({g->velocity.x, g->velocity.y, g->velocity.z}),
                        &projectileData, &dataBlocks);
                     // Projectile::registerLights: a hasLight datablock lights
                     // lightRadius around the projectile. SeekerProjectile
                     // withholds it for flechetteDelayMs >> 5 ticks.
                     if (projectileData.projectileHasLight && projectileData.projectileLightRadius > 0.0f) {
                         const float now = demoMatchEnded ? demoMatchEndedAt : demoTime;
                         const bool flechette = ghostClassIs(g->className, "SeekerProjectile") &&
                             projectileData.seekerUseFlechette &&
                             (now - mg->spawnTime) * 1000.0f <
                                 (float)((projectileData.seekerFlechetteDelayMS >> 5) * 32);
                         if (!flechette) {
                             const Point3F at = Math::torquePointToYUp({rp.x, rp.y, rp.z});
                             const auto& c = projectileData.projectileLightColor;
                             demoLights.push_back({at.x, at.y, at.z, c[0], c[1], c[2],
                                                   projectileData.projectileLightRadius});
                         }
                     }
                }
            }

            // Compute velocity from interpolated position (smooth)
            float dx = rp.x - mg->prevPosition.x;
            float dz = rp.z - mg->prevPosition.z;
            float dist = sqrtf(dx*dx + dz*dz);
            float speed = (dt > 0.001f) ? dist / dt : 0;
            mg->isMoving = (speed > 0.1f);
            if (mg->isMoving) {
                mg->moveYaw = atan2f(dx, dz);
                mg->animTime += demoInterpolationDt;
            } else {
                mg->animTime = fmodf(mg->animTime, 10.0f) + demoInterpolationDt * 0.3f; // slow idle
            }
            if (!demoMatchEnded) mg->threadAnimTime += demoInterpolationDt;
             mg->prevPosition = rp;
             mg->hasRendered = true;
              if (!demoMatchEnded)
                  applyShapeBaseAudio(*mg, idx, p, demoParser->getInitialBlock().dataBlocks);

               if (visualData && visualData->projectileMaterial != V12::DecodedDataBlock::ProjectileMaterial::None) {
                    const auto& data = *visualData;
                    const GLboolean blendWasOn = glIsEnabled(GL_BLEND);
                    GLint blendSrcRGB, blendDstRGB, blendSrcAlpha, blendDstAlpha;
                    glGetIntegerv(GL_BLEND_SRC_RGB, &blendSrcRGB);
                    glGetIntegerv(GL_BLEND_DST_RGB, &blendDstRGB);
                    glGetIntegerv(GL_BLEND_SRC_ALPHA, &blendSrcAlpha);
                    glGetIntegerv(GL_BLEND_DST_ALPHA, &blendDstAlpha);
                    // Projectile material sprites are transparent/additive even
                    // though the opaque scene pass has blending disabled.
                    glEnable(GL_BLEND);
                    std::vector<uint32_t> materialTextures;
                  for (const auto& name : data.projectileMaterialTextures) {
                      std::vector<uint32_t> frames;
                      std::vector<float> durations;
                      r.loadTextureFrames(name.c_str(), frames, durations);
                      materialTextures.push_back(frames.empty() ? UINT32_MAX : frames.front());
                  }
                   const auto texture = [&](size_t index) {
                       return projectileMaterialTexture(materialTextures, index);
                   };
                   const Point3F materialPos = Math::torquePointToYUp({rp.x, rp.y, rp.z});
                   const Point3F velocity = Math::torquePointToYUp(
                       {g->velocity.x, g->velocity.y, g->velocity.z});
                   // TracerProjectile / EnergyProjectile (tracer and bolt renderers,
                   // t2-mapper tracer.ts): an additive camera-facing quad centred on
                   // the projectile along its flight, plus an end-on cross seen
                   // within crossViewAng of the axis; bolts add a motion-blur tail.
                   // Unfogged.
                    const bool crossStyle = data.projectileMaterial == V12::DecodedDataBlock::ProjectileMaterial::Cross;
                    const bool tracerAdditive = !data.projectileTracerAlpha;
                    if (crossStyle) {
                       const float length = data.projectileIsEnergyBolt
                           ? (data.hasProjectileScale ? data.projectileScale.y : 20.0f) : data.projectileTracerLength;
                       const float halfWidth = data.projectileIsEnergyBolt
                           ? (data.hasProjectileScale ? data.projectileScale.x : 0.25f) : data.projectileTracerWidth;
                       Point3F dir = velocity;
                       const float dl = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
                       const float now = demoMatchEnded ? demoMatchEndedAt : demoTime;
                       if (data.projectileIsEnergyBolt && data.projectileBlurLifetime > 0.0f) {
                           auto& tail = mg->blurTail;
                           if (!tail.empty() && now < tail.back().second) tail.clear();
                           if (tail.empty() || now > tail.back().second) tail.push_back({materialPos, now});
                           if (tail.size() > 32) tail.erase(tail.begin());
                           while (!tail.empty() && now - tail.front().second > data.projectileBlurLifetime)
                               tail.erase(tail.begin());
                           const ColorF blurColor{data.projectileBlurColor[0], data.projectileBlurColor[1],
                                                  data.projectileBlurColor[2], 1.0f};
                           for (size_t i = 0; i + 1 < tail.size(); ++i) {
                               const Point3F a = tail[i].first, b = tail[i + 1].first;
                               const Point3F seg{b.x - a.x, b.y - a.y, b.z - a.z};
                               const Point3F toCam{a.x - r.cameraPos.x, a.y - r.cameraPos.y, a.z - r.cameraPos.z};
                               Point3F c{toCam.y * seg.z - toCam.z * seg.y, toCam.z * seg.x - toCam.x * seg.z,
                                         toCam.x * seg.y - toCam.y * seg.x};
                               const float cl = std::sqrt(c.x * c.x + c.y * c.y + c.z * c.z);
                               if (cl < 1e-5f) continue;
                               const float h = data.projectileBlurWidth * 0.5f / cl;
                               c = {c.x * h, c.y * h, c.z * h};
                               // Alpha fades with each end's age (quad tint averages them).
                               const float alpha = std::max(0.0f, 1.0f - (now - 0.5f * (tail[i].second + tail[i + 1].second)) /
                                                                        data.projectileBlurLifetime);
                               r.drawTexturedQuad({a.x + c.x, a.y + c.y, a.z + c.z}, {b.x + c.x, b.y + c.y, b.z + c.z},
                                                  {b.x - c.x, b.y - c.y, b.z - c.z}, {a.x - c.x, a.y - c.y, a.z - c.z},
                                                   0, {blurColor.r, blurColor.g, blurColor.b, alpha}, 0, 0, 1, 1,
                                                   tracerAdditive);
                           }
                       }
                       if (dl > 1e-4f) {
                           dir = {dir.x / dl, dir.y / dl, dir.z / dl};
                           Point3F fromCam{materialPos.x - r.cameraPos.x, materialPos.y - r.cameraPos.y,
                                           materialPos.z - r.cameraPos.z};
                           Point3F c{fromCam.y * dir.z - fromCam.z * dir.y, fromCam.z * dir.x - fromCam.x * dir.z,
                                     fromCam.x * dir.y - fromCam.y * dir.x};
                           float cl = std::sqrt(c.x * c.x + c.y * c.y + c.z * c.z);
                           if (cl < 1e-5f) { c = {dir.z, 0.0f, -dir.x}; cl = std::sqrt(c.x * c.x + c.z * c.z); }
                           if (cl < 1e-5f) { c = {1, 0, 0}; cl = 1.0f; }
                           c = {c.x / cl * halfWidth, c.y / cl * halfWidth, c.z / cl * halfWidth};
                           const Point3F a{materialPos.x - dir.x * length * 0.5f, materialPos.y - dir.y * length * 0.5f,
                                           materialPos.z - dir.z * length * 0.5f};
                           const Point3F b{materialPos.x + dir.x * length * 0.5f, materialPos.y + dir.y * length * 0.5f,
                                           materialPos.z + dir.z * length * 0.5f};
                           const uint32_t mainTexture = texture(0);
                           if (mainTexture != UINT32_MAX)
                               r.drawTexturedQuad({a.x + c.x, a.y + c.y, a.z + c.z}, {b.x + c.x, b.y + c.y, b.z + c.z},
                                                  {b.x - c.x, b.y - c.y, b.z - c.z}, {a.x - c.x, a.y - c.y, a.z - c.z},
                                                   mainTexture, {1, 1, 1, 1}, 0, 0, 1, 1, tracerAdditive);
                           const float fl = std::sqrt(fromCam.x * fromCam.x + fromCam.y * fromCam.y + fromCam.z * fromCam.z);
                           const float along = fl > 1e-5f
                               ? (dir.x * fromCam.x + dir.y * fromCam.y + dir.z * fromCam.z) / fl : 0.0f;
                           const uint32_t crossTexture = texture(1);
                           if (data.projectileRenderCross && crossTexture != UINT32_MAX &&
                               !(along > -data.projectileCrossViewAngle && along < data.projectileCrossViewAngle)) {
                               // A square of crossSize facing along the flight.
                               Point3F u = std::fabs(dir.y) < 0.9f ? Point3F{dir.z, 0.0f, -dir.x} : Point3F{1, 0, 0};
                               const float ul = std::sqrt(u.x * u.x + u.y * u.y + u.z * u.z);
                               u = {u.x / ul, u.y / ul, u.z / ul};
                               const Point3F v{dir.y * u.z - dir.z * u.y, dir.z * u.x - dir.x * u.z, dir.x * u.y - dir.y * u.x};
                               const float h = data.projectileCrossSize * 0.5f;
                               const Point3F m = materialPos;
                               r.drawTexturedQuad({m.x + (-u.x - v.x) * h, m.y + (-u.y - v.y) * h, m.z + (-u.z - v.z) * h},
                                                  {m.x + (u.x - v.x) * h, m.y + (u.y - v.y) * h, m.z + (u.z - v.z) * h},
                                                  {m.x + (u.x + v.x) * h, m.y + (u.y + v.y) * h, m.z + (u.z + v.z) * h},
                                                  {m.x + (-u.x + v.x) * h, m.y + (-u.y + v.y) * h, m.z + (-u.z + v.z) * h},
                                                   crossTexture, {1, 1, 1, 1}, 0, 0, 1, 1, tracerAdditive);
                           }
                       }
                   }
                   // LinearFlareProjectile::renderObject (t2-mapper flare.ts): the
                   // bolt's DTS (drawn with the ghost shapes), then numFlares spikes
                   // drawn additively with flareModTexture; a bolt without a DTS
                   // gets two additive flareBaseTexture billboards instead.
                   const bool linearFlare = data.projectileMaterial ==
                       V12::DecodedDataBlock::ProjectileMaterial::LinearFlare;
                   if (linearFlare) {
                       const ColorF flareColor{data.projectileMaterialColor[0], data.projectileMaterialColor[1],
                                               data.projectileMaterialColor[2], 1.0f};
                       const float scaleX = data.hasProjectileScale ? data.projectileScale.x : 1.0f;
                       const uint32_t modTexture = texture(0), baseTexture = texture(1);
                       if (data.shapeFile.empty() && modTexture != UINT32_MAX && baseTexture != UINT32_MAX) {
                           r.drawSprite(materialPos, 1.2f * scaleX,
                                        {std::sqrt(flareColor.r), std::sqrt(flareColor.g), std::sqrt(flareColor.b), 1.0f},
                                        baseTexture, true);
                           r.drawSprite(materialPos, 0.6f * scaleX, {1, 1, 1, 1}, baseTexture, true);
                       }
                       if (baseTexture != UINT32_MAX && modTexture != UINT32_MAX && data.projectileFlareCount > 0) {
                           uint32_t state = (uint32_t)idx * 2654435761u + (uint32_t)(demoTime * 977.0f) + 1u;
                           auto random = [&]() {
                               state ^= state << 13; state ^= state >> 17; state ^= state << 5;
                               return (float)(state & 0xffffff) / 16777216.0f;
                           };
                           const std::array<float, 3> sizes{data.projectileMaterialSizes[0],
                               data.projectileMaterialSizes[1], data.projectileMaterialSizes[2]};
                           auto& spikes = mg->flareSpikes;
                           if (spikes.size() != data.projectileFlareCount) {
                               spikes.clear();
                               for (uint32_t i = 0; i < data.projectileFlareCount && i < 64; ++i)
                                   spikes.push_back(FlareSpikes::spawn(sizes, random));
                           }
                           if (!demoMatchEnded) FlareSpikes::advance(spikes, demoInterpolationDt, sizes, random);
                           const auto tris = FlareSpikes::triangles(spikes);
                           for (size_t i = 0; i + 2 < tris.size(); i += 3) {
                               Point3F p[3];
                               float uv[3][2];
                               ColorF colors[3];
                               for (int k = 0; k < 3; ++k) {
                                   const auto& v = tris[i + k];
                                   p[k] = {materialPos.x + v.x, materialPos.y + v.y, materialPos.z + v.z};
                                   uv[k][0] = v.u; uv[k][1] = v.v;
                                   colors[k] = {flareColor.r * v.shade, flareColor.g * v.shade, flareColor.b * v.shade, 1.0f};
                               }
                               r.drawTexturedTriangle(p, uv, colors, modTexture, true);
                           }
                       }
                   }
                   // FlareProjectile: an additive flareTexture sprite of the
                   // datablock size (t2-mapper tracer.ts createSpriteView).
                    if (data.projectileMaterial == V12::DecodedDataBlock::ProjectileMaterial::Flare) {
                       const uint32_t flareTexture = texture(0);
                       if (flareTexture != UINT32_MAX)
                           r.drawSprite(materialPos, data.projectileMaterialSizes[0], {1.0f, 0.9f, 0.5f, 1.0f},
                                         flareTexture, true);
                    }
                    if (!blendWasOn) glDisable(GL_BLEND);
                    glBlendFuncSeparate((GLenum)blendSrcRGB, (GLenum)blendDstRGB,
                                        (GLenum)blendSrcAlpha, (GLenum)blendDstAlpha);
               }

                // TargetProjectile is the held targeting laser. Its datablock
                // and ghost endpoints carry the beam independently of the
                // server-side target markers, so render it as a live ribbon.
                if (ghostClassIs(g->className, "TargetProjectile") && g->hasBeam) {
                    const auto& dataBlocks = demoParser->getInitialBlock().dataBlocks;
                    const auto dataIt = g->hasDatablock
                        ? dataBlocks.find((uint32_t)g->datablockId) : dataBlocks.end();
                    const auto* beam = dataIt != dataBlocks.end() &&
                        dataIt->second.decoded.targetBeam.valid
                        ? &dataIt->second.decoded.targetBeam : nullptr;
                    if (!beam) continue;

                    Point3F start = Math::torquePointToYUp(
                        {g->beamStart.x, g->beamStart.y, g->beamStart.z});
                    if (g->linkSourceGhost >= 0) {
                        const GhostEntry* source = demoParser->getGhostTracker().getGhost(
                            g->linkSourceGhost);
                        const int slot = std::clamp(g->linkSourceSlot, 0, 7);
                        if (source && source->hasMuzzle[slot])
                            start = source->muzzlePos[slot];
                        else if (source)
                            start = Math::torquePointToYUp(
                                {source->renderPos.x, source->renderPos.y, source->renderPos.z});
                    }
                    const Point3F end = Math::torquePointToYUp(
                        {g->beamEnd.x, g->beamEnd.y, g->beamEnd.z});
                    const float dx = end.x - start.x, dy = end.y - start.y, dz = end.z - start.z;
                    const float length = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (length <= 0.001f) continue;

                    auto texture = [&](size_t index) -> uint32_t {
                        if (index >= beam->textures.size() || beam->textures[index].empty()) return 0;
                        std::vector<uint32_t> frames;
                        std::vector<float> durations;
                        r.loadTextureFrames(beam->textures[index].c_str(), frames, durations);
                        return frames.empty() ? 0u : frames.front();
                    };
                    const ColorF color{beam->color[0], beam->color[1], beam->color[2], 1.0f};
                    auto ribbon = [&](float width, uint32_t tex, const ColorF& tint,
                                      float u0, float u1) {
                        const auto quad = projectileBeamQuad(start, end, r.cameraPos, width);
                        if (quad.size() != 4) return false;
                        r.drawTexturedQuad(quad[0], quad[1], quad[2], quad[3], tex,
                                           tint, u0, 0.0f, u1, 1.0f, true);
                        return true;
                    };
                    const uint32_t gradient = texture(0);
                    if (gradient) {
                        ribbon(std::max(beam->startWidth, 0.02f), gradient,
                               {color.r, color.g, color.b, 0.9f}, 0.0f, 1.0f);
                    } else {
                        r.drawLine(start, end, color);
                    }
                    const uint32_t pulse = texture(2);
                    if (pulse) {
                        const float u0 = -beam->pulseSpeed * demoTime * 0.5f;
                        const float u1 = u0 + length * std::max(beam->pulseLength, 0.01f);
                        ribbon(std::max(beam->pulseWidth, 0.02f), pulse,
                               {color.r, color.g, color.b, 0.8f}, u0, u1);
                    }
                    if (g->beamTruncated) {
                        if (const uint32_t flare = texture(1))
                            r.drawSprite(end, 0.35f, color, flare, true);
                        const Point3F screen = worldToScreen(end, r.viewMatrix(),
                            r.projectionMatrix(), r.config().width, r.config().height);
                        if (screen.z >= -1.0f && screen.z <= 1.0f &&
                            screen.x >= 0.0f && screen.x <= r.config().width &&
                            screen.y >= 0.0f && screen.y <= r.config().height) {
                            ScreenSpace2D screenSpace(r);
                            constexpr float markerRadius = 6.0f;
                            r.drawLine({screen.x, screen.y - markerRadius, 0},
                                       {screen.x + markerRadius, screen.y, 0}, color);
                            r.drawLine({screen.x + markerRadius, screen.y, 0},
                                       {screen.x, screen.y + markerRadius, 0}, color);
                            r.drawLine({screen.x, screen.y + markerRadius, 0},
                                       {screen.x - markerRadius, screen.y, 0}, color);
                            r.drawLine({screen.x - markerRadius, screen.y, 0},
                                       {screen.x, screen.y - markerRadius, 0}, color);
                            if (Font* font = r.getFont()) {
                                const std::string distance =
                                    std::to_string((int)std::lround(length)) + "m";
                                font->render(distance.c_str(), screen.x + markerRadius + 3.0f,
                                             screen.y - 7.0f, color, 1.0f);
                            }
                        }
                    }
                    continue;
                }

                // ELF / repair link beams (ELFProjectile, RepairProjectile
                // renderObject): an additive ribbon bowing from the source's
                // muzzle through muzzle + aim x length to the end point, its
                // texture scrolling with age, and an impact flare. ELF adds
                // three jittered lightning ribbons re-seeded at 15 Hz; the
                // repair end chases hits on the target along the aim ray.
                if (demoParser && (ghostClassIs(g->className, "ELFProjectile") ||
                                   ghostClassIs(g->className, "RepairProjectile"))) {
                    const auto& dataBlocks = demoParser->getInitialBlock().dataBlocks;
                    auto dataIt = g->hasDatablock ? dataBlocks.find((uint32_t)g->datablockId)
                                                  : dataBlocks.end();
                    const auto* link = dataIt != dataBlocks.end() && dataIt->second.decoded.linkBeam.valid
                        ? &dataIt->second.decoded.linkBeam : nullptr;
                    const GhostEntry* source = demoParser->getGhostTracker().getGhost(g->linkSourceGhost);
                    const GhostEntry* target = demoParser->getGhostTracker().getGhost(g->linkTargetGhost);
                    if (!link || !source || !target) continue;
                    const int slot = std::clamp(g->linkSourceSlot, 0, 7);
                    const Point3F start = source->hasMuzzle[slot] ? source->muzzlePos[slot]
                        : Math::torquePointToYUp({source->renderPos.x, source->renderPos.y, source->renderPos.z});
                    Point3F aim;
                    if (ObserverParity::isPlayerClass(source->className)) {
                        float maxLookAngle = 0.0f;
                        auto sourceData = source->hasDatablock
                            ? dataBlocks.find((uint32_t)source->datablockId) : dataBlocks.end();
                        if (sourceData != dataBlocks.end()) maxLookAngle = sourceData->second.decoded.playerMaxLookAngle;
                        aim = Math::torquePointToYUp(playerAimDirection(
                            source->bodyYaw, source->headYaw, source->headPitch, maxLookAngle));
                    } else if (source->hasMuzzle[slot]) {
                        aim = source->muzzleDir[slot];
                    } else {
                        const QuatF q(source->rotation.x, source->rotation.y, source->rotation.z, source->rotation.w);
                        aim = Math::torquePointToYUp(Math::torqueQuaternionMatrix(q).transformNormal({0, 1, 0}));
                    }
                    {
                        const float l = std::sqrt(aim.x * aim.x + aim.y * aim.y + aim.z * aim.z);
                        aim = l > 1e-6f ? Point3F{aim.x / l, aim.y / l, aim.z / l} : Point3F{0, 0, -1};
                    }
                    const float now = demoMatchEnded ? demoMatchEndedAt : demoTime;
                    Point3F end;
                    if (link->elf) {
                        end = Math::torquePointToYUp({target->renderPos.x, target->renderPos.y, target->renderPos.z});
                        end.y += 1.0f;
                    } else {
                        // Cast the aim ray against the target's render shape.
                        const Point3F rayEnd{start.x + aim.x * link->beamRange,
                                             start.y + aim.y * link->beamRange,
                                             start.z + aim.z * link->beamRange};
                        float hitT = -1.0f;
                        if (target->shape && target->hasRenderModel) {
                            const float* box = nullptr;
                            if (ObserverParity::isPlayerClass(target->className) && target->hasDatablock) {
                                auto targetData = dataBlocks.find((uint32_t)target->datablockId);
                                if (targetData != dataBlocks.end() && targetData->second.decoded.isPlayerData)
                                    box = targetData->second.decoded.playerBoxSize;
                            }
                            // Player::castRay only hits an enabled (alive) player.
                            if (!box || target->damageState < 1)
                                hitT = raycastShape(*target->shape, target->renderModel, start, rayEnd, box);
                        }
                        if (mg->repairTarget != g->linkTargetGhost || now < mg->repairLastTime) {
                            mg->repairTarget = g->linkTargetGhost;
                            mg->repairHasHit = false;
                            mg->repairLastTime = -1.0f;
                        }
                        RepairEndpoint endpoint{mg->repairCurrent, mg->repairDesired, mg->repairHasHit};
                        const Point3F hit{start.x + (rayEnd.x - start.x) * hitT,
                                          start.y + (rayEnd.y - start.y) * hitT,
                                          start.z + (rayEnd.z - start.z) * hitT};
                        endpoint.step(hitT >= 0.0f, hit,
                                      mg->repairLastTime < 0.0f ? 0.0f : now - mg->repairLastTime);
                        mg->repairCurrent = endpoint.current;
                        mg->repairDesired = endpoint.desired;
                        mg->repairHasHit = endpoint.hasHit;
                        mg->repairLastTime = now;
                        if (!endpoint.hasHit ||
                            !repairWithinCutoff(start, endpoint.current, aim, link->cutoffAngle)) continue;
                        end = endpoint.current;
                    }
                    const float dx = end.x - start.x, dy = end.y - start.y, dz = end.z - start.z;
                    const float length = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (length < 1e-6f) continue;
                    const Point3F control = linkBeamControl(start, aim, length);
                    auto textureFor = [&](const std::string& name) -> uint32_t {
                        if (name.empty()) return 0;
                        std::vector<uint32_t> frames;
                        std::vector<float> durations;
                        r.loadTextureFrames(name.c_str(), frames, durations);
                        return frames.empty() ? 0u : frames.front();
                    };
                    // Camera-facing ribbon through `count` samples.
                    auto ribbon = [&](auto&& sample, int count, float halfWidth, uint32_t texture,
                                      const ColorF& tint, float u0, float uLength) {
                        Point3F prevPos{}, prevCross{};
                        float prevU = 0.0f;
                        for (int i = 0; i < count; ++i) {
                            const float t = count > 1 ? (float)i / (float)(count - 1) : 0.0f;
                            const Point3F p = sample(t);
                            const Point3F q = i == count - 1 ? sample(t - 0.5f / count) : sample(t + 0.5f / count);
                            const Point3F tangent = i == count - 1
                                ? Point3F{p.x - q.x, p.y - q.y, p.z - q.z} : Point3F{q.x - p.x, q.y - p.y, q.z - p.z};
                            const Point3F v{p.x - r.cameraPos.x, p.y - r.cameraPos.y, p.z - r.cameraPos.z};
                            Point3F c{v.y * tangent.z - v.z * tangent.y, v.z * tangent.x - v.x * tangent.z,
                                      v.x * tangent.y - v.y * tangent.x};
                            float cl = std::sqrt(c.x * c.x + c.y * c.y + c.z * c.z);
                            if (cl < 1e-5f) { c = {0, 1, 0}; cl = 1.0f; }
                            c = {c.x / cl * halfWidth, c.y / cl * halfWidth, c.z / cl * halfWidth};
                            const float u = u0 + uLength * t;
                            if (i > 0)
                                r.drawTexturedQuad({prevPos.x + prevCross.x, prevPos.y + prevCross.y, prevPos.z + prevCross.z},
                                                   {p.x + c.x, p.y + c.y, p.z + c.z},
                                                   {p.x - c.x, p.y - c.y, p.z - c.z},
                                                   {prevPos.x - prevCross.x, prevPos.y - prevCross.y, prevPos.z - prevCross.z},
                                                   texture, tint, prevU, 0.0f, u, 1.0f, true);
                            prevPos = p; prevCross = c; prevU = u;
                        }
                    };
                    auto beamSample = [&](float t) { return linkBeamSample(start, control, end, t); };
                    const float age = std::max(0.0f, now - mg->spawnTime);
                    if (const uint32_t texture = textureFor(link->texture))
                        ribbon(beamSample, link->elf ? 16 : 20, link->width * 0.5f, texture,
                               {1, 1, 1, link->elf ? 1.0f : 0.75f}, -age * link->scrollSpeed,
                               length * link->texRepeat);
                    if (link->elf) {
                        if (const uint32_t lightning = textureFor(link->lightningTexture)) {
                            constexpr int points = 16;
                            const uint32_t seed = (uint32_t)(now * 15.0f) * 2654435761u + (uint32_t)idx * 40503u;
                            for (int strand = 0; strand < 3; ++strand) {
                                Point3F offsets[points]{};
                                uint32_t state = seed + (uint32_t)strand * 97u + 1u;
                                auto random = [&]() {
                                    state ^= state << 13; state ^= state >> 17; state ^= state << 5;
                                    return (float)(state & 0xffffff) / 8388608.0f - 1.0f;
                                };
                                for (int i = 1; i + 1 < points; ++i) {
                                    Point3F o{random(), random(), random()};
                                    const float ol = std::sqrt(o.x * o.x + o.y * o.y + o.z * o.z);
                                    const float k = ol > 1e-5f ? link->lightningDist / ol : 0.0f;
                                    offsets[i] = {o.x * k, o.y * k, o.z * k};
                                }
                                ribbon([&](float t) {
                                    Point3F p = beamSample(t);
                                    const int i = std::clamp((int)std::lround(t * (points - 1)), 0, points - 1);
                                    return Point3F{p.x + offsets[i].x, p.y + offsets[i].y, p.z + offsets[i].z};
                                }, points, link->lightningWidth * 0.5f, lightning, {1, 1, 1, 1}, 0.0f, 1.0f);
                            }
                        }
                    }
                    // Impact flare; the repair flare hides when viewed from behind.
                    if (const uint32_t flare = textureFor(link->flareTexture)) {
                        bool flareVisible = true;
                        if (!link->elf) {
                            Point3F toEnd{end.x - r.cameraPos.x, end.y - r.cameraPos.y, end.z - r.cameraPos.z};
                            const float te = std::sqrt(toEnd.x * toEnd.x + toEnd.y * toEnd.y + toEnd.z * toEnd.z);
                            const float dotBack = te > 1e-5f
                                ? (dx * toEnd.x + dy * toEnd.y + dz * toEnd.z) / (length * te) : 1.0f;
                            flareVisible = dotBack >= -0.75f;
                        }
                        if (flareVisible) r.drawSprite(end, link->elf ? 0.5f : 0.6f, {1, 1, 1, 1}, flare, true);
                    }
                    continue;
                }

                // SniperProjectile::renderObject: a camera-facing ribbon from
                // muzzle to impact for fadeTime seconds, alpha 1 - t. The core
                // (last texture) widens startWidth -> endWidth; the beamColor
                // overlay is 25% wider, its texture steps through the rip
                // sequence and its U scrolls the pulse toward the target.
                // Beams are drawn without fog.
                if (ghostClassIs(g->className, "SniperProjectile")) {
                    const auto& dataBlocks = demoParser->getInitialBlock().dataBlocks;
                    auto dataIt = g->hasDatablock ? dataBlocks.find((uint32_t)g->datablockId)
                                                  : dataBlocks.end();
                    const auto* beam = dataIt != dataBlocks.end() &&
                        dataIt->second.decoded.sniperBeam.valid &&
                        dataIt->second.decoded.sniperBeam.textures.size() >= 12
                        ? &dataIt->second.decoded.sniperBeam : nullptr;
                    if (!beam || !g->hasBeam) continue;
                    const float now = demoMatchEnded ? demoMatchEndedAt : demoTime;
                    const float elapsed = now - mg->spawnTime;
                    const float t = elapsed / std::max(0.001f, beam->fadeTime);
                    if (t < 0.0f || t >= 1.0f) continue;
                    const Point3F a = Math::torquePointToYUp({g->beamStart.x, g->beamStart.y, g->beamStart.z});
                    const Point3F b = Math::torquePointToYUp({g->beamEnd.x, g->beamEnd.y, g->beamEnd.z});
                    Point3F dir{b.x - a.x, b.y - a.y, b.z - a.z};
                    const float length = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
                    if (length < 1e-3f) continue;
                    dir = {dir.x / length, dir.y / length, dir.z / length};
                    const Point3F fromCam{a.x - r.cameraPos.x, a.y - r.cameraPos.y, a.z - r.cameraPos.z};
                    Point3F cross{fromCam.y * dir.z - fromCam.z * dir.y,
                                  fromCam.z * dir.x - fromCam.x * dir.z,
                                  fromCam.x * dir.y - fromCam.y * dir.x};
                    float crossLength = std::sqrt(cross.x * cross.x + cross.y * cross.y + cross.z * cross.z);
                    if (crossLength < 1e-4f) { cross = {dir.z, 0.0f, -dir.x}; crossLength = std::sqrt(cross.x * cross.x + cross.z * cross.z); }
                    if (crossLength < 1e-4f) { cross = {1, 0, 0}; crossLength = 1.0f; }
                    cross = {cross.x / crossLength, cross.y / crossLength, cross.z / crossLength};
                    auto texture = [&](size_t index) -> uint32_t {
                        std::vector<uint32_t> frames;
                        std::vector<float> durations;
                        r.loadTextureFrames(beam->textures[index].c_str(), frames, durations);
                        return frames.empty() ? 0u : frames.front();
                    };
                    auto quad = [&](float width, uint32_t tex, const ColorF& tint, float u0, float u1) {
                        const Point3F h{cross.x * width * 0.5f, cross.y * width * 0.5f, cross.z * width * 0.5f};
                        r.drawTexturedQuad({a.x + h.x, a.y + h.y, a.z + h.z}, {b.x + h.x, b.y + h.y, b.z + h.z},
                                           {b.x - h.x, b.y - h.y, b.z - h.z}, {a.x - h.x, a.y - h.y, a.z - h.z},
                                           tex, tint, u0, 0.0f, u1, 1.0f, false);
                    };
                    const float width = beam->startWidth + (beam->endWidth - beam->startWidth) * t;
                    const float alpha = 1.0f - t;
                    if (const uint32_t core = texture(11))
                        quad(width, core, {1, 1, 1, alpha}, 0.0f, 1.0f);
                    const size_t rip = 1 + (size_t)std::clamp((int)std::lround(t * 10.0f + 1.0f) - 1, 0, 10);
                    const float u0 = -beam->pulseSpeed * elapsed * 0.5f;
                    if (const uint32_t pulse = texture(rip))
                        quad(width * 1.25f, pulse, {beam->color[0], beam->color[1], beam->color[2], alpha},
                             u0, u0 + length * beam->pulseLength);
                    continue;
                }

                // ShockLanceProjectile (renderObject / advanceTime, t2-mapper
                // shockLance.ts), additive, unfogged. A pinned bolt keeps the
                // ghost's start/end and draws two textured strips widening
                // startWidth -> endWidth over zapDuration (alpha 0 at the muzzle,
                // 1 - age/zapDuration at the target, U scrolling boltSpeed x age
                // with texWrap repeats) and two lightning ribbons regenerated at
                // lightningFreq; a miss only sparks 0.2 m from the live muzzle.
                if (ghostClassIs(g->className, "ShockLanceProjectile") && g->hasBeam) {
                    const auto& dataBlocks = demoParser->getInitialBlock().dataBlocks;
                    auto dataIt = g->hasDatablock ? dataBlocks.find((uint32_t)g->datablockId)
                                                  : dataBlocks.end();
                    const auto* lance = dataIt != dataBlocks.end() && dataIt->second.decoded.shockLance.valid &&
                        !dataIt->second.decoded.shockLance.textures.empty()
                        ? &dataIt->second.decoded.shockLance : nullptr;
                    if (!lance) continue;
                    const float now = demoMatchEnded ? demoMatchEndedAt : demoTime;
                    if (mg->shockFresh) {
                        mg->shockFresh = false;
                        mg->spawnTime = now;
                        mg->shockRegenTimer = 0.0f;
                        mg->shockLastTime = -1.0f;
                        mg->shockBolts[0].clear(); mg->shockBolts[1].clear();
                    }
                    const float zapDuration = std::max(1e-3f, lance->zapDuration);
                    const float age = now - mg->spawnTime;
                    if (age < 0.0f || age >= zapDuration) continue;
                    const float fade = 1.0f - age / zapDuration;
                    Point3F start = Math::torquePointToYUp({g->beamStart.x, g->beamStart.y, g->beamStart.z});
                    Point3F end = Math::torquePointToYUp({g->beamEnd.x, g->beamEnd.y, g->beamEnd.z});
                    float density = lance->lightningDensity, amp = lance->lightningAmp;
                    if (!g->beamHit) {
                        density = 20.0f; amp = 0.1f;
                        const GhostEntry* source = demoParser->getGhostTracker().getGhost(g->linkSourceGhost);
                        if (source) {
                            const int slot = std::clamp(g->linkSourceSlot, 0, 7);
                            if (source->hasMuzzle[slot]) start = source->muzzlePos[slot];
                            Point3F aim;
                            if (ObserverParity::isPlayerClass(source->className)) {
                                float maxLookAngle = 0.0f;
                                auto sourceData = source->hasDatablock
                                    ? dataBlocks.find((uint32_t)source->datablockId) : dataBlocks.end();
                                if (sourceData != dataBlocks.end()) maxLookAngle = sourceData->second.decoded.playerMaxLookAngle;
                                aim = Math::torquePointToYUp(playerAimDirection(
                                    source->bodyYaw, source->headYaw, source->headPitch, maxLookAngle));
                            } else {
                                aim = source->hasMuzzle[slot] ? source->muzzleDir[slot] : Point3F{0, 0, -1};
                            }
                            const float al = std::sqrt(aim.x * aim.x + aim.y * aim.y + aim.z * aim.z);
                            if (al > 1e-6f) aim = {aim.x / al, aim.y / al, aim.z / al};
                            end = {start.x + aim.x * 0.2f, start.y + aim.y * 0.2f, start.z + aim.z * 0.2f};
                        }
                    }
                    Point3F dir{end.x - start.x, end.y - start.y, end.z - start.z};
                    const float length = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
                    if (length < 1e-4f) continue;
                    dir = {dir.x / length, dir.y / length, dir.z / length};
                    // Bolt frame: +X along the bolt.
                    Point3F axisY = std::fabs(dir.y) < 0.9f ? Point3F{0, 1, 0} : Point3F{1, 0, 0};
                    Point3F axisZ{dir.y * axisY.z - dir.z * axisY.y, dir.z * axisY.x - dir.x * axisY.z,
                                  dir.x * axisY.y - dir.y * axisY.x};
                    const float zl = std::sqrt(axisZ.x * axisZ.x + axisZ.y * axisZ.y + axisZ.z * axisZ.z);
                    axisZ = {axisZ.x / zl, axisZ.y / zl, axisZ.z / zl};
                    axisY = {axisZ.y * dir.z - axisZ.z * dir.y, axisZ.z * dir.x - axisZ.x * dir.z,
                             axisZ.x * dir.y - axisZ.y * dir.x};
                    auto toWorld = [&](const Point3F& p) {
                        return Point3F{start.x + dir.x * p.x + axisY.x * p.y + axisZ.x * p.z,
                                       start.y + dir.y * p.x + axisY.y * p.y + axisZ.y * p.z,
                                       start.z + dir.z * p.x + axisY.z * p.y + axisZ.z * p.z};
                    };
                    // Regenerate at lightningFreq once each period has elapsed.
                    float regenDt = mg->shockLastTime < 0.0f ? age : now - mg->shockLastTime;
                    if (regenDt < 0.0f || regenDt > 1.0f) regenDt = 0.0f;
                    mg->shockLastTime = now;
                    mg->shockRegenTimer += regenDt;
                    const float period = 1.0f / std::max(lance->lightningFreq, 1e-3f);
                    if (mg->shockRegenTimer >= period) {
                        mg->shockRegenTimer -= period;
                        uint32_t state = (uint32_t)(now * 1000.0f) * 2654435761u + (uint32_t)idx * 97u + 1u;
                        auto random = [&]() {
                            state ^= state << 13; state ^= state >> 17; state ^= state << 5;
                            return (float)(state & 0xffffff) / 16777216.0f;
                        };
                        for (auto& bolt : mg->shockBolts) bolt = shockLightningPoints(length, density, amp, random);
                    }
                    auto textureFor = [&](const std::string& name) -> uint32_t {
                        std::vector<uint32_t> frames;
                        std::vector<float> durations;
                        r.loadTextureFrames(name.c_str(), frames, durations);
                        return frames.empty() ? 0u : frames.front();
                    };
                    const uint32_t beamTexture = textureFor(lance->textures.back());
                    // A pinned bolt zaps the struck object (drawn with it).
                    if (g->beamHit && g->linkTargetGhost >= 0) {
                        ShockZapRequest& zap = shockZapRequests()[g->linkTargetGhost];
                        zap.spawnTime = mg->spawnTime;
                        zap.zapDuration = zapDuration;
                        if (zap.textures.empty())
                            for (const std::string& name : lance->textures) zap.textures.push_back(textureFor(name));
                    }
                    // Lightning ribbons; the engine sides each local point against
                    // the world camera position.
                    const float halfLightning = lance->lightningWidth * 0.5f;
                    for (const auto& bolt : mg->shockBolts) {
                        if (bolt.size() < 2) continue;
                        Point3F prevA{}, prevB{};
                        for (size_t i = 0; i < bolt.size(); ++i) {
                            const Point3F& p = bolt[i];
                            Point3F seg = i + 1 == bolt.size()
                                ? Point3F{p.x - bolt[i - 1].x, p.y - bolt[i - 1].y, p.z - bolt[i - 1].z}
                                : Point3F{bolt[i + 1].x - p.x, bolt[i + 1].y - p.y, bolt[i + 1].z - p.z};
                            const float sl = std::sqrt(seg.x * seg.x + seg.y * seg.y + seg.z * seg.z);
                            if (sl * sl > 1e-4f) seg = {seg.x / sl, seg.y / sl, seg.z / sl};
                            const Point3F toCam{p.x - r.cameraPos.x, p.y - r.cameraPos.y, p.z - r.cameraPos.z};
                            Point3F side{toCam.y * seg.z - toCam.z * seg.y, toCam.z * seg.x - toCam.x * seg.z,
                                         toCam.x * seg.y - toCam.y * seg.x};
                            const float sideLength = std::sqrt(side.x * side.x + side.y * side.y + side.z * side.z);
                            if (sideLength * sideLength > 1e-4f)
                                side = {side.x / sideLength, side.y / sideLength, side.z / sideLength};
                            side = {side.x * halfLightning, side.y * halfLightning, side.z * halfLightning};
                            const Point3F a = toWorld({p.x - side.x, p.y - side.y, p.z - side.z});
                            const Point3F b = toWorld({p.x + side.x, p.y + side.y, p.z + side.z});
                            if (i > 0) {
                                const float u0 = (float)((i - 1) & 1), u1 = (float)(i & 1);
                                r.drawTexturedQuad(prevB, b, a, prevA, beamTexture, {1, 1, 1, fade},
                                                   u0, 0.0f, u1, 1.0f, true);
                            }
                            prevA = a; prevB = b;
                        }
                    }
                    if (g->beamHit) {
                        const Point3F fromCam{start.x - r.cameraPos.x, start.y - r.cameraPos.y, start.z - r.cameraPos.z};
                        Point3F right{fromCam.y * dir.z - fromCam.z * dir.y, fromCam.z * dir.x - fromCam.x * dir.z,
                                      fromCam.x * dir.y - fromCam.y * dir.x};
                        const float rl = std::sqrt(right.x * right.x + right.y * right.y + right.z * right.z);
                        if (rl > 1e-4f) right = {right.x / rl, right.y / rl, right.z / rl};
                        for (int i = 0; i < 2; ++i) {
                            const float halfWidth = 0.5f * (lance->startWidth[i] +
                                (lance->endWidth[i] - lance->startWidth[i]) / zapDuration * age);
                            const Point3F h{right.x * halfWidth, right.y * halfWidth, right.z * halfWidth};
                            const float u0 = lance->boltSpeed[i] * age;
                            const ColorF colors[4] = {{1, 1, 1, 0}, {1, 1, 1, fade}, {1, 1, 1, fade}, {1, 1, 1, 0}};
                            r.drawTexturedQuadColors({start.x + h.x, start.y + h.y, start.z + h.z},
                                                     {end.x + h.x, end.y + h.y, end.z + h.z},
                                                     {end.x - h.x, end.y - h.y, end.z - h.z},
                                                     {start.x - h.x, start.y - h.y, start.z - h.z},
                                                     beamTexture, colors, u0, 0.0f, u0 - lance->texWrap[i], 1.0f, true);
                        }
                    }
                    continue;
                }

            stageMark("resolve");
            // Resolve the shape against the ghost's current datablock. Player
            // armor switches replace PlayerData on the ghost while preserving
            // its id, so a one-time shape load leaves the old armor visible.
            DTSShape* shape = const_cast<DTSShape*>(g->shape);
            // Projectiles are effects unless their datablock names a shape
            // (the disc, missile, mortar shell): Projectile::prepRenderImage
            // draws projectileShapeName.
            const bool projectileShape = isProjectile && visualData && !visualData->shapeFile.empty();
            if ((!isEffectOnlyGhostClass(g->className) || projectileShape) && !g->className.empty())
                shape = resolveDemoGhostShape(*mg, idx);

            stageMark("shadowSubmitPrep");
            // Players and vehicles cast projected shadows; a mounted object's
            // shadow belongs to its vehicle.
            static std::vector<ShadowCaptureDraw> shadowDraws;
            shadowDraws.clear();
            bool shadowCaster = false;
            Point3F shadowCenter{};
            float shadowRadius = 0.0f;
            // A shocklance zap redraws the struck object's own meshes (not its
            // mounted images): the draws captured before the images.
            bool zapTarget = false;
            Point3F zapOrigin{};
            size_t zapDrawCount = 0;
            if (shape && shape->loaded) {
                stageMark("skin");
                // Apply skin textures on first render (player ghosts only)
                if (!mg->skinApplied && !g->skinName.empty() &&
                    ObserverParity::isPlayerClass(g->className)) {
                    // demoShapeCache holds one shape per (class, datablock, skin), so a respawned
                    // ghost reuses textures an earlier ghost already applied: redoing it reads and
                    // decodes every skin texture again (~300 ms per bot respawn).
                    auto applied = s_demoSkinApplied.find(shape);
                    if (applied == s_demoSkinApplied.end() || applied->second != g->skinName) {
                        if (shape->applySkin(g->skinName))
                            Console::instance().printf(LogLevel::Debug,
                                "Ghost[%d]: applied skin '%s' to shape '%s'",
                                idx, g->skinName.c_str(), shape->name.c_str());
                        s_demoSkinApplied[shape] = g->skinName;
                    }
                    mg->skinApplied = true;
                }

                stageMark("matrix");
                const bool isPlayer = ObserverParity::isPlayerClass(g->className);
                if (isPlayer && idx == controlGhostIndex && demoHasOrientation && g->mountObject < 0) {
                    const float half = renderViewYaw() * 0.5f;
                    mg->renderRotation = {0.0f, 0.0f, std::sin(half), std::cos(half)};
                    mg->headPitch = std::clamp(renderViewPitch() / (Math::PI * 0.494f), -1.0f, 1.0f);
                }
                MatrixF model = demoGhostModel(*g, idx, *shape, rp, isProjectile);
                Point3F renderPosition = Math::torquePointToYUp({rp.x, rp.y, rp.z});
                // ShapeBase::getMountTransform: use the parent's pose from this draw.
                if (hasCurrentSeat) {
                    model = mounts->second.frame[g->mountNode];
                    renderPosition = {model.m[0][3], model.m[1][3], model.m[2][3]};
                }
                if (isProjectile && getenv("TORCH_PROJ_TRACE"))
                    fprintf(stderr, "PSHAPE idx=%d shape=%s at=%.1f,%.1f,%.1f\n", idx, shape->name.c_str(),
                            model.m[0][3], model.m[1][3], model.m[2][3]);
                r.setModel(model * shape->upOrientation());
                {
                    const auto& blocks = demoParser->getInitialBlock().dataBlocks;
                    auto block = g->hasDatablock ? blocks.find((uint32_t)g->datablockId) : blocks.end();
                    // $pref::environmentMaps (Graphics tab) turns shape environment maps off.
                    shape->emapEnabled = block != blocks.end() && block->second.decoded.shapeEmap &&
                                         prefEnabled("$pref::environmentMaps");
                }
                // Cached only for consumers that cannot build a pose before drawing.
                demoBoxCenters[idx] = {g->lifetime,
                    (model * shape->upOrientation()).transform(demoShapeBoundsCenter(*shape))};
                shadowCaster = (isPlayer || ObserverParity::isVehicleClass(g->className)) &&
                               g->mountObject < 0;
                zapTarget = shockZapRequests().count(idx) != 0;
                zapOrigin = renderPosition;
                if (zapTarget) r.shadowCapture = &shadowDraws;
                if (shadowCaster) {
                    // TSShape::bounds: centre and half diagonal.
                    const MatrixF shapeModel = model * shape->upOrientation();
                    Point3F localCenter = shape->boundsCenter();
                    shadowRadius = shape->boundsRadius();
                    if (shape->hasHeaderBounds) {
                        const Point3F& lo = shape->headerBoundsMin;
                        const Point3F& hi = shape->headerBoundsMax;
                        localCenter = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
                        shadowRadius = 0.5f * std::sqrt((hi.x - lo.x) * (hi.x - lo.x) +
                                                        (hi.y - lo.y) * (hi.y - lo.y) +
                                                        (hi.z - lo.z) * (hi.z - lo.z));
                    }
                    shadowCenter = shapeModel.transform(localCenter);
                    r.shadowCapture = &shadowDraws;
                }

                // Appearance comes from native material and skin data only.
                if (defShader) defShader->setUniform("uTint", ColorF{1, 1, 1, 1});

                // ShapeBase replaces the normal material map with the engine's
                // special/cloakTexture.
                Texture* cloakTexture = nullptr;
                // ShapeBase::updateCloak: mCloakLevel ramps 0 -> 1 over 0.5 s.
                if (!demoMatchEnded)
                    mg->cloakLevel = std::clamp(mg->cloakLevel + (g->cloaked ? 1.0f : -1.0f) *
                                                demoInterpolationDt / 0.5f, 0.0f, 1.0f);
                if (mg->cloakLevel > 0.0f) cloakTexture = r.loadTexture("textures/special/cloakTexture.png");
                shape->cloakTextureOverride = cloakTexture && cloakTexture->loaded ? cloakTexture : nullptr;

                // ShapeBase::renderObject: vertex alpha 0.125 + (1 - level) x 0.875.
                shape->alphaScale = mg->cloakLevel > 0.0f ? 0.125f + (1.0f - mg->cloakLevel) * 0.875f : 1.0f;
                // mFadeVal: a timed fade runs from its receipt; the shape's
                // alpha scales by it (0 draws nothing).
                {
                    const float now = demoMatchEnded ? demoMatchEndedAt : demoTime;
                    if (mg->fading) {
                        if (mg->fadeFresh) { mg->fadeStart = now; mg->fadeFresh = false; }
                        const float t = mg->fadeTime > 0.0f ? (now - mg->fadeStart) / mg->fadeTime : 1.0f;
                        if (t >= 1.0f || t < 0.0f) {
                            mg->fadeVal = mg->fadeOut ? 0.0f : 1.0f;
                            mg->fading = false;
                        } else {
                            mg->fadeVal = mg->fadeOut ? 1.0f - t : t;
                        }
                    }
                    if (!mg->cloaked) shape->alphaScale *= mg->fadeVal;
                    // ShapeBase::renderObject: a Destroyed shape whose datablock
                    // clears renderWhenDestroyed, or a blown-apart player,
                    // is not drawn.
                    if (g->hasDatablock) {
                        const auto& shapeBlocks = demoParser->getInitialBlock().dataBlocks;
                        auto shapeBlock = shapeBlocks.find((uint32_t)g->datablockId);
                        if (shapeBlock != shapeBlocks.end() &&
                            ((g->damageState == 2 && !shapeBlock->second.decoded.shapeRenderWhenDestroyed) ||
                             (g->blowApart && ObserverParity::isPlayerClass(g->className))))
                            shape->alphaScale = 0.0f;
                    }
                    // Item::registerLights: the ItemData light at the world
                    // box centre, skipped for a lightOnlyStatic item that is
                    // not static; pulsing lights follow sin(pi t / lightTime).
                    const auto& blocks = demoParser->getInitialBlock().dataBlocks;
                    auto block = g->hasDatablock ? blocks.find((uint32_t)g->datablockId) : blocks.end();
                    if (block != blocks.end() && ghostClassIs(g->className, "Item")) {
                        const auto& data = block->second.decoded;
                        if (data.shapeLightType > 0 && data.shapeLightRadius > 0.0f &&
                            !(data.shapeLightOnlyStatic && !g->itemStatic)) {
                            float intensity = mg->fadeVal;
                            if (data.shapeLightType == 2 && data.shapeLightTimeMS > 0) {
                                const float pulse = 0.5f + 0.5f * std::sin(Math::PI * now * 1000.0f /
                                                                           (float)data.shapeLightTimeMS);
                                intensity *= 0.15f + pulse * 0.85f;
                            }
                            Point3F localCenter = shape->boundsCenter();
                            if (shape->hasHeaderBounds) {
                                const Point3F& lo = shape->headerBoundsMin;
                                const Point3F& hi = shape->headerBoundsMax;
                                localCenter = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
                            }
                            const Point3F at = (model * shape->upOrientation()).transform(localCenter);
                            const auto& c = data.shapeLightColor;
                            if (intensity > 0.0f)
                                demoLights.push_back({at.x, at.y, at.z, c[0] * intensity, c[1] * intensity,
                                                      c[2] * intensity, data.shapeLightRadius});
                        }
                    }
                }

                stageMark("selectAnim");
                // Select the sequence by the index transmitted in the
                // ShapeBase thread state. The DTS owns its sequence names.
                const DTSShape::Animation* animation = nullptr;
                float animationPosition = 0.0f;
                bool isTurret = isTurretGhostClass(g->className);
                // Players animate from the PlayerData action table: the
                // server's wired action (deaths, taunts) or the client-picked
                // movement action.
                const bool playerAnimated = isPlayer && !shape->actionTable.empty();
                const float animationNow = demoMatchEnded ? demoMatchEndedAt : demoTime;
                float animationPhase = -1.0f; // unwrapped for cyclic clips
                if (playerAnimated) {
                    const auto& table = shape->actionTable;
                    auto tableAnimation = [&](int action) -> int {
                        return action >= 0 && action < (int)table.size() ? table[action] : -1;
                    };
                    float actionEnd = -1.0f;
                    if (g->actionAnim >= 0 &&
                        (g->actionAnim >= PlayerAnimation::NumTableActions || g->damageState >= 1)) {
                        const int index = tableAnimation(g->actionAnim);
                        if (index >= 0 && index < (int)shape->animations.size()) {
                            const auto& clip = shape->animations[index];
                            const float position = PlayerAnimation::sampleActionPosition(
                                g->actionAnimPos, g->actionAtEnd, g->actionTime, animationNow, clip.duration);
                            actionEnd = g->actionTime + clip.duration *
                                (1.0f - (g->actionAtEnd ? 1.0f : g->actionAnimPos));
                            const bool holds = g->actionHoldAtEnd || g->mountObject >= 0 ||
                                g->damageState >= 1;
                            if (position < 1.0f || holds) {
                                animation = &clip;
                                animationPosition = position;
                                animationPhase = position;
                            }
                        }
                    }
                    if (!animation) {
                        const int action = g->moveAnimValid ? g->moveAction
                                                            : (int)PlayerAnimation::Root;
                        const int index = tableAnimation(action);
                        if (index >= 0 && index < (int)shape->animations.size()) {
                            const auto& clip = shape->animations[index];
                            const float start = std::max(g->moveStartTime, actionEnd);
                            const float cycles = clip.duration > 0.0f
                                ? std::max(0.0f, animationNow - start) * g->moveTimeScale / clip.duration
                                : 0.0f;
                            animation = &clip;
                            animationPosition = clip.looping
                                ? cycles - std::floor(cycles)
                                : std::clamp(cycles, 0.0f, 1.0f);
                            animationPhase = clip.looping ? cycles : animationPosition;
                        }
                    }
                }
                // Player::updateActionThread: a foot trigger (1 left, 2 right)
                // drops a foot puff and footprint where the foot meets terrain.
                if (playerAnimated && animation && !demoMatchEnded && w && g->hasDatablock) {
                    if (animation != mg->footClip) {
                        mg->footState = DTSTriggers::advance(animation->triggers, 0.0f, animationPhase,
                                                             animation->looping, mg->footState);
                        mg->footClip = animation;
                    } else {
                        mg->footState = DTSTriggers::advance(animation->triggers, mg->footPhase, animationPhase,
                                                             animation->looping, mg->footState);
                    }
                    mg->footPhase = animationPhase;
                                        const uint32_t foot = (mg->footState & 1) ? 1u : (mg->footState & 2) ? 2u : 0u;
                    const auto& blocks = demoParser->getInitialBlock().dataBlocks;
                    auto block = blocks.find((uint32_t)g->datablockId);
                    const MatrixF shapeFrame = model * shape->upOrientation();
                    if (foot && block != blocks.end() && block->second.decoded.isPlayerData) {
                        mg->footState &= ~foot;
                        const auto& data = block->second.decoded;
                        const bool left = foot == 1;
                        const float offset = (left ? -1.0f : 1.0f) * data.playerDecalOffset;
                        // The DTS loader's local frame swaps Torque's y and z.
                        const Point3F pos = shapeFrame.transform({offset, 0.0f, 0.0f});
                        Point3F forward = shapeFrame.transformNormal({0.0f, 0.0f, 1.0f});
                        const float fl = std::sqrt(forward.x * forward.x + forward.y * forward.y + forward.z * forward.z);
                        if (fl > 1e-6f) forward = {forward.x / fl, forward.y / fl, forward.z / fl};
                        // A ray from 0.01 above the foot to 2 below, against
                        // terrain and interiors (the nearer hit wins).
                        const Point3F start{pos.x, pos.y + 0.01f, pos.z};
                        constexpr float rayLength = 2.01f;
                        const auto* terrain = w->terrain();
                        float terrainT = -1.0f, height = 0.0f;
                        if (terrain && terrain->loaded && !terrain->isEmptySquare(pos.x, pos.z)) {
                            height = w->getHeight(pos.x, pos.z);
                            const float drop = start.y - height;
                            if (drop >= 0.0f && drop <= rayLength) terrainT = drop / rayLength;
                        }
                        float interiorDistance; Point3F hitPos, hitNormal;
                        const bool interiorHit = w->collision().raycast(start, {0, -1, 0}, rayLength,
                                                                        interiorDistance, hitPos, hitNormal);
                        const bool terrainFirst = terrainT >= 0.0f &&
                            (!interiorHit || terrainT * rayLength <= interiorDistance);
                        // mWaterCoverage: the share of the player box (bottom at
                        // the foot's height) under liquid. Torque (x, y) is (pos.x, -pos.z).
                        const float waterLevel = w->waterSurfaceAt(pos.x, -pos.z);
                        const float boxHeight = std::max(0.001f, data.playerBoxSize[2]);
                        const float waterCoverage = std::isfinite(waterLevel)
                            ? std::clamp((waterLevel - pos.y) / boxHeight, 0.0f, 1.0f) : 0.0f;
                        int sound = -1;
                        if (terrainFirst) {
                            const MaterialProperties* material = !terrain->textureNames.empty()
                                ? MaterialPropertyMap::instance().terrain(terrain->textureNames[0]) : nullptr;
                            if (material) {
                                sound = material->sound;
                                if (terrainT <= 0.5f && waterCoverage == 0.0f) {
                                    const Point3F normal = terrainNormalFromHeights(
                                        w->getHeight(pos.x - 1.0f, pos.z), w->getHeight(pos.x + 1.0f, pos.z),
                                        w->getHeight(pos.x, pos.z - 1.0f), w->getHeight(pos.x, pos.z + 1.0f));
                                    stageMark("foot.material");
                                    if (data.playerFootPuffEmitter)
                                        w->addFootPuff(pos, data.playerFootPuffEmitter, data.playerFootPuffRadius,
                                                       data.playerFootPuffNumParts, material->puffColor, blocks);
                                    stageMark("foot.puff");
                                    if (data.playerDecalData)
                                        w->addFootprint({pos.x, height, pos.z}, normal, forward,
                                                        data.playerDecalData, blocks);
                                    stageMark("foot.decal");
                                }
                            }
                        }
                        // Player::playFootstepSound. Retail PlayerData sounds
                        // lead with jetSound and wetJetSound, so the foot
                        // sounds (soft, hard, metal, snow, then shallow,
                        // wading, underwater, bubbles; left then right) start at 2.
                        auto& audio = Engine::instance().audio();
                        if ((terrainFirst || interiorHit) && !viewPassActive_ && audio.isInitialized()) {
                            const Point3F soundPos = Math::torquePointToYUp({rp.x, rp.y, rp.z});
                            auto play = [&](int slot) {
                                const int index = 2 + slot * 2 + (left ? 0 : 1);
                                if (index >= (int)data.playerSounds.size())
                                    traceGhostSoundNote("footstep skipped: ghost=%d slot=%d playerSounds=%d", idx, index,
                                                        (int)data.playerSounds.size());
                                if (index < (int)data.playerSounds.size()) {
                                    traceGhostSound("footstep", idx, getObservedGhostIndex(), controlGhostIndex, (uint32_t)data.playerSounds[index],
                                                    blocks, soundPos, freeCamActive ? freeCamPos : Engine::instance().renderer().cameraPos);
                                    playNativeAudioProfile(audio, blocks, data.playerSounds[index], soundPos);
                                }
                            };
                            if (waterCoverage == 0.0f) play(sound >= 0 && sound <= 3 ? sound : 1);
                            else if (waterCoverage < data.playerFootSplashHeight) play(4);
                            else if (waterCoverage < 1.0f) play(5);
                            else { play(6); play(7); }
                            stageMark("foot.sound");
                        }
                    }
                    // Player::updateJetting: jet dust on the terrain below
                    // (0.3 behind, a 2 m terrain-only ray, 0.3 above the hit).
                    const bool jetting = demoPlayerJetting(*g, idx, controlGhostIndex);
                    if (jetting && block != blocks.end() && block->second.decoded.playerDustEmitter &&
                        w->terrain() && w->terrain()->loaded) {
                        Point3F p = shapeFrame.transform({0.0f, 0.0f, -0.3f});
                        p.y = Math::torquePointToYUp({g->position.x, g->position.y, g->position.z}).y;
                        const float height = w->getHeight(p.x, p.z);
                        if (!w->terrain()->isEmptySquare(p.x, p.z) && p.y >= height && p.y - height <= 2.0f) {
                            const Point3F normal = terrainNormalFromHeights(
                                w->getHeight(p.x - 1.0f, p.z), w->getHeight(p.x + 1.0f, p.z),
                                w->getHeight(p.x, p.z - 1.0f), w->getHeight(p.x, p.z + 1.0f));
                            w->syncNodeEmitter((int64_t)idx * 16 + 15, block->second.decoded.playerDustEmitter,
                                               {p.x, height + 0.3f, p.z}, {0, 0, 0}, normal, blocks);
                        }
                    }
                }
                stageMark("threads");
                // Every live shape thread plays, each on its own clock: the
                // first as the primary sequence, the others as layers.
                DTSShape::BlendThread threadLayers[4];
                int numThreadLayers = 0;
                for (int ti = 0; ti < 4 && !playerAnimated; ++ti) {
                    const auto& thread = g->threads[ti];
                    if (!thread.valid || thread.sequence < 0 ||
                        thread.sequence >= (int)shape->animations.size()) continue;
                    if (thread.state == ShapeThreads::Destroy) continue;
                    const auto& clip = shape->animations[thread.sequence];
                    const float now = demoMatchEnded ? demoMatchEndedAt : demoTime;
                    const float time = ShapeThreads::timeAt(mg->threadClocks[ti],
                        {thread.sequence, thread.state, thread.forward, thread.atEnd},
                        now, clip.duration, clip.looping);
                    if (!animation) {
                        animation = &clip;
                        animationPosition = clip.duration > 0.0f ? time / clip.duration : 0.0f;
                    } else {
                        threadLayers[numThreadLayers++] = {thread.sequence, time};
                    }
                }

                stageMark("nodes");
                // Node overrides for turret barrel and player head
                 DTSShape::NodeOverride overrides[64];
                 int numOverrides = 0;
                 appendWheelNodeOverrides(*const_cast<GhostEntry*>(g), *shape, nativeDatablocks,
                                          rp, mg->renderRotation,
                                          dt, overrides, numOverrides,
                                          64, mg->wheelRotation);
                 // Player head aim direction
                // Absolute head overrides would detach the head from an
                // animated body; animated players need the head/look blend
                // sequences instead.
                if (isPlayer && shape && !playerAnimated &&
                    (mg->headPitch != 0.0f || mg->headYaw != 0.0f)) {
                    int headNode = shape->findNode("head");
                    if (headNode < 0) headNode = shape->findNode("mount4");
                      if (headNode >= 0 && numOverrides < 64) {
                        overrides[numOverrides].nodeIndex = headNode;
                        if (headNode < (int)shape->defaultTransforms.size())
                            overrides[numOverrides].transform = shape->defaultTransforms[headNode];
                        else
                            overrides[numOverrides].transform.identity();
                        MatrixF pitchMat, yawMat;
                        pitchMat.setRotationAxis({1, 0, 0}, -mg->headPitch);
                        yawMat.setRotationAxis({0, 0, 1}, -mg->headYaw);
                        overrides[numOverrides].transform = overrides[numOverrides].transform * yawMat * pitchMat;
                        numOverrides++;
                    }
                }

                if (idx != controlGhostIndex && !w->isPositionVisible(
                        {renderPosition.x, -renderPosition.z, renderPosition.y}, camPos))
                    continue;

                // Arm and head aim ride on blend threads: the arm action
                // (default "look") and "head" follow head pitch, "headside"
                // follows head yaw. Dead players drop them.
                DTSShape::BlendThread blends[12];
                int numBlends = 0;
                if (playerAnimated && g->damageState < 1) {
                    auto animationIndex = [&](const char* name) -> int {
                        const DTSShape::Animation* found = findAnimation(*shape, name);
                        return found ? (int)(found - shape->animations.data()) : -1;
                    };
                    auto addBlend = [&](int index, float position) {
                        if (index < 0 || index >= (int)shape->animations.size()) return;
                        const auto& clip = shape->animations[index];
                        if (!clip.blend) return;
                        blends[numBlends++] = {index,
                            std::clamp(position, 0.0f, 1.0f) * clip.duration};
                    };
                    const float pitchPosition = (mg->headPitch + 1.0f) * 0.5f;
                    const float yawPosition = (mg->headYaw + 1.0f) * 0.5f;
                    int arm = -1;
                    if (g->armAction >= 0 && g->armAction < (int)shape->actionTable.size())
                        arm = shape->actionTable[g->armAction];
                    if (arm < 0) arm = animationIndex("look");
                    addBlend(arm, pitchPosition);
                    addBlend(animationIndex("head"), pitchPosition);
                    addBlend(animationIndex("headside"), yawPosition);
                }
                // Jet flare (Player::processTick): the non-cyclic "jetflare"
                // sequence runs forward while jetting and back otherwise, so
                // its visibility fades the flare meshes in and out.
                if (playerAnimated && numBlends < 4) {
                    const DTSShape::Animation* flare = findAnimation(*shape, "jetflare");
                    if (flare && flare->duration > 0.0f) {
                        const bool jetOn = demoPlayerJetting(*g, idx, controlGhostIndex) && g->damageState < 1;
                        if (!demoMatchEnded) {
                            const float step = demoInterpolationDt / flare->duration;
                            mg->jetFlarePosition = std::clamp(
                                mg->jetFlarePosition + (jetOn ? step : -step), 0.0f, 1.0f);
                        }
                        blends[numBlends++] = {(int)(flare - shape->animations.data()),
                                               mg->jetFlarePosition * flare->duration};
                    }
                }
                // FlyingVehicle/HoverVehicle::updateJet: the back jets' and the
                // bottom jets' Activate/Maintain threads.
                const bool isJetVehicle = ghostClassIs(g->className, "FlyingVehicle") ||
                                          ghostClassIs(g->className, "HoverVehicle");
                if (isJetVehicle) {
                    const float jetDt = demoMatchEnded ? 0.0f : demoInterpolationDt;
                    appendVehicleJetThreads(*shape, *mg, g->thrustDirection, g->vehicleJetting,
                                            jetDt, animationNow, blends, numBlends);
                }
                // ShapeBase's position-controlled Damage and Visibility (hulk)
                // threads (t2-mapper dtsDamage.ts): damage at the damage level
                // 1 - health, which ShapeBase clears on destruction and Player
                // keeps on corpses; visibility at 1 once destroyed.
                {
                    const float level = std::clamp(1.0f - HudParity::resourceFraction(g->health, g->maxHealth),
                                                   0.0f, 1.0f);
                    auto addPositioned = [&](const char* name, float position) {
                        const DTSShape::Animation* clip = findAnimation(*shape, name);
                        if (!clip || numBlends >= 12) return;
                        blends[numBlends++] = {(int)(clip - shape->animations.data()),
                                               std::clamp(position, 0.0f, 1.0f) * clip->duration};
                    };
                    addPositioned("damage", !isPlayer && level >= 1.0f && g->damageState == 2 ? 0.0f : level);
                    addPositioned("visibility", g->damageState == 2 ? 1.0f : 0.0f);
                    // Turret::processTick: activate while activation is non-zero;
                    // turn (phi / 360) and elevate (theta / 180) once fully
                    // active (t2-mapper turretAim.ts).
                    if (isTurret && g->hasTurretAim) {
                        float thetaMin = 45.0f, thetaMax = 135.0f;
                        if (g->hasDatablock) {
                            const auto& blocks = demoParser->getInitialBlock().dataBlocks;
                            auto block = blocks.find((uint32_t)g->datablockId);
                            if (block != blocks.end() && block->second.decoded.hasTurretTheta) {
                                thetaMin = block->second.decoded.turretThetaMin;
                                thetaMax = block->second.decoded.turretThetaMax;
                            }
                        }
                        if (g->turretActivation != 0.0f) addPositioned("activate", g->turretActivation);
                        if (g->turretActivation >= 1.0f) {
                            const float theta = thetaMin + (thetaMax - thetaMin) * g->turretTheta;
                            addPositioned("elevate", theta / 180.0f);
                            addPositioned("turn", g->turretPhi - std::floor(g->turretPhi));
                        }
                    }
                }
                for (int i = 0; i < numThreadLayers && numBlends < 12; ++i)
                    blends[numBlends++] = threadLayers[i];
                stageMark("drawPose");
                // A shape with no running sequence of its own renders its
                // first layered thread as the primary.
                int primaryBlend = 0;
                if (!animation && numBlends > 0) {
                    animation = &shape->animations[blends[0].animationIndex];
                    animationPosition = animation->duration > 0.0f
                        ? blends[0].time / animation->duration : 0.0f;
                    primaryBlend = 1;
                }
                mg->renderModel = model * shape->upOrientation();
                mg->hasRenderModel = true;
                w->applyShapeLighting(*shape, mg->shapeLight, model * shape->upOrientation(),
                                      dt * 1000.0f);
                // Outside the view (with a generous margin for shadows and animation overshoot):
                // keep sampling the pose for mounted objects but submit no meshes.
                const bool culledFromView = [&]() {
                    static const bool cullingOff = getenv("TORCH_NO_CULL") != nullptr;
                    if (cullingOff || idx == controlGhostIndex || !shape->loaded) return false;
                    const MatrixF& view = r.viewMatrix();
                    const MatrixF& proj = r.projectionMatrix();
                    const Point3F c = view.transform(
                        (model * shape->upOrientation()).transform(shape->boundsCenter()));
                    const float rad = shape->boundsRadius() * 1.25f + 6.0f;
                    const float a = proj.m[0][0], b = proj.m[1][1];
                    if (-c.z + rad < 0.0f) return true;
                    if (a * c.x - c.z < -rad * std::sqrt(a * a + 1.0f)) return true;
                    if (-a * c.x - c.z < -rad * std::sqrt(a * a + 1.0f)) return true;
                    if (b * c.y - c.z < -rad * std::sqrt(b * b + 1.0f)) return true;
                    if (-b * c.y - c.z < -rad * std::sqrt(b * b + 1.0f)) return true;
                    return false;
                }();
                const bool ownFirstPerson = demoLive && idx == controlGhostIndex &&
                                            spectateGhostIndex < 0 && demoRecordedFirstPerson;
                auto playerPreference = [](const char* name) {
                    auto* ts = Engine::instance().script().ts();
                    if (!ts) return true;
                    const VMValue value = ts->getGlobal(name);
                    return value.toString().empty() || value.toBool();
                };
                const bool hideOwnPlayer = ownFirstPerson &&
                    !playerPreference("$pref::Player::renderMyPlayer");
                shape->cullDraw = culledFromView || hideOwnPlayer;
                if (animation) {
                    const int animationIndexNow = (int)(animation - shape->animations.data());
                    const float animationTimeNow = animationPosition * animation->duration;
                    // Player::setActionThread transitions to a new action over 0.25 s
                    // from the frozen outgoing pose.
                    if (isPlayer) {
                        const float now = demoMatchEnded ? demoMatchEndedAt : demoTime;
                        applyPlayerPoseTransition(*shape, *mg, animationIndexNow, animationTimeNow, now);
                        // Player::updateAnimationTree: the control object in
                        // first person keeps its spine nodes out of action
                        // animations unless the action is a first-person one.
                        if (idx == controlGhostIndex && spectateGhostIndex < 0 &&
                            demoRecordedFirstPerson && !g->actionFirstPerson) {
                            static std::unordered_map<const DTSShape*, std::vector<int>> spineNodeCache;
                            auto spine = spineNodeCache.find(shape);
                            if (spine == spineNodeCache.end()) {
                                std::vector<int> found;
                                for (const char* name : {"Bip01 Pelvis", "Bip01 Spine", "Bip01 Spine1",
                                                         "Bip01 Spine2", "Bip01 Neck", "Bip01 Head"})
                                    if (int node = shape->findNode(name); node >= 0) found.push_back(node);
                                spine = spineNodeCache.emplace(shape, std::move(found)).first;
                            }
                            shape->maskedNodes = spine->second;
                        }
                    }
                    shape->renderAnimationIndex(animationIndexNow, animationTimeNow,
                                                numOverrides > 0 ? overrides : nullptr,
                                                numOverrides, blends + primaryBlend,
                                                numBlends - primaryBlend, DTSShape::SelectDetail);
                    shape->transition = {};
                    shape->maskedNodes.clear();
                } else if (!culledFromView) {
                    shape->render(DTSShape::SelectDetail, numOverrides > 0 ? overrides : nullptr,
                                  numOverrides);
                }
                shape->cullDraw = false;
                {
                    const auto& blocks = demoParser->getInitialBlock().dataBlocks;
                    auto block = g->hasDatablock ? blocks.find((uint32_t)g->datablockId) : blocks.end();
                    drawShieldImpact(idx,*g,model,*shape,(float)demoTime,
                        block != blocks.end() ? &block->second.decoded : nullptr, [&]() {
                            if (animation)
                                shape->renderAnimationIndex((int)(animation - shape->animations.data()),
                                    animationPosition * animation->duration,
                                    numOverrides > 0 ? overrides : nullptr, numOverrides,
                                    blends + primaryBlend, numBlends - primaryBlend, DTSShape::SelectDetail);
                            else
                                shape->render(DTSShape::SelectDetail, numOverrides > 0 ? overrides : nullptr,
                                              numOverrides);
                        });
                }
                shape->cloakTextureOverride = nullptr;
                shape->alphaScale = 1.0f;
                zapDrawCount = shadowDraws.size();
                stageMark("mountNodes");
                // This pose's mount nodes, for objects mounted on this ghost.
                {
                    MountFrames& frames = demoMountFrames[idx];
                    frames.valid = 0;
                    const MatrixF shapeModel = model * shape->upOrientation();
                    const auto& nodes = shape->animatedNodeWorld.size() == shape->defaultTransforms.size()
                        ? shape->animatedNodeWorld : shape->defaultTransforms;
                    static std::unordered_map<const DTSShape*, std::array<int, 32>> mountNodeCache;
                    auto cached = mountNodeCache.find(shape);
                    if (cached == mountNodeCache.end()) {
                        std::array<int, 32> found{};
                        for (int point = 0; point < 32; ++point)
                            found[point] = shape->findNode(("mount" + std::to_string(point)).c_str());
                        cached = mountNodeCache.emplace(shape, found).first;
                    }
                    for (int point = 0; point < 32; ++point) {
                        const int node = cached->second[point];
                        if (node < 0 || node >= (int)nodes.size()) continue;
                        frames.frame[point] = shapeModel * nodes[node];
                        frames.valid |= 1u << point;
                        if (tracedCameraSeat) {
                            const auto* rider = gt.getGhost(tracedRider);
                            if (rider && rider->mountObject == idx && rider->mountNode == point) {
                                const auto& a = *tracedCameraSeat;
                                const auto& b = frames.frame[point];
                                fprintf(stderr, "OBSERVER_SEAT time=%.4f rider=%d vehicle=%d point=%d delta=%.5f seat=%.3f,%.3f,%.3f\n",
                                        demoTime, tracedRider, idx, point,
                                        std::hypot(a.m[0][3]-b.m[0][3], a.m[1][3]-b.m[1][3], a.m[2][3]-b.m[2][3]),
                                        b.m[0][3], b.m[1][3], b.m[2][3]);
                            }
                        }
                    }
                    static std::unordered_map<const DTSShape*, int> eyeNodeCache;
                    auto eye = eyeNodeCache.find(shape);
                    if (eye == eyeNodeCache.end()) eye = eyeNodeCache.emplace(shape, shape->findNode("eye")).first;
                    if (eye->second >= 0 && eye->second < (int)nodes.size()) {
                        const MatrixF eyeWorld = shapeModel * nodes[eye->second];
                        demoEyePositions[idx] = {eyeWorld.m[0][3], eyeWorld.m[1][3], eyeWorld.m[2][3]};
                        demoShapeFrames[idx] = shapeModel;
                    } else {
                        demoEyePositions.erase(idx);
                    }
                    // ShapeBaseData::preload: cameraNode is "cam", else the eye.
                    static std::unordered_map<const DTSShape*, int> camNodeCache;
                    auto cam = camNodeCache.find(shape);
                    if (cam == camNodeCache.end()) {
                        int node = shape->findNode("cam");
                        if (node < 0) node = eye->second;
                        cam = camNodeCache.emplace(shape, node).first;
                    }
                    if (cam->second >= 0 && cam->second < (int)nodes.size()) {
                        const MatrixF camWorld = shapeModel * nodes[cam->second];
                        demoCamPositions[idx] = {camWorld.m[0][3], camWorld.m[1][3], camWorld.m[2][3]};
                    } else {
                        demoCamPositions.erase(idx);
                    }
                }

                stageMark("jets");
                // Player::updateJet loops PlayerData jetSound while jetting.
                if (isPlayer) {
                    auto& audio = Engine::instance().audio();
                    const bool jetting = demoPlayerJetting(*g, idx, controlGhostIndex);
                    const bool jetOn = jetting && g->damageState < 1 && !demoMatchEnded &&
                                       g->hasDatablock && audio.isInitialized();
                    const Point3F soundPos = Math::torquePointToYUp({rp.x, rp.y, rp.z});
                    auto sound = demoJetSoundSources.find(idx);
                    if (jetOn && sound == demoJetSoundSources.end()) {
                        const auto& blocks = demoParser->getInitialBlock().dataBlocks;
                        auto block = blocks.find((uint32_t)g->datablockId);
                        const uint32_t jetSound = block != blocks.end() &&
                            !block->second.decoded.playerSounds.empty()
                            ? block->second.decoded.playerSounds[0] : 0;
                        traceGhostSound("jet", idx, getObservedGhostIndex(), controlGhostIndex, jetSound, blocks, soundPos,
                                        freeCamActive ? freeCamPos : Engine::instance().renderer().cameraPos);
                        if (SoundSource* source = playNativeAudioProfile(audio, blocks, jetSound,
                                                                         soundPos, true, true))
                            demoJetSoundSources.emplace(idx, source);
                    } else if (!jetOn && sound != demoJetSoundSources.end()) {
                        audio.releaseSource(sound->second);
                        demoJetSoundSources.erase(sound);
                    } else if (sound != demoJetSoundSources.end()) {
                        sound->second->setPosition(soundPos);
                    }
                }

                // Player::updateJet: the PlayerData jetEmitter runs at the
                // jetNozzle nodes while jetting (light armours have only the
                // first), ejecting along the nozzle axis the jetflare mesh
                // extends along (node column 2 in the Y-up frame).
                if (isPlayer && demoPlayerJetting(*g, idx, controlGhostIndex) &&
                    g->damageState < 1 && g->hasDatablock &&
                    !demoMatchEnded && shape->animatedNodeWorld.size() == shape->nodes.size()) {
                    const auto& blocks = demoParser->getInitialBlock().dataBlocks;
                    auto block = blocks.find((uint32_t)g->datablockId);
                    const uint32_t emitterRef = block != blocks.end()
                        ? block->second.decoded.playerJetEmitterRef : 0;
                    if (emitterRef) {
                        const MatrixF world = model * shape->upOrientation();
                        const Point3F velocity = Math::torquePointToYUp(
                            idx == controlGhostIndex && mg->prediction.initialized ? mg->prediction.velocity
                                : Point3F{g->torqueVelocity.x, g->torqueVelocity.y, g->torqueVelocity.z});
                        syncPlayerJetNozzles(*w, *shape, world, (int64_t)idx << 8,
                                             emitterRef, velocity, blocks);
                    }
                }

                // Vehicle jets: each thrust direction's nozzle emitters run
                // while jetting; flying vehicles' contrails run above
                // minTrailSpeed with a speed-ramped share of the frame; the
                // flying jet sound loops while jetting.
                if (isJetVehicle && g->hasDatablock && !demoMatchEnded &&
                    shape->animatedNodeWorld.size() == shape->nodes.size()) {
                    const auto& blocks = demoParser->getInitialBlock().dataBlocks;
                    auto block = blocks.find((uint32_t)g->datablockId);
                    const V12::DecodedDataBlock* data =
                        block != blocks.end() ? &block->second.decoded : nullptr;
                    if (data)
                        syncVehicleJetNozzles(*w, *shape, mg->renderModel, (int64_t)idx << 8,
                                              *g, g->rotation, *data, blocks);
                    auto& audio = Engine::instance().audio();
                    const bool soundOn = g->vehicleJetting && data && data->vehicleJetSound &&
                                         audio.isInitialized() && g->damageState < 2;
                    const Point3F soundPos = Math::torquePointToYUp({rp.x, rp.y, rp.z});
                    auto sound = demoJetSoundSources.find(idx);
                    if (soundOn && sound == demoJetSoundSources.end()) {
                        if (SoundSource* source = playNativeAudioProfile(audio, blocks,
                                data->vehicleJetSound, soundPos, true, true))
                            demoJetSoundSources.emplace(idx, source);
                    } else if (!soundOn && sound != demoJetSoundSources.end()) {
                        audio.releaseSource(sound->second);
                        demoJetSoundSources.erase(sound);
                    } else if (sound != demoJetSoundSources.end()) {
                        sound->second->setPosition(soundPos);
                    }
                }

                // Vehicle::updateLiftoffDust: the body dust emitter only runs
                // when a terrain ray from the vehicle origin reaches within
                // triggerDustHeight; dustHeight offsets the emission point.
                if (ObserverParity::isVehicleClass(g->className) && g->hasDatablock &&
                    !demoMatchEnded && demoParser) {
                    const auto& blocks=demoParser->getInitialBlock().dataBlocks;
                    const auto block=blocks.find((uint32_t)g->datablockId);
                    if (block!=blocks.end()) {
                        const auto& data=block->second.decoded;
                        if (data.isVehicleData) {
                            const float ground=w->getTerrainHeight(renderPosition.x,renderPosition.z);
                            if (data.vehicleDustEmitter&&ground>-1e8f&&
                                VehiclePhysics::vehicleDustSurfaceEligible(
                                    renderPosition.y,ground,data.vehicleTriggerDustHeight)) {
                                const Point3F ghostVelocity=VehiclePhysics::vehicleGhostLinearVelocity(
                                    g->hasLinearMomentum?Point3F{g->linearMomentum.x,g->linearMomentum.y,
                                        g->linearMomentum.z}:Point3F{});
                                const Point3F velocity=Math::torquePointToYUp(ghostVelocity);
                                const Point3F dustPosition{renderPosition.x,ground+data.vehicleDustHeight,
                                                           renderPosition.z};
                                w->syncNodeEmitter(((int64_t)idx<<8)|12,data.vehicleDustEmitter,
                                    dustPosition,velocity,{0,1,0},blocks);
                            }

                            const float waterLevel=w->waterSurfaceAt(rp.x,rp.y);
                            const float vehicleHeight=shape->hasHeaderBounds
                                ? std::fabs(shape->headerBoundsMax.y-shape->headerBoundsMin.y) : 0.0f;
                            if (std::isfinite(waterLevel)&&VehiclePhysics::vehicleWaterContact(
                                    rp.z,vehicleHeight,waterLevel)) {
                                const Point3F ghostVelocity=VehiclePhysics::vehicleGhostLinearVelocity(
                                    g->hasLinearMomentum?Point3F{g->linearMomentum.x,g->linearMomentum.y,
                                        g->linearMomentum.z}:Point3F{});
                                const Point3F velocity=Math::torquePointToYUp(
                                    ghostVelocity);
                                const float speed=std::sqrt(velocity.x*velocity.x+
                                    velocity.y*velocity.y+velocity.z*velocity.z);
                                const float emissionScale=VehiclePhysics::vehicleFrothEmissionScale(
                                    speed,data.vehicleSplashVelEpsilon,data.vehicleSplashFreqMod);
                                const Point3F waterPoint=Math::torquePointToYUp({rp.x,rp.y,waterLevel});
                                for (size_t i=0;i<data.vehicleSplashEmitters.size();++i)
                                    if (data.vehicleSplashEmitters[i])
                                        w->syncNodeEmitter(((int64_t)idx<<8)|(13+(int64_t)i),
                                            data.vehicleSplashEmitters[i],waterPoint,velocity,{0,1,0},
                                            blocks,emissionScale);
                            }
                            const uint32_t wakeRef=data.vehicleWaterSounds.size()>4
                                ? data.vehicleWaterSounds[4] : 0;
                            const int wakeKey=idx;
                            auto& audio=Engine::instance().audio();
                            auto wake=demoVehicleWakeSoundSources.find(wakeKey);
                            if (std::isfinite(waterLevel)&&VehiclePhysics::vehicleWaterContact(
                                    rp.z,vehicleHeight,waterLevel)&&wakeRef&&audio.isInitialized()) {
                                const Point3F soundPosition=Math::torquePointToYUp({rp.x,rp.y,waterLevel});
                                if (wake==demoVehicleWakeSoundSources.end()) {
                                    if (SoundSource* source=playNativeAudioProfile(audio,blocks,wakeRef,
                                            soundPosition,true,true))
                                        wake=demoVehicleWakeSoundSources.emplace(wakeKey,source).first;
                                }
                                if (wake!=demoVehicleWakeSoundSources.end())
                                    wake->second->setPosition(soundPosition);
                            } else if (wake!=demoVehicleWakeSoundSources.end()) {
                                audio.releaseSource(wake->second);
                                demoVehicleWakeSoundSources.erase(wake);
                            }

                            const int damageEmitter=VehiclePhysics::vehicleDamageSmokeEmitter(
                                1.0f-std::clamp(g->health/100.0f,0.0f,1.0f),
                                data.vehicleDamageLevelTolerance);
                            if (damageEmitter>=0&&damageEmitter<(int)data.vehicleDamageEmitters.size()) {
                                const Point3F ghostVelocity=VehiclePhysics::vehicleGhostLinearVelocity(
                                    g->hasLinearMomentum?Point3F{g->linearMomentum.x,g->linearMomentum.y,
                                        g->linearMomentum.z}:Point3F{});
                                const Point3F velocity=Math::torquePointToYUp(ghostVelocity);
                                const MatrixF vehicleModel=model*shape->upOrientation();
                                const int areaCount=std::clamp(data.vehicleDamageEmitterAreas,0,2);
                                for (int area=0;area<areaCount;++area) {
                                    const V12Vec3& authored=data.vehicleDamageEmitterOffsets[(size_t)area];
                                    const Point3F point=vehicleModel.transform(Math::torquePointToYUp(
                                        {authored.x,authored.y,authored.z}));
                                    const float localWaterLevel=w->waterSurfaceAt(point.x,-point.z);
                                    const bool submerged=std::isfinite(localWaterLevel)&&point.y<=localWaterLevel;
                                    const size_t emitterIndex=submerged?2u:(size_t)damageEmitter;
                                    if (emitterIndex>=data.vehicleDamageEmitters.size()) continue;
                                    const uint32_t emitterRef=data.vehicleDamageEmitters[emitterIndex];
                                    if (emitterRef)
                                        w->syncNodeEmitter(((int64_t)idx<<8)|(15+area),emitterRef,point,
                                            velocity,{0,1,0},blocks);
                                }
                            }
                        }
                    }
                }

                stageMark("weapons");
                // ShapeBase mounted images include turret barrels as well as
                // player weapons. Both use the streamed image datablock and
                // the parent's animated mount node.
                if (isPlayer || isTurret) {
                    for (int img = 0; img < 8; img++) {
                        int16_t dbId = g->mountedImages[img].datablockId;
                        if (dbId < 0) continue;
                        // Weapon images must resolve from the streamed datablock.
                        const char* wPath = nullptr;
                        std::string dynamicPath;
                        const V12::DecodedDataBlock* imageDataBlock = nullptr;
                        if (demoParser) {
                            const auto& ib = demoParser->getInitialBlock();
                            auto wit = ib.datablockWeaponShapes.find(dbId);
                             if (wit != ib.datablockWeaponShapes.end()) {
                                 // ShapeBaseImageData shapeFile is relative to shapes/.
                                  dynamicPath = normalizeShapePath(wit->second);
                                  wPath = dynamicPath.c_str();
                                  const auto db = ib.dataBlocks.find((uint32_t)dbId);
                                  if (db != ib.dataBlocks.end()) {
                                      imageDataBlock = &db->second.decoded;
                                      if (imageDataBlock->hasMountPoint)
                                          mg->mountedImages[img].mountPoint = (int)imageDataBlock->mountPoint;
                                  }
                              }
                        }
                        if (!wPath) continue;

                        DTSShape* wShape = demoWeaponShape(wPath);
                        if (!wShape || !wShape->loaded) continue;

                        MatrixF imageModel;
                        mountedImageModel(model * shape->upOrientation(), *shape, *wShape,
                            mg->mountedImages[img].mountPoint, imageDataBlock, false, imageModel);
                          r.setModel(imageModel);
                         // Mounted images keep their textures; cloakable ones fade to
                         // 0.15 + (1 - level) x 0.85 (ShapeBase::renderMountedImage).
                         wShape->cloakTextureOverride = nullptr;
                         {
                             const auto& imageBlocks = demoParser->getInitialBlock().dataBlocks;
                             auto imageData = imageBlocks.find((uint32_t)dbId);
                             const bool cloakable = imageData != imageBlocks.end() &&
                                                    imageData->second.decoded.imageCloakable;
                             wShape->alphaScale = mg->cloakLevel > 0.0f && cloakable
                                 ? 0.15f + (1.0f - mg->cloakLevel) * 0.85f : 1.0f;
                         }
                         wShape->lighting = shape->lighting;
                         wShape->emapEnabled = false; // image datablocks carry no emap
                          wShape->cullDraw = ownFirstPerson &&
                              !playerPreference("$pref::Player::renderMyItems");
                          renderMountedImage(*wShape, mg->mountedImages[img].animation,
                                             demoMatchEnded ? demoMatchEndedAt : demoTime);
                          wShape->cullDraw = false;
                         wShape->cloakTextureOverride = nullptr;
                         wShape->alphaScale = 1.0f;
                         // The image datablock's light at the image's mount:
                         // 1 constant, 2 pulsing, 3 WeaponFireLight (full on
                         // a shot, fading out over lightTime).
                         {
                             const auto& imageBlocks = demoParser->getInitialBlock().dataBlocks;
                             auto imageData = imageBlocks.find((uint32_t)dbId);
                             const float now = demoMatchEnded ? demoMatchEndedAt : demoTime;
                             if (mg->imageLightDatablock[img] != dbId) {
                                 mg->imageLightDatablock[img] = dbId;
                                 mg->imageLightMountAt[img] = now;
                                 mg->imageLightFireCount[img] = -1;
                                 mg->imageLightFireAt[img] = -1.0f;
                             }
                             const int fireCount = g->mountedImages[img].fireCount;
                             if (mg->imageLightFireCount[img] >= 0 && fireCount != mg->imageLightFireCount[img])
                                 mg->imageLightFireAt[img] = now;
                             mg->imageLightFireCount[img] = fireCount;
                             if (imageData != imageBlocks.end()) {
                                 const auto& data = imageData->second.decoded;
                                 const float timeMS = (float)std::max(1, data.shapeLightTimeMS);
                                 float intensity = 0.0f;
                                 if (data.shapeLightType == 1) {
                                     intensity = 1.0f;
                                 } else if (data.shapeLightType == 2) {
                                     const float elapsedMS = (now - mg->imageLightMountAt[img]) * 1000.0f;
                                     intensity = 0.15f + 0.85f * (0.5f + 0.5f * std::sin(Math::PI * elapsedMS / timeMS));
                                 } else if (data.shapeLightType == 3 && mg->imageLightFireAt[img] >= 0.0f) {
                                     const float elapsedMS = (now - mg->imageLightFireAt[img]) * 1000.0f;
                                     intensity = elapsedMS >= 0.0f && elapsedMS <= timeMS ? 1.0f - elapsedMS / timeMS : 0.0f;
                                 }
                                 intensity = std::clamp(intensity, 0.0f, 1.0f);
                                 if (intensity > 0.0f && data.shapeLightRadius > 0.0f) {
                                     const auto& c = data.shapeLightColor;
                                      demoLights.push_back({imageModel.m[0][3], imageModel.m[1][3], imageModel.m[2][3],
                                                           c[0] * intensity, c[1] * intensity, c[2] * intensity,
                                                           data.shapeLightRadius});
                                 }
                             }
                         }
                         // The animated Muzzlepoint (or the image itself).
                         {
                             const int muzzle = wShape->findNode("Muzzlepoint");
                             MatrixF muzzleWorld = imageModel;
                             if (muzzle >= 0 && muzzle < (int)wShape->animatedNodeWorld.size())
                                 muzzleWorld = imageModel * wShape->animatedNodeWorld[muzzle];
                             else if (muzzle >= 0 && muzzle < (int)wShape->defaultTransforms.size())
                                 muzzleWorld = imageModel * wShape->defaultTransforms[muzzle];
                             mg->muzzlePos[img] = {muzzleWorld.m[0][3], muzzleWorld.m[1][3], muzzleWorld.m[2][3]};
                             mg->muzzleDir[img] = {muzzleWorld.m[0][2], muzzleWorld.m[1][2], muzzleWorld.m[2][2]};
                             mg->hasMuzzle[img] = true;
                         }
                    }
                }
            }

            r.shadowCapture = nullptr;
            if (zapTarget) {
                auto zapIt = shockZapRequests().find(idx);
                const float now = demoMatchEnded ? demoMatchEndedAt : demoTime;
                const float age = now - zapIt->second.spawnTime;
                if (age < 0.0f || age >= zapIt->second.zapDuration)
                    shockZapRequests().erase(zapIt);
                else
                    drawShockZap(r, shadowDraws, zapDrawCount, zapOrigin, age, zapIt->second);
            }
            stageMark("shadowRender");
            // Shadow::render: cloaked objects cast none.
            if (shadowCaster && !(mg->cloakLevel > 0.0f)) {
                const float dist = std::sqrt((r.cameraPos.x - shadowCenter.x) * (r.cameraPos.x - shadowCenter.x) +
                                             (r.cameraPos.y - shadowCenter.y) * (r.cameraPos.y - shadowCenter.y) +
                                             (r.cameraPos.z - shadowCenter.z) * (r.cameraPos.z - shadowCenter.z));
                ProjectedShadows::Caster caster;
                caster.key = idx;
                caster.draws = &shadowDraws;
                caster.center = shadowCenter;
                caster.radius = shadowRadius;
                caster.alpha = mg->fadeVal;
                projectedShadows().submit(r, caster, Timer::now() * 1000.0,
                    Engine::instance().game().isMapperMode() ? 0.0f : hazeAt(*w, dist),
                    [&](const Point3F& lo, const Point3F& hi, const Point3F& dir, std::vector<Point3F>& out) {
                        w->shadowReceiversInBox(lo, hi, dir, out);
                    });
                projectedShadows().draw(r);
            }

        }
        r.shadowCapture = nullptr;
        projectedShadows().endFrame(Timer::now() * 1000.0);
        for (auto it = shockZapRequests().begin(); it != shockZapRequests().end();)
            it = gt.hasGhost(it->first) ? std::next(it) : shockZapRequests().erase(it);
        w->endProjectileTrailSync();
        for (auto it = demoJetSoundSources.begin(); it != demoJetSoundSources.end();) {
            if (gt.hasGhost(it->first)) { ++it; continue; }
            Engine::instance().audio().releaseSource(it->second);
            it = demoJetSoundSources.erase(it);
        }
        for (auto it = demoVehicleWakeSoundSources.begin(); it != demoVehicleWakeSoundSources.end();) {
            if (gt.hasGhost(it->first)) { ++it; continue; }
            Engine::instance().audio().releaseSource(it->second);
            it = demoVehicleWakeSoundSources.erase(it);
        }

    }

    zoneMark(FrameTelemetry::DemoGhosts);
    // Render live network ghosts (multiplayer)
    if (!demoPlaying) w->beginProjectileTrailSync();
    if (!demoPlaying && liveGhosts.size() > 0 && activeConn && activeConn->isConnected()) {
        auto* defShader = ShaderManager::getDefaultShader();
        if (defShader) defShader->bind();

        const int listenerGroup = activeConn->observerSensorGroup();
        std::vector<int> indices = liveGhosts.getAllIndices();
        std::unordered_map<int, uint32_t> requestedMounts;
        for (int index : indices) {
            const auto* g = liveGhosts.getGhost(index);
            if (g->mountObject >= 0 && g->mountNode >= 0 && g->mountNode < 32 &&
                liveGhosts.hasGhost(g->mountObject))
                requestedMounts[g->mountObject] |= 1u << g->mountNode;
        }
        if (!requestedMounts.empty())
            ObserverParity::orderMountParentsFirst<T2Demo::MaxGhostCount>(indices, [&](int i) {
                return liveGhosts.getGhost(i)->mountObject;
            });
        std::unordered_map<int, MountFrames> liveMounts;
        auto isAuthoredPivot = [&](int index) {
            return gameState == Dead && liveCameraOrbit && !liveCameraOrbit->observeThrough &&
                   liveCameraOrbit->target == index && spectateGhostIndex < 0 && !freeCamActive;
        };
         for (int idx : indices) {
             // Skip our own player ghost (we render locally via pl->render)
             if (serverPlayerGhostSynced && (uint32_t)idx == serverPlayerGhostIndex) continue;
             GhostEntry* g = liveGhosts.getMutableGhost(idx);
             if (!g) continue;
             const bool player = ObserverParity::isPlayerClass(g->className);
             const bool jetVehicle = ghostClassIs(g->className, "FlyingVehicle") ||
                                     ghostClassIs(g->className, "HoverVehicle");
             const bool vehicleFx = jetVehicle && !liveMatchEnded_ && g->damageState < 2;
             const bool playerJets = player && g->liveHasMove && g->jetting &&
                 g->damageState == 0 && g->mountObject < 0 && !liveMatchEnded_;
             if (player && (playerJets || g->liveHeat > 0.0f)) {
                 const auto block = g->hasDatablock ? nativeDatablocks.find((uint32_t)g->datablockId)
                                                     : nativeDatablocks.end();
                 const auto* armor = block != nativeDatablocks.end() && block->second.decoded.isPlayerData
                     ? &block->second.decoded : nullptr;
                 // Scripted gauges and camera switches merely sample this state.
                 g->liveHeat = EyeCandy::stepHeat(g->liveHeat, playerJets, std::clamp(dt, 0.0f, 0.25f),
                     armor ? armor->playerHeatIncreasePerSec : 1.0f / 3.0f,
                     armor ? armor->playerHeatDecayPerSec : 1.0f / 4.0f);
             }
             // An authored orbit already scopes the target's ghost. A
             // targetless replay aircraft has no sensor group; that is not
             // an instruction to hide the model from its own chase camera.
             const bool authoredPivot = isAuthoredPivot(idx);
             // A scoped rider is part of the followed aircraft, even when the
             // rider is missing a usable sensor group in the recording.
             const bool authoredRider = g->mountObject >= 0 && isAuthoredPivot(g->mountObject);
             if (!authoredPivot && !authoredRider &&
                 !isSensorGroupTargetVisible(listenerGroup,
                                             g->sensorGroup)) continue;
            Vec3 p = g->position;
             // Origin is a valid mission position. Use the decoded presence
             // bit rather than treating (0,0,0) as an uninitialized ghost.
             const MatrixF* seatFrame = nullptr;
             if (g->mountObject >= 0) {
                 const auto parent = liveMounts.find(g->mountObject);
                 if (parent == liveMounts.end() || g->mountNode < 0 || g->mountNode >= 32 ||
                     !(parent->second.valid & (1u << g->mountNode)))
                     continue; // don't draw the rider at a stale on-foot position
                 seatFrame = &parent->second.frame[g->mountNode];
             }
             if (!seatFrame && !ObserverParity::isPositionReady(g->hasPosition)) continue;
            if (!isRenderableGhostClass(g->className)) continue;

            Vec3 rp = sampleLivePose(*g, idx);
             g->threadAnimTime += dt;
             if (seatFrame)
                 rp = {seatFrame->m[0][3], -seatFrame->m[2][3], seatFrame->m[1][3]};
             applyShapeBaseAudio(*g, idx, seatFrame ? rp : p, nativeDatablocks);

            // Try to load a shape for this ghost class
             if (!g->shape && !isEffectOnlyGhostClass(g->className)) {
                g->shape = getOrLoadDemoShape(g->className, g->skinName, g->shapeName);
            }

            if (g->shape && g->shape->loaded) {
                MatrixF model;
                if (g->hasRotation) {
                    QuatF q(g->renderRotation.x, g->renderRotation.y, g->renderRotation.z, g->renderRotation.w);
                    model = Math::torqueQuaternionToYUp(q);
                }
              if (g->shape->nativeDTS) {
                    model = model * Math::nativeDtsFrame();
              }
              Point3F renderPosition = Math::torquePointToYUp({rp.x, rp.y, rp.z});
             model.setTranslation(renderPosition);
             if (seatFrame) model = *seatFrame;
             g->renderModel = model * g->shape->upOrientation();
             g->hasRenderModel = true;
             r.setModel(g->renderModel);
             {
                 auto block = g->hasDatablock ? nativeDatablocks.find((uint32_t)g->datablockId)
                                              : nativeDatablocks.end();
                 g->shape->emapEnabled = block != nativeDatablocks.end() && block->second.decoded.shapeEmap &&
                                         prefEnabled("$pref::environmentMaps");
             }
             Texture* cloakTexture = nullptr;
             if (g->cloaked || g->cloakLevel > 0.0f)
                 cloakTexture = r.loadTexture("textures/special/cloakTexture.png");
             g->shape->cloakTextureOverride = cloakTexture && cloakTexture->loaded ? cloakTexture : nullptr;
             g->cloakLevel = std::clamp(g->cloakLevel + (g->cloaked ? 1.0f : -1.0f) * dt / 0.5f, 0.0f, 1.0f);
             g->shape->alphaScale = g->cloakLevel > 0.0f ? 0.125f + (1.0f - g->cloakLevel) * 0.875f : 1.0f;
               DTSShape::NodeOverride overrides[64]{};
              int overrideCount = 0;
              if (isTurretGhostClass(g->className) && g->hasTurretAim) {
                 int barrelNode = g->shape->findNode("barrel");
                 if (barrelNode < 0) barrelNode = g->shape->findNode("mount0");
                 if (barrelNode >= 0) {
                      overrides[overrideCount].nodeIndex = barrelNode;
                      overrides[overrideCount].transform = barrelNode < (int)g->shape->defaultTransforms.size()
                          ? g->shape->defaultTransforms[barrelNode] : MatrixF{};
                      MatrixF pitch, yaw;
                      pitch.setRotationAxis({1, 0, 0}, -g->barrelPitch);
                      yaw.setRotationAxis({0, 1, 0}, -g->barrelYaw);
                      overrides[overrideCount].transform = overrides[overrideCount].transform * yaw * pitch;
                      overrideCount = 1;
                  }
              }
                 appendWheelNodeOverrides(*g, *g->shape, nativeDatablocks, rp, g->renderRotation,
                                          dt, overrides, overrideCount,
                                         64, g->wheelRotation);
                const DTSShape::Animation* animation = nullptr;
                float animationPosition = 0.0f;
                int animationIndex = -1;
                for (const auto& thread : g->threads) {
                    if (!thread.valid || thread.sequence < 0 ||
                        thread.sequence >= (int)g->shape->animations.size()) continue;
                    if (thread.state == 1 || thread.state == 3) continue;
                    animation = &g->shape->animations[thread.sequence];
                    animationIndex = thread.sequence;
                      const float threadTime = dtsThreadTime(thread.position, animation->duration,
                          g->threadAnimTime, thread.timescale, thread.atEnd, thread.forward);
                    animationPosition = animation->duration > 0.0f
                        ? threadTime / animation->duration : 0.0f;
                    if (thread.atEnd) animationPosition = thread.forward ? 1.0f : 0.0f;
                    break;
                }
                if (player && !g->shape->actionTable.empty() && g->actionAnim >= 0 &&
                    (g->actionAnim >= PlayerAnimation::NumTableActions || g->damageState >= 1)) {
                    const int index = g->actionAnim < (int)g->shape->actionTable.size()
                        ? g->shape->actionTable[g->actionAnim] : -1;
                    if (index >= 0 && index < (int)g->shape->animations.size()) {
                        const auto& clip = g->shape->animations[index];
                        const float position = PlayerAnimation::sampleActionPosition(
                            g->actionAnimPos, g->actionAtEnd, g->actionTime,
                            (float)Timer::now(), clip.duration);
                        const bool holds = g->actionHoldAtEnd || g->mountObject >= 0 ||
                                           g->damageState >= 1;
                        // The retail dismount may arrive with no replacement
                        // ActionMask. End only that seat action, not a new
                        // action or a held pose such as a death animation.
                        const bool releasedSeat = PlayerAnimation::releasedMountAction(
                            g->mountObject >= 0, g->liveActionRevision, g->liveDismountRevision,
                            clip.name);
                        if (releasedSeat && getenv("TORCH_LIVE_ORBIT_TRACE"))
                            fprintf(stderr, "LIVE SEAT RELEASE rider=%d action=%d clip=%s\n",
                                    idx, g->actionAnim, clip.name.c_str());
                        if (!releasedSeat && (position < 1.0f || holds)) {
                            animation = &clip;
                            animationIndex = index;
                            animationPosition = position;
                        }
                    }
                }
                if (player && !animation && g->damageState == 0 && g->mountObject < 0) {
                    const float now = (float)Timer::now();
                    PlayerAnimation::MoveAnimation picked;
                    if (g->liveHasMove) {
                        // Bound collision work independently of render or packet rate.
                        // Fall/jet flags themselves take effect without waiting for a probe.
                        if (!g->falling && now >= g->liveNextContactProbe) {
                            g->liveNextContactProbe = now + 0.128f;
                            const auto block = g->hasDatablock
                                ? nativeDatablocks.find((uint32_t)g->datablockId) : nativeDatablocks.end();
                            if (block != nativeDatablocks.end() && block->second.decoded.isPlayerData) {
                                const auto& armor = block->second.decoded;
                                if (hasPlayerRunContact(*w, g->position,
                                        std::max(0.0f, armor.playerBoxSize[0] * 0.5f),
                                        std::max(0.0f, armor.playerBoxSize[1] * 0.5f),
                                        armor.playerRunSurfaceAngle))
                                    g->liveLastContact = now;
                            }
                        }
                        const bool airborne = g->liveLastContact < 0.0f ||
                            now - g->liveLastContact >= PlayerAnimation::AirborneContactTicks * 0.032f;
                        picked = PlayerAnimation::pickMoveAnimation(g->torqueVelocity.x, g->torqueVelocity.y,
                            g->bodyYaw, airborne ? PlayerAnimation::AirborneContactTicks : 0,
                            g->falling, g->jetting);
                    }
                    if (!g->moveAnimValid || g->moveAction != picked.action) {
                        g->moveAnimValid = true;
                        g->moveAction = picked.action;
                        g->moveTimeScale = picked.timeScale;
                        g->moveStartTime = now;
                        if (getenv("TORCH_LIVE_MOTION_TRACE"))
                            fprintf(stderr, "LIVE MOTION rider=%d clip=%s jet=%d fall=%d speed=%.2f\n",
                                    idx, PlayerAnimation::TableActionNames[picked.action], g->jetting,
                                    g->falling, std::hypot(g->torqueVelocity.x, g->torqueVelocity.y));
                    }
                    const auto& table = g->shape->actionTable;
                    int index = g->moveAction < (int)table.size() ? table[g->moveAction] : -1;
                    if (index < 0 && !table.empty()) index = table[PlayerAnimation::Root];
                    if (index >= 0 && index < (int)g->shape->animations.size()) {
                        animationIndex = index;
                        animation = &g->shape->animations[index];
                        const float cycles = animation->duration > 0.0f
                            ? std::max(0.0f, now - g->moveStartTime) * g->moveTimeScale / animation->duration
                            : 0.0f;
                        animationPosition = animation->looping ? cycles - std::floor(cycles)
                                                                : std::clamp(cycles, 0.0f, 1.0f);
                    }
                }
                DTSShape::BlendThread blends[4]{};
                int numBlends = 0;
                if (player) {
                    auto addBlend = [&](int index, float position) {
                        if (index < 0 || index >= (int)g->shape->animations.size()) return;
                        const auto& clip = g->shape->animations[index];
                        if (clip.blend) blends[numBlends++] = {index, std::clamp(position, 0.0f, 1.0f) * clip.duration};
                    };
                    auto findIndex = [&](const char* name) {
                        const auto* clip = findAnimation(*g->shape, name);
                        return clip ? (int)(clip - g->shape->animations.data()) : -1;
                    };
                    int arm = g->armAction >= 0 && g->armAction < (int)g->shape->actionTable.size()
                        ? g->shape->actionTable[g->armAction] : -1;
                    if (arm < 0) arm = findIndex("look");
                    addBlend(arm, (g->headPitch + 1.0f) * 0.5f);
                    addBlend(findIndex("head"), (g->headPitch + 1.0f) * 0.5f);
                    addBlend(findIndex("headside"), (g->headYaw + 1.0f) * 0.5f);
                    if (playerJets || g->jetFlarePosition > 0.0f) {
                        const int index = findIndex("jetflare");
                        if (index >= 0) {
                            const auto& flare = g->shape->animations[index];
                            if (flare.duration > 0.0f) {
                                const float step = dt / flare.duration;
                                g->jetFlarePosition = g->mountObject >= 0 || g->damageState != 0
                                    ? 0.0f : std::clamp(g->jetFlarePosition +
                                        (playerJets ? step : -step), 0.0f, 1.0f);
                                blends[numBlends++] = {index, g->jetFlarePosition * flare.duration};
                            }
                        }
                    }
                }
                int primaryBlend = 0;
                if (jetVehicle) {
                    appendVehicleJetThreads(*g->shape, *g, vehicleFx ? g->thrustDirection : -1,
                                            vehicleFx && g->vehicleJetting,
                                            std::clamp(dt, 0.0f, 0.25f), (float)Timer::now(),
                                            blends, numBlends);
                    if (!animation && numBlends > 0) {
                        primaryBlend = 1;
                        animationIndex = blends[0].animationIndex;
                        animation = &g->shape->animations[animationIndex];
                        animationPosition = animation->duration > 0.0f
                            ? blends[0].time / animation->duration : 0.0f;
                    }
                }
               w->applyShapeLighting(*g->shape, g->shapeLight, model * g->shape->upOrientation(),
                                     dt * 1000.0f);
                if (animationIndex >= 0) {
                    const float phaseTime = animationPosition * animation->duration;
                    if (player)
                        applyPlayerPoseTransition(*g->shape, *g, animationIndex, phaseTime, (float)Timer::now());
                    g->shape->renderAnimationIndex(animationIndex, phaseTime,
                                              overrideCount ? overrides : nullptr, overrideCount,
                                              blends + primaryBlend, numBlends - primaryBlend,
                                              DTSShape::SelectDetail);
                    g->shape->transition = {};
                } else {
                    g->shape->render(DTSShape::SelectDetail, overrideCount ? overrides : nullptr,
                                     overrideCount);
                }
                if (playerJets && g->hasDatablock) {
                    const auto block = nativeDatablocks.find((uint32_t)g->datablockId);
                    if (block != nativeDatablocks.end() && block->second.decoded.isPlayerData) {
                        const auto& armor = block->second.decoded;
                        const Point3F velocity = Math::torquePointToYUp(
                            {g->torqueVelocity.x, g->torqueVelocity.y, g->torqueVelocity.z});
                        const int nozzleCount = syncPlayerJetNozzles(*w, *g->shape, g->renderModel,
                            liveJetEmitterKey(g->lifetime), armor.playerJetEmitterRef, velocity,
                            nativeDatablocks);
                        auto [it, started] = livePlayerJets.try_emplace(g->lifetime);
                        auto& jet = it->second;
                        const Point3F soundPos{g->renderModel.m[0][3], g->renderModel.m[1][3],
                                               g->renderModel.m[2][3]};
                        auto& audio = Engine::instance().audio();
                        const uint32_t profile = armor.playerSounds.empty() ? 0 : armor.playerSounds[0];
                        if (started || jet.soundProfile != profile) {
                            if (jet.source) audio.releaseSource(jet.source);
                            jet.slot = idx;
                            jet.soundProfile = profile;
                            jet.source = audio.isInitialized() ? playNativeAudioProfile(
                                audio, nativeDatablocks, profile, soundPos, true, true) : nullptr;
                        } else if (jet.source) {
                            jet.source->setPosition(soundPos);
                        }
                        jet.seen = true;
                        ++jet.frames;
                        if ((jet.frames == 1 || jet.frames == 4) && getenv("TORCH_LIVE_JET_TRACE"))
                            fprintf(stderr, "LIVE JET %s slot=%d life=%llu emitter=%u nozzles=%d profile=%u sound=%d at=%.3f,%.3f,%.3f\n",
                                    started ? "start" : "move", idx, (unsigned long long)g->lifetime,
                                    armor.playerJetEmitterRef, nozzleCount, profile, jet.source != nullptr,
                                    soundPos.x, soundPos.y, soundPos.z);
                        if (started && !nozzleCount && getenv("TORCH_LIVE_JET_TRACE")) {
                            const auto emitter = nativeDatablocks.find(armor.playerJetEmitterRef);
                            const bool knownEmitter = emitter != nativeDatablocks.end() &&
                                                      emitter->second.decoded.hasEmitter;
                            const auto* refs = knownEmitter ? &emitter->second.decoded.emitter.particleRefs : nullptr;
                            const uint32_t particleRef = refs && !refs->empty() ? refs->front() : 0;
                            const auto particle = nativeDatablocks.find(particleRef);
                            fprintf(stderr, "LIVE JET assets slot=%d model=%s pose=%zu/%zu node=%d/%d emitterReady=%d particle=%u ready=%d\n",
                                    idx, armor.shapeFile.c_str(), g->shape->animatedNodeWorld.size(),
                                    g->shape->nodes.size(), g->shape->findNode("jetnozzle0"),
                                    g->shape->findNode("jetnozzle1"), knownEmitter, particleRef,
                                    particle != nativeDatablocks.end() && particle->second.decoded.hasParticle);
                        }
                    }
                }
                if (vehicleFx && g->hasDatablock) {
                    const auto block = nativeDatablocks.find((uint32_t)g->datablockId);
                    if (block != nativeDatablocks.end() && block->second.decoded.isVehicleData) {
                        const auto& data = block->second.decoded;
                        const auto emitted = syncVehicleJetNozzles(*w, *g->shape, g->renderModel,
                            liveJetEmitterKey(g->lifetime), *g, g->renderRotation, data, nativeDatablocks);
                        auto& fx = liveVehicleJets[g->lifetime];
                        const Point3F soundPos{g->renderModel.m[0][3], g->renderModel.m[1][3],
                                               g->renderModel.m[2][3]};
                        auto& audio = Engine::instance().audio();
                        const uint32_t profile = g->vehicleJetting ? data.vehicleJetSound : 0;
                        if (profile != fx.soundProfile) {
                            if (fx.source) audio.releaseSource(fx.source);
                            fx.source = profile && audio.isInitialized() ? playNativeAudioProfile(
                                audio, nativeDatablocks, profile, soundPos, true, true) : nullptr;
                            fx.soundProfile = profile;
                        } else if (fx.source) {
                            fx.source->setPosition(soundPos);
                        }
                        if (const char* trace = getenv("TORCH_LIVE_VEHICLE_JET_TRACE");
                            trace && idx == atoi(trace) &&
                            (fx.slot < 0 || fx.boost != g->vehicleJetting || fx.thrust != g->thrustDirection ||
                             fx.trails != emitted.trails || fx.nozzles != emitted.boost)) {
                            fprintf(stderr, "LIVE VEHICLE FX slot=%d life=%llu boost=%d direction=%d "
                                    "nozzles=%d trails=%d speed=%.2f scale=%.3f profile=%u sound=%d "
                                    "at=%.3f,%.3f,%.3f\n", idx, (unsigned long long)g->lifetime,
                                    g->vehicleJetting, g->thrustDirection, emitted.boost, emitted.trails,
                                    emitted.forwardSpeed, emitted.trailScale, profile, fx.source != nullptr,
                                    soundPos.x, soundPos.y, soundPos.z);
                        }
                        fx.slot = idx;
                        fx.boost = g->vehicleJetting;
                        fx.thrust = g->thrustDirection;
                        fx.trails = emitted.trails;
                        fx.nozzles = emitted.boost;
                        fx.seen = true;
                    }
                }
                if (auto requested = requestedMounts.find(idx); requested != requestedMounts.end()) {
                    MountFrames& frames = liveMounts[idx];
                    const auto& nodes = g->shape->animatedNodeWorld.size() == g->shape->defaultTransforms.size()
                        ? g->shape->animatedNodeWorld : g->shape->defaultTransforms;
                    for (int point = 0; point < 32; ++point) {
                        if (!(requested->second & (1u << point))) continue;
                        const int node = g->shape->findNode(("mount" + std::to_string(point)).c_str());
                        if (node < 0 || node >= (int)nodes.size()) continue;
                        frames.frame[point] = g->renderModel * nodes[node];
                        frames.valid |= 1u << point;
                    }
                }
                if (seatFrame && getenv("TORCH_LIVE_ORBIT_TRACE"))
                    fprintf(stderr, "LIVE SEAT rider=%d parent=%d node=%d action=%d clip=%d:%s phase=%.3f at=%.2f,%.2f,%.2f\n",
                            idx, g->mountObject, g->mountNode, g->actionAnim, animationIndex,
                            animation ? animation->name.c_str() : "-", animationPosition,
                            rp.x, rp.y, rp.z);
                {
                    auto block = g->hasDatablock ? nativeDatablocks.find((uint32_t)g->datablockId)
                                                 : nativeDatablocks.end();
                    drawShieldImpact(idx,*g,model,*g->shape,(float)Timer::now(),
                        block != nativeDatablocks.end() ? &block->second.decoded : nullptr, [&]() {
                            if (animationIndex >= 0)
                                g->shape->renderAnimationIndex(animationIndex,
                                    animationPosition * animation->duration,
                                    overrideCount ? overrides : nullptr, overrideCount,
                                    blends + primaryBlend, numBlends - primaryBlend, DTSShape::SelectDetail);
                            else
                                g->shape->render(DTSShape::SelectDetail, overrideCount ? overrides : nullptr,
                                                 overrideCount);
                        });
                }
                g->shape->cloakTextureOverride = nullptr;
               g->shape->alphaScale = 1.0f;

             // ShapeBase images are mounted on every owning shape, not only players.
             for (int img = 0; img < 8; ++img) {
                 const auto& mounted = g->mountedImages[img];
                 if (mounted.shapePath.empty()) continue;
                 DTSShape* imageShape = demoWeaponShape(mounted.shapePath.c_str());
                 if (!imageShape || !imageShape->loaded) continue;
                 const auto imageData = nativeDatablocks.find((uint32_t)mounted.datablockId);
                 MatrixF imageModel;
                 if (!mountedImageModel(g->renderModel, *g->shape, *imageShape, mounted.mountPoint,
                         imageData != nativeDatablocks.end() ? &imageData->second.decoded : nullptr,
                         true, imageModel)) continue;
                 if (const char* trace = getenv("TORCH_LIVE_IMAGE_TRACE");
                     trace && img == 0 && idx == atoi(trace) && animation) {
                     fprintf(stderr, "LIVE IMAGE rider=%d clip=%s phase=%.3f owner=%.3f,%.3f,%.3f handImage=%.3f,%.3f,%.3f\n",
                             idx, animation->name.c_str(), animationPosition, rp.x, rp.y, rp.z,
                             imageModel.m[0][3], -imageModel.m[2][3], imageModel.m[1][3]);
                 }
                  r.setModel(imageModel);
                  imageShape->lighting = g->shape->lighting;
                  renderMountedImage(*imageShape, mounted.animation, demoTime);
              }
          }
        }

    }

    if (!demoPlaying) w->endProjectileTrailSync();
    if (!livePlayerJets.empty()) finishLivePlayerJets();
    if (!liveVehicleJets.empty()) finishLiveVehicleJets();

    // The local observer monitor is independent of the per-player aim guides.
    // Render the followed player first so a crowded server cannot displace it.
    int monitorHudGhost = -1;
    if (demoPlaying && demoParser && !demoMatchEnded && !viewPassActive_) {
        const auto& options = HookOptions::instance();
        const bool allGuides = options.getBool("render.view_screens");
        const bool observedMonitor = options.getBool("render.view_screen_picture");
        if (allGuides || observedMonitor) {
            const bool monitorLines = options.getBool("render.view_screen_lines");
            const int followed = viewScreenFollowedGhost();
            const GhostTracker& screenGhosts = demoParser->getGhostTracker();
            const auto& screenBlocks = demoParser->getInitialBlock().dataBlocks;
            const float monitorDistance = options.getFloat("render.view_screen_distance");
            const float monitorWidth = options.getFloat("render.view_screen_width");
            const float aspect = r.config().height > 0 ? (float)r.config().width / (float)r.config().height : 1.0f;
            constexpr float guideDistance = 4.0f;
            int guideCount = 0;
            bool monitorPictureDrawn = false, monitorHudDrawn = false;
            const auto drawView = [&](int idx) {
                const auto layers = ViewScreen::layers(idx == followed, allGuides, observedMonitor, monitorLines);
                if (!layers.monitor && !layers.lines) return;
                const GhostEntry* g = screenGhosts.getGhost(idx);
                if (!g || !ObserverParity::isPlayerClass(g->className) || !ObserverParity::isPositionReady(g->hasPosition)) return;
                const Vec3& at = g->hasRendered ? g->renderPos : g->position;
                Point3F aimTorque;
                if (idx == controlGhostIndex && spectateGhostIndex < 0 && demoHasOrientation && g->mountObject < 0) {
                    // The recorder's look comes from its moves, not ghost updates.
                    const Vec3 view = T2Demo::cameraDirectionFromYawPitch(renderViewYaw() + renderHeadZ(), renderViewPitch());
                    aimTorque = {view.x, view.y, view.z};
                } else {
                    float maxLookAngle = 0.0f;
                    if (g->hasDatablock) {
                        auto data = screenBlocks.find((uint32_t)g->datablockId);
                        if (data != screenBlocks.end()) maxLookAngle = data->second.decoded.playerMaxLookAngle;
                    }
                    aimTorque = playerAimDirection(g->bodyYaw, g->headYaw, g->headPitch, maxLookAngle);
                }
                Point3F eye = Math::torquePointToYUp({at.x, at.y, at.z + 2.1f});
                if (auto eyeIt = demoEyePositions.find(idx); eyeIt != demoEyePositions.end()) eye = eyeIt->second;
                if (ViewScreen::cameraInsideView(finalCam, eye)) return; // do not draw across a first-person view
                const float distance = layers.monitor ? monitorDistance : guideDistance;
                const Point3F aimYUp = Math::torquePointToYUp(aimTorque);
                const ViewScreen::Screen screen = layers.monitor
                    ? ViewScreen::buildMonitor(eye, aimYUp, aspect, distance, monitorWidth)
                    : ViewScreen::build(eye, aimYUp, 90.0f, aspect, distance);
                if (!screen.valid) return;
                if (layers.monitor) {
                    monitorHudGhost = idx;
                    if (renderViewScreenPicture(idx, eye, aimTorque)) {
                        r.drawTexturedQuad(screen.corner[0], screen.corner[1], screen.corner[2], screen.corner[3],
                                           viewScreenPicture, {1, 1, 1, 1}, 0.0f, 1.0f, 1.0f, 0.0f, false);
                        monitorPictureDrawn = true;
                    }
                }
                if (layers.monitor && viewScreenHudGhost == idx && viewScreenTexture) {
                    monitorHudDrawn = true;
                    // The real PlayGui and NavHud, captured from the same eye, nudged toward it.
                    Point3F c[4];
                    for (int i = 0; i < 4; ++i)
                        c[i] = {screen.corner[i].x + (screen.eye.x - screen.corner[i].x) * 0.004f,
                                screen.corner[i].y + (screen.eye.y - screen.corner[i].y) * 0.004f,
                                screen.corner[i].z + (screen.eye.z - screen.corner[i].z) * 0.004f};
                    r.drawTexturedQuad(c[0], c[1], c[2], c[3], viewScreenTexture, {1, 1, 1, 1}, 0.0f, 1.0f, 1.0f, 0.0f, false);
                } else if (layers.guideHud) {
                    // No HUD state is networked for other players: a crosshair and compass tape.
                    const auto sub = [](const Point3F& a, const Point3F& b) { return Point3F{a.x - b.x, a.y - b.y, a.z - b.z}; };
                    const Point3F halfRight = sub(screen.corner[1], screen.corner[0]);
                    const Point3F halfUp = sub(screen.corner[0], screen.corner[3]);
                    const auto at = [&](float x, float y) {  // x, y in -1..1 across the screen
                        return Point3F{screen.center.x + halfRight.x * 0.5f * x + halfUp.x * 0.5f * y,
                                       screen.center.y + halfRight.y * 0.5f * x + halfUp.y * 0.5f * y,
                                       screen.center.z + halfRight.z * 0.5f * x + halfUp.z * 0.5f * y};
                    };
                    const ColorF hud{0.55f, 1.0f, 0.55f, 0.95f};
                    for (const float s : {-1.0f, 1.0f}) {
                        r.drawLine(at(0.04f * s, 0), at(0.10f * s, 0), hud);
                        r.drawLine(at(0, 0.07f * s), at(0, 0.18f * s), hud);
                    }
                    const float heading = std::atan2(aimYUp.x, -aimYUp.z) * 180.0f / 3.14159265f;
                    for (const auto& tick : ViewScreen::headingTicks(heading)) {
                        const float len = tick.level == 2 ? 0.10f : tick.level == 1 ? 0.07f : 0.04f;
                        r.drawLine(at(tick.x * 0.9f, 0.92f), at(tick.x * 0.9f, 0.92f - len), hud);
                    }
                    r.drawLine(at(0, 0.97f), at(0, 0.80f), {1, 1, 1, 0.9f});
                }
                if (layers.lines) {
                    const ColorF edge{0.2f, 0.9f, 1.0f, 0.9f}, ray{0.2f, 0.9f, 1.0f, 0.45f};
                    for (int i = 0; i < 4; ++i) {
                        r.drawLine(screen.corner[i], screen.corner[(i + 1) % 4], edge);
                        r.drawLine(screen.eye, screen.corner[i], ray);
                    }
                    r.drawLine(screen.eye, screen.center, {1.0f, 0.25f, 0.2f, 0.8f});
                    r.drawSprite(screen.center, 0.08f * std::max(1.0f, distance * 0.5f), {1.0f, 0.2f, 0.15f, 1.0f});
                }
                if (!layers.monitor) ++guideCount;
            };
            if (followed >= 0) drawView(followed);
            if (allGuides) for (int idx : screenGhosts.getAllIndices()) {
                if (guideCount >= 64) break;
                if (idx != followed) drawView(idx);
            }
            if (getenv("TORCH_VIEWSCREEN_TRACE")) {
                const std::string status = "VIEWSCREEN followed=" + std::to_string(followed)
                    + " monitor=" + std::to_string(monitorHudGhost) + " picture=" + std::to_string(monitorPictureDrawn)
                    + " hud=" + std::to_string(monitorHudDrawn) + " monitorLines=" + std::to_string(monitorLines)
                    + " width=" + std::to_string(monitorWidth) + " distance=" + std::to_string(monitorDistance)
                    + " guides=" + std::to_string(guideCount);
                static std::string lastStatus;
                if (lastStatus != status) {
                    Console::instance().printf(LogLevel::Info, "%s", status.c_str());
                    lastStatus = status;
                }
            }
        }
    }

    // 3D demo path trail
    if (demoPlaying && demoPathCount > 1) {
        // Full path in dim green
        r.drawLineStrip(demoPath, {0.2f, 0.8f, 0.2f, 0.6f});
    }

    zoneMark(FrameTelemetry::LiveGhosts);
    if (viewPassActive_) {
        r.endFrame();
        return;
    }
    if (eng.hasGuiRenderer())
        eng.guiRenderer().captureCommanderTv(commanderFeed);
    // Grade the completed world color only, never an offscreen monitor, a
    // commander feed, or the HUD/GUI (including translucent HUD elements).
    if (w && worldShown && !commanderFeed && !shapeViewerActive && !testShapeLoaded) {
        if (auto* ts = eng.script().ts(); ts &&
            ts->getGlobal("$pref::Torch::ModernLighting").toBool() &&
            ts->getGlobal(WorldPost::preference).toBool()) {
            r.flushSpriteBatch();
            WorldPost::render();
        }
    }
    // The HUD switches to its 2D projection, so it draws after every 3D
    // pass (world, demo and live ghosts).
    // Several world renderers change the blend function for additive passes;
    // establish normal source-alpha compositing for the in-game HUD and GUI.
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    if (hud && !mapperMode && (gameState == Playing ||
                               (gameState == Dead && !demoPlaying)))
        hud->render(this);
    zoneMark(FrameTelemetry::Hud);

    // Mapper uses the normal script bootstrap for asset/datablock definitions,
    // but its output is a world-only inspection frame.
    if (!mapperMode) {
        auto& eng2 = Engine::instance();
        glDisable(GL_DEPTH_TEST);
        glEnable(GL_BLEND);
        eng2.guiRenderer().render();
        glEnable(GL_DEPTH_TEST);
    }
    zoneMark(FrameTelemetry::Gui);

    r.endFrame();
}

// The monitor picture: the world as one player sees it, drawn into a texture by running the
// whole of Game::render again from their eye (viewPassActive_ switches off audio, shadow-map
// regeneration, the HUD and GUI, camera shake and the viewed player's own body, and dt is 0 so
// nothing advances). Returns false if it could not draw.
bool Game::renderViewScreenPicture(int ghostIndex, const Point3F& eyeYUp, const Point3F& aimTorque) {
    viewScreenHudGhost = -1;
    if (viewPassActive_ || !demoPlaying) return false;
    auto& eng = Engine::instance();
    auto& r = eng.renderer();
    auto& cfg = r.config();
    const int outW = eng.platform().drawableWidth(), outH = eng.platform().drawableHeight();
    if (outW <= 0 || outH <= 0) return false;
    const int height = std::min(540, outH);
    const int width = std::max(1, (int)std::lround(height * (float)outW / (float)outH));
    if (!viewScreenPictureFbo) glGenFramebuffers(1, &viewScreenPictureFbo);
    if (!viewScreenPicture) glGenTextures(1, &viewScreenPicture);
    if (!viewScreenPictureDepth) glGenRenderbuffers(1, &viewScreenPictureDepth);
    if (width != viewScreenPictureW || height != viewScreenPictureH) {
        GLint oldTexture;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &oldTexture);
        glBindTexture(GL_TEXTURE_2D, viewScreenPicture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, (GLuint)oldTexture);
        glBindRenderbuffer(GL_RENDERBUFFER, viewScreenPictureDepth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
        GLint previous;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previous);
        glBindFramebuffer(GL_FRAMEBUFFER, viewScreenPictureFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, viewScreenPicture, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, viewScreenPictureDepth);
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)previous);
        viewScreenPictureW = width;
        viewScreenPictureH = height;
    }
    r.flushSpriteBatch();
    GLint previousFbo, viewport[4];
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previousFbo);
    glGetIntegerv(GL_VIEWPORT, viewport);
    glBindFramebuffer(GL_FRAMEBUFFER, viewScreenPictureFbo);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)previousFbo);
        return false;
    }
    const int32_t savedW = cfg.width, savedH = cfg.height;
    const float savedFov = cfg.fov;
    const Point3F savedCamera = r.cameraPos, savedTarget = r.cameraTarget;
    cfg.width = width; cfg.height = height; cfg.fov = 90.0f;
    glViewport(0, 0, width, height);
    r.beginFrame({0.0f, 0.0f, 0.0f, 1.0f});
    // Torque space: the Y-up eye is (x, y, z) -> (x, -z, y).
    viewPassEye_ = {eyeYUp.x, -eyeYUp.z, eyeYUp.y};
    viewPassTarget_ = {viewPassEye_.x + aimTorque.x * 10.0f, viewPassEye_.y + aimTorque.y * 10.0f,
                       viewPassEye_.z + aimTorque.z * 10.0f};
    viewPassHide_ = ghostIndex;
    viewPassActive_ = true;
    render(0.0f);
    viewPassActive_ = false;
    viewPassHide_ = -1;
    r.flushSpriteBatch();
    // Use the monitor eye + view projection for NavHud, not the third-person
    // camera projection that will be restored for the main window below.
    captureViewScreenHud(ghostIndex);
    cfg.width = savedW; cfg.height = savedH; cfg.fov = savedFov;
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)previousFbo);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    r.setCamera(savedCamera, savedTarget, {0, 1, 0});
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_TRUE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    return true;
}

// The player whose HUD this client has: the one being spectated, else the one an observer camera
// orbits (live servers), else the control object.
int Game::viewScreenFollowedGhost() const {
    if (spectateGhostIndex >= 0) return spectateGhostIndex;
    if (demoPlaying && demoObserveGhost >= 0) return demoObserveGhost;  // the chase camera
    const int observed = getObservedGhostIndex();
    return observed >= 0 ? observed : controlGhostIndex;
}

// Capture the available HUD for the visible monitor. Tag the capture with
// the followed ghost so switching targets cannot display the previous HUD.
void Game::captureViewScreenHud(int ghostIndex) {
    viewScreenHudGhost = -1;
    if (ghostIndex < 0 || !demoPlaying || mapperMode) return;
    auto& eng = Engine::instance();
    const int width = eng.platform().drawableWidth(), height = eng.platform().drawableHeight();
    if (width <= 0 || height <= 0) return;
    GLint previousFbo, viewport[4];
    GLfloat clear[4];
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previousFbo);
    glGetIntegerv(GL_VIEWPORT, viewport);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, clear);
    if (!viewScreenFbo) glGenFramebuffers(1, &viewScreenFbo);
    if (!viewScreenTexture) glGenTextures(1, &viewScreenTexture);
    if (width != viewScreenWidth || height != viewScreenHeight) {
        GLint oldTexture;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &oldTexture);
        glBindTexture(GL_TEXTURE_2D, viewScreenTexture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, (GLuint)oldTexture);
        viewScreenWidth = width;
        viewScreenHeight = height;
        glBindFramebuffer(GL_FRAMEBUFFER, viewScreenFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, viewScreenTexture, 0);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, viewScreenFbo);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
        glViewport(0, 0, width, height);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        viewScreenHudGhost = eng.guiRenderer().renderPlayHud(ghostIndex) ? ghostIndex : -1;
        if (viewScreenHudGhost >= 0 && std::getenv("TORCH_VIEWSCREEN_TRACE")) {
            std::vector<uint8_t> px((size_t)width * height * 4);
            glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
            size_t lit = 0;
            for (size_t i = 3; i < px.size(); i += 4) lit += px[i] != 0;
            Console::instance().printf(LogLevel::Info, "view screen HUD capture %dx%d: %zu pixels with alpha",
                                       width, height, lit);
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)previousFbo);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    glClearColor(clear[0], clear[1], clear[2], clear[3]);
}

void Game::startLocalGame(const char* map, std::vector<MisObject>* sceneObjects) {
    Console::instance().printf(LogLevel::Info, "Starting local game");
    if (demoPlaying) stopDemoPlayback();
    setState(Loading);
    Engine::instance().audio().stopAll();
    clearProjectileAudio();
    clearMissionAudio();

    auto failLocalGame = [&]() {
        setState(MenuScreen);
        if (hud) hud->resetState();
        auto& gui = Engine::instance().guiRenderer();
        gui.clearDialogs();
        resetGameplayGui(gui);
        gui.setContentImmediate(gui.findControl("LobbyGui") ? "LobbyGui" : "LaunchGui");
        Engine::instance().platform().setRelativeMouse(false);
        Engine::instance().platform().showMouse(true);
    };
    std::string missionPath;

    if (map && map[0]) {
        missionPath = map;
        Console::instance().printf(LogLevel::Info, "Using specified mission: %s", missionPath.c_str());
    } else {
        // Dynamically discover available missions
        auto& fs = Engine::instance().fs();
        std::vector<std::string> allEntries;
        fs.listFiles(nullptr, allEntries);
        std::vector<std::string> foundMissions;
        for (auto& e : allEntries) {
            if (missionLower(e).starts_with("missions/") && isMissionFile(e))
                if (const std::string mission = missionLoadPath(e); !mission.empty())
                    foundMissions.push_back(mission);
        }

        if (!foundMissions.empty()) {
            std::sort(foundMissions.begin(), foundMissions.end(), [](const std::string& a, const std::string& b) {
                const std::string al = missionLower(a), bl = missionLower(b);
                return al == bl ? a < b : al < bl;
            });
            foundMissions.erase(std::unique(foundMissions.begin(), foundMissions.end(),
                [](const std::string& a, const std::string& b) {
                    return missionLower(a) == missionLower(b);
                }), foundMissions.end());
            missionPath = foundMissions[0];
            Console::instance().printf(LogLevel::Info, "Found %zu missions, loading: %s", foundMissions.size(), missionPath.c_str());
        } else {
            Console::instance().printf(LogLevel::Error, "No missions found in filesystem. Expected missions/*.mis in mounted stock resources.");
        }

        if (missionPath.empty()) {
            Console::instance().printf(LogLevel::Error, "Cannot start local game: no mission available. Place .mis/.ter files in missions/ directory.");
            failLocalGame();
            return;
        }
    }
    missionPath = missionLoadPath(missionPath);
    if (missionPath.empty()) {
        Console::instance().printf(LogLevel::Error, "Cannot start local game: unsafe mission name");
        failLocalGame();
        return;
    }

    // Classify weather by mission name for ambient audio selection

    if (sceneObjects && demoParser) w->sceneDataBlocks = &demoParser->getInitialBlock().dataBlocks;
    const bool worldLoaded = sceneObjects
        ? w->loadObjects(missionPath.c_str(), "demo scene ghosts", std::move(*sceneObjects))
        : w->load(missionPath.c_str());
    w->sceneDataBlocks = nullptr;
    if (worldLoaded) {
        // SinglePlayer missions (the training set) end on death; the
        // mission's own MissionTypes header says which it is. Update this only
        // after a successful load so a rejected replacement cannot change the
        // active mission's lifecycle rules.
        std::string missionText;
        Engine::instance().fs().readTextFile(missionPath.c_str(), missionText);
        missionRespawn = !missionIsSinglePlayer(parseMissionMetadata(missionPath, missionText));
        // Assign the local player's mission team before respawn selects a
        // team-specific SpawnSphere. Otherwise a previous online team's
        // replicated value can choose the wrong side during mission start.
        pl->setTeam(1);
        pl->respawn();
        previousFire = false;
        previousAltFire = false;
        previousReload = false;
        // Player::respawn already selected the team-specific SpawnSphere (or
        // the world's fallback spawn). Do not replace it with the generic
        // mission spawn here: that made local games ignore their authored
        // Storm/Inferno starting locations after the respawn selection.
        setState(Playing);
        Console::instance().printf(LogLevel::Info, "Game started on '%s'", missionPath.c_str());

        // Clear TS GUI dialogs and switch to in-game view
        auto& gui = Engine::instance().guiRenderer();
         gui.clearDialogs();
         gui.setContent("PlayGui");
         if (auto* weaponsHud = gui.findControl("weaponsHud")) {
            weaponsHud->visible = true;
            weaponsHud->fields["backgroundBitmap"] = "gui/hud_new_panel";
            weaponsHud->fields["highlightBitmap"] = "gui/hud_new_weaponselect";
            weaponsHud->fields["infiniteAmmoBitmap"] = "gui/hud_infinity";
            weaponsHud->hudSlots.resize(18);
            for (auto& slot : weaponsHud->hudSlots) {
                slot.visible = false;
                slot.active = false;
            }
            weaponsHud->activeHudSlot = -1;
            auto hudName = [&](int slot, const char* field) {
                if (auto* ts = Engine::instance().script().ts())
                    return ts->getGlobal("$WeaponsHudData[" + std::to_string(slot) + "," + field + "]").toString();
                return std::string();
            };
            for (int slot = 0; slot < (int)weaponsHud->hudSlots.size(); ++slot) {
                const std::string itemName = hudName(slot, "itemDataName");
                for (int weapon = 0; weapon < player().weaponCount(); ++weapon) {
                    std::string nativeName = player().weapon(weapon).type >= 0 &&
                        player().weapon(weapon).type < gWeaponCount
                        ? gWeaponTable[player().weapon(weapon).type].name : "";
                    if (nativeName == "Spinfusor") nativeName = "Disc";
                    else if (nativeName == "PlasmaGun") nativeName = "Plasma";
                    if (nativeName != itemName) continue;
                    auto& hudSlot = weaponsHud->hudSlots[slot];
                    hudSlot.name = itemName;
                    hudSlot.bitmap = hudName(slot, "bitmapName");
                    hudSlot.amount = player().weapon(weapon).ammo;
                    hudSlot.visible = true;
                    hudSlot.active = weapon == player().currentWeapon();
                    if (hudSlot.active) weaponsHud->activeHudSlot = slot;
                    break;
                }
            }
        }

        // AudioEmitter is a supported V12 mission object, distinct from the
        // weather loop below.  Use the mission fields directly so authored
        // map ambience survives local playback.
        auto& audio = Engine::instance().audio();
        clearMissionAudio();
        if (audio.config().enabled) {
            for (const auto& object : w->objects()) {
                 if (!object.audioEmitter) continue;
                 std::string fileName = object.audioFileName;
                 // A stock Training2 emitter contains one typo in the quoted
                 // path ("sandpatter1. wav"). Torque ignores that whitespace
                 // while resolving resource names; preserve the supplied
                 // asset and normalize only authored audio paths here.
                 fileName.erase(std::remove_if(fileName.begin(), fileName.end(),
                     [](unsigned char c) { return std::isspace(c); }), fileName.end());
                 if (fileName.empty()) continue;
                SoundBuffer* sound = audio.loadSound(fileName.c_str());
                if (!sound && fileName.rfind("audio/", 0) != 0)
                    sound = audio.loadSound(("audio/" + fileName).c_str());
                if (!sound) continue;
                  auto* source = audio.createSource(true);
                 if (!source) break;
                const Point3F position = Math::torquePointToYUp(object.pos);
                const bool is3D = object.audioIs3D;
                const bool looping = object.audioIsLooping;
                const float volume = std::max(0.0f, object.audioVolume);
                const float minDistance = std::max(0.001f, object.audioMinDistance);
                const float maxDistance = std::max(minDistance, object.audioMaxDistance);
                 source->setVolume(volume * audio.config().masterVolume *
                     audio.config().sfxVolume);
                 source->setLooping(looping);
                if (looping && (object.audioMinLoopGap > 0 || object.audioMaxLoopGap > 0 ||
                                object.audioLoopCount >= 0))
                    source->setLoopSchedule(object.audioLoopCount, object.audioMinLoopGap,
                                            object.audioMaxLoopGap, (uint32_t)emitterSources.size() + 1);
                if (is3D) {
                    source->setPosition(position);
                    source->setDistance(minDistance, maxDistance);
                }
                source->play(sound);
                 // Keep one-shot emitters owned by the mission too. OpenAL
                 // may retire them between frames, but cleanup must still be
                 // able to release every source deterministically.
                 emitterSources.push_back(source);
            }
        }

    } else {
        Console::instance().printf(LogLevel::Error, "Failed to load map '%s'", missionPath.c_str());
        failLocalGame();
    }
}

void Game::dispatchClientCommand(const std::vector<std::string>& raw, const std::vector<bool>& tagged) {
    // RemoteCommandEvent::process: every server command runs as the script
    // function clientCmd<name> with its arguments, tags expanded.
    const std::vector<std::string> args = RemoteCommand::scriptArguments(raw, tagged);
    if (args.empty()) return;
    if (commandTap) commandTap(args);
    if (auto* ts = Engine::instance().script().ts()) {
        if (!ts->dispatchClientCommand(args))
            Console::instance().printf(LogLevel::Warn,
                "Client: ignored unknown clientCmd '%s'", args[0].c_str());
    }
}

int Game::getObservedGhostIndex() const {
    if (!demoPlaying && isConnected()) {
        if (!serverPlayerGhostSynced || freeCamActive || spectateGhostIndex >= 0 ||
            !liveCameraOrbit || !liveCameraOrbit->target) return -1;
        const auto* camera = liveGhosts.getGhost(serverPlayerGhostIndex);
        const int target = *liveCameraOrbit->target;
        const auto* subject = liveGhosts.getGhost(target);
        return camera && camera->className == "Camera" && subject && subject->className != "Camera"
            ? target : -1;
    }
    if (demoCameraMode != 3 || demoOrbitGhost < 0 || !demoParser) return -1;
    const auto* control = demoParser->getGhostTracker().getGhost(getControlGhostIndex());
    return control && control->className == "Camera" ? demoOrbitGhost : -1;
}

void Game::connectToServer(const char* host, uint16_t port) {
    if (!host || !host[0] || port == 0) {
        Console::instance().printf(LogLevel::Warn, "Invalid server address");
        return;
    }
    clearVoicePlaybacks();
    if (!allowDemoConnection(isDemoBuildMode(Engine::instance().demoMode,
                                             config().dedicated), true,
                             Console::instance().getBoolVariable("demoAllowConnect", false),
                             Console::instance().getBoolVariable("demoAllowWatch", true))) {
        Console::instance().printf(LogLevel::Warn,
            "Demo mode policy rejected observer connection; set demoAllowWatch=1 to allow it");
        return;
    }
    if (demoPlaying) stopDemoPlayback();
    if (auto* ts = Engine::instance().script().ts()) ts->clearPackages();
    if (activeConn) {
        activeConn->disconnect();
        Engine::instance().network().destroyConnection(activeConn);
        activeConn = nullptr;
    }
    resetLiveMissionState();
    cfg.serverHost = host;
    cfg.serverPort = port;
    cfg.online = true;
    nativeDatablockShapes.clear();

    Console::instance().printf(LogLevel::Info, "Connecting to %s:%d...", host, port);

    auto& net = Engine::instance().network();
    activeConn = net.createConnection();
    {
        activeConn->setConnectCallback([this](bool success) {
            if (success) {
                Console::instance().printf(LogLevel::Info, "Connected!");
                activeConn->sendCommandPacket("setPlayerTeam 0");
                activeConn->sendCommandPacket("ScopeCommanderMap 1");
                activeConn->sendCommandPacket("WatchOnly ImaWatcher");
                liveSpectateInit = false;
                spectateGhostIndex = -1;
                liveFollowGhostIndex = -1;
                liveFollowCenterInit = false;
                setState(Dead);
                auto& gui = Engine::instance().guiRenderer();
                gui.clearDialogs();
                gui.setContent("PlayGui");
            } else {
                Console::instance().printf(LogLevel::Info, "Connection failed");
                // Transport failures must restore the same world, audio, HUD,
                // dialog, and pointer state as an explicit disconnect.
                resetLiveMissionState();
                cfg.online = false;
                Engine::instance().platform().setRelativeMouse(false);
                Engine::instance().platform().showMouse(true);
                setState(MenuScreen);
            }
        });

        // Install every callback before opening the socket. This keeps a fast
        // local response from racing the launch transition setup.
        activeConn->setCommandCallback([](const std::string& command) {
            if (!command.empty()) {
                Console::instance().printf(LogLevel::Warn,
                    "Ignored untrusted server command: %s", command.c_str());
            }
        });
        activeConn->setClientCommandCallback([this](const std::vector<std::string>& raw,
                                                    const std::vector<bool>& tagged) {
            dispatchClientCommand(raw, tagged);
        });
         activeConn->setStateCallback([this](const V12::ServerGameState& state) {
             for (const auto& [index, mask] : state.targetVisibleToggles)
                 liveTargetVisible[index & 15] ^= mask;
            if (state.hasCameraTransform) {
                const bool changedOrbit = liveCameraOrbit.has_value() != state.cameraOrbit.has_value() ||
                    (liveCameraOrbit && state.cameraOrbit && liveCameraOrbit->target != state.cameraOrbit->target);
                liveCameraOrbit = state.cameraOrbit;
                if (std::getenv("TORCH_LIVE_ORBIT_TRACE") && changedOrbit)
                    fprintf(stderr, "LIVE_CAMERA control=%d orbit=%d pivot=%d\n",
                        int(state.controlGhost), int(liveCameraOrbit.has_value()),
                        liveCameraOrbit && liveCameraOrbit->target ? int(*liveCameraOrbit->target) : -1);
                if (changedOrbit || !serverPlayerGhostSynced || serverPlayerGhostIndex != state.controlGhost) {
                    freeCamActive = false;
                    // Always ghosted players can arrive before the initial
                    // camera. A provisional auto-follow must not override it.
                    spectateGhostIndex = -1;
                    liveFollowGhostIndex = -1;
                    liveFollowCenterInit = false;
                }
                serverPlayerGhostIndex = state.controlGhost;
                serverPlayerGhostSynced = true;
                if (auto* camera = liveGhosts.getMutableGhost(state.controlGhost)) {
                    const auto& origin = state.compressionPoint;
                    camera->position = {origin.x, origin.y, origin.z};
                    camera->hasPosition = true;
                    camera->cameraEuler = {state.cameraPitch, 0.0f, state.cameraYaw};
                    camera->hasCameraEuler = true;
                }
            }
            if (state.hasDamageFlash) damageFlash = state.damageFlash;
            if (state.hasWhiteOut) whiteOut = state.whiteOut;
        });
        activeConn->setEpochCallback([this](uint64_t epoch) {
            Console::instance().printf(LogLevel::Info,
                "Observer protocol epoch reset: %llu",
                (unsigned long long)epoch);
            liveGhosts.clear();
            liveCameraOrbit.reset();
            demoShapeCache.clear(); // constructors are scoped to this server epoch
            nativeDatablockShapes.clear();
            nativeDatablocks.clear();
            liveTargets.clear();
            liveMissionCrc = 0;
            liveTeamScores.clear();
            liveMatchStarted_ = false;
            liveMatchEnded_ = false;
            liveMissionDisplayName_.clear();
            liveMissionType_.clear();
            liveLoadInfoLines_.clear();
            liveSpectateInit = false;
            spectateGhostIndex = -1;
        });
        activeConn->setDatablockCallback(
             [this](uint16_t objectId, uint8_t classId, uint16_t, uint16_t,
                    const std::string& className, const V12::DecodedDataBlock& data) {
                 if (!data.shapeFile.empty())
                     nativeDatablockShapes[objectId] = data.shapeFile;
                 ParsedDataBlock block;
                 block.objectId = objectId;
                 block.classId = classId;
                  block.className = className;
                  block.decoded = data;
                  if (className == "AudioProfile" && data.audioDescriptionRef != 0) {
                      auto description = nativeDatablocks.find(data.audioDescriptionRef);
                      if (description != nativeDatablocks.end()) {
                          block.decoded.audioVolume = description->second.decoded.audioVolume;
                           block.decoded.audioLooping = description->second.decoded.audioLooping;
                           block.decoded.audioLoopCount = description->second.decoded.audioLoopCount;
                           block.decoded.audioMinLoopGapMs = description->second.decoded.audioMinLoopGapMs;
                           block.decoded.audioMaxLoopGapMs = description->second.decoded.audioMaxLoopGapMs;
                          block.decoded.audioIs3D = description->second.decoded.audioIs3D;
                          block.decoded.audioMinDistance = description->second.decoded.audioMinDistance;
                          block.decoded.audioMaxDistance = description->second.decoded.audioMaxDistance;
                      }
                  }
                  nativeDatablocks[objectId] = std::move(block);
                  if (className == "AudioDescription") {
                      for (auto& [id, profile] : nativeDatablocks) {
                          if (profile.className != "AudioProfile" ||
                              profile.decoded.audioDescriptionRef != objectId) continue;
                          profile.decoded.audioVolume = data.audioVolume;
                           profile.decoded.audioLooping = data.audioLooping;
                           profile.decoded.audioLoopCount = data.audioLoopCount;
                           profile.decoded.audioMinLoopGapMs = data.audioMinLoopGapMs;
                           profile.decoded.audioMaxLoopGapMs = data.audioMaxLoopGapMs;
                          profile.decoded.audioIs3D = data.audioIs3D;
                          profile.decoded.audioMinDistance = data.audioMinDistance;
                          profile.decoded.audioMaxDistance = data.audioMaxDistance;
                      }
                   }
              });
         activeConn->setTargetCallback(
             [this](const V12::ServerEvent::TargetInfo* info, uint16_t targetId) {
                  if (!info) {
                   liveTargets.erase(targetId);
                   for (int ghostIndex : liveGhosts.getAllIndices()) {
                       GhostEntry* ghost = liveGhosts.getMutableGhost(ghostIndex);
                       if (ghost && ghost->targetId == (int)targetId)
                           applyLiveTargetInfoToGhost(*ghost, nullptr);
                   }
                     return;
                 }
                 auto& target = liveTargets[targetId];
                 target.targetId = targetId;
                 if (info->hasName) { target.hasName = true; target.name = info->name; }
                 if (info->hasSkin) { target.hasSkin = true; target.skin = info->skin; }
                 if (info->hasSkinPreference) { target.hasSkinPreference = true; target.skinPreference = info->skinPreference; }
                 if (info->hasVoice) { target.hasVoice = true; target.voice = info->voice; }
                  if (info->hasType) { target.hasType = true; target.type = info->type; }
                  if (info->hasSensorGroup) { target.hasSensorGroup = true; target.sensorGroup = info->sensorGroup; }
                 if (info->hasDataBlockId) { target.hasDataBlockId = true; target.dataBlockId = info->dataBlockId; }
                 if (info->hasRenderFlags) { target.hasRenderFlags = true; target.renderFlags = info->renderFlags; }
                 if (info->hasVoicePitch) { target.hasVoicePitch = true; target.voicePitch = info->voicePitch; }
                  for (int ghostIndex : liveGhosts.getAllIndices()) {
                      GhostEntry* ghost = liveGhosts.getMutableGhost(ghostIndex);
                      if (!ghost || ghost->targetId != (int)targetId) continue;
                      applyLiveTargetInfoToGhost(*ghost, &target);
                  }
             });
        activeConn->setMissionCallback([this](uint32_t crc) {
            if (liveMissionCrc != 0 && liveMissionCrc != crc) {
                resetLiveMissionState();
                if (activeConn && w)
                    w->cleanupMission();
            }
            liveMissionCrc = crc;
        });
        activeConn->setServerMessageCallback([this](const std::vector<std::string>& argv) {
            if (argv.empty()) return;
            if (argv[0] == "MissionStartPhase3" && argv.size() == 3 && w) {
                // Observer scene fallback: read, never execute, the mounted
                // mission description. The wire remains authoritative for actors.
                if (w->load(argv[2].c_str()))
                    Console::instance().printf(LogLevel::Info,
                        "Observer loaded local scene: %s", argv[2].c_str());
                return;
            }
            if (argv[0] == "ChatMessage") {
                // Remote clientCmdChatMessage runs through the client command
                // dispatch; only the plain chat event (text alone) lands here.
                if (argv.size() == 2) {
                     Console::instance().printf(LogLevel::Info, "[CHAT] %s", argv[1].c_str());
                     playChatBeep();
                    if (auto* ts = Engine::instance().script().ts();
                        ts && ts->hasFunction("addMessageHudLine"))
                        ts->callFunction("addMessageHudLine", {VMValue(argv[1])});
                }
                return;
            }
            if (argv[0] == "MissionEnd") {
                // GameConnection::endMission. The debrief messages that follow
                // only fill DebriefGui (and can arrive during play); the
                // stock DebriefGui is a mouse-driven screen even though the
                // simulation remains Playing while the summary is open.
                liveMatchEnded_ = true;
                Engine::instance().platform().setRelativeMouse(false);
                Engine::instance().platform().showMouse(true);
                clearProjectileAudio();
                clearMissionAudio();
                if (w) w->clearEffects();
                return;
            }
            if (argv[0] != "ServerMessage") return;
            if (argv.size() == 4 && argv[1] == "CloseHud" && argv[3] == "scoreScreen") {
                // The stock scoreboard toggle restores every play HUD
                // immediately, including weapons. Reapply the observer's
                // actual layout after the server closes the score dialog.
                if (auto* ts = Engine::instance().script().ts();
                    ts && ts->getGlobal("$HudMode").toString() == "Observer")
                    ts->callFunction("clientCmdDisplayHuds", {});
                return;
            }
            if (argv.size() >= 2 && argv[1] == "MsgMissionStart") {
                liveMatchStarted_ = true;
                liveMatchEnded_ = false;
                return;
            }
            if (argv.size() >= 2 && argv[1] == "MsgClientReady") {
                liveMatchStarted_ = false;
                liveMatchEnded_ = false;
                return;
            }
            if (argv.size() >= 5 && argv[1] == "MsgMissionDropInfo") {
                if ((!liveMissionDisplayName_.empty() || !liveMissionType_.empty()) &&
                    (liveMissionDisplayName_ != argv[2] || liveMissionType_ != argv[3]))
                    resetLiveMissionState();
                liveMissionDisplayName_ = argv[2];
                liveMissionType_ = argv[3];
                return;
            }
            if (argv.size() >= 2 && argv[1] == "MsgLoadInfo") {
                liveLoadInfoLines_.clear();
                return;
            }
            if (argv.size() >= 3 &&
                (argv[1] == "MsgLoadQuoteLine" || argv[1] == "MsgLoadObjectiveLine" ||
                 argv[1] == "MsgLoadRulesLine")) {
                if (liveLoadInfoLines_.size() < 128)
                    liveLoadInfoLines_.push_back(argv[2]);
                return;
            }
            if (argv.size() >= 2 && argv[1] == "MsgLoadInfoDone") return;
            if (argv.size() >= 4 &&
                (argv[1] == "MsgTeamScoreIs" || argv[1] == "MsgTeamScore")) {
                const int teamId = atoi(argv[2].c_str());
                const int score = atoi(argv[3].c_str());
                if (teamId > 0 && teamId < 64) {
                    liveTeamScores[teamId].teamId = teamId;
                    liveTeamScores[teamId].score = score;
                }
                return;
            }
             if (argv.size() >= 6 && argv[1] == "MsgCTFAddTeam") {
                 int teamId = 0;
                 if (!parseLiveIndex(argv[2], teamId) || teamId <= 0 || teamId >= 64) return;
                auto& team = liveTeamScores[teamId];
                team.teamId = teamId;
                team.name = argv[3];
                  team.flagStatus = liveFlagStatus(argv[4]);
                 team.flagCarrier = team.flagStatus == "held" && !argv[4].empty() ? argv[4] : "";
                team.score = atoi(argv[5].c_str());
                return;
            }
            if (argv.size() >= 5 &&
                (argv[1] == "MsgCTFFlagTaken" || argv[1] == "MsgCTFFlagDropped" ||
                 argv[1] == "MsgCTFFlagReturned" || argv[1] == "MsgCTFFlagCapped")) {
                 int teamId = 0;
                 if (!parseLiveIndex(argv[4], teamId) || teamId <= 0 || teamId >= 64) return;
                auto& team = liveTeamScores[teamId];
                team.teamId = teamId;
                team.flagStatus = argv[1] == "MsgCTFFlagTaken" ? "held" :
                                   argv[1] == "MsgCTFFlagDropped" ? "field" : "home";
                 team.flagCarrier = team.flagStatus == "held" && argv[2] != "0" ? argv[2] : "";
                return;
            }
        });
         activeConn->setGhostCallback([this](const V12::GhostUpdate& update,
                                             const V12::PlayerGhostState* state) {
              if (update.operation == V12::GhostUpdate::Operation::Delete) {
                   if ((serverPlayerGhostSynced && serverPlayerGhostIndex == update.index) ||
                       (liveCameraOrbit && liveCameraOrbit->target == update.index))
                       liveCameraOrbit.reset();
                   auto& audio = Engine::instance().audio();
                   auto projectileSound = projectileSoundSources.find(update.index);
                   if (projectileSound != projectileSoundSources.end()) {
                       audio.releaseSource(projectileSound->second);
                       projectileSoundSources.erase(projectileSound);
                   }
                  for (int slot = 0; slot < 4; ++slot) {
                      const uint64_t key = (static_cast<uint64_t>(update.index) << 3) |
                                           static_cast<uint64_t>(slot);
                      auto sound = shapeBaseSoundSources.find(key);
                      if (sound != shapeBaseSoundSources.end()) {
                          audio.releaseSource(sound->second);
                          shapeBaseSoundSources.erase(sound);
                      }
                  }
                  if (spectateGhostIndex == (int)update.index) {
                     spectateGhostIndex = -1;
                     liveFollowGhostIndex = -1;
                     liveFollowCenterInit = false;
                 }
                 liveGhosts.deleteGhost((int)update.index);
                 for (int index : liveGhosts.getAllIndices()) {
                     auto* rider = liveGhosts.getMutableGhost(index);
                     if (rider->mountObject != update.index) continue;
                     rider->liveDismountRevision = rider->liveActionRevision;
                     rider->liveNextContactProbe = 0.0f;
                     rider->liveLastContact = -1.0f;
                     rider->moveAnimValid = false;
                     rider->animLastIndex = rider->animPrevIndex = -1;
                     rider->mountObject = -1;
                     rider->mountNode = 0;
                     rider->hasRendered = false;
                     rider->hasRenderModel = false;
                 }
                return;
            }
            if (update.operation == V12::GhostUpdate::Operation::Create ||
                !liveGhosts.hasGhost((int)update.index)) {
                const char* name = V12::ghostClassName(update.classId);
                liveGhosts.createGhost((int)update.index, update.classId,
                                       name ? name : "Player");
            }
             if (!state) return;
             const bool isProjectile = update.classId == 3 || update.classId == 6 ||
                 update.classId == 7 || update.classId == 9 || update.classId == 13 ||
                 update.classId == 18 || update.classId == 19 || update.classId == 27 ||
                 update.classId == 30 || update.classId == 32 || update.classId == 36 ||
                 update.classId == 44 || update.classId == 46;
             if (isProjectile && state->hasPosition && state->hasDatablock) {
                 auto dataIt = nativeDatablocks.find(state->datablockId);
                 if (dataIt != nativeDatablocks.end()) {
                     auto& audio = Engine::instance().audio();
                     const Point3F projectilePosition = Math::torquePointToYUp(
                         {state->position.x, state->position.y, state->position.z});
                     auto soundIt = projectileSoundSources.find(update.index);
                     if (soundIt == projectileSoundSources.end()) {
                         const auto& data = dataIt->second.decoded;
                         const uint32_t fire = ProjectileAudio::fireProfile(
                             audio.isUnderwater(), data.projectileFireSoundRef,
                             data.projectileWetFireSoundRef);
                         if (fire) playNativeAudioProfile(audio, nativeDatablocks, fire,
                                                          projectilePosition);
                         SoundSource* source = playNativeAudioProfile(audio,
                             nativeDatablocks, data.projectileSoundRef,
                             projectilePosition, true);
                         if (source) projectileSoundSources.emplace(update.index, source);
                     } else if (audio.isSourceAlive(soundIt->second)) {
                         soundIt->second->setPosition(projectilePosition);
                     }
                 }
             }
              if (update.operation == V12::GhostUpdate::Operation::Create &&
                  update.classId == 38 && state->hasPosition && state->hasDatablock) {
                  auto splashIt = nativeDatablocks.find(state->datablockId);
                  if (splashIt != nativeDatablocks.end() && splashIt->second.decoded.hasSplash) {
                      const Point3F position = Math::torquePointToYUp(
                          {state->position.x, state->position.y, state->position.z});
                      w->spawnSplashEffect(position, splashIt->second.decoded, nativeDatablocks);
                  }
              }
              GhostEntry* ghost = liveGhosts.getMutableGhost((int)update.index);
              if (!ghost) return;
              if (state->waypointName) ghost->waypoint.name = *state->waypointName;
              if (state->waypointTeam) ghost->waypoint.team = *state->waypointTeam;
              if (state->waypointHidden) ghost->waypoint.hidden = *state->waypointHidden;
              if (state->hasInteriorAlarm) ghost->interiorAlarm = state->interiorAlarm;
              if (state->hasTargetId) ghost->targetId = state->targetId;
             if (state->hasDamageState && state->damageState >= 2) {
                 auto& audio = Engine::instance().audio();
                 for (int slot = 0; slot < 4; ++slot) {
                     const uint64_t key = (static_cast<uint64_t>(update.index) << 3) |
                                          static_cast<uint64_t>(slot);
                     auto sound = shapeBaseSoundSources.find(key);
                     if (sound != shapeBaseSoundSources.end()) {
                         audio.releaseSource(sound->second);
                         shapeBaseSoundSources.erase(sound);
                     }
                 }
             }
              if (ghost->targetId >= 0) {
                  auto target = liveTargets.find((uint16_t)ghost->targetId);
                  applyLiveTargetInfoToGhost(*ghost, target != liveTargets.end() ? &target->second : nullptr);
              } else {
                  applyLiveTargetInfoToGhost(*ghost, nullptr);
              }
              if (ObserverParity::isPlayerClass(ghost->className) && std::getenv("TORCH_NET_TRACE")) {
                  static std::map<int, std::string> lastTraced;
                  char line[160];
                  snprintf(line, sizeof(line), "target=%d known=%d name='%s' group=%d",
                           ghost->targetId, ghost->targetId >= 0 && liveTargets.count((uint16_t)ghost->targetId) ? 1 : 0,
                           ghost->playerName.c_str(), ghost->sensorGroup);
                  auto& last = lastTraced[(int)update.index];
                  if (last != line) {
                      last = line;
                      Console::instance().printf(LogLevel::Info, "NET player ghost %d: %s", (int)update.index, line);
                  }
              }
              if (state->hasPosition) {
                  ghost->position = {state->position.x, state->position.y, state->position.z};
                  ghost->hasPosition = true;
              }
              if (state->hasRotation) {
                  ghost->rotation = {state->rotation.x, state->rotation.y,
                                     state->rotation.z, state->rotationW};
                  ghost->hasRotation = true;
              }
              if (state->hasMovement) {
                  ghost->liveHasMove = true;
                  ghost->falling = state->falling;
                  ghost->jetting = state->jetting;
                  ghost->torqueVelocity = {state->velocity.x, state->velocity.y, state->velocity.z};
                  ghost->bodyYaw = state->bodyYaw;
              }
              if (state->hasHealth) ghost->health = state->health;
              if (state->hasMount) {
                  const int parent = state->mountParent == update.index ? -1 : state->mountParent;
                  if (ghost->mountObject != parent || ghost->mountNode != state->mountNode) {
                      if (ghost->mountObject >= 0 && parent < 0)
                          ghost->liveDismountRevision = ghost->liveActionRevision;
                      ghost->mountObject = parent;
                      ghost->mountNode = state->mountNode;
                      ghost->liveNextContactProbe = 0.0f;
                      ghost->liveLastContact = -1.0f;
                      ghost->moveAnimValid = false;
                      ghost->animLastIndex = ghost->animPrevIndex = -1;
                      ghost->hasRendered = false;
                      ghost->hasRenderModel = false;
                      if (getenv("TORCH_LIVE_ORBIT_TRACE"))
                          fprintf(stderr, "LIVE MOUNT rider=%u parent=%d node=%u action=%d\n",
                                  update.index, parent, (unsigned)state->mountNode, state->actionAnim);
                  }
              }
             if (state->damageRevision != ghost->damageRevision) {
                 // ShapeBase::unpackUpdate: an object already in the scene
                 // blows up when it becomes Destroyed or is blown apart.
                 const int previous = ghost->damageState;
                 const bool known = ghost->damageRevision != 0;
                 ghost->damageRevision = state->damageRevision;
                 ghost->blowApart = state->blowApart;
                 ghost->damageDir = {state->damageDir.x, state->damageDir.y, state->damageDir.z};
                 if (known && ghost->hasRenderModel && ghost->hasDatablock &&
                     ((previous != 2 && state->damageState == 2) || state->blowApart)) {
                     auto block = nativeDatablocks.find((uint32_t)ghost->datablockId);
                     if (block != nativeDatablocks.end())
                         w->blowUpShape(block->second.decoded, ghost->shape, ghost->renderModel,
                                        Math::torquePointToYUp({ghost->damageDir.x, ghost->damageDir.y,
                                                                ghost->damageDir.z}),
                                        nativeDatablocks, 0);
                 }
             }
              if (state->hasDamageState)
                  ghost->damageState = state->damageState;
              if (state->hasInvincible && serverPlayerGhostSynced &&
                  update.index == serverPlayerGhostIndex)
                  setInvincibleMode(state->invincibleTime, state->invincibleSpeed);
             if (state->hasEnergy) ghost->energy = state->energy;
             if (state->hasVehicleState && state->hasJetting)
                 ghost->vehicleJetting = state->jetting;
             if (state->hasThrustDirection) ghost->thrustDirection = state->thrustDirection;
             if (state->hasLinearMomentum) {
                 ghost->linearMomentum = {state->linearMomentum.x, state->linearMomentum.y,
                                          state->linearMomentum.z};
                 ghost->hasLinearMomentum = true;
             }
              if (state->hasSteering) {
                  ghost->steeringYaw = state->steeringYaw;
                  ghost->hasSteering = true;
              }
              if (state->hasFrozen) ghost->frozen = state->frozen;
             ghost->headPitch = state->headPitch;
             ghost->headYaw = state->headYaw;
              ghost->barrelPitch = state->barrelPitch;
              ghost->barrelYaw = state->barrelYaw;
               ghost->hasTurretAim = state->hasTurretAim;
               ghost->isMoving = state->moving;
               if (state->hasActionAnim && state->actionRevision != ghost->liveActionRevision) {
                   ghost->liveActionRevision = state->actionRevision;
                   ghost->actionAnim = state->actionAnim;
                   ghost->actionHoldAtEnd = state->actionHoldAtEnd;
                   ghost->actionAtEnd = state->actionAtEnd;
                   ghost->actionFirstPerson = state->actionFirstPerson;
                   ghost->actionAnimPos = state->actionAnimPosition;
                   ghost->actionTime = (float)Timer::now();
               }
               if (state->hasArmAction) ghost->armAction = state->armAction;
               for (int i = 0; i < 4; ++i) {
                  const auto& incoming = state->threads[i];
                  const bool changed = incoming.valid &&
                      (!ghost->threads[i].valid || ghost->threads[i].sequence != incoming.sequence ||
                       ghost->threads[i].state != incoming.state ||
                       ghost->threads[i].timescale != incoming.timescale ||
                       ghost->threads[i].position != incoming.position ||
                       ghost->threads[i].atEnd != incoming.atEnd);
                  ghost->threads[i].sequence = incoming.sequence;
                  ghost->threads[i].state = incoming.state;
                  ghost->threads[i].timescale = incoming.timescale;
                  ghost->threads[i].position = incoming.position;
                  ghost->threads[i].forward = incoming.forward;
                  ghost->threads[i].atEnd = incoming.atEnd;
                  ghost->threads[i].valid = incoming.valid;
                  if (changed) ghost->threadAnimTime = 0.0f;
              }
              for (int i = 0; i < 4; ++i)
                  ghost->soundThreads[i] = {state->soundThreads[i].profileId,
                                             state->soundThreads[i].playing,
                                             state->soundThreads[i].valid,
                                             state->soundThreads[i].revision};
               if (state->hasCloak) {
                  ghost->cloaked = state->cloaked;
                  ghost->hasCloak = true;
              }
                if (state->hasShield) {
                   ghost->shieldLevel = state->shieldLevel;
                   ghost->shieldNormal={state->shieldNormal.x,state->shieldNormal.y,state->shieldNormal.z};
                   ghost->shieldRevision=state->shieldRevision;
                   ghost->hasShield = true;
              }
                for (int i = 0; i < 8; ++i) {
                   if (!state->mountedImages[i].valid) continue;
                   const bool wasFiring = ghost->mountedImages[i].isFiring;
                   ghost->mountedImages[i] = {};
                  ghost->mountedImages[i].datablockId =
                      (int16_t)state->mountedImages[i].datablockId;
                  ghost->mountedImages[i].loaded = state->mountedImages[i].loaded;
                   ghost->mountedImages[i].isFiring = state->mountedImages[i].firing;
                   if (wasFiring != ghost->mountedImages[i].isFiring)
                       ghost->threadAnimTime = 0.0f;
                  if (state->mountedImages[i].datablockId >= 0) {
                      const auto image = nativeDatablocks.find(
                          (uint32_t)state->mountedImages[i].datablockId);
                      if (image != nativeDatablocks.end()) {
                          ghost->mountedImages[i].mountPoint =
                              image->second.decoded.hasMountPoint
                                  ? (int)image->second.decoded.mountPoint : 0;
                          // The wire path is relative to shapes/, just as
                          // it is in a recording's initial datablock table.
                          ghost->mountedImages[i].shapePath =
                              normalizeShapePath(image->second.decoded.shapeFile);
                      }
                  }
               }
                for (int i = 0; i < 6; ++i) {
                    ghost->wheels[i].angularVelocity = state->wheels[i].angularVelocity;
                    ghost->wheels[i].longitudinalDeformation = state->wheels[i].longitudinalDeformation;
                    ghost->wheels[i].lateralDeformation = state->wheels[i].lateralDeformation;
                   ghost->wheels[i].valid = state->wheels[i].valid;
               }
              if (state->hasDatablock) {
                  ghost->datablockId = state->datablockId;
                  ghost->hasDatablock = true;
                  const auto shapeIt = nativeDatablockShapes.find(state->datablockId);
                  if (shapeIt != nativeDatablockShapes.end()) {
                      auto path = normalizeShapePath(shapeIt->second);
                      if (ghost->shapeName != path) {
                          ghost->shapeName = std::move(path);
                          ghost->shape = nullptr;
                          ghost->animLastIndex = ghost->animPrevIndex = -1;
                      }
                  }
                  auto dataIt = nativeDatablocks.find(state->datablockId);
                  if (dataIt != nativeDatablocks.end() &&
                      dataIt->second.decoded.hasProjectileScale) {
                      const auto& scale = dataIt->second.decoded.projectileScale;
                      ghost->projectileScale = {
                          std::isfinite(scale.x) && scale.x > 0.0f ? scale.x : 1.0f,
                          std::isfinite(scale.y) && scale.y > 0.0f ? scale.y : 1.0f,
                          std::isfinite(scale.z) && scale.z > 0.0f ? scale.z : 1.0f};
                      ghost->hasProjectileScale = true;
                  }
              }
         });
         activeConn->setProjectileImpactCallback(
             [this](uint16_t ghostIndex, uint16_t classId,
                    const V12::ProjectileImpact& impact) {
                 if (!w) return;
                 V12::DecodedDataBlock fallbackData;
                 const V12::DecodedDataBlock* projectileData = &fallbackData;
                 if (impact.hasDatablock) {
                     auto projectileIt = nativeDatablocks.find(impact.datablockId);
                     if (projectileIt != nativeDatablocks.end())
                         projectileData = &projectileIt->second.decoded;
                 }
                 const V12::DecodedDataBlock* explosionData = nullptr;
                 if (projectileData->projectileExplosionRef != 0) {
                     auto explosionIt = nativeDatablocks.find(
                         (uint16_t)projectileData->projectileExplosionRef);
                     if (explosionIt != nativeDatablocks.end())
                     explosionData = &explosionIt->second.decoded;
                 }
                 const Point3F position = Math::torquePointToYUp(
                     {impact.position.x, impact.position.y, impact.position.z});
                 Point3F normal = Math::torquePointToYUp(
                     {impact.normal.x, impact.normal.y, impact.normal.z});
                 const float normalLength = std::sqrt(normal.x * normal.x + normal.y * normal.y + normal.z * normal.z);
                 if (!std::isfinite(normalLength) || normalLength < 0.001f)
                     normal = {0.0f, 1.0f, 0.0f};
                 else {
                     normal.x /= normalLength;
                     normal.y /= normalLength;
                     normal.z /= normalLength;
                 }
                   w->spawnExplosionEffect(position, projectileData, explosionData,
                                           &nativeDatablocks, normal, 0, impact.endedWithDecal);
                  const V12::DecodedDataBlock* soundExplosion = explosionData;
                  if (projectileData->projectileUnderwaterExplosionRef != 0 &&
                      Engine::instance().audio().isUnderwater()) {
                      auto underwater = nativeDatablocks.find(
                          projectileData->projectileUnderwaterExplosionRef);
                      if (underwater != nativeDatablocks.end())
                          soundExplosion = &underwater->second.decoded;
                  }
                  if (soundExplosion && soundExplosion->explosion.soundProfileRef != 0)
                      playNativeAudioProfile(Engine::instance().audio(), nativeDatablocks,
                                             soundExplosion->explosion.soundProfileRef, position);
                  auto projectileSound = projectileSoundSources.find(ghostIndex);
                  if (projectileSound != projectileSoundSources.end()) {
                      Engine::instance().audio().releaseSource(projectileSound->second);
                      projectileSoundSources.erase(projectileSound);
                  }
                  w->removeProjectileTrail((int)ghostIndex);
             });
         activeConn->setTargetControlCallback(
             [this](bool hasTarget, uint16_t targetId, bool hasPosition,
                    const V12Vec3& position, bool assign) {
                 if (!hasTarget || !assign) {
                     if (!hasTarget) {
                         serverPlayerGhostIndex = 0;
                         serverPlayerGhostSynced = false;
                         spectateGhostIndex = -1;
                         liveFollowGhostIndex = -1;
                         liveFollowCenterInit = false;
                     }
                     return;
                 }
                 serverPlayerGhostIndex = targetId;
                 serverPlayerGhostSynced = true;
                 if (activeConn) {
                     spectateGhostIndex = targetId;
                     if (hasPosition) {
                         liveFollowCenter = {position.x, position.y, position.z};
                         liveFollowCenterInit = true;
                     }
                 }
             });
           activeConn->setAudioCallback([this](const V12::ServerEvent& event) {
              auto& audio = Engine::instance().audio();
              if (event.hasVoiceStream) {
                  if (event.voiceCodec != 3) return;
                  const uint64_t key = (static_cast<uint64_t>(event.voiceClientId) << 16) |
                                       (static_cast<uint64_t>(event.voiceStream) << 8) |
                                       event.voiceCodec;
                  auto it = voicePlaybacks.find(key);
                  if (it != voicePlaybacks.end() && it->second->finished &&
                      event.voiceSequence != 0)
                      return;
                  // Sequence numbers restart at zero for each talk burst and
                  // wrap every 128 packets within a long burst. Preserve the
                  // decoder across a normal wrap, but reset it for a new burst.
                  if (VoiceStream::startsNewBurst(
                          it != voicePlaybacks.end(), event.voiceSequence,
                          it != voicePlaybacks.end() ? it->second->lastSequence : -1,
                          it != voicePlaybacks.end() && it->second->finished)) {
                      if (it != voicePlaybacks.end() && it->second->source)
                          audio.releasePcmStream(it->second->source);
                      auto playback = std::make_unique<VoicePlayback>();
                      if (audio.config().enabled && audio.config().masterVolume > 0.0f)
                          playback->source = audio.createPcmStream(audio.config().masterVolume);
                      voicePlaybacks[key] = std::move(playback);
                  }
                  it = voicePlaybacks.find(key);
                  if (it == voicePlaybacks.end()) return;
                  std::array<int16_t, TorchGsm::SamplesPerFrame> decoded{};
                  for (const auto& frame : event.voiceFrames) {
                      if (!it->second->decoder.decode(frame.data(), decoded)) {
                          if (it->second->source)
                              audio.releasePcmStream(it->second->source);
                          voicePlaybacks.erase(it);
                          return;
                      }
                      if (!it->second->source && audio.config().enabled &&
                          audio.config().masterVolume > 0.0f)
                          it->second->source = audio.createPcmStream(audio.config().masterVolume);
                      if (it->second->source)
                          audio.queuePcm16(it->second->source, decoded.data(), decoded.size(), 8000);
                  }
                  it->second->lastSequence = event.voiceSequence;
                  it->second->lastReceived = std::chrono::steady_clock::now();
                  if (event.voiceEndOfStream) {
                      if (it->second->source) audio.finishPcmStream(it->second->source);
                      it->second->finished = true;
                  }
                  return;
              }
              if (!audio.config().enabled || audio.config().sfxVolume <= 0)
                  return;
              // Audio profiles are the server's AudioProfile datablocks.
              const Point3F position = event.audioHasPosition
                  ? Math::torquePointToYUp({event.audioPosition.x,
                                            event.audioPosition.y,
                                            event.audioPosition.z})
                  : Point3F{};
              playNativeAudioProfile(audio, nativeDatablocks,
                                     static_cast<uint32_t>(event.audioProfileId), position);
          });
        if (!activeConn->connect(host, port)) {
            Console::instance().printf(LogLevel::Error, "Unable to connect to %s:%d", host, port);
            disconnectedCleanup();
        }
      }
}

static std::string extractMapName(const std::string& missionPath) {
    // Extract base name from paths like:
    // "Missions/Katabatic.mis", "base/missions/Training1.mis", "@vl2/missions.vl2/Katabatic.mis"
    std::string name = missionPath;
    auto slash = name.rfind('/');
    if (slash != std::string::npos) name = name.substr(slash + 1);
    auto dot = name.rfind('.');
    if (dot != std::string::npos) name = name.substr(0, dot);
    // Remove trailing whitespace
    while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.pop_back();
    return name;
}

// Returns true if a ghost with this class name should be rendered as a 3D model
// (as opposed to being a world-level object already rendered by World::render)
static bool isRenderableGhostClass(const std::string& className) {
    return !isWorldLevelGhostClass(className);
}

static bool isEffectOnlyGhostClass(const std::string& className) {
    return isProjectileGhostClass(className);
}

static void appendWheelNodeOverrides(GhostEntry& ghost, DTSShape& shape,
                                     const std::map<uint32_t,ParsedDataBlock>& dataBlocks,
                                     const Vec3& renderPosition, const Vec4& renderRotation,
                                     float dt, DTSShape::NodeOverride* overrides,
                                     int& overrideCount, int maxOverrides,
                                     float* wheelRotation) {
    if (!isWheeledVehicleGhostClass(ghost.className) || !shape.nativeDTS || !overrides ||
        !wheelRotation)
        return;
    auto setNodeOverride=[&](int node,const MatrixF& transform) {
        for (int j=0;j<overrideCount;++j) {
            if (overrides[j].nodeIndex!=node) continue;
            overrides[j].transform=transform;
            return;
        }
        if (overrideCount>=maxOverrides) return;
        overrides[overrideCount].nodeIndex=node;
        overrides[overrideCount].transform=transform;
        ++overrideCount;
    };
    std::vector<std::pair<int,float>> wheelThreads;
    std::vector<int> wheelSequences;
    float maxSteeringAngle=V12::DefaultMaxSteeringAngle;
    const V12::DecodedDataBlock* wheeledData=nullptr;
    if (ghost.hasDatablock) {
        const auto datablock=dataBlocks.find((uint32_t)ghost.datablockId);
        if (datablock!=dataBlocks.end()) {
            const auto& decoded=datablock->second.decoded;
            if (decoded.hasVehicleMaxSteeringAngle&&std::isfinite(decoded.vehicleMaxSteeringAngle)&&
                decoded.vehicleMaxSteeringAngle>1e-6f)
                maxSteeringAngle=decoded.vehicleMaxSteeringAngle;
            if (decoded.isWheeledVehicleData) wheeledData=&decoded;
        }
    }
    const float steerThread=wheelSteeringSequencePosition(ghost.steeringYaw,maxSteeringAngle);
    TorqueMath::Matrix vehicleTransform=TorqueMath::matrix(TorqueMath::Quat{
        renderRotation.x,renderRotation.y,renderRotation.z,renderRotation.w});
    vehicleTransform[3]=renderPosition.x;
    vehicleTransform[7]=renderPosition.y;
    vehicleTransform[11]=renderPosition.z;
    const auto* shapeWheelData=wheeledData
        ? wheeledVehicleWheelData(wheeledData->shapeFile,wheeledData->wheeledTireRadius) : nullptr;
    uint8_t wheelMask=0;
    for (int i=0;i<6;++i)
        if (ghost.wheels[i].valid||(shapeWheelData&&i<(int)shapeWheelData->size()))
            wheelMask|=(uint8_t)(1u<<i);
    const int wheelDatablock=ghost.hasDatablock?ghost.datablockId:-1;
    const std::string wheelShapeFile=wheeledData?wheeledData->shapeFile:std::string();
    const float decodedTireRadius=wheeledData?wheeledData->wheeledTireRadius:0.6f;
    const float wheelTireRadius=std::isfinite(decodedTireRadius)&&decodedTireRadius>=0.0f
        ? decodedTireRadius : 0.6f;
    const bool wheelAssetChanged=ghost.wheelSupportDatablockId!=wheelDatablock||
                                 ghost.wheelSupportShapeFile!=wheelShapeFile;
    if (wheelAssetChanged) std::fill_n(wheelRotation,6,0.0f);
    const float supportDx=renderPosition.x-ghost.wheelSupportPosition.x;
    const float supportDy=renderPosition.y-ghost.wheelSupportPosition.y;
    const float supportDz=renderPosition.z-ghost.wheelSupportPosition.z;
    const float supportRotationDot=std::fabs(renderRotation.x*ghost.wheelSupportRotation.x+
        renderRotation.y*ghost.wheelSupportRotation.y+renderRotation.z*ghost.wheelSupportRotation.z+
        renderRotation.w*ghost.wheelSupportRotation.w);
    const bool supportStateChanged=wheelAssetChanged||
        ghost.wheelSupportMask!=wheelMask||ghost.wheelSupportShapeFile!=wheelShapeFile||
        ghost.wheelSupportTireRadius!=wheelTireRadius||
        (ghost.wheelSupportSampled&&wheelSupportPoseChanged(
            supportDx*supportDx+supportDy*supportDy+supportDz*supportDz,supportRotationDot));
    ghost.wheelSupportTimer+=animationDelta(dt);
    if (shapeWheelData&&wheelMask&&wheelSupportSampleDue(
            ghost.wheelSupportTimer,ghost.wheelSupportSampled,supportStateChanged)) {
        for (int i=0;i<6;++i) {
            ghost.wheelSupportExtension[i]=1.0f;
            if (!(wheelMask&(1u<<i))||i>=(int)shapeWheelData->size()) continue;
            Point3F surfacePos{},surfaceNormal{0,0,1};
            (void)sampleWheeledWheelSupport(vehicleTransform,(*shapeWheelData)[(size_t)i],
                                            wheelTireRadius,
                                            ghost.wheelSupportExtension[i],surfacePos,surfaceNormal);
        }
        ghost.wheelSupportTimer=0.0f;
        ghost.wheelSupportSampled=true;
        ghost.wheelSupportPosition=renderPosition;
        ghost.wheelSupportRotation=renderRotation;
    } else if (!shapeWheelData||!wheelMask) {
        ghost.wheelSupportSampled=false;
    }
    ghost.wheelSupportDatablockId=wheelDatablock;
    ghost.wheelSupportShapeFile=wheelShapeFile;
    ghost.wheelSupportTireRadius=wheelTireRadius;
    ghost.wheelSupportMask=wheelMask;
    // T2 creates each wheel thread in onNewDataBlock before the first wheel
    // telemetry arrives; use the datablock's initial avel=0/extension=1 pose.
    for (int i = 0; i < 6 && overrideCount < maxOverrides; ++i) {
        const bool hasWheelData=shapeWheelData&&i<(int)shapeWheelData->size();
        if (!ghost.wheels[i].valid&&!hasWheelData) continue;
        const int shapeIndex=hasWheelData
            ? wheelShapeSequenceIndex(i,(*shapeWheelData)[(size_t)i].shapeIndex) : i;
        wheelRotation[i]=advanceWheelRotation(wheelRotation[i],
            ghost.wheels[i].valid?ghost.wheels[i].angularVelocity:0.0f,dt,ghost.frozen);

        const bool hasSteeringSequence=hasWheelData
            ? (*shapeWheelData)[(size_t)i].steering!=WheeledVehicleObject::WheelData::None
            : ghost.hasSteering;
        if (hasSteeringSequence) {
            if (const auto* turn=findAnimation(shape,("turn"+std::to_string(shapeIndex)).c_str())) {
                const int sequence=(int)(turn-shape.animations.data());
                wheelThreads.emplace_back(sequence,steerThread);
                wheelSequences.push_back(sequence);
            }
        }
        if (hasWheelData) {
            if (const auto* spring=findAnimation(shape,("spring"+std::to_string(shapeIndex)).c_str())) {
                const int sequence=(int)(spring-shape.animations.data());
                wheelThreads.emplace_back(sequence,
                    wheelSpringSequencePosition(ghost.wheelSupportExtension[i]));
                wheelSequences.push_back(sequence);
            }
        }
        const auto* wheel=findAnimation(shape,("wheel"+std::to_string(shapeIndex)).c_str());
        if (wheel) {
            const int sequence=(int)(wheel-shape.animations.data());
            wheelThreads.emplace_back(sequence,wheelRotationSequencePosition(wheelRotation[i]));
            wheelSequences.push_back(sequence);
        } else {
            // Some authored shapes expose a wheel/hub node without a wheelN
            // sequence; retain the fallback spin for those assets.
            int wheelNode=shape.findNode("hub"+std::to_string(shapeIndex));
            if (wheelNode<0) wheelNode=shape.findNode("wheel"+std::to_string(shapeIndex));
            if (wheelNode>=0&&wheelNode<(int)shape.defaultTransforms.size()) {
                MatrixF spin;
                spin.setRotationAxis({1,0,0},wheelRotation[i]);
                setNodeOverride(wheelNode,shape.defaultTransforms[(size_t)wheelNode]*spin);
            }
        }
    }
    if (!wheelThreads.empty()) {
        const auto pose=dtsThreadsPose(shape,wheelThreads);
        for (int sequence:wheelSequences) {
            for (const auto& key:shape.animations[(size_t)sequence].keyframes) {
                if (key.nodeIndex<0||key.nodeIndex>=(int)pose.size()) continue;
                setNodeOverride(key.nodeIndex,pose[(size_t)key.nodeIndex]);
            }
        }
    }
}


// Script-defined TSShapeConstructor datablocks (scripts/*.cs) name a shape's
// sequences as sequence0..sequenceN; the engine stops at the first empty one.
static std::vector<std::string> scriptShapeSequences(const std::string& shapePath) {
    std::vector<std::string> sequences;
    const std::string pathLower = missionLower(shapePath);
    auto fieldValue = [](const ScriptObject& object, const std::string& wanted) -> std::string {
        for (const auto& [key, value] : object.fields)
            if (missionLower(key) == wanted) return value.toString();
        return {};
    };
    for (const auto& [name, object] : ScriptEngine::instance().objects) {
        if (!object || missionLower(object->className) != "tsshapeconstructor") continue;
        const std::string base = missionLower(fieldValue(*object, "baseshape"));
        if (base.empty() || !(pathLower == base || pathLower.ends_with("/" + base))) continue;
        for (int i = 0; i < 127; ++i) {
            std::string entry = fieldValue(*object, "sequence" + std::to_string(i));
            if (entry.empty()) break;
            sequences.push_back(std::move(entry));
        }
        break;
    }
    return sequences;
}


void Game::updateDemoPlayerAnimation(float tickTime, bool silent) {
    if (!demoParser) return;
    const auto& blocks = demoParser->getInitialBlock().dataBlocks;
    GhostTracker& tracker = demoParser->getMutableGhostTracker();
    auto& audio = Engine::instance().audio();
    for (auto it = s_imageStateSounds.begin(); it != s_imageStateSounds.end();) {
        if (tracker.getGhost((int)(it->first / 8))) { ++it; continue; }
        audio.releaseSource(it->second);
        it = s_imageStateSounds.erase(it);
    }
    {
        static double lastPresence = -10.0;
        const double nowSec = Timer::now();
        if (nowSec - lastPresence >= 5.0 && ghostSoundTraceBudget(true)) {
            lastPresence = nowSec;
            Console::instance().printf(LogLevel::Info,
                "AUDIO tracker ghosts=%zu control=%d(present=%d) server=%u(present=%d synced=%d) live=%d",
                tracker.getAllIndices().size(), controlGhostIndex,
                (int)(tracker.getGhost(controlGhostIndex) != nullptr), (unsigned)serverPlayerGhostIndex,
                (int)(tracker.getGhost((int)serverPlayerGhostIndex) != nullptr), (int)serverPlayerGhostSynced,
                (int)demoLive);
        }
    }
    for (int index : tracker.getAllIndices()) {
        GhostEntry* g = tracker.getMutableGhost(index);
        if (!g) continue;
        // Diagnostics for the player's own ghost: what its weapon image receives.
        if (index == controlGhostIndex || (serverPlayerGhostSynced && (uint32_t)index == serverPlayerGhostIndex)) {
            static double lastOwnTrace = -10.0;
            const double nowSec = Timer::now();
            if (nowSec - lastOwnTrace >= 1.0 && ghostSoundTraceBudget(true)) {
                lastOwnTrace = nowSec;
                const auto& img = g->mountedImages[0];
                Console::instance().printf(LogLevel::Info,
                    "AUDIO own ghost=%d control=%d server=%u class=%s pos=%d img0{db=%d valid=%d trig=%d fire=%d loaded=%d ammo=%d} "
                    "input{fire=%d alt=%d} live=%d",
                    index, controlGhostIndex, (unsigned)serverPlayerGhostIndex, g->className.c_str(), (int)g->hasPosition,
                    (int)img.datablockId, (int)img.animation.valid(), (int)img.triggerDown, img.fireCount,
                    (int)img.loaded, (int)img.ammo, (int)currentInput.fire, (int)currentInput.altFire, (int)demoLive);
            }
        }
        // ShapeBase::updateImageState for each mounted image.
        for (int slot = 0; slot < 8; ++slot) {
            auto& image = g->mountedImages[slot];
            const int64_t soundKey = (int64_t)index * 8 + slot;
            if (image.datablockId < 0 || image.animationDatablock != image.datablockId) {
                if (auto playing = s_imageStateSounds.find(soundKey); playing != s_imageStateSounds.end()) {
                    audio.releaseSource(playing->second);
                    s_imageStateSounds.erase(playing);
                }
                s_imageStateIndex.erase(soundKey);
            }
            if (image.datablockId < 0) continue;
            if (image.animationDatablock != image.datablockId) {
                auto block = blocks.find((uint32_t)image.datablockId);
                std::vector<WeaponImage::StateData> states;
                if (block != blocks.end()) states = block->second.decoded.imageStates;
                image.animation = WeaponImage::Animation(std::move(states), tickTime,
                    (uint32_t)(index * 8 + slot + 1) * 2654435761u);
                image.animationDatablock = image.datablockId;
                // ShapeBase::unpackUpdate sets an image that arrives with the ghost's initial
                // update without its entry sound: a turret scoping in must not play "activate".
                if (image.initialMount) image.animation.takeSounds();
            }
            if (!image.animation.valid()) {
                static std::set<std::tuple<int, int, int>> reported;
                if (reported.insert({index, slot, (int)image.datablockId}).second)
                    traceGhostSoundNote("image has no state machine: ghost=%d slot=%d datablock=%d", index, slot,
                                        image.datablockId);
                continue;
            }
            WeaponImage::Flags flags;
            flags.triggerDown = image.triggerDown;
            flags.loaded = image.loaded;
            flags.ammo = image.ammo;
            flags.wet = image.wet;
            flags.target = image.target;
            flags.fireCount = image.fireCount;
            // Player::updateMove on the client's own control object: fire and alt-fire drive image
            // slots 0 and 1 from the local move, so its weapon fires (and sounds) on the click.
            if (demoLive && index == controlGhostIndex && ObserverParity::isPlayerClass(g->className) &&
                g->damageState == 0 && slot < 2) {
                flags.predicted = true;
                flags.triggerDown = liveTrigger[slot];
            }
            image.animation.advance(tickTime, flags, image.forceFire && !flags.predicted);
            image.forceFire = false;
            // State-entry sounds (setImageState) play at the owner. Entering a different state ends the
            // previous state's looping sound, as ShapeBase::setImageState stops it.
            const int stateNow = image.animation.state().stateIndex;
            auto lastState = s_imageStateIndex.find(soundKey);
            const bool stateChanged = lastState == s_imageStateIndex.end() || lastState->second != stateNow;
            s_imageStateIndex[soundKey] = stateNow;
            const std::vector<int> entrySounds = image.animation.takeSounds();
            if (stateChanged || !entrySounds.empty()) {
                auto looping = s_imageStateSounds.find(soundKey);
                if (looping != s_imageStateSounds.end()) {
                    audio.releaseSource(looping->second);
                    s_imageStateSounds.erase(looping);
                }
            }
            for (int profile : entrySounds) {
                if (silent || !audio.isInitialized() || !g->hasPosition || profile <= 0) continue;
                // Where the owner is drawn: the control player's own ghost
                // gets no position updates, only its prediction moves.
                const Point3F imageSoundPos = ghostSoundPosition(*g);
                const auto& soundBlocks = demoParser->getInitialBlock().dataBlocks;
                traceGhostSound("imageState", index, getObservedGhostIndex(), controlGhostIndex, (uint32_t)profile,
                                soundBlocks, imageSoundPos, freeCamActive ? freeCamPos : Engine::instance().renderer().cameraPos);
                const auto profileBlock = soundBlocks.find((uint32_t)profile);
                const bool loops = profileBlock != soundBlocks.end() && profileBlock->second.decoded.audioLooping;
                if (SoundSource* source = playNativeAudioProfile(audio, soundBlocks, (uint32_t)profile,
                                                                 imageSoundPos, false, loops)) {
                    if (loops) s_imageStateSounds[soundKey] = source;
                }
            }
            // A looping state sound follows its ghost.
            if (auto looping = s_imageStateSounds.find(soundKey); looping != s_imageStateSounds.end() && g->hasPosition)
                looping->second->setPosition(ghostSoundPosition(*g));
        }
        if (!g->hasPosition || !ObserverParity::isPlayerClass(g->className)) continue;
        float runSurfaceAngle = 0.0f;
        float halfX = 0.0f, halfY = 0.0f;
        if (g->hasDatablock) {
            auto block = blocks.find((uint32_t)g->datablockId);
            if (block != blocks.end() && block->second.decoded.isPlayerData) {
                runSurfaceAngle = block->second.decoded.playerRunSurfaceAngle;
                halfX = std::max(0.0f, block->second.decoded.playerBoxSize[0] * 0.5f);
                halfY = std::max(0.0f, block->second.decoded.playerBoxSize[1] * 0.5f);
            }
        }
        // Player::updateMove contact: run-surface contact resets the timer.
        const bool ownBody = index == controlGhostIndex && g->prediction.initialized;
        bool contact = false;
        if (ownBody) {
            // Use the actual swept footprint from this tick. Re-sampling the
            // terrain here misses bridges, ramps and forcefields and can
            // leave the recorder in Root even while ground motion is active.
            contact = g->prediction.contactTimer == 0;
        } else if (w) {
            contact = hasPlayerRunContact(*w, g->position, halfX, halfY, runSurfaceAngle);
        }
        g->contactTimer = ownBody ? g->prediction.contactTimer
            : contact ? 0 : std::min(g->contactTimer + 1, 1 << 20);
        PlayerAnimation::MoveAnimation picked;
        if (g->mountObject < 0)
        {
            // The control object's ghost never receives a MoveMask (the server
            // sends it the control shortcut), so its velocity, facing and
            // falling/jetting come from the client's own prediction.
            const Point3F velocity = ownBody ? g->prediction.velocity
                : Point3F{g->torqueVelocity.x, g->torqueVelocity.y, g->torqueVelocity.z};
            picked = PlayerAnimation::pickMoveAnimation(velocity.x, velocity.y,
                ownBody ? g->prediction.yaw : g->bodyYaw, g->contactTimer,
                ownBody ? g->prediction.falling : g->falling, demoPlayerJetting(*g, index, controlGhostIndex));
        }
        // Player::setActionThread ignores an unchanged action, including a
        // direction change for the same Side action.
        if (!g->moveAnimValid || g->moveAction != picked.action) {
            if (ownBody && getenv("TORCH_DEMO_CONTROL_TRACE"))
                Console::instance().printf(LogLevel::Info,
                    "Recorder motion at %.3fs: %s, contact=%d, jet=%d, speed=%.2f",
                    tickTime, PlayerAnimation::TableActionNames[picked.action], g->contactTimer,
                    demoPlayerJetting(*g, index, controlGhostIndex),
                    std::hypot(g->prediction.velocity.x, g->prediction.velocity.y));
            g->moveAction = picked.action;
            g->moveTimeScale = picked.timeScale;
            g->moveStartTime = tickTime;
            g->moveAnimValid = true;
        }
    }
}

void Game::importShapeSequences(DTSShape& shape, const std::string& shapePath,
                                const std::vector<std::string>& sequences) {
    auto& fs = Engine::instance().fs();
    size_t imported = 0;
    for (const std::string& entry : sequences) {
        // "file.dsq alias": whitespace ends the file name; the rest renames
        // the last imported sequence.
        const size_t split = entry.find_first_of(" \t");
        const std::string file = entry.substr(0, split);
        std::string alias;
        if (split != std::string::npos) {
            const size_t start = entry.find_first_not_of(" \t", split);
            if (start != std::string::npos) alias = entry.substr(start);
            while (!alias.empty() && std::isspace((unsigned char)alias.back())) alias.pop_back();
        }
        if (file.empty()) continue;
        const std::string path = "shapes/" + file;
        if (!TorchPath::isSafeLogicalPath(path.c_str())) continue;
        std::vector<uint8_t> data = fs.read(path.c_str());
        if (data.empty()) {
            Console::instance().printf(LogLevel::Warn, "Missing sequence %s for %s",
                entry.c_str(), shapePath.c_str());
            continue;
        }
        if (importDSQ(data.data(), data.size(), shape.nodes, alias, shape.animations) < 0) {
            Console::instance().printf(LogLevel::Error, "Load sequence %s failed for %s",
                entry.c_str(), shapePath.c_str());
            break;
        }
        ++imported;
    }
    std::vector<std::string> names;
    names.reserve(shape.animations.size());
    for (const auto& animation : shape.animations) names.push_back(animation.name);
    shape.actionTable = PlayerAnimation::buildActionTable(names);
    Console::instance().printf(LogLevel::Debug, "Imported %zu/%zu sequences for %s",
        imported, sequences.size(), shapePath.c_str());
}

DTSShape* Game::getOrLoadDemoShape(const std::string& className, const std::string& skinName,
                                   const std::string& datablockInstance) {
    if (className == "Camera" || className == "StationFXPersonal")
        return nullptr;
    // Only shapes render one, and projectiles their projectileShapeName; a
    // MissionMarker (AIObjective, SpawnSphere, WayPoint) joins the client
    // scene only in the mission editor.
    if (EngineClasses::isEngineClass(className) &&
        ((!EngineClasses::isA(className, "ShapeBase") && !EngineClasses::isA(className, "Projectile")) ||
         EngineClasses::isA(className, "MissionMarker")))
        return nullptr;

    // Datablock and skin references determine identity. Do not infer an asset
    // variant from a name fragment; scripts and streamed datablocks own that
    // relationship.
    std::string cacheKey = className + "\n" + datablockInstance + "\n" + skinName;

    // Use cached shape if available
    auto it = demoShapeCache.find(cacheKey);
    if (it != demoShapeCache.end())
        return it->second.loaded ? &it->second : nullptr;

    // Find the shape path for this class
    auto& fs = Engine::instance().fs();
    // First try datablock InstanceName lookup (from .cs scripts + .mis)
    std::string dbShapePath;
    if (!datablockInstance.empty()) {
        auto dbIt = w->datablockShapes.find(datablockInstance);
        if (dbIt != w->datablockShapes.end()) dbShapePath = dbIt->second;
        else dbShapePath = datablockInstance;
    }
    const char* path = dbShapePath.empty() ? nullptr : dbShapePath.c_str();
    if (!path) {
        demoShapeCache[cacheKey] = DTSShape{};
        Console::instance().printf(LogLevel::Error,
            "%s: no native shapeFile datablock for class '%s'", demoLogTag(), className.c_str());
        return nullptr;
    }

    // Load only the native asset named by the mission/datablock.
    std::vector<uint8_t> data = fs.read(path);
    if (data.empty()) {
        demoShapeCache[cacheKey] = DTSShape{};
        Console::instance().printf(LogLevel::Error,
            "%s: native shapeFile '%s' could not be loaded for class '%s'", demoLogTag(),
            path, className.c_str());
        return nullptr;
    }

    DTSShape shape;
    shape.name = className;
    if (!shape.load(data.data(), data.size())) {
        demoShapeCache[cacheKey] = DTSShape{};
        Console::instance().printf(LogLevel::Error,
            "%s: native DTS failed to load for class '%s' (%s)", demoLogTag(),
            className.c_str(), path);
        return nullptr;
    }

    Console::instance().printf(LogLevel::Debug, "%s: loaded shape for '%s' (%zu meshes)", demoLogTag(),
        path, shape.meshes.size());

    // The same streamed constructor defines Player action order in a local
    // recording and on a live connection. Only import local DSQ assets; do
    // not evaluate a script or substitute a shape to satisfy a wire action.
    const auto& dataBlocks = demoParser ? demoParser->getInitialBlock().dataBlocks : nativeDatablocks;
    const std::string pathLower = missionLower(dbShapePath);
    const V12::DecodedDataBlock* constructor = nullptr;
    for (const auto& [id, block] : dataBlocks) {
        const std::string base = missionLower(block.decoded.constructorShape);
        if (base.empty() || (base != pathLower && !pathLower.ends_with("/" + base))) continue;
        constructor = &block.decoded;
        break;
    }
    if (constructor)
        importShapeSequences(shape, dbShapePath, constructor->constructorSequences);
    else if (ObserverParity::isPlayerClass(className))
        importShapeSequences(shape, dbShapePath, {}); // embedded sequences only

    auto inserted = demoShapeCache.emplace(cacheKey, std::move(shape));
    return inserted.first->second.loaded ? &inserted.first->second : nullptr;
}

bool Game::playDemo(const char* path) {
    if (!path || !path[0]) {
        Console::instance().printf(LogLevel::Warn, "Usage: playdemo <path>");
        return false;
    }
    // Do not carry menu/console key edges into the first demo frame.
    resetInputState();
    Console::instance().printf(LogLevel::Info, "Loading demo: %s", path);
    demoPlaying = false;
    demoPaused = false;
    clearMissionAudio();
    Engine::instance().audio().stopAll();
    clearProjectileAudio();
    auto failDemoLoad = [&]() {
        demoPlaying = false;
        demoMissionState = {};
        demoPaused = false;
        demoStepRequest = false;
        demoStepBlocks = 1;
        demoPlaybackRate = 1.0f;
        demoFastForward = false;
        if (demoParser) {
            delete demoParser;
            demoParser = nullptr;
        }
        if (hud) hud->resetState();
        // playDemo returns false and the caller's script handles it
        // (StartSelectedDemo: "Playback Failed" over RecordingsDlg); the GUI
        // is left as it was.
        setState(MenuScreen);
        menu().setActive(false);
    };

    // Clean up previous parser
    if (demoParser) { delete demoParser; demoParser = nullptr; }
    demoParser = new DemoParser;

    bool demoLoaded = demoParser->loadFile(path);
    if (!demoLoaded) {
        const auto mounted = Engine::instance().fs().read(path);
        if (!mounted.empty())
            demoLoaded = demoParser->loadData(mounted.data(), mounted.size());
    }
    if (!demoLoaded) {
        Console::instance().printf(LogLevel::Error, "Failed to load demo file");
        failDemoLoad();
        return false;
    }

    const auto& hdr = demoParser->getHeader();
    const auto& ib = demoParser->getInitialBlock();
    Console::instance().printf(LogLevel::Info, "  Identity: %s", hdr.identString.c_str());
    Console::instance().printf(LogLevel::Info, "  Protocol: 0x%08X", (unsigned)hdr.protocolVersion);
    Console::instance().printf(LogLevel::Info, "  InitBlock: %u bytes", (unsigned)hdr.initialBlockSize);
    Console::instance().printf(LogLevel::Info, "  Mission: %s", ib.missionName.empty() ? "(unknown)" : ib.missionName.c_str());

    // The recording's saved client state (saveDemoSettings' $DemoValue[n])
    // is available to the scripts as soon as the demo is loaded. Retail
    // reports datablock progress as it reads them (0 of total, then each);
    // Torch has read them all by now.
    if (auto* ts = Engine::instance().script().ts()) {
        if (ts->isFunction("demoUpdateDatablockProgress")) {
            const int total = ib.dataBlockCount;
            ts->callFunction("demoUpdateDatablockProgress", {VMValue(0), VMValue(total)});
            if (total > 0) ts->callFunction("demoUpdateDatablockProgress", {VMValue(total), VMValue(total)});
        }
        for (size_t i = 0; i < ib.demoValues.size(); ++i)
            ts->setGlobal("$DemoValue[" + std::to_string(i) + "]", VMValue(ib.demoValues[i]));
    }

    // A recording starts from a mid-match snapshot, so it may contain player
    // score messages without replaying the original ClientJoin events. Seed
    // the stock message.cs roster from that snapshot before playback invokes
    // scoreList.cs callbacks.
    if (auto* ts = Engine::instance().script().ts(); ts && ts->hasFunction("handleClientJoin")) {
        for (const auto& player : demoParser->getPlayerInfo()) {
            if (player.clientId < 0) continue;
            const std::string playerObject = "$PlayerList[" +
                std::to_string(player.clientId) + "]";
            const std::string existing = ts->getGlobal(playerObject).toString();
            const std::vector<VMValue> joinArgs{
                VMValue("MsgClientJoin"), VMValue(""), VMValue(player.name),
                VMValue(player.clientId), VMValue(player.targetId),
                // Skip getPlayerPrefs: playback has no server connection from
                // which to request per-client preferences.
                VMValue(1), VMValue(0), VMValue(0), VMValue(0), VMValue(0)};
            if (!ScriptEngine::instance().findObject(existing.c_str()))
                ts->callFunction("handleClientJoin", joinArgs);
            const std::string playerHandle = ts->getGlobal(playerObject).toString();
            auto& scripts = ScriptEngine::instance();
            if (auto* object = scripts.findObject(playerHandle.c_str())) {
                scripts.setObjectField(object, "name", VMValue(player.name));
                scripts.setObjectField(object, "targetId", VMValue(player.targetId));
                scripts.setObjectField(object, "teamId", VMValue(player.teamId));
                scripts.setObjectField(object, "score", player.score ? VMValue(*player.score) : VMValue(""));
                scripts.setObjectField(object, "ping", VMValue(player.ping));
                scripts.setObjectField(object, "packetLoss", VMValue(player.packetLoss));
                scripts.setObjectField(object, "isBot", VMValue(0));
                if (ts->hasFunction("lobbyUpdatePlayer"))
                    ts->callFunction("lobbyUpdatePlayer", {VMValue(player.clientId)});
            }
        }
    }

    std::string loadMap = extractMapName(ib.missionName);
    if (loadMap.empty()) {
        Console::instance().printf(LogLevel::Error,
            "Demo: initial block did not provide a mission name");
        failDemoLoad();
        return false;
    }
    // The client's world is what the server ghosts: the initial block's
    // SceneObject ghosts.
    std::vector<MisObject> scene = demoSceneObjects();
    if (scene.empty()) {
        Console::instance().printf(LogLevel::Error,
            "Demo: the recording has no TerrainBlock scene ghost for '%s'", loadMap.c_str());
        failDemoLoad();
        return false;
    }
    Console::instance().printf(LogLevel::Info, "Loading mission map from scene ghosts: %s (%zu objects)",
                               loadMap.c_str(), scene.size());
    State prevState = gameState;
    startLocalGame(loadMap.c_str(), &scene);
    if (gameState != Playing) {
        gameState = prevState;
        Console::instance().printf(LogLevel::Error,
            "Demo: the scene of '%s' failed to load", loadMap.c_str());
        failDemoLoad();
        return false;
    }
    demoWorldGhostResets = demoParser->getGhostResets();
    applyDemoSceneEffects();
    Engine::instance().guiRenderer().popDialog("ConsoleDlg");
    if (auto* console = Engine::instance().guiRenderer().findControl("ConsoleDlg"))
        console->visible = false;
    if (auto* overlay = Engine::instance().guiRenderer().findControl("FrameOverlayGui"))
        overlay->visible = false;

    // Reset demo path history
    demoPath.clear();
    demoPathCount = 0;

    // Reset stats
    demoPacketsParsed = 0;
    demoTime = 0;
    demoInterpolationDt = 0;
    demoStepFeedbackTime = 0.0f;
        demoPaused = false;
        demoStepRequest = false;
        demoStepBlocks = 1;
        demoPlaybackRate = 1.0f;
        demoEventLog.clear();
    demoAudioEventsPlayed.clear();
    int totalBlocks = demoParser->getBlockCount();
    // The header length is the displayed duration, but never cut playback
    // short of the last recorded timestamp or Move tick.
    const float lastBlockTime = demoParser->playbackCursorTime(totalBlocks);
    demoTotalTime = std::max(hdr.demoLengthMs / 1000.0f, lastBlockTime);
    if (demoTotalTime <= 0.0f) demoTotalTime = 1.0f;
    demoBlocksTotal = totalBlocks;
    demoBlocksDone = 0;
    demoSnapshots.clear();
    demoViewSnapshots.clear();
    demoSnapshots[0] = demoParser->captureSnapshot();
    demoMissionState = {loadMap, {}};
    demoFastForward = false; // real-time when invoked from console
    // Follow the recorder's view; its $firstPerson picks eye or third person.
    demoFirstPersonCam = true;
    demoRecordedFirstPerson = demoParser->getInitialBlock().firstPerson;
    controlGhostIndex = demoParser->getInitialBlock().controlObjectGhostIndex;
    demoAuthoredCamera = false;
    demoCameraFov = -1.0f;
    demoOrbitCam = false;
    demoHasOrientation = demoParser->getInitialBlock().hasControlRotation;
    demoViewYaw = demoParser->getInitialBlock().controlYaw;
    demoViewPitch = demoParser->getInitialBlock().controlPitch;

    Console::instance().printf(LogLevel::Info,
        "  Total blocks: %d, move ticks: %d (%.1f seconds)",
        totalBlocks, demoParser->getMoveTicksBefore().back(), demoTotalTime);
    // recordings.cs getState ends with GRAVITY: the server's gravity at the recording's start (until a
    // GravityEvent changes it). Without it the recorder falls at the default -20 and drifts off its path.
    {
        const auto& values = demoParser->getInitialBlock().demoValues;
        if (!values.empty()) {
            char* end = nullptr;
            const float recorded = strtof(values.back().c_str(), &end);
            if (end != values.back().c_str() && *end == '\0' && recorded < -1.0f && recorded > -200.0f) {
                Console::instance().printf(LogLevel::Info, "Demo gravity: %.2f", recorded);
                setGravity(recorded);
            }
        }
    }
    demoViewPrevTick = {};
    demoLastViewTick = demoLastPlayerTick = 0.0f;
    demoViewSnapshots[0] = captureDemoView();
    preloadDemoShapes();
    Console::instance().printf(LogLevel::Info, "Demo loaded, starting playback...");
    demoPlaying = true;
    setState(Playing);
    return true;
}

void Game::stopDemoPlayback() {
    const bool wasPlayingRecording = demoParser != nullptr && !demoLive;
    demoLive = false;
    liveConnection = nullptr;
    if (auto* ts = Engine::instance().script().ts()) ts->clearPackages();
    resetInputState();
    demoPlaying = false;
    demoMissionState = {};
    demoPaused = false;
    liveLookDelta = {};
    demoStepRequest = false;
    demoStepBlocks = 1;
    demoFastForward = false;
    demoPlaybackRate = 1.0f;
    demoStepFeedbackTime = 0.0f;
    Engine::instance().audio().setPlaybackRate(1.0f);
    Engine::instance().audio().stopAll();
    clearMissionAudio();
    demoAudioEventsPlayed.clear();
    demoPath.clear();
    if (w) w->clearEffects();
    targetFinderShown = false;
    if (hud) hud->resetState();
    resetGameplayGui(Engine::instance().guiRenderer());
    if (demoParser) {
        delete demoParser;
        demoParser = nullptr;
    }
    setState(MenuScreen);
    menu().setActive(false);
    // Removing the playback connection runs the script's
    // demoPlaybackComplete(), which returns the shell to its recordings.
    if (wasPlayingRecording) {
        auto* ts = Engine::instance().script().ts();
        if (ts && ts->isFunction("demoPlaybackComplete"))
            ts->callFunction("demoPlaybackComplete", {});
        else
            Console::instance().printf(LogLevel::Warn, "Demo: demoPlaybackComplete() is not defined");
    }
}

// The recording's Move block: the engine Move struct as the client
// produced it (px/py/pz, pyaw/ppitch/proll, the unclamped floats, id,
// sendCount, freeLook, triggers).
static std::array<uint8_t, 64> rawMoveBlock(const ClientMoveIn& move) {
    std::array<uint8_t, 64> block{};
    auto put = [&](int offset, uint32_t value) {
        for (int i = 0; i < 4; ++i) block[offset + i] = (uint8_t)(value >> (8 * i));
    };
    auto putF = [&](int offset, float value) { uint32_t u; memcpy(&u, &value, 4); put(offset, u); };
    put(0, (uint32_t)move.x); put(4, (uint32_t)move.y); put(8, (uint32_t)move.z);
    put(12, (uint16_t)move.yaw); put(16, (uint16_t)move.pitch); put(20, (uint16_t)move.roll);
    putF(24, (move.x - 16) / 16.0f); putF(28, (move.y - 16) / 16.0f); putF(32, (move.z - 16) / 16.0f);
    putF(36, LiveMovePolicy::angleRadians(move.yaw));
    putF(40, LiveMovePolicy::angleRadians(move.pitch));
    putF(44, LiveMovePolicy::angleRadians(move.roll));
    put(48, move.id); put(52, (uint32_t)move.sendCount);
    block[56] = move.freeLook ? 1 : 0;
    for (int i = 0; i < 6; ++i) block[57 + i] = move.trigger[i] ? 1 : 0;
    return block;
}

bool Game::canStartNativeRecording() const {
    return (demoLive && liveConnection && demoParser && demoPlaying && liveControlSet) ||
           (!demoPlaying && activeConn && activeConn->isConnected());
}

bool Game::startNativeRecording(const std::string& path) {
    if (!canStartNativeRecording()) return false;
    const double now = Engine::instance().timer().now();
    // The stock beginDemoRecord has just run saveDemoSettings: $DemoValue0..
    // hold the HUD, player list, score, chat and gravity state to record.
    std::vector<std::string> demoValues;
    if (auto* ts = Engine::instance().script().ts()) {
        const int count = std::clamp(ts->getGlobal("$DemoValueIdx").toInt(), 0, 4096);
        for (int i = 0; i < count; ++i)
            demoValues.push_back(ts->getGlobal("$DemoValue[" + std::to_string(i) + "]").toString());
    }
    if (demoLive) {
        uint32_t crc = liveConnection->missionCRC();
        if (!crc) crc = demoParser->currentMissionCrc();
        if (!crc) {
            auto& fs = Engine::instance().fs();
            std::string path, content;
            std::vector<uint8_t> source;
            if (!resolveMissionFile(fs, liveMissionName, path, content) ||
                    !fs.readFile(path.c_str(), source))
                return false;
            crc = EngineCrc::calculate(source.data(), source.size());
        }
        if (std::getenv("TORCH_RECORD_TRACE"))
            fprintf(stderr, "RECORD: F3 live name=%s crc=%u ready=%d waiting=%d player=%d\n",
                liveMissionName.c_str(), crc, demoParser->liveRecorder().ready(),
                demoParser->liveRecorder().needsSeed(), controlGhostIndex);
        return demoParser->liveRecorder().start(path, liveMissionName, crc, now, demoValues);
    }
    return activeConn->startDemoRecording(path, getLiveMissionName(), demoValues);
}

std::string Game::stopNativeRecording() {
    if (demoLive && demoParser)
        return demoParser->liveRecorder().stop(Engine::instance().timer().now());
    return activeConn ? activeConn->stopDemoRecording() : std::string{};
}

bool Game::isNativeRecording() const {
    if (demoLive && demoParser) return demoParser->liveRecorder().recording();
    return activeConn && activeConn->isDemoRecording();
}

void Game::startLiveClient(GameConnection& connection) {
    if (demoParser) delete demoParser;
    demoParser = new DemoParser;
    demoParser->beginLiveStream(connection.getConnectSequence());
    // SimDataBlockEvent::process: clientReceivedDataBlock(index, total)
    // drives the loading screen's datablock progress.
    demoParser->onSimDataBlock = [](uint32_t index, uint32_t total) {
        if (auto* ts = Engine::instance().script().ts())
            if (ts->isFunction("clientReceivedDataBlock"))
                ts->callFunction("clientReceivedDataBlock", {VMValue((int)index), VMValue((int)total)});
    };
    for (bool& tone : lockTones) tone = false;
    demoLive = true;
    demoPlaying = false;
    demoOrbitCam = false;
    demoFirstPersonCam = false;
    freeCamActive = false;
    orbitCenterInit = false;
    demoPaused = false;
    liveConnection = &connection;
    liveMissionName.clear();
    liveMoveClock = 0.0f;
    liveLookDelta = {};
    for (int& triggerCount : livePrevTriggerCount) triggerCount = 0;
    demoMissionState = {};
    demoWorldGhostResets = -1;
    demoBlocksDone = 0;
    demoBlocksTotal = 0;
    demoTime = 0.0f;
    demoTotalTime = 0.0f;
    demoSnapshots.clear();
    demoViewSnapshots.clear();
    demoAudioEventsPlayed.clear();
    connection.onServerPacket = [this](const std::vector<uint8_t>& packet) {
        if (demoParser && demoLive)
            demoParser->appendLiveBlock(T2Demo::BlockTypePacket, packet.data(), packet.size());
    };
    auto send = connection.deliver;
    connection.deliver = [this, send](const std::vector<uint8_t>& packet) {
        // Retail records a SendPacket block (mLastSendSeq++) for data packets
        // only; ping and ack datagrams leave the send sequence alone.
        if (demoParser && demoLive) {
            V12BitStream stream(packet.data(), packet.size());
            V12::DnetHeader header;
            if (V12::readDnetHeader(stream, header) && header.packetType == V12::PacketType::Data)
                demoParser->appendLiveBlock(T2Demo::BlockTypeSendPacket, nullptr, 0);
        }
        if (send) send(packet);
    };
}

void Game::clearLiveMoveInput() {
    resetInputState();
    liveLookDelta = {};
    liveTrigger[0] = liveTrigger[1] = false;
    if (auto* ts = Engine::instance().script().ts()) {
        for (const char* name : {"$mvForwardAction", "$mvBackwardAction", "$mvLeftAction",
                "$mvRightAction", "$mvUpAction", "$mvDownAction", "$mvFreeLook",
                "$mvYaw", "$mvPitch", "$mvRoll", "$mvYawLeftSpeed", "$mvYawRightSpeed",
                "$mvPitchUpSpeed", "$mvPitchDownSpeed", "$mvRollRightSpeed", "$mvRollLeftSpeed"})
            ts->setGlobal(name, VMValue(0));
        for (int i = 0; i < 6; ++i) {
            ts->setGlobal("$mvTriggerCount" + std::to_string(i), VMValue(0));
            livePrevTriggerCount[i] = 0;
        }
    }
}

void Game::beginLiveMissionRotation() {
    // Re-enter the same handshake as the initial join. Keep the connection,
    // demo stream cursor, event sequence and connection-owned datablocks.
    demoPlaying = false;
    liveControlSet = false;
    clearLiveMoveInput();
    resetDemoPresentation();
    demoParser->resetMissionState();
    demoMissionState = {};
    liveMissionName.clear();
    controlGhostIndex = -1;
    demoPiloting = false;
    demoSnapshots.clear();
    demoViewSnapshots.clear();
    if (w) w->cleanupMission();
    auto& engine = Engine::instance();
    engine.guiRenderer().clearDialogs();
    engine.platform().setRelativeMouse(false);
    engine.platform().showMouse(true);
    setState(MenuScreen);
    Console::instance().printf(LogLevel::Info, "Live client: starting mission rotation");
}

// GameConnection::getNextMove: merge Torch's input state with the stock
// MoveManager variables and clamp to the packet's 0..32 axes.
ClientMoveIn Game::nextLiveMove() {
    // Keep the connection ticking during load/debrief, but never repeat a
    // held weapon trigger from the old mission into the new Player.
    if (!demoPlaying || demoMatchEnded || !liveControlSet) return ClientMoveIn{};
    LiveMovePolicy::Input input{
        .forward = currentInput.forward,
        .backward = currentInput.backward,
        .left = currentInput.left,
        .right = currentInput.right,
        .jump = currentInput.jump,
        .jet = currentInput.jet,
        .fire = currentInput.fire,
        .altFire = currentInput.altFire,
        .freeLook = currentInput.freeCam,
        .yaw = liveLookDelta.y,
        .pitch = liveLookDelta.x,
    };
    auto* ts = Engine::instance().script().ts();
    if (!ts) return LiveMovePolicy::makeMove(input);
    auto value = [&](const char* name) { return ts->getGlobal(name).toFloat(); };
    input.forward = input.forward || ts->getGlobal("$mvForwardAction").toBool();
    input.backward = input.backward || ts->getGlobal("$mvBackwardAction").toBool();
    input.left = input.left || ts->getGlobal("$mvLeftAction").toBool();
    input.right = input.right || ts->getGlobal("$mvRightAction").toBool();
    input.up = ts->getGlobal("$mvUpAction").toBool();
    input.down = ts->getGlobal("$mvDownAction").toBool();
    input.jump = input.jump || input.up;
    input.jet = input.jet || input.down;
    input.jump = input.jump || (ts->getGlobal("$mvTriggerCount2").toInt() & 1) != 0;
    input.jet = input.jet || (ts->getGlobal("$mvTriggerCount3").toInt() & 1) != 0;
    input.fire = input.fire || (ts->getGlobal("$mvTriggerCount0").toInt() & 1) != 0;
    input.altFire = input.altFire || (ts->getGlobal("$mvTriggerCount1").toInt() & 1) != 0;
    input.freeLook = input.freeLook || ts->getGlobal("$mvFreeLook").toBool();
    const float scriptYaw = value("$mvYaw") + value("$mvYawLeftSpeed") - value("$mvYawRightSpeed");
    const float scriptPitch = value("$mvPitch") + value("$mvPitchUpSpeed") - value("$mvPitchDownSpeed");
    const float scriptRoll = value("$mvRoll") + value("$mvRollRightSpeed") - value("$mvRollLeftSpeed");
    if (scriptYaw != 0.0f) input.yaw = scriptYaw;
    if (scriptPitch != 0.0f) input.pitch = scriptPitch;
    input.roll = scriptRoll;
    ClientMoveIn move = LiveMovePolicy::makeMove(input);
    for (int i = 0; i < 6; ++i) {
        const int count = ts->getGlobal("$mvTriggerCount" + std::to_string(i)).toInt();
        move.trigger[i] = move.trigger[i] || (count & 1) ||
            (!(livePrevTriggerCount[i] & 1) && livePrevTriggerCount[i] != count);
        livePrevTriggerCount[i] = count;
    }
    ts->setGlobal("$mvYaw", VMValue(0.0f));
    ts->setGlobal("$mvPitch", VMValue(0.0f));
    ts->setGlobal("$mvRoll", VMValue(0.0f));
    liveLookDelta = {};
    return move;
}

// The client's process list: one move per 32 ms tick (getNextMove), which
// the recording keeps as a Move block.
void Game::generateLiveMoves() {
    if (!demoLive || !liveConnection || !demoParser) return;
    while (liveMoveClock >= 0.032f) {
        liveMoveClock -= 0.032f;
        ClientMoveIn move = nextLiveMove();
        if (liveConnection->pushMove(move)) {
            move = liveConnection->moves.back();
            const auto block = rawMoveBlock(move);
            demoParser->appendLiveBlock(T2Demo::BlockTypeMove, block.data(), block.size());
            // GameConnection's client move list, numbered as the server acknowledges it, so a
            // control-object update can replay the moves the server has not processed yet.
            auto& queue = demoParser->moveQueue();
            if (queue.nextMoveId != move.id) queue.reset(move.id, {});
            const DemoMove raw = demoParser->readRawMove(block.data(), block.size());
            if (demoAuthoredCamera && liveObserverPose.ready())
                liveObserverPose.record({move.id,raw.x,raw.y,raw.z,raw.yaw,raw.pitch,
                                         raw.trigger[0] || raw.trigger[1]});
            PlayerPrediction::Move predicted;
            predicted.x = raw.x; predicted.y = raw.y; predicted.z = raw.z;
            predicted.yaw = raw.yaw; predicted.pitch = raw.pitch; predicted.roll = raw.roll;
            predicted.freeLook = raw.freeLook;
            for (int i = 0; i < 6; ++i) predicted.trigger[i] = raw.trigger[i];
            queue.admit(predicted);
            liveTrigger[0] = raw.trigger[0];
            liveTrigger[1] = raw.trigger[1];
        }
    }
}

void Game::tickLiveClient(float dt) {
    if (!demoLive || !liveConnection || !demoParser) return;
    if (auto* ts = Engine::instance().script().ts()) {
        demoRecordedFirstPerson = ts->getGlobal("$firstPerson").toBool();
        liveConnection->firstPerson = demoRecordedFirstPerson;
    }
    demoParser->setLiveRecordingView(demoRecordedFirstPerson, demoCameraFov);
    liveMoveClock += std::max(0.0f, dt);
    // Moves are normally built in Game::update, after this frame's input. Shell screens do not
    // run it; keep the connection fed once a whole tick is overdue.
    if (liveMoveClock >= 0.064f) generateLiveMoves();
    if (!demoPlaying) pumpLiveClient();
    // GameProcess::advanceTime: the HUD targets follow their objects.
    HUDTargetList::update((uint32_t)(SimState::simTime() * 1000.0), [this](int targetId, float out[3]) {
        return isClientTargetVisible(targetId) && targetBoxCenter(targetId, out);
    });
}

// NetConnection::handleGhostMessage and GhostAlwaysObjectEvent::process on
// the client.
bool Game::targetBoxCenter(int targetId, float out[3]) const {
    if (!demoParser || targetId < 0) return false;
    const GhostTracker& tracker = demoParser->getGhostTracker();
    for (int index : tracker.getAllIndices()) {
        const GhostEntry* ghost = tracker.getGhost(index);
        if (!ghost || ghost->targetId != targetId) continue;
        return ghostBoxCenter(index, out);
    }
    return false;
}

bool Game::ghostBoxCenter(int ghostIndex, float out[3]) const {
    if (!demoParser) return false;
    const GhostEntry* ghost = demoParser->getGhostTracker().getGhost(ghostIndex);
    if (!ghost) return false;
    auto drawn = demoBoxCenters.find(ghostIndex);
    if (drawn != demoBoxCenters.end() && drawn->second.lifetime == ghost->lifetime) {
        const Point3F p = Math::czUpToYUp().inverse().transform(drawn->second.center);
        out[0] = p.x, out[1] = p.y, out[2] = p.z;
    } else {
        out[0] = ghost->position.x, out[1] = ghost->position.y, out[2] = ghost->position.z;
    }
    return true;
}

void Game::forwardLiveEvents(const PacketData& pd) {
    if (!liveConnection) return;
    for (const auto& ev : pd.events) {
        // The client targets (targetManager.cc): tasks, removals, resets.
        if (ev.hasTargetTo) {
            float pos[3] = {ev.targetToPosition.x, ev.targetToPosition.y, ev.targetToPosition.z};
            // TargetToEvent::unpack: without a position, the target object's
            // world box centre.
            if (!ev.targetToHasPosition && !targetBoxCenter(ev.targetToId, pos)) pos[0] = pos[1] = pos[2] = 0;
            ClientTargets::targetTo(ev.targetToId, pos, ev.targetToAssign);
        }
        if (ev.removeClientTargetType >= 0) ClientTargets::removeTargetsOfType((uint32_t)ev.removeClientTargetType);
        if (ev.resetClientTargets >= 0) ClientTargets::reset(ev.resetClientTargets == 1);
        if (ev.hasTargetFree) HUDTargetList::targetRemoved((uint32_t)ev.targetId);
        if (ev.ghostMessage >= 0)
            liveConnection->clientGhostMessage(ev.ghostMessage, ev.ghostSequence, (uint32_t)ev.ghostCount);
        if (ev.classId == T2Demo::NetEventClassFirst + 3)
            if (auto* ts = Engine::instance().script().ts())
                ts->callFunction("ghostAlwaysObjectReceived", {});
        if (ev.hasCrcChallenge) answerCrcChallenge(ev.crcSeed, ev.crcSequence, ev.crcTextures);
    }
}

// CRCChallengeEvent::process: the totals over the shapes and textures the datablocks name, sent back as a
// CRCChallengeResponseEvent. A retail server waits for it before it goes on to the mission.
void Game::answerCrcChallenge(uint32_t seed, uint32_t sequence, bool textures) {
    if (!liveConnection || !demoParser) return;
    auto& fs = Engine::instance().fs();
    std::vector<CrcChallenge::Datablock> blocks;
    for (const auto& [id, block] : demoParser->getInitialBlock().dataBlocks)
        blocks.push_back({block.className, block.decoded.shapeFile});
    // The materials of a shape come from its DTS; the animated (IFL) ones keep no texture name.
    std::map<std::string, std::vector<std::string>> materialCache;
    CrcChallenge::Files files;
    files.read = [&fs](const std::string& path, std::vector<uint8_t>& data) { return fs.readFile(path.c_str(), data); };
    files.materials = [&materialCache](const std::string& path, const std::vector<uint8_t>& data) {
        auto found = materialCache.find(path);
        if (found != materialCache.end()) return found->second;
        DTSLoadResult shape = loadDTS(data.data(), data.size(), path.c_str());
        std::vector<std::string> names = shape.materialNames;
        for (const auto& ifl : shape.iflMaterials)
            if (ifl.materialSlot >= 0 && ifl.materialSlot < (int)names.size()) names[(size_t)ifl.materialSlot].clear();
        return materialCache.emplace(path, std::move(names)).first->second;
    };
    const auto started = std::chrono::steady_clock::now();
    const CrcChallenge::Totals totals = CrcChallenge::compute(blocks, seed, textures, files);
    liveConnection->sendCrcChallengeResponse(totals.crc(), totals.sizes, sequence);
    Console::instance().printf(LogLevel::Info, "CRC challenge answered (%s) in %lld ms",
                               textures ? "shapes and textures" : "shapes",
                               (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - started).count());
}

void Game::dispatchLiveLoadingPacket(const PacketData& pd) {
    for (const auto& ev : pd.events) {
        if (ev.classId != T2Demo::NetEventClassFirst + 9 || ev.arguments.empty()) continue;
        // clientCmdMissionStartPhase1(%seq, %missionName, %musicTrack).
        if (ev.arguments[0] == "MissionStartPhase1" && ev.arguments.size() > 2)
            liveMissionName = extractMapName(ev.arguments[2]);
        dispatchClientCommand(ev.rawArguments, ev.taggedArguments);
    }
    forwardLiveEvents(pd);
}

// Before the world: read the stream as it arrives, running its commands.
void Game::pumpLiveClient() {
    while (demoLive && !demoPlaying && demoParser) {
        std::unique_ptr<DemoBlock> block(demoParser->nextBlock());
        if (!block) break;
        ++demoBlocksDone;
        if (block->type == T2Demo::BlockTypeSendPacket) {
            demoParser->onSendPacketTrigger();
            continue;
        }
        if (block->type != T2Demo::BlockTypePacket) continue;
        PacketData pd = demoParser->parsePacket(block->data.data(), block->data.size(), demoBlocksDone - 1);
        // GhostConnection::readPacket: a ghost the client cannot read is
        // "Invalid packet." and the connection drops (handled by the net
        // interface), instead of a frozen world on a desynced stream.
        if (demoLive && liveConnection && liveConnection->packetError.empty() &&
            !demoParser->getParseFault().empty())
            liveConnection->packetError = "Invalid packet.";
        bool ghostAlwaysDone = false;
        if (getenv("TORCH_NET_TRACE")) {
            // How far the datablock transfer has got: the count read and the server's index/total.
            static size_t lastReported = 0;
            const auto& headers = demoParser->getInitialBlock().dataBlockHeaders;
            if (!headers.empty() && headers.size() >= lastReported + 25) {
                lastReported = headers.size();
                Console::instance().printf(LogLevel::Info, "NET datablocks: %zu read, last index %u of %u", headers.size(),
                                           headers.back().index, headers.back().total);
            }
        }
        dispatchLiveLoadingPacket(pd);
        ghostAlwaysDone = std::any_of(pd.events.begin(), pd.events.end(), [](const auto& ev) {
            return ev.ghostMessage == GameConnection::GhostAlwaysDone;
        });
        if (w && demoParser) {
            const auto& tracker=demoParser->getGhostTracker();
            for (int index:tracker.getAllIndices()) {
                const GhostEntry* ghost=tracker.getGhost(index);
                if (!ghost||!ghostClassIs(ghost->className,"Precipitation")) continue;
                auto prop=[&](const char* name) -> std::string {
                    for (const auto& [key,value]:ghost->sceneProps) if (key==name) return value;
                    return {};
                };
                const int serial=std::atoi(prop("stormSerial").c_str());
                const int percentageRevision=std::atoi(prop("percentageRevision").c_str());
                const bool visible=prop("stormShow").empty()||std::atoi(prop("stormShow").c_str())!=0;
                if (serial==w->precipitation.stormSerial&&
                    percentageRevision==w->precipitation.percentageRevision&&
                    visible==w->precipitation.visible) continue;
                const auto& blocks=demoParser->getInitialBlock().dataBlocks;
                const auto block=ghost->hasDatablock?blocks.find(ghost->datablockId):blocks.end();
                const V12::DecodedDataBlock* data=block==blocks.end()?nullptr:&block->second.decoded;
                w->setScenePrecipitation(prop,[&](const char* field) -> std::string {
                    if (!data||!data->hasPrecipitation) return {};
                    const std::string name=field;
                    if (name=="sizex") return std::to_string(data->precipitationSizeX);
                    if (name=="sizey") return std::to_string(data->precipitationSizeY);
                    if (name=="type") return std::to_string(data->precipitationType);
                    if (name=="materiallist") return data->precipitationMaterialList;
                    return {};
                });
            }
        }
        if (ghostAlwaysDone && startLiveWorld()) break;
    }
}

bool Game::startLiveWorld() {
    std::vector<MisObject> scene = demoSceneObjects();
    if (scene.empty() || liveMissionName.empty()) {
        Console::instance().printf(LogLevel::Error,
            "Live client: the ghosted scene has no TerrainBlock (mission '%s')", liveMissionName.c_str());
        return false;
    }
    const bool firstWorld = demoWorldGhostResets < 0;
    Console::instance().printf(LogLevel::Info, "Live client: loading %s from %zu scene ghosts",
                               liveMissionName.c_str(), scene.size());
    startLocalGame(liveMissionName.c_str(), &scene);
    if (gameState != Playing) return false;
    clearLiveMoveInput();
    demoWorldGhostResets = demoParser->getGhostResets();
    applyDemoSceneEffects();
    preloadDemoShapes();
    demoMissionState = {liveMissionName, {}};
    demoPlaybackRate = 1.0f;
    demoFastForward = false;
    demoFirstPersonCam = true;
    demoRecordedFirstPerson = true;
    controlGhostIndex = -1;
    demoTime = demoParser->playbackCursorTime(demoBlocksDone);
    demoBlocksTotal = demoParser->getBlockCount();
    demoTotalTime = demoTime;
    demoPlaying = true;
    liveControlSet = false;
    sensorHudPinged = sensorHudJammed = -1;
    setState(Playing);
    if (liveConnection && firstWorld) {
        liveConnection->sendRemoteCommand({NetStrings::literal("ClientJoinGame")});
    }
    return true;
}

void Game::toggleDemoPause() {
    if (demoPaused) resumeDemo();
    else pauseDemo();
}

void Game::pauseDemo() {
    // A live connection cannot be paused from the client.
    if (!demoPlaying || demoPaused || demoLive) return;
    demoPaused = true;
    Engine::instance().audio().pauseAll();
}

void Game::resumeDemo() {
    if (!demoPlaying || !demoPaused) return;
    demoPaused = false;
    Engine::instance().audio().setPlaybackRate(
        (demoFastForward || currentInput.jet) ? std::max(demoPlaybackRate, 4.0f) : demoPlaybackRate);
    Engine::instance().audio().resumeAll();
}

void Game::setDemoPlaybackSpeed(float speed) {
    if (!std::isfinite(speed)) return;
    demoPlaybackRate = std::clamp(speed, 0.1f, 8.0f);
    if (demoPlaying && !demoPaused)
        Engine::instance().audio().setPlaybackRate(
            (demoFastForward || currentInput.jet) ? std::max(demoPlaybackRate, 4.0f) : demoPlaybackRate);
}

void Game::resetDemoEvents() {
    demoEventLog.clear();
    if (demoParser) demoParser->clearEventLog();
}

void Game::resetDemoHud() {
    if (demoParser) demoParser->resetHudState();
    if (hud) hud->resetState();
    resetGameplayGui(Engine::instance().guiRenderer());
}

void Game::resetDemoCamera() {
    liveObserverPose.reset();
    demoAuthoredCamera = false;
    demoHasPos = false;
    demoHasOrientation = demoParser && demoParser->getInitialBlock().hasControlRotation;
    if (demoHasOrientation) {
        demoViewYaw = demoParser->getInitialBlock().controlYaw;
        demoViewPitch = demoParser->getInitialBlock().controlPitch;
    }
    demoOrbitCam = false;
    demoFirstPersonCam = demoParser != nullptr;
    demoRecordedFirstPerson = demoParser ? demoParser->getInitialBlock().firstPerson : true;
    spectateGhostIndex = -1;
    controlGhostIndex = demoParser ? demoParser->getInitialBlock().controlObjectGhostIndex : -1;
    demoCameraFov = -1.0f;
    demoPath.clear();
    demoPathCount = 0;
    orbitCenterInit = false;
    demoViewPrevTick = {};
    demoLastViewTick = demoLastPlayerTick = 0.0f;
}

Game::DemoViewSnapshot Game::captureDemoView() const {
    DemoViewSnapshot view;
    view.controlGhostIndex = controlGhostIndex;
    view.viewYaw = demoViewYaw;
    view.viewPitch = demoViewPitch;
    view.hasOrientation = demoHasOrientation;
    view.hasPos = demoHasPos;
    view.authoredCamera = demoAuthoredCamera;
    view.cameraPos = demoCameraPos;
    view.cameraTarget = demoCameraTarget;
    view.cameraFov = demoCameraFov;
    view.cameraMode = demoCameraMode;
    view.orbitGhost = demoOrbitGhost;
    view.orbitMinDist = demoOrbitMinDist;
    view.orbitMaxDist = demoOrbitMaxDist;
    view.orbitPoint = demoOrbitPoint;
    view.recordedFirstPerson = demoRecordedFirstPerson;
    view.headZ = demoHeadZ;
    view.piloting = demoPiloting;
    view.previousTick = demoViewPrevTick;
    view.lastViewTick = demoLastViewTick;
    view.lastPlayerTick = demoLastPlayerTick;
    view.gravity = getGravity();
    return view;
}

void Game::restoreDemoView(const DemoViewSnapshot& view) {
    controlGhostIndex = view.controlGhostIndex;
    demoViewYaw = view.viewYaw;
    demoViewPitch = view.viewPitch;
    demoHasOrientation = view.hasOrientation;
    demoHasPos = view.hasPos;
    demoAuthoredCamera = view.authoredCamera;
    demoCameraPos = demoPrevCameraPos = view.cameraPos;
    demoCameraTarget = demoPrevCameraTarget = view.cameraTarget;
    demoCameraFov = view.cameraFov;
    demoCameraMode = view.cameraMode;
    demoOrbitGhost = view.orbitGhost;
    demoOrbitMinDist = view.orbitMinDist;
    demoOrbitMaxDist = view.orbitMaxDist;
    demoOrbitPoint = view.orbitPoint;
    demoRecordedFirstPerson = view.recordedFirstPerson;
    demoHeadZ = view.headZ;
    demoPiloting = view.piloting;
    demoViewPrevTick = view.previousTick;
    demoLastViewTick = view.lastViewTick;
    demoLastPlayerTick = view.lastPlayerTick;
    setGravity(view.gravity);
}

// A PhysicalZone ghost's faces in Torque world space, outward: each plane's
// polyhedron corners, ordered around the face and fanned.
static void physicalZoneFaces(const GhostEntry::PhysicalZoneState& zone,
                              std::vector<PlayerPrediction::Triangle>& out) {
    auto toWorld = [&](const Vec3& p) {
        const float s[3] = {p.x * zone.scale.x, p.y * zone.scale.y, p.z * zone.scale.z};
        const float* m = zone.transform;
        return Point3F{m[0] * s[0] + m[1] * s[1] + m[2] * s[2] + m[3],
                       m[4] * s[0] + m[5] * s[1] + m[6] * s[2] + m[7],
                       m[8] * s[0] + m[9] * s[1] + m[10] * s[2] + m[11]};
    };
    if (zone.points.size() < 4) return;
    Point3F centre{0, 0, 0};
    for (const Vec3& p : zone.points) centre = PlayerPrediction::add(centre, toWorld(p));
    centre = PlayerPrediction::mul(centre, 1.0f / (float)zone.points.size());
    for (const auto& plane : zone.planes) {
        std::vector<Point3F> face;
        for (const Vec3& p : zone.points)
            if (std::fabs(plane[0] * p.x + plane[1] * p.y + plane[2] * p.z + plane[3]) < 1e-3f)
                face.push_back(toWorld(p));
        if (face.size() < 3) continue;
        Point3F mid{0, 0, 0};
        for (const Point3F& p : face) mid = PlayerPrediction::add(mid, p);
        mid = PlayerPrediction::mul(mid, 1.0f / (float)face.size());
        Point3F n = PlayerPrediction::cross(PlayerPrediction::sub(face[1], face[0]), PlayerPrediction::sub(face[2], face[0]));
        if (PlayerPrediction::dot(n, PlayerPrediction::sub(mid, centre)) < 0) n = PlayerPrediction::mul(n, -1.0f);
        const float len = PlayerPrediction::length(n);
        if (len < 1e-12f) continue;
        n = PlayerPrediction::mul(n, 1.0f / len);
        const Point3F u = PlayerPrediction::normalize(PlayerPrediction::sub(face[0], mid));
        const Point3F v = PlayerPrediction::cross(n, u);
        std::sort(face.begin(), face.end(), [&](const Point3F& a, const Point3F& b) {
            const Point3F da = PlayerPrediction::sub(a, mid), db = PlayerPrediction::sub(b, mid);
            return std::atan2(PlayerPrediction::dot(da, v), PlayerPrediction::dot(da, u)) <
                   std::atan2(PlayerPrediction::dot(db, v), PlayerPrediction::dot(db, u));
        });
        for (size_t i = 1; i + 1 < face.size(); ++i) out.push_back({face[0], face[i], face[i + 1], n});
    }
}

void Game::setGravity(float value) { SimState::server().gravity = value; }
float Game::getGravity() const { return SimState::server().gravity; }

// Tribes2.exe's interpolation console variables ($Player::minWarpTicks 0.5, maxWarpTicks 3, maxPredictionTicks 30,
// maxLatencyTicks 0; $Item:: the same warp and latency trio; $pref::Net::lagThreshold 0). Defaults are
// registered once; the player prediction reads the current values.
void Game::syncInterpolationVariables() {
    auto& con = Console::instance();
    static const bool registered = [&] {
        for (const char* scope : {"Player", "Item"}) {
            con.setVariable((std::string("$") + scope + "::minWarpTicks").c_str(), "0.5");
            con.setVariable((std::string("$") + scope + "::maxWarpTicks").c_str(), "3");
            con.setVariable((std::string("$") + scope + "::maxLatencyTicks").c_str(), "0");
        }
        con.setVariable("$Player::maxPredictionTicks", "30");
        con.setVariable("$pref::Net::lagThreshold", "0");
        return true;
    }();
    (void)registered;
    PlayerPrediction::MinWarpTicks = (float)atof(con.getStringVariable("$Player::minWarpTicks", "0.5"));
    PlayerPrediction::MaxWarpTicks = std::clamp(atoi(con.getStringVariable("$Player::maxWarpTicks", "3")), 1, 30);
    PlayerPrediction::MaxPredictionTicks = std::clamp(atoi(con.getStringVariable("$Player::maxPredictionTicks", "30")), 1, 30);
}

// Loads what the first frames of a match would otherwise load mid-draw: every mounted-image shape, and each
// player armor in each skin the targets use. A hitch at first sight of a new player became a pause at load.
void Game::preloadDemoShapes() {
    if (!demoParser) return;
    const double start = Timer::now();
    const auto& block = demoParser->getInitialBlock();
    size_t weapons = 0, players = 0;
    for (const auto& [dbId, path] : block.datablockWeaponShapes)
        if (demoWeaponShape(normalizeShapePath(path).c_str())) ++weapons;
    std::set<std::string> skins;
    for (const auto& [id, target] : demoParser->getTargets())
        if (!target.skin.empty()) skins.insert(target.skin);
    for (const auto& [id, data] : block.dataBlocks) {
        if (!data.decoded.isPlayerData || data.decoded.shapeFile.empty()) continue;
        const std::string shapeRef = normalizeShapePath(data.decoded.shapeFile);
        for (const std::string& skin : skins)
            if (getOrLoadDemoShape("Player", skin, shapeRef)) ++players;
    }
    // Every other shape a ghost can show (turrets, vehicles, items, statics,
    // beacons): ghost class is the datablock class without its "Data" suffix.
    size_t others = 0;
    for (const auto& [id, data] : block.dataBlocks) {
        if (data.decoded.isPlayerData || data.decoded.shapeFile.empty()) continue;
        std::string ghostClass = data.className;
        if (ghostClass.size() > 4 && ghostClass.compare(ghostClass.size() - 4, 4, "Data") == 0)
            ghostClass.resize(ghostClass.size() - 4);
        if (ghostClass.empty() || ghostClass.find("Image") != std::string::npos) continue;
        if (getOrLoadDemoShape(ghostClass, "", normalizeShapePath(data.decoded.shapeFile))) ++others;
    }
    Console::instance().printf(LogLevel::Info, "Preloaded %zu weapon, %zu player and %zu other shapes in %.0f ms", weapons,
                               players, others, (Timer::now() - start) * 1000.0);
}

int Game::latencyTicks(const char* maxTicksVariable) const {
    const float limit = (float)atof(Console::instance().getStringVariable(maxTicksVariable, "0"));
    if (limit < 1.0f) return 0;
    const float roundTrip = demoLive && liveConnection ? liveConnection->roundTripTime
                          : demoParser ? demoParser->getRoundTripTime() : 0.0f;
    const int ticks = (int)std::lround(roundTrip * 0.015625f);
    return std::clamp(std::min(ticks, (int)limit), 0, PlayerPrediction::MaxPredictionTicks);
}

void Game::tickDemoPlayers(const DemoBlock& moveBlock) {
    if (!demoParser || !w || demoMatchEnded) return;
    struct SlowTickLog {
        double start = Timer::now();
        ~SlowTickLog() {
            const double ms = (Timer::now() - start) * 1000.0;
            if (ms > 25.0 && getenv("TORCH_NET_TRACE"))
                Console::instance().printf(LogLevel::Info, "NET slow player tick: %.1f ms", ms);
        }
    } slowTickLog;
    syncInterpolationVariables();
    PlayerPrediction::Move recorderMove;
    bool haveRecorderMove = false;
    // A recording's move queue follows collectMove's admission limit; a live
    // connection's moves are the local client's own (GameConnection queues
    // and acknowledges them).
    if (moveBlock.size >= 64) {
        const DemoMove move = demoParser->readRawMove(moveBlock.data.data(), moveBlock.data.size());
        recorderMove.x = move.x; recorderMove.y = move.y; recorderMove.z = move.z;
        recorderMove.yaw = move.yaw; recorderMove.pitch = move.pitch; recorderMove.roll = move.roll;
        recorderMove.freeLook = move.freeLook;
        for (int i = 0; i < 6; ++i) recorderMove.trigger[i] = move.trigger[i];
        haveRecorderMove = demoLive || demoParser->moveQueue().admit(recorderMove);
    }
    const auto& blocks = demoParser->getInitialBlock().dataBlocks;
    auto& tracker = demoParser->getGhostTracker();
    // Static shapes are in the player's collision mask (StaticShapeObjectType
    // | StaticTSObjectType). Their hulls are rebuilt only when a ghost's shape,
    // placement or collision meshes' pose changes.
    std::vector<const StaticShapeHull*> hulls;
    for (auto it = staticShapeHulls.begin(); it != staticShapeHulls.end();)
        it = tracker.getGhost(it->first) ? std::next(it) : staticShapeHulls.erase(it);
    for (int index : tracker.getAllIndices()) {
        const GhostEntry* g = tracker.getGhost(index);
        if (!g || !g->shape || !g->hasRenderModel) continue;
        if (!ghostClassIs(g->className, "StaticShape") && !ghostClassIs(g->className, "ScopeAlwaysShape") &&
            !ghostClassIs(g->className, "TSStatic") && !isTurretGhostClass(g->className)) continue;
        // The ghost's live threads at this time, as rendered.
        std::vector<std::pair<int, float>> threads;
        for (int ti = 0; ti < 4; ++ti) {
            const auto& thread = g->threads[ti];
            if (!thread.valid || thread.sequence < 0 || thread.sequence >= (int)g->shape->animations.size() ||
                thread.state == ShapeThreads::Destroy) continue;
            const auto& clip = g->shape->animations[thread.sequence];
            if (clip.blend) continue;
            const float time = ShapeThreads::timeAt(const_cast<GhostEntry*>(g)->threadClocks[ti],
                {thread.sequence, thread.state, thread.forward, thread.atEnd},
                demoMatchEnded ? demoMatchEndedAt : demoTime, clip.duration, clip.looping);
            threads.push_back({thread.sequence, clip.duration > 0.0f ? time / clip.duration : 0.0f});
        }
        StaticShapeHull& hull = staticShapeHulls[index];
        const bool placed = hull.shape == g->shape && std::memcmp(hull.model.m, g->renderModel.m, sizeof(hull.model.m)) == 0;
        if (placed && hull.threads == threads) {
            if (!hull.tris.empty()) hulls.push_back(&hull);
            continue;
        }
        hull.threads = threads;
        const std::vector<MatrixF> pose = dtsThreadsPose(*g->shape, threads);
        std::vector<MatrixF> collisionNodes;
        for (const auto& detail : g->shape->utilityDetails) {
            if (strncasecmp(detail.name.c_str(), "Collision-", 10) != 0) continue;
            for (int32_t mi : detail.meshIndices) {
                const int node = mi >= 0 && mi < (int)g->shape->meshes.size() ? g->shape->meshes[mi].nodeIndex : -1;
                collisionNodes.push_back(node >= 0 && node < (int)pose.size() ? pose[node] : MatrixF{});
            }
        }
        const bool moved = collisionNodes.size() != hull.collisionNodes.size() ||
            !std::equal(collisionNodes.begin(), collisionNodes.end(), hull.collisionNodes.begin(),
                        [](const MatrixF& a, const MatrixF& b) { return std::memcmp(a.m, b.m, sizeof(a.m)) == 0; });
        if (!placed || moved) {
            const double hullStart = Timer::now();
            struct SlowHullLog {
                double start; const GhostEntry* g; size_t* tris;
                ~SlowHullLog() {
                    const double ms = (Timer::now() - start) * 1000.0;
                    if (ms > 15.0 && getenv("TORCH_NET_TRACE"))
                        Console::instance().printf(LogLevel::Info, "NET slow hull build: %s '%s' %.1f ms, %zu tris",
                                                   g->className.c_str(), g->shapeName.c_str(), ms, *tris);
                }
            } slowHullLog{hullStart, g, nullptr};
            size_t hullTriCount = 0;
            slowHullLog.tris = &hullTriCount;
            hull.shape = g->shape;
            hull.model = g->renderModel;
            hull.collisionNodes = std::move(collisionNodes);
            hull.tris.clear();
            appendShapeCollisionTriangles(*g->shape, g->renderModel, pose, hull.tris);
            hull.lo = {1e30f, 1e30f, 1e30f};
            hull.hi = {-1e30f, -1e30f, -1e30f};
            for (const auto& t : hull.tris)
                for (const Point3F& p : {t.a, t.b, t.c}) {
                    hull.lo = {std::min(hull.lo.x, p.x), std::min(hull.lo.y, p.y), std::min(hull.lo.z, p.z)};
                    hull.hi = {std::max(hull.hi.x, p.x), std::max(hull.hi.y, p.y), std::max(hull.hi.z, p.z)};
                }
            hullTriCount = hull.tris.size();
        }
        if (!hull.tris.empty()) hulls.push_back(&hull);
    }
    // ForceFieldBare::isPermiableTo: a closed field lets a player through
    // when its datablock is permeable to the player's team (sensor group).
    const auto& targets = demoParser->getTargets();
    auto sensorGroupOf = [&](const GhostEntry& ghost) {
        auto target = targets.find(ghost.targetId);
        return target != targets.end() ? target->second.sensorGroup : -1;
    };
    const GhostEntry* mover = nullptr;
    const std::function<bool(const World::WorldObject&)> fieldPasses = [&](const World::WorldObject& field) {
        const GhostEntry* f = field.ghostIndex >= 0 ? tracker.getGhost(field.ghostIndex) : nullptr;
        if (!mover || !f || !f->hasDatablock) return false;
        auto data = blocks.find((uint32_t)f->datablockId);
        if (data == blocks.end()) return false;
        const bool sameTeam = sensorGroupOf(*f) == sensorGroupOf(*mover);
        return (data->second.decoded.forceFieldOtherPermiable && !sameTeam) ||
               (data->second.decoded.forceFieldTeamPermiable && sameTeam);
    };
    const PlayerPrediction::GatherTriangles gather = [&](const Point3F& lo, const Point3F& hi,
                                                         std::vector<PlayerPrediction::Triangle>& out) {
        w->playerTrianglesInBox(lo, hi, out, fieldPasses);
        for (const StaticShapeHull* h : hulls) {
            const StaticShapeHull& hull = *h;
            if (hull.hi.x < lo.x || hull.lo.x > hi.x || hull.hi.y < lo.y || hull.lo.y > hi.y ||
                hull.hi.z < lo.z || hull.lo.z > hi.z) continue;
            out.insert(out.end(), hull.tris.begin(), hull.tris.end());
        }
    };
    const PlayerPrediction::WaterLevel water = [&](float x, float y) { return w->waterSurfaceAt(x, y); };
    // Active PhysicalZones: the faces whose velocity modifier a player meets.
    demoPlayerCollision.gatherZones = [&](const Point3F& lo, const Point3F& hi,
                                          std::vector<PlayerPrediction::Zone>& out) {
        for (int index : tracker.getAllIndices()) {
            const GhostEntry* z = tracker.getGhost(index);
            if (!z || !z->physicalZone.valid || !z->physicalZone.active) continue;
            PlayerPrediction::Zone zone;
            physicalZoneFaces(z->physicalZone, zone.triangles);
            Point3F zlo{1e30f, 1e30f, 1e30f}, zhi{-1e30f, -1e30f, -1e30f};
            for (const auto& t : zone.triangles)
                for (const Point3F& p : {t.a, t.b, t.c}) {
                    zlo = {std::min(zlo.x, p.x), std::min(zlo.y, p.y), std::min(zlo.z, p.z)};
                    zhi = {std::max(zhi.x, p.x), std::max(zhi.y, p.y), std::max(zhi.z, p.z)};
                }
            if (zone.triangles.empty() || zhi.x < lo.x || zlo.x > hi.x || zhi.y < lo.y || zlo.y > hi.y ||
                zhi.z < lo.z || zlo.z > hi.z) continue;
            zone.velocityMod = z->physicalZone.velocityMod;
            out.push_back(std::move(zone));
        }
    };
    for (int index : tracker.getAllIndices()) {
        GhostEntry* g = const_cast<GhostEntry*>(tracker.getGhost(index));
        if (!g || !ObserverParity::isPlayerClass(g->className) || !g->hasDatablock) continue;
        auto block = blocks.find((uint32_t)g->datablockId);
        if (block == blocks.end() || !block->second.decoded.isPlayerData) continue;
        // ShapeBase::updateMass: the datablock's mass plus each mounted
        // image's.
        PlayerPrediction::Data data = block->second.decoded.playerPhysics;
        for (const auto& image : g->mountedImages) {
            if (image.datablockId < 0) continue;
            auto imageBlock = blocks.find((uint32_t)image.datablockId);
            if (imageBlock != blocks.end()) data.mass += imageBlock->second.decoded.imageMass;
        }
        auto& state = g->prediction;
        mover = g;
        // A recording's control object takes its packet data as is
        // (Player::readPacketData) and replays the unacknowledged moves.
        // Live play does the same with its own move list (GameConnection), while that list is intact.
        const bool replaysMoves = index == controlGhostIndex && (!demoLive || demoParser->moveQueue().available);
        if (g->predictionUpdate != g->playerUpdates) {
            auto update = g->playerUpdate;
            if (replaysMoves) update.allowWarp = false;
            else if (index == controlGhostIndex) update = PlayerPrediction::interpolatedAnchor(update);
            // Player::unpackUpdate on a ghost: the packet's state is a round trip old, so it steps forward
            // latencyTicks ticks (no move) before the warp target is taken.
            const int latency = latencyTicks("$Player::maxLatencyTicks");
            if (latency > 0 && update.hasPosition && state.initialized && g->predictionUpdate >= 0 &&
                index != controlGhostIndex) {
                PlayerPrediction::State ahead = state;
                ahead.position = update.position;
                ahead.velocity = update.velocity;
                for (int i = 0; i < latency; ++i)
                    PlayerPrediction::processTick(ahead, data, getGravity(), nullptr, g->rechargeRate,
                                                  demoPlayerCollision, gather, water);
                update.position = ahead.position;
                update.velocity = ahead.velocity;
            }
            PlayerPrediction::unpackUpdate(state, data, update, g->predictionUpdate < 0,
                                           update.headInRadians);
            if (g->predictionUpdate < 0 && !g->playerUpdate.hasEnergy)
                state.energy = data.maxEnergy;
            g->predictionUpdate = g->playerUpdates;
        }
        state.mounted = g->mountObject >= 0;
        state.damageState = g->damageState;
        const bool recorder = index == controlGhostIndex;
        state.resolveGroundPenetration = recorder && demoLive;
        // Once the recorded queue overflows its input history is unusable;
        // the recorder is predicted without its retained move.
        if (recorder && !demoLive && !demoParser->moveQueue().available) state.move = {};
        state.allowFreelook = recorder && ((state.mounted && g->mountNode == 0) || !demoRecordedFirstPerson);
        if (replaysMoves && demoParser->moveQueue().available) {
            // ProcessList::advanceObjects: the control object processes each
            // move from the last one it processed.
            for (const PlayerPrediction::Move& move : demoParser->moveQueue().takeClientMoves())
                PlayerPrediction::processTick(state, data, getGravity(), &move, g->rechargeRate, demoPlayerCollision,
                                              gather, water);
            // The live view is the control object's own: the server's rotation plus every
            // unacknowledged move (Player::readPacketData, then the replay above).
            if (demoLive && !state.mounted) {
                demoViewYaw = state.yaw;
                demoViewPitch = state.headPitch;
                demoHeadZ = state.headYaw;
            }
            continue;
        }
        PlayerPrediction::processTick(state, data, getGravity(), recorder && haveRecorderMove ? &recorderMove : nullptr,
                                      g->rechargeRate, demoPlayerCollision, gather, water);
    }
    demoPlayerCollision.gatherZones = nullptr;
    demoLastPlayerTick = demoParser->playbackCursorTime(demoParser->getBlockCursor());
}

// GameConnection::handleRecordedBlock info block: $firstPerson (byte 0) and
// the camera FOV (F32 at +4).
// GameConnection::sendLOSTarget: a ray of 1000 along the control object's
// eye through the client's terrain, interiors and target-bearing shapes
// (targetCollisionMask), the control object itself left out; a hit sends
// the hit object's target (-1 for the static world) and the hit point.
bool Game::sendLOSTarget() {
    auto* connection = EngineObjects::get<GameConnection>("ServerConnection");
    if (!connection || connection->isServer || !controlEye.valid || !w) return false;
    const Point3F start = controlEye.position;
    const Point3F end{start.x + controlEye.forward.x * 1000.0f, start.y + controlEye.forward.y * 1000.0f,
                      start.z + controlEye.forward.z * 1000.0f};
    float best = 2.0f;
    int target = -1;
    ProjectilePhysics::RayHit hit;
    if (castStaticRay(*w, Math::torquePointToYUp(start), Math::torquePointToYUp(end), hit)) best = hit.t;
    // Slab test of start..end against the box [lo, hi]; the entry fraction.
    auto castBox = [](const Point3F& a, const Point3F& b, const Point3F& lo, const Point3F& hi, float& t) {
        const float as[3] = {a.x, a.y, a.z}, bs[3] = {b.x, b.y, b.z};
        const float los[3] = {lo.x, lo.y, lo.z}, his[3] = {hi.x, hi.y, hi.z};
        float first = 0.0f, last = 1.0f;
        for (int i = 0; i < 3; ++i) {
            const float d = bs[i] - as[i];
            if (std::abs(d) < 1e-9f) {
                if (as[i] < los[i] || as[i] > his[i]) return false;
                continue;
            }
            float t0 = (los[i] - as[i]) / d, t1 = (his[i] - as[i]) / d;
            if (t0 > t1) std::swap(t0, t1);
            first = std::max(first, t0);
            last = std::min(last, t1);
            if (last < first) return false;
        }
        t = first;
        return true;
    };
    const auto* blocks = demoParser ? &demoParser->getInitialBlock().dataBlocks : nullptr;
    auto testGhost = [&](int index, const GhostEntry* g) {
        if (!g || index == controlGhostIndex || !ObserverParity::isPositionReady(g->hasPosition)) return;
        const std::string& cn = g->className;
        const bool player = ObserverParity::isPlayerClass(cn);
        if (!player && !ObserverParity::isVehicleClass(cn) && !ghostClassIs(cn, "StaticShape") &&
            !ghostClassIs(cn, "Turret"))
            return;
        const Vec3& p = g->hasRendered ? g->renderPos : g->position;
        float t = 0.0f;
        if (player) {
            // Player::castRay: its box while enabled, in its yawed frame.
            if (g->damageState != 0) return;
            if (!blocks || !g->hasDatablock) return;
            auto data = blocks->find((uint32_t)g->datablockId);
            if (data == blocks->end()) return;
            const float* size = data->second.decoded.playerBoxSize;
            const float yaw = 2.0f * std::atan2(g->renderRotation.z, g->renderRotation.w);
            const float c = std::cos(yaw), s = std::sin(yaw);
            auto local = [&](const Point3F& q) {
                const float x = q.x - p.x, y = q.y - p.y;
                return Point3F{c * x + s * y, -s * x + c * y, q.z - p.z};
            };
            if (!castBox(local(start), local(end), {-size[0] * 0.5f, -size[1] * 0.5f, 0.0f},
                         {size[0] * 0.5f, size[1] * 0.5f, size[2]}, t))
                return;
        } else {
            // The shape's bounds through its drawn transform (world box).
            if (!g->shape || !g->shape->hasHeaderBounds || !g->hasRenderModel) return;
            const Point3F& lo = g->shape->headerBoundsMin;
            const Point3F& hi = g->shape->headerBoundsMax;
            Point3F wlo{1e30f, 1e30f, 1e30f}, whi{-1e30f, -1e30f, -1e30f};
            for (int k = 0; k < 8; ++k) {
                const Point3F yUp = g->renderModel.transform(
                    {(k & 1) ? hi.x : lo.x, (k & 2) ? hi.y : lo.y, (k & 4) ? hi.z : lo.z});
                const Point3F q{yUp.x, -yUp.z, yUp.y}; // Y-up to Torque
                wlo = {std::min(wlo.x, q.x), std::min(wlo.y, q.y), std::min(wlo.z, q.z)};
                whi = {std::max(whi.x, q.x), std::max(whi.y, q.y), std::max(whi.z, q.z)};
            }
            if (!castBox(start, end, wlo, whi, t)) return;
        }
        if (t < best) {
            best = t;
            target = g->targetId;
        }
    };
    if (demoParser) {
        for (int index : demoParser->getGhostTracker().getAllIndices())
            testGhost(index, demoParser->getGhostTracker().getGhost(index));
    } else {
        for (int index : liveGhosts.getAllIndices()) testGhost(index, liveGhosts.getGhost(index));
    }
    if (best > 1.0f) return false;
    const float pos[3] = {start.x + (end.x - start.x) * best, start.y + (end.y - start.y) * best,
                          start.z + (end.z - start.z) * best};
    ClientTargets::sendTargetToServer(*connection, target, pos);
    return true;
}

bool Game::setChaseQueueSize(int size) {
    if (size == (int)chaseQueue.frames.size()) return false;
    chaseQueue = {};
    if (size <= 0) return false;
    chaseQueue.frames.resize((size_t)size);
    return true;
}

// A seek must run the same move ticks as uninterrupted playback. Packet
// positions alone cannot reconstruct the recorder's predicted stance or stride.
void Game::applyDemoMotionBlock(const DemoBlock& block, int cursor, bool silent) {
    applyDemoMoveView(block);
    if (block.type == T2Demo::BlockTypeMove)
        demoLastViewTick = demoParser->playbackCursorTime(cursor);
    applyDemoInfoBlock(block);
    if (block.type != T2Demo::BlockTypeMove) return;
    tickDemoPlayers(block);
    if (!demoMatchEnded)
        updateDemoPlayerAnimation(demoParser->playbackCursorTime(cursor), silent);
}

void Game::applyDemoInfoBlock(const DemoBlock& block) {
    if (block.type != T2Demo::BlockTypeInfo || block.data.size() < 8) return;
    demoRecordedFirstPerson = block.data[0] != 0;
    float fov;
    std::memcpy(&fov, block.data.data() + 4, sizeof(fov));
    if (std::isfinite(fov) && fov > 0.0f) demoCameraFov = fov;
}

// The recorder's view from a Move block: moves carry view deltas
// (Player::updateMove).
float Game::viewBackDelta() const {
    if (!demoViewPrevTick.valid) return 0.0f;
    const float now = demoMatchEnded ? demoMatchEndedAt : demoTime;
    return std::clamp(1.0f - (now - demoLastViewTick) / 0.032f, 0.0f, 1.0f);
}

// Player::interpolateTick / Camera::interpolateTick: current + (previous - current) * backDelta,
// the yaw the short way round.
float Game::renderViewYaw() const {
    float diff = demoViewPrevTick.yaw - demoViewYaw;
    diff = std::remainder(diff, 2.0f * Math::PI);
    return demoViewYaw + diff * viewBackDelta();
}
float Game::renderViewPitch() const {
    return demoViewPitch + (demoViewPrevTick.pitch - demoViewPitch) * viewBackDelta();
}
float Game::renderHeadZ() const {
    return demoHeadZ + (demoViewPrevTick.headZ - demoHeadZ) * viewBackDelta();
}
Point3F Game::renderCameraPos() const {
    const float d = viewBackDelta();
    const Point3F& p = demoViewPrevTick.cameraPos;
    return {demoCameraPos.x + (p.x - demoCameraPos.x) * d, demoCameraPos.y + (p.y - demoCameraPos.y) * d,
            demoCameraPos.z + (p.z - demoCameraPos.z) * d};
}

void Game::applyDemoMoveView(const DemoBlock& block) {
    if (block.type != T2Demo::BlockTypeMove || block.size < 64) return;
    DemoMove move = demoParser->readRawMove(block.data.data(), block.data.size());
    if (!demoMoveOrientationValid(move.yaw, move.pitch)) return;
    demoViewPrevTick = {demoViewYaw, demoViewPitch, demoHeadZ, demoCameraPos, true};
    if (demoAuthoredCamera) {
        T2Demo::accumulateViewMove(demoViewYaw, demoViewPitch, move.yaw, move.pitch,
                                   T2Demo::CameraMaxViewPitch);
    } else {
        // Player::updateMove: pitch always turns the head; yaw turns the
        // head (within maxFreelookAngle) under freelook when seated at mount
        // node 0 or in third person, else the body, while the head's yaw (and
        // its pitch when controlling a vehicle) halves back.
        const GhostEntry* control = demoParser->getGhostTracker().getGhost(controlGhostIndex);
        float maxFreelook = 0.0f;
        if (control && control->hasDatablock) {
            const auto& blocks = demoParser->getInitialBlock().dataBlocks;
            auto data = blocks.find((uint32_t)control->datablockId);
            if (data != blocks.end()) maxFreelook = data->second.decoded.playerMaxFreelookAngle;
        }
        const bool seated = control && control->mountObject >= 0 && control->mountNode == 0;
        float yaw = move.yaw;
        if (yaw > Math::PI) yaw -= 2.0f * Math::PI;
        if (move.freeLook && (seated || !demoRecordedFirstPerson)) {
            T2Demo::accumulateViewMove(demoViewYaw, demoViewPitch, 0.0f, move.pitch);
            demoHeadZ = std::clamp(demoHeadZ + yaw, -maxFreelook, maxFreelook);
        } else {
            T2Demo::accumulateViewMove(demoViewYaw, demoViewPitch, move.yaw, move.pitch);
            demoHeadZ *= 0.5f;
            if (demoPiloting) demoViewPitch *= 0.5f;
        }
    }
    demoHasOrientation = true;
    // Camera::processTick FlyMode: the move's x/y/z along the camera's
    // right/forward/up at Camera::movementSpeed (40), doubled by a trigger.
    if (demoAuthoredCamera && demoCameraMode == T2Demo::CameraFly &&
        std::isfinite(move.x) && std::isfinite(move.y) && std::isfinite(move.z)) {
        const float scale = 40.0f * ((move.trigger[0] || move.trigger[1]) ? 2.0f : 1.0f) * 0.032f;
        const float sy = std::sin(demoViewYaw), cy = std::cos(demoViewYaw);
        const float sp = std::sin(demoViewPitch), cp = std::cos(demoViewPitch);
        const Point3F right{cy, -sy, 0.0f}, forward{sy * cp, cy * cp, -sp}, up{sy * sp, cy * sp, cp};
        demoPrevCameraPos = demoCameraPos;
        demoCameraPos.x += (right.x * move.x + forward.x * move.y + up.x * move.z) * scale;
        demoCameraPos.y += (right.y * move.x + forward.y * move.y + up.y * move.z) * scale;
        demoCameraPos.z += (right.z * move.x + forward.z * move.y + up.z * move.z) * scale;
    }
    if (demoHasPos) {
        demoPrevCameraTarget = demoCameraTarget;
        const Vec3 direction = T2Demo::cameraDirectionFromYawPitch(demoViewYaw, demoViewPitch);
        demoCameraTarget = {demoCameraPos.x + direction.x,
                            demoCameraPos.y + direction.y,
                            demoCameraPos.z + direction.z};
        demoMoveBlend = 0.0f;
    }
}

// GameConnection's per-frame lock checks (retail 0x8278a60 / 0x827899c):
// each state change calls the connection's script callback with "true" or
// "false". A homing missile's warning takes over from the plain lock warning.
// The callbacks keep their tone handles on the connection object, so they
// only run while one exists.
void Game::updateLockTones(bool lockWarning, bool homing, bool locked, bool tracking) {
    auto* ts = Engine::instance().script().ts();
    if (!ts || !ScriptEngine::instance().findObject("ServerConnection")) return;
    auto send = [&](int index, bool on, const char* callback) {
        if (lockTones[index] == on) return;
        lockTones[index] = on;
        ts->callObjectMethod("ServerConnection", callback, {VMValue(on ? "true" : "false")});
    };
    if (!lockWarning) send(0, false, "onLockWarning");
    else if (!homing) send(0, true, "onLockWarning");
    send(1, homing, "onHomeWarning");
    send(2, locked, "onTargetLocked");
    send(3, tracking, "onTrackingTarget");
}

// The recorder's control object, view and camera from a packet's GameState.
void Game::applyDemoPacketView(const PacketData& pd) {
    // Both linear playback and seeks apply a server-forced FOV change.
    if (pd.gameState.cameraFov >= 0.0f)
        demoCameraFov = pd.gameState.cameraFov;
    // GameConnection::readPacket: a change in the control object's pinged or jammed state
    // calls GameConnection::sensorPing / sensorJammed, which drive the HUD's sensor icon.
    if (demoLive) {
        if (auto* ts = Engine::instance().script().ts()) {
            const int pinged = pd.gameState.pinged ? 1 : 0, jammed = pd.gameState.jammed ? 1 : 0;
            if (pinged != sensorHudPinged) {
                sensorHudPinged = pinged;
                if (ts->hasFunction("GameConnection::sensorPing"))
                    ts->callFunction("GameConnection::sensorPing", {VMValue("ServerConnection"), VMValue(pinged)});
            }
            if (jammed != sensorHudJammed) {
                sensorHudJammed = jammed;
                if (ts->hasFunction("GameConnection::sensorJammed"))
                    ts->callFunction("GameConnection::sensorJammed", {VMValue("ServerConnection"), VMValue(jammed)});
            }
        }
    }
    // The lock and missile warning tones (GameConnection::onLockWarning,
    // onHomeWarning, onTargetLocked, onTrackingTarget).
    updateLockTones(pd.gameState.selfLocked, pd.gameState.selfHomed,
                    pd.gameState.seekerMode == 1 || pd.gameState.seekerMode == 2,
                    pd.gameState.seekerTracking);
    // From one full rigid state to the next, the unchanged-control packet
    // carries the seated Player's world origin. Convert that seat position
    // back to the vehicle origin using its latest decoded rotation, not a
    // previous draw's mount frame (which does not exist during a cold seek).
    if (demoParser && demoPiloting && !pd.gameState.controlObjectDirty &&
        pd.gameState.compressionPointUpdated) {
        auto& tracker = demoParser->getMutableGhostTracker();
        const GhostEntry* player = tracker.getGhost(controlGhostIndex);
        if (player && player->mountObject >= 0 && player->mountNode == 0) {
            GhostEntry* vehicle = tracker.getMutableGhost(player->mountObject);
            if (vehicle && vehicle->hasPosition && ObserverParity::isVehicleClass(vehicle->className)) {
                const auto* shape = resolveDemoGhostShape(*vehicle, player->mountObject);
                if (shape) {
                    // At the origin, the frame's translation is just the rotated seat offset.
                    const auto seat = demoVehicleSeat(*shape, 0, vehicle->hasRotation, vehicle->rotation, {});
                    if (seat) {
                        const Vec3& p = pd.gameState.compressionPoint;
                        vehicle->position = {p.x - seat->m[0][3], p.y + seat->m[2][3], p.z - seat->m[1][3]};
                    }
                }
            }
        }
    }
    if (pd.gameState.controlVehicle.present && getenv("TORCH_DEMO_CONTROL_TRACE")) {
        const auto& p = pd.gameState.controlVehicle.position;
        Console::instance().printf(LogLevel::Info,
            demoLive ? "Live vehicle at %.3fs: ghost=%d position=(%.2f %.2f %.2f)"
                     : "Recorder vehicle at %.3fs: ghost=%d position=(%.2f %.2f %.2f)",
            demoTime, pd.gameState.controlPilotedGhostIndex, p.x, p.y, p.z);
    }
    if (pd.gameState.controlTurret.present) {
        if (demoLive) liveObserverPose.reset();
        // An approved commander turret takeover replaces the prior
        // attached Commander TV camera, not an infantry Player update.
        demoAuthoredCamera = false;
        demoPiloting = false;
    }
    // Update compression point from GameState
     if (pd.gameState.hasCameraTransform) {
        if (demoLive) {
            const auto& c = pd.gameState;
            float speed=40.f;
            if (!liveObserverPose.ready()) {
                if (auto* ts=Engine::instance().script().ts()) {
                    const float configured=ts->getGlobal("$Camera::movementSpeed").toFloat();
                    if (configured>0.f) speed=configured;
                }
            }
            liveObserverPose.reanchor({{c.cameraPosition.x,c.cameraPosition.y,c.cameraPosition.z},
                c.cameraYaw,c.cameraPitch},c.lastMoveAck,c.controlObjectGhostIndex,c.cameraMode,
                c.orbitObjectGhostIndex,c.cameraMode==T2Demo::CameraFly,speed);
        }
        demoPrevCameraPos = demoCameraPos;
        demoPrevCameraTarget = demoCameraTarget;
        demoCameraPos = {pd.gameState.cameraPosition.x,
                          pd.gameState.cameraPosition.y,
                          pd.gameState.cameraPosition.z};
        const Vec3 direction = T2Demo::cameraDirectionFromYawPitch(
            pd.gameState.cameraYaw, pd.gameState.cameraPitch);
        demoCameraTarget = {
            demoCameraPos.x + direction.x,
            demoCameraPos.y + direction.y,
            demoCameraPos.z + direction.z};
         demoMoveBlend = 0.0f;
         demoHasPos = true;
         demoAuthoredCamera = true;
        // Camera::readPacketData sets mRot and the mode; moves then turn
        // it from there (Camera::processTick).
        demoViewYaw = pd.gameState.cameraYaw;
        demoViewPitch = pd.gameState.cameraPitch;
        demoHasOrientation = true;
        demoCameraMode = pd.gameState.cameraMode;
        demoOrbitGhost = pd.gameState.orbitObjectGhostIndex;
        demoOrbitMinDist = pd.gameState.orbitMinDistance;
        demoOrbitMaxDist = pd.gameState.orbitMaxDistance;
        demoOrbitPoint = {pd.gameState.orbitPoint.x, pd.gameState.orbitPoint.y,
                          pd.gameState.orbitPoint.z};
    }
    // The control player's own view re-anchors the move-
    // accumulated angles (t2-mapper getAbsoluteRotation).
    if (pd.gameState.hasControlRotation && pd.gameState.controlObjectGhostIndex >= 0 && demoParser) {
        // Player::readPacketData drives the recorder's own simulation.
        GhostEntry* control = const_cast<GhostEntry*>(
            demoParser->getGhostTracker().getGhost(pd.gameState.controlObjectGhostIndex));
        if (control && (pd.gameState.controlPlayer.hasPosition ||
                        pd.gameState.controlPlayer.hasEnergy)) {
            control->playerUpdate = pd.gameState.controlPlayer;
            ++control->playerUpdates;
            if (pd.gameState.controlObjectDirty) control->rechargeRate = pd.gameState.rechargeRate;
            if (pd.gameState.controlPlayer.hasPosition) demoParser->moveQueue().controlObjectUpdated();
            control->prediction.jumpDelay = pd.gameState.controlJumpDelay;
            control->prediction.jumpSurfaceLastContact = pd.gameState.controlJumpSurfaceLastContact;
            control->prediction.disableMove = pd.gameState.controlDisableMove;
        }
    }
    if (pd.gameState.hasControlRotation) {
        // The server's angles are a round trip old. Live play takes them through the control
        // player's replay (tickDemoPlayers), which re-adds the unacknowledged moves; snapping
        // here would turn the view back by the round trip's mouse movement on every packet.
        const GhostEntry* liveControl = demoLive && pd.gameState.controlObjectGhostIndex >= 0 && demoParser
            ? demoParser->getGhostTracker().getGhost(pd.gameState.controlObjectGhostIndex) : nullptr;
        const bool replayedView = liveControl && demoParser->moveQueue().available &&
            ObserverParity::isPlayerClass(liveControl->className) && liveControl->mountObject < 0 &&
            liveControl->prediction.initialized;
        if (!replayedView) {
            demoViewYaw = pd.gameState.controlRotZ;
            demoViewPitch = pd.gameState.controlHeadX;
            demoHeadZ = pd.gameState.controlHeadZ;
        }
        if (demoLive && demoAuthoredCamera) liveObserverPose.reset();
        demoPiloting = pd.gameState.controlPilotedGhostIndex >= 0;
        demoHasOrientation = true;
        // Control passed to a Player: the view follows it, not a
        // Camera transform from earlier in the recording.
        demoAuthoredCamera = false;
        if (pd.gameState.controlObjectGhostIndex >= 0)
            controlGhostIndex = pd.gameState.controlObjectGhostIndex;
    }
    if (pd.gameState.controlObjectDirty) {
        // Full control object update with new ghost index
        // (position comes from move blocks, not GameState)
    } else if (pd.gameState.compressionPointUpdated && !pd.gameState.hasCameraTransform) {
          // Update compression point from partial control update
          Vec3 cp = pd.gameState.compressionPoint;
          if (demoLive && demoAuthoredCamera)
              liveObserverPose.acknowledge(pd.gameState.lastMoveAck);
          const int controlIndex = pd.gameState.controlObjectGhostIndex >= 0
              ? pd.gameState.controlObjectGhostIndex : controlGhostIndex;
          if (demoParser) {
              const auto* control = demoParser->getGhostTracker().getGhost(controlIndex);
              if (control && ObserverParity::isPlayerClass(control->className)) cp.z += 1.5f;
          }
          demoPrevCameraPos = demoCameraPos;
          demoPrevCameraTarget = demoCameraTarget;
           demoCameraPos = {cp.x, cp.y, cp.z};
           if (demoHasOrientation) {
               const Vec3 direction = T2Demo::cameraDirectionFromYawPitch(
                   demoViewYaw, demoViewPitch);
               demoCameraTarget = {cp.x + direction.x, cp.y + direction.y,
                                   cp.z + direction.z};
           } else {
               demoCameraTarget = {cp.x, cp.y + 2.0f, cp.z};
           }
          demoMoveBlend = 0.0f;
          demoHasPos = true;
     }
     if (pd.gameState.cameraFov > 0) demoCameraFov = pd.gameState.cameraFov;
    // Store control object ghost index for highlight
     if (pd.gameState.controlObjectGhostIndex >= 0) {
         controlGhostIndex = pd.gameState.controlObjectGhostIndex;
         // Retail runs GameConnection::initialControlSet when the first
         // control object arrives; it replaces the loading screen.
         if (demoLive && !liveControlSet) {
             liveControlSet = true;
             auto& gui = Engine::instance().guiRenderer();
             gui.setContent("PlayGui");
             gui.pushDialog("MainChatHud");
             if (liveConnection)
                 liveConnection->sendRemoteCommand({NetStrings::literal("PlayContentSet")});
         }
     }
}

void Game::resetDemoEffects() {
    Engine::instance().audio().stopAll();
    clearMissionAudio();
    clearProjectileAudio();
    demoAudioEventsPlayed.clear();
    damageFlash = -1.0f;
    whiteOut = -1.0f;
    invincibleTime = invincibleRemaining = invincibleEffect = 0.0f;
    invincibleSpeed = invincibleDelta = 0.0f;
    invincibleFade = 1.0f;
    invincibleGhostIndex = -1;
    invincibleGhostRevision = 0;
    if (w) w->clearEffects();
}


// AudioEmitter::update: a profile supplies the file; its description (with
// useProfileDescription) or the emitter's own description datablock
// replaces the emitter's volume, looping and 3D distance fields.
static void resolveDemoAudioEmitter(MisObject& object, const std::map<uint32_t, ParsedDataBlock>& blocks) {
    auto prop = [&](const char* name) { return getProp(object.props, name); };
    auto set = [&](const char* name, const std::string& value) {
        for (auto& p : object.props) if (p.name == name) { p.value = value; return; }
        object.props.push_back({name, value});
    };
    auto block = [&](const std::string& id) -> const V12::DecodedDataBlock* {
        if (id.empty() || std::atoi(id.c_str()) <= 0) return nullptr;
        auto it = blocks.find((uint32_t)std::atoi(id.c_str()));
        return it == blocks.end() ? nullptr : &it->second.decoded;
    };
    // AudioEmitter::packUpdate sends only fields that differ from
    // smDefaultDescription (volume 1, looping, 3D, distances 1..100).
    const std::pair<const char*, const char*> defaults[] = {
        {"volume", "1"}, {"islooping", "1"}, {"is3d", "1"}, {"mindistance", "1"}, {"maxdistance", "100"},
        {"loopcount", "-1"}, {"minloopgap", "0"}, {"maxloopgap", "0"}};
    for (const auto& [name, value] : defaults)
        if (prop(name).empty()) set(name, value);
    const V12::DecodedDataBlock* profile = block(prop("audioprofileid"));
    if (profile && !profile->audioFilename.empty()) set("filename", profile->audioFilename);
    const V12::DecodedDataBlock* description = block(prop("audiodescriptionid"));
    if (profile && std::atoi(prop("useprofiledescription").c_str()) != 0)
        description = block(std::to_string(profile->audioDescriptionRef));
    if (description) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%g", description->audioVolume); set("volume", buf);
        set("islooping", description->audioLooping ? "1" : "0");
        set("is3d", description->audioIs3D ? "1" : "0");
        snprintf(buf, sizeof(buf), "%g", description->audioMinDistance); set("mindistance", buf);
        snprintf(buf, sizeof(buf), "%g", description->audioMaxDistance); set("maxdistance", buf);
        set("loopcount", std::to_string(description->audioLoopCount));
        set("minloopgap", std::to_string(description->audioMinLoopGapMs));
        set("maxloopgap", std::to_string(description->audioMaxLoopGapMs));
    }
}

std::vector<MisObject> Game::demoSceneObjects() const {
    std::vector<MisObject> objects;
    if (!demoParser) return objects;
    bool terrain = false;
    const auto& tracker = demoParser->getGhostTracker();
    for (int index : tracker.getAllIndices()) {
        const GhostEntry* g = tracker.getGhost(index);
        if (!g || g->sceneProps.empty()) continue;
        // Effects with recorded datablocks are added by applyDemoSceneEffects.
        if (ghostClassIs(g->className, "Lightning") || ghostClassIs(g->className, "ParticleEmissionDummy") ||
            ghostClassIs(g->className, "Precipitation"))
            continue;
        MisObject object;
        object.className = g->className;
        for (const auto& [name, value] : g->sceneProps) {
            std::string lower = name;
            for (char& c : lower) c = (char)std::tolower((unsigned char)c);
            object.props.push_back({lower, value});
        }
        if (missionClassEquals(object.className, "ForceFieldBare")) {
            object.props.push_back({"ghostindex", std::to_string(index)});
            if (g->hasDatablock) object.props.push_back({"datablockid", std::to_string(g->datablockId)});
        }
        if (missionClassEquals(object.className, "InteriorInstance"))
            object.props.push_back({"ghostindex", std::to_string(index)});
        terrain = terrain || missionClassEquals(object.className, "TerrainBlock");
        if (missionClassEquals(object.className, "AudioEmitter"))
            resolveDemoAudioEmitter(object, demoParser->getInitialBlock().dataBlocks);
        objects.push_back(std::move(object));
    }
    if (!terrain) objects.clear();
    return objects;
}

void Game::applyDemoSceneEffects() {
    if (!demoParser || !w) return;
    const auto& blocks = demoParser->getInitialBlock().dataBlocks;
    auto find = [&](const std::string& id) -> const V12::DecodedDataBlock* {
        if (id.empty() || std::atoi(id.c_str()) <= 0) return nullptr;
        auto it = blocks.find((uint32_t)std::atoi(id.c_str()));
        return it == blocks.end() ? nullptr : &it->second.decoded;
    };
    const auto& tracker = demoParser->getGhostTracker();
    for (int index : tracker.getAllIndices()) {
        const GhostEntry* g = tracker.getGhost(index);
        if (!g || g->sceneProps.empty()) continue;
        auto prop = [&](const char* name) -> std::string {
            for (const auto& [key, value] : g->sceneProps) if (key == name) return value;
            return {};
        };
        if (ghostClassIs(g->className, "Lightning")) {
            w->addSceneLightning([&](const char* field) { return prop(field); });
            continue;
        }
        if (ghostClassIs(g->className, "Precipitation")) {
            const auto* data = g->hasDatablock ? find(std::to_string(g->datablockId)) : nullptr;
            w->setScenePrecipitation([&](const char* field) { return prop(field); },
                [&](const char* field) -> std::string {
                    if (!data || !data->hasPrecipitation) return {};
                    const std::string name = field;
                    if (name == "sizex") return std::to_string(data->precipitationSizeX);
                    if (name == "sizey") return std::to_string(data->precipitationSizeY);
                    if (name == "type") return std::to_string(data->precipitationType);
                    if (name == "materiallist") return data->precipitationMaterialList;
                    return {};
                });
            continue;
        }
        if (ghostClassIs(g->className, "ParticleEmissionDummy")) {
            // ParticleEmissionDummy: its emitter datablock, emitting along
            // the dummy's z axis.
            const auto* emitter = find(prop("emitterId"));
            if (!emitter || !emitter->hasEmitter || emitter->emitter.particleRefs.empty()) continue;
            const auto* particle = find(std::to_string(emitter->emitter.particleRefs.front()));
            if (!particle || !particle->hasParticle) continue;
            Point3F axis{0, 0, 1};
            sscanf(prop("emitterAxis").c_str(), "%f %f %f", &axis.x, &axis.y, &axis.z);
            Point3F up = Math::torquePointToYUp(axis);
            const float length = std::sqrt(up.x * up.x + up.y * up.y + up.z * up.z);
            if (length > 0.0001f) up = {up.x / length, up.y / length, up.z / length};
            w->addSceneEmitter(Math::torquePointToYUp({g->position.x, g->position.y, g->position.z}), up,
                               emitter->emitter, particle->particle);
        }
    }
}

bool Game::tryLoadDemoMission(const std::string& mission, bool resetParserState) {
    if (mission.empty() || mission == demoMissionState.loadedMission) {
        if (mission == demoMissionState.loadedMission)
            demoMissionState.pendingMission.clear();
        return true;
    }
    if (!w) {
        Console::instance().printf(LogLevel::Warn,
            "Demo mission deferred: no world is available for '%s'", mission.c_str());
        demoMissionState.defer(mission);
        return false;
    }

    // The new mission's world is its scene ghosts, once EndGhosting has
    // cleared the old ones and its TerrainBlock is in. Until then the current
    // scene, camera, ghosts, HUD, audio and effects stay for the next retry.
    std::vector<MisObject> scene;
    if (demoParser && demoParser->getGhostResets() != demoWorldGhostResets)
        scene = demoSceneObjects();
    w->sceneDataBlocks = demoParser ? &demoParser->getInitialBlock().dataBlocks : nullptr;
    const bool sceneLoaded = !scene.empty() &&
        w->loadObjects(missionLoadPath(mission).c_str(), "demo scene ghosts", std::move(scene));
    w->sceneDataBlocks = nullptr;
    if (!sceneLoaded) {
        if (demoMissionState.pendingMission != mission)
            Console::instance().printf(LogLevel::Warn,
                "Demo mission unavailable; deferring replacement: %s", mission.c_str());
        demoMissionState.defer(mission);
        return false;
    }

    // commit() only accepts the pending replacement; a first-attempt load
    // has not been deferred yet.
    demoMissionState.defer(mission);
    demoMissionState.commit(mission);
    demoWorldGhostResets = demoParser ? demoParser->getGhostResets() : -1;
    // A seek has already rebuilt parser state for the new mission.
    if (resetParserState) demoParser->resetMissionState();
    clearMissionAudio();
    Engine::instance().audio().stopAll();
    clearProjectileAudio();
    w->clearEffects();
    targetFinderShown = false;
    damageFlash = -1.0f;
    whiteOut = -1.0f;
    invincibleTime = invincibleRemaining = invincibleEffect = 0.0f;
    invincibleSpeed = invincibleDelta = 0.0f;
    invincibleFade = 1.0f;
    invincibleGhostIndex = -1;
    invincibleGhostRevision = 0;
    auto& missionGui = Engine::instance().guiRenderer();
    missionGui.clearDialogs();
    missionGui.setContent("PlayGui");
    resetGameplayGui(missionGui);
    if (hud) hud->resetState();
    applyDemoSceneEffects();
    Console::instance().printf(LogLevel::Info,
        "Demo mission replacement loaded: %s", mission.c_str());
    return true;
}

void Game::setDemoMatchEnded(bool ended) {
    if (ended == demoMatchEnded) return;
    demoMatchEnded = ended;
    if (!ended) {
        demoEndedGhosts.clear();
        return;
    }
    demoMatchEndedAt = demoTime;
    // Keep the final world while the parser keeps receiving the debrief.
    if (demoParser) demoEndedGhosts = demoParser->getGhostTracker();
    // Looping shape sounds and projectile audio stop with the world.
    auto& audio = Engine::instance().audio();
    for (auto& [key, source] : shapeBaseSoundSources) audio.releaseSource(source);
    shapeBaseSoundSources.clear();
    for (auto& [ghost, source] : demoJetSoundSources) audio.releaseSource(source);
    demoJetSoundSources.clear();
    for (auto& [key, source] : s_imageStateSounds) audio.releaseSource(source);
    s_imageStateSounds.clear();
    s_imageStateIndex.clear();
    s_ghostSnapshots.clear();
    demoBoxCenters.clear();
    for (auto& [ghost, source] : demoVehicleWakeSoundSources) audio.releaseSource(source);
    demoVehicleWakeSoundSources.clear();
    clearProjectileAudio();
    Console::instance().printf(LogLevel::Info, "%s: match ended at %.1f s", demoLogTag(), demoTime);
}

void Game::resetDemoPresentation() {
    setDemoMatchEnded(false);
    resetDemoEvents();
    resetDemoHud();
    resetDemoCamera();
    resetDemoEffects();
}

void Game::disconnectedCleanup() {
    if (auto* ts = Engine::instance().script().ts(); ts && ts->hasFunction("DisconnectedCleanup"))
        ts->callFunction("DisconnectedCleanup", {});
    ScriptEngine::instance().cancelMissionEvents();
    if (activeConn) activeConn->disconnect();
    auto& audio = Engine::instance().audio();
    clearVoicePlaybacks();
    if (w) w->cleanupMission();
    audio.stopAll();
    clearProjectileAudio();
    clearMissionAudio();
    liveGhosts.clear();
    liveCameraOrbit.reset();
    nativeDatablockShapes.clear();
    nativeDatablocks.clear();
    liveTargets.clear();
    liveTargetVisible.fill(0);
    liveMissionCrc = 0;
    liveTeamScores.clear();
    liveMatchStarted_ = false;
    liveMatchEnded_ = false;
    liveMissionDisplayName_.clear();
    liveMissionType_.clear();
    liveLoadInfoLines_.clear();
    liveSpectateInit = false;
    spectateGhostIndex = -1;
    liveFollowGhostIndex = -1;
    liveFollowCenterInit = false;
    targetFinderShown = false;
    if (w) w->clearEffects();
    if (w) w->resetTriggerTracking();
    if (hud) hud->resetState();
    auto& gui = Engine::instance().guiRenderer();
    gui.clearDialogs();
    resetGameplayGui(gui);
    Engine::instance().platform().setRelativeMouse(false);
    Engine::instance().platform().showMouse(true);
    setState(MenuScreen);
    menu().setActive(false);
}

void Game::resetLiveMissionState() {
    legacyObserverBlend.reset();
    legacyObserverBlendGhost = -1;
    ScriptEngine::instance().cancelMissionEvents();
    resetInputState();
    auto& audio = Engine::instance().audio();
    audio.stopAll();
    clearProjectileAudio();
    clearMissionAudio();
    liveGhosts.clear();
    liveCameraOrbit.reset();
    nativeDatablockShapes.clear();
    nativeDatablocks.clear();
    liveTargets.clear();
    liveTargetVisible.fill(0);
    liveMissionCrc = 0;
    liveTeamScores.clear();
    liveMatchStarted_ = false;
    liveMatchEnded_ = false;
    liveMissionDisplayName_.clear();
    liveMissionType_.clear();
    liveLoadInfoLines_.clear();
    liveSpectateInit = false;
    liveSpectateRespawned = false;
    liveFollowGhostIndex = -1;
    liveFollowCenterInit = false;
    spectateGhostIndex = -1;
    freeCamActive = false;
    freeCamPos = {0, 10, 0};
    freeCamTarget = {0, 10, -1};
    freeCamRot = {0, 0, 0};
    gamePaused = false;
    targetFinderShown = false;
    serverPlayerGhostIndex = 0;
    serverPlayerGhostSynced = false;
    damageFlash = -1.0f;
    whiteOut = -1.0f;
    invincibleTime = invincibleRemaining = invincibleEffect = 0.0f;
    invincibleSpeed = invincibleDelta = 0.0f;
    invincibleFade = 1.0f;
    invincibleGhostIndex = -1;
    invincibleGhostRevision = 0;
    if (w) w->clearEffects();
    if (w) w->resetTriggerTracking();
    if (hud) hud->resetState();
    auto& gui = Engine::instance().guiRenderer();
    gui.clearDialogs();
    gui.setContent("PlayGui");
    resetGameplayGui(gui);
}

void Game::toggleReplayFirstPerson() {
    if (!hasReplayViewControls()) return;
    demoFirstPersonCam = !demoFirstPersonCam;
    demoOrbitCam = false;
}

void Game::toggleTargetFinder() {
    const bool available = demoPlaying || (activeConn && activeConn->isConnected());
    if (available) targetFinderShown = !targetFinderShown;
}

void Game::selectSpectateTarget(int ghostIndex) {
    if (ghostIndex < 0) return;
    if (demoPlaying) {
        if (demoParser && demoParser->getGhostTracker().getGhost(ghostIndex)) {
            spectateGhostIndex = ghostIndex;
            demoAuthoredCamera = false;
            demoFirstPersonCam = true;
            demoOrbitCam = false;
        }
    } else if (activeConn && liveGhosts.getGhost(ghostIndex)) {
        spectateGhostIndex = ghostIndex;
        liveFollowGhostIndex = -1;
        liveFollowCenterInit = false;
    }
}

void Game::applyInput(const InputMove& input) {
    if (demoLive)
        LiveMovePolicy::accumulateLook(liveLookDelta.x, liveLookDelta.y,
                                       input.lookDelta.x, input.lookDelta.y);
    previousFire = currentInput.fire;
    previousAltFire = currentInput.altFire;
    previousReload = currentInput.reload;
    currentInput = input;

    // Demo pause toggle on rising edge of P key
    if (demoPlaying && input.demoPause && !previousDemoPause)
        toggleDemoPause();
    previousDemoPause = input.demoPause;

    // Demo step frame on rising edge of . key
    if (demoPlaying && input.demoStepFrame && !previousDemoStep)
        requestDemoStep();
    previousDemoStep = input.demoStepFrame;

    // Demo event log toggle on rising edge of E key
    if (demoPlaying && input.demoShowEvents && !previousDemoEvent)
        toggleDemoEvents();
    previousDemoEvent = input.demoShowEvents;

    // Spectate cycle on the observer right-mouse action or R during playback.
    const bool observerCycle = observerCyclePressed(input.reload, input.altFire);
    const bool replayObserver = ObserverParity::shouldCycleReplayTargets(demoPlaying, demoLive);
    const bool liveObserver = ObserverParity::shouldCycleLiveTargets(
        demoLive, gameState == Dead, activeConn != nullptr);
    if (replayObserver && observerCycle && !previousObserverCycle) {
        if (demoParser) {
            auto indices = demoParser->getGhostTracker().getAllIndices();
            // Match the dead-state target filter so vehicles are reachable by
            // the cycle control as well as the observer camera fallback.
            std::vector<int> targets;
            for (int i : indices) {
                const GhostEntry* g = demoParser->getGhostTracker().getGhost(i);
                 if (g && ObserverParity::isReadySpectatableTarget(
                     g->className, g->damageState, g->hasPosition))
                    targets.push_back(i);
            }
            if (!targets.empty()) {
                // Find current spectate index (or control index) in target list
                int current = (spectateGhostIndex >= 0) ? spectateGhostIndex : controlGhostIndex;
                auto it = std::find(targets.begin(), targets.end(), current);
                if (it != targets.end() && ++it != targets.end())
                    spectateGhostIndex = *it;
                else
                    spectateGhostIndex = targets[0];
                Console::instance().printf(LogLevel::Info, "Spectating ghost %d", spectateGhostIndex);
            }
        }
    } else if (liveObserver && observerCycle && !previousObserverCycle) {
        const int listenerGroup = activeConn->observerSensorGroup();
        const auto indices = liveGhosts.getAllIndices();
        std::vector<int> targets;
        for (int index : indices) {
            const GhostEntry* g = liveGhosts.getGhost(index);
             if (!g || !ObserverParity::isReadySpectatableTarget(
                 g->className, g->damageState, g->hasPosition,
                 isSensorGroupTargetVisible(listenerGroup, g->sensorGroup))) continue;
            targets.push_back(index);
        }
        if (!targets.empty()) {
            auto it = std::find(targets.begin(), targets.end(), spectateGhostIndex);
            spectateGhostIndex = it != targets.end() && ++it != targets.end() ? *it : targets.front();
            liveFollowGhostIndex = -1;
            liveFollowCenterInit = false;
        }
    }
    previousObserverCycle = observerCycle;
}

void Game::resetInputState() {
    currentInput = {};
    previousFire = false;
    previousAltFire = false;
    previousReload = false;
    previousDemoPause = false;
    previousDemoStep = false;
    previousDemoEvent = false;
    previousObserverCycle = false;
}

// ═══════════════════════════════════════════════════════════════════════════
//  Shape Viewer — browse all .dts shapes from the data paths
// ═══════════════════════════════════════════════════════════════════════════

#include <filesystem>
namespace fs = std::filesystem;

void Game::enterShapeViewer() {
    shapeViewerFiles.clear();
    shapeViewerIndex = 0;
    shapeViewerActive = true;
    shapeViewerYaw = 0.6f;
    shapeViewerPitch = 0.25f;
    shapeViewerAnimTime = 0;

    // Scan all mounted archives for .dts files
    auto& fsys = Engine::instance().fs();
    std::vector<std::string> allFiles;
    fsys.listFiles(nullptr, allFiles);  // nullptr = list all files

    for (auto& f : allFiles) {
        if (f.size() > 4 && f.rfind(".dts") == f.size() - 4) {
            shapeViewerFiles.push_back(f);
        }
    }

    // Also scan the filesystem data directories directly
    std::string dataBase = torchDataDir();
    for (auto& baseDir : std::initializer_list<std::string>{dataBase, "base"}) {
        std::error_code ec;
        if (!fs::is_directory(baseDir, ec)) continue;
        for (auto& entry : fs::recursive_directory_iterator(baseDir, fs::directory_options::skip_permission_denied, ec)) {
            if (!entry.is_regular_file()) continue;
            auto& p = entry.path();
            if (p.extension() == ".dts") {
                std::string rel = p.string();
                // Strip the data dir prefix to get a relative path
                for (auto* prefix : {dataBase.c_str(), "base/"}) {
                    auto pos = rel.find(prefix);
                    if (pos != std::string::npos) {
                        rel = rel.substr(pos + strlen(prefix));
                        break;
                    }
                }
                // Deduplicate
                bool dup = false;
                for (auto& existing : shapeViewerFiles)
                    if (existing == rel) { dup = true; break; }
                if (!dup) shapeViewerFiles.push_back(rel);
            }
        }
    }

    // Sort and deduplicate
    std::sort(shapeViewerFiles.begin(), shapeViewerFiles.end());
    shapeViewerFiles.erase(std::unique(shapeViewerFiles.begin(), shapeViewerFiles.end()), shapeViewerFiles.end());

    Console::instance().printf(LogLevel::Info, "Shape Viewer: found %zu .dts files", shapeViewerFiles.size());

    // An optional viewer selection may identify any native DTS asset.
    if (const char* svStart = getenv("SV_START")) {
        for (int i = 0; i < (int)shapeViewerFiles.size(); i++)
            if (shapeViewerFiles[i].find(svStart) != std::string::npos) { shapeViewerIndex = i; break; }
    }

    shapeViewerLoadCurrent();
}

void Game::shapeViewerNext() {
    if (shapeViewerFiles.empty()) return;
    shapeViewerIndex = (shapeViewerIndex + 1) % (int)shapeViewerFiles.size();
    shapeViewerLoadCurrent();
}

void Game::shapeViewerPrev() {
    if (shapeViewerFiles.empty()) return;
    shapeViewerIndex = (shapeViewerIndex - 1 + (int)shapeViewerFiles.size()) % (int)shapeViewerFiles.size();
    shapeViewerLoadCurrent();
}

void Game::shapeViewerLoadCurrent() {
    if (shapeViewerFiles.empty()) return;
    auto& fsys = Engine::instance().fs();
    const std::string& path = shapeViewerFiles[shapeViewerIndex];

    auto data = fsys.read(path.c_str());
    if (data.empty()) {
        Console::instance().printf(LogLevel::Warn, "Shape Viewer: cannot read '%s'", path.c_str());
        return;
    }

    shapeViewerShape.destroy();
    shapeViewerShape = DTSShape{};
    shapeViewerShape.name = path;
    if (!shapeViewerShape.load(data.data(), data.size())) {
        Console::instance().printf(LogLevel::Warn, "Shape Viewer: failed to load '%s'", path.c_str());
        return;
    }

    {
        const auto sequences = scriptShapeSequences(path);
        if (!sequences.empty()) importShapeSequences(shapeViewerShape, path, sequences);
    }

    shapeViewerAnimTime = 0;
    // Reset bounds for camera framing
    shapeViewerBoundsInit = false;

    Console::instance().printf(LogLevel::Info, "Shape Viewer [%d/%zu]: '%s' (%zu meshes, %zu nodes, %zu anims)",
        shapeViewerIndex + 1, (int)shapeViewerFiles.size(), path.c_str(),
        shapeViewerShape.meshes.size(), shapeViewerShape.nodes.size(),
        shapeViewerShape.animations.size());

    // Diagnostic: report bone keyframe counts
    for (size_t ai = 0; ai < shapeViewerShape.animations.size(); ai++) {
        auto& a = shapeViewerShape.animations[ai];
        if (!a.keyframes.empty()) {
            Console::instance().printf(LogLevel::Info, "  anim[%zu] '%s': %zu BONE keyframes, %zu obj keyframes",
                ai, a.name.c_str(), a.keyframes.size(), a.objectKeyframes.size());
        }
    }
}

std::map<std::string, double>& ghostClassCost() {
    static std::map<std::string, double> cost;
    return cost;
}

std::string Game::ghostSummary() const {
    if (!demoParser) return "no ghost tracker";
    const GhostTracker& gt = demoMatchEnded ? demoEndedGhosts : demoParser->getGhostTracker();
    std::map<std::string, int> byClass;
    int total = 0;
    for (int idx : gt.getAllIndices()) {
        const GhostEntry* e = gt.getGhost(idx);
        if (!e) continue;
        total++;
        byClass[e->className]++;
    }
    std::vector<std::pair<int, std::string>> order;
    for (auto& [name, n] : byClass) order.push_back({n, name});
    std::sort(order.rbegin(), order.rend());
    std::string out = "ghosts " + std::to_string(total) + ":";
    for (size_t i = 0; i < order.size() && i < 8; i++)
        out += " " + order[i].second + "=" + std::to_string(order[i].first);
    // Draw cost per class over the last window, in ms per frame is not known here: total ms.
    std::vector<std::pair<double, std::string>> cost;
    for (auto& [name, ms] : ghostClassCost()) cost.push_back({ms, name});
    std::sort(cost.rbegin(), cost.rend());
    out += "; draw ms/s:";
    for (size_t i = 0; i < cost.size() && i < 16; i++) {
        char b[64]; snprintf(b, sizeof(b), " %s=%.0f", cost[i].second.c_str(), cost[i].first);
        out += b;
    }
    ghostClassCost().clear();
    {
        MeshDrawStats& ms = meshDrawStats();
        char b[160]; snprintf(b, sizeof(b), "; mesh draws=%llu subdata=%llu uniform sent=%llu skipped=%llu",
            (unsigned long long)ms.draws, (unsigned long long)ms.uploads, (unsigned long long)ms.uniformSends, (unsigned long long)ms.uniformSkips);
        out += b;
        ms = {};
    }
    return out;
}
