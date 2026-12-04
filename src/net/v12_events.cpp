#include "net/v12_events.h"
#include "net/remote_command.h"
#include "net/v12_datablocks.h"
#include "net/v12_registry.h"
#include "net/v12_protocol.h"

#include <utility>
#include <sstream>
#include <cstdlib>
#include <cmath>

namespace V12 {

std::pair<uint16_t, bool> NetStringTable::getOrAdd(const std::string& value) {
    for (const auto& [id, existing] : values) {
        if (existing == value) return {id, false};
    }
    uint16_t id = 1;
    while (values.find(id) != values.end() && id < 1024) ++id;
    if (id >= 1024) return {0, false};
    values.emplace(id, value);
    return {id, true};
}

bool readEventHeader(V12BitStream& stream, bool guaranteedPhase, EventHeader& header) {
    header.guaranteed = guaranteedPhase;
    if (guaranteedPhase) {
        // A set bit means the next sequence is sequential; otherwise the
        // packet carries an explicit 7-bit sequence number.
        header.sequential = stream.readFlag();
        if (!header.sequential) header.sequence = (uint8_t)stream.readUnsigned(EventSequenceBits);
    }
    header.classId = (uint8_t)stream.readUnsigned(EventClassBits);
    return !stream.failed();
}

void writeEventHeader(V12BitWriter& writer, bool guaranteedPhase,
                      const EventHeader& header, bool sequential) {
    if (guaranteedPhase) {
        writer.writeFlag(sequential);
        if (!sequential) writer.writeUnsigned(header.sequence, EventSequenceBits);
    }
    writer.writeUnsigned(header.classId, EventClassBits);
}

bool readServerEvents(V12BitStream& stream, NetStringTable& strings,
                      std::vector<ServerEvent>& events,
                      const V12Vec3& compressionPoint,
                      bool includesVoiceClientId,
                      uint32_t defaultVoiceClientId) {
    bool guaranteedPhase = false;
    int previousSequence = -1;
    bool more = stream.readFlag();
    while (!stream.failed()) {
        if (!more) {
            if (guaranteedPhase) break;
            guaranteedPhase = true;
            more = stream.readFlag();
            if (!more) break;
        }
        EventHeader header;
        if (!readEventHeader(stream, guaranteedPhase, header)) return false;
        if (guaranteedPhase && header.sequential)
            header.sequence = (uint8_t)((previousSequence + 1) & 0x7f);
        ServerEvent event;
        event.guaranteed = guaranteedPhase;
        event.sequence = header.sequence;
        event.classId = header.classId;
        event.startBit = stream.position();
        if (guaranteedPhase) previousSequence = header.sequence;

        if (header.classId == 7) {
            const uint16_t id = (uint16_t)stream.readUnsigned(10);
            if (stream.readFlag()) {
                const std::string value = stream.readString();
                if (stream.failed() || !strings.set(id, value)) return false;
            } else if (!strings.erase(id)) {
                return false;
            }
        } else if (header.classId == 9) {
            const uint32_t argc = stream.readUnsigned(5);
            if (stream.failed() || argc > 20) return false;
            std::vector<bool> tagged;
            for (uint32_t i = 0; i < argc; ++i) {
                std::string arg = stream.unpackNetString();
                const bool isTag = arg.size() > 1 && arg[0] == '\x01';
                if (isTag) {
                    const uint16_t id = (uint16_t)std::strtoul(arg.c_str() + 1, nullptr, 10);
                    if (const std::string* value = strings.get(id)) arg = *value;
                }
                event.arguments.push_back(arg);
                tagged.push_back(isTag);
                if (!event.message.empty()) event.message.push_back(' ');
                event.message += arg;
            }
            event.rawArguments = event.arguments;
            event.taggedArguments = tagged;
            RemoteCommand::expandTagged(event.arguments, tagged);
        } else if (header.classId == 0) {
            stream.readUnsigned(32);
            stream.readUnsigned(32);
            stream.readUnsigned(32);
            stream.readFlag();
        } else if (header.classId == 1) {
            stream.readUnsigned(32);
            stream.readUnsigned(32);
            stream.readUnsigned(32);
        } else if (header.classId == 3) {
            event.hasGhostAlways = true;
            event.ghostAlwaysIndex = (uint16_t)stream.readUnsigned(10);
            event.ghostAlwaysHasData = stream.readFlag();
            if (event.ghostAlwaysHasData) {
                event.ghostAlwaysClass = (uint8_t)stream.readUnsigned(7);
                // GhostAlways embeds the same initial update as a normal create.
                event.ghostAlwaysState.emplace();
                if (event.ghostAlwaysClass >= GhostClassCount ||
                    !readGhostPayload(stream, event.ghostAlwaysClass, true,
                                      compressionPoint, &*event.ghostAlwaysState)) return false;
            }
        } else if (header.classId == 4) {
            event.hasGhostingMessage = true;
            event.ghostSequence = stream.readUnsigned(32);
            event.ghostMessage = (uint8_t)stream.readUnsigned(3);
            event.ghostCount = (uint16_t)stream.readUnsigned(11);
        } else if (header.classId == 5) {
            stream.readF32();
        } else if (header.classId == 2) {
            // FogChallengeEvent: no payload.
        } else if (header.classId == 6) {
            // LightningStrikeEvent
            if (stream.readFlag()) {
                stream.readUnsigned(11); // source ghost
                stream.readUnsigned(10); // strike x
                stream.readUnsigned(10); // strike y
                if (stream.readFlag()) stream.readUnsigned(11); // target ghost
            }
        } else if (header.classId == 13) {
            event.hasMissionCrc = true;
            event.missionCrc = stream.readU32();
        } else if (header.classId == 12) {
            event.hasSensorGroupColor = true;
            event.sensorColorGroup = (uint8_t)stream.readUnsigned(5);
            event.sensorColorUpdateMask = stream.readU32();
            for (size_t i = 0; i < event.sensorColors.size(); ++i) {
                if ((event.sensorColorUpdateMask & (1u << i)) == 0) continue;
                if (stream.readFlag()) event.sensorColors[i] = stream.readU32();
            }
        } else if (header.classId == 14) {
            stream.readRange(0, 1023);
            stream.readRange(0, 8);
        } else if (header.classId == 16) {
            // SetServerTargetEvent: the client's task target.
            event.hasServerTarget = true;
            if (stream.readFlag()) event.serverTargetId = (int)stream.readUnsigned(9);
            event.serverTargetPosition = {stream.readF32(), stream.readF32(), stream.readF32()};
        } else if (header.classId == 19) {
            event.datablockProcess = stream.readFlag();
            if (!event.datablockProcess) {
                event.endBit = stream.position();
                events.push_back(std::move(event));
                more = stream.readFlag();
                continue;
            }
            // The definition payload is class-specific and must be decoded
            // before the next event can be located. Metadata alone is not a
            // valid boundary, so reject this packet until a class parser is
            // available rather than desynchronizing the stream.
            event.hasDatablock = true;
            event.datablockObject = (uint16_t)stream.readUnsigned(11);
            event.datablockClass = (uint8_t)stream.readUnsigned(7);
            event.datablockIndex = (uint16_t)stream.readUnsigned(11);
            event.datablockTotal = (uint16_t)stream.readUnsigned(12);
            // Retail also accepts unbatched definitions (e.g. replay
            // bootstrap), which advertise the exact index/total pair 0/0.
            const bool standalone = event.datablockIndex == 0 && event.datablockTotal == 0;
            if (stream.failed() || (!standalone && event.datablockIndex >= event.datablockTotal))
                return false;
            if (const char* name = dataBlockClassName(event.datablockClass))
                event.datablockClassName = name;
            if (!V12::readDataBlockPayload(stream, event.datablockClass,
                                           &event.datablockData)) return false;
        } else if (header.classId == 22) {
            event.message = stream.readString();
        } else if (header.classId == 23) {
            event.hasTargetFree = true;
            event.targetFreeId = (uint16_t)stream.readUnsigned(9);
        } else if (header.classId == 24) {
            event.hasTargetInfo = true;
            event.targetInfo.targetId = (uint16_t)stream.readUnsigned(9);
            auto readTag = [&](bool& present, std::string& value) {
                if (!stream.readFlag()) return;
                present = true;
                const uint16_t tag = stream.readFlag()
                    ? (uint16_t)stream.readUnsigned(10) : 0x400;
                if (tag != 0x400) {
                    if (const std::string* resolved = strings.get(tag)) value = *resolved;
                }
            };
            readTag(event.targetInfo.hasName, event.targetInfo.name);
            readTag(event.targetInfo.hasSkin, event.targetInfo.skin);
            readTag(event.targetInfo.hasSkinPreference, event.targetInfo.skinPreference);
            readTag(event.targetInfo.hasVoice, event.targetInfo.voice);
            readTag(event.targetInfo.hasType, event.targetInfo.type);
            if (stream.readFlag()) {
                event.targetInfo.hasSensorGroup = true;
                event.targetInfo.sensorGroup = (int)stream.readUnsigned(5);
            }
            if (stream.readFlag()) {
                event.targetInfo.hasDataBlockId = true;
                event.targetInfo.dataBlockId = stream.readFlag()
                    ? (int)stream.readUnsigned(11) : -2;
            }
            if (stream.readFlag()) {
                event.targetInfo.hasRenderFlags = true;
                event.targetInfo.renderFlags = (int)stream.readUnsigned(9);
            }
            if (stream.readFlag()) {
                event.targetInfo.hasVoicePitch = true;
                event.targetInfo.voicePitch = stream.readFloat(7) * 1.5f + 0.5f;
            }
        } else if (header.classId == 17 || header.classId == 18) {
            event.hasAudio = true;
            event.audioProfileId = (int)stream.readUnsigned(11);
            if (header.classId == 18 && stream.readFlag()) {
                stream.readFloat(8);
                stream.readFloat(8);
                stream.readFloat(8);
                stream.readFlag();
            }
            if (header.classId == 18) {
                event.audioPosition = stream.readCompressedPoint(compressionPoint, 0.5f);
                event.audioHasPosition = true;
            }
        } else if (header.classId == 20) {
            event.hasAudio = true;
            event.audioTargetId = (uint16_t)stream.readUnsigned(9);
            // SimTargetAudioEvent::unpack: a 10-bit string id, then the
            // description's 11-bit id behind a flag.
            stream.readUnsigned(10); // file tag
            event.audioProfileId = stream.readFlag() ? (int)stream.readUnsigned(11) : -1;
            if (stream.readFlag()) {
                event.audioPosition = stream.readCompressedPoint(compressionPoint, 0.5f);
                event.audioHasPosition = true;
            }
            stream.readFlag(); // update sound
        } else if (header.classId == 21) {
            // SimVoiceStreamEvent. GSM 06.10 (codec 3) frames are 33 bytes
            // and represent 20 ms of 8 kHz mono PCM.
            event.hasVoiceStream = true;
            event.voiceSequence = (uint8_t)stream.readUnsigned(7);
            event.voiceCodec = (uint8_t)stream.readUnsigned(2);
            event.voiceStream = (uint8_t)stream.readUnsigned(2);
             event.voiceClientId = includesVoiceClientId ? stream.readU32() : defaultVoiceClientId;
            event.voiceEndOfStream = stream.readFlag();
            const uint32_t frameCount = event.voiceEndOfStream ? stream.readUnsigned(5) : 1;
            if (event.voiceCodec != 3 || frameCount > 6 ||
                stream.remainingBits() < frameCount * 33u * 8u)
                return false;
            event.voiceFrames.resize(frameCount);
            for (auto& frame : event.voiceFrames)
                for (uint8_t& byte : frame) byte = stream.readU8();
        } else if (header.classId == 10) {
            stream.readRange(0, 3); // RemoveClientTargetTypeEvent
        } else if (header.classId == 11) {
            stream.readFlag(); // ResetClientTargetsEvent: client targets only
        } else if (header.classId == 15) {
            event.hasSensorGroup = true;
            event.sensorGroup = (uint8_t)stream.readUnsigned(5);
        } else if (header.classId == 25) {
            event.hasTargetTo = true;
            if (stream.readFlag()) {
                event.targetToHasTarget = true;
                event.targetToId = (uint16_t)stream.readUnsigned(9);
            }
            if (stream.readFlag()) {
                event.targetToHasPosition = true;
                event.targetToPosition = {stream.readF32(), stream.readF32(), stream.readF32()};
            }
            event.targetToAssign = stream.readFlag();
        } else {
            // Unknown event payload lengths are class-specific; do not guess
            // and desynchronize the following event list.
            return false;
        }
        event.endBit = stream.position();
        events.push_back(std::move(event));
        more = stream.readFlag();
    }
    return !stream.failed();
}

bool readServerPacketEvents(V12BitStream& stream, NetStringTable& strings,
                            std::vector<ServerEvent>& events,
                            ServerGameState* state,
                            V12Vec3* compressionPoint,
                            size_t* eventsEnd,
                            const GhostTracker* knownGhosts) {
    stream.setStringBuffer(true);
    // NetConnection sends two independent rate flags, with two 10-bit
    // values only when each flag is present. A normal packet with no
    // rate changes has no fields between the flags and the move ACK.
    RateInfo rates;
    if (!readRateInfo(stream, rates)) return false;

    const uint32_t lastMoveAck = stream.readUnsigned(32);
    if (state) state->lastMoveAck = lastMoveAck;
    if (stream.readFlag()) {
        if (stream.readFlag()) {
            const float value = stream.readFloat(7);
            if (state) { state->damageFlash = value; state->hasDamageFlash = true; }
        }
        if (stream.readFlag()) {
            const float value = stream.readFloat(7) * 1.5f;
            if (state) { state->whiteOut = value; state->hasWhiteOut = true; }
        }
    }
    if (stream.readFlag()) {
        stream.readFlag(); // self locked
        stream.readFlag(); // self homed
    }
    if (stream.readFlag()) {
        const bool tracking = stream.readFlag();
        if (tracking) {
            stream.readF32();
            stream.readF32();
            stream.readF32();
        }
        const uint32_t seekerMode = stream.readRange(0, 2);
        if (seekerMode == 1 && stream.readFlag()) stream.readUnsigned(10);
        else if (seekerMode == 2) {
            stream.readF32();
            stream.readF32();
            stream.readF32();
        }
    }
    stream.readFlag(); // pinged
    stream.readFlag(); // jammed
    if (stream.readFlag()) {
        if (state) state->controlPresent = true;
        const bool dirty = stream.readFlag();
        if (state) state->controlDirty = dirty;
        V12Vec3 origin;
        if (dirty) {
            const uint16_t index = (uint16_t)stream.readUnsigned(10);
            const auto* ghost = knownGhosts ? knownGhosts->get(index) : nullptr;
            // The payload is unframed. Only decode the observer Camera layout
            // when its class is already known from ghost creation.
            if (!ghost || ghost->classId != 4) return false;
            const size_t controlStart = stream.position();
            stream.readF32(); // ShapeBase energy
            stream.readF32(); // ShapeBase recharge rate
            origin = stream.readPoint3F();
            const float pitch = stream.readF32();
            const float yaw = stream.readF32();
            const uint32_t mode = stream.readRange(0, 4);
            if (mode > 4) return false;
            std::optional<ObserverCameraOrbit> orbit;
            if (mode == 3 || mode == 4) {
                auto& fields = orbit.emplace();
                fields.minimum = stream.readF32();
                fields.maximum = stream.readF32();
                fields.current = stream.readF32();
                if (mode == 3) {
                    fields.observeThrough = stream.readFlag();
                    fields.target = static_cast<uint16_t>(stream.readUnsigned(10)); // zero is a valid index
                } else {
                    fields.point = stream.readCompressedPoint(compressionPoint ? *compressionPoint : V12Vec3{});
                }
                const auto& p = fields.point;
                if (!std::isfinite(fields.minimum) || !std::isfinite(fields.maximum) ||
                    !std::isfinite(fields.current) || fields.minimum < 0.f ||
                    fields.maximum < fields.minimum || fields.maximum > 10000.f ||
                    !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
                    orbit.reset(); // keep the validated camera anchor, not an invalid orbit
            }
            if (!std::isfinite(origin.x) || !std::isfinite(origin.y) || !std::isfinite(origin.z) ||
                !std::isfinite(pitch) || !std::isfinite(yaw)) return false;
            if (state) {
                state->controlGhost = index;
                state->controlStartBit = controlStart;
                state->controlEndBit = stream.position();
                state->hasCameraTransform = true;
                state->cameraPitch = pitch;
                state->cameraYaw = yaw;
                state->cameraOrbit = orbit;
            }
        } else {
            origin = stream.readPoint3F();
        }
        if (compressionPoint) *compressionPoint = origin;
        if (state) {
            state->compressionPoint = origin;
            state->hasCompressionPoint = true;
        }
    }
    while (stream.readFlag()) {
        const int index = (int)stream.readUnsigned(4);
        const uint32_t mask = stream.readU32();
        if (state) state->targetVisibleToggles.push_back({index, mask});
    }
    if (stream.readFlag()) {
        const uint8_t fov = (uint8_t)stream.readUnsigned(8);
        if (state) {
            state->hasCameraFov = true;
            state->cameraFov = fov;
        }
    }
    if (stream.failed()) return false;
    const bool result = readServerEvents(stream, strings, events,
                                         compressionPoint ? *compressionPoint : V12Vec3{});
    if (eventsEnd) *eventsEnd = stream.position();
    return result;
}

bool NetStringTable::set(uint16_t id, std::string value) {
    if (id >= 4096) return false;
    values[id] = std::move(value);
    return true;
}

bool NetStringTable::erase(uint16_t id) {
    if (id >= 4096) return false;
    values.erase(id);
    return true;
}

const std::string* NetStringTable::get(uint16_t id) const {
    auto it = values.find(id);
    return it == values.end() ? nullptr : &it->second;
}

std::vector<std::pair<uint16_t, std::string>> NetStringTable::entries() const {
    std::vector<std::pair<uint16_t, std::string>> result;
    result.reserve(values.size());
    for (const auto& [id, value] : values) result.emplace_back(id, value);
    return result;
}

} // namespace V12
