#pragma once

#include "net/v12_events.h"
#include "net/v12_protocol.h"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <vector>
#include <unistd.h>
#include "platform/windows_compat.h"
#include <zlib.h>

namespace V12 {

// The body is copied from a 25034 live session and the startup snapshot uses
// the 25034 registry. Target metadata alone cannot convert either of them.
inline constexpr uint32_t NativeRecordingTag = 0x00330004u;
inline constexpr bool supportsNativeRecordingTarget(uint32_t build, uint32_t tag) {
    return build == 25034 && tag == NativeRecordingTag;
}
inline bool supportsNativeRecordingTarget() {
    return supportsNativeRecordingTarget(T2Version::build(), T2Version::demoTag());
}

// Native 25034 writer for spectator and active-player connections. It has no
// dependency on a stock .rec or executable. Seed from the verified initial
// world transfer; apply intervening state packets at tick zero to establish
// the live world when Record was pressed.
class ObserverDemoRecording {
public:
    struct GhostRecord {
        enum class Operation { Create, Update, Delete };
        unsigned index, begin, end;
        Operation operation;
    };

    bool needsSeed() const { return !seedReady && !unsupported; }
    bool recording() const { return active; }
    bool ready() const { return seedReady && !unsupported && historyUsable; }

    void invalidate() {
        unsupported = true;
        active = false;
        history.clear();
        timeline.clear();
    }

    void packet(std::span<const uint8_t> bytes, size_t headerBits,
                const ServerGameState& state, const std::vector<ServerEvent>& events,
                const NetStringTable& strings, const GhostTracker& ghosts,
                const std::vector<V12BitStream::StringSpan>& text, double now) {
        if (unsupported) return;
        if (seedReady) {
            // A mission replacement needs a new set of opening ghosts.
            for (const auto& e : events)
                if ((e.hasGhostingMessage && (e.ghostMessage == 0 || e.ghostMessage == 2)) ||
                    (e.classId == 9 && !e.arguments.empty() && e.arguments.front() == "MissionStartPhase1"))
                    return invalidate();
            if (state.lastMoveAck != 0) return invalidate();
            if (state.hasCameraFov && state.cameraFov > 0) fov = state.cameraFov;
            const bool privateMessage = std::any_of(events.begin(), events.end(), [](const auto& event) {
                if (event.hasVoiceStream || event.classId == 22) return true;
                if (event.classId != 9 || event.arguments.empty()) return false;
                const auto& args = event.arguments;
                return std::any_of(args.begin(), args.begin() + std::min<size_t>(2, args.size()), [](const auto& name) {
                    return name == "ChatMessage" || name == "CannedChatMessage" || name == "TeamMessage" ||
                           name == "ServerChatMessage" || name == "ServerMessageChat" || name == "ServerMessageTeam";
                });
            });
            // Do not carry user chat or voice from before the record key into
            // a file, nor silently write an opening state with missing packets.
            if (privateMessage || historySize + bytes.size() > MaxHistory) {
                history.clear();
                historyUsable = false;
            }
            if (active) {
                advance(now);
                if (!active) return;
                emitPacket(bytes, headerBits);
                if (timeline.size() > MaxTimeline) return invalidate();
            }
            if (historyUsable) {
                history.emplace_back(Packet{std::vector<uint8_t>(bytes.begin(), bytes.end()), headerBits, fov});
                historySize += bytes.size();
            }
            return;
        }
        if (state.lastMoveAck != 0) return invalidate();
        if (state.hasCameraFov && state.cameraFov > 0) fov = state.cameraFov;
        if (state.hasCameraTransform) {
            cameraId = state.controlGhost;
            copyBits(camera = {}, bytes, state.controlStartBit, state.controlEndBit);
        }
        bool complete = false;
        for (const auto& event : events) {
            if (event.guaranteed) {
                const unsigned delta = (event.sequence - nextEvent) & 127u;
                if (delta >= 64u) continue; // already applied
                if (delta != 0) return invalidate(); // don't serialize a partial join
                ++nextEvent;
            }
            if (event.hasDatablock) {
                auto& bits = datablocks[event.datablockObject];
                if (!standalone(bits = {}, bytes, event.startBit, event.endBit, text)) return invalidate();
            }
            if (event.hasGhostAlways && event.ghostAlwaysHasData) {
                if (state.hasCompressionPoint && (state.compressionPoint.x != 0 ||
                    state.compressionPoint.y != 0 || state.compressionPoint.z != 0))
                    return invalidate();
                auto& initial = openingGhosts[event.ghostAlwaysIndex];
                initial.first = event.ghostAlwaysClass;
                if (!standalone(initial.second = {}, bytes, event.startBit + 18, event.endBit, text))
                    return invalidate();
            }
            if (event.hasGhostingMessage && event.ghostMessage == 3) ghostEpoch = event.ghostSequence;
            if (event.classId == 9 && event.arguments.size() == 3 && event.arguments.front() == "MissionStartPhase3") {
                std::filesystem::path mission(event.arguments[2]);
                openingMission = mission.extension() == ".mis" ? mission.stem().string() : mission.filename().string();
                complete = true;
            }
        }
        if (!complete) return;
        if (datablocks.size() < 5 || openingGhosts.size() < 5 ||
                ghosts.entries().size() != openingGhosts.size() || !openingGhosts.contains(cameraId) ||
                camera.sizeBits() == 0 || !ghostEpoch)
            return invalidate();
        for (const auto& ghost : ghosts.entries()) {
            const auto it = openingGhosts.find(ghost.index);
            if (it == openingGhosts.end() || it->second.first != ghost.classId) return invalidate();
        }
        parity = (bytes.front() >> 1) & 1u;
        openingStrings = strings;
        seedReady = true;
    }

