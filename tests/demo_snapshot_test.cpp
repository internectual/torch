#include "game/demo.h"
#include "core/console.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cmath>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

// Demo parsing logs errors through Console. Keep this test independent from the
// engine and script runtime, which are not needed to exercise parser state.
Console::Console() : impl(nullptr) {}
Console::~Console() {}

Console& Console::instance() {
    static Console console;
    return console;
}

// Set TORCH_TEST_VERBOSE to see parser diagnostics.
void Console::printf(LogLevel, const char* format, ...) {
    static const bool verbose = std::getenv("TORCH_TEST_VERBOSE") != nullptr;
    if (!verbose) return;
    va_list args;
    va_start(args, format);
    std::vfprintf(stderr, format, args);
    std::fputc('\n', stderr);
    va_end(args);
}

static bool check(bool value, const char* expression) {
    if (!value) std::cerr << "failed: " << expression << "\n";
    return value;
}

#define CHECK(expr) if (!check((expr), #expr)) return 1

static std::vector<DemoBlock> readBlocks(DemoParser& parser, int count) {
    std::vector<DemoBlock> blocks;
    for (int i = 0; i < count; ++i) {
        std::unique_ptr<DemoBlock> block(parser.nextBlock());
        if (!block) break;
        blocks.push_back(*block);
    }
    return blocks;
}

static bool sameBlocks(const std::vector<DemoBlock>& left,
                       const std::vector<DemoBlock>& right) {
    if (left.size() != right.size()) return false;
    for (size_t i = 0; i < left.size(); ++i) {
        if (left[i].index != right[i].index || left[i].type != right[i].type ||
            left[i].size != right[i].size || left[i].data != right[i].data)
            return false;
    }
    return true;
}

