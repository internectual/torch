#pragma once
#include "net/sound_thread_revision.h"
#include "game/player_prediction.h"
#include "game/shape_lighting.h"
#include "game/weapon_image_state.h"
#include "game/vehicle_jets.h"
#include "game/flare_spikes.h"
#include <array>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <string>
#include <limits>
#include <vector>
#include <map>
#include <functional>
#include <optional>
#include <algorithm>
#include "game/shape_threads.h"
#include <cstdio>
#include <cctype>

#include "core/math.h"
#include "net/v12_datablocks.h"
#include "net/observer_demo_recording.h"
#include "sim/target_name.h"

// ─── Vec3 / Quat helpers ───────────────────────────────────────
struct Vec3 { float x{}, y{}, z{}; };
struct Vec4 { float x{}, y{}, z{}, w{}; };

// ─── BitStream ──────────────────────────────────────────────────
// Bit-level reader, ported from Torque/V12 BitStream (LE, LSB-first)
class BitStream {
public:
    BitStream(const uint8_t* data, size_t size, size_t bitOffset = 0);

    bool     readFlag();
    int      readInt(int bitCount);
    int      readSignedInt(int bitCount);
    float    readFloat(int bitCount);
    float    readSignedFloat(int bitCount);
    int      readRangedU32(int rangeStart, int rangeEnd);
    uint8_t  readU8();
    uint16_t readU16();
    uint32_t readU32();
    int32_t  readS32();
    float    readF32();
    bool     readBool();
    Vec3     readPoint3F();
    Vec3     readNormalVector(int bitCount);
    Vec3     readCompressedPoint(const Vec3& compressionPoint, float scale = 0.01f);
    struct AffineTransform {
        Vec3 position;
        Vec4 rotation; // quaternion
    };
    AffineTransform readAffineTransform(const Vec3& cp = Vec3{});
    int*       readMatrixF(Vec3* outPos = nullptr); // returns elements[16] (internal)
    std::string readString();
    void traceStrings(std::vector<V12BitStream::StringSpan>* trace) { stringTrace = trace; }
    std::string readRawString();
    std::string unpackNetString();
    void setLegacy24834(bool enabled) { legacy24834_ = enabled; }
    bool legacy24834() const { return legacy24834_; }
    int tagBits() const { return legacy24834_ ? 16 : 10; }
    void setStringBufferEnabled(bool en) { stringBufferEnabled = en; if (!en) stringBuffer.clear(); }
    bool stringBufferOn() const { return stringBufferEnabled; }
    const std::string& stringBufferContents() const { return stringBuffer; }
    void restoreStringBuffer(bool enabled, std::string contents) {
        stringBufferEnabled = enabled;
        stringBuffer = std::move(contents);
    }

    int  getCurPos() const { return bitNum; }
    void setCurPos(int pos) {
        if (pos < 0 || pos > maxReadBitNum) { error = true; return; }
        bitNum = pos;
    }
    int  getBytePosition() const { return (bitNum + 7) >> 3; }
    void fail() { error = true; }
    bool isError() const { return error; }
    int  getRemainingBits() const { return maxReadBitNum - bitNum; }
    int  getMaxPos() const { return maxReadBitNum; }
    int  savePos() const { return bitNum; }
    void restorePos(int pos) {
        if (pos < 0 || pos > maxReadBitNum) { error = true; return; }
        bitNum = pos;
        error = false;
    }
    void skipBits(int count) {
        if (count < 0 || count > maxReadBitNum - bitNum) { error = true; return; }
        bitNum += count;
    }
    const uint8_t* getBuffer() const { return data; }
    size_t getBufferSize() const { return dataLen; }

private:
    const uint8_t* data;
    size_t dataLen;
    int bitNum;
    int maxReadBitNum;
    bool error;
    std::string stringBuffer;
    std::vector<V12BitStream::StringSpan>* stringTrace = nullptr;
    bool stringBufferEnabled = false;
    bool legacy24834_ = false;

    struct HuffNode { int pop, index0, index1; };
    struct HuffLeaf { int pop, symbol, numBits, code; };
    static HuffNode s_huffNodes[512];
    static HuffLeaf s_huffLeaves[256];
    static int s_huffNodeCount;
    static bool s_huffBuilt;
    static void buildHuffmanTables();
    std::string readHuffBuffer();
};

// ─── T2 Protocol Constants ──────────────────────────────────────
namespace T2Demo {
    constexpr int MaxGhostCount = 1024;
    constexpr int GhostIdBitSize = 10;
    constexpr int NetEventClassBitSize = 6;
    inline constexpr uint32_t Legacy24834Tag = 0x00300004;
    inline constexpr uint32_t Retail25034Tag = 0x00330004;
    inline constexpr bool isPlaybackTag(uint32_t tag, uint32_t targetTag) {
        return tag == Legacy24834Tag || tag == Retail25034Tag || tag == targetTag;
    }
    constexpr int NetEventClassFirst = 255;
    constexpr int NetEventClassCount = 26;
    inline static const char* NetEventClassNames[NetEventClassCount] __attribute__((unused)) = {
        "CRCChallengeEvent",       // 0
        "CRCChallengeResponseEvent",// 1
        "FogChallengeEvent",       // 2
        "GhostAlwaysObjectEvent",   // 3
        "GhostingMessageEvent",    // 4
        "GravityEvent",            // 5
        "LightningStrikeEvent",    // 6
        "NetStringEvent",          // 7
        "PathManagerEvent",        // 8
        "RemoteCommandEvent",      // 9
        "RemoveClientTargetTypeEvent", // 10
        "ResetClientTargetsEvent", // 11
        "SensorGroupColorEvent",   // 12
        "SetMissionCRCEvent",      // 13
        "SetObjectActiveImageEvent",// 14
        "SetSensorGroupEvent",     // 15
        "SetServerTargetEvent",    // 16
        "Sim2DAudioEvent",         // 17
        "Sim3DAudioEvent",         // 18
        "SimDataBlockEvent",       // 19
        "SimTargetAudioEvent",     // 20
        "SimVoiceStreamEvent",     // 21
        "SimpleMessageEvent",      // 22
        "TargetFreeEvent",         // 23
        "TargetInfoEvent",         // 24
        "TargetToEvent",           // 25
    };
    constexpr int NetObjectClassBitSize = 7;
    constexpr int NetObjectClassFirst = 0;
    constexpr int MaxTriggerKeys = 6;
    constexpr int DataBlockClassFirst = 128;
    constexpr int SimDBEventObjectIdBits = 11;
    constexpr int SimDBEventClassIdBits = 7;
    constexpr int SimDBEventIndexBits = 11;
    constexpr int SimDBEventTotalBits = 12;

    constexpr int BlockTypePacket = 0;
    constexpr int BlockTypeSendPacket = 1;
    constexpr int BlockTypeMove = 2;
    constexpr int BlockTypeInfo = 3;

    // Each Move block is one fixed 32 ms simulation tick; packets between
    // Move blocks belong to the tick they follow. ticksBefore[i] is the number
    // of Move blocks preceding block i (size = block count + 1).
    constexpr double TickSeconds = 0.032;
    inline float playbackTickTime(int tick) { return (float)(tick * TickSeconds); }
    inline int playbackTargetTick(float time) {
        if (!std::isfinite(time) || time <= 0.0f) return 0;
        const double floorTick = std::floor((double)time / TickSeconds);
        if (floorTick >= (double)std::numeric_limits<int>::max())
            return std::numeric_limits<int>::max();
        const int tick = (int)floorTick;
        // A tick timestamp is itself rounded to float. Compare against that
        // exact boundary rather than accepting times within a fixed epsilon.
        return time >= playbackTickTime(tick + 1) ? tick + 1 : tick;
    }
    // Blocks to process to reach `time`: through the Move block that
    // completes the target tick, as a tick-stepped playback would.
    inline int playbackTargetBlock(float time, const std::vector<int>& ticksBefore) {
        if (ticksBefore.size() < 2) return 0;
        const int tick = playbackTargetTick(time);
        const auto it = std::lower_bound(ticksBefore.begin(), ticksBefore.end(), tick);
        return std::min((int)(it - ticksBefore.begin()), (int)ticksBefore.size() - 1);
    }
    inline float playbackBlockTime(int blockIndex, const std::vector<int>& ticksBefore) {
        if (ticksBefore.empty()) return 0.0f;
        const int index = std::clamp(blockIndex, 0, (int)ticksBefore.size() - 1);
        return playbackTickTime(ticksBefore[index]);
    }
    // Live play: the newest generated move ends at `edge`; `moveClock` is the time since it
    // (0..1 tick). Render at edge + moveClock, never backwards and never more than one tick
    // past the edge (a move that failed to queue leaves the edge behind the clock).
    inline float liveRenderTime(float edge, float moveClock, float previous) {
        const float target = edge + std::clamp(moveClock, 0.0f, (float)TickSeconds);
        return std::min(std::max(target, previous), edge + (float)TickSeconds);
    }
    inline float playbackProgress(float time, float totalTime) {
        if (!std::isfinite(time) || !std::isfinite(totalTime) || totalTime <= 0.0f)
            return 0.0f;
        return std::clamp(time / totalTime, 0.0f, 1.0f);
    }