    // The full GameConnection parser validates active-player packets and
    // supplies raw spans from the same decoder that drives the live scene.
    // Establish the startup world before ordinary ghosts are scoped; the
    // tick-zero history then establishes their current lifetimes and control.
    void livePacket(std::span<const uint8_t> bytes, size_t headerBits,
                    const std::vector<V12BitStream::StringSpan>& text,
                    const std::map<int, std::string>& tags,
                    std::span<const std::array<unsigned, 3>> dbs,
                    std::span<const std::array<unsigned, 4>> ghosts,
                    size_t ghostCount, bool zeroCompression,
                    unsigned next, unsigned epoch, bool startupComplete,
                    bool hasPlayerControl, bool privateMessage, bool missionBoundary,
                    bool isFirstPerson, float currentFov, std::span<const GhostRecord> lifetime = {}) {
        playerSession = true;
        if (unsupported) return;
        if (missionBoundary) return invalidate();
        if (currentFov > 0) fov = currentFov;
        firstPerson = isFirstPerson;
        havePlayer = havePlayer || hasPlayerControl;
        if (!seedReady) {
            if (privateMessage) return invalidate();
            for (const auto& [object, from, to] : dbs) {
                // Strip live transfer progress from the initial snapshot.
                // Retail .rec datablocks carry 0/0 here; leaving the live
                // index/total prevents stock loading the PlayerData animations.
                constexpr unsigned ProgressOffset = 1 + 11 + 7; // present, object ID, class
                constexpr unsigned ProgressBits = 11 + 12; // transfer index, total
                constexpr unsigned HeaderBits = ProgressOffset + ProgressBits;
                if (from > to || to - from < HeaderBits || to > bytes.size() * 8)
                    return invalidate();
                auto& block = datablocks[object];
                copyBits(block = {}, bytes, from, from + ProgressOffset);
                block.writeUnsigned(0, ProgressBits);
                if (!standalone(block, bytes, from + HeaderBits, to, text)) return invalidate();
            }
            for (const auto& [id, classId, from, to] : ghosts) {
                if (!zeroCompression ||
                    !standalone(openingGhosts[id].second = {}, bytes, from, to, text))
                    return invalidate();
                openingGhosts[id].first = classId;
            }
            if (epoch) ghostEpoch = epoch;
            if (!startupComplete) return;
            if (datablocks.size() < 5 || openingGhosts.size() < 5 ||
                openingGhosts.size() != ghostCount || !ghostEpoch) return invalidate();
            parity = (bytes.front() >> 1) & 1u;
            for (const auto& [id, value] : tags) openingStrings.set(id, value);
            nextEvent = next;
            seedReady = true;
            return;
        }
        if (privateMessage || historySize + bytes.size() > MaxHistory) {
            history.clear();
            historyUsable = false;
        }
        if (active) {
            emitPacket(bytes, headerBits, lifetime);
            if (timeline.size() > MaxTimeline) return invalidate();
        }
        if (historyUsable) {
            if (historySize + bytes.size() + lifetime.size_bytes() > MaxHistory) {
                history.clear();
                historyUsable = false;
                return;
            }
            history.emplace_back(Packet{std::vector<uint8_t>(bytes.begin(), bytes.end()), headerBits,
                                        fov, firstPerson, {lifetime.begin(), lifetime.end()}});
            historySize += bytes.size() + lifetime.size_bytes();
        }
    }

