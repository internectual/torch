#include "net/v12_ghosts.h"

#include <cmath>

namespace V12 {

static void readGameBasePayload(V12BitStream& stream, PlayerGhostState* state = nullptr) {
    if (stream.readFlag()) {
        const uint16_t datablock = (uint16_t)stream.readUnsigned(11);
        if (state) {
            state->datablockId = datablock;
            state->hasDatablock = true;
        }
    }
    if (stream.readFlag()) {
        const bool hasTarget = stream.readFlag();
        const int targetId = hasTarget ? (int)stream.readUnsigned(9) : -1;
        if (state) {
            state->hasTargetId = true;
            state->targetId = targetId;
        }
    }
}

static void addProjectileImpact(std::vector<ProjectileImpact>* impacts,
                                const V12Vec3& position, const V12Vec3& normal,
                                const PlayerGhostState* state, bool endedWithDecal = false) {
    if (!impacts) return;
    ProjectileImpact impact;
    impact.position = position;
    impact.normal = normal;
    if (state && state->hasDatablock) {
        impact.datablockId = state->datablockId;
        impact.hasDatablock = true;
    }
    impact.endedWithDecal = endedWithDecal;
    impacts->push_back(impact);
}

static void setProjectileMotion(PlayerGhostState* state, const V12Vec3& position,
                                 const V12Vec3& direction) {
    if (!state) return;
    state->position = position;
    state->hasPosition = true;
    const float length = std::sqrt(direction.x * direction.x + direction.y * direction.y +
                                   direction.z * direction.z);
    if (length <= 0.0001f) return;
    state->velocity = {direction.x, direction.y, direction.z};
    state->hasVelocity = true;
    const float yaw = std::atan2(direction.x, direction.y);
    const float half = yaw * 0.5f;
    state->rotation = {0.0f, 0.0f, std::sin(half)};
    state->rotationW = std::cos(half);
    state->hasRotation = true;
}

static bool readMissionAreaPayload(V12BitStream& stream) {
    if (stream.readFlag()) {
        for (int i = 0; i < 4; ++i) stream.readUnsigned(32);
        stream.readF32();
        stream.readF32();
    }
    return !stream.failed();
}

static bool readForceFieldBarePayload(V12BitStream& stream) {
    readGameBasePayload(stream);
    if (stream.readFlag()) {
        stream.readAffineTransform();
        stream.readPoint3F();
    } else if (stream.readFlag()) {
        stream.readAffineTransform();
        stream.readPoint3F();
    }
    if (stream.readFlag()) {
        const uint32_t state = stream.readUnsigned(2);
        if (state == 1 || state == 2) stream.readU32();
    }
    return !stream.failed();
}

static bool readPrecipitationPayload(V12BitStream& stream) {
    readGameBasePayload(stream);
    if (stream.readFlag()) {
        stream.readF32();
        const int32_t colorCount = stream.readSigned(32);
        if (colorCount < 0 || colorCount > 3) return false;
        for (int32_t i = 0; i < colorCount; ++i) {
            for (int channel = 0; channel < 4; ++channel) stream.readU8();
        }
        stream.readF32();
        stream.readF32();
        stream.readF32();
        stream.readSigned(32);
        stream.readF32();
        if (stream.readFlag()) {
            stream.readF32();
            stream.readF32();
            stream.readF32();
        }
    }
    if (stream.readFlag()) stream.readBool();
    if (stream.readFlag()) {
        stream.readF32();
        stream.readF32();
    }
    if (stream.readFlag()) stream.readF32();
    return !stream.failed();
}

static bool readSunPayload(V12BitStream& stream) {
    if (stream.readFlag()) // texture mask
        for (int i = 0; i < 5; ++i) stream.readString();
    if (stream.readFlag()) // light direction, RGBA colours and flare parameters
        for (int i = 0; i < 19; ++i) stream.readF32();
    return !stream.failed();
}

static bool readTSStaticPayload(V12BitStream& stream) {
    for (int i = 0; i < 16; ++i) stream.readF32();
    stream.readPoint3F();
    // TSStatic::packUpdate writes the authored shape name after transform and
    // scale.  It is part of the V12 payload, not a datablock extension.
    stream.readString();
    return !stream.failed();
}

// InteriorInstance::packUpdate: the alarm state rides both InitMask and
// the update's AlarmMask layout.
static bool readInteriorInstancePayload(V12BitStream& stream, PlayerGhostState* state) {
    auto readTransform = [&stream]() {
        for (int i = 0; i < 16; ++i) stream.readF32();
        stream.readPoint3F(); // scale
    };
    bool alarm = false;
    if (stream.readFlag()) {
        stream.readU32(); // CRC
        stream.readString(); // interior file
        stream.readFlag(); // showTerrainInside
        readTransform();
        alarm = stream.readFlag();
        stream.readString(); // skin base
        if (stream.readFlag()) stream.readUnsigned(11); // audio profile
        if (stream.readFlag()) stream.readUnsigned(11); // audio environment
    } else {
        if (stream.readFlag()) readTransform();
        alarm = stream.readFlag();
        if (stream.readFlag()) stream.readString();
        if (stream.readFlag()) {
            if (stream.readFlag()) stream.readUnsigned(11);
            if (stream.readFlag()) stream.readUnsigned(11);
        }
    }
    if (state) {
        state->interiorAlarm = alarm;
        state->hasInteriorAlarm = true;
    }
    return !stream.failed();
}

static bool readTriggerPayload(V12BitStream& stream) {
    // Trigger::packUpdate writes the complete edit-time polyhedron.  Keep the
    // same unbounded scalar representation as the original V12 source, but
    // reject counts that cannot fit in the remaining packet.
    stream.readAffineTransform();
    stream.readPoint3F();
    const auto readCount = [&stream](size_t bitsPerEntry) -> uint32_t {
        const uint32_t count = stream.readU32();
        if (count > 4096 || count > stream.remainingBits() / bitsPerEntry) return 0xffffffffu;
        return count;
    };
    const uint32_t pointCount = readCount(96);
    if (pointCount == 0xffffffffu) return false;
    for (uint32_t i = 0; i < pointCount; ++i) stream.readPoint3F();
    const uint32_t planeCount = readCount(128);
    if (planeCount == 0xffffffffu) return false;
    for (uint32_t i = 0; i < planeCount; ++i)
        for (int j = 0; j < 4; ++j) stream.readF32();
    const uint32_t edgeCount = readCount(128);
    if (edgeCount == 0xffffffffu) return false;
    for (uint32_t i = 0; i < edgeCount; ++i)
        for (int j = 0; j < 4; ++j) stream.readU32();
    return !stream.failed();
}

static bool readWaterBlockPayload(V12BitStream& stream) {
    stream.readAffineTransform();
    stream.readPoint3F();
    stream.readString();
    stream.readString();
    for (int i = 0; i < 2; ++i) stream.readString();
    stream.readSigned(32);
    // Density, viscosity, wave magnitude, opacity, environment intensity.
    for (int i = 0; i < 5; ++i) stream.readF32();
    stream.readU8();
    if (stream.readFlag()) stream.readUnsigned(11);
    return !stream.failed();
}

static bool readVehicleBlockerPayload(V12BitStream& stream) {
    for (int i = 0; i < 16; ++i) stream.readF32();
    stream.readPoint3F();
    stream.readPoint3F();
    return !stream.failed();
}

static bool readStationFXPayload(V12BitStream& stream, bool initial) {
    readGameBasePayload(stream);
    (void)initial; // InitialUpdateMask flag is written on every update.
    if (stream.readFlag() && stream.readFlag())
        stream.readRange(0, 1024);
    return !stream.failed();
}

static bool readFireballAtmospherePayload(V12BitStream& stream) {
    readGameBasePayload(stream);
    // The sender writes the InitialUpdateMask flag even on later updates.
    if (stream.readFlag()) {
        for (int i = 0; i < 9; ++i) stream.readF32();
    }
    return !stream.failed();
}

static bool readSplashPayload(V12BitStream& stream, PlayerGhostState* state) {
    readGameBasePayload(stream, state);
    if (stream.readFlag()) {
        const V12Vec3 position = stream.readPoint3F();
        if (state) { state->position = position; state->hasPosition = true; }
    }
    return !stream.failed();
}

static bool readShockwavePayload(V12BitStream& stream) {
    readGameBasePayload(stream);
    if (stream.readFlag()) { stream.readPoint3F(); stream.readPoint3F(); }
    return !stream.failed();
}

static bool readShapeBasePayload(V12BitStream& stream, bool initial,
                                  PlayerGhostState* state) {
    if (state) *state = {};
    if (state) state->hasMaxHealth = true; // Native ShapeBase uses the supported 100-point profile.
    readGameBasePayload(stream, state);
    if (!stream.readFlag()) return !stream.failed();
    if (stream.readFlag()) {
        const float damage = stream.readFloat(6);
        if (state) {
            state->health = (1.0f - damage) * 100.0f;
            state->hasHealth = true;
            state->damageState = (int)stream.readUnsigned(2);
            state->hasDamageState = true;
        } else {
            stream.readUnsigned(2);
        }
        const bool blowApart = stream.readFlag();
        const V12Vec3 damageDir = stream.readNormalVector(8);
        if (state) {
            static uint32_t damageRevision = 0;
            state->blowApart = blowApart;
            state->damageDir = damageDir;
            state->damageRevision = ++damageRevision;
        }
    }
    // Retail sends SoundMask before ThreadMask.
    if (stream.readFlag()) {
        for (int i = 0; i < 4; ++i) {
            if (stream.readFlag()) {
                const bool playing = stream.readFlag();
                const int profile = playing ? (int)stream.readUnsigned(11) : -1;
                if (state) state->soundThreads[i] = {profile, playing, true, nextSoundThreadRevision()};
            }
        }
    }
    if (stream.readFlag()) {
        for (int i = 0; i < 4; ++i) {
            if (stream.readFlag()) {
                const int sequence = (int)stream.readUnsigned(5);
                const int threadState = (int)stream.readUnsigned(2);
                const bool forward = stream.readFlag();
                const bool atEnd = stream.readFlag();
                if (state) {
                    auto& thread = state->threads[i];
                    thread.sequence = sequence;
                    thread.state = threadState;
                    thread.timescale = forward ? 1.0f : -1.0f;
                    thread.position = atEnd && forward ? 1.0f : 0.0f;
                    thread.forward = forward;
                    thread.atEnd = atEnd;
                    thread.valid = true;
                }
            }
        }
    }
    if (stream.readFlag()) {
        for (int i = 0; i < 8; ++i) {
            if (!stream.readFlag()) continue;
            const int datablock = stream.readFlag() ? (int)stream.readUnsigned(11) : -1;
            if (stream.readFlag()) { // one skin tag or literal string
                if (stream.readFlag()) stream.readUnsigned(10);
                else stream.readHuffmanString();
            }
            stream.readFlag(); // trigger
            const bool loaded = stream.readFlag();
            stream.readFlag(); // ammo
            stream.readFlag(); // wet
            stream.readFlag(); // target
            const unsigned fireCount = stream.readUnsigned(3);
            const bool forceFire = initial && stream.readFlag();
            if (state) state->mountedImages[i] = {datablock, loaded, fireCount != 0 || forceFire, true};
        }
    }
    if (stream.readFlag()) {
        if (stream.readFlag()) {
            if (state) {
                state->cloaked = stream.readFlag();
                state->hasCloak = true;
            } else {
                stream.readFlag();
            }
            stream.readFlag(); // controlled
            if (stream.readFlag()) { // fading
                stream.readFlag();
                stream.readF32();
            } else {
                stream.readFlag(); // visible when not fading
            }
        }
        if (stream.readFlag()) {
            if (stream.readFlag()) {
                stream.readFlag();
            } else {
                const V12Vec3 normal=stream.readNormalVector(8);
                const float shield = stream.readFloat(5);
                if (state) {
                    state->shieldLevel = shield;
                    state->shieldNormal=normal;
                    state->hasShield = true;
                }
            }
        }
        if (stream.readFlag()) {
            const float time = stream.readF32();
            const float speed = stream.readF32();
            if (state) {
                state->invincibleTime = time;
                state->invincibleSpeed = speed;
                state->hasInvincible = true;
            }
        }
    }
    if (stream.readFlag()) {
        const bool mounted = stream.readFlag();
        const int parent = mounted ? (int)stream.readUnsigned(10) : -1;
        const uint8_t node = mounted ? (uint8_t)stream.readUnsigned(5) : 0;
        if (state) {
            state->hasMount = true;
            state->mountParent = parent;
            state->mountNode = node;
        }
    }
    return !stream.failed();
}

static void readMove(V12BitStream& stream) {
    if (stream.readFlag()) stream.readUnsigned(16);
    if (stream.readFlag()) stream.readUnsigned(16);
    if (stream.readFlag()) stream.readUnsigned(16);
    stream.readUnsigned(6);
    stream.readUnsigned(6);
    stream.readUnsigned(6);
    stream.readFlag();
    for (int i = 0; i < 6; ++i) stream.readFlag();
}

static bool readVehiclePayload(V12BitStream& stream, const V12Vec3& compressionPoint,
                               PlayerGhostState* state = nullptr) {
    const bool jetting = stream.readFlag();
    const bool controlObject = stream.readFlag();
    if (state) {
        state->jetting = jetting;
        state->hasJetting = true;
        state->controlObject = controlObject;
        state->hasControlObject = true;
        state->hasVehicleState = true;
    }
    if (controlObject) return !stream.failed(); // controlled object shortcut
    const float packedSteering = stream.readFloat(9);
    stream.readFloat(9); // second steering axis, not energy
    if (state) {
        state->steeringYaw = decodeVehicleSteering(packedSteering);
        state->hasSteering = true;
    }
    readMove(stream);
    const bool frozen = stream.readFlag();
    if (state) {
        state->frozen = frozen;
        state->hasFrozen = true;
    }
    if (stream.readFlag()) {
        const V12Vec3 position = stream.readCompressedPoint(compressionPoint);
        const float qx = stream.readF32(), qy = stream.readF32();
        const float qz = stream.readF32(), qw = stream.readF32();
        if (state) {
            state->position = position;
            state->hasPosition = true;
            state->rotation = {qx, qy, qz};
            state->rotationW = qw;
            state->hasRotation = true;
        }
        const V12Vec3 momentum = stream.readPoint3F();
        if (state) {
            state->linearMomentum = momentum;
            state->hasLinearMomentum = true;
        }
        stream.readPoint3F();
    }
    if (stream.readFlag()) {
        const float energy = stream.readFloat(8);
        if (state) {
            state->energy = energy * 100.0f;
            state->hasEnergy = true;
        }
    }
    return !stream.failed();
}

static bool readWheeledVehiclePayload(V12BitStream& stream,
                                      bool initial,
                                      const V12Vec3& compressionPoint,
                                      PlayerGhostState* state = nullptr) {
    if (!readShapeBasePayload(stream, initial, state) ||
        !readVehiclePayload(stream, compressionPoint, state)) return false;
    const bool braking = stream.readFlag();
    if (state) {
        state->braking = braking;
        state->hasBraking = true;
        state->hasVehicleState = true;
    }
    if (stream.readFlag()) {
        // T2 25034's sole stock WheeledVehicle is the six-wheel MPB. This
        // packet carries no wheel count, so its fixed payload is six entries.
        for (int i = 0; i < 6; ++i) {
            const float angularVelocity = stream.readF32();
            const float longitudinalDeformation = stream.readF32();
            const float lateralDeformation = stream.readF32();
            if (state)
                state->wheels[i] = {angularVelocity, longitudinalDeformation, lateralDeformation, true};
        }
    }
    return !stream.failed();
}

static bool readStaticShapePayload(V12BitStream& stream, bool initial,
                                   const V12Vec3& compressionPoint,
                                   PlayerGhostState* state = nullptr) {
    if (!readShapeBasePayload(stream, initial, state)) return false;
    if (stream.readFlag()) {
        const V12AffineTransform transform = stream.readAffineTransform(compressionPoint);
        if (state) {
            state->position = transform.position;
            state->hasPosition = true;
            state->rotation = {transform.x, transform.y, transform.z};
            state->rotationW = transform.w;
            state->hasRotation = true;
        }
        const auto scale = stream.readPoint3F();
        if (state) {
            state->staticScale = scale;
            state->hasStaticScale = true;
        }
    }
    stream.readFlag(); // powered
    return !stream.failed();
}

static bool readItemPayload(V12BitStream& stream, bool initial,
                            const V12Vec3& compressionPoint,
                            PlayerGhostState* state) {
    if (!readShapeBasePayload(stream, initial, state)) return false;
    if (stream.readFlag()) {
        stream.readFlag();
        stream.readFlag();
        stream.readFlag();
        if (stream.readFlag()) {
            if (state) {
                state->position = stream.readPoint3F();
                state->hasPosition = true;
            } else {
                stream.readPoint3F();
            }
        }
    }
    if (stream.readFlag()) stream.readUnsigned(10);
    if (stream.readFlag()) {
        stream.readFlag();
        stream.readF32();
    }
    if (stream.readFlag()) {
        if (state) {
            state->position = stream.readPoint3F();
            state->hasPosition = true;
        } else {
            stream.readPoint3F();
        }
        const bool atRest = stream.readFlag();
        if (!atRest) stream.readPoint3F();
        stream.readFlag();
    }
    (void)compressionPoint;
    return !stream.failed();
}

static bool readMissionMarkerPayload(V12BitStream& stream, bool initial,
                                     const V12Vec3& compressionPoint,
                                     PlayerGhostState* state = nullptr) {
    if (!readShapeBasePayload(stream, initial, state)) return false;
    if (stream.readFlag()) {
        const V12AffineTransform transform = stream.readAffineTransform(compressionPoint);
        if (state) {
            state->position = transform.position;
            state->hasPosition = true;
            state->rotation = {transform.x, transform.y, transform.z};
            state->rotationW = transform.w;
            state->hasRotation = true;
        }
        stream.readPoint3F();
    }
    return !stream.failed();
}

static bool readAIObjectivePayload(V12BitStream& stream, bool initial,
                                   const V12Vec3& compressionPoint) {
    if (!readMissionMarkerPayload(stream, initial, compressionPoint)) return false;
    stream.readFlag(); // sphere update
    return !stream.failed();
}

static bool readTurretPayload(V12BitStream& stream, bool initial,
                              const V12Vec3& compressionPoint,
                              PlayerGhostState* state = nullptr) {
    if (!readStaticShapePayload(stream, initial, compressionPoint, state)) return false;
    if (stream.readFlag()) stream.readFloat(8); // capacitor energy
    if (stream.readFlag()) return !stream.failed(); // controlling object
    if (stream.readFlag()) {
        const float phi = stream.readFloat(10); // phi / 360 degrees
        const float theta = stream.readFloat(10); // theta in [45, 135]
        stream.readFloat(8);  // activation
        if (state) {
            state->barrelPitch = theta * 3.14159265358979323846f;
            state->barrelYaw = phi * 6.28318530717958647692f;
            state->hasTurretAim = true;
        }
    }
    return !stream.failed();
}

static bool readWayPointPayload(V12BitStream& stream, bool initial,
                                const V12Vec3& compressionPoint, PlayerGhostState* state) {
    if (!readMissionMarkerPayload(stream, initial, compressionPoint, state)) return false;
    if (stream.readFlag()) {
        auto name = stream.readString();
        if (state) state->waypointName = std::move(name);
    }
    if (stream.readFlag()) {
        const int32_t team = stream.readSigned(32);
        if (state) state->waypointTeam = team;
    }
    if (stream.readFlag()) {
        const bool hidden = stream.readFlag();
        if (state) state->waypointHidden = hidden;
    }
    return !stream.failed();
}

static bool readLinearProjectilePayload(V12BitStream& stream, bool initial,
                                         const V12Vec3& compressionPoint,
                                         PlayerGhostState* state,
                                         std::vector<ProjectileImpact>* impacts) {
    readGameBasePayload(stream, state);
    if (stream.readFlag()) {
        if (stream.readFlag()) {
            const V12Vec3 position = stream.readCompressedPoint(compressionPoint);
            const V12Vec3 normal = stream.readNormalVector(14);
            const bool endedWithDecal = stream.readFlag();
            addProjectileImpact(impacts, position, normal, state, endedWithDecal);
        } else {
            const V12Vec3 position = stream.readCompressedPoint(compressionPoint);
            const V12Vec3 direction = stream.readNormalVector(14);
            setProjectileMotion(state, position, direction);
            if (state) {
                state->beamStart = position;
                state->beamEnd = {position.x + direction.x * 10.0f,
                                  position.y + direction.y * 10.0f,
                                  position.z + direction.z * 10.0f};
                state->hasBeam = true;
            }
            stream.readRange(0, 511);
            if (stream.readFlag()) {
                stream.readUnsigned(10);
                stream.readRange(0, 7);
                if (stream.readFlag()) {
                    stream.readRange(0, 255);
                    stream.readNormalVector(7);
                }
            }
            if (stream.readFlag()) stream.readUnsigned(10);
        }
    } else {
        const V12Vec3 position = stream.readCompressedPoint(compressionPoint);
        const V12Vec3 normal = stream.readNormalVector(14);
        const bool endedWithDecal = stream.readFlag();
        addProjectileImpact(impacts, position, normal, state, endedWithDecal);
    }
    (void)initial;
    return !stream.failed();
}

static bool readSniperProjectilePayload(V12BitStream& stream, bool initial,
                                         PlayerGhostState* state) {
    readGameBasePayload(stream);
    if (stream.readFlag()) {
        stream.readFloat(7);
        const V12Vec3 start = stream.readPoint3F();
        const V12Vec3 end = stream.readPoint3F();
        if (state) {
            state->beamStart = start; state->beamEnd = end; state->hasBeam = true;
            state->position = start; state->hasPosition = true;
        }
        stream.readFlag();
        stream.readFlag();
        if (stream.readFlag()) {
            stream.readUnsigned(11);
            stream.readRange(0, 7);
            stream.readFlag();
        }
    } else {
        if (stream.readFlag()) {
            stream.readUnsigned(11);
            stream.readRange(0, 7);
            stream.readFlag();
        } else {
            stream.readPoint3F();
        }
        stream.readPoint3F();
        stream.readFlag();
    }
    (void)initial;
    return !stream.failed();
}

static bool readBombProjectilePayload(V12BitStream& stream, PlayerGhostState* state,
                                       std::vector<ProjectileImpact>* impacts) {
    readGameBasePayload(stream, state);
    if (!stream.readFlag()) {
        if (stream.readFlag()) {
            stream.readPoint3F();
            stream.readPoint3F();
        }
        if (stream.readFlag()) {
            const V12Vec3 position = stream.readPoint3F();
            const V12Vec3 normal = stream.readPoint3F();
            addProjectileImpact(impacts, position, normal, state);
        }
        return !stream.failed();
    }
    const V12Vec3 position = stream.readPoint3F();
    const V12Vec3 velocity = stream.readPoint3F();
    setProjectileMotion(state, position, velocity);
    stream.readUnsigned(12);
    if (stream.readFlag()) stream.readFlag();
    if (stream.readFlag()) {
        stream.readPoint3F();
        stream.readPoint3F();
    }
    if (stream.readFlag()) {
        stream.readUnsigned(11);
        stream.readUnsigned(3);
        stream.readFlag();
    }
    if (stream.readFlag()) stream.readUnsigned(11);
    return !stream.failed();
}

static bool readGrenadeProjectilePayload(V12BitStream& stream, bool initial,
                                          PlayerGhostState* state,
                                          std::vector<ProjectileImpact>* impacts) {
    readGameBasePayload(stream, state);
    if (stream.readFlag()) {
        const V12Vec3 position = stream.readPoint3F();
        const V12Vec3 velocity = stream.readPoint3F();
        setProjectileMotion(state, position, velocity);
        stream.readRange(0, 4095);
        stream.readFlag();
        if (stream.readFlag()) {
            const V12Vec3 position = stream.readPoint3F();
            const V12Vec3 normal = stream.readPoint3F();
            addProjectileImpact(impacts, position, normal, state);
        }
        if (stream.readFlag()) {
            stream.readUnsigned(11);
            stream.readUnsigned(3);
        }
        if (stream.readFlag()) stream.readUnsigned(11);
    } else {
        if (stream.readFlag()) {
            stream.readPoint3F();
            stream.readPoint3F();
        }
        if (stream.readFlag()) {
            const V12Vec3 position = stream.readPoint3F();
            const V12Vec3 normal = stream.readPoint3F();
            addProjectileImpact(impacts, position, normal, state);
        }
    }
    (void)initial;
    return !stream.failed();
}

static bool readSeekerProjectilePayload(V12BitStream& stream) {
    readGameBasePayload(stream);
    const bool fullState = stream.readFlag();
    if (!fullState) {
        if (stream.readFlag()) {
            stream.readPoint3F();
            stream.readPoint3F();
            return !stream.failed();
        }
        stream.readPoint3F();
        stream.readPoint3F();
        if (stream.readFlag()) {
            if (stream.readFlag()) stream.readUnsigned(11);
            else stream.readPoint3F();
        }
        return !stream.failed();
    }
    stream.readPoint3F();
    stream.readPoint3F();
    stream.readPoint3F();
    if (stream.readFlag()) {
        stream.readUnsigned(11);
        stream.readUnsigned(3);
    }
    if (stream.readFlag()) {
        if (stream.readFlag()) stream.readUnsigned(11);
        else stream.readPoint3F();
    }
    stream.readFlag();
    return !stream.failed();
}

static bool readELFProjectilePayload(V12BitStream& stream) {
    readGameBasePayload(stream);
    if (stream.readFlag() && stream.readFlag()) {
        stream.readUnsigned(11);
        stream.readUnsigned(3);
        stream.readUnsigned(11);
    }
    return !stream.failed();
}

static bool readRepairProjectilePayload(V12BitStream& stream) {
    readGameBasePayload(stream);
    if (stream.readFlag() && stream.readFlag()) {
        stream.readUnsigned(11);
        stream.readUnsigned(3);
        stream.readUnsigned(11);
    }
    return !stream.failed();
}

static bool readTargetProjectilePayload(V12BitStream& stream, bool initial) {
    readGameBasePayload(stream);
    (void)initial; // InitialUpdateMask flag is written on every update.
    if (stream.readFlag()) {
        stream.readPoint3F();
        stream.readPoint3F();
        stream.readFlag();
        if (stream.readFlag()) {
            stream.readUnsigned(11);
            stream.readUnsigned(3);
            stream.readFlag();
        }
        return !stream.failed();
    }
    if (stream.readFlag()) {
        stream.readUnsigned(11);
        stream.readUnsigned(3);
        stream.readFlag();
    } else {
        stream.readPoint3F();
    }
    stream.readPoint3F();
    stream.readFlag();
    return !stream.failed();
}

static bool readLightningPayload(V12BitStream& stream, bool initial) {
    readGameBasePayload(stream);
    if (stream.readFlag()) {
        stream.readPoint3F();
        stream.readPoint3F();
        for (int i = 0; i < 4; ++i) stream.readF32();
        for (int i = 0; i < 3; ++i) stream.readF32();
        for (int i = 0; i < 3; ++i) stream.readF32();
        stream.readU8();
        stream.readF32();
    }
    (void)initial;
    return !stream.failed();
}

static bool readParticleEmissionDummyPayload(V12BitStream& stream) {
    readGameBasePayload(stream);
    for (int i = 0; i < 16; ++i) stream.readF32();
    stream.readPoint3F();
    if (stream.readFlag()) stream.readUnsigned(11);
    return !stream.failed();
}

static bool readAudioEmitterPayload(V12BitStream& stream) {
    stream.readFlag();
    if (stream.readFlag()) stream.readAffineTransform();
    if (stream.readFlag()) {
        if (stream.readFlag()) stream.readUnsigned(11);
    }
    if (stream.readFlag()) {
        if (stream.readFlag()) stream.readUnsigned(11);
    }
    if (stream.readFlag()) stream.readString();
    if (stream.readFlag()) stream.readFlag();
    if (stream.readFlag()) stream.readF32();
    if (stream.readFlag()) stream.readFlag();
    if (stream.readFlag()) stream.readFlag();
    if (stream.readFlag()) stream.readF32();
    if (stream.readFlag()) stream.readF32();
    if (stream.readFlag()) stream.readSigned(32);
    if (stream.readFlag()) stream.readSigned(32);
    if (stream.readFlag()) stream.readF32();
    if (stream.readFlag()) stream.readPoint3F();
    if (stream.readFlag()) stream.readSigned(32);
    if (stream.readFlag()) stream.readSigned(32);
    if (stream.readFlag()) stream.readSigned(32);
    if (stream.readFlag()) stream.readSigned(32);
    if (stream.readFlag()) stream.readFlag();
    return !stream.failed();
}

static bool readBeaconObjectPayload(V12BitStream& stream, bool initial,
                                    const V12Vec3& compressionPoint) {
    if (!readStaticShapePayload(stream, initial, compressionPoint)) return false;
    if (stream.readFlag()) stream.readUnsigned(2);
    return !stream.failed();
}

static bool readDebrisPayload(V12BitStream& stream, bool initial) {
    readGameBasePayload(stream);
    for (int i = 0; i < 6; ++i) stream.readF32();
    for (int i = 0; i < 4; ++i) stream.readBool();
    for (int i = 0; i < 6; ++i) stream.readF32();
    for (int i = 0; i < 2; ++i) stream.readBool();
    for (int i = 0; i < 3; ++i) stream.readF32();
    stream.readBool();
    stream.readString();
    stream.readString();
    for (int i = 0; i < 3; ++i) {
        if (stream.readFlag()) stream.readUnsigned(11);
    }
    (void)initial;
    return !stream.failed();
}

static bool readPhysicalZonePayload(V12BitStream& stream, bool initial) {
    if (stream.readFlag()) {
        for (int i = 0; i < 16; ++i) stream.readF32();
        stream.readPoint3F();

        const uint32_t pointCount = stream.readU32();
        if (pointCount > stream.remainingBits() / 96) return false;
        for (uint32_t i = 0; i < pointCount; ++i) stream.readPoint3F();

        const uint32_t planeCount = stream.readU32();
        if (planeCount > stream.remainingBits() / 128) return false;
        for (uint32_t i = 0; i < planeCount; ++i) {
            for (int j = 0; j < 4; ++j) stream.readF32();
        }

        const uint32_t edgeCount = stream.readU32();
        if (edgeCount > stream.remainingBits() / 128) return false;
        for (uint32_t i = 0; i < edgeCount; ++i) {
            for (int j = 0; j < 4; ++j) stream.readU32();
        }
        stream.readF32();
        stream.readF32();
        stream.readPoint3F();
    }
    (void)initial;
    stream.readFlag();
    return !stream.failed();
}

static bool readTerrainBlockPayload(V12BitStream& stream, bool initial) {
    const auto readEmptySquareRuns = [&stream]() -> bool {
        const uint32_t count = stream.readU32();
        if (count > stream.remainingBits() / 32) return false;
        for (uint32_t i = 0; i < count; ++i) stream.readU32();
        return !stream.failed();
    };

    if (stream.readFlag()) {
        stream.readU32();
        stream.readString();
        stream.readString();
        stream.readU32();
        if (!readEmptySquareRuns()) return false;
    } else if (stream.readFlag() && !readEmptySquareRuns()) {
        return false;
    }
    return !stream.failed();
}

static bool readSkyPayload(V12BitStream& stream) {
    if (stream.readFlag()) {
        stream.readString();
        for (int i = 0; i < 3; ++i) stream.readF32();

        const uint32_t fogVolumeCount = stream.readU32();
        if (fogVolumeCount > 64 ||
            fogVolumeCount > stream.remainingBits() / 192) return false;
        stream.readBool();
        stream.readBool();
        for (int i = 0; i < 3; ++i) stream.readF32();
        stream.readBool();
        for (uint32_t i = 0; i < fogVolumeCount; ++i) {
            for (int j = 0; j < 6; ++j) stream.readF32();
        }
        for (int i = 0; i < 3; ++i) {
            stream.readString();
            stream.readF32();
            stream.readF32();
        }
        stream.readPoint3F();
        stream.readF32();
        if (stream.readFlag()) {
            for (int i = 0; i < 5; ++i) stream.readF32();
        }
    }
    if (stream.readFlag()) stream.readBool();
    if (stream.readFlag()) stream.readBool();
    if (stream.readFlag()) {
        stream.readF32();
        stream.readF32();
    }
    if (stream.readFlag()) {
        stream.readF32();
        stream.readF32();
    }
    if (stream.readFlag()) {
        for (int i = 0; i < 3; ++i) stream.readF32();
    }
    if (stream.readFlag()) {
        for (int i = 0; i < 4; ++i) stream.readF32();
    }
    if (stream.readFlag()) stream.readPoint3F();
    return !stream.failed();
}

static bool readShockLanceProjectilePayload(V12BitStream& stream, bool initial,
                                             PlayerGhostState* state,
                                             std::vector<ProjectileImpact>* impacts) {
    readGameBasePayload(stream, state);
    if (stream.readFlag()) stream.readUnsigned(11);
    if (stream.readFlag()) {
        const V12Vec3 start = stream.readPoint3F();
        const V12Vec3 end = stream.readPoint3F();
        const bool hit = stream.readFlag();
        if (state) {
            state->beamStart = start;
            state->beamEnd = end;
            state->hasBeam = true;
            state->position = start;
            state->hasPosition = true;
        }
        if (hit && impacts) {
            V12Vec3 normal{start.x - end.x, start.y - end.y, start.z - end.z};
            addProjectileImpact(impacts, end, normal, state);
        }
        if (stream.readFlag()) {
            stream.readUnsigned(11);
            stream.readUnsigned(3);
        }
    }
    (void)initial;
    return !stream.failed();
}

bool readGhostPayload(V12BitStream& stream, uint16_t classId, bool initial,
                      const V12Vec3& compressionPoint,
                      PlayerGhostState* playerState,
                      std::vector<ProjectileImpact>* impacts) {
    switch (classId) {
    case 0: return readAIObjectivePayload(stream, initial, compressionPoint);
    case 1: return readAudioEmitterPayload(stream);
    case 2: return readBeaconObjectPayload(stream, initial, compressionPoint);
    case 5: return readDebrisPayload(stream, initial);
    case 7:  // EnergyProjectile: same wire format as GrenadeProjectile
    case 9:  // FlareProjectile: same wire format as GrenadeProjectile
    case 13: // GrenadeProjectile
        return readGrenadeProjectilePayload(stream, initial, playerState, impacts);
    case 17: return readLightningPayload(stream, initial);
    case 23: return readParticleEmissionDummyPayload(stream);
    case 24: return readPhysicalZonePayload(stream, initial);
    case 29: return readStaticShapePayload(stream, initial, compressionPoint, playerState);
    case 18: // LinearFlareProjectile: same wire format as LinearProjectile
    case 19: // LinearProjectile
    case 46: // TracerProjectile: same wire format as LinearProjectile
        return readLinearProjectilePayload(stream, initial, compressionPoint, playerState, impacts);
    case 8: return readFireballAtmospherePayload(stream);
    case 11: return readForceFieldBarePayload(stream);
    case 3: return readBombProjectilePayload(stream, playerState, impacts);
    case 6: return readELFProjectilePayload(stream);
    case 4: { // Camera
        if (!readShapeBasePayload(stream, initial, nullptr)) return false;
        if (stream.readFlag()) return !stream.failed();
        if (stream.readFlag()) for (int i = 0; i < 5; ++i) stream.readF32();
        return !stream.failed();
    }
    case 10: { // FlyingVehicle
        if (!readShapeBasePayload(stream, initial, playerState) ||
            !readVehiclePayload(stream, compressionPoint, playerState)) return false;
        if (stream.readFlag()) return !stream.failed();
        stream.readFlag(); // create height
        const int direction = (int)stream.readUnsigned(3);
        if (playerState) {
            playerState->thrustDirection = direction;
            playerState->hasThrustDirection = true;
        }
        return !stream.failed();
    }
    case 15: return readInteriorInstancePayload(stream, playerState);
    case 14: { // HoverVehicle
        if (!readShapeBasePayload(stream, initial, playerState) ||
            !readVehiclePayload(stream, compressionPoint, playerState)) return false;
        const int direction = (int)stream.readUnsigned(3);
        if (playerState) {
            playerState->thrustDirection = direction;
            playerState->hasThrustDirection = true;
        }
        return !stream.failed();
    }
    case 16: return readItemPayload(stream, initial, compressionPoint, playerState);
    case 20: // Marker
        stream.readPoint3F(); return !stream.failed();
    case 21: return readMissionAreaPayload(stream);
    case 22: return readMissionMarkerPayload(stream, initial, compressionPoint, playerState);
    case 25: return readPlayerGhostPayload(stream, initial, compressionPoint, playerState);
    case 26: return readPrecipitationPayload(stream);
    case 12: // GameBase
    case 27: // Projectile inherits the same wire layer
        readGameBasePayload(stream, playerState); return !stream.failed();
    case 28: return readRepairProjectilePayload(stream);
    case 44: return readTargetProjectilePayload(stream, initial);
    case 30: return readSeekerProjectilePayload(stream);
    case 31: return readShapeBasePayload(stream, initial, playerState);
    case 33: return readShockwavePayload(stream);
    case 32: return readShockLanceProjectilePayload(stream, initial, playerState, impacts);
    case 34: // SimpleNetObject
        stream.readString(); return !stream.failed();
    case 35: return readSkyPayload(stream);
    case 37: {
        if (!readMissionMarkerPayload(stream, initial, compressionPoint, playerState)) return false;
        if (stream.readFlag()) {
            stream.readF32();
            stream.readF32();
            stream.readF32();
            stream.readF32();
        }
        return !stream.failed();
    }
    case 38: return readSplashPayload(stream, playerState);
    case 36: return readSniperProjectilePayload(stream, initial, playerState);
    case 39: return readStaticShapePayload(stream, initial, compressionPoint, playerState);
    case 40: // StationFXPersonal
    case 41: // StationFXVehicle
        return readStationFXPayload(stream, initial);
    case 42: return readSunPayload(stream);
    case 43: return readTSStaticPayload(stream);
    case 45: return readTerrainBlockPayload(stream, initial);
    case 47: return readTriggerPayload(stream);
    case 48: return readTurretPayload(stream, initial, compressionPoint, playerState);
    case 49: return readVehicleBlockerPayload(stream);
    case 50: return readWaterBlockPayload(stream);
    case 51: return readWayPointPayload(stream, initial, compressionPoint, playerState);
    case 52: {
        return readWheeledVehiclePayload(stream, initial, compressionPoint, playerState);
    }
    default: return false;
    }
}

bool readPlayerGhostPayload(V12BitStream& stream, bool initial,
                            const V12Vec3& compressionPoint,
                            PlayerGhostState* state) {
    if (!readShapeBasePayload(stream, initial, state)) return false;
    if (stream.readFlag()) stream.readUnsigned(3);
    if (stream.readFlag()) {
        const int action = (int)stream.readUnsigned(8);
        const bool holdAtEnd = stream.readFlag();
        const bool atEnd = stream.readFlag();
        const bool firstPerson = stream.readFlag();
        float position = atEnd ? 1.0f : 0.0f;
        if (!atEnd && stream.readFlag()) position = stream.readSignedFloat(6);
        if (state) {
            state->actionAnim = action;
            state->actionHoldAtEnd = holdAtEnd;
            state->actionAtEnd = atEnd;
            state->actionFirstPerson = firstPerson;
            state->actionAnimPosition = std::clamp(position, 0.0f, 1.0f);
            state->hasActionAnim = true;
            static uint32_t actionRevision = 0;
            state->actionRevision = ++actionRevision;
        }
    }
    if (stream.readFlag()) {
        const int armAction = (int)stream.readUnsigned(8);
        if (state) {
            state->armAction = armAction;
            state->hasArmAction = true;
        }
    }
    if (stream.readFlag()) return !stream.failed();
    if (stream.readFlag()) {
        const uint32_t actionState = stream.readUnsigned(3);
        if (state) {
            state->moving = actionState > 0;
            state->hasMovement = true;
        }
        if (stream.readFlag()) stream.readUnsigned(7);
        const bool falling = stream.readFlag();
        const bool jetting = stream.readFlag();
        if (state) {
            state->position = stream.readCompressedPoint(compressionPoint);
            state->hasPosition = true;
        } else stream.readCompressedPoint(compressionPoint);
        V12Vec3 velocity{};
        if (stream.readFlag()) {
            const float speed = stream.readUnsigned(13) / 32.0f;
            const auto direction = stream.readNormalVector(10);
            velocity = {speed * direction.x, speed * direction.y, speed * direction.z};
        }
        const float headPitch = stream.readSignedFloat(6);
        const float headYaw = stream.readSignedFloat(6);
        const float bodyYaw = stream.readFloat(7) * 6.28318530717958647692f;
        if (state) {
            state->falling = falling;
            state->jetting = jetting;
            state->hasJetting = true;
            state->velocity = velocity; // an omitted speed in a MoveMask means stopped
            state->hasVelocity = true;
            state->bodyYaw = bodyYaw;
            state->headPitch = headPitch;
            state->headYaw = headYaw;
            state->hasHeadAngles = true;
            const float half = bodyYaw * 0.5f;
            state->rotation = {0.0f, 0.0f, (float)std::sin(half)};
            state->rotationW = (float)std::cos(half);
            state->hasRotation = true;
        }
        for (int i = 0; i < 3; ++i)
            if (stream.readFlag()) stream.readUnsigned(16);
        stream.readUnsigned(6);
        stream.readUnsigned(6);
        stream.readUnsigned(6);
        stream.readFlag();
        for (int i = 0; i < 6; ++i) stream.readFlag();
        stream.readFlag();
    }
    const float energy = stream.readFloat(5);
    if (state) {
        state->energy = energy * 100.0f;
        state->hasEnergy = true;
    }
    return !stream.failed();
}

bool readItemGhostPayload(V12BitStream& stream, bool initial,
                          const V12Vec3& compressionPoint,
                          PlayerGhostState* state) {
    return readItemPayload(stream, initial, compressionPoint, state);
}

PlayerGhostState mergePlayerGhostState(const PlayerGhostState& base,
                                       const PlayerGhostState& update) {
    PlayerGhostState merged = base;
    if (update.waypointName) merged.waypointName = update.waypointName;
    if (update.waypointTeam) merged.waypointTeam = update.waypointTeam;
    if (update.waypointHidden) merged.waypointHidden = update.waypointHidden;
    if (update.hasMount) {
        merged.hasMount = true;
        merged.mountParent = update.mountParent;
        merged.mountNode = update.mountNode;
    }
    if (update.hasActionAnim) {
        merged.hasActionAnim = true;
        merged.actionRevision = update.actionRevision;
        merged.actionAnim = update.actionAnim;
        merged.actionHoldAtEnd = update.actionHoldAtEnd;
        merged.actionAtEnd = update.actionAtEnd;
        merged.actionFirstPerson = update.actionFirstPerson;
        merged.actionAnimPosition = update.actionAnimPosition;
    }
    if (update.hasArmAction) {
        merged.hasArmAction = true;
        merged.armAction = update.armAction;
    }
    if (update.hasDatablock) {
        merged.datablockId = update.datablockId;
        merged.hasDatablock = true;
    }
    if (update.hasHealth) {
        merged.health = update.health;
        merged.hasHealth = true;
    }
    if (update.hasInteriorAlarm) {
        merged.interiorAlarm = update.interiorAlarm;
        merged.hasInteriorAlarm = true;
    }
    if (update.hasMaxHealth) {
        merged.maxHealth = update.maxHealth;
        merged.hasMaxHealth = true;
    }
    if (update.hasDamageState) {
        merged.damageState = update.damageState;
        merged.hasDamageState = true;
    }
    if (update.damageRevision) {
        merged.blowApart = update.blowApart;
        merged.damageDir = update.damageDir;
        merged.damageRevision = update.damageRevision;
    }
    if (update.hasEnergy) {
        merged.energy = update.energy;
        merged.hasEnergy = true;
    }
    if (update.hasStats) {
        merged.kills = update.kills;
        merged.deaths = update.deaths;
        merged.score = update.score;
        merged.team = update.team;
        merged.hasStats = true;
    }
    if (update.hasJetting) {
        merged.jetting = update.jetting;
        merged.hasJetting = true;
    }
    if (update.hasControlObject) {
        merged.controlObject = update.controlObject;
        merged.hasControlObject = true;
    }
    if (update.hasFrozen) {
        merged.frozen = update.frozen;
        merged.hasFrozen = true;
    }
    if (update.hasBraking) {
        merged.braking = update.braking;
        merged.hasBraking = true;
    }
    if (update.hasVehicleState) merged.hasVehicleState = true;
    if (update.hasThrustDirection) {
        merged.thrustDirection = update.thrustDirection;
        merged.hasThrustDirection = true;
    }
    if (update.hasLinearMomentum) {
        merged.linearMomentum = update.linearMomentum;
        merged.hasLinearMomentum = true;
    }
    if (update.hasPosition) {
        merged.position = update.position;
        merged.hasPosition = true;
    }
    if (update.hasHeadAngles) {
        merged.headPitch = update.headPitch;
        merged.headYaw = update.headYaw;
        merged.hasHeadAngles = true;
    }
    if (update.hasStaticScale) {
        merged.staticScale = update.staticScale;
        merged.hasStaticScale = true;
    }
    if (update.hasRotation) {
        merged.rotation = update.rotation;
        merged.rotationW = update.rotationW;
        merged.hasRotation = true;
    }
    if (update.hasMovement) {
        merged.moving = update.moving;
        merged.falling = update.falling;
        merged.bodyYaw = update.bodyYaw;
        merged.hasMovement = true;
    }
    if (update.hasVelocity) {
        merged.velocity = update.velocity;
        merged.hasVelocity = true;
    }
    if (update.hasTurretAim) {
        merged.barrelPitch = update.barrelPitch;
        merged.barrelYaw = update.barrelYaw;
        merged.hasTurretAim = true;
    }
    if (update.hasCloak) {
        merged.cloaked = update.cloaked;
        merged.hasCloak = true;
    }
    if (update.hasShield) {
        merged.shieldLevel = update.shieldLevel;
        merged.shieldNormal=update.shieldNormal;
        merged.shieldRevision=base.shieldRevision+1;
        merged.hasShield = true;
    }
    for (int i = 0; i < 4; ++i) {
        if (update.threads[i].valid) merged.threads[i] = update.threads[i];
        if (update.soundThreads[i].valid)
            merged.soundThreads[i] = update.soundThreads[i];
    }
    for (int i = 0; i < 8; ++i) {
        if (update.mountedImages[i].valid)
            merged.mountedImages[i] = update.mountedImages[i];
    }
    for (int i = 0; i < 6; ++i) {
        if (update.wheels[i].valid)
            merged.wheels[i] = update.wheels[i];
    }
    return merged;
}

bool GhostTracker::create(uint16_t index, uint16_t classId) {
    if (index >= 1024 || classId >= GhostClassCount) return false;
    if (ghosts.contains(index)) return false;
    ghosts.emplace(index, GhostEntry{index, classId, ghostClassName(classId)});
    return true;
}

bool GhostTracker::update(uint16_t index) {
    return ghosts.contains(index);
}

bool GhostTracker::erase(uint16_t index) {
    return ghosts.erase(index) != 0;
}

const GhostEntry* GhostTracker::get(uint16_t index) const {
    auto it = ghosts.find(index);
    return it == ghosts.end() ? nullptr : &it->second;
}

std::vector<GhostEntry> GhostTracker::entries() const {
    std::vector<GhostEntry> result;
    result.reserve(ghosts.size());
    for (const auto& [index, ghost] : ghosts) result.push_back(ghost);
    return result;
}

} // namespace V12