    // A failed replacement remains pending until the asset becomes available.
    // Keeping this state separate from the parser's timeline prevents a
    // missing mission from being mistaken for the successfully loaded scene.
    struct MissionReplacementState {
        std::string loadedMission;
        std::string pendingMission;

        static bool sameMission(const std::string& left, const std::string& right) {
            if (left.size() != right.size()) return false;
            for (size_t i = 0; i < left.size(); ++i)
                if (std::tolower((unsigned char)left[i]) !=
                    std::tolower((unsigned char)right[i])) return false;
            return true;
        }

        bool defer(const std::string& mission) {
            if (mission.empty() || sameMission(mission, loadedMission)) {
                pendingMission.clear();
                return false;
            }
            pendingMission = mission;
            return true;
        }

        bool commit(const std::string& mission) {
            if (mission.empty()) return false;
            if (sameMission(mission, loadedMission) && pendingMission.empty()) return true;
            if (pendingMission.empty() || !sameMission(pendingMission, mission)) return false;
            loadedMission = mission;
            pendingMission.clear();
            return true;
        }
    };

    inline std::string formatPlaybackClock(float time) {
        const int totalSeconds = std::max(0, (int)std::floor(
            std::isfinite(time) ? time : 0.0f));
        const int hours = totalSeconds / 3600;
        const int minutes = (totalSeconds / 60) % 60;
        const int seconds = totalSeconds % 60;
        char text[32];
        if (hours > 0)
            std::snprintf(text, sizeof(text), "%d:%02d:%02d", hours, minutes, seconds);
        else
            std::snprintf(text, sizeof(text), "%02d:%02d", minutes, seconds);
        return text;
    }

    // V12 stores horizontal FOV; the renderer projection takes vertical FOV.
    inline float horizontalFovToVertical(float horizontalDeg, float aspect) {
        return Math::horizontalFovToVertical(horizontalDeg, aspect);
    }

    // Camera::setPosition builds zRot(yaw) * xRot(pitch); its view direction
    // is the transform's local +Y column.
    // Torque view forward (column 1 of rotZ(yaw) * rotX(pitch)); positive
    // pitch looks down.
    inline Vec3 cameraDirectionFromYawPitch(float yaw, float pitch) {
        const float cp = std::cos(pitch);
        return {std::sin(yaw) * cp, std::cos(yaw) * cp, -std::sin(pitch)};
    }
    // Player::updateMove: yaw wraps to [0, 2pi); pitch clamps to the
    // client view limit (t2-mapper MAX_PITCH = 0.494 pi).
    constexpr float PlayerMaxViewPitch = 3.14159265359f * 0.494f;
    // Camera::processTick clamps mRot.x to MaxPitch (1.3962).
    constexpr float CameraMaxViewPitch = 1.3962f;
    constexpr bool canToggleOrbitCamera(bool demoPlayback) { return demoPlayback; }
    constexpr bool shouldUseOrbitCamera(bool demoPlayback, bool orbitEnabled) {
        return demoPlayback && orbitEnabled;
    }
    inline void accumulateViewMove(float& yaw, float& pitch, float moveYaw, float movePitch,
                                   float maxPitch = PlayerMaxViewPitch) {
        constexpr float TwoPi = 6.28318530718f;
        yaw = std::fmod(yaw + moveYaw, TwoPi);
        if (yaw < 0.0f) yaw += TwoPi;
        pitch = std::clamp(pitch + movePitch, -maxPitch, maxPitch);
    }

    // Camera::validateEyePoint: an orbit camera sits (max - min) behind the
    // orbit centre along -forward. A ray out to 2.5x that distance that hits
    // something facing the camera (dot > 0.01) pulls it in to the hit less
    // CameraRadius / dot, clamped to [0, distance]. Returns the distance.
    inline float orbitEyeDistance(float minDist, float maxDist, bool hit, float hitAlong, float dot) {
        constexpr float CameraRadius = 0.05f;
        const float distance = maxDist - minDist;
        if (!hit || !(dot > 0.01f)) return distance;
        return std::clamp(hitAlong - CameraRadius / dot, 0.0f, distance);
    }
    // Camera modes (Camera::readPacketData).
    enum CameraMode { CameraStationary = 0, CameraFreeRotate = 1, CameraFly = 2,
                      CameraOrbitObject = 3, CameraOrbitPoint = 4 };

    // Stable replacement for the V12 CameraShake sine channels. The seed is
    // part of the effect state, so replay and seek produce identical frames.
    inline Vec3 cameraShakeOffset(float elapsed, const Vec3& amplitude,
                                  const Vec3& frequency, const Vec3& phase) {
        constexpr float twoPi = 6.28318530717958647692f;
        return {amplitude.x * std::sin(twoPi * (phase.x + elapsed) * frequency.x),
                amplitude.y * std::sin(twoPi * (phase.y + elapsed) * frequency.y),
                amplitude.z * std::sin(twoPi * (phase.z + elapsed) * frequency.z)};
    }

    // Protocol versions
    constexpr uint32_t ProtocolV24834 = 0x00300004;
    constexpr uint32_t ProtocolV25034 = 0x00330004;

    // Tagged strings
    constexpr int TaggedStringCount = 1024;

    // Deterministic ghost class names for T2 (sorted by strcmp order,
    // matching AbstractClassRep::initialize). Index = classId.
    // Includes base classes + known extensions from the V12 engine.
    // Derived from t2-demo-parser + T2 engine source analysis.
    inline const char* const NetObjectClassNames[] = {
        "AIObjective",              // 0
        "AudioEmitter",             // 1
        "BeaconObject",             // 2
        "BombProjectile",           // 3
        "BombSight",                // 4
        "Camera",                   // 5
        "Debris",                   // 6
        "DecalManager",             // 7
        "ELFProjectile",            // 8
        "EnergyProjectile",         // 9
        "Explosion",                // 10
        "FireballAtmosphere",       // 11
        "FlareProjectile",          // 12
        "FlyingVehicle",            // 13
        "ForceFieldBare",           // 14
        "GameBase",                 // 15
        "GrenadeProjectile",        // 16
        "HoverVehicle",             // 17
        "InteriorInstance",         // 18
        "InteriorSubObject",        // 19
        "Item",                     // 20
        "Lightning",                // 21
        "LinearFlareProjectile",    // 22
        "LinearProjectile",         // 23
        "Marker",                   // 24
        "MirrorSubObject",          // 25
        "MissionArea",              // 26
        "MissionMarker",            // 27
        "ParticleEmissionDummy",    // 28
        "ParticleEmitter",          // 29
        "PhysicalZone",             // 30
        "Player",                   // 31
        "Precipitation",            // 32
        "Projectile",               // 33
        "RepairProjectile",         // 34
        "SceneRoot",                // 35
        "ScopeAlwaysShape",         // 36
        "SeekerProjectile",         // 37
        "ShapeBase",                // 38
        "ShockLanceElectricity",    // 39
        "ShockLanceProjectile",     // 40
        "Shockwave",                // 41
        "ShowTSShape",              // 42
        "SimpleNetObject",          // 43
        "Sky",                      // 44
        "SniperProjectile",         // 45
        "SpawnSphere",              // 46
        "Splash",                   // 47
        "StaticShape",              // 48
        "StationFXPersonal",        // 49
        "StationFXVehicle",         // 50
        "Sun",                      // 51
        "TSStatic",                 // 52
        "TargetProjectile",         // 53
        "TerrainBlock",             // 54
        "TracerProjectile",         // 55
        "Trigger",                  // 56
        "Turret",                   // 57
        "Vehicle",                  // 58
        "VehicleBlocker",           // 59
        "WaterBlock",               // 60
        "WayPoint",                 // 61
        "WheeledVehicle",           // 62
    };
    constexpr int NetObjectClassCount = sizeof(NetObjectClassNames) / sizeof(NetObjectClassNames[0]);
}