    // demoValues: the client's saved state ($DemoValue0.. as the stock
    // saveDemoSettings stores it), written for playback to restore. Empty
    // keeps a neutral default state.
    bool start(std::string path, const std::string& mission, uint32_t crc, double now,
               const std::vector<std::string>& demoValues = {}) {
        if (!supportsNativeRecordingTarget()) return false;
        const auto& map = mission.empty() ? openingMission : mission;
        if (!ready() || active || (playerSession && !havePlayer) || map.empty() || map.size() > 127 || !crc) return false;
        destination = std::move(path);
        seed = {};
        const auto u = [&](uint32_t v) { seed.writeUnsigned(v, 32); };
        const auto f = [&](bool v) { seed.writeFlag(v); };
        for (int i = 0; i < 1024; ++i) {
            const auto* str = openingStrings.get(i);
            f(str != nullptr);
            if (str && !seed.writeHuffmanString(*str)) return false;
        }
        u(static_cast<uint32_t>(datablocks.size()));
        for (const auto& [id, bits] : datablocks) { f(true); append(seed, bits); }
        f(false);
        seed.writeUnsigned(!playerSession || firstPerson, 8);
        for (int i = 0; i < 23; ++i) u(0);
        if (!demoValues.empty()) {
            for (const auto& value : demoValues) {
                f(true);
                // Stream::writeString keeps at most 255 characters.
                seed.writeHuffmanString(value.substr(0, 255));
            }
        } else {
            for (const char* value : {playerSession ? "Standard\t\t\t0\t0\t" : "Observer\t\t\t0\t0\t", "0", "", "",
                    "0\t\t\t\t0\t0\t0", "0\t\t\t\t0\t0\t0", "0\tCTFGame\t0", "0\t0", "", "", "", "", "", "", "",
                    "", "", "", "-20"}) {
                f(true);
                seed.writeHuffmanString(value);
            }
        }
        f(false);
        u(UINT32_MAX);
        for (int i = 0; i < 1024 + 512; ++i) f(false);
        for (int i = 0; i < 36; ++i) u(0);
        u(parity); u(0); seed.writeUnsigned(1, 8);
        u(0); u(0); u(0); u(0);
        u(nextEvent); f(false); u(ghostEpoch);
        for (const auto& [id, initial] : openingGhosts) {
            f(true); seed.writeUnsigned(id, 10); seed.writeUnsigned(initial.first, 7);
            append(seed, initial.second);
        }
        f(false);
        if (playerSession) u(UINT32_MAX); // Player is created and assigned by the tick-zero history.
        else { u(cameraId); append(seed, camera); }
        if (!seed.writeHuffmanString(map)) return false;
        u(crc);
        for (int i = 0; i < 2; ++i) {
            seed.writeUnsigned(0, 8);
            for (int j = 0; j < 4; ++j) u(0);
        }
        timeline.clear();
        startTime = now;
        sequence = ticks = lastPacket = 0;
        activeMoveBase.reset();
        rebasedAck = 0;
        emittedGhosts.reset();
        for (const auto& [id, initial] : openingGhosts) emittedGhosts.set(id);
        const auto currentFov = fov;
        const auto currentFirstPerson = firstPerson;
        for (const auto& prior : history) {
            fov = prior.fov;
            firstPerson = prior.firstPerson;
            emitPacket(prior.bytes, prior.headerBits, prior.lifetime);
            if (unsupported) return false;
        }
        fov = currentFov;
        firstPerson = currentFirstPerson;
        active = true;
        return true;
    }

    // The live GameConnection produces one of these per accepted input tick.
    // Copy and rebase its ID instead of generating neutral spectator moves.
    void liveMove(std::array<uint8_t, 64> move, uint32_t id) {
        if (!active || !playerSession) return;
        if (!activeMoveBase) activeMoveBase = id;
        if (id != *activeMoveBase + ticks || ticks >= MaxTicks) return invalidate();
        for (unsigned byte = 0; byte < 4; ++byte) move[48 + byte] = (ticks >> (8 * byte)) & 0xff;
        block(2, move);
        ++ticks;
        if (timeline.size() > MaxTimeline) return invalidate();
    }

