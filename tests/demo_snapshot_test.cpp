#include "game/demo.h"
#include "core/console.h"
#include "net/v12_ghosts.h"

#include <bit>
#include <filesystem>
#include <chrono>
#include <fstream>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cctype>
#include <cmath>
#include <iostream>
#include <map>
#include <memory>
#include <set>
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
    const bool keepDump = argc == 3 && std::string(argv[1]) == "--write-packet-fixture";
    CHECK(argc == 2 || keepDump);

    {
        // Two existing Items. Align the second payload to a byte boundary
        // and exercise the 288-bit final update seen in the Firestorm log.
        auto packet = [](unsigned seq, bool create) {
            V12BitWriter w;
            w.writeFlag(true);
            w.writeFlag(false);
            w.writeUnsigned(seq, 9);
            w.writeUnsigned(0, 14); // highest ACK, type, ACK bytes
            w.writeUnsigned(0, 2); // rate flags
            w.writeUnsigned(0, 32); // move ACK
            w.writeFlag(false); // flash
            w.writeFlag(true); // lock flags present
            w.writeUnsigned(0, 8); // locks, seeker, ping, jam, control, visibility, FOV
            w.writeUnsigned(0, 2); // no events
            w.writeFlag(true);
            w.writeUnsigned(6, 3); // nine-bit indices
            for (int index : {105, 106}) {
                w.writeFlag(true);
                w.writeUnsigned(index, 9);
                w.writeFlag(false);
                if (create) w.writeUnsigned(16, 7);
                if (create || index == 105) {
                    w.writeUnsigned(0, 7); // empty GameBase, ShapeBase and Item masks
                    continue;
                }
                w.writeFlag(true);
                w.writeUnsigned(7, 11); // datablock
                w.writeFlag(false); // target
                w.writeFlag(true); // ShapeBase masks
                w.writeFlag(true);
                w.writeUnsigned(0, 26); // damage
                w.writeUnsigned(0, 4); // sound, threads, images, cloak
                w.writeFlag(true);
                w.writeFlag(false); // unmount
                w.writeFlag(false); // initial appearance
                w.writeFlag(true);
                w.writeUnsigned(3, 10); // thrower
                w.writeFlag(true);
                w.writeFlag(false);
                w.writeUnsigned(0, 32); // rotation
                w.writeFlag(true);
                for (float v : {1.f, 2.f, 3.f}) w.writeUnsigned(std::bit_cast<uint32_t>(v), 32);
                w.writeFlag(false); // moving
                for (float v : {4.f, 5.f, 6.f}) w.writeUnsigned(std::bit_cast<uint32_t>(v), 32);
                w.writeFlag(true); // warp
            }
            if (create) w.writeFlag(false);
            return w;
        };
        const auto create = packet(1, true);
        const auto tail = packet(2, false);
        CHECK(tail.sizeBits() == 104 + 288);
        {
            namespace fs = std::filesystem;
            const auto root = keepDump ? fs::path(argv[2]) : fs::temp_directory_path() /
                ("torch-fault-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
            CHECK(fs::create_directory(root));
            auto live = std::make_unique<DemoParser>();
            live->beginLiveStream();
            live->setFaultDumpRoot(root.string());
            std::array<uint8_t, 64> movement;
            movement.fill(0xab);
            live->appendLiveBlock(T2Demo::BlockTypePacket, create.data().data(), create.data().size());
            live->appendLiveBlock(T2Demo::BlockTypeMove, movement.data(), movement.size());
            live->appendLiveBlock(T2Demo::BlockTypeSendPacket, nullptr, 0);
            auto bad = tail.data();
            bad.pop_back();
            bad[1] |= 8; // highestAck = 1, requires replaying the send marker
            live->appendLiveBlock(T2Demo::BlockTypePacket, bad.data(), bad.size());
            live->appendLiveBlock(T2Demo::BlockTypePacket, tail.data().data(), tail.data().size());
            while (std::unique_ptr<DemoBlock> block{live->nextBlock()}) {
                if (block->index < 3) CHECK(!fs::exists(root / "packet-faults"));
                if (block->type == T2Demo::BlockTypeSendPacket) live->onSendPacketTrigger();
                if (block->type == T2Demo::BlockTypePacket)
                    live->parsePacket(block->data.data(), block->data.size(), block->index);
            }
            CHECK(live->getParseFault() == "ghost section failed at block 3");
            auto it = fs::directory_iterator(root / "packet-faults");
            CHECK(it != fs::directory_iterator{});
            const auto dir = it->path();
            CHECK(++it == fs::directory_iterator{});
            std::ifstream raw(dir / "packet.bin", std::ios::binary);
            const std::vector<uint8_t> saved(std::istreambuf_iterator<char>{raw}, {});
            CHECK(saved == bad);
            raw.close();
            CHECK(fs::file_size(dir / "context.bin") < movement.size());
            CHECK(DemoParser::replayPacketFault(dir.string()) == 0);
            if (keepDump) {
                std::cout << dir.string() << "\n";
                return 0;
            }
            fs::resize_file(dir / "context.bin", 3);
            CHECK(DemoParser::replayPacketFault(dir.string()) == 2);
            fs::remove_all(root);
        }
        for (bool truncated : {false, true}) {
            auto live = std::make_unique<DemoParser>();
            live->beginLiveStream();
            CHECK(live->parsePacket(create.data().data(), create.data().size()).ghosts.size() == 2);
            const auto decoded = live->parsePacket(tail.data().data(), tail.data().size() - truncated);
            const auto* item = live->getGhostTracker().getGhost(106);
            CHECK(item);
            if (truncated) {
                CHECK(!live->getParseFault().empty());
                CHECK(decoded.ghosts.size() == 1 && !item->itemPositionUpdates);
                continue;
            }
            CHECK(live->getParseFault().empty() && decoded.ghosts.size() == 2);
            CHECK(item->itemWarp && item->itemVelocity.z == 6.f);
            auto next = packet(3, false);
            next.writeFlag(false); // conventional terminator
            CHECK(live->parsePacket(next.data().data(), next.data().size()).ghosts.size() == 2);
            CHECK(live->getParseFault().empty() && item->itemPositionUpdates == 2);
        }
    }

    {
        // WayPoint names, team, and hidden state are independent of the
        // target manager and each has its own sparse update mask.
        auto writeBase = [](V12BitWriter& writer, bool transform) {
            writer.writeFlag(false); // GameBase datablock
            writer.writeFlag(false); // GameBase target
            writer.writeFlag(false); // ShapeBase fields
            writer.writeFlag(transform); // MissionMarker transform
            if (!transform) return;
            for (float v : {62.7873f, 286.995f, 204.201f, 0.0f, 0.0f, 0.0f})
                writer.writeUnsigned(std::bit_cast<uint32_t>(v), 32);
            writer.writeFlag(false); // positive W
            for (int i = 0; i < 3; ++i)
                writer.writeUnsigned(std::bit_cast<uint32_t>(1.0f), 32);
        };
        auto read = [](const V12BitWriter& writer, V12::PlayerGhostState& out) {
            V12BitStream stream(writer.data().data(), writer.data().size());
            return V12::readGhostPayload(stream, 51, false, {1000, 2000, 3000}, &out) &&
                stream.readUnsigned(5) == 0x1b;
        };
        V12BitWriter opening;
        writeBase(opening, true);
        opening.writeFlag(true);
        opening.writeHuffmanString("Remote Tower");
        opening.writeFlag(true);
        opening.writeUnsigned(2, 32);
        opening.writeFlag(true);
        opening.writeFlag(true);
        opening.writeUnsigned(0x1b, 5);
        V12::PlayerGhostState waypoint;
        CHECK(read(opening, waypoint));
        CHECK(waypoint.hasPosition && waypoint.position.y == 286.995f);
        CHECK(waypoint.waypointName == "Remote Tower" && waypoint.waypointTeam == 2);
        CHECK(waypoint.waypointHidden == true);

        V12BitWriter visibilityOnly;
        writeBase(visibilityOnly, false);
        visibilityOnly.writeFlag(false); // no name
        visibilityOnly.writeFlag(false); // no team
        visibilityOnly.writeFlag(true);
        visibilityOnly.writeFlag(false); // explicitly unhide
        visibilityOnly.writeUnsigned(0x1b, 5);
        V12::PlayerGhostState delta;
        CHECK(read(visibilityOnly, delta));
        CHECK(!delta.hasPosition && !delta.waypointName && !delta.waypointTeam);
        const auto merged = V12::mergePlayerGhostState(waypoint, delta);
        CHECK(merged.hasPosition && merged.position.y == waypoint.position.y);
        CHECK(merged.waypointName == "Remote Tower" && merged.waypointTeam == 2);
        CHECK(merged.waypointHidden == false);
    }

    {
        // A reused wire slot is a different presentation identity. It must
        // not inherit a persistent jet source or an observer heat value.
        GhostTracker tracker;
        tracker.createGhost(107, 25, "Player");
        auto* first = tracker.getMutableGhost(107);
        CHECK(first && first->lifetime != 0);
        const auto lifetime = first->lifetime;
        first->liveHeat = 0.5f;
        tracker.deleteGhost(107);
        tracker.createGhost(107, 25, "Player");
        CHECK(tracker.getGhost(107)->lifetime != lifetime);
        CHECK(tracker.getGhost(107)->liveHeat == 0.0f);
        const auto second = tracker.getGhost(107)->lifetime;
        tracker.clear();
        tracker.createGhost(107, 25, "Player");
        CHECK(tracker.getGhost(107)->lifetime != second);
        CHECK(tracker.getGhost(107)->energy == 100.0f);
        tracker.createGhost(66, 10, "FlyingVehicle");
        CHECK(tracker.getGhost(66)->energy == 0.0f);
        tracker.getMutableGhost(66)->energy = 50.0f;
        tracker.deleteGhost(66);
        tracker.createGhost(66, 10, "FlyingVehicle");
        CHECK(tracker.getGhost(66)->energy == 0.0f);
    }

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
    for (int tick : {565, 1056, 6555, 54000, 5400000}) {
        const float timestamp = T2Demo::playbackTickTime(tick);
        CHECK(T2Demo::playbackTargetTick(timestamp) == tick);
        CHECK(T2Demo::playbackTargetTick(std::nextafter(timestamp, 0.0f)) == tick - 1);
    }
    CHECK(T2Demo::playbackTargetTick(18.080f) == 565);
    CHECK(T2Demo::playbackTargetTick(33.792f) == 1056);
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
    // Recorder-start target assets and sensor state are also the Command
    // Circuit's starting state; seek must not leave later colors behind.
    const auto openingTargets = parser.captureSnapshot();
    for (const auto& entry : parser.getInitialBlock().targetEntries) {
        const auto target = parser.getTargets().find(entry.targetId);
        CHECK(target != parser.getTargets().end());
        CHECK(target->second.dataBlockId == std::max(0, entry.dataBlockRef));
    }
    const auto* control = parser.getGhostTracker().getGhost(parser.getInitialBlock().controlObjectGhostIndex);
    if (control && control->className == "Player") {
        const auto target = parser.getTargets().find(control->targetId);
        if (target != parser.getTargets().end() && target->second.isClient() && target->second.sensorGroup >= 0)
            CHECK(parser.clientSensorGroup() == target->second.sensorGroup);
    }
    auto otherColors = openingTargets;
    constexpr uint32_t color = 0xffa1b2c3u;
    otherColors.sensorGroupColors[{1, 1u << 2}] = color;
    CHECK(parser.restoreSnapshot(otherColors));
    CHECK(parser.sensorGroupColor(1, 2) == color);
    parser.reset();
    CHECK(parser.captureSnapshot().sensorGroupColors == openingTargets.sensorGroupColors);
    CHECK(parser.clientSensorGroup() == openingTargets.clientSensorGroup);
    const int blockCount = parser.getBlockCount();
    CHECK(blockCount > 8);
    const std::string recordingName = argv[1];
    if (recordingName.ends_with("SES_Divinity.rec") || recordingName.ends_with("tribesforever-444.rec")) {
        const bool legacy = recordingName.ends_with("SES_Divinity.rec");
        const auto initialRoster = parser.getPlayerInfo();
        CHECK(initialRoster.size() == (legacy ? 33u : 23u));
        std::set<int> ids;
        for (const auto& row : initialRoster) {
            CHECK(row.clientId > 0 && ids.insert(row.clientId).second);
            CHECK(!row.name.empty());
        }
        CHECK(parser.seekToBlock(parser.playbackCursorAt(legacy ? 14.0f : 40.0f)));
        size_t scoped = 0, outOfScope = 0;
        for (const auto& row : parser.getPlayerInfo()) {
            if (parser.scopedPlayerGhost(row) >= 0) ++scoped;
            else if (row.teamId > 0) ++outOfScope;
        }
        std::cout << "Roster at " << (legacy ? 14 : 40) << " sec: "
                  << scoped << " in scope, " << outOfScope << " out of scope\n";
        CHECK(scoped == 21);
        CHECK(outOfScope == (legacy ? 11u : 2u));
        if (legacy) {
            auto byId = [&](int id) -> const DemoPlayerInfo* {
                const auto& rows = parser.getPlayerInfo();
                const auto it = std::find_if(rows.begin(), rows.end(),
                    [&](const auto& row) { return row.clientId == id; });
                return it == rows.end() ? nullptr : &*it;
            };
            CHECK(byId(44170) && byId(44170)->teamId == 0 &&
                  parser.scopedPlayerGhost(*byId(44170)) < 0);
            const auto at14 = parser.captureSnapshot();
            CHECK(parser.seekToBlock(parser.playbackCursorAt(55.0f)));
            const auto& later = parser.getPlayerInfo();
            CHECK(std::any_of(later.begin(), later.end(), [](const auto& row) {
                return row.name == "=V= Wonderdog" && row.clientId > 0;
            }));
            CHECK(parser.restoreSnapshot(at14));
            CHECK(parser.getPlayerInfo().size() == initialRoster.size());
        }
        CHECK(parser.seekToBlock(0));
        CHECK(parser.getPlayerInfo().size() == initialRoster.size());
    }
    if (recordingName.ends_with("demo006.rec")) {
        // Native Katabatic: validate real recorded count/active/pack changes,
        // then compare uninterrupted, cold seek and cached forward rebuild.
        std::optional<DemoParserSnapshot> checkpoint;
        std::optional<int> recordedAmmo, recordedWeapon;
        std::optional<bool> recordedPack;
        int cursor = 0;
        while (std::unique_ptr<DemoBlock> block{parser.nextBlock()}) {
            cursor = parser.getBlockCursor();
            if (block->type == T2Demo::BlockTypeSendPacket) parser.onSendPacketTrigger();
            if (block->type != T2Demo::BlockTypePacket) continue;
            const auto packet = parser.parsePacket(block->data.data(), block->data.size(), block->index);
            if (!checkpoint && cursor >= 500) checkpoint = parser.captureSnapshot();
            for (const auto& event : packet.events) {
                if (event.arguments.empty()) continue;
                std::string name = event.arguments[0];
                for (auto& c : name) c = (char)std::tolower((unsigned char)c);
                if (name == "setammohudcount" && event.arguments.size() >= 2)
                    recordedAmmo = std::stoi(event.arguments[1]);
                if (name == "setweaponshudactive" && event.arguments.size() >= 2)
                    recordedWeapon = std::stoi(event.arguments[1]);
                if (name == "setbackpackhuditem" && event.arguments.size() >= 3)
                    recordedPack = std::stoi(event.arguments[2]) != 0;
            }
            if (checkpoint && cursor > checkpoint->blockCursor &&
                recordedAmmo && *recordedAmmo >= 0 && recordedWeapon && *recordedWeapon >= 0 &&
                recordedPack && (checkpoint->ammoHud.count != *recordedAmmo ||
                                 checkpoint->weaponsHud.activeIndex != *recordedWeapon)) break;
        }
        CHECK(checkpoint && recordedAmmo && recordedWeapon && recordedPack);
        CHECK(*recordedAmmo >= 0 && *recordedWeapon >= 0);
        CHECK(checkpoint->ammoHud.count != *recordedAmmo ||
              checkpoint->weaponsHud.activeIndex != *recordedWeapon);
        CHECK(parser.getParseFault().empty());
        CHECK(parser.getAmmoHud().count == *recordedAmmo);
        CHECK(parser.getWeaponsHud().activeIndex == *recordedWeapon);
        CHECK(parser.getBackpackHud().active == *recordedPack);
        CHECK(!parser.getBackpackHud().bitmap.empty());
        const auto expected = parser.captureSnapshot();
        CHECK(expected.inventoryHud.slotOrder == std::vector<int>({0, 1, 3, 2}));
        auto checkSeekState = [&]() -> int {
            const auto rebuilt = parser.captureSnapshot();
            if (rebuilt.ammoHud.count != expected.ammoHud.count)
                std::cerr << "Katabatic HUD at " << cursor << " (snapshot "
                          << checkpoint->blockCursor << "): expected ammo "
                          << expected.ammoHud.count << ", got " << rebuilt.ammoHud.count
                          << ", parser fault: " << parser.getParseFault() << "\n";
            CHECK(rebuilt.ammoHud.count == expected.ammoHud.count);
            CHECK(rebuilt.weaponsHud.activeIndex == expected.weaponsHud.activeIndex);
            CHECK(rebuilt.weaponsHud.slots == expected.weaponsHud.slots);
            CHECK(rebuilt.inventoryHud.slots == expected.inventoryHud.slots);
            CHECK(rebuilt.inventoryHud.slotOrder == expected.inventoryHud.slotOrder);
            CHECK(rebuilt.backpackHud.packIndex == expected.backpackHud.packIndex);
            CHECK(rebuilt.backpackHud.active == expected.backpackHud.active);
            CHECK(rebuilt.backpackHud.text == expected.backpackHud.text);
            CHECK(rebuilt.backpackHud.bitmap == expected.backpackHud.bitmap);
            return 0;
        };
        parser.reset();
        CHECK(parser.seekToBlock(cursor));
        CHECK(checkSeekState() == 0);
        CHECK(parser.restoreSnapshot(*checkpoint));
        CHECK(parser.seekToBlock(cursor));
        CHECK(checkSeekState() == 0);
        std::cout << "Katabatic HUD seek: block " << cursor << ", ammo " << *recordedAmmo
                  << ", weapon " << *recordedWeapon << ", pack " << *recordedPack
                  << " (" << expected.backpackHud.bitmap << ")\n";
        return 0;
    }
    if (recordingName.ends_with("treachery.rec")) {
        // Native Starfallen has an explicit allied green entry and only the
        // default red for the enemy carrier, both from the recorder's group.
        CHECK(parser.seekToBlock(parser.playbackCursorAt(9.0f)));
        CHECK(parser.clientSensorGroup() == 2);
        CHECK(parser.objectiveSensorGroupColor(2, 1) == 0xff0000ffu);
        CHECK(parser.objectiveSensorGroupColor(2, 2) == 0xff00ff00u);
        CHECK(!parser.objectiveSensorGroupColor(2, -1));
        CHECK(parser.seekToBlock(0));
    }

    const bool nativeOrders = recordingName.ends_with("T2-25034-Shrike-2004.rec");
    const bool legacyOrders = recordingName.ends_with("ZProtoSS_Katabatic_2002.rec");
    if (nativeOrders || legacyOrders) {
        // Earlier offer, real assignment, and restart in recordings rather
        // than manually inserting a HUD marker. The target ID is not a ghost ID.
        const double offerAt = nativeOrders ? 36.096 : 10.325;
        const double assignmentAt = nativeOrders ? 259.104 : 59.216;
        const int offerTarget = nativeOrders ? 92 : 41;
        const int assignedTarget = nativeOrders ? 151 : 108;
        auto seek = [&parser](double t) { return parser.seekToBlock(parser.playbackCursorAt((float)t)); };
        auto find = [&parser](int target, bool assigned, double t) {
            const auto& markers = parser.commandHud().markers;
            return std::any_of(markers.begin(), markers.end(), [=](const auto& m) {
                return m.assigned == assigned && m.targetId == target && m.visibleAt(t);
            });
        };
        CHECK(seek(offerAt + 0.5));
        CHECK(find(offerTarget, false, offerAt + 0.5));
        if (nativeOrders)
            CHECK(std::any_of(parser.commandHud().markers.begin(), parser.commandHud().markers.end(),
                [](const auto& m) { return m.targetId == 92 && m.text.starts_with("Escort player "); }));
        const auto offered = parser.captureSnapshot();
        CHECK(seek(offerAt + 3));
        CHECK(!find(offerTarget, false, offerAt + 3));
        CHECK(parser.restoreSnapshot(offered));
        CHECK(find(offerTarget, false, offerAt + 0.5));
        CHECK(seek(assignmentAt + 0.25));
        CHECK(find(assignedTarget, true, assignmentAt + 0.25));
        CHECK(!find(assignedTarget, false, assignmentAt + 0.25));
        CHECK(seek(assignmentAt + 4));
        CHECK(find(assignedTarget, true, assignmentAt + 4));
        CHECK(seek(0));
        CHECK(parser.commandHud().markers.empty());
    }
    if (parser.getHeader().protocolVersion == T2Demo::Legacy24834Tag) {
        const int duration = parser.getHeader().demoLengthMs;
        CHECK(std::abs(parser.playbackCursorTime(blockCount) * 1000.0 - duration) < 1.0);
        CHECK(parser.playbackCursorAt(parser.playbackCursorTime(blockCount)) == blockCount);
        const float middle = parser.playbackCursorTime(blockCount / 2);
        const int through = parser.playbackCursorAt(middle);
        CHECK(through >= blockCount / 2 && through < blockCount);
        CHECK(parser.playbackEventTime(through - 1) == middle);
        CHECK(parser.playbackEventTime(through) > middle);
    }
    if (std::string(argv[1]).find("ZProtoSS_Katabatic_2002.rec") != std::string::npos) {
        // The opening legacy Command Circuit has a recorded Camera
        // orbiting the player it will hand control to, even before a
        // connection-level group is known.
        int orbitTarget = -1;
        int orbitCamera = -1;
        const int opening = parser.playbackCursorAt(10.8f);
        while (parser.getBlockCursor() < opening) {
            std::unique_ptr<DemoBlock> block(parser.nextBlock());
            CHECK(block != nullptr);
            if (block->type != T2Demo::BlockTypePacket) continue;
            const auto& state = parser.parsePacket(block->data.data(), block->data.size(), block->index).gameState;
            if (state.hasCameraTransform && state.cameraMode == T2Demo::CameraOrbitObject) {
                orbitCamera = state.controlObjectGhostIndex;
                orbitTarget = state.orbitObjectGhostIndex;
            }
        }
        CHECK(!parser.captureSnapshot().clientSensorGroupKnown);
        CHECK(orbitTarget == 107 && orbitCamera == 0);
        CHECK(parser.commanderSensorGroup(orbitTarget) == 1);
        CHECK(parser.commanderSensorGroup(orbitCamera) == parser.clientSensorGroup());
        parser.reset();
        // This is the recorder's own Shrike, not a remote vehicle with an
        // ordinary PositionMask. Its control snapshots must update the ghost
        // pass the player camera reads when mounted.
        int anchors = 0;
        bool clockUpdateSeen = false;
        bool mountedCompressionSeen = false;
        const auto initialClock = parser.clockAnchor();
        CHECK(initialClock.has_value());
        Vec3 first{};
        float maxDistance = 0.0f;
        while (std::unique_ptr<DemoBlock> block{parser.nextBlock()}) {
            const float time = parser.playbackEventTime(block->index);
            if (time >= 42.0f) break;
            if (block->type != T2Demo::BlockTypePacket) continue;
            const auto packet = parser.parsePacket(block->data.data(), block->data.size(), block->index);
            for (const auto& event : packet.events) {
                if (event.arguments.size() < 5 || event.arguments[0] != "ServerMessage" ||
                    event.arguments[1] != "MsgSystemClock") continue;
                const double recordedRemaining = std::stod(event.arguments[4]) / 1000.0;
                const auto updatedClock = parser.clockAnchor();
                CHECK(updatedClock && std::abs(*updatedClock - time - recordedRemaining) < 0.001);
                if (!clockUpdateSeen) {
                    const auto after = parser.captureSnapshot();
                    parser.reset();
                    CHECK(parser.clockAnchor() == initialClock);
                    CHECK(parser.restoreSnapshot(after));
                    CHECK(parser.clockAnchor() == updatedClock);
                }
                clockUpdateSeen = true;
            }
            const auto& update = packet.gameState.controlVehicle;
            if (time >= 31.65f && time <= 31.68f && !packet.gameState.controlObjectDirty &&
                packet.gameState.compressionPointUpdated) {
                // At this seek checkpoint the last full vehicle pose is
                // about 25 m behind the current pilot mount. Skipping partial
                // positions until a frame has rendered leaves the cockpit
                // behind even though the packets describe its movement.
                const auto* vehicle = parser.getGhostTracker().getGhost(66);
                const auto* player = parser.getGhostTracker().getGhost(107);
                const auto& pilot = packet.gameState.compressionPoint;
                CHECK(vehicle && player && player->mountObject == 66 && player->mountNode == 0);
                CHECK(std::abs(pilot.y - (-205.23f)) < 0.05f);
                CHECK(std::abs(vehicle->position.y - (-230.12f)) < 0.05f);
                mountedCompressionSeen = true;
            }
            if (!update.present || time < 29.0f) continue;
            const auto* vehicle = parser.getGhostTracker().getGhost(packet.gameState.controlPilotedGhostIndex);
            CHECK(vehicle && vehicle->className == "FlyingVehicle");
            CHECK(vehicle->hasPosition && vehicle->hasRotation && vehicle->hasLinearMomentum);
            CHECK(vehicle->position.x == update.position.x && vehicle->position.y == update.position.y &&
                  vehicle->position.z == update.position.z);
            CHECK(vehicle->rotation.w == update.rotation.w && vehicle->linearMomentum.y == update.linearMomentum.y);
            if (anchors++ == 0) first = vehicle->position;
            maxDistance = std::max(maxDistance, std::hypot(vehicle->position.x - first.x, vehicle->position.y - first.y));
        }
        CHECK(anchors > 8 && maxDistance > 500.0f && clockUpdateSeen && mountedCompressionSeen);
        CHECK(!openingTargets.clientSensorGroupKnown);
        CHECK(parser.captureSnapshot().clientSensorGroupKnown && parser.clientSensorGroup() == 1);
        parser.reset();
    }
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
    CHECK(parser.getBackpackHud().bitmap == "gui/hud_new_packenergy");
    parser.handleHudRemoteCommand("setBackpackHudItem", {"setBackpackHudItem", "3", "1"});
    parser.handleHudRemoteCommand("updatePackText", {"updatePackText", "5"});
    parser.handleHudRemoteCommand("setRepairPackIconOn", {"setRepairPackIconOn"});
    CHECK(parser.getBackpackHud().bitmap == "gui/hud_new_packrepair_armed");
    parser.handleHudRemoteCommand("setRepairPackIconOff", {"setRepairPackIconOff"});
    CHECK(parser.getBackpackHud().bitmap == "gui/hud_new_packrepair");
    CHECK(parser.getBackpackHud().active);
    CHECK(parser.getBackpackHud().text == "5");
    parser.handleHudRemoteCommand("setInventoryHudClearAll", {"setInventoryHudClearAll"});
    CHECK(!parser.getBackpackHud().active);
    CHECK(parser.getInventoryHud().slotOrder.empty());
    // Matched native HudInventory: insertion order, duplicate adds ignored,
    // and a removed/re-added item appears at the end.
    auto inventoryItem = [&](const char* id, const char* count, bool add = true) {
        parser.handleHudRemoteCommand("setInventoryHudItem",
            {"setInventoryHudItem", id, count, add ? "1" : "0"});
    };
    inventoryItem("3", "31");
    inventoryItem("1", "11");
    inventoryItem("0", "1");
    inventoryItem("2", "21");
    CHECK(parser.getInventoryHud().slotOrder == std::vector<int>({3, 1, 0, 2}));
    inventoryItem("1", "12");
    CHECK(parser.getInventoryHud().slots.at(1) == 11);
    parser.handleHudRemoteCommand("setInventoryHudAmount", {"setInventoryHudAmount", "1", "12"});
    CHECK(parser.getInventoryHud().slots.at(1) == 12);
    inventoryItem("1", "0", false);
    CHECK(parser.getInventoryHud().slotOrder == std::vector<int>({3, 0, 2}));
    inventoryItem("1", "13");
    CHECK(parser.getInventoryHud().slotOrder == std::vector<int>({3, 0, 2, 1}));
    CHECK(parser.getInventoryHud().slots.at(1) == 13);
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