// ─── Demo Data Structures ──────────────────────────────────────
struct DemoHeader {
    std::string identString;      // "Tribes2 Recording"
    uint32_t protocolVersion{};
    uint32_t demoLengthMs{};      // total recording duration in ms
    uint32_t initialBlockSize{};
};

struct DemoMove {
    int32_t px, py, pz;
    uint32_t pyaw, ppitch, proll;
    float x, y, z;
    float yaw, pitch, roll;
    uint32_t id;
    uint32_t sendCount;
    bool freeLook;
    bool trigger[6];
};

// Zero is a valid authored camera orientation. Only malformed float payloads
// should be ignored when applying a recorded view direction.
inline bool demoMoveOrientationValid(float yaw, float pitch) {
    return std::isfinite(yaw) && std::isfinite(pitch);
}

struct InfoBlock {
    uint32_t value1;
    float value2;
};

struct DataBlockHeader {
    uint32_t objectId, classId, index, total;
    int dataBitsStart;
};

struct ParsedDataBlock {
    uint32_t classId;
    std::string className;
    uint32_t objectId;
    std::map<std::string, std::string> data; // simple key-value for debug
    V12::DecodedDataBlock decoded;
};

// Move::unpack layout: the connection's queued client moves at record time.
struct QueuedMove {
    uint32_t pyaw{}, ppitch{}, proll{};
    uint32_t px{}, py{}, pz{};
    bool freeLook{};
    bool trigger[6]{};
};

// TargetManager slot state, keyed by target id (not ghost index).
struct DemoTargetState {
    std::string name, skin, skinPref, type;
    // A field whose NetString has not arrived reads empty and waits on that
    // string id (-1: not waiting).
    int pendingName = -1, pendingSkin = -1, pendingSkinPref = -1, pendingType = -1;
    int sensorGroup = -1;
    int renderFlags = 0;
    bool hasRenderFlags = false;
    int dataBlockId = 0;   // TargetInfo::shapeBaseData (0 none)
    uint32_t changes = 0;  // TargetManagerNotify::targetChanged count

    // A TargetInfoEvent string field: tag -1 is not in the update (left
    // unchanged), EmptyTag sets it empty, and an id without its NetString
    // yet clears it until that NetStringEvent arrives.
    static constexpr int EmptyTag = 0x400;
    static constexpr int LegacyEmptyTag = 0x10000;
    static void updateString(const std::map<int, std::string>& netStrings,
                             std::string& value, int& pending, int tag, int emptyTag = EmptyTag) {
        if (tag < 0) return;
        pending = -1;
        if (tag == emptyTag) {
            value.clear();
            return;
        }
        auto it = netStrings.find(tag);
        if (it != netStrings.end()) {
            value = it->second;
        } else {
            value.clear();
            pending = tag;
        }
    }
    // A NetStringEvent: every field waiting on this id takes the string.
    bool resolveString(int id, const std::string& value) {
        bool resolved = false;
        for (auto [field, pending] : {std::pair{&name, &pendingName}, std::pair{&skin, &pendingSkin},
                                      std::pair{&skinPref, &pendingSkinPref}, std::pair{&type, &pendingType}}) {
            if (*pending != id) continue;
            *field = value;
            *pending = -1;
            resolved = true;
        }
        return resolved;
    }
    // A client's own target (server.cs allocClientTarget type).
    bool isClient() const { return TargetNames::isClientType(type); }
    // Render bit 0x2 marks a CTF flag's target; on a client target it marks
    // the flag's carrier instead (CTFGame.cs).
    bool isFlag() const { return hasRenderFlags && (renderFlags & 0x2) != 0 && !isClient(); }
};

struct TargetEntry {
    int targetId{};
    float sensorData{};
    float voiceMapData{};
    std::string name, skin, skinPref, voice, typeDescription;
    int sensorGroup{}, targetData{};
    int dataBlockRef{ -1 };
    float damageLevel{};
};

struct ConnectionProtocolState {
    uint32_t lastSeqRecvdAtSend[32]{};
    uint32_t lastSeqRecvd{}, highestAckedSeq{}, lastSendSeq{};
    uint32_t ackMask{}, connectSequence{}, lastRecvAckAck{};
    bool connectionEstablished{};
};

struct DnetHeader {
    bool gameFlag{};
    int connectSeqBit{}, seqNumber{}, highestAck{};
    int packetType{}, ackByteCount{};
    uint64_t ackMask{};
};

struct GameState {
    uint32_t lastMoveAck{};
    float damageFlash{ -1 };
    float whiteOut{ -1 };
    bool hasDamageFlash{};
    bool hasWhiteOut{};
    bool selfLocked{}, selfHomed{};
    bool seekerTracking{};
    int seekerMode{}, seekerObjectGhostIndex{ -1 };
    Vec3 targetPos;
    Vec3 seekerTrackingPos;
    bool pinged{}, jammed{};
    int controlObjectGhostIndex{ -1 };
    bool controlObjectDirty{};
    float energy{}, rechargeRate{};
    // The connection's compression point after this packet's control
    // section (persists across packets); Updated when the section set it.
    Vec3 compressionPoint;
    bool compressionPointUpdated{};
    std::vector<std::pair<int, int>> targetVisibility;
    float cameraFov{ -1 };
    Vec3 cameraPosition{};
    float cameraPitch{};
    float cameraYaw{};
    bool hasCameraTransform{};
    int cameraMode{ -1 };
    int orbitObjectGhostIndex{ -1 };
    float orbitMinDistance{}, orbitMaxDistance{}, orbitDistance{};
    Vec3 orbitPoint{}; // OrbitPointMode centre
    // Player::readPacketData view: mHead.x (pitch), mHead.z, mRot.z (yaw).
    bool hasControlRotation{};
    float controlHeadX{}, controlHeadZ{}, controlRotZ{};
    // The vehicle the control player pilots (Player::readPacketData), or -1.
    int controlPilotedGhostIndex{ -1 };
    struct VehicleControlUpdate {
        bool present = false;
        int classId = -1;
        Vec3 position{}, linearMomentum{};
        Vec4 rotation{};
        float steeringYaw = 0.0f;
        bool frozen = false;
    } controlVehicle;
    struct TurretControlUpdate {
        bool present = false;
        float activation = 0.0f, phi = 0.0f, theta = 90.0f;
    } controlTurret;
    // The rest of Player::readPacketData, for the recorder's simulation.
    PlayerPrediction::Update controlPlayer;
    int controlJumpDelay{}, controlJumpSurfaceLastContact{};
    bool controlDisableMove{};
};

struct GhostUpdate {
    int index{};
    enum Type { Create, Update, Delete } type{};
    int classId{};
    int updateBitsStart{}, updateBitsEnd{};
};

