#pragma once
#include "net/sound_thread_revision.h"

#include "net/v12_bitstream.h"
#include "net/v12_registry.h"

#include <cstdint>
#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace V12 {

constexpr float DefaultMaxSteeringAngle = 0.785f;

inline float decodeVehicleSteering(float packedYaw,
                                   float maxSteeringAngle = DefaultMaxSteeringAngle) {
    packedYaw = std::clamp(packedYaw, 0.0f, 1.0f);
    return 2.0f * packedYaw * maxSteeringAngle - maxSteeringAngle;
}

struct GhostEntry {
    uint16_t index = 0;
    uint16_t classId = 0;
    const char* className = nullptr;
};

struct PlayerGhostState {
    // WayPoint's three independent masks. Absent fields are not clears.
    std::optional<std::string> waypointName;
    std::optional<int32_t> waypointTeam;
    std::optional<bool> waypointHidden;
    struct ThreadState {
        int sequence = -1;
        int state = 0;
        float timescale = 1.0f;
        float position = 0.0f;
        bool forward = true; // Compatibility view derived from timescale.
        bool atEnd = false;
        bool valid = false;
    };
    struct SoundThreadState {
        int profileId = -1;
        bool playing = false;
        bool valid = false;
        uint32_t revision = 0; // nextSoundThreadRevision() at the last write
    };
    struct MountedImage {
        int datablockId = -1;
        bool loaded = false;
        bool firing = false;
        bool valid = false;
    };
    struct WheelState {
        float angularVelocity = 0.0f;
        float longitudinalDeformation = 0.0f; // WheeledVehicle::Wheel::Dy
        float lateralDeformation = 0.0f;      // WheeledVehicle::Wheel::Dx
        bool valid = false;
    };
    uint16_t datablockId = 0;
    bool hasDatablock = false;
    int targetId = -1;
    bool hasTargetId = false;
    V12Vec3 position{};
    V12Vec3 rotation{};
    V12Vec3 staticScale{1, 1, 1};
    bool hasStaticScale = false;
    float rotationW = 1.0f;
    float health = 100.0f;
    float maxHealth = 100.0f;
    float steeringYaw = 0.0f;
    int damageState = 0;
    // DamageMask: blow-apart flag, damage direction (Torque space) and a
    // per-read revision, so a merged state still shows a fresh damage update.
    bool blowApart = false;
    V12Vec3 damageDir{0.0f, 0.0f, 1.0f};
    uint32_t damageRevision = 0;
    float energy = 100.0f;
    bool hasHealth = false;
    bool hasMaxHealth = false;
    bool hasDamageState = false;
    bool hasEnergy = false;
    bool hasSteering = false;
    int actionAnim = -1;
    int armAction = -1;
    bool hasActionAnim = false;
    uint32_t actionRevision = 0;
    // Object mount, not a ShapeBaseImage slot. A negative parent with
    // hasMount set is an explicit dismount; otherwise leave it unchanged.
    bool hasMount = false;
    int mountParent = -1;
    uint8_t mountNode = 0;
    bool hasArmAction = false;
    bool actionHoldAtEnd = false;
    bool actionAtEnd = false;
    bool actionFirstPerson = false;
    float actionAnimPosition = 0.0f;
    int kills = 0;
    int deaths = 0;
    int score = 0;
    int team = 0;
    bool hasStats = false;
    bool jetting = false;
    bool hasJetting = false;
    bool controlObject = false;
    bool hasControlObject = false;
    bool frozen = false;
    bool hasFrozen = false;
    bool braking = false;
    bool hasBraking = false;
    bool hasVehicleState = false;
    int thrustDirection = 0;
    bool hasThrustDirection = false;
    V12Vec3 linearMomentum{};
    bool hasLinearMomentum = false;
    float headPitch = 0.0f;
    float headYaw = 0.0f;
    bool hasPosition = false;
    bool hasHeadAngles = false;
    bool hasRotation = false;
    bool moving = false;
    bool hasMovement = false; // Player MoveMask, including falling
    bool falling = false;
    float bodyYaw = 0.0f;
    V12Vec3 velocity{};
    bool hasVelocity = false;
    V12Vec3 beamStart{};
    V12Vec3 beamEnd{};
    bool hasBeam = false;
    float barrelPitch = 0.0f;
    float barrelYaw = 0.0f;
    bool hasTurretAim = false;
    ThreadState threads[4]{};
    SoundThreadState soundThreads[4]{};
    MountedImage mountedImages[8]{};
    WheelState wheels[6]{};
    bool cloaked = false;
    bool hasCloak = false;
    float shieldLevel = 0.0f;
    V12Vec3 shieldNormal{0,0,1};
    uint32_t shieldRevision = 0;
    bool hasShield = false;
    float invincibleTime = 0.0f;
    float invincibleSpeed = 0.0f;
    bool hasInvincible = false;
    bool interiorAlarm = false; // InteriorInstance mAlarmState
    bool hasInteriorAlarm = false;
};

struct ProjectileImpact {
    V12Vec3 position{};
    V12Vec3 normal{0, 1, 0};
    uint16_t datablockId = 0;
    bool hasDatablock = false;
    bool endedWithDecal = false;
};

class GhostTracker {
public:
    bool create(uint16_t index, uint16_t classId);
    bool update(uint16_t index);
    bool erase(uint16_t index);
    void clear() { ghosts.clear(); }

    const GhostEntry* get(uint16_t index) const;
    std::vector<GhostEntry> entries() const;
    size_t size() const { return ghosts.size(); }

private:
    std::map<uint16_t, GhostEntry> ghosts;
};

bool readPlayerGhostPayload(V12BitStream& stream, bool initial,
                            const V12Vec3& compressionPoint,
                            PlayerGhostState* state = nullptr);

bool readItemGhostPayload(V12BitStream& stream, bool initial,
                          const V12Vec3& compressionPoint,
                          PlayerGhostState* state = nullptr);

// Reads the verified Tribes 2 build-25034 payload for the supported class.
// Unsupported classes return false without consuming payload bits.
bool readGhostPayload(V12BitStream& stream, uint16_t classId, bool initial,
                      const V12Vec3& compressionPoint,
                      PlayerGhostState* playerState = nullptr,
                      std::vector<ProjectileImpact>* impacts = nullptr);

// Native update payloads are sparse; fold them onto the last full player state.
PlayerGhostState mergePlayerGhostState(const PlayerGhostState& base,
                                       const PlayerGhostState& update);

} // namespace V12