    // Returns the exact written filename. Never overwrites another recording.
    std::string stop(double now) {
        if (!active) return {};
        if (!playerSession) advance(now);
        if (!active) return {};
        active = false;
        if (!ticks || !sequence) { timeline.clear(); return {}; }
        const auto file = makeFile();
        timeline.clear();
        if (file.empty()) return {};
        namespace fs = std::filesystem;
        std::error_code error;
        fs::create_directories(fs::path(destination).parent_path(), error);
        if (error) return {};
        std::string temp = destination + ".tmp.XXXXXX";
        const int fd = torch_mkstemp(temp.data());
        if (fd < 0) return {};
        FILE* out = fdopen(fd, "wb");
        bool ok = false;
        if (out) {
            ok = fwrite(file.data(), 1, file.size(), out) == file.size();
            if (fclose(out) != 0) ok = false;
        } else close(fd);
        if (ok) {
            fs::create_hard_link(temp, destination, error);
            ok = !error;
        }
        fs::remove(temp, error);
        return ok ? destination : std::string{};
    }

private:
    struct Packet {
        std::vector<uint8_t> bytes;
        size_t headerBits;
        float fov;
        bool firstPerson = true;
        std::vector<GhostRecord> lifetime{};
    };
    static constexpr size_t MaxHistory = 8 * 1024 * 1024;
    static constexpr size_t MaxTimeline = 32 * 1024 * 1024;
    static constexpr unsigned KeepAliveTicks = 12;
    static constexpr unsigned MaxTicks = 6 * 60 * 60 * 1000 / 32;