struct NetEventInfo {
    int classId{};
    bool guaranteed{};
    int sequenceNumber{};
    int dataBitsStart{}, dataBitsEnd{};
    std::string message;    // parsed text for chat/server messages
    std::vector<std::string> arguments; // remote-command arguments, tags expanded
    std::vector<std::string> rawArguments; // as sent (tag templates unexpanded)
    std::vector<bool> taggedArguments;     // which arguments were tags
    std::string eventName;  // class name for display
    int audioProfileId = -1; // for audio events
    bool directAudioProfile = false;
    int targetId = -1;
    Vec3 audioPosition{};
    bool hasAudioPosition = false;
    bool hasTargetInfo = false;
    bool hasTargetFree = false;
    // TargetToEvent: a task target (id, or -1) and position, assigned or
    // potential; the position is the target object's world box centre when
    // the event carries none.
    bool hasTargetTo = false;
    int targetToId = -1;
    bool targetToHasPosition = false;
    Vec3 targetToPosition{};
    bool targetToAssign = false;
    // RemoveClientTargetTypeEvent: the ClientTarget type (-1 when not one).
    int removeClientTargetType = -1;
    // ResetClientTargetsEvent: 0 every client target, 1 the HUD list only.
    int resetClientTargets = -1;
    bool hasMissionCrc = false;
    std::string targetName, targetSkin, targetSkinPreference;
    std::string targetVoice, targetType;
    int targetSensorGroup = -1; // -1: not in this update
    int targetDataBlockId = -2; // -2: not in this update
    int targetRenderFlags = 0;
    bool hasTargetRenderFlags = false;
    float targetVoicePitch = 1.0f;
    uint32_t missionCrc = 0;
    // GravityEvent: the server's Player/Item gravity.
    bool hasGravity = false;
    int lightningSource = -1;
    int lightningTarget = -1;
    float lightningX = 0.0f, lightningY = 0.0f;
    float gravity = 0.0f;
    // GhostingMessageEvent: message (-1 when not one), sequence, ghost count.
    int ghostMessage = -1;
    uint32_t ghostSequence = 0;
    int ghostCount = 0;
    // CRCChallengeEvent: the seed, the sequence the answer repeats, and whether textures are checked too.
    bool hasCrcChallenge = false;
    uint32_t crcSeed = 0, crcSequence = 0;
    bool crcTextures = false;
};

// Stable identity for one audio event occurrence. Block and ordinal distinguish
// legitimate repeated sounds while the payload fields suppress parser repeats.
inline uint64_t demoAudioEventKey(int blockIndex, int eventIndex,
                                  const NetEventInfo& event) {
    uint64_t key = static_cast<uint32_t>(blockIndex);
    key = (key << 16) ^ static_cast<uint16_t>(eventIndex);
    key = (key << 16) ^ static_cast<uint16_t>(event.classId);
    key = (key << 11) ^ static_cast<uint16_t>(event.audioProfileId + 1);
    if (event.hasAudioPosition) {
        key ^= static_cast<uint32_t>(event.audioPosition.x * 16.0f);
        key = (key << 7) ^ static_cast<uint32_t>(event.audioPosition.y * 16.0f);
        key = (key << 7) ^ static_cast<uint32_t>(event.audioPosition.z * 16.0f);
    }
    return key;
}

struct DemoTimedEvent {
    double time{};       // seconds into demo
    std::string text;    // display text
    int type{};          // 0=chat, 1=server, 2=system
    int ghostIndex{-1};  // source ghost (player), -1 if server
};

inline bool demoEventVisibleAt(const DemoTimedEvent& event, float playbackTime) {
    return event.time <= (double)playbackTime;
}

struct PacketData {
    DnetHeader dnetHeader;
    GameState gameState;
    std::vector<NetEventInfo> events;
    std::vector<GhostUpdate> ghosts;
};

struct InitialBlockData {
    std::map<int, std::string> taggedStrings;
    std::vector<DataBlockHeader> dataBlockHeaders;
    int dataBlockCount{};
    std::map<uint32_t, ParsedDataBlock> dataBlocks;
    bool firstPerson{};
    // The control object's view from the initial control packet.
    bool hasControlRotation{};
    float controlYaw{}, controlPitch{};
    std::vector<uint32_t> connectionFields;
    std::vector<uint32_t> stateArray;
    std::vector<QueuedMove> queuedMoves;
    std::vector<std::string> demoValues;
    std::vector<TargetEntry> targetEntries;
    ConnectionProtocolState connectionState;
    float roundTripTime{}, packetLoss{};
    uint32_t notifyCount{}, nextRecvEventSeq{}, ghostingSequence{};
    std::vector<GhostUpdate> initialGhosts;
    std::vector<NetEventInfo> initialEvents;
    int controlObjectGhostIndex{ -1 };
    // The control object's readPacketData sets the first compression point.
    Vec3 initialCompressionPoint{};
    std::string missionName;
    uint32_t missionCRC{};
    bool phase2Valid{};
    std::map<uint32_t, std::string> datablockWeaponShapes; // datablock index → weapon shape path

    // Match and mission metadata parsed from demoValues (matching t2-mapper)
    std::string missionDisplayName;
    std::string missionTypeDisplayName;
    std::string gameClassName;
    std::string serverDisplayName;
    std::string modName;
    std::string recorderName;
    int recorderClientId = -1;
    std::string recordingDate;
};

// ─── HUD State (ported from t2-mapper StreamEngine) ───────────────
struct WeaponsHudState {
    std::map<int, int> slots; // slot index -> ammo (-1 = none/infinite)
    std::map<int, std::string> bitmaps;
    std::map<int, std::string> itemNames;
    std::map<int, int> inventorySlots; // HUD slot ID -> Player.weaponSlot index
    // Order item slots were added by the server; this follows the player's
    // weaponSlot[] order rather than the HUD's fixed weapon-type indices.
    std::vector<int> slotOrder;
    std::string backgroundBitmap;
    std::string highlightBitmap;
    std::string infiniteAmmoBitmap;
    int activeIndex = -1;
};

struct BackpackHudState {
    int packIndex = -1;
    bool active = false;
    std::string text;
    std::string bitmap;
};

struct InventoryHudState {
    std::map<int, int> slots; // item id -> amount
    std::vector<int> slotOrder; // visible slots retain the client's insertion order
    std::map<int, std::string> bitmaps;
    std::string backgroundBitmap;
    std::string highlightBitmap;
    std::string infiniteAmountBitmap;
    int activeIndex = -1;
};

struct VehicleHudState {
    bool dashboardVisible = false;
    int activeWeapon = -1;
    std::string vehicleType;
    int node = -1;
};

struct AmmoHudState {
    int count = -1;
};

struct PathManagerRecord {
    uint32_t field0{}, field1{}, field2{}, auxField{};
};

struct PathManagerEntry {
    uint32_t entryId{};
    std::vector<PathManagerRecord> records;
};

// ─── Ghost Tracker ──────────────────────────────────────────────
struct DTSShape; // forward decl