int main(int argc, char** argv) {
    CHECK(argc == 2);

    {
        // collectMove admits at most MaxMoveQueueSize + 1 unacknowledged
        // moves; past that the recorded input history is discarded for good.
        using PlayerPrediction::Move;
        auto moves = [](int n) { return std::vector<Move>(n); };
        RecordedMoveQueue q;
        q.reset(100, moves(10));
        CHECK(q.available && q.nextMoveId == 110);
        for (int i = 0; i < 36; ++i) CHECK(q.admit(Move{}));
        CHECK(q.nextMoveId - q.lastMoveAck == RecordedMoveQueue::MaxPending);
        q.acknowledge(120);
        CHECK(q.admit(Move{}));
        RecordedMoveQueue full;
        full.reset(0, moves(46));
        CHECK(full.available);
        CHECK(!full.admit(Move{}));
        full.acknowledge(40);
        CHECK(!full.available && !full.admit(Move{}));
        RecordedMoveQueue overflow;
        overflow.reset(0, moves(47));
        CHECK(!overflow.available);
    }

    {
        // GameConnection's client move list: each tick the control object
        // processes the moves after the last one it processed; a control
        // object update rewinds that to the server's ack so the
        // unacknowledged moves replay from the server's state.
        using PlayerPrediction::Move;
        auto move = [](float x) { Move m; m.x = x; return m; };
        RecordedMoveQueue q;
        q.reset(10, {move(1), move(2)});
        CHECK(q.takeClientMoves().empty());
        CHECK(q.admit(move(3)) && q.admit(move(4)));
        auto taken = q.takeClientMoves();
        CHECK(taken.size() == 2 && taken[0].x == 3 && taken[1].x == 4);
        q.acknowledge(12);
        CHECK(q.moves.size() == 2 && q.firstMoveIndex == 12);
        CHECK(q.admit(move(5)));
        q.controlObjectUpdated();
        taken = q.takeClientMoves();
        CHECK(taken.size() == 3 && taken[0].x == 3 && taken[2].x == 5);
        CHECK(q.takeClientMoves().empty());
    }

    {
        // The server assigns fixed HUD IDs by item type, but weapon-add events
        // arrive in inventory slot order. The display order must preserve that
        // arrival sequence, and removals close the corresponding visual slot.
        DemoParser weaponOrder;
        weaponOrder.handleHudRemoteCommand("setWeaponsHudBitmap",
            {"setWeaponsHudBitmap", "0", "Blaster", "gui/hud_blaster"});
        weaponOrder.handleHudRemoteCommand("setWeaponsHudBitmap",
            {"setWeaponsHudBitmap", "2", "Chaingun", "gui/hud_chaingun"});
        weaponOrder.handleHudRemoteCommand("setWeaponsHudBitmap",
            {"setWeaponsHudBitmap", "3", "Disc", "gui/hud_disc"});
        weaponOrder.handleHudRemoteCommand("setWeaponsHudItem",
            {"setWeaponsHudItem", "0", "-1", "1", "0"});
        weaponOrder.handleHudRemoteCommand("setWeaponsHudItem",
            {"setWeaponsHudItem", "3", "20", "1", "2"});
        weaponOrder.handleHudRemoteCommand("setWeaponsHudItem",
            {"setWeaponsHudItem", "2", "100", "1", "1"});
        CHECK(weaponOrder.getWeaponsHud().slotOrder == std::vector<int>({0, 2, 3}));
        CHECK(weaponOrder.getWeaponsHud().itemNames.at(2) == "Chaingun");
        weaponOrder.handleHudRemoteCommand("setWeaponsHudItem",
            {"setWeaponsHudItem", "3", "0", "0", "2"});
        CHECK(weaponOrder.getWeaponsHud().slotOrder == std::vector<int>({0, 2}));
    }

    {
        // TargetInfoEvent strings: omitted leaves a field, EmptyTag empties
        // it, and a tag without its NetString yet clears it until the
        // NetStringEvent arrives.
        std::map<int, std::string> strings{{5, "Alice"}, {6, "_ClientConnection"}};
        DemoTargetState t;
        DemoTargetState::updateString(strings, t.name, t.pendingName, 5);
        DemoTargetState::updateString(strings, t.type, t.pendingType, 6);
        CHECK(t.name == "Alice" && t.pendingName == -1 && t.isClient());
        DemoTargetState::updateString(strings, t.name, t.pendingName, -1);
        CHECK(t.name == "Alice");
        DemoTargetState::updateString(strings, t.name, t.pendingName, 9);
        DemoTargetState::updateString(strings, t.skin, t.pendingSkin, 9);
        CHECK(t.name.empty() && t.pendingName == 9 && t.pendingSkin == 9);
        CHECK(!t.resolveString(8, "other"));
        CHECK(t.resolveString(9, "Bob") && t.name == "Bob" && t.skin == "Bob");
        CHECK(t.pendingName == -1 && t.pendingSkin == -1);
        // A newer tag replaces one still waiting.
        DemoTargetState::updateString(strings, t.skin, t.pendingSkin, 11);
        DemoTargetState::updateString(strings, t.skin, t.pendingSkin, DemoTargetState::EmptyTag);
        CHECK(t.skin.empty() && t.pendingSkin == -1 && !t.resolveString(11, "late"));
        // Render bit 0x2: a flag unless the target is a client's (its carrier).
        t.renderFlags = 0x2;
        t.hasRenderFlags = true;
        CHECK(!t.isFlag());
        DemoTargetState::updateString(strings, t.type, t.pendingType, 12);
        CHECK(t.resolveString(12, "Flag") && t.isFlag());
        CHECK(TargetNames::gameName("Storm", "Flag") == "Storm Flag");
        CHECK(TargetNames::gameName("Alice", "_ClientConnection") == "Alice");
        CHECK(TargetNames::gameName("_hidden", "Generator") == "Generator");
    }

    // A recorded neutral view must reset a previous camera direction. The
    // playback path must reject malformed floats without rejecting zero.
    CHECK(demoMoveOrientationValid(0.0f, 0.0f));
    CHECK(!demoMoveOrientationValid(NAN, 0.0f));
    CHECK(!demoMoveOrientationValid(0.0f, INFINITY));

    // Blocks P M P P M M P: each Move block is one 32 ms tick.
    const std::vector<int> ticks{0, 0, 1, 1, 1, 2, 3, 3};
    CHECK(T2Demo::playbackTargetBlock(0.0f, ticks) == 0);
    CHECK(T2Demo::playbackTargetBlock(0.031f, ticks) == 0);
    CHECK(T2Demo::playbackTargetBlock(0.032f, ticks) == 2);
    CHECK(T2Demo::playbackTargetBlock(0.064f, ticks) == 5);
    CHECK(T2Demo::playbackTargetBlock(0.096f, ticks) == 6);
    CHECK(T2Demo::playbackTargetBlock(10.0f, ticks) == 7);
    CHECK(T2Demo::playbackTargetBlock(NAN, ticks) == 0);
    CHECK(T2Demo::playbackTargetBlock(1.0f, {}) == 0);
    CHECK(T2Demo::playbackBlockTime(3, ticks) == 0.032f);
    CHECK(T2Demo::playbackBlockTime(99, ticks) == 0.096f);
    CHECK(T2Demo::playbackBlockTime(-1, ticks) == 0.0f);
    CHECK(T2Demo::playbackBlockTime(5, {}) == 0.0f);
    CHECK(T2Demo::playbackProgress(-1.0f, 10.0f) == 0.0f);
    CHECK(T2Demo::playbackProgress(15.0f, 10.0f) == 1.0f);
    CHECK(T2Demo::playbackProgress(1.0f, 0.0f) == 0.0f);
    CHECK(T2Demo::playbackProgress(NAN, 10.0f) == 0.0f);
    CHECK(T2Demo::playbackProgress(1.0f, INFINITY) == 0.0f);
    CHECK(T2Demo::formatPlaybackClock(65.9f) == "01:05");
    CHECK(T2Demo::formatPlaybackClock(3661.0f) == "1:01:01");

    // Live play: the render clock (newest move's tick + move-clock remainder) advances by each
    // frame's time at any frame rate, instead of stalling against the 32 ms move edge.
    for (const double hz : {60.0, 144.0, 240.0, 500.0, 0.0}) {
        float edge = 0.0f, clock = 0.0f, render = 0.0f;
        double expected = 0.0;
        unsigned seed = 12345;
        for (int frame = 0; frame < 4000; ++frame) {
            double dt = hz > 0.0 ? 1.0 / hz : 0.004 + (double)((seed = seed * 1103515245u + 12345u) >> 16 & 0x7fff) / 0x7fff * 0.02;
            clock += (float)dt;
            while (clock >= 0.032f) { clock -= 0.032f; edge += 0.032f; } // one move per whole tick
            const float previous = render;
            render = T2Demo::liveRenderTime(edge, clock, previous);
            expected += dt;
            if (frame > 0) CHECK(render > previous);                       // never stalls
            CHECK(std::fabs((double)render - expected) < 0.02);             // tracks wall time (float edge)
        }
    }
    // A move that failed to queue leaves the edge behind: the clock holds at one tick past it.
    CHECK(T2Demo::liveRenderTime(1.0f, 0.5f, 0.9f) == 1.0f + (float)T2Demo::TickSeconds);
    CHECK(T2Demo::liveRenderTime(1.0f, 0.01f, 1.02f) == 1.02f); // never backwards

    errno = 0;
    std::FILE* recording = std::fopen(argv[1], "rb");
    if (!recording && (errno == ENOENT || errno == ENOTDIR)) {
        std::cout << "SKIP: optional recording file not found: " << argv[1] << "\n";
        return 0;
    }
    if (!recording) {
        std::cerr << "failed to open recording: " << argv[1] << "\n";
        return 1;
    }
    std::fclose(recording);

    DemoParser parser;
    CHECK(parser.loadFile(argv[1]));
    const int blockCount = parser.getBlockCount();
    CHECK(blockCount > 8);
    // Parse the complete supported recording before exercising seek/snapshot
    // state. This covers packet, ghost, mission, and effect event paths.
    CHECK(parser.seekToBlock(blockCount));
    CHECK(parser.getBlockCursor() == blockCount);
    // A supported recording parses without faulting, so no packet is dropped.
    if (!parser.getParseFault().empty())
        std::cerr << "parse fault: " << parser.getParseFault() << " ("
                  << parser.getPacketsDroppedAfterFault() << " packets dropped of "
                  << blockCount << " blocks)\n";
    CHECK(parser.getParseFault().empty());
    CHECK(parser.getPacketsDroppedAfterFault() == 0);
    // Target info resolves through each ghost's GameBase target id: every
    // player gets a name, and only CTF flag items (never carriers) are flags.
    int flagGhosts = 0;
    for (int index : parser.getGhostTracker().getAllIndices()) {
        const GhostEntry* g = parser.getGhostTracker().getGhost(index);
        if (g->className == "Player") {
            CHECK(!g->playerName.empty());
            CHECK(!g->isFlag);
        }
        if (g->isFlag) ++flagGhosts;
    }
    CHECK(flagGhosts <= 2);
    // Demo sounds resolve through the streamed AudioProfile datablocks:
    // every profile names a file and every image state sound is a profile.
    const auto& dataBlocks = parser.getInitialBlock().dataBlocks;
    int audioProfiles = 0;
    for (const auto& [id, block] : dataBlocks) {
        if (block.className == "AudioProfile") {
            ++audioProfiles;
            CHECK(!block.decoded.audioFilename.empty());
        }
        for (const auto& state : block.decoded.imageStates) {
            if (!state.valid || state.sound < 0) continue;
            auto profile = dataBlocks.find((uint32_t)state.sound);
            CHECK(profile != dataBlocks.end() && profile->second.className == "AudioProfile");
        }
    }
    CHECK(audioProfiles > 0);
    int wheeledVehicleDataCount = 0;
    for (const auto& [id, block] : dataBlocks) {
        if (!block.decoded.isWheeledVehicleData) continue;
        ++wheeledVehicleDataCount;
        CHECK(block.className == "WheeledVehicleData");
        CHECK(block.decoded.wheeledTireRadius > 0.0f);
        CHECK(block.decoded.hasVehicleMaxSteeringAngle);
        CHECK(block.decoded.vehicleMaxSteeringAngle > 0.0f);
        CHECK(std::isfinite(block.decoded.wheeledTireFriction));
        CHECK(std::isfinite(block.decoded.wheeledTireRestitution));
        CHECK(std::isfinite(block.decoded.wheeledTireLateralForce));
        CHECK(std::isfinite(block.decoded.wheeledTireLateralDamping));
        CHECK(std::isfinite(block.decoded.wheeledTireLateralRelaxation));
        CHECK(std::isfinite(block.decoded.wheeledTireLongitudinalForce));
        CHECK(std::isfinite(block.decoded.wheeledTireLongitudinalDamping));
        CHECK(std::isfinite(block.decoded.wheeledTireLongitudinalRelaxation));
        CHECK(std::isfinite(block.decoded.wheeledSpringForce));
        CHECK(std::isfinite(block.decoded.wheeledSpringDamping));
        CHECK(std::isfinite(block.decoded.wheeledAntiSwayForce));
        CHECK(std::isfinite(block.decoded.wheeledAntiRockForce));
        CHECK(std::isfinite(block.decoded.wheeledMaxWheelSpeed));
        CHECK(std::isfinite(block.decoded.wheeledEngineTorque));
        CHECK(std::isfinite(block.decoded.wheeledBrakeTorque));
        CHECK(std::isfinite(block.decoded.wheeledStaticLoadScale));
        CHECK(std::isfinite(block.decoded.wheeledStabilizerForce));
        CHECK(std::isfinite(block.decoded.wheeledGyroForce));
        CHECK(std::isfinite(block.decoded.wheeledGyroDamping));
    }
    if (std::string(argv[1]).find("T2-25034-MPB-Tank-2004.rec") != std::string::npos) {
        CHECK(wheeledVehicleDataCount > 0);
        const auto mpbData = std::find_if(dataBlocks.begin(), dataBlocks.end(), [](const auto& entry) {
            return entry.second.decoded.isWheeledVehicleData;
        });
        CHECK(mpbData != dataBlocks.end());
        const auto& mpb=mpbData->second.decoded;
        CHECK(std::fabs(mpb.wheeledTireRadius - 1.6f) < 1e-4f);
        CHECK(std::fabs(mpb.vehicleMaxSteeringAngle - 0.785f) < 1e-4f);
        CHECK(mpb.isVehicleData);
        CHECK(std::fabs(mpb.vehicleBodyRestitution - 0.5f) < 1e-4f);
        CHECK(std::fabs(mpb.vehicleBodyFriction - 0.8f) < 1e-4f);
        CHECK(std::fabs(mpb.vehicleMinImpactSpeed - 12.0f) < 1e-4f);
        CHECK(std::fabs(mpb.vehicleCollisionDamageThresholdVel - 18.0f) < 1e-4f);
        CHECK(std::fabs(mpb.vehicleCollisionDamageMultiplier - 0.07f) < 1e-4f);
        CHECK(mpb.vehicleDamageEmitterAreas >= 0);
        CHECK(mpb.vehicleDamageEmitters.size() == 3);
        CHECK(mpb.vehicleSplashEmitters.size() == 2);
        auto checkVehicleRefs=[&](const std::vector<uint32_t>& refs,const char* expectedClass) {
            bool valid=true;
            for (uint32_t ref:refs) {
                if (!ref) continue;
                const auto target=dataBlocks.find(ref);
                if (target==dataBlocks.end()) {
                    valid=check(false,"vehicle datablock reference resolves");
                    continue;
                }
                valid=check(target->second.className==expectedClass,"vehicle datablock reference class")&&valid;
            }
            return valid;
        };
        CHECK(checkVehicleRefs(mpb.vehicleBodySounds,"AudioProfile"));
        CHECK(checkVehicleRefs(mpb.vehicleWaterSounds,"AudioProfile"));
        if (mpb.vehicleDustEmitter) {
            const auto dust=dataBlocks.find(mpb.vehicleDustEmitter);
            CHECK(dust!=dataBlocks.end());
            if (dust!=dataBlocks.end()) CHECK(dust->second.className=="ParticleEmitterData");
        }
        CHECK(checkVehicleRefs(mpb.vehicleDamageEmitters,"ParticleEmitterData"));
        CHECK(checkVehicleRefs(mpb.vehicleSplashEmitters,"ParticleEmitterData"));
    }
    // Vehicle jets: flying vehicles carry forward/backward/down/trail
    // emitters, hover vehicles three; emitters are ParticleEmitterData.
    int flyingVehicles = 0;
    for (const auto& [id, block] : dataBlocks) {
        const auto& d = block.decoded;
        if (!d.isFlyingVehicleData && !d.isHoverVehicleData) continue;
        CHECK(d.vehicleJetEmitters.size() == (d.isFlyingVehicleData ? 4u : 3u));
        CHECK(d.shapeMass > 0.0f && std::isfinite(d.shapeMass));
        for (uint32_t ref : d.vehicleJetEmitters) {
            if (!ref) continue;
            auto emitter = dataBlocks.find(ref);
            CHECK(emitter != dataBlocks.end() && emitter->second.decoded.hasEmitter);
        }
        if (d.isFlyingVehicleData) {
            ++flyingVehicles;
            CHECK(std::isfinite(d.vehicleMinTrailSpeed) && d.vehicleMinTrailSpeed >= 0.0f);
            CHECK(std::isfinite(d.vehicleMaxForwardSpeed) && d.vehicleMaxForwardSpeed > 0.0f);
            CHECK(d.vehicleMaxForwardSpeed >= d.vehicleMinTrailSpeed);
            CHECK(std::isfinite(d.vehicleVertThrustMultiple));
        }
    }
    if (std::getenv("TORCH_TEST_VERBOSE"))
        std::cerr << "flying vehicle datablocks: " << flyingVehicles << "\n";
    if (std::string(argv[1]).find("TWL_Minotaur.rec") != std::string::npos) {
        const auto bomber = std::find_if(dataBlocks.begin(), dataBlocks.end(), [](const auto& entry) {
            return entry.second.decoded.isFlyingVehicleData &&
                   entry.second.decoded.shapeFile == "vehicle_air_bomber.dts";
        });
        CHECK(bomber != dataBlocks.end());
        // This recording streams the bomber's explicit maxForwardSpeed, which
        // is distinct from a maneuvering-force/mass-derived estimate.
        CHECK(std::fabs(bomber->second.decoded.vehicleMaxForwardSpeed - 87.0f) < 1e-4f);
    }
    // SniperProjectileData: twelve beam textures and a positive fade.
    for (const auto& [id, block] : dataBlocks) {
        const auto& beam = block.decoded.sniperBeam;
        if (!beam.valid) continue;
        CHECK(beam.textures.size() == 12);
        CHECK(beam.fadeTime > 0.0f && beam.startWidth > 0.0f);
        CHECK(!beam.textures[11].empty());
    }
    // ShapeBaseData::emap: the stock armours enable it.
    bool anyEmap = false;
    for (const auto& [id, block] : dataBlocks)
        if (block.decoded.isPlayerData && block.decoded.shapeEmap) anyEmap = true;
    CHECK(anyEmap);
    // PlayerData::Sounds: jetSound (index 0) is an AudioProfile.
    for (const auto& [id, block] : dataBlocks) {
        if (!block.decoded.isPlayerData) continue;
        CHECK(block.decoded.playerSounds.size() == 32);
        auto jet = dataBlocks.find(block.decoded.playerSounds[0]);
        CHECK(jet != dataBlocks.end() && jet->second.className == "AudioProfile");
    }
    const std::vector<int>& recordedTicks = parser.getMoveTicksBefore();
    CHECK((int)recordedTicks.size() == blockCount + 1);
    CHECK(recordedTicks.back() == parser.getMoveBlockCount());
    CHECK(std::is_sorted(recordedTicks.begin(), recordedTicks.end()));
    CHECK(T2Demo::playbackTargetBlock(1.0e9f, recordedTicks) == blockCount);
    CHECK(parser.seekToBlock(0));
    const std::string initialMission = parser.currentMission();
    CHECK(!parser.getInitialBlock().missionName.empty());
    for (unsigned char c : parser.getInitialBlock().missionName)
        CHECK(c >= 0x20 && c <= 0x7e);
    CHECK(parser.getInitialBlock().missionName.find(".mis") == std::string::npos);
    const uint32_t initialMissionCrc = parser.currentMissionCrc();
    const size_t initialPlayers = parser.getPlayerInfo().size();

    parser.handleHudRemoteCommand("setAmmoHudCount", {"setAmmoHudCount", "42"});
    CHECK(parser.getAmmoHud().count == 42);
    // recordings.cs saveDemoSettings: the HUD starts from the recorded state.
    CHECK(!parser.getWeaponsHud().bitmaps.empty());
    CHECK(!parser.getWeaponsHud().slots.empty());
    parser.handleHudRemoteCommand("setWeaponsHudAmmo", {"setWeaponsHudAmmo", "30", "7"});
    CHECK(parser.getWeaponsHud().slots.find(30) == parser.getWeaponsHud().slots.end());
    parser.handleHudRemoteCommand("setWeaponsHudItem", {"setWeaponsHudItem", "30", "9", "1"});
    parser.handleHudRemoteCommand("setWeaponsHudAmmo", {"setWeaponsHudAmmo", "30", "7"});
    CHECK(parser.getWeaponsHud().slots.at(30) == 7);
    parser.handleHudRemoteCommand("setWeaponsHudBitmap", {"setWeaponsHudBitmap", "30", "Blaster", "gui/blaster"});
    parser.handleHudRemoteCommand("setWeaponsHudItem", {"setWeaponsHudItem", "30", "0", "0"});
    // Removing an item keeps its bitmap (sent once, on connect).
    CHECK(parser.getWeaponsHud().slots.find(30) == parser.getWeaponsHud().slots.end());
    CHECK(parser.getWeaponsHud().bitmaps.at(30) == "gui/blaster");
    parser.handleHudRemoteCommand("setInventoryHudAmount", {"setInventoryHudAmount", "4", "6"});
    CHECK(parser.getInventoryHud().slots.find(4) == parser.getInventoryHud().slots.end());
    parser.handleHudRemoteCommand("setInventoryHudItem", {"setInventoryHudItem", "4", "3", "1"});
    parser.handleHudRemoteCommand("setInventoryHudBitmap", {"setInventoryHudBitmap", "4", "Pack", "gui/pack"});
    parser.handleHudRemoteCommand("setInventoryHudItem", {"setInventoryHudItem", "4", "0", "0"});
    CHECK(parser.getInventoryHud().slots.find(4) == parser.getInventoryHud().slots.end());
    CHECK(parser.getInventoryHud().bitmaps.at(4) == "gui/pack");
    parser.handleHudRemoteCommand("setBackpackHudItem", {"setBackpackHudItem", "2", "1"});
    parser.handleHudRemoteCommand("updatePackText", {"updatePackText", "5"});
    parser.handleHudRemoteCommand("setInventoryHudClearAll", {"setInventoryHudClearAll"});
    CHECK(!parser.getBackpackHud().active);
    parser.handleHudRemoteCommand("setVWeaponsHudActive", {"setVWeaponsHudActive", "2", "Bomber"});
    CHECK(parser.getVehicleHud().activeWeapon == 2);
    CHECK(parser.getVehicleHud().vehicleType == "Bomber");
    parser.handleHudRemoteCommand("showVehicleGauges", {"showVehicleGauges", "Shrike", "0"});
    CHECK(parser.getVehicleHud().dashboardVisible);
    CHECK(parser.getVehicleHud().vehicleType == "Shrike");
    parser.handleHudRemoteCommand("hideVehicleGauges", {"hideVehicleGauges"});
    CHECK(!parser.getVehicleHud().dashboardVisible);
    CHECK(parser.getVehicleHud().vehicleType == "Shrike");

    CHECK(parser.processBlocks(3) == 3);
    const size_t capturedExplosions = DemoParser::s_pendingExplosions.size() + 1;
    DemoParser::s_pendingExplosions.push_back({{}, {}, 0.0f, 1});
    const DemoParserSnapshot snapshot = parser.captureSnapshot();
    CHECK(snapshot.pendingExplosions.size() == capturedExplosions);
    const auto expected = readBlocks(parser, 4);
    CHECK(expected.size() == 4);
    CHECK(parser.getBlockCursor() == snapshot.blockCursor + 4);

    CHECK(parser.restoreSnapshot(snapshot));
    CHECK(parser.getBlockCursor() == snapshot.blockCursor);
    const auto restored = readBlocks(parser, 4);
    CHECK(sameBlocks(expected, restored));

    CHECK(parser.restoreSnapshot(snapshot));
    CHECK(parser.consumeExplosions().size() == capturedExplosions);

    CHECK(parser.seekToBlock(3));
    CHECK(parser.getBlockCursor() == 3);
    const auto seeked = readBlocks(parser, 4);
    CHECK(sameBlocks(expected, seeked));

    CHECK(parser.seekToBlock(blockCount));
    CHECK(parser.getBlockCursor() == blockCount);
    CHECK(parser.nextBlock() == nullptr);
    CHECK(parser.seekToBlock(0));
    CHECK(parser.getBlockCursor() == 0);
    CHECK(parser.currentMission() == initialMission);
    CHECK(parser.currentMissionCrc() == initialMissionCrc);
    CHECK(parser.getPlayerInfo().size() == initialPlayers);

    GhostTracker customGhosts;
    customGhosts.createGhost(1, 76, "Class76");
    customGhosts.createGhost(9, 76, "Class76");
    customGhosts.createGhost(3, 76, "Class76");
    const GhostEntry* customGhost = customGhosts.getGhost(1);
    CHECK(customGhost != nullptr);
    CHECK(customGhost->classId == 76);
    CHECK(customGhost->className == "Class76");
    const auto customIndices = customGhosts.getAllIndices();
    CHECK((customIndices == std::vector<int>{1, 3, 9}));

    return 0;
}
