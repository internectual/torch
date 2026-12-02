#pragma once

#include "net/v12_bitstream.h"
#include "net/v12_datablocks.h"
#include "net/v12_ghosts.h"
#include <optional>

#include <cstdint>
#include <array>
#include <utility>
#include <string>
#include <unordered_map>
#include <vector>
#include <map>

namespace V12 {

constexpr int EventClassBits = 6;
constexpr int EventClassFirst = 255;
constexpr int EventSequenceBits = 7;

class NetStringTable;

struct EventHeader {
    bool guaranteed = false;
    bool sequential = false;
    uint8_t classId = 0;
    uint8_t sequence = 0;
};

struct ServerEvent {
    bool guaranteed = false;
    uint8_t sequence = 0;
    uint8_t classId = 0;
    size_t startBit = 0, endBit = 0;
    std::string message;
    bool hasGhostingMessage = false;
    uint32_t ghostSequence = 0;
    uint8_t ghostMessage = 0;
    uint16_t ghostCount = 0;
    bool hasDatablock = false;
    bool datablockProcess = false;
    uint16_t datablockObject = 0;
    uint8_t datablockClass = 0;
    uint16_t datablockIndex = 0;
    uint16_t datablockTotal = 0;
    std::string datablockClassName;
    DecodedDataBlock datablockData;
    bool hasGhostAlways = false;
    uint16_t ghostAlwaysIndex = 0;
    uint8_t ghostAlwaysClass = 0;
    bool ghostAlwaysHasData = false;
    std::optional<PlayerGhostState> ghostAlwaysState;
    struct TargetInfo {
        uint16_t targetId = 0;
        bool hasName = false;
        bool hasSkin = false;
        bool hasSkinPreference = false;
        bool hasVoice = false;
        bool hasType = false;
        std::string name;
        std::string skin;
        std::string skinPreference;
        std::string voice;
        std::string type;
        bool hasSensorGroup = false;
        int sensorGroup = 0;
        bool hasDataBlockId = false;
        int dataBlockId = -2;
        bool hasRenderFlags = false;
        int renderFlags = 0;
        bool hasVoicePitch = false;
        float voicePitch = 1.0f;
    } targetInfo;
    bool hasTargetInfo = false;
    bool hasTargetFree = false;
    uint16_t targetFreeId = 0;
    bool hasServerTarget = false;
    int serverTargetId = -1;
    V12Vec3 serverTargetPosition{};
    bool hasTargetTo = false;
    bool targetToHasTarget = false;
    uint16_t targetToId = 0;
    bool targetToHasPosition = false;
    V12Vec3 targetToPosition{};
    bool targetToAssign = false;
    bool hasAudio = false;
    bool audioHasPosition = false;
    int audioProfileId = -1;
    uint16_t audioTargetId = 0;
    V12Vec3 audioPosition{};
    bool hasVoiceStream = false;
    uint8_t voiceSequence = 0;
    uint8_t voiceCodec = 0;
    uint8_t voiceStream = 0;
    uint32_t voiceClientId = 0;
    bool voiceEndOfStream = false;
    std::vector<std::array<uint8_t, 33>> voiceFrames;
    bool hasMissionCrc = false;
    uint32_t missionCrc = 0;
    std::vector<std::string> arguments;      // tags expanded to text
    std::vector<std::string> rawArguments;   // as sent
    std::vector<bool> taggedArguments;
    bool hasSensorGroup = false;
    uint8_t sensorGroup = 0;
    bool hasSensorGroupColor = false;
    uint8_t sensorColorGroup = 0;
    uint32_t sensorColorUpdateMask = 0;
    std::array<uint32_t, 32> sensorColors{};
};

struct ObserverCameraOrbit {
    std::optional<uint16_t> target;
    V12Vec3 point{};
    float minimum = 0, maximum = 0, current = 0;
    bool observeThrough = false;
};
struct ServerGameState {
    uint32_t lastMoveAck = 0;
    float damageFlash = 0;
    float whiteOut = 0;
    bool hasDamageFlash = false;
    bool hasWhiteOut = false;
    bool controlPresent = false;
    bool controlDirty = false;
    uint16_t controlGhost = 0;
    size_t controlStartBit = 0, controlEndBit = 0;
    V12Vec3 compressionPoint{};
    bool hasCompressionPoint = false;
    bool hasCameraTransform = false;
    float cameraPitch = 0.0f;
    float cameraYaw = 0.0f;
    std::optional<ObserverCameraOrbit> cameraOrbit; // set only by full OrbitObject/OrbitPoint Camera data
    bool hasCameraFov = false;
    uint8_t cameraFov = 0;
    // The VisibleToSensor toggles: a 32-target word index (4 bits) and the
    // targets in it whose visibility changed.
    std::vector<std::pair<int, uint32_t>> targetVisibleToggles;
};

// Event packets contain two lists: unguaranteed events first, then guaranteed
// events. The continuation bit for each list is consumed by the caller.
bool readEventHeader(V12BitStream& stream, bool guaranteedPhase, EventHeader& header);
void writeEventHeader(V12BitWriter& writer, bool guaranteedPhase,
                      const EventHeader& header, bool sequential = false);

class NetStringTable {
public:
    std::pair<uint16_t, bool> getOrAdd(const std::string& value);
    bool set(uint16_t id, std::string value);
    bool erase(uint16_t id);
    const std::string* get(uint16_t id) const;
    std::vector<std::pair<uint16_t, std::string>> entries() const;
    void clear() { values.clear(); }
    size_t size() const { return values.size(); }

private:
    std::unordered_map<uint16_t, std::string> values;
};

bool readServerEvents(V12BitStream& stream, NetStringTable& strings,
                      std::vector<ServerEvent>& events,
                      const V12Vec3& compressionPoint = {},
                      bool includesVoiceClientId = true,
                      uint32_t defaultVoiceClientId = 0);
bool readServerPacketEvents(V12BitStream& stream, NetStringTable& strings,
                            std::vector<ServerEvent>& events,
                            ServerGameState* state = nullptr,
                            V12Vec3* compressionPoint = nullptr,
                            size_t* eventsEnd = nullptr,
                            const GhostTracker* knownGhosts = nullptr);

} // namespace V12