struct GhostEntry {
    uint64_t lifetime = 0; // presentation identity, not the reusable wire slot
    struct {
        std::string name;
        int32_t team = 0;
        bool hidden = false;
    } waypoint;
    struct ThreadState {
        int sequence = -1;
        int state = 0;
        float timescale = 1.0f;
        float position = 0.0f;
        bool forward = true;
        bool atEnd = false;
        bool valid = false;
    };
    struct SoundThreadState {
        int profileId = -1;
        bool playing = false;
        bool valid = false;
        uint32_t revision = 0; // nextSoundThreadRevision() at the last write
    };
    int classId{};
    std::string className;
    Vec3 position{};
    bool hasPosition{};
    Vec3 velocity{};
    Vec3 linearMomentum{};
    Vec3 renderPos{};
    Vec4 rotation{};
    Vec3 cameraEuler{};
    Vec4 renderRotation{};
    bool hasRotation{};
    Vec3 staticScale{1, 1, 1};
    bool hasCameraEuler{};
    bool hasVelocity{};
    bool hasSteering{};
    bool frozen{};
    Vec3 beamStart{};
    Vec3 beamEnd{};
    bool hasBeam{};
    bool beamTruncated{};
    bool hasLinearMomentum{};
    int datablockId = -1;
    bool hasDatablock = false;
    Vec3 projectileScale{1.0f, 1.0f, 1.0f};
    bool hasProjectileScale = false;
    std::string skinName;
    std::string shapePath;
    DTSShape* shape{};
    int renderedDatablockId = -1;
    std::string renderedSkinName;
    std::string renderedShapeRef;
    Vec3 prevPosition{};
    float animTime{};
    float threadAnimTime{};
    bool isMoving{};
    float moveYaw{};
    bool hasRendered{};
    bool skinApplied{};
    float health{100.0f};
    float maxHealth{100.0f};
    float steeringYaw{};
    int damageState = 0; // 0 enabled, 1 disabled, 2 destroyed
    // DamageMask's blow-apart flag and damage direction (Torque space).
    bool blowApart{};
    Vec3 damageDir{0, 0, 1};
    uint32_t damageRevision{}; // live: the last DamageMask read applied
    float energy{100.0f};
    // ShapeBase::mRechargeRate as the control object's packet data sets it
    // (zero for other ghosts: the datablock's rate is not networked).
    float rechargeRate = 0.0f;
    // PhysicalZone::unpackUpdate: the polyhedron (object space), its
    // transform and scale, and the velocity modifier players meet at its
    // faces.
    struct PhysicalZoneState {
        bool valid = false, active = true;
        float transform[16]{};
        Vec3 scale{1, 1, 1};
        std::vector<Vec3> points;
        std::vector<std::array<float, 4>> planes;
        float velocityMod = 1.0f, gravityMod = 1.0f;
        Vec3 appliedForce{};
    } physicalZone;
    std::string playerName;
    int teamId{-1};
    int sensorGroup{-1};
    std::string targetType;
    int beaconType = -1; // BeaconObject: enemy, friend, vehicle
    int targetRenderFlags = 0;
    bool isFlag = false;
    int flagTeamId = 0;
    // GameBase TargetMask: this object's TargetManager slot, or -1.
    int targetId = -1;
    // Projectile has exploded; it stays hidden until the ghost is deleted.
    bool exploded = false;
    // Item InitialUpdateMask mStatic (flags at home, placed items).
    bool itemStatic = false;
    // Player MoveMask (or, for the control player, Player::readPacketData):
    // the latest authoritative state and a count of such updates; and the
    // client's Player::processTick simulation from it.
    PlayerPrediction::Update playerUpdate;
    int playerUpdates = 0;
    int predictionUpdate = -1;
    PlayerPrediction::State prediction;
    // TSShapeInstance trigger state of the drawn player animation.
    const void* footClip = nullptr;
    float footPhase = 0.0f;
    uint32_t footState = 0;
    // Item PositionMask: the server's position, velocity and rest state, and
    // a count of such updates so the client simulation restarts from each.
    Vec3 itemVelocity{};
    bool itemAtRest = true, itemWarp = false;
    int itemPositionUpdates = 0;
    // The client's Item::processTick simulation (Torque space).
    int itemSimUpdate = -1;
    Vec3 itemSimPos{}, itemSimPrevPos{}, itemSimVel{};
    bool itemSimAtRest = true;
    float itemSimTime = 0.0f;
    // SceneObject ghosts (TerrainBlock, InteriorInstance, TSStatic, Sky, Sun,
    // WaterBlock, MissionArea): their fields in mission-file form.
    std::vector<std::pair<std::string, std::string>> sceneProps;
    // ForceFieldBare StateChangeMask: 0 Open, 1 Opening, 2 Closing, 3 Closed,
    // the fade position (ms) and a count of such updates.
    int forceFieldState = 3;
    uint32_t forceFieldPosition = 0;
    int forceFieldStateUpdates = 0;
    // InteriorInstance mAlarmState (InitMask and AlarmMask updates).
    bool interiorAlarm = false;
    std::string shapeName; // from datablock
    int linkSourceGhost = -1;
    int linkTargetGhost = -1;
    int linkSourceSlot = -1;
    ThreadState threads[4]{};
    SoundThreadState soundThreads[4]{};

    // Mounted image (weapon) slots
    struct MountedImage {
        int16_t datablockId = -1;
        int mountPoint = 0;
        std::string shapePath;
        bool loaded = false;
        bool isFiring = false;
        // Networked image conditions (ShapeBase ImageMask).
        bool triggerDown = false, ammo = false, wet = false, target = false;
        int fireCount = 0;
        bool forceFire = false; // initial update's firing bit
        bool initialMount = false; // datablock arrived in the ghost's initial update: no entry sound
        // Client-side state machine, rebuilt when the datablock changes.
        WeaponImage::Animation animation;
        int16_t animationDatablock = -1;
    };
    struct WheelState {
        float angularVelocity = 0.0f;
        float longitudinalDeformation = 0.0f; // WheeledVehicle::Wheel::Dy
        float lateralDeformation = 0.0f;      // WheeledVehicle::Wheel::Dx
        bool valid = false;
    };
    MountedImage mountedImages[8]{};
    WheelState wheels[6]{};
    float wheelRotation[6]{};
    float wheelSupportExtension[6]{1, 1, 1, 1, 1, 1};
    float wheelSupportTimer = 0.0f;
    int wheelSupportDatablockId = -1;
    std::string wheelSupportShapeFile;
    float wheelSupportTireRadius = -1.0f;
    Vec3 wheelSupportPosition{};
    Vec4 wheelSupportRotation{0,0,0,1};
    uint8_t wheelSupportMask = 0;
    bool wheelSupportSampled = false;

    // Turret barrel aiming
    float barrelPitch = 0.0f;
    float barrelYaw = 0.0f;
    bool hasTurretAim = false;
    // Client-side timing of the four shape threads (ShapeThreads::timeAt).
    ShapeThreads::Clock threadClocks[4];
    // Turret::unpackUpdate: phi and theta normalized to [0, 1], activation.
    float turretPhi = 0.0f, turretTheta = 0.0f, turretActivation = 0.0f;

    // Cloak state
    bool cloaked = false;
    bool hasCloak = false;

    // Shield state
    float shieldLevel = 0.0f;  // 0-1 normalized shield strength
    Vec3 shieldNormal{0,0,1};
    uint32_t shieldRevision = 0;
    bool hasShield = false;
    float invincibleTime = 0.0f, invincibleSpeed = 0.0f;
    uint32_t invincibleRevision = 0;
    bool hasInvincible = false;