    static void copyBits(V12BitWriter& out, std::span<const uint8_t> bytes, size_t begin, size_t end) {
        for (size_t base = begin; base < end; base += 32) {
            const auto count = std::min<size_t>(32, end - base);
            V12BitStream read(bytes.data(), bytes.size(), base);
            out.writeUnsigned(read.readUnsigned(static_cast<int>(count)), static_cast<int>(count));
        }
    }
    static void append(V12BitWriter& out, const V12BitWriter& in) {
        out.writeBits(in.data().data(), in.sizeBits());
    }
    static bool standalone(V12BitWriter& out, std::span<const uint8_t> bytes,
                           size_t from, size_t to, const std::vector<V12BitStream::StringSpan>& text) {
        if (from > to || to > bytes.size() * 8) return false;
        for (const auto& str : text) {
            if (str.start < from || str.end > to) continue;
            copyBits(out, bytes, from, str.start);
            if (!out.writeHuffmanString(str.value)) return false;
            from = str.end;
        }
        copyBits(out, bytes, from, to);
        return true;
    }
    void block(unsigned kind, std::span<const uint8_t> bytes) {
        unsigned packed = (kind << 12) | static_cast<unsigned>(bytes.size());
        timeline.push_back(packed & 255);
        timeline.push_back(packed >> 8);
        timeline.insert(timeline.end(), bytes.begin(), bytes.end());
    }
    void stateInfo() {
        const auto a = std::bit_cast<uint32_t>(fov);
        const std::array<uint8_t, 8> info{static_cast<uint8_t>(firstPerson), 0, 0, 0,
            static_cast<uint8_t>(a), static_cast<uint8_t>(a >> 8),
            static_cast<uint8_t>(a >> 16), static_cast<uint8_t>(a >> 24)};
        block(3, info);
    }
    void packetHeader(V12BitWriter& p) {
        p.writeUnsigned(1u | (parity << 1) | ((++sequence & 511u) << 2), 25);
    }
    void emitPacket(std::span<const uint8_t> source, size_t headerBits,
                    std::span<const GhostRecord> lifetime = {}) {
        V12BitStream input(source.data(), source.size(), headerBits);
        RateInfo rate;
        if (!readRateInfo(input, rate) || input.remainingBits() < 32) return invalidate();
        const auto ack = input.position();
        V12BitWriter p;
        packetHeader(p);
        copyBits(p, source, headerBits, ack);
        const uint32_t sourceAck = input.readUnsigned(32);
        if (playerSession && activeMoveBase && sourceAck >= *activeMoveBase)
            rebasedAck = std::max(rebasedAck, std::min(ticks, sourceAck - *activeMoveBase));
        p.writeUnsigned(playerSession ? rebasedAck : (ticks == 0 ? 0 : ticks - 1), 32);
        size_t copyFrom = ack + 32, previous = copyFrom;
        for (const auto& ghost : lifetime) {
            if (ghost.index >= emittedGhosts.size() || ghost.begin < previous ||
                ghost.begin >= ghost.end || ghost.end > source.size() * 8) return invalidate();
            previous = ghost.end;
            const bool present = emittedGhosts[ghost.index];
            switch (ghost.operation) {
            case GhostRecord::Operation::Delete:
                if (present) {
                    emittedGhosts.reset(ghost.index);
                } else {
                    // Torch de-scopes some pre-roll ghosts that were never sent.
                    // Stock replay only supports deletes against a known ghost.
                    copyBits(p, source, copyFrom, ghost.begin);
                    copyFrom = ghost.end;
                }
                break;
            case GhostRecord::Operation::Create:
                if (present) return invalidate();
                emittedGhosts.set(ghost.index);
                break;
            case GhostRecord::Operation::Update:
                if (!present) return invalidate();
                break;
            }
        }
        copyBits(p, source, copyFrom, source.size() * 8);
        block(0, p.data());
        stateInfo();
        lastPacket = ticks;
    }
    void advance(double now) {
        const double elapsed = std::max(0., now - startTime);
        if (!std::isfinite(elapsed) || elapsed * 1000 / 32 > MaxTicks) return invalidate();
        const auto target = static_cast<unsigned>(elapsed * 1000 / 32);
        while (ticks < target) {
            std::array<uint8_t, 64> move{};
            move[0] = move[4] = move[8] = 16;
            block(2, move);
            if (++ticks - lastPacket >= KeepAliveTicks) {
                V12BitWriter p;
                packetHeader(p);
                p.writeUnsigned(0, 2); // rate flags
                p.writeUnsigned(ticks - 1, 32);
                p.writeUnsigned(0, 11); // no game state changes/events/ghosts
                block(0, p.data());
                stateInfo();
                lastPacket = ticks;
            }
            if (timeline.size() > MaxTimeline) return invalidate();
        }
    }
    std::vector<uint8_t> makeFile() const {
        z_stream zs{};
        if (deflateInit2(&zs, 6, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) return {};
        std::vector<uint8_t> compressed(deflateBound(&zs, timeline.size()));
        zs.next_in = const_cast<Bytef*>(timeline.data());
        zs.avail_in = static_cast<uInt>(timeline.size());
        zs.next_out = compressed.data();
        zs.avail_out = static_cast<uInt>(compressed.size());
        const auto status = deflate(&zs, Z_FINISH);
        const auto bytes = zs.total_out;
        deflateEnd(&zs);
        if (status != Z_STREAM_END) return {};
        std::vector<uint8_t> file{17};
        const std::string ident = "Tribes2 Recording";
        file.insert(file.end(), ident.begin(), ident.end());
        for (uint32_t v : {NativeRecordingTag, ticks * 32u, static_cast<uint32_t>(seed.data().size())})
            for (int i = 0; i < 4; ++i) file.push_back((v >> (i * 8)) & 255u);
        file.insert(file.end(), seed.data().begin(), seed.data().end());
        file.insert(file.end(), compressed.begin(), compressed.begin() + bytes);
        return file;
    }

    bool seedReady = false, active = false, unsupported = false, historyUsable = true;
    unsigned parity = 0, nextEvent = 0, ghostEpoch = 0, sequence = 0, ticks = 0, lastPacket = 0;
    bool playerSession = false, havePlayer = false, firstPerson = true;
    std::optional<uint32_t> activeMoveBase;
    uint32_t rebasedAck = 0;
    std::bitset<1024> emittedGhosts;
    unsigned cameraId = 0;
    double startTime = 0;
    float fov = 90;
    NetStringTable openingStrings;
    std::map<uint16_t, V12BitWriter> datablocks;
    std::map<uint16_t, std::pair<uint8_t, V12BitWriter>> openingGhosts;
    V12BitWriter camera, seed;
    size_t historySize = 0;
    std::vector<Packet> history;
    std::vector<uint8_t> timeline;
    std::string destination, openingMission;
};
} // namespace V12