    // Head rotation (aim direction)
    float headPitch = 0.0f;
    float headYaw = 0.0f;
    // Player ActionMask: the server's action index (deaths, taunts, etc.).
    int actionAnim = -1;
    int armAction = -1; // arm thread action index; -1 uses "look"
    bool actionHoldAtEnd = false, actionAtEnd = false;
    bool actionFirstPerson = false; // the action animates the spine in first person
    float actionAnimPos = 0.0f;
    float actionTime = 0.0f; // replay or live time the action update arrived
    uint32_t liveActionRevision = 0;
    uint32_t liveDismountRevision = 0;
    bool liveHasMove = false;
    float liveNextContactProbe = 0.0f;
    float liveLastContact = -1.0f;
    // Player MoveMask state, in Torque world space.
    bool falling = false, jetting = false;
    // Turret CapacitorEnergy (0..1), or -1 before the turret sends it.
    float capacitor = -1.0f;
    Vec3 torqueVelocity{};
    float bodyYaw = 0.0f;
    // ShapeBase MountedMask: object this ghost is mounted on, or -1.
    int mountObject = -1;
    int mountNode = 0;        // parent mount point (ShapeBase::mountObject)
    // CloakMask fade (ShapeBase mFadeVal): a timed fade in or out, or a
    // fixed visible/invisible value.
    bool fading = false, fadeOut = false, fadeFresh = false;
    float fadeTime = 0.0f, fadeVal = 1.0f, fadeStart = 0.0f;
    // Client-derived movement animation, updated on simulation ticks.
    int contactTimer = 0;
    int moveAction = 0;
    float moveTimeScale = 1.0f;
    float moveStartTime = 0.0f;
    bool moveAnimValid = false;
    // Render-side shape lighting probe state.
    ShapeLighting::State shapeLight;
    // Jet flare thread position in [0, 1] (Player::processTick).
    float jetFlarePosition = 0.0f;
    float liveHeat = 0.0f; // advanced with the live ghost, not by a HUD control
    // Vehicle jets: the networked jetting flag and thrust direction, and the
    // client's back/bottom Activate/Maintain thread state.
    float spawnTime = -1.0f; // demo time this ghost first rendered
    float cloakLevel = 0.0f;  // ShapeBase mCloakLevel, 0 -> 1 over 0.5 s
    // Player action transitions (Player::setActionThread, 0.25 s): the last
    // rendered sequence and time, and the frozen outgoing pose.
    int animLastIndex = -1;
    float animLastTime = 0.0f;
    int animPrevIndex = -1;
    float animPrevTime = 0.0f, animChangedAt = -1.0f;
    // getRenderMuzzlePoint/Vector per image slot from the last render (Y-up
    // world): the image's Muzzlepoint node and its native +Y axis.
    Point3F muzzlePos[8]{}, muzzleDir[8]{};
    bool hasMuzzle[8]{};
    // Image lights per slot: the datablock the slot's clock belongs to, when
    // it was mounted, the last seen fire count and the last shot's time.
    int16_t imageLightDatablock[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
    float imageLightMountAt[8]{};
    int imageLightFireCount[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
    float imageLightFireAt[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
    // The last render transform (model x upOrientation), for beam raycasts.
    MatrixF renderModel;
    bool hasRenderModel = false;
    // RepairProjectile::advanceTime endpoint: snaps to the first hit, then
    // chases later hits at 2*dt, keeping the last one on a miss.
    Point3F repairCurrent{}, repairDesired{};
    bool repairHasHit = false;
    int repairTarget = -1;
    float repairLastTime = -1.0f;
    // Energy bolt motion blur: recent render positions (Y-up) and times.
    std::vector<std::pair<Point3F, float>> blurTail;
    // LinearProjectile initial state (Torque space) and the client segment:
    // velocity and the flight time until the first world hit or lifetime.
    Vec3 linearStart{}, linearDir{}, linearExcess{};
    int linearCurrTick = 0;
    bool hasLinearFlight = false, linearSegmentValid = false;
    Vec3 linearVelocity{};
    float linearEndTime = 0.0f;
    // GrenadeProjectile family: the latest transmitted state (Torque) and the
    // client flight (Y-up) stepped per 32 ms tick from it.
    Vec3 ballisticSentPos{}, ballisticSentVel{};
    int ballisticCurrTick = 0;
    bool hasBallistic = false, ballisticFresh = false, ballisticStopped = false;
    bool ballisticCoast = false; // seekers: no gravity, stop on any contact
    // ShockLanceProjectile: pinned on a hit object; lightning regeneration.
    bool beamHit = false, shockFresh = false;
    float shockRegenTimer = 0.0f, shockLastTime = -1.0f;
    std::vector<Point3F> shockBolts[2]; // bolt-local points along +X
    std::vector<FlareSpikes::Spike> flareSpikes; // LinearFlareProjectile
    // ballisticPos is the state one tick ahead at ballisticTime; ballisticPrevPos the tick
    // before it, so the shell draws between them (Projectile::interpolateTick).
    // The client exploded this flight itself (segment end / armed contact), as
    // LinearProjectile and GrenadeProjectile do; the server's explosion is then not replayed.
    bool clientExploded = false;
    bool linearEndsInHit = false;                 // the segment was cut by a world hit
    Point3F linearEndPoint{}, linearEndNormal{0, 1, 0}; // Y-up
    Point3F ballisticContactNormal{0, 1, 0};            // Y-up, the armed contact
    Point3F ballisticPos{}, ballisticVel{}, ballisticPrevPos{};
    float ballisticTime = 0.0f;
    int ballisticAgeTicks = 0;
    bool vehicleJetting = false;
    int thrustDirection = VehicleJets::ThrustForward;
    VehicleJets::Direction jetBack, jetBottom;
};

class GhostTracker {
public:
    bool hasGhost(int index) const;
    const GhostEntry* getGhost(int index) const;
    GhostEntry* getMutableGhost(int index);
    void createGhost(int index, int classId, const std::string& className);
    void deleteGhost(int index);
    void clear();
    int size() const;
    std::vector<int> getAllIndices() const;
private:
    std::map<int, GhostEntry> ghosts;
    uint64_t nextLifetime = 1;
};

// ─── DemoBlock ──────────────────────────────────────────────────
struct DemoBlock {
    int index{};
    int type{};
    int size{};
    std::vector<uint8_t> data;
};

struct DemoPlayerInfo {
    std::string name, skin;
    int teamId{-1};
    float damage{0};
    int clientId{-1}; // ClientManager id used by score and roster callbacks.
    int targetId{-1}; // GameBase TargetManager slot used by player ghosts.
    std::optional<int> score;
    int ping{0};
    int packetLoss{0};
};

struct DemoPendingExplosion {
    Vec3 position;
    Vec3 normal{0, 1, 0};
    float time{};
    int projectileDataBlockId = -1;
    bool endedWithDecal = false;
    // The client already exploded this projectile where its own flight ended.
    bool alreadyShown = false;
};

// ShapeBase::unpackUpdate: an object already in the scene blows up when it
// becomes Destroyed or its blow-apart flag is set (ShapeBase::blowUp).
struct DemoPendingBlowUp {
    int ghostIndex = -1;
    Vec3 normal{0, 0, 1};
};

// The recorder's client move queue (GameConnection mFirstMoveIndex /
// mLastMoveAck). Playback's collectMove (Tribes2.exe 0x00601ca0) stops
// admitting moves once more than MaxMoveQueueSize + 1 are unacknowledged;
// relay/observer recordings whose inputs never reached the server exceed
// that, and the recorded input history is then unusable.
struct RecordedMoveQueue {
    static constexpr uint32_t MaxPending = 46; // GameConnection::MaxMoveQueueSize + 1
    // GameConnection's client move list: moves firstMoveIndex..nextMoveId,
    // the server's ack, and the next move the control object processes.
    std::vector<PlayerPrediction::Move> moves;
    uint32_t firstMoveIndex{}, lastMoveAck{}, lastClientMove{}, nextMoveId{};
    bool available{true};
    // The start block's move list, already processed by the client.
    void reset(uint32_t firstMoveIndexIn, std::vector<PlayerPrediction::Move> queued) {
        moves = std::move(queued);
        firstMoveIndex = lastMoveAck = firstMoveIndexIn;
        nextMoveId = lastClientMove = firstMoveIndexIn + (uint32_t)moves.size();
        available = true;
        validate(0);
    }
    // GameConnection::readPacket: acknowledged moves leave the list.
    void acknowledge(uint32_t ack) {
        lastMoveAck = std::max(lastMoveAck, ack);
        if (lastMoveAck < firstMoveIndex) lastMoveAck = firstMoveIndex;
        if (lastMoveAck > lastClientMove) lastClientMove = lastMoveAck;
        nextMoveId = std::max(nextMoveId, lastMoveAck);
        const uint32_t drop = std::min<uint32_t>(lastMoveAck - firstMoveIndex, (uint32_t)moves.size());
        moves.erase(moves.begin(), moves.begin() + drop);
        firstMoveIndex = lastMoveAck;
    }
    // A control object update: the client replays its unacknowledged moves.
    void controlObjectUpdated() { lastClientMove = lastMoveAck; }
    void validate(uint32_t incoming) {
        if (available && nextMoveId + incoming - lastMoveAck > MaxPending) available = false;
    }
    // A recorded Move block (GameConnection::collectMove): true when the
    // move is admitted to the list.
    bool admit(const PlayerPrediction::Move& move) {
        validate(1);
        if (!available) return false;
        if (nextMoveId - firstMoveIndex == moves.size()) moves.push_back(move);
        ++nextMoveId;
        return true;
    }
    // GameConnection::getMoveList: the moves the control object processes
    // this tick (clearMoves then marks them processed).
    std::vector<PlayerPrediction::Move> takeClientMoves() {
        std::vector<PlayerPrediction::Move> out;
        const uint32_t from = std::max(lastClientMove, firstMoveIndex) - firstMoveIndex;
        if (from < moves.size()) out.assign(moves.begin() + from, moves.end());
        lastClientMove = nextMoveId;
        return out;
    }
};

// Read-only commander markers from the recording, not actionable client
// tasks. Keep their state with the parser so seeking restores their lifetime.
struct RecordedCommandMarker {
    static constexpr double OfferLifetime = 2.0; // stock HUD target timeout
    double receivedAt{};
    int targetId = -1;
    bool assigned = false;
    bool hasPosition = false;
    Vec3 position{};
    std::string text;

    bool visibleAt(double seconds) const {
        return hasPosition && receivedAt <= seconds &&
            (assigned || seconds <= receivedAt + OfferLifetime);
    }
};

struct RecordedCommandHud {
    std::string pendingDescription;
    std::vector<RecordedCommandMarker> markers;
};

struct DemoParserSnapshot {
    size_t blockStreamOffset{};
    int blockCount{-1};
    int blockCursor{};
    int ghostResets{};
    GhostTracker ghostTracker;
    Vec3 compressionPoint{};
    uint32_t lastSeqRecvdAtSend[32]{};
    uint32_t lastSeqRecvd{}, highestAckedSeq{}, lastSendSeq{};
    uint32_t recvAckMask{}, connectSequence{}, lastRecvAckAck{};
    bool connectionEstablished{};
    uint32_t nextRecvEventSeq{};
    uint32_t packetsParsed{};
    std::string parseFault;
    uint32_t packetsDroppedAfterFault{};
    std::vector<std::pair<int, std::string>> missionChanges;
    std::vector<std::pair<int, uint32_t>> missionCrcChanges;
    std::map<int, std::string> taggedStrings;
    uint32_t currentMissionCrc{};
    std::string currentMission;
    int nextChangeIdx{};
    std::vector<DemoTimedEvent> eventLog;
    RecordedCommandHud commandHud;
    std::optional<double> clockAnchor;
    std::vector<DemoPlayerInfo> playerInfo;
    std::map<std::string, std::string> skinToPlayer;
    std::map<int, DemoTargetState> targets;
    std::array<uint32_t, 16> targetVisible{};
    int clientSensorGroup = 0;
    bool clientSensorGroupKnown = false;
    uint32_t defaultSensorColor = 0xff0000ffu;
    std::map<std::pair<int, uint32_t>, uint32_t> sensorGroupColors;
    WeaponsHudState weaponsHud;
    BackpackHudState backpackHud;
    InventoryHudState inventoryHud;
    VehicleHudState vehicleHud;
    AmmoHudState ammoHud;
    std::vector<DemoPendingExplosion> pendingExplosions;
    std::vector<DemoPendingBlowUp> pendingBlowUps;
    RecordedMoveQueue moveQueue;
};

// ─── DemoParser ─────────────────────────────────────────────────
class DemoParser {
public:
    DemoParser();
    ~DemoParser();

    bool load(const uint8_t* buffer, size_t size);
    bool loadData(const uint8_t* buffer, size_t size);
    bool loadFile(const char* path);

    const DemoHeader& getHeader() const { return header; }
    const InitialBlockData& getInitialBlock() const { return initialBlock; }
    const GhostTracker& getGhostTracker() const { return ghostTracker; }
    const std::map<int, DemoTargetState>& getTargets() const { return targets_; }
    // The client's sensor group (SetSensorGroupEvent).
    int clientSensorGroup() const { return clientSensorGroup_; }
    // The recorded control Player can identify the group before the demo
    // has delivered its first explicit sensor-group update.
    int commanderSensorGroup(int controlGhostIndex) const;
    // TargetManager::getSensorGroupColor(viewer, target) as RGBA bytes:
    // SensorInfo::smDefaultColor (255, 0, 0, 255) until the server sets it.
    uint32_t sensorGroupColor(int viewer, int target) const {
        if (target < 0 || target >= 32) return defaultSensorColor_;
        auto it = sensorGroupColors_.find({viewer, uint32_t(1) << target});
        return it == sensorGroupColors_.end() ? defaultSensorColor_ : it->second;
    }
    // Slot-modulated objectives use the native target manager palette, including
    // its recorded default for intentionally sparse enemy entries. Legacy
    // recordings have no opening palette; only an explicit update is proof.
    std::optional<uint32_t> objectiveSensorGroupColor(int viewer, int target) const {
        if (viewer < 0 || viewer >= 32 || target < 0 || target >= 32) return std::nullopt;
        auto it = sensorGroupColors_.find({viewer, uint32_t(1) << target});
        if (it != sensorGroupColors_.end()) return it->second;
        if (header.protocolVersion == T2Demo::Legacy24834Tag) return std::nullopt;
        return defaultSensorColor_;
    }
    // TargetInfo::VisibleToSensor of a client target.
    bool isTargetVisibleToSensor(int targetId) const {
        return targetId >= 0 && targetId < 512 && (targetVisible_[targetId >> 5] >> (targetId & 31) & 1u) != 0;
    }
    GhostTracker& getMutableGhostTracker() { return ghostTracker; }

    int getBlockCount();
    int getMoveBlockCount() const;
    // Move ticks preceding each block; size getBlockCount() + 1.
    const std::vector<int>& getMoveTicksBefore();
    // Playback chooses timestamps recorded by 24834 and Move ticks for
    // 25034/live play. A cursor denotes the number of consumed blocks.
    float playbackCursorTime(int cursor);
    float playbackEventTime(int index);
    int playbackCursorAt(float seconds);
    uint32_t getPacketsParsed() const { return packetsParsed; }
    // First packet parse fault. Once set, later packets are dropped until
    // reset() or restoring a snapshot taken before the fault.
    const std::string& getParseFault() const { return parseFault_; }
    uint32_t getPacketsDroppedAfterFault() const { return packetsDroppedAfterFault_; }
    float getRoundTripTime() const { return initialBlock.roundTripTime; }
    float getPacketLoss() const { return initialBlock.packetLoss; }
    int getBlockCursor() const { return blockCursor_; }
    // EndGhosting messages seen: each starts a new mission's ghost set.
    int getGhostResets() const { return ghostResets_; }

    DemoBlock* nextBlock();
    // A live stream is a recording being made: blocks are appended as the
    // connection produces them (server packets, move ticks, sends).
    // A live connection's stream; connectSequence as the connection has it.
    void beginLiveStream(uint32_t connectSequence = 0);
    void setFaultDumpRoot(const std::string& root) { faultDumpRoot_ = root; }
    static int replayPacketFault(const std::string& directory);
    void appendLiveBlock(int type, const uint8_t* data, size_t size);
    bool isLiveStream() const { return live_; }
    // Log prefix: the reader decodes both recordings and live connections.
    const char* logTag() const { return live_ ? "Net" : "Demo"; }
    V12::ObserverDemoRecording& liveRecorder() { return liveRecorder_; }
    // SimDataBlockEvent::process on a live client: each datablock received
    // (its index and the total), for clientReceivedDataBlock.
    std::function<void(uint32_t index, uint32_t total)> onSimDataBlock;
    void setLiveRecordingView(bool firstPerson, float fov) {
        liveRecordingFirstPerson_ = firstPerson;
        liveRecordingFov_ = fov;
    }
    void reset();
    void resetMissionState();
    int processBlocks(int count);
    bool seekToBlock(int blockIndex);

    // Convenience: parse all blocks into memory
    bool parseFull(std::vector<DemoBlock>& outBlocks);
    DemoParserSnapshot captureSnapshot() const;
    bool restoreSnapshot(const DemoParserSnapshot& snapshot);

    // Cross-map mission tracking: scan block stream for .mis paths
    void scanMissionChanges();
    const std::string& currentMission() const { return currentMission_; }
    uint32_t currentMissionCrc() const { return currentMissionCrc_; }
    void setCurrentBlock(int blockIndex);

    // Demo event log
    const RecordedCommandHud& commandHud() const { return commandHud_; }
    std::optional<double> clockAnchor() const { return clockAnchor_; }
    const std::vector<DemoTimedEvent>& getEventLog() const { return eventLog_; }
    void clearEventLog() { eventLog_.clear(); }

    // Scoreboard data (player names, scores)
    using PlayerInfo = DemoPlayerInfo;
    const std::vector<PlayerInfo>& getPlayerInfo() const { return playerInfo_; }
    // Scope is an independent ghost lifetime, not roster membership.
    int scopedPlayerGhost(const PlayerInfo& player, int preferredGhost = -1) const;
    const std::string& getPlayerNameForSkin(const std::string& skin) const;

    // HUD state (ported from t2-mapper StreamEngine)
    const WeaponsHudState& getWeaponsHud() const { return weaponsHud_; }
    const BackpackHudState& getBackpackHud() const { return backpackHud_; }
    const InventoryHudState& getInventoryHud() const { return inventoryHud_; }
    const VehicleHudState& getVehicleHud() const { return vehicleHud_; }
    const AmmoHudState& getAmmoHud() const { return ammoHud_; }
    RecordedMoveQueue& moveQueue() { return moveQueue_; }
    const std::map<std::pair<int, uint32_t>, uint32_t>& getSensorGroupColors() const {
        return sensorGroupColors_;
    }
    void handleHudRemoteCommand(const std::string& funcName, const std::vector<std::string>& args);
    void resetHudState();
    void extractMissionInfo();

private:
    const uint8_t* buf{};
    size_t bufSize{};
    size_t offset{};
    bool ownsBuffer{};

    DemoHeader header;
    InitialBlockData initialBlock;
    GhostTracker ghostTracker;
    GhostTracker ibGhostTracker; // tracker used during initial block parsing

    // Decompressed block stream
    uint8_t* decompressed{};
    bool live_ = false;
    std::string faultDumpRoot_;
    void dumpPacketFault(const char* stage, int blockIndex) const;
    bool liveRecordingFirstPerson_ = true;
    float liveRecordingFov_ = 90.f;
    V12::ObserverDemoRecording liveRecorder_{};
    unsigned liveRecordingNextEvent_ = 0;
    // Guaranteed events that arrived ahead of a lost packet's (by sequence
    // number mod 128), counted when the gap fills.
    std::array<bool, 128> liveRecordingAhead_{};
    size_t decompressedSize{};
    int blockStreamOffset{};
    int blockCount_{ -1 };
    int blockCursor_{};
    int ghostResets_{};
    // Packet sequence of each ghost index's last create, delete and the last reset (parse-fault trace).
    int ghostCreatedSeq_[1024]{}, ghostDeletedSeq_[1024]{}, ghostResetSeq_{-1};
    int packetsSeen_{};

    // Mission change tracking
    std::vector<std::pair<int, std::string>> missionChanges_;
    std::vector<std::pair<int, uint32_t>> missionCrcChanges_;
    std::string currentMission_;
    uint32_t currentMissionCrc_{};
    int nextChangeIdx_{};
    int parsingBlockIndex_{-1};

    // Demo event log
    std::vector<DemoTimedEvent> eventLog_;
    RecordedCommandHud commandHud_;
    std::optional<double> initialClockAnchor_, clockAnchor_;
    void applyRecordedCommandHud(const PacketData& packet, double seconds);

    // Scoreboard data
    std::vector<PlayerInfo> playerInfo_;
    std::map<int, std::string> initialTaggedStrings_;
    std::vector<PlayerInfo> initialPlayerInfo_;
    std::map<std::string, std::string> skinToPlayer_; // skinName → playerName

    // HUD state
    WeaponsHudState weaponsHud_;
    BackpackHudState backpackHud_;
    InventoryHudState inventoryHud_;
    VehicleHudState vehicleHud_;
    AmmoHudState ammoHud_;
    RecordedMoveQueue moveQueue_;
    // HUD state saved in the demo values at record start (recordings.cs
    // saveDemoSettings); every HUD reset starts from it.
    WeaponsHudState initialWeaponsHud_;
    BackpackHudState initialBackpackHud_;
    InventoryHudState initialInventoryHud_;
    AmmoHudState initialAmmoHud_;
    std::map<std::pair<int, uint32_t>, uint32_t> sensorGroupColors_, initialSensorGroupColors_;
    uint32_t defaultSensorColor_ = 0xff0000ffu;
    uint32_t initialDefaultSensorColor_ = 0xff0000ffu;
    int initialClientSensorGroup_ = 0;
    bool initialClientSensorGroupKnown_ = false;

    // Packet parser state
    Vec3 compressionPoint;
    uint32_t lastSeqRecvdAtSend[32]{};
    uint32_t lastSeqRecvd{}, highestAckedSeq{}, lastSendSeq{};
    uint32_t recvAckMask{}, connectSequence{}, lastRecvAckAck{};
    bool connectionEstablished{};
    uint32_t nextRecvEventSeq{};
    std::map<int, DemoTargetState> targets_, initialTargets_;
    // TargetInfo::VisibleToSensor per client target, as the game state's
    // toggle words flip it.
    std::array<uint32_t, 16> targetVisible_{};
    int clientSensorGroup_ = 0;
    bool clientSensorGroupKnown_ = false;
    void seedDemoSensorGroup(const GhostEntry* control);
    void applyTarget(GhostEntry& ghost) const;
    // TargetManagerNotify::targetChanged: the target's ghosts and roster
    // entry follow its new info.
    void targetChanged(int targetId);
    void syncTargetPlayer(int targetId);
    void applyRecordedRosterCommand(const std::vector<std::string>& args);
    std::vector<int> moveTicksBefore_;
    std::vector<uint32_t> legacyBlockTimesMs_;
    uint32_t packetsParsed{};
    std::string parseFault_;
    uint32_t packetsDroppedAfterFault_{};

    // ─── Internal parsing methods ───
    void readHeader();
    bool readInitialBlock(const uint8_t* data, size_t size, uint32_t protocolVersion);
    void readTaggedStrings(BitStream& bs);
    bool readDataBlocks(BitStream& bs);
    // SimDataBlockEvent::unpack: process flag, header, packData payload.
    bool readSimDataBlockEvent(BitStream& bs);
    QueuedMove readQueuedMove(BitStream& bs);
    std::vector<std::string> readDemoValues(BitStream& bs);
    void readComplexTargetManager(BitStream& bs);
    void readSimpleTargetManager(BitStream& bs);
    void readConnectionProtocol(BitStream& bs);
    std::vector<PathManagerEntry> readPathManager(BitStream& bs);
    void readEventStartBlock(BitStream& bs);
    bool readGhostStartBlock(BitStream& bs, bool useIBTracker);
    InfoBlock readInfoBlock(const uint8_t* data, size_t size);

    // Packet parsing
    DnetHeader readDnetHeader(BitStream& bs);
    GameState readGameState(BitStream& bs);
    void readEvents(BitStream& bs, std::vector<NetEventInfo>& outEvents, const Vec3& compressionPoint);
    bool readEventPayload(BitStream& bs, NetEventInfo& ev, const Vec3& compressionPoint,
                          bool applyEffects);
    void readGhosts(BitStream& bs, std::vector<GhostUpdate>& outGhosts, int seqNumber,
                    const Vec3* compressionPoint = nullptr,
                    std::vector<V12::ObserverDemoRecording::GhostRecord>* lifetime = nullptr);

    // Apply protocol header
    bool applyProtocolHeader(const DnetHeader& dnet, bool& dispatchData);

    // Audio profile mapping
    static std::vector<std::string> s_audioProfilePaths;
    static std::string soundPathForProfile(int profileId);
    static void scanAudioProfiles();

public:
    DemoMove readRawMove(const uint8_t* data, size_t size);
    PacketData parsePacket(const uint8_t* data, size_t size, int blockIndex = -1);
    void recordParseFault(const char* stage, int blockIndex);
    void onSendPacketTrigger();

    // Pending explosion events from projectile parsers
    using PendingExplosion = DemoPendingExplosion;
    static std::vector<PendingExplosion> s_pendingExplosions;
    // Demo time of the packet being parsed, for timestamping ghost updates.
    static float s_packetTime;
    std::vector<PendingExplosion> consumeExplosions() { auto r = std::move(s_pendingExplosions); s_pendingExplosions.clear(); return r; }
    static std::vector<DemoPendingBlowUp> s_pendingBlowUps;
    std::vector<DemoPendingBlowUp> consumeBlowUps() { auto r = std::move(s_pendingBlowUps); s_pendingBlowUps.clear(); return r; }

    // Terrain file from ghost data (for when .mis doesn't have it)

    // Sun data extracted from demo stream (for when .mis is unavailable)
};
