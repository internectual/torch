#include "sim/game_connection.h"
#include "game/live_move.h"
#include "game/link_beam.h"
#include "game/observer_parity.h"
#include "sim/net_interface.h"
#include "core/timer.h"
#include "net/v12_protocol.h"
#include "net/v12_bitstream.h"
#include <fcntl.h>
#include <functional>
#include "sim/net_string_table.h"
#include "sim/camera.h"
#include "sim/player.h"
#include "sim/projectiles.h"
#include "sim/vehicle.h"
#include "sim/path_manager.h"
#include "sim/ghost_priority.h"
#include "sim/force_field.h"
#include "sim/static_shapes.h"
#include "sim/trigger.h"
#include "fs/file_system.h"
#include "fs/vl2_archive.h"
#include "sim/projectile_aim.h"
#include <map>
#include <set>
#include "sim/sim_state.h"
#include "game/demo.h"
#include "net/network.h"
#include "script/script_engine.h"
#include "script/torquescript.h"
#include "game/game.h"
#include "core/engine.h"
#include "core/console.h"

#include <cassert>
#include <limits>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <thread>

int main() {
    setenv("ALSOFT_DRIVERS", "null", 1);
    {
        TorqueScript variables;
        variables.setGlobal("$pref::CheckboxSyncProbe", VMValue(0));
        variables.setGlobal("$Pref::CheckboxSyncProbe", VMValue(1));
        assert(variables.getGlobal("$pref::CheckboxSyncProbe").toInt() == 1);
        assert(Console::instance().find("$pref::CheckboxSyncProbe") != nullptr);
        assert(Console::instance().find("$Pref::CheckboxSyncProbe") == nullptr);
    }
    {
        const auto forward = LiveMovePolicy::makeMove({.forward = true, .right = true,
                                                       .jump = true, .fire = true});
        assert(forward.x == 32 && forward.y == 32 && forward.z == 32);
        assert(forward.trigger[0] && !forward.trigger[1] && forward.trigger[2]);
        const auto backward = LiveMovePolicy::makeMove({.backward = true, .left = true,
                                                        .jet = true, .freeLook = true});
        assert(backward.x == 0 && backward.y == 0 && backward.z == 0);
        assert(!backward.trigger[0] && !backward.trigger[1] && backward.trigger[3] &&
               backward.freeLook);
        const auto neutral = LiveMovePolicy::makeMove({});
        assert(neutral.x == 16 && neutral.y == 16 && neutral.z == 16);
        float accumulatedPitch = 0.0f, accumulatedYaw = 0.0f;
        LiveMovePolicy::accumulateLook(accumulatedPitch, accumulatedYaw, 0.1f, -0.2f);
        LiveMovePolicy::accumulateLook(accumulatedPitch, accumulatedYaw, 0.2f, 0.3f);
        const auto look = LiveMovePolicy::makeMove({.yaw = accumulatedYaw,
                                                    .pitch = accumulatedPitch});
        assert(look.yaw == 1043 && look.pitch == 3129);
        assert(look.x == 16 && look.y == 16);
        const auto leftLook = LiveMovePolicy::makeMove({.yaw = -1.0f});
        assert(LiveMovePolicy::angleRadians(leftLook.yaw) < 0.0f);
        assert(LiveMovePolicy::yawDeltaFromMouseX(10.0f) > 0.0f);
        assert(LiveMovePolicy::yawDeltaFromMouseX(-10.0f) < 0.0f);
        const auto invalidAngles = LiveMovePolicy::makeMove({
            .yaw = std::numeric_limits<float>::infinity(),
            .pitch = std::numeric_limits<float>::quiet_NaN()});
        assert(invalidAngles.yaw == 0 && invalidAngles.pitch == 0);
        assert(LiveMovePolicy::shouldCaptureMouse(true, false, false));
        assert(!LiveMovePolicy::shouldCaptureMouse(true, false, true));
        assert(!LiveMovePolicy::shouldCaptureMouse(true, true, false));
        assert(!LiveMovePolicy::shouldCaptureMouse(false, false, false));
        assert(LiveMovePolicy::shouldResumeLiveGameForContent("PlayGui", true, true));
        assert(!LiveMovePolicy::shouldResumeLiveGameForContent("PlayGui", true, false));
        assert(!LiveMovePolicy::shouldResumeLiveGameForContent("LobbyGui", true, true));
        assert(LiveMovePolicy::shouldAdvanceLivePlaybackInShell(true, true, true));
        assert(!LiveMovePolicy::shouldAdvanceLivePlaybackInShell(false, true, true));
        assert(!LiveMovePolicy::shouldAdvanceLivePlaybackInShell(true, false, true));
        assert(!LiveMovePolicy::shouldAdvanceLivePlaybackInShell(true, true, false));
        assert(LiveMovePolicy::shouldMutateLocalWeaponState(false));
        assert(!LiveMovePolicy::shouldMutateLocalWeaponState(true));
        assert(ObserverParity::shouldCycleReplayTargets(true, false));
        assert(!ObserverParity::shouldCycleReplayTargets(true, true));
        assert(ObserverParity::shouldCycleLiveTargets(true, true, true));
        assert(!ObserverParity::shouldCycleLiveTargets(true, false, false));
        assert(!ObserverParity::shouldCycleLiveTargets(false, true, true));
        constexpr float bodyYaw = 0.7f, headYaw = -0.2f, headPitch = 0.15f;
        const auto playerAim = playerAimDirection(bodyYaw, headYaw, headPitch, 0.8f);
        const auto cameraAim = T2Demo::cameraDirectionFromYawPitch(
            bodyYaw + headYaw * 0.8f, headPitch * 0.8f);
        assert(std::fabs(playerAim.x - cameraAim.x) < 1e-6f);
        assert(std::fabs(playerAim.y - cameraAim.y) < 1e-6f);
        assert(std::fabs(playerAim.z - cameraAim.z) < 1e-6f);
    }
    {
        GhostPriority::Scope scope;
        scope.position = {0, 0, 0};
        scope.forward = {0, 1, 0};
        scope.visibleDistance = 100.0f;
        scope.cosFov = 0.7071f;
        const GhostPriority::Interest ordinary{};
        const float inFront = GhostPriority::score({0, 10, 0}, {}, scope, ordinary, 0);
        const float behind = GhostPriority::score({0, -10, 0}, {}, scope, ordinary, 0);
        assert(inFront > behind);
        assert(GhostPriority::score({0, 10, 0}, {}, scope, ordinary, 5) == inFront + 0.5f);
        assert(GhostPriority::score({0, 10, 0}, {}, scope, ordinary, 5, false) == 0.5f);
        GhostPriority::Interest player;
        player.player = true;
        assert(GhostPriority::score({0, 10, 0}, {}, scope, player, 0) == inFront + 0.15f);
        GhostPriority::Interest ownedProjectile;
        ownedProjectile.projectile = true;
        ownedProjectile.ownedProjectile = true;
        assert(GhostPriority::score({0, 10, 0}, {0, -10, 0}, scope, ownedProjectile, 0) > inFront + 0.29f);
    }
    ScriptEngine providerEngine;
    assert(providerEngine.init());
    {
        GameConnection sender;
        sender.curRate.updateDelay = 1;
        sender.curRate.packetSize = 450;
        std::vector<std::vector<uint8_t>> packets;
        sender.deliver = [&](const std::vector<uint8_t>& packet) { packets.push_back(packet); };
        V12::ProtocolState peer(sender.getConnectSequence());
        auto headerOf = [](const std::vector<uint8_t>& packet) {
            V12BitStream stream(packet.data(), packet.size());
            V12::DnetHeader header;
            assert(V12::readDnetHeader(stream, header));
            return header;
        };
        for (int i = 0; i < 30; ++i) sender.checkPacketSend(i * 0.002);
        assert(packets.size() == 30 && sender.moves.empty());
        for (const auto& packet : packets)
            assert(peer.processReceived(headerOf(packet)).accepted);
        assert(!peer.windowFull());

        sender.checkPacketSend(0.1);
        assert(packets.size() == 31);
        const auto acknowledgement = headerOf(packets.back());
        assert(acknowledgement.packetType == V12::PacketType::Ack);
        assert(peer.processReceived(acknowledgement).accepted);
        const auto peerAck = peer.buildPacket(V12::PacketType::Ack);
        sender.receivePacket(peerAck.data(), peerAck.size());
        const size_t beforeResume = packets.size();
        sender.checkPacketSend(0.2);
        assert(packets.size() == beforeResume + 1);
        assert(headerOf(packets.back()).packetType == V12::PacketType::Data);
    }
    {
        AudioSystem audio;
        assert(audio.init());
        auto* stream = audio.createPcmStream(1.0f, 20);
        assert(stream);
        std::array<int16_t, 160> frame{};
        for (int i = 0; i < (int)frame.size(); ++i)
            frame[i] = static_cast<int16_t>(std::sin(i * 0.1f) * 6000.0f);
        assert(audio.queuePcm16(stream, frame.data(), frame.size()));
        audio.pauseAll();
        assert(stream->paused);
        assert(audio.queuePcm16(stream, frame.data(), frame.size()));
        audio.updateStreams();
        assert(stream->paused);
        audio.resumeAll();
        audio.finishPcmStream(stream);
        for (int i = 0; i < 1000 && !audio.pcmStreamDrained(stream); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        assert(audio.pcmStreamDrained(stream));
        audio.releasePcmStream(stream);
        assert(!audio.isSourceAlive(stream));

        auto* cancelled = audio.createPcmStream(1.0f, 20);
        assert(cancelled && audio.queuePcm16(cancelled, frame.data(), frame.size()));
        audio.releasePcmStream(cancelled);
        audio.shutdown();
    }
    {
        GameConnection listener;
        listener.maxVoiceChannels = 1;
        listener.wouldListenTo[1] = false;
        assert(!listener.startListening(1));
        assert(listener.curVoiceChannels == 0 && !listener.listeningTo[1]);
    }
    auto* testFileSystem = new FileSystem;
    assert(testFileSystem->init({"/home/methodown/t2-linux"}));
    Vl2Archive scriptsArchive;
    assert(scriptsArchive.open("/home/methodown/t2-linux/base/scripts.vl2"));
    std::vector<uint8_t> gameGuiData;
    assert(scriptsArchive.readFile("gui/GameGui.gui", gameGuiData) && !gameGuiData.empty());
    Engine::instance().filesys = testFileSystem;
    Engine::instance().scr = &providerEngine;
    TorqueScript* utilityScript = providerEngine.ts();
    {
        const uint64_t beforeCreation = providerEngine.objectTreeRevision;
        utilityScript->execute("new SimGroup(TestTreeRevisionGroup) {};"
                               "new SimObject(TestTreeRevisionChild) {};"
                               "TestTreeRevisionGroup.add(TestTreeRevisionChild);");
        assert(providerEngine.objectTreeRevision > beforeCreation);
        auto* treeGroup = providerEngine.findObject("TestTreeRevisionGroup");
        auto* treeChild = providerEngine.findObject("TestTreeRevisionChild");
        assert(treeGroup && treeChild);
        assert(treeGroup->internals["__childCount"].toInt() == 1);
        assert(treeGroup->internals["__child0"].toString() == std::to_string(treeChild->id));
        const uint64_t beforeDeletion = providerEngine.objectTreeRevision;
        assert(providerEngine.deleteScriptObject("TestTreeRevisionGroup"));
        assert(providerEngine.objectTreeRevision > beforeDeletion);
    }
    {
        // CenterPrint.cs: an indexed global after an obj.field read in the
        // same expression is still the global, not a field of that object.
        utilityScript->execute("new SimObject(TestPrintDlg) { extent = \"550 56\"; };"
                               "$TestPrintSizes[3] = 36;"
                               "function testPrintSize(%lines) {"
                               "  TestPrintDlg.extent = firstWord(TestPrintDlg.extent) @ \" \" @ $TestPrintSizes[%lines];"
                               "  $testPrintMixed = TestPrintDlg.extent @ \"|\" @ %lines @ \"|\" @ $TestPrintSizes[3]; }"
                               "testPrintSize(3);"
                               "$testPrintExtent = TestPrintDlg.extent;");
        assert(utilityScript->getGlobal("$testPrintExtent").toString() == "550 36");
        assert(utilityScript->getGlobal("$testPrintMixed").toString() == "550 36|3|36");
        // hud.cs setLineHud reads its %a0..%a3 parameters as %a[%i].
        utilityScript->execute("function testLocalIndex(%a0, %a1) { %a[2] = \"c\"; "
                               "  $testLocalIndex = %a[0] @ %a[1] @ %a2; }"
                               "testLocalIndex(\"a\", \"b\");");
        assert(utilityScript->getGlobal("$testLocalIndex").toString() == "abc");
        assert(providerEngine.deleteScriptObject("TestPrintDlg"));
    }
    {
        // GuiControl::resize / parentResized: each sizing mode against a
        // 640x480 root grown to 1280x960.
        utilityScript->execute(
            "new GuiControl(TestSizeRoot) { position = \"0 0\"; extent = \"640 480\"; };"
            "new GuiControl(TestSizeKeep) { horizSizing = \"right\"; vertSizing = \"bottom\";"
            "  position = \"10 20\"; extent = \"100 50\"; };"
            "new GuiControl(TestSizeFar) { horizSizing = \"left\"; vertSizing = \"top\";"
            "  position = \"500 400\"; extent = \"100 50\"; };"
            "new GuiControl(TestSizeFill) { horizSizing = \"width\"; vertSizing = \"height\";"
            "  position = \"8 8\"; extent = \"624 464\"; };"
            "new GuiControl(TestSizeMid) { horizSizing = \"center\"; vertSizing = \"relative\";"
            "  position = \"270 100\"; extent = \"100 40\"; };"
            "new HudNavDisplay(TestSizeNav) { position = \"0 0\"; extent = \"640 480\"; };"
            "TestSizeRoot.add(TestSizeKeep); TestSizeRoot.add(TestSizeFar); TestSizeRoot.add(TestSizeFill);"
            "TestSizeRoot.add(TestSizeMid); TestSizeRoot.add(TestSizeNav);");
        GuiRenderer gui;
        gui.refresh();
        GuiControl* root = gui.findControl("TestSizeRoot");
        assert(root && root->children.size() == 5);
        GuiRenderer::resizeControl(root, 0, 0, 1280, 960);
        auto bounds = [&](const char* name) {
            const GuiControl* c = gui.findControl(name);
            assert(c);
            return std::array<int, 4>{(int)c->posX, (int)c->posY, (int)c->extentX, (int)c->extentY};
        };
        assert((bounds("TestSizeKeep") == std::array<int, 4>{10, 20, 100, 50}));
        assert((bounds("TestSizeFar") == std::array<int, 4>{1140, 880, 100, 50}));
        assert((bounds("TestSizeFill") == std::array<int, 4>{8, 8, 1264, 944}));
        assert((bounds("TestSizeMid") == std::array<int, 4>{590, 200, 100, 80}));
        assert((bounds("TestSizeNav") == std::array<int, 4>{0, 0, 1280, 960}));
        utilityScript->execute("$testSizeFar = TestSizeFar.extent @ \"|\" @ TestSizeFar.position;");
        assert(utilityScript->getGlobal("$testSizeFar").toString() == "100 50|1140 880");
        for (const char* name : {"TestSizeKeep", "TestSizeFar", "TestSizeFill", "TestSizeMid",
                                 "TestSizeNav", "TestSizeRoot"})
            providerEngine.deleteScriptObject(name);
    }
    utilityScript->execute("new GuiCanvas(TestExtentCanvas) { extent = \"800 600\"; };"
                           "new GuiButtonCtrl(TestCloseButton) { position = \"758 7\"; extent = \"35 22\"; };"
                           "new ShellRadioButton(TestRadioLight) { extent = \"80 30\"; };"
                           "new ShellRadioButton(TestRadioMedium) { extent = \"80 30\"; };"
                           "new ShellRadioButton(TestRadioHeavy) { extent = \"80 30\"; };"
                           "TestExtentCanvas.add(TestCloseButton); TestExtentCanvas.add(TestRadioLight);"
                           "TestExtentCanvas.add(TestRadioMedium); TestExtentCanvas.add(TestRadioHeavy);");
    {
        GuiRenderer gui;
        gui.refresh();
        const auto* close = gui.findControl("TestCloseButton");
        assert(close && close->extentX == 35.0f && close->extentY == 22.0f);
        const auto* radioParent = gui.findControl("TestExtentCanvas");
        assert(radioParent && radioParent->children.size() == 4);
        assert(radioParent->children[1]->name == "TestRadioLight");
        assert(radioParent->children[2]->name == "TestRadioMedium");
        assert(radioParent->children[3]->name == "TestRadioHeavy");
        assert(gui.soToGui("TestExtentCanvas", nullptr) == gui.findControl("TestExtentCanvas"));
    }
    {
        // A ShellFancyArray list (headerBitmap, rowHeight 19): a click picks
        // the row drawn under it, below the 16px column header.
        utilityScript->execute(
            "new ShellFancyTextList(TestFancyList) { position = \"100 50\"; extent = \"300 200\";"
            "  headerBitmap = \"gui/server_tabs\"; rowHeight = \"19\"; };"
            "TestExtentCanvas.add(TestFancyList);");
        GuiRenderer gui;
        gui.refresh();
        GuiControl* list = gui.findControl("TestFancyList");
        assert(list);
        list->listColumns.push_back({0, "Name", 300, 300, 300, ""});
        for (int i = 0; i < 6; ++i) {
            list->listRows.push_back("row" + std::to_string(i));
            list->listRowIds.push_back(i);
        }
        gui.handleInput(150, 50 + 8, true);                // the header
        assert(list->selectedRow == -1);
        gui.handleInput(150, 50 + 16 + 3, true);           // first row
        assert(list->selectedRow == 0);
        gui.handleInput(150, 50 + 16 + 19 * 2 + 10, true); // third row
        assert(list->selectedRow == 2);
        providerEngine.deleteScriptObject("TestFancyList");
    }
    for (const char* name : {"TestRadioLight", "TestRadioMedium", "TestRadioHeavy",
                             "TestCloseButton", "TestExtentCanvas"})
        assert(providerEngine.deleteScriptObject(name));
    assert(std::abs(utilityScript->callFunction("mAtan", {VMValue(1.0), VMValue(0.0)}).toFloat() -
                    1.5707963f) < 1e-5f);
    assert(utilityScript->callFunction("mRound", {VMValue(-1.5)}).toInt() == -2);
    assert(utilityScript->callFunction("mClampI", {VMValue(9), VMValue(0), VMValue(3)}).toInt() == 3);
    assert(utilityScript->callFunction("mClampF", {VMValue(-1.0), VMValue(3.0), VMValue(0.0)}).toFloat() == 0.0f);
    assert(utilityScript->callFunction("mFloatLength", {}).toFloat() == 0.0f);
    assert(utilityScript->callFunction("mFloatLength", {VMValue(12.3456), VMValue(2)}).toFloat() == 12.35f);
    assert(utilityScript->callFunction("setWindVelocity", {VMValue("1 2 3")}).toInt() == 1);
    const std::string windBeforeInvalid = utilityScript->callFunction("getWindVelocity", {}).toString();
    assert(utilityScript->callFunction("setWindVelocity", {}).toInt() == 0);
    assert(utilityScript->callFunction("setWindVelocity", {VMValue("not a vector")}).toInt() == 0);
    assert(utilityScript->callFunction("setWindVelocity", {VMValue("1 2")}).toInt() == 0);
    assert(utilityScript->callFunction("getWindVelocity", {}).toString() == windBeforeInvalid);
    assert(utilityScript->callFunction("setWindVelocity", {VMValue("0 0 0")}).toInt() == 1);
    assert(utilityScript->callFunction("VectorCross", {VMValue("1 0 0"), VMValue("0 1 0")}).toString() == "0 0 1");
    // game/banList.cc: bans by unique id; an absolute time already past is
    // not added.
    utilityScript->execute("BanList::add(5, \"IP:1.2.3.4:28000\", 60); $ban5 = BanList::isBanned(5, \"\");"
                           "$ban6 = BanList::isBanned(6, \"IP:1.2.3.4:28000\"); BanList::removeBan(5, \"\");"
                           "$ban5after = BanList::isBanned(5, \"\"); BanList::addAbsolute(7, \"IP:1.2.3.4:1\", 1);"
                           "$ban7 = BanList::isBanned(7, \"\");");
    assert(utilityScript->getGlobal("$ban5").toInt() == 1 && utilityScript->getGlobal("$ban6").toInt() == 0 &&
           utilityScript->getGlobal("$ban5after").toInt() == 0 && utilityScript->getGlobal("$ban7").toInt() == 0);
    // GameConnection::setBlackOut: no time sets the level at once; a timed
    // fade starts from the other extreme.
    {
        GameConnection blackOut;
        blackOut.setBlackOut(true, 0);
        assert(blackOut.getBlackOut() == 1.0f);
        blackOut.setBlackOut(false, 4000);
        assert(blackOut.getBlackOut() > 0.9f);
        blackOut.setBlackOut(false, 0);
        assert(blackOut.getBlackOut() == 0.0f);
    }
    // setBeaconNames: the HUD's beacon labels by type, shipped defaults
    // until the server sends its own.
    assert(beaconName(2) == "Bomb Target");
    utilityScript->execute("setBeaconNames(\"T\", \"M\", \"V\");");
    assert(beaconName(0) == "T" && beaconName(1) == "M" && beaconName(2) == "V");
    utilityScript->execute("setBeaconNames(\"Target Beacon\", \"Marker Beacon\", \"Bomb Target\");");
    // MissionArea::getArea / setArea.
    utilityScript->execute("new MissionArea(TestArea) { area = \"-512 -256 1024 768\"; };"
                           "$areaBefore = TestArea.getArea(); TestArea.setArea(1, 2, 3, 4); $areaAfter = TestArea.getArea();"
                           "TestArea.delete();");
    assert(utilityScript->getGlobal("$areaBefore").toString() == "-512 -256 1024 768");
    assert(utilityScript->getGlobal("$areaAfter").toString() == "1 2 3 4");
    // A bare identifier is a constant operand inside an argument
    // expression, a string literal only as the whole argument.
    utilityScript->execute("$bareDiv = isObject(NoSuchGroup/NoChild); $bareCat = strlen(abc @ def); $bareArg = strlen(abc);");
    assert(utilityScript->getGlobal("$bareDiv").toInt() == 0 && utilityScript->getGlobal("$bareCat").toInt() == 6 &&
           utilityScript->getGlobal("$bareArg").toInt() == 3);
    utilityScript->callFunction("setRandomSeed", {VMValue(7)});
    const int firstRandom = utilityScript->callFunction("getRandom", {VMValue(-3), VMValue(3)}).toInt();
    assert(firstRandom >= -3 && firstRandom <= 3);
    assert(utilityScript->callFunction("getRandom", {VMValue(INT32_MIN), VMValue(INT32_MAX)}).toInt() >= INT32_MIN);
    const int realTime = utilityScript->callFunction("getRealTime", {}).toInt();
    assert(realTime != 0);
    assert(utilityScript->callFunction("getSimTime", {}).toInt() >= 0);
    {
        // A tick callback may delete a later object or create a replacement.
        // New objects start ticking on the next pass, even if a name is reused.
        struct TickProbe : EngineObject {
            bool processesTicks() const override { return true; }
        };
        utilityScript->execute("new SimObject(TickFirst); new SimObject(TickDeleted);"
                               "new SimObject(TickRenamed);");
        for (const char* name : {"TickFirst", "TickDeleted", "TickRenamed"}) {
            auto* object = providerEngine.findObject(name);
            assert(object);
            object->engine = std::make_shared<TickProbe>();
            object->engine->script = object;
        }
        const int firstId = providerEngine.findObject("TickFirst")->id;
        const int deletedId = providerEngine.findObject("TickDeleted")->id;
        const int renamedId = providerEngine.findObject("TickRenamed")->id;
        std::vector<int> visited;
        EngineObjects::forEachTicking([&](EngineObject& object) {
            visited.push_back(object.script->id);
            if (object.script->id != firstId) return;
            assert(providerEngine.deleteScriptObject("TickDeleted"));
            utilityScript->execute("new SimObject(TickDeleted); TickRenamed.setName(TickMoved);");
            auto* replacement = providerEngine.findObject("TickDeleted");
            replacement->engine = std::make_shared<TickProbe>();
            replacement->engine->script = replacement;
        });
        assert((visited == std::vector<int>{firstId, renamedId}));
        const int replacementId = providerEngine.findObject("TickDeleted")->id;
        assert(replacementId != deletedId);
        visited.clear();
        EngineObjects::forEachTicking([&](EngineObject& object) {
            visited.push_back(object.script->id);
        });
        assert((visited == std::vector<int>{firstId, renamedId, replacementId}));
        for (const char* name : {"TickFirst", "TickDeleted", "TickMoved"})
            assert(providerEngine.deleteScriptObject(name));
    }
    {
        struct MoveProbe : GameBase {
            int processed = 0;
            std::function<void()> onMove;
            void processMove(const ClientMoveIn*) override {
                ++processed;
                if (onMove) onMove();
            }
        };
        struct MoveConnection : GameConnection {
            std::function<void()> onGetMoves;
            void getMoveList() override { if (onGetMoves) onGetMoves(); }
        };
        utilityScript->execute("new SimObject(TickControlled); new GameConnection(TickConnection);");
        auto* actorScript = providerEngine.findObject("TickControlled");
        auto actor = std::make_shared<MoveProbe>();
        actorScript->engine = actor;
        actor->script = actorScript;
        auto* connectionScript = providerEngine.findObject("TickConnection");
        auto connection = std::make_shared<MoveConnection>();
        connectionScript->engine = connection;
        connection->script = connectionScript;
        connection->setControlObject(providerEngine.objectKey(actorScript));
        connection->moves.push_back(ClientMoveIn{});
        connection->onGetMoves = [&] { assert(providerEngine.deleteScriptObject("TickControlled")); };
        SimState::advanceServer(0.0);
        SimState::advanceServer(0.033);
        assert(actor->processed == 0 && connection->moves.size() == 1);

        // Deleting the connection during a move must not consume more moves.
        utilityScript->execute("new SimObject(TickControlled);");
        actorScript = providerEngine.findObject("TickControlled");
        actor = std::make_shared<MoveProbe>();
        actorScript->engine = actor;
        actor->script = actorScript;
        connection->onGetMoves = nullptr;
        connection->setControlObject({});
        connection->setControlObject(providerEngine.objectKey(actorScript));
        connection->moves.push_back(ClientMoveIn{});
        actor->onMove = [&] { assert(providerEngine.deleteScriptObject("TickConnection")); };
        SimState::advanceServer(0.065);
        assert(actor->processed == 1 && connection->moves.size() == 1);
        assert(providerEngine.deleteScriptObject("TickControlled"));
    }
    {
        // A trigger callback can delete both itself and another overlapping
        // trigger. The remaining candidate list must not contain live pointers.
        utilityScript->execute("datablock TriggerData(DeleteTriggerData) {};"
                               "function DeleteTriggerData::onEnterTrigger(%data, %trigger, %object) {"
                               "  $deleteTriggerCalls++; FirstDeleteTrigger.delete(); SecondDeleteTrigger.delete(); }"
                               "new Trigger(FirstDeleteTrigger) { dataBlock = DeleteTriggerData;"
                               "  polyhedron = \"-2 -2 -2 4 0 0 0 4 0 0 0 4\"; };"
                               "new Trigger(SecondDeleteTrigger) { dataBlock = DeleteTriggerData;"
                               "  polyhedron = \"-2 -2 -2 4 0 0 0 4 0 0 0 4\"; };"
                               "new StaticShape(DeleteTriggerSubject); $deleteTriggerCalls = 0;");
        auto* subject = EngineObjects::get<ShapeBase>("DeleteTriggerSubject");
        assert(subject);
        float lo[3], hi[3];
        subject->worldBox(lo, hi);
        triggersPotentialEnter(subject->handle(), lo, hi);
        assert(utilityScript->getGlobal("$deleteTriggerCalls").toInt() == 1);
        assert(!providerEngine.findObject("FirstDeleteTrigger"));
        assert(!providerEngine.findObject("SecondDeleteTrigger"));
        assert(providerEngine.deleteScriptObject("DeleteTriggerSubject"));
        utilityScript->execute("datablock TriggerData(LeaveDeleteTriggerData) { tickPeriodMS = 0; };"
                               "function LeaveDeleteTriggerData::onEnterTrigger(%data, %trigger, %object) {}"
                               "function LeaveDeleteTriggerData::onLeaveTrigger(%data, %trigger, %object) {"
                               "  $leaveDeleteCalls++; %trigger.delete(); }"
                               "function LeaveDeleteTriggerData::onTickTrigger(%data, %trigger) { $afterLeaveTicks++; }"
                               "new Trigger(LeaveDeleteTrigger) { dataBlock = LeaveDeleteTriggerData;"
                               "  polyhedron = \"-2 -2 -2 4 0 0 0 4 0 0 0 4\"; };"
                               "new StaticShape(LeaveDeleteFirst); new StaticShape(LeaveDeleteSecond);"
                               "$leaveDeleteCalls = 0; $afterLeaveTicks = 0;");
        auto* triggerScript = providerEngine.findObject("LeaveDeleteTrigger");
        auto triggerState = triggerScript->engine;
        auto* trigger = dynamic_cast<TriggerObject*>(triggerState.get());
        assert(trigger);
        trigger->potentialEnterObject(EngineObjects::get<ShapeBase>("LeaveDeleteFirst")->handle());
        trigger->potentialEnterObject(EngineObjects::get<ShapeBase>("LeaveDeleteSecond")->handle());
        assert(trigger->objects.size() == 2);
        auto* leaving = EngineObjects::get<ShapeBase>("LeaveDeleteSecond");
        leaving->transform[3] = leaving->transform[7] = leaving->transform[11] = 100.0f;
        trigger->processTick();
        trigger->processTick();
        assert(utilityScript->getGlobal("$leaveDeleteCalls").toInt() == 1);
        assert(utilityScript->getGlobal("$afterLeaveTicks").toInt() == 0);
        assert(!providerEngine.findObject("LeaveDeleteTrigger"));
        for (const char* name : {"LeaveDeleteFirst", "LeaveDeleteSecond"})
            assert(providerEngine.deleteScriptObject(name));
    }
    {
        // Control links are object relationships, not names that can be
        // inherited by a replacement after either endpoint is deleted.
        utilityScript->execute("new Camera(RemovedControl); new GameConnection(RemovedController);");
        auto* actor = EngineObjects::get<GameBase>("RemovedControl");
        auto* connection = EngineObjects::get<GameConnection>("RemovedController");
        assert(actor && connection);
        connection->setControlObject(providerEngine.objectKey(actor->script));
        assert(!actor->controllingClient.empty());
        assert(providerEngine.deleteScriptObject("RemovedControl"));
        assert(connection->controlObject().empty());
        utilityScript->execute("new Camera(RemovedControl);");
        actor = EngineObjects::get<GameBase>("RemovedControl");
        connection->setControlObject(providerEngine.objectKey(actor->script));
        assert(!actor->controllingClient.empty());
        assert(providerEngine.deleteScriptObject("RemovedController"));
        assert(actor->controllingClient.empty());
        assert(providerEngine.deleteScriptObject("RemovedControl"));
    }
    {
        // Net GameConnection::setControlObject detaches an object from the
        // Player driving it before assigning the new client's control link.
        utilityScript->execute("new Player(TransferDriver); new Turret(TransferControl);");
        auto* driver = EngineObjects::get<PlayerObject>("TransferDriver");
        auto* controlled = EngineObjects::get<ShapeBase>("TransferControl");
        assert(driver && controlled);
        driver->setControlObject(providerEngine.objectKey(controlled->script));
        assert(driver->controlObject == providerEngine.objectKey(controlled->script));
        utilityScript->execute("new GameConnection(TransferConnection);");
        auto* connection = EngineObjects::get<GameConnection>("TransferConnection");
        assert(connection);
        connection->setControlObject(providerEngine.objectKey(controlled->script));
        assert(driver->controlObject.empty());
        assert(connection->controlObject() == providerEngine.objectKey(controlled->script));
        assert(controlled->controllingObject.empty());
        assert(providerEngine.deleteScriptObject("TransferConnection"));
        for (const char* name : {"TransferDriver", "TransferControl"})
            assert(providerEngine.deleteScriptObject(name));
    }
    {
        utilityScript->execute("new Player(DeleteDriver); new Turret(DeleteDrivenObject);");
        auto* driver = EngineObjects::get<PlayerObject>("DeleteDriver");
        auto* driven = EngineObjects::get<ShapeBase>("DeleteDrivenObject");
        assert(driver && driven);
        driver->setControlObject(providerEngine.objectKey(driven->script));
        assert(providerEngine.deleteScriptObject("DeleteDriver"));
        assert(driven->controllingObject.empty() && driven->controllingClient.empty());
        utilityScript->execute("new Player(DeleteDriver); DeleteDriver.setControlObject(DeleteDrivenObject);");
        driver = EngineObjects::get<PlayerObject>("DeleteDriver");
        assert(driver && !driver->controlObject.empty());
        assert(providerEngine.deleteScriptObject("DeleteDrivenObject"));
        assert(driver->controlObject.empty());
        assert(providerEngine.deleteScriptObject("DeleteDriver"));
    }
    {
        utilityScript->execute("datablock TriggerData(NotifyTriggerData) { tickPeriodMS = 0; };"
                               "function NotifyTriggerData::onEnterTrigger(%data, %trigger, %object) {}"
                               "function NotifyTriggerData::onLeaveTrigger(%data, %trigger, %object) {"
                               "  $notifyLeaves++; $notifyGone = %object; }"
                               "new Trigger(NotifyTrigger) { dataBlock = NotifyTriggerData;"
                               "  polyhedron = \"-2 -2 -2 4 0 0 0 4 0 0 0 4\"; };"
                               "new StaticShape(NotifyOccupant); $notifyLeaves = 0;");
        auto* trigger = EngineObjects::get<TriggerObject>("NotifyTrigger");
        auto* occupant = EngineObjects::get<ShapeBase>("NotifyOccupant");
        assert(trigger && occupant);
        const int occupantId = occupant->script->id;
        trigger->potentialEnterObject(occupant->handle());
        assert(trigger->objects.size() == 1);
        assert(providerEngine.deleteScriptObject("NotifyOccupant"));
        assert(trigger->objects.empty());
        assert(utilityScript->getGlobal("$notifyLeaves").toInt() == 1);
        assert(utilityScript->getGlobal("$notifyGone").toInt() == occupantId);
        utilityScript->execute("new StaticShape(NotifyOccupant);");
        occupant = EngineObjects::get<ShapeBase>("NotifyOccupant");
        trigger->potentialEnterObject(occupant->handle());
        occupant->transform[3] = 100.0f;
        trigger->processTick();
        trigger->processTick();
        assert(trigger->objects.empty());
        assert(utilityScript->getGlobal("$notifyLeaves").toInt() == 2);
        assert(providerEngine.deleteScriptObject("NotifyOccupant"));
        assert(utilityScript->getGlobal("$notifyLeaves").toInt() == 2); // notification cleared on exit

        // Deleting another occupant inside a leave callback changes the list
        // reentrantly; each occupant must leave exactly once.
        utilityScript->execute("function NotifyTriggerData::onLeaveTrigger(%data, %trigger, %object) {"
                               "  $notifyLeaves++; NotifyFirst.delete(); }"
                               "new StaticShape(NotifyFirst); new StaticShape(NotifySecond);"
                               "$notifyLeaves = 0;");
        trigger->potentialEnterObject(EngineObjects::get<ShapeBase>("NotifyFirst")->handle());
        occupant = EngineObjects::get<ShapeBase>("NotifySecond");
        trigger->potentialEnterObject(occupant->handle());
        occupant->transform[3] = 100.0f;
        trigger->processTick();
        trigger->processTick();
        assert(trigger->objects.empty());
        assert(utilityScript->getGlobal("$notifyLeaves").toInt() == 2);
        assert(providerEngine.deleteScriptObject("NotifySecond"));
        assert(providerEngine.deleteScriptObject("NotifyTrigger"));
    }
    {
        // A thin slanted trigger crosses the player's world box, while its
        // centre and all sampled box corners are outside the trigger volume.
        utilityScript->execute("datablock PlayerData(SlantTriggerArmor) { maxEnergy = 60; boxSize = \"1.2 1.2 2.3\"; };"
                               "datablock TriggerData(SlantTriggerData) {};"
                               "new Player(SlantTriggerActor) { dataBlock = SlantTriggerArmor; position = \"0 1.76 0\"; };"
                               "new Trigger(SlantTrigger) { dataBlock = SlantTriggerData;"
                               " polyhedron = \"-6 -0.76 -1 8 4 0 0.08 -0.16 0 0 0 4\"; };");
        auto* actor = EngineObjects::get<ShapeBase>("SlantTriggerActor");
        auto* trigger = EngineObjects::get<TriggerObject>("SlantTrigger");
        assert(actor && trigger);
        trigger->potentialEnterObject(actor->handle());
        assert(trigger->objects.size() == 1);
        assert(providerEngine.deleteScriptObject("SlantTrigger"));
        assert(providerEngine.deleteScriptObject("SlantTriggerActor"));
    }
    int velocityId = 0;
    Point3F velocity{};
    providerEngine.setVelocityMutationProvider([&](int id, const Point3F& value) {
        velocityId = id;
        velocity = value;
        return true;
    });
    assert(providerEngine.mutateVelocity(7, {1.0f, 2.0f, 3.0f}));
    assert(velocityId == 7 && velocity.z == 3.0f);
    int operation = 0;
    std::string threadValue;
    providerEngine.setThreadMutationProvider([&](int id, int slot, int op, const std::string& value) {
        assert(id == 7 && slot == 2);
        operation = op;
        threadValue = value;
        return true;
    });
    assert(providerEngine.mutateThread(7, 2, 1, "run"));
    assert(operation == 1 && threadValue == "run");
    providerEngine.setVelocityMutationProvider(nullptr);
    providerEngine.setThreadMutationProvider(nullptr);
    assert(!providerEngine.mutateVelocity(7, {}));
    assert(!providerEngine.mutateThread(7, 0, 1, "run"));

    World objectiveWorld;
    World::WorldObject transformable;
    transformable.className = "StaticShape";
    transformable.objectName = "Transformable";
    transformable.pos = {1.25f, -2.5f, 3.75f};
    transformable.rot = {0.0f, 0.7071f, 0.0f};
    transformable.rotAngleDeg = 90.0f;
    objectiveWorld.addObject(transformable);
    std::string transform;
    assert(objectiveWorld.getMissionObjectTransform("Transformable", transform));
    assert(transform == "1.25 -2.5 3.75 0 0.7071 0 90");
    assert(objectiveWorld.setMissionObjectTransform(
        "Transformable", "4 5 6 1 0 0 45"));
    assert(!objectiveWorld.setMissionObjectTransform(
        "Transformable", "4 5 6 1 0 0 45 trailing"));
    assert(!objectiveWorld.setMissionObjectTransform(
        "Transformable", "4 5 6 1 0 0"));
    assert(objectiveWorld.getMissionObjectTransform("Transformable", transform));
    assert(transform == "4 5 6 1 0 0 45");
    Point3F position;
    assert(objectiveWorld.setMissionObjectPosition("Transformable", {7, 8, 9}));
    assert(objectiveWorld.getMissionObjectPosition("Transformable", position));
    assert(position.x == 7.0f && position.y == 8.0f && position.z == 9.0f);
    Point3F axis;
    float angle = 0.0f;
    assert(objectiveWorld.setMissionObjectRotation("Transformable", {0, 1, 0}, 135.0f));
    assert(objectiveWorld.getMissionObjectRotation("Transformable", axis, angle));
    assert(axis.y == 1.0f && angle == 135.0f);
    Point3F scale;
    assert(objectiveWorld.setMissionObjectScale("Transformable", {2, 3, 4}));
    assert(objectiveWorld.getMissionObjectScale("Transformable", scale));
    assert(scale.x == 2.0f && scale.y == 3.0f && scale.z == 4.0f);
    assert(!objectiveWorld.setMissionObjectScale("Transformable", {0, 1, 1}));

    World::WorldObject camera;
    camera.className = "Camera";
    camera.objectName = "MissionCamera";
    objectiveWorld.addObject(camera);
    providerEngine.setMissionObjects({
        ScriptMissionObject{0, "Camera", "MissionCamera", "", {}}
    });
    assert(objectiveWorld.getMissionObjectTransform("MissionCamera", transform));
    // Mission objects carry dynamic SimObject ids; a numeric handle resolves.
    const std::string cameraId = std::to_string(providerEngine.missionObjects().front().id);
    assert(providerEngine.missionObjects().front().id >= 1027);
    assert(objectiveWorld.setMissionObjectPosition(cameraId, {1, 2, 3}));
    assert(objectiveWorld.setMissionObjectPosition("MissionCamera", {1, 2, 3}));
    assert(objectiveWorld.getMissionObjectPosition("MissionCamera", position));
    assert(position.x == 1.0f && position.y == 2.0f && position.z == 3.0f);
    World::WorldObject vehicle;
    vehicle.className = "Vehicle";
    vehicle.objectName = "ImageVehicle";
    vehicle.mountedImages[2] = "RepairImage";
    objectiveWorld.addObject(vehicle);
    std::string image;
    assert(objectiveWorld.getMissionObjectImage("ImageVehicle", 2, image));
    assert(image == "RepairImage");
    assert(!objectiveWorld.getMissionObjectImage("Transformable", 2, image));

    Connection snapshotClient;
    bool targetAssigned = false;
    uint16_t assignedTarget = 0;
    snapshotClient.setTargetControlCallback([&](bool hasTarget, uint16_t targetId,
                                        bool hasPosition, const V12Vec3& position,
                                        bool assign) {
        targetAssigned = hasTarget && assign;
        assignedTarget = targetId;
        (void)hasPosition;
        (void)position;
    });
    std::vector<uint16_t> restoredTargets;
    bool ghostsRestored = false;
    snapshotClient.setGhostCallback([&](const V12::GhostUpdate&, const V12::PlayerGhostState*) {
        ghostsRestored = true;
    });
    snapshotClient.setTargetCallback([&](const V12::ServerEvent::TargetInfo* target, uint16_t id) {
        assert(ghostsRestored);
        if (target && target->hasName) restoredTargets.push_back(id);
    });
    Connection::ObserverSnapshot seeded;
    seeded.missionCrc = 0x12345678;
    seeded.hasCameraFov = true;
    seeded.cameraFov = 92;
    seeded.controlGhost = 12;
    seeded.controlAssigned = true;
    seeded.ghostClasses.emplace_back(12, 25);
    seeded.ghostClasses.emplace_back(44, 20);
    seeded.players.emplace_back(12, V12::PlayerGhostState{});
    seeded.players.back().second.hasDatablock = true;
    seeded.players.back().second.datablockId = 77;
    seeded.targets.push_back(V12::ServerEvent::TargetInfo{12, true, false, false,
        false, false, "ObserverTarget"});
    V12::DecodedDataBlock audioData;
    audioData.audioFilename = "audio/environment_loop";
    audioData.audioEnvironmentRef = 17;
    seeded.datablocks.emplace(77, audioData);
    assert(snapshotClient.seedObserverSnapshot(seeded));
    assert(targetAssigned && assignedTarget == 12);
    const auto restored = snapshotClient.observerSnapshot();
    assert(restored.missionCrc == 0x12345678 && restored.hasCameraFov && restored.cameraFov == 92);
    assert(restored.controlAssigned && restored.controlGhost == 12);
    assert(restored.ghostClasses.size() == 2 && restored.ghostClasses[1] == std::pair<uint16_t, uint16_t>(44, 20));
    assert(restored.datablocks.at(77).audioEnvironmentRef == 17);
    assert(restoredTargets == std::vector<uint16_t>{12});

    // Stock scripts must be able to distinguish live sessions from replay
    // playback; the native is backed by an injectable provider for tests.
    ScriptEngine script;
    assert(script.init());
    const auto& stringNatives = script.ts()->getNatives();
    assert(stringNatives.at("strlwr")({VMValue("MiXeD")}).toString() == "mixed");
    assert(stringNatives.at("strupr")({VMValue("MiXeD")}).toString() == "MIXED");
    assert(stringNatives.at("trim")({VMValue(" \t value\n")}).toString() == "value");
    assert(stringNatives.at("strreplace")({VMValue("a-b-b"), VMValue("b"), VMValue("x")}).toString() == "a-x-x");
    assert(stringNatives.at("getwordcount")({VMValue(" one\t two  three ")}).toInt() == 3);
    assert(stringNatives.at("getwords")({VMValue("one two three"), VMValue(1), VMValue(2)}).toString() == "two three");
    assert(stringNatives.at("getfieldcount")({VMValue("one\ttwo\t")}).toInt() == 3);
    assert(stringNatives.at("getfields")({VMValue("one\ttwo\tthree"), VMValue(1)}).toString() == "two\tthree");
    // Existing input maps can call the jet action "jet", while OptionsDlg's
    // remap table calls the same action "mouseJet". Keep remap lookup and
    // row display aliases consistent so Jump can take a Space binding.
    assert(stringNatives.at("bind")({VMValue("moveMap"), VMValue("keyboard"),
                                      VMValue("space"), VMValue("jet")}).toInt() != 0);
    assert(stringNatives.at("actionmap::getcommand")({VMValue("moveMap"),
        VMValue("keyboard"), VMValue("space")}).toString() == "mouseJet");
    assert(stringNatives.at("actionmap::getbinding")({VMValue("moveMap"),
        VMValue("mouseJet")}).toString() == "keyboard\tspace");
    assert(stringNatives.at("unbind")({VMValue("moveMap"), VMValue("keyboard"),
                                        VMValue("space")}).toInt() != 0);
    assert(stringNatives.at("format")({VMValue("%1/%2"), VMValue("base"), VMValue("file.cs")}).toString() == "base/file.cs");
    assert(stringNatives.at("filename")({VMValue("scripts/server.cs")}).toString() == "server.cs");
    assert(stringNatives.at("filepath")({VMValue("scripts/server.cs")}).toString() == "scripts/");
    assert(stringNatives.at("filebase")({VMValue("scripts/server.cs")}).toString() == "server");
    assert(stringNatives.at("fileext")({VMValue("scripts/server.cs")}).toString() == ".cs");
    assert(stringNatives.at("getsubstr")({VMValue("abcdef"), VMValue(2), VMValue(-1)}).toString() == "cdef");
    script.ts()->execute(
        "function Lifecycle::onAdd(%this) { $lifecycleAdd = $lifecycleAdd + 1; }"
        "function Lifecycle::onFieldModified(%this,%field,%old,%new) { $lifecycleField = $lifecycleField + 1; }"
         "function Lifecycle::onRemove(%this) { $lifecycleRemove = $lifecycleRemove + 1; }"
         "function Listener::onDeleteNotify(%this,%deleted) { $lifecycleNotify = $lifecycleNotify + 1; }"
         "function Lifecycle::getName(%this) { return \"class:\" @ %this; }"
        "function Lifecycle::onTimer(%this,%value) { $timerTrace = $timerTrace @ %this @ \":\" @ %value; }"
        "function globalTimer(%value) { $timerTrace = $timerTrace @ \"global:\" @ %value; }"
        "function clientCmdPing(%a,%b) { $commandTrace = %a @ \":\" @ %b; }"
        "function serverCmdPing(%value) { $serverTrace = %value; }"
        "function onMissionEnd() { $missionTrace = $missionTrace @ \"end>\"; }"
        "function onMissionStart(%mission) { $missionTrace = $missionTrace @ \"start:\" @ %mission; }");
    assert(script.ts()->dispatchClientCommand({"Ping", "left", "right"}));
    assert(script.ts()->dispatchServerCommand({"Ping", "server"}));
    assert(script.ts()->getGlobal("$commandTrace").toString() == "left:right");
    assert(script.ts()->getGlobal("$serverTrace").toString() == "server");
    assert(!script.ts()->dispatchMissionCallback("onMissionEnded", {}));
    assert(script.ts()->dispatchMissionCallback("onMissionEnd", {}));
    assert(script.ts()->dispatchMissionCallback("onMissionStart", {VMValue("missions/test.mis")}));
    assert(script.ts()->getGlobal("$missionTrace").toString() == "end>start:missions/test.mis");
    script.ts()->registerNative("clientCmdNativePing", [](const auto& args) {
        return VMValue(args.empty() ? "" : args[0].toString());
    });
    assert(script.ts()->dispatchClientCommand({"NATIVEPING", "native"}));
    assert(script.ts()->callFunction("clientCmdNativePing", {VMValue("native")}).toString() == "native");
    const VMValue echoResult = script.ts()->getNatives().at("echo")({VMValue("one"), VMValue("two")});
    const VMValue warnResult = script.ts()->getNatives().at("warn")({VMValue("warning")});
    const VMValue errorResult = script.ts()->getNatives().at("error")({VMValue("failure")});
    assert(echoResult.type == VMValue::None && warnResult.type == VMValue::None &&
           errorResult.type == VMValue::None);
    const auto& log = Console::instance().getLog();
        assert(log.size() >= 3 && log[log.size() - 3] == "[INFO] one two" &&
               log[log.size() - 2] == "[WARN] TS:<runtime>:1: warning" &&
               log.back() == "[ERROR] TS:<runtime>:1: failure");
    script.ts()->execute("new SimGroup(LifecycleGroup) { new Lifecycle(LifecycleChild); };"
                         "new Listener(LifecycleListener);");
    assert(script.ts()->getGlobal("$lifecycleAdd").toInt() == 1);
    auto* lifecycleChild = script.findObject("LifecycleChild");
    auto* lifecycleListener = script.findObject("LifecycleListener");
    assert(lifecycleChild && lifecycleListener);
    script.ts()->execute("new SimGroup(CaseObject);");
    assert(script.deleteScriptObject("caseobject"));
    assert(!script.findObject("CaseObject"));
    assert(script.ts()->execute("LifecycleChild.getName();").toString() == "class:LifecycleChild");
    assert(script.addDeleteNotify(lifecycleListener, lifecycleChild));
    assert(script.setObjectField(lifecycleChild, "state", VMValue("ready")));
    assert(script.ts()->getGlobal("$lifecycleField").toInt() == 1);
    script.ts()->execute("LifecycleChild.StAtE = 1; LifecycleChild.state++; "
                         "$SemanticValue = LifecycleChild.STATE; "
                         "$SemanticArray[0] = 7; "
                         "function SemanticReturn(%value) { return %value; }");
    assert(script.ts()->getGlobal("$semanticvalue").toInt() == 2);
    assert(script.ts()->execute("$SemanticArray[0];").toInt() == 7);
    assert(script.ts()->execute("SemanticReturn(9);").toInt() == 9);
    assert(script.ts()->execute("LifecycleChild.missingField;").toString().empty());
    assert(VMValue("FALSE").toBool() == false);
    script.ts()->execute(
        "function ArgumentSemantics(%first,%second,%third) { "
        "$argumentTrace = %first @ \":\" @ %second @ \":\" @ %third; "
        "$argumentCount = %argc; $argumentZero = %argv[0]; $argumentTwo = %argv[2]; "
        "}"
        "$Indexed[2] = 4; $indexedAlias = $indexed2; "
        "ArgumentSemantics(\"one\");");
    assert(script.ts()->getGlobal("$argumentTrace").toString() == "one::");
    assert(script.ts()->getGlobal("$argumentCount").toInt() == 1);
    assert(script.ts()->getGlobal("$argumentZero").toString() == "one");
    assert(script.ts()->getGlobal("$argumentTwo").toString().empty());
    assert(script.ts()->getGlobal("$indexedAlias").toInt() == 4);
    script.ts()->execute(
        "function CallSemantics(%first,%second) { "
        "$callTrace = %argc @ \":\" @ %argv[0] @ \":\" @ %argv[1] @ \":\" @ %second; "
        "return %argc + 0; } "
        "function NestedCall(%value) { if (%value <= 0) return %argc; "
        "return NestedCall(%value - 1) + 1; } "
        "$callResult = CallSemantics(\"x\"); $nestedResult = NestedCall(3);");
    assert(script.ts()->getGlobal("$callTrace").toString() == "1:x::");
    assert(script.ts()->getGlobal("$callResult").toInt() == 1);
    assert(script.ts()->getGlobal("$nestedResult").toInt() == 4);
    script.ts()->execute(
        "function PackageProbe() { return \"base\"; }"
        "package PatchProbe { function PackageProbe() { return Parent::PackageProbe() @ \"-patch\"; } }"
        "activatePackage(\"PatchProbe\");"
        "$packageActive = PackageProbe();");
    assert(script.ts()->getGlobal("$packageActive").toString() == "base-patch");
    assert(script.ts()->isActivePackage("PatchProbe"));
    assert(script.ts()->execute("deactivatePackage(\"PatchProbe\"); PackageProbe();").toString() == "base");
    assert(!script.ts()->isActivePackage("PatchProbe"));
    script.ts()->execute(
        "function StackProbe() { return \"base\"; }"
        "package StackLow { function StackProbe() { return Parent::StackProbe() @ \"-low\"; } }"
        "package StackHigh { function StackProbe() { return Parent::StackProbe() @ \"-high\"; } }"
        "activatePackage(\"stacklow\"); activatePackage(\"STACKHIGH\");"
        "$stackResult = StackProbe();");
    assert(script.ts()->getGlobal("$stackResult").toString() == "base-low-high");
    assert(script.ts()->execute("deactivatePackage(\"stackhigh\"); StackProbe();").toString() == "base-low");
    assert(script.ts()->execute("deactivatePackage(\"STACKLOW\"); StackProbe();").toString() == "base");
    assert(script.ts()->execute("activatePackage(\"missingPackage\");").toInt() == 0);
    script.ts()->execute(
        "function NamespaceProbe::value() { return \"base\"; }"
        "package NamespacePatch { function NamespaceProbe::value() { return \"patch\"; } }"
        "activatePackage(\"namespacepatch\"); $namespaceResult = NamespaceProbe::value();");
    assert(script.ts()->getGlobal("$namespaceResult").toString() == "patch");
    assert(script.ts()->execute("deactivatePackage(\"NamespacePatch\"); NamespaceProbe::value();").toString() == "base");
    script.ts()->execute("package StaleParent { function StaleProbe() { return Parent::Missing(); } } activatePackage(\"StaleParent\"); StaleProbe();");
    assert(script.ts()->execute("function AfterParent() { return \"normal\"; } AfterParent();").toString() == "normal");
    script.ts()->clearPackages();
    assert(!script.ts()->isActivePackage("StaleParent"));
    script.ts()->execute("$syntaxBefore = 1; function Broken( { $syntaxAfter = 1; }");
    assert(script.ts()->getGlobal("$syntaxBefore").toInt() == 1);
    assert(script.ts()->getGlobal("$syntaxAfter").toInt() == 0);
    assert(script.ts()->execute("$postSyntax = 7;").type != VMValue::None);
    assert(script.ts()->getGlobal("$postSyntax").toInt() == 7);
    script.ts()->execute(
        "$short = 0; 0 && ($short = 1); 1 || ($short = 2); "
        "$assignLeft = 10; $assignRight = 3; $assignLeft = $assignRight; "
        "$compound = 5; $compound += 3; $compound *= 2; $compound %= 5; "
        "$compound |= 8; $compound &= 11; $compound ^= 2; $compound <<= 1; $compound >>= 2; "
        "$doCount = 0; do { $doCount++; } while ($doCount < 3); "
        "$numericStringEqual = (\"02\" == 2); $stringEqual = (\"Foo\" $= \"fOO\"); "
        "switch (2) { case 1: $switchResult = 1; break; case 2: $switchResult = 2; break; default: $switchResult = 3; } "
        "function EmptyReturn() { return; } EmptyReturn();");
    assert(script.ts()->getGlobal("$short").toInt() == 0);
    assert(script.ts()->getGlobal("$assignLeft").toInt() == 3);
    assert(script.ts()->getGlobal("$compound").toInt() == 5);
    assert(script.ts()->getGlobal("$doCount").toInt() == 3);
    assert(script.ts()->getGlobal("$numericStringEqual").toInt() == 1);
    assert(script.ts()->getGlobal("$stringEqual").toInt() == 1);
    assert(script.ts()->getGlobal("$switchResult").toInt() == 2);
    assert(script.ts()->callFunction("EmptyReturn", {}).type == VMValue::None);
    script.ts()->execute(
        "$loopTrace = \"\"; $i = 0; while ($i < 1) { $i++; $loopTrace = \"body\"; break; $loopTrace = \"bad\"; } "
        "while (0) { $loopTrace = \"bad2\"; } "
        "for ($j = 0; $j < 3; $j++) { if ($j == 1) continue; $loopTrace = $loopTrace @ $j; } "
        "$conditionProbe = 0; $conditionBodies = 0; while (++$conditionProbe < 3) { $conditionBodies++; } "
        "$forProbe = 0; for ($k = 0; ++$forProbe < 3; $k++) { } "
        "function ScopeProbe(%value) { %local = %value; return %local; } "
        "function Factorial(%value) { if (%value <= 1) return 1; return %value * Factorial(%value - 1); } "
        "$scopeResult = ScopeProbe(7); $factorial = Factorial(5); $outsideLocal = %local;");
    assert(script.ts()->getGlobal("$loopTrace").toString() == "body02");
    assert(script.ts()->getGlobal("$conditionProbe").toInt() == 3);
    assert(script.ts()->getGlobal("$conditionBodies").toInt() == 2);
    assert(script.ts()->getGlobal("$forProbe").toInt() == 3);
    assert(script.ts()->getGlobal("$scopeResult").toInt() == 7);
    assert(script.ts()->getGlobal("$factorial").toInt() == 120);
    assert(script.ts()->getGlobal("$outsideLocal").toInt() == 0);
    script.ts()->registerNative("Interop::Capture", [](const auto& args) {
        return VMValue(args.size() == 2 ? args[0].toString() + "|" + args[1].toString() : "");
    });
    assert(script.ts()->execute("interop::capture(\"left\", \"right\");").toString() == "left|right");
    assert(script.ts()->execute("LifecycleChild.deleteNotify(LifecycleListener);").toInt() == 1);
    assert(script.ts()->execute("LifecycleChild.clearNotify(LifecycleListener);").toInt() == 1);
    assert(script.ts()->execute("LifecycleChild.deleteNotify(LifecycleListener);").toInt() == 1);
    script.ts()->execute("new SimGroup(NotifyTarget); new Listener(NotifyListener); "
                         "NotifyTarget.deleteNotify(NotifyListener);");
    assert(script.deleteScriptObject("NotifyListener"));
    script.ts()->execute("new Listener(NotifyListener); $lifecycleNotify = 0;");
    assert(script.deleteScriptObject("NotifyTarget"));
    assert(script.ts()->getGlobal("$lifecycleNotify").toInt() == 0);
    const int lifecycleEvent = script.ts()->scheduleEvent(0.0, 100.0, "LifecycleChild", "noop", {});
    assert(script.ts()->isEventPending(lifecycleEvent));
    assert(script.deleteScriptObject("LifecycleGroup"));
    assert(script.ts()->getGlobal("$lifecycleRemove").toInt() == 1);
    assert(script.ts()->getGlobal("$lifecycleNotify").toInt() == 1);
    assert(!script.ts()->isEventPending(lifecycleEvent));
    assert(!script.findObject("LifecycleChild") && !script.findObject("LifecycleGroup"));

    script.ts()->execute("new Lifecycle(LifecycleTimer);");
    const int methodEvent = script.ts()->scheduleEvent(10.0, 1.0, "LifecycleTimer", "onTimer", {VMValue("method")}, true);
    const int globalEvent = script.ts()->scheduleEvent(10.0, 1.0, "0", "globalTimer", {VMValue("global")});
    const int invalidEvent = script.ts()->scheduleEvent(10.0, 1.0, "MissingObject", "globalTimer", {VMValue("invalid")});
    assert(script.ts()->getNatives().count("cancelevent") == 1);
    assert(script.ts()->processScheduledEvents(10.5) == 0);
    assert(script.ts()->getNatives().at("cancelevent")({VMValue(invalidEvent)}).toInt() == 1);
    assert(script.ts()->processScheduledEvents(11.0) == 2);
    // SimConsoleEvent: %this is the object's id.
    assert(script.ts()->getGlobal("$timerTrace").toString() ==
           std::to_string(script.findObject("LifecycleTimer")->id) + ":methodglobal:global");
    assert(!script.ts()->isEventPending(methodEvent) && !script.ts()->isEventPending(globalEvent));

    script.ts()->execute("new Lifecycle(ArrayFields) { Values[0] = 4; };"
                         "ArrayFields.values[0] += 3; "
                         "ArrayFields.VALUES[1] += 2; "
                         "ArrayFields.values[0]++; "
                         "ArrayFields.values[7] += 5; "
                         "$arrayFieldRead = ArrayFields.VALUES[0]; "
                         "$arrayFieldMissing = ArrayFields.values[9]; "
                         "$arrayFieldUndefinedCompound = ArrayFields.VALUES[7];");
    auto* arrayFields = script.findObject("ArrayFields");
    assert(arrayFields);
    assert(arrayFields->fields.at("Values[0]").toInt() == 8);
    assert(arrayFields->fields.at("VALUES[1]").toInt() == 2);
    assert(script.ts()->getGlobal("$arrayFieldRead").toInt() == 8);
    assert(script.ts()->getGlobal("$arrayFieldMissing").toString().empty());
    assert(script.ts()->getGlobal("$arrayFieldUndefinedCompound").toInt() == 5);

    script.setMissionObjects({
        ScriptMissionObject{0, "MissionTimer", "MissionTimerObject", "", {}}
    });
    script.ts()->execute("function MissionTimer::onTick(%this,%value) { $missionTimer = %this @ \":\" @ %value; }");
    const std::string timerId = std::to_string(script.missionObjects().front().id);
    const int missionEvent = script.ts()->scheduleEvent(20.0, 0.0, timerId, "onTick", {VMValue("tick")}, true);
    assert(script.ts()->processScheduledEvents(20.0) == 1);
    assert(script.ts()->getGlobal("$missionTimer").toString() == timerId + ":tick");
    assert(!script.ts()->isEventPending(missionEvent));
    const int globalMissionEvent = script.ts()->scheduleEvent(
        30.0, 0.0, "0", "globalTimer", {VMValue("survives")});
    script.cancelMissionEvents();
    assert(script.ts()->isEventPending(globalMissionEvent));
    assert(script.ts()->processScheduledEvents(30.0) == 1);
    assert(script.ts()->getGlobal("$timerTrace").toString().find("global:survives") != std::string::npos);
    script.clearMissionObjects();
    script.setMissionObjects({
        ScriptMissionObject{0, "SimGroup", "CycleA", "CycleB", {}},
        ScriptMissionObject{0, "SimGroup", "CycleB", "CycleA", {}}
    });
    const auto cycleOrder = script.missionDeletionOrder("CycleA");
    assert((cycleOrder == std::vector<std::string>{"CycleB", "CycleA"}));
    script.clearMissionObjects();
    script.ts()->execute("function MissionThing::onRemove(%this) { $missionRemovalTrace = $missionRemovalTrace @ %this @ \";\"; }");
    script.setMissionObjects({
        ScriptMissionObject{0, "MissionThing", "MissionRoot", "", {}},
        ScriptMissionObject{0, "MissionThing", "MissionChild", "MissionRoot", {}}
    });
    script.dispatchMissionObjectRemovalCallbacks();
    assert(script.ts()->getGlobal("$missionRemovalTrace").toString() == "MissionChild;MissionRoot;");
    script.clearMissionObjects();

    std::vector<std::string> damageCallbacks;
    script.ts()->registerNative("Player::onDamage", [&](const auto& args) {
        damageCallbacks.push_back("damage:" + args[0].toString());
        return VMValue(1);
    });
    script.ts()->registerNative("Player::onRepair", [&](const auto& args) {
        damageCallbacks.push_back("repair:" + args[0].toString());
        return VMValue(1);
    });
    script.setDemoStateProvider([] { return false; });
    script.setDemoModeProvider([] { return false; });
    const auto& natives = script.ts()->getNatives();
    assert(natives.at("strcmp")({VMValue("a"), VMValue("z")}).toInt() == -1);
    assert(natives.at("strcmp")({VMValue("z"), VMValue("a")}).toInt() == 1);
    assert(natives.at("strcmp")({VMValue("same"), VMValue("same")}).toInt() == 0);
    assert(natives.at("isdemo")({}).toInt() == 0);
    assert(natives.at("isdemoplaying")({}).toInt() == 0);
    script.setDemoStateProvider([] { return true; });
    assert(script.isDemoPlaying());
    assert(natives.at("isdemoplaying")({}).toInt() == 1);
    assert(natives.at("isdemo")({}).toInt() == 0);
    script.setDemoModeProvider([] { return true; });
    assert(natives.at("isdemo")({}).toInt() == 1);
    script.setDemoStateProvider([] { return false; });
    assert(!script.isDemoPlaying());
    assert(natives.at("isdemoplaying")({}).toInt() == 0);
    assert(natives.at("isdemo")({}).toInt() == 1);

    script.setControlObjectProvider([] { return 17; });
    script.setCameraObjectProvider([] { return 23; });
    assert(natives.at("getcontrolobject")({}).toInt() == 17);
    assert(natives.at("getcontrolobjectid")({}).toInt() == 17);
    assert(natives.at("serverconnection::getcontrolobject")({}).toInt() == 17);
    assert(natives.at("getcameraobject")({}).toInt() == 23);
    assert(natives.at("gameconnection::getcameraobject")({}).toInt() == 23);
    script.setControlObjectProvider([] { return -1; });
    script.setCameraObjectProvider([] { return -1; });
    assert(natives.at("getcontrolobject")({}).toInt() == -1);
    assert(natives.at("getcameraobject")({}).toInt() == -1);
    script.setServerStateProvider([] { return false; });
    script.setClientStateProvider([] { return true; });
    assert(natives.at("isserver")({}).toInt() == 0);
    assert(natives.at("isclient")({}).toInt() == 1);
    script.setServerStateProvider([] { return true; });
    script.setClientStateProvider([] { return false; });
    assert(natives.at("isserver")({}).toInt() == 1);
    assert(natives.at("isclient")({}).toInt() == 0);
    script.setConnectionStateProvider([] {
        ScriptConnectionState state;
        state.serverAddress = "192.0.2.10:28000";
        state.serverPort = 28000;
        state.clientName = "LoopbackObserver";
        state.clientId = 7;
        state.missionName = "Dustbowl";
        state.missionType = "Capture the Flag";
        state.missionCrc = 0x78563412u;
        state.online = true;
        state.observer = true;
        return state;
    });
    assert(natives.at("getserveraddress")({}).toString() == "192.0.2.10:28000");
    assert(natives.at("getserverport")({}).toInt() == 28000);
    assert(natives.at("getclientname")({}).toString() == "LoopbackObserver");
    assert(natives.at("getclientid")({}).toInt() == 7);
    assert(natives.at("getmissionname")({}).toString() == "Dustbowl");
    assert(natives.at("getmissiontype")({}).toString() == "Capture the Flag");
    assert((uint32_t)natives.at("getmissioncrc")({}).toInt() == 0x78563412u);
    assert(natives.at("isonline")({}).toInt() == 1);
    assert(natives.at("isobserver")({}).toInt() == 1);

    script.setObjectStateProvider([](int id, ScriptObjectState& state) {
        if (id != 42) return false;
        state.datablockId = 77;
        state.className = "Player";
        state.shapeName = "shapes/test.dts";
        state.skinName = "blue";
        state.profileName = "TestProfile";
        state.type = 0x1234;
        state.name = "TestPlayer";
         state.position = {1.25f, 2.5f, -3.75f};
         state.rotation = {0.0f, 0.7071f, 0.0f};
         state.rotationW = 0.7071f;
         state.hasRotation = true;
         state.sensorGroup = 4;
         state.headPitch = 0.25f;
         state.headYaw = -0.5f;
         state.hasHeadAngles = true;
         state.barrelPitch = 0.75f;
         state.barrelYaw = -0.25f;
         state.hasTurretAim = true;
         state.shieldLevel = 0.6f;
         state.hasShield = true;
         state.health = 80.0f;
         state.maxHealth = 100.0f;
         state.damageState = 2;
         state.hasDamageState = true;
         state.jetting = true;
         state.frozen = false;
         state.braking = true;
         state.hasVehicleState = true;
         state.cloaked = true;
         state.hasCloak = true;
         state.hasHealth = true;
        state.hasMaxHealth = true;
        state.teamId = 2;
        state.state = 1;
        return true;
    });
    assert(natives.at("isobject")({VMValue("42")}).toInt() == 1);
    assert(natives.at("getdatablock")({VMValue(42)}).toInt() == 77);
    assert(natives.at("getclassname")({VMValue(42)}).toString() == "Player");
    assert(natives.at("getshapefile")({VMValue(42)}).toString() == "shapes/test.dts");
    assert(natives.at("getshapename")({VMValue(42)}).toString() == "shapes/test.dts");
    assert(natives.at("getskinname")({VMValue(42)}).toString() == "blue");
    assert(natives.at("getprofilename")({VMValue(42)}).toString() == "TestProfile");
    assert(natives.at("gettype")({VMValue(42)}).toInt() == 0x1234);
    assert(natives.at("getname")({VMValue(42)}).toString() == "TestPlayer");
    assert(natives.at("getposition")({VMValue(42)}).toString() == "1.25 2.5 -3.75");
    assert(natives.at("getrotation")({VMValue(42)}).toString() == "0 0.7071 0 0.7071");
    assert(natives.at("getsensorgroup")({VMValue(42)}).toInt() == 4);
    assert(natives.at("getfieldvalue")({VMValue("42"), VMValue("rotation")}).toString() == "0 0.7071 0 0.7071");
    assert(natives.at("getfieldvalue")({VMValue("42"), VMValue("headRotation")}).toString() == "0.25 -0.5");
    assert(natives.at("getfieldvalue")({VMValue("42"), VMValue("barrelRotation")}).toString() == "0.75 -0.25");
     assert(natives.at("getfieldvalue")({VMValue("42"), VMValue("shieldLevel")}).toFloat() == 0.6f);
     assert(natives.at("getfieldvalue")({VMValue("42"), VMValue("damageState")}).toInt() == 2);
     assert(natives.at("getfieldvalue")({VMValue("42"), VMValue("jetting")}).toInt() == 1);
     assert(natives.at("getfieldvalue")({VMValue("42"), VMValue("braking")}).toInt() == 1);
     assert(natives.at("getfieldvalue")({VMValue("42"), VMValue("cloaked")}).toInt() == 1);
    assert(natives.at("getteam")({VMValue(42)}).toInt() == 2);
    assert(natives.at("getstate")({VMValue(42)}).toInt() == 1);
    assert(std::abs(natives.at("getdamagelevel")({VMValue(42)}).toFloat() - 0.2f) < 0.0001f);
    assert(natives.at("getrepairrate")({VMValue(42)}).toFloat() == 0.0f);
    assert(natives.at("isobject")({VMValue("999")}).toInt() == 0);
    assert(natives.at("getclassname")({VMValue(999)}).toString().empty());
    assert(natives.at("getshapename")({VMValue(999)}).toString().empty());
    assert(natives.at("getskinname")({VMValue(999)}).toString().empty());
    assert(natives.at("getprofilename")({VMValue(999)}).toString().empty());
    assert(natives.at("ismemberofclass")({VMValue(42), VMValue("Player")}).toInt() == 1);
    assert(natives.at("ismemberofclass")({VMValue(42), VMValue("GameBase")}).toInt() == 1);
    assert(natives.at("ismemberofclass")({VMValue(999), VMValue("Player")}).toInt() == 0);
    assert(natives.at("istypeof")({VMValue(42), VMValue("Player")}).toInt() == 1);
    assert(natives.at("istypeof")({VMValue(42), VMValue(0x1234)}).toInt() == 1);
    assert(natives.at("getposition")({VMValue(999)}).toString() == "0 0 0");

    auto* testData = new ScriptObject;
    testData->className = "PlayerData";
    testData->name = "TestPlayerData";
    testData->fields["mass"] = VMValue(42.5f);
    testData->fields["shapeFile"] = VMValue("shapes/test.dts");
    script.addObject(testData);
    auto* testObject = new ScriptObject;
    testObject->className = "Player";
    testObject->name = "TestScriptObject";
    testObject->fields["datablock"] = VMValue("TestPlayerData");
    testObject->fields["dynamicValue"] = VMValue("initial");
    testObject->internals["parent"] = VMValue("MissionGroup");
    script.addObject(testObject);
    auto* missionGroup = new ScriptObject;
    missionGroup->className = "SimGroup";
    missionGroup->name = "MissionGroup";
    script.addObject(missionGroup);
    assert(natives.at("getfieldvalue")({VMValue("TestScriptObject"), VMValue("dynamicValue")}).toString() == "initial");
    assert(natives.at("getfieldvalue")({VMValue("TestScriptObject"), VMValue("DYNAMICVALUE")}).toString() == "initial");
    assert(natives.at("getdatafield")({VMValue("TestScriptObject"), VMValue("mass")}).toFloat() == 42.5f);
    assert(natives.at("setfieldvalue")({VMValue("TestScriptObject"), VMValue("dynamicValue"), VMValue("changed")}).toInt() == 1);
    assert(testObject->fields["dynamicValue"].toString() == "changed");
    assert(natives.at("getgroup")({VMValue("TestScriptObject")}).toString() == "MissionGroup");
    assert(natives.at("getcount")({VMValue("MissionGroup")}).toInt() == 1);
    assert(natives.at("getname")({VMValue("TestScriptObject")}).toString() == "TestScriptObject");
    assert(natives.at("getfield")({VMValue("a\tb"), VMValue(1)}).toString() == "b");
    assert(natives.at("setfield")({VMValue("a\tb"), VMValue(0), VMValue("x")}).toString() == "x\tb");
    assert(natives.at("getfield")({VMValue("999"), VMValue("field")}).toString() == "999");
    // getField is a string function even when the text is an object's id
    // (inventoryHud.cs: getField(%client.grenadeIndex, %x) with index "5").
    assert(natives.at("getfield")({VMValue(std::to_string(testObject->id)), VMValue(0)}).toString() ==
           std::to_string(testObject->id));
    assert(natives.at("getdatafield")({VMValue("42"), VMValue("mass")}).toString().empty());

    script.setMissionObjects({
        ScriptMissionObject{0, "SimGroup", "MissionGroup", "", {}},
        ScriptMissionObject{0, "SimGroup", "TeamGroup", "MissionGroup", {}},
        ScriptMissionObject{0, "StaticShape", "FirstShape", "TeamGroup", {{"shapeFile", VMValue("first.dts")}}},
        ScriptMissionObject{0, "StaticShape", "SecondShape", "TeamGroup", {}}
    });
    // Mission objects take consecutive dynamic SimObject ids.
    const int missionGroupId = script.missionObjects()[0].id;
    const int teamGroupId = script.missionObjects()[1].id;
    const int firstShapeId = script.missionObjects()[2].id;
    const int secondShapeId = script.missionObjects()[3].id;
    assert(missionGroupId >= 1027 && teamGroupId == missionGroupId + 1);
    assert(natives.at("isobject")({VMValue(missionGroupId)}).toInt() == 1);
    assert(natives.at("getname")({VMValue(firstShapeId)}).toString() == "FirstShape");
    assert(natives.at("getid")({VMValue("TeamGroup")}).toInt() == teamGroupId);
    assert(natives.at("getgroup")({VMValue(firstShapeId)}).toInt() == teamGroupId);
    assert(natives.at("getcount")({VMValue(teamGroupId)}).toInt() == 2);
    assert(natives.at("getobject")({VMValue(teamGroupId), VMValue(0)}).toInt() == firstShapeId);
    assert(natives.at("nextobject")({VMValue(firstShapeId)}).toInt() == secondShapeId);
    assert(natives.at("prevobject")({VMValue(secondShapeId)}).toInt() == firstShapeId);
    assert(natives.at("getfieldvalue")({VMValue(firstShapeId), VMValue("SHAPEFILE")}).toString() == "first.dts");
    assert(natives.at("delete")({VMValue(teamGroupId)}).toInt() == 1);
    assert(!natives.at("isobject")({VMValue(teamGroupId)}).toInt());
    assert(!natives.at("isobject")({VMValue(firstShapeId)}).toInt());
    assert(natives.at("isobject")({VMValue(missionGroupId)}).toInt() == 1);
    script.clearMissionObjects();

    int changedTeam = -1;
    script.setTeamMutationProvider([&](int objectId, int team) {
        changedTeam = objectId == 42 ? team : -1;
        return objectId == 42 && team >= 0;
    });
    assert(natives.at("setteam")({VMValue(42), VMValue(1)}).toInt() == 1);
    assert(changedTeam == 1);
    assert(natives.at("setteam")({VMValue(99), VMValue(1)}).toInt() == 0);
    assert(natives.at("setmountedimage")({VMValue(42), VMValue(0), VMValue(7)}).toInt() == 0);

    ScriptLoadoutState loadout;
    loadout.hasInventory = true;
    loadout.inventory["DiscPack"] = 3;
    loadout.maxInventory["DiscPack"] = 5;
    loadout.hasWeapons = true;
    loadout.weaponCount = 4;
    loadout.currentWeapon = 2;
    loadout.weaponAmmo[2] = 17;
    loadout.ammo = 17;
    loadout.hasBackpack = true;
    loadout.backpackIndex = 6;
    loadout.backpackActive = true;
    script.setLoadoutStateProvider([loadout] { return loadout; });
    assert(natives.at("getinventory")({VMValue("Player"), VMValue("DiscPack")}).toInt() == 3);
    assert(natives.at("maxinventory")({VMValue("Player"), VMValue("DiscPack")}).toInt() == 5);
    assert(natives.at("getweaponammo")({VMValue(2)}).toInt() == 17);
    assert(natives.at("getweaponammo")({VMValue(1)}).toInt() == -1);
    assert(natives.at("getammo")({}).toInt() == 17);
    assert(natives.at("getcurrentweapon")({}).toInt() == 2);
    assert(natives.at("getweaponcount")({}).toInt() == 4);
    assert(natives.at("getbackpack")({}).toInt() == 6);
    script.setLoadoutStateProvider([] { return ScriptLoadoutState{}; });
    assert(natives.at("getammo")({}).toInt() == -1);
    assert(natives.at("getcurrentweapon")({}).toInt() == -1);
    assert(natives.at("getweaponcount")({}).toInt() == 0);
    assert(natives.at("getbackpack")({}).toInt() == -1);

    int changedObject = -1;
    float changedHealth = -1.0f;
    float changedEnergy = -1.0f;
    float changedRepairRate = -1.0f;
    int changedSlot = -1;
    int changedAmmo = -1;
    script.setHealthMutationProvider([&](int objectId, float value) {
        changedObject = objectId; changedHealth = value; return objectId == 42;
    });
    script.setEnergyMutationProvider([&](int objectId, float value) {
        changedObject = objectId; changedEnergy = value; return objectId == 42;
    });
    script.setRepairRateMutationProvider([&](int objectId, float value) {
        changedObject = objectId; changedRepairRate = value; return objectId == 42;
    });
    script.setWeaponAmmoMutationProvider([&](int objectId, int slot, int ammo) {
        changedObject = objectId; changedSlot = slot; changedAmmo = ammo; return objectId == 42;
    });
    script.setCurrentWeaponMutationProvider([&](int objectId, int slot) {
        changedObject = objectId; changedSlot = slot; return objectId == 42;
    });
    assert(natives.at("sethealth")({VMValue(42), VMValue(125.0f)}).toInt() == 1);
    assert(changedObject == 42 && changedHealth == 100.0f);
    assert(natives.at("setenergylevel")({VMValue(42), VMValue(-5.0f)}).toInt() == 1);
    assert(changedEnergy == 0.0f);
    assert(natives.at("setrepairrate")({VMValue(42), VMValue(5.0f)}).toInt() == 1);
    assert(changedRepairRate == 5.0f);
    assert(natives.at("setweaponammo")({VMValue(42), VMValue(2), VMValue(19)}).toInt() == 1);
    assert(changedSlot == 2 && changedAmmo == 19);
    assert(natives.at("setcurrentweapon")({VMValue(42), VMValue(2)}).toInt() == 1);
    assert(natives.at("sethealth")({VMValue(99), VMValue(50.0f)}).toInt() == 0);
    script.setVelocityMutationProvider([&](int id, const Point3F& value) {
        velocityId = id;
        velocity = value;
        return id == 42;
    });
    assert(natives.at("setfieldvalue")({VMValue("42"), VMValue("velocity"), VMValue("3 4 5")}).toInt() == 1);
    assert(velocityId == 42 && velocity.x == 3.0f && velocity.y == 4.0f && velocity.z == 5.0f);
    assert(natives.at("damage")({VMValue(42), VMValue(20.0f)}).toInt() == 1);
    assert(changedHealth == 60.0f);
    assert(natives.at("repair")({VMValue(42), VMValue(10.0f)}).toInt() == 1);
    assert(changedHealth == 90.0f);
    assert((damageCallbacks == std::vector<std::string>{"damage:42", "repair:42"}));
    assert(natives.at("setrepairrate")({VMValue("42"), VMValue(-1.0f)}).toInt() == 0);
    assert(natives.at("sethealth")({VMValue(42), VMValue("nan")}).toInt() == 0);
    assert(natives.at("setinventory")({VMValue("42"), VMValue("DiscPack"), VMValue(3)}).toInt() == 0);
    assert(natives.at("setweaponammo")({VMValue(42), VMValue(2), VMValue(-2)}).toInt() == 0);

    int inventoryObject = -1;
    std::string inventoryItem;
    int inventoryDelta = 0;
    script.setInventoryMutationProvider([&](int objectId, const std::string& item, int delta) {
        inventoryObject = objectId;
        inventoryItem = item;
        inventoryDelta = delta;
        return objectId == 42 && item == "DiscPack";
    });
    assert(natives.at("setinventory")({VMValue(42), VMValue("DiscPack"), VMValue(3)}).toInt() == 1);
    assert(inventoryObject == 42 && inventoryItem == "DiscPack" && inventoryDelta == 3);
    assert(natives.at("incinventory")({VMValue(42), VMValue("DiscPack"), VMValue(2)}).toInt() == 1);
    assert(inventoryDelta == 2);
    assert(natives.at("decinventory")({VMValue(42), VMValue("DiscPack"), VMValue(1)}).toInt() == 1);
    assert(inventoryDelta == -1);
    script.setInventoryMutationProvider({});
    assert(natives.at("setinventory")({VMValue(42), VMValue("DiscPack"), VMValue(3)}).toInt() == 0);

    Engine::instance().scr = nullptr;
    Engine::instance().filesys = nullptr;
    delete testFileSystem;
    {
        // Server GameConnection packets decode with the demo reader: the
        // remote command's tags arrive with their NetStringEvents first and
        // expand like RemoteCommandEvent::process.
        GameConnection connection;
        std::vector<std::vector<uint8_t>> packets;
        connection.deliver = [&](const std::vector<uint8_t>& packet) { packets.push_back(packet); };
        const std::string command = NetStrings::literal("ServerMessage");
        const std::string type = NetStrings::literal("MsgProbe");
        const std::string format = NetStrings::literal("%1 joined the %2.");
        connection.sendRemoteCommand({command, type, format, "Bob", "game", "12", "-40000"});
        connection.setMissionCRC(0x1234abcd);
        connection.checkPacketSend(1.0);
        assert(packets.size() == 1);
        DemoParser parser;
        PacketData pd = parser.parsePacket(packets[0].data(), packets[0].size(), -1);
        const NetEventInfo* remote = nullptr;
        bool crc = false;
        int strings = 0;
        for (const auto& event : pd.events) {
            if (event.classId == T2Demo::NetEventClassFirst + 9) remote = &event;
            if (event.classId == T2Demo::NetEventClassFirst + 13) crc = true;
            if (event.classId == T2Demo::NetEventClassFirst + 7) ++strings;
        }
        assert(strings == 3 && crc && remote);
        assert(remote->arguments.size() == 7);
        assert(remote->arguments[0] == "ServerMessage" && remote->arguments[1] == "MsgProbe");
        assert(remote->arguments[2] == "Bob joined the game.");
        assert(remote->arguments[5] == "12" && remote->arguments[6] == "-40000");
        // Nothing new to send: the next packet carries no events again.
        connection.checkPacketSend(2.0);
        assert(packets.size() == 2);
        PacketData again = parser.parsePacket(packets[1].data(), packets[1].size(), -1);
        assert(again.events.empty());
    }
    {
        // V12 ShapeBase::onCameraScopeQuery falls back to 1000m visible
        // distance when a mission has no Sky object.
        script.ts()->execute("new GameConnection(NoSkyScopeConnection);"
                             "new Camera(NoSkyScopeCamera);"
                             "new Camera(NoSkyScopeTarget) { position = \"0 500 0\"; };");
        auto* server = EngineObjects::get<GameConnection>("NoSkyScopeConnection");
        assert(server);
        GameConnection client;
        client.isServer = false;
        DemoParser parser;
        int packetIndex = 0;
        server->deliver = [&](const std::vector<uint8_t>& packet) { client.receivePacket(packet.data(), packet.size()); };
        client.onServerPacket = [&](const std::vector<uint8_t>& packet) {
            PacketData data = parser.parsePacket(packet.data(), packet.size(), packetIndex++);
            for (const auto& event : data.events)
                if (event.ghostMessage >= 0)
                    client.clientGhostMessage(event.ghostMessage, event.ghostSequence,
                                              (uint32_t)event.ghostCount);
        };
        client.deliver = [&](const std::vector<uint8_t>& packet) {
            parser.onSendPacketTrigger();
            server->receivePacket(packet.data(), packet.size());
        };
        server->activateGhosting();
        double now = 50.0;
        for (int i = 0; i < 20 && !server->isGhosting(); ++i, now += 1.0) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.5);
        }
        assert(server->isGhosting());
        server->setControlObject("NoSkyScopeCamera");
        for (int i = 0; i < 8; ++i, now += 0.2) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.1);
        }
        const std::string farTarget = ScriptEngine::instance().objectKey(
            ScriptEngine::instance().findObject("NoSkyScopeTarget"));
        assert(server->ghostIndex(farTarget) >= 0);
    }
    {
        // activateGhosting sends the ScopeAlways scene as GhostAlwaysObject
        // events the demo reader turns into ghosts with their scene fields.
        script.ts()->execute(
            "new TerrainBlock(GhostTerrain) { terrainFile = \"Minotaur.ter\"; detailTexture = \"details/baddet1\"; "
            "  squareSize = \"8\"; emptySquares = \"150887 151143\"; position = \"-1024 -1024 0\"; };"
            "new Sky(GhostSky) { materialList = \"sky_badlands_cloudy.dml\"; fogColor = \"0.5 0.4 0.3 1\"; "
            "  visibleDistance = \"1200\"; fogDistance = \"600\"; fogVolume1 = \"300 0 200\"; "
            "  fogVolumeColor1 = \"0.1 0.2 0.3 1\"; cloudText1 = \"skies/cloud1\"; windVelocity = \"1 2 0\"; };"
            "new Sun(GhostSun) { direction = \"0.57735 0.57735 -0.57735\"; color = \"0.6 0.6 0.6 1\"; ambient = \"0.2 0.2 0.2 1\"; };"
            "new InteriorInstance(GhostInterior) { interiorFile = \"xbunk1.dif\"; position = \"10 20 30\"; "
            "  rotation = \"0 0 1 90\"; scale = \"1 1 1\"; showTerrainInside = \"0\"; };"
            "new TSStatic(GhostStatic) { shapeName = \"xorg20.dts\"; position = \"1 2 3\"; };"
            "new MissionArea(GhostArea) { area = \"-536 -648 880 592\"; flightCeiling = \"300\"; flightCeilingRange = \"20\"; };"
            "new WaterBlock(GhostWater) { position = \"0 0 50\"; scale = \"128 128 20\"; liquidType = \"Lava\"; "
            "  surfaceTexture = \"liquidTiles/lava\"; density = \"2\"; };");
        GameConnection connection;
        std::vector<std::vector<uint8_t>> packets;
        connection.deliver = [&](const std::vector<uint8_t>& packet) { packets.push_back(packet); };
        connection.activateGhosting();
        // The events fill packets to the connection's packetSize (200
        // bytes by default), so the scene spans several packets.
        for (int i = 0; i < 12; ++i) connection.checkPacketSend(10.0 + i);
        assert(packets.size() == 12);
        DemoParser parser;
        for (const auto& packet : packets) parser.parsePacket(packet.data(), packet.size(), -1);
        for (const auto& packet : packets) assert(packet.size() <= V12::MaxPacketDataSize);
        assert(parser.getParseFault().empty());
        const GhostTracker& tracker = parser.getGhostTracker();
        std::map<std::string, const GhostEntry*> byClass;
        for (int index = 1024 - 7; index < 1024; ++index) {
            const GhostEntry* ghost = tracker.getGhost(index);
            assert(ghost);
            byClass[ghost->className] = ghost;
        }
        assert(byClass.size() == 7);
        auto prop = [&](const char* cls, const char* name) {
            const auto* ghost = byClass.at(cls);
            for (const auto& [key, value] : ghost->sceneProps) if (key == name) return value;
            return std::string();
        };
        assert(prop("TerrainBlock", "terrainFile") == "Minotaur.ter");
        assert(prop("TerrainBlock", "emptySquares") == "150887 151143");
        assert(prop("Sky", "materialList") == "sky_badlands_cloudy.dml");
        assert(prop("Sky", "cloudText1") == "skies/cloud1");
        assert(prop("InteriorInstance", "interiorFile") == "xbunk1.dif");
        assert(prop("TSStatic", "shapeName") == "xorg20.dts");
        assert(prop("MissionArea", "area") == "-536 -648 880 592");
        assert(prop("WaterBlock", "liquidType") == "4");
        assert(std::abs(byClass.at("InteriorInstance")->position.x - 10.0f) < 1e-4f);
        // The client answers GhostAlwaysDone with ReadyForNormalGhosts; the
        // ghost section then opens (empty: every object went as an event).
        V12::ProtocolState client;
        V12::DnetHeader header;
        for (const auto& packet : packets) {
            V12BitStream stream(packet.data(), packet.size());
            assert(V12::readDnetHeader(stream, header));
            client.processReceived(header);
        }
        V12::ClientPacketOptions reply;
        reply.events.push_back(V12::makeGhostingMessageEvent(1, GameConnection::ReadyForNormalGhosts, 0));
        const auto replyPacket = client.buildClientPacket(reply);
        connection.receivePacket(replyPacket.data(), replyPacket.size());
        assert(connection.isGhosting());
    }
    {
        // transmitDataBlocks over a local link: more datablocks than the
        // DataBlockQueueCount window; each SimDataBlockEvent decodes in the
        // demo reader, and the client role's acks bring dataBlocksDone.
        std::string source =
            "datablock AudioDescription(LinkDescription) { volume = 1.0; is3D = true; };"
            "datablock AudioProfile(LinkSound) { filename = \"fx/misc/thunder.wav\"; description = LinkDescription; };"
            "function GameConnection::dataBlocksDone(%this, %sequence) { $LinkDone = %sequence; }"
            "new GameConnection(LinkClient);";
        for (int i = 0; i < 20; ++i)
            source += "datablock DebrisData(LinkDebris" + std::to_string(i) + ") { numBounces = " +
                      std::to_string(i) + "; shapeName = \"debris_generic.dts\"; };";
        script.ts()->execute(source);
        auto* server = EngineObjects::get<GameConnection>("LinkClient");
        assert(server);
        GameConnection client;
        client.isServer = false;
        DemoParser parser;
        int packets = 0;
        server->deliver = [&](const std::vector<uint8_t>& p) { client.receivePacket(p.data(), p.size()); };
        client.onServerPacket = [&](const std::vector<uint8_t>& p) {
            parser.parsePacket(p.data(), p.size(), packets++);
        };
        // The recording's SendPacket block: the reader follows the client's
        // own packet sequence.
        client.deliver = [&](const std::vector<uint8_t>& p) {
            parser.onSendPacketTrigger();
            server->receivePacket(p.data(), p.size());
        };
        server->transmitDataBlocks(7);
        for (int tick = 0; tick < 200 && script.ts()->getGlobal("$LinkDone").toString().empty(); ++tick) {
            server->checkPacketSend(100.0 + tick);
            client.checkPacketSend(100.0 + tick + 0.5);
        }
        assert(parser.getParseFault().empty());
        assert(script.ts()->getGlobal("$LinkDone").toString() == "7");
        ScriptObject* group = ScriptEngine::instance().findObject("DataBlockGroup");
        assert(group);
        const size_t total = (size_t)group->internals["__childCount"].toInt();
        const auto& blocks = parser.getInitialBlock().dataBlocks;
        assert(total >= 22 && blocks.size() == total);
        // Ids go out as id - DataBlockObjectIdFirst.
        ScriptObject* debris = ScriptEngine::instance().findObject("LinkDebris19");
        auto decoded = blocks.find((uint32_t)ScriptEngine::instance().objectId(debris) - 3);
        assert(decoded != blocks.end() && decoded->second.className == "DebrisData");
        assert(decoded->second.decoded.debris.numBounces == 19);
        assert(decoded->second.decoded.debris.shape == "debris_generic.dts");
        ScriptObject* sound = ScriptEngine::instance().findObject("LinkSound");
        auto profile = blocks.find((uint32_t)ScriptEngine::instance().objectId(sound) - 3);
        assert(profile != blocks.end() && profile->second.decoded.audioFilename == "fx/misc/thunder.wav");
        // The client's modified key is current: nothing more to send.
        script.ts()->execute("$LinkDone = \"\";");
        server->transmitDataBlocks(8);
        assert(script.ts()->getGlobal("$LinkDone").toString() == "8");
    }
    {
        // scan.l FLOAT is {INTEGER}.{INTEGER}: "<id>.field" is an object id
        // and a field access.
        script.ts()->execute("new ScriptObject(IdFieldProbe) { text = \"LOBBY\"; };");
        const int id = ScriptEngine::instance().objectId(ScriptEngine::instance().findObject("IdFieldProbe"));
        script.ts()->execute("$idFieldTest = (" + std::to_string(id) + ".text $= \"LOBBY\"); $floatTest = 3.25 + 1.5e1;");
        assert(script.ts()->getGlobal("$idFieldTest").toInt() == 1);
        assert(std::abs(script.ts()->getGlobal("$floatTest").toFloat() - 18.25f) < 1e-4f);
    }
    {
        // An exec'd file's top-level locals live in its own frame; eval runs
        // in the caller's frame.
        script.ts()->execute("for (%i = 0; %i < 3; %i++) eval(\"$frameProbe\" @ %i @ \" = %i + 10;\");", "frame_probe.cs");
        assert(script.ts()->getGlobal("$frameProbe2").toInt() == 12);
    }
    {
        // A client's Camera: scoped to it and made its control object, it is
        // ghosted, its packet data carries position and mode, and the
        // client's moves fly it (ProcessList: one tick per move).
        script.ts()->execute("new GameConnection(CamLinkClient);"
                             "new Camera(CamLinkCamera) { position = \"10 20 30\"; };");
        auto* server = EngineObjects::get<GameConnection>("CamLinkClient");
        assert(server);
        GameConnection client;
        client.isServer = false;
        DemoParser parser;
        int packets = 0;
        GameState lastCamera{};
        bool sawCamera = false;
        server->deliver = [&](const std::vector<uint8_t>& p) { client.receivePacket(p.data(), p.size()); };
        client.onServerPacket = [&](const std::vector<uint8_t>& p) {
            PacketData pd = parser.parsePacket(p.data(), p.size(), packets++);
            for (const auto& ev : pd.events)
                if (ev.ghostMessage >= 0) client.clientGhostMessage(ev.ghostMessage, ev.ghostSequence, (uint32_t)ev.ghostCount);
            if (pd.gameState.hasCameraTransform) { lastCamera = pd.gameState; sawCamera = true; }
        };
        client.deliver = [&](const std::vector<uint8_t>& p) {
            parser.onSendPacketTrigger();
            server->receivePacket(p.data(), p.size());
        };
        server->activateGhosting();
        double now = 300.0;
        for (int i = 0; i < 20 && !server->isGhosting(); ++i, now += 1.0) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.5);
        }
        assert(server->isGhosting());
        script.ts()->execute("CamLinkCamera.scopeToClient(CamLinkClient); CamLinkClient.setControlObject(CamLinkCamera);");
        assert(script.ts()->getGlobal("$dummy").toString().empty());
        ClientMoveIn forward;
        forward.y = 32; // full forward
        for (int tick = 0; tick < 10; ++tick) {
            client.pushMove(forward);
            client.checkPacketSend(now);
            SimState::advanceServer(now);
            server->checkPacketSend(now + 0.01);
            now += 0.032;
        }
        // The unchanged control state goes whole again after
        // ControlStateSkipAmount packets of position only.
        for (int i = 0; i < GameConnection::ControlStateSkipAmount + 4; ++i, now += 0.2) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.1);
        }
        assert(parser.getParseFault().empty());
        const int ghostIndex = server->ghostIndex(ScriptEngine::instance().objectKey(
            ScriptEngine::instance().findObject("CamLinkCamera")));
        assert(ghostIndex >= 0);
        const GhostEntry* ghost = parser.getGhostTracker().getGhost(ghostIndex);
        assert(ghost && ghost->className == "Camera");
        assert(sawCamera && lastCamera.cameraMode == Camera::FlyMode);
        // Ten forward moves at 40 m/s, 32 ms each, from y = 20.
        auto* camera = EngineObjects::get<Camera>("CamLinkCamera");
        assert(std::abs(camera->transform[7] - (20.0f + 10 * 40.0f * 0.032f)) < 1e-3f);
        assert(std::abs(lastCamera.cameraPosition.x - 10.0f) < 1e-3f);
        assert(std::abs(lastCamera.cameraPosition.y - camera->transform[7]) < 1e-3f);
        assert(std::abs(lastCamera.cameraPosition.z - 30.0f) < 1e-3f);
        // GameConnection::setControlCameraFov: the control object takes the
        // fov (in its datablock's range) and the server forces it on the
        // client once, in whole degrees.
        float forcedFov = -1.0f;
        int forcedCount = 0;
        client.onServerPacket = [&](const std::vector<uint8_t>& p) {
            PacketData pd = parser.parsePacket(p.data(), p.size(), packets++);
            if (pd.gameState.cameraFov >= 0.0f) { forcedFov = pd.gameState.cameraFov; ++forcedCount; }
        };
        script.ts()->execute("CamLinkClient.setControlCameraFov(60);");
        assert(std::abs(camera->cameraFov - 60.0f) < 1e-3f);
        for (int i = 0; i < 4; ++i, now += 0.2) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.1);
        }
        assert(parser.getParseFault().empty());
        assert(forcedCount == 1 && forcedFov == 60.0f);
    }
    {
        // A StaticShape running a script thread ghosts in the shipped layout
        // (sounds, then threads as sequence, state, direction, end): the
        // ghost after it in the same packet still reads.
        script.ts()->execute("datablock StaticShapeData(ThreadStation) { maxDamage = 1.0; };"
                             "new GameConnection(ThreadLinkClient);"
                             "new StaticShape(ThreadLinkShape) { dataBlock = ThreadStation; position = \"1 2 3\"; };"
                             "new Camera(ThreadLinkCamera) { position = \"4 5 6\"; };"
                             "new BeaconObject(ThreadLinkBeacon) { dataBlock = ThreadStation; position = \"7 8 9\"; };"
                             "ThreadLinkBeacon.setBeaconType(friend); $beaconType = ThreadLinkBeacon.getBeaconType();");
        assert(script.ts()->getGlobal("$beaconType").toString() == "friend");
        auto* server = EngineObjects::get<GameConnection>("ThreadLinkClient");
        auto* shape = EngineObjects::get<ShapeBase>("ThreadLinkShape");
        assert(server && shape);
        shape->threads[0].sequence = 3;
        shape->threads[0].state = ShapeBase::ScriptThread::Play;
        shape->threads[0].forward = false;
        GameConnection client;
        client.isServer = false;
        DemoParser parser;
        int packets = 0;
        server->deliver = [&](const std::vector<uint8_t>& p) { client.receivePacket(p.data(), p.size()); };
        client.onServerPacket = [&](const std::vector<uint8_t>& p) {
            PacketData pd = parser.parsePacket(p.data(), p.size(), packets++);
            for (const auto& ev : pd.events)
                if (ev.ghostMessage >= 0) client.clientGhostMessage(ev.ghostMessage, ev.ghostSequence, (uint32_t)ev.ghostCount);
        };
        client.deliver = [&](const std::vector<uint8_t>& p) {
            parser.onSendPacketTrigger();
            server->receivePacket(p.data(), p.size());
        };
        server->activateGhosting();
        double now = 500.0;
        for (int i = 0; i < 20 && !server->isGhosting(); ++i, now += 1.0) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.5);
        }
        assert(server->isGhosting());
        script.ts()->execute("ThreadLinkShape.scopeToClient(ThreadLinkClient); ThreadLinkBeacon.scopeToClient(ThreadLinkClient);"
                             "ThreadLinkCamera.scopeToClient(ThreadLinkClient);");
        for (int i = 0; i < 6; ++i, now += 0.2) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.1);
        }
        assert(parser.getParseFault().empty());
        auto& engine = ScriptEngine::instance();
        const int shapeGhost = server->ghostIndex(engine.objectKey(engine.findObject("ThreadLinkShape")));
        const int cameraGhost = server->ghostIndex(engine.objectKey(engine.findObject("ThreadLinkCamera")));
        assert(shapeGhost >= 0 && cameraGhost >= 0);
        const GhostEntry* shapeEntry = parser.getGhostTracker().getGhost(shapeGhost);
        const GhostEntry* cameraEntry = parser.getGhostTracker().getGhost(cameraGhost);
        assert(shapeEntry && shapeEntry->className == "StaticShape");
        assert(cameraEntry && cameraEntry->className == "Camera");
        const int beaconGhost = server->ghostIndex(engine.objectKey(engine.findObject("ThreadLinkBeacon")));
        assert(beaconGhost >= 0 && parser.getGhostTracker().getGhost(beaconGhost)->className == "BeaconObject");
        assert(shapeEntry->threads[0].valid && shapeEntry->threads[0].sequence == 3 &&
               shapeEntry->threads[0].state == ShapeBase::ScriptThread::Play && !shapeEntry->threads[0].forward);
        {
            // Turret: the script's selectTarget hands it a target; the barrel
            // activates over activationMS, turns onto the target at
            // degPerSecPhi and fires once within the fire tolerances. The
            // ghost carries phi / 360 and the activation; the retail
            // capacitor recharges per tick up to maxCapacitorEnergy. The
            // stock shapes give the activate/elevate/turn sequences.
            FileSystem shapesFs;
            assert(shapesFs.init({"/home/methodown/t2-linux/base"}));
            auto* shapes = new Vl2Archive;
            assert(shapes->open("/home/methodown/t2-linux/base/shapes.vl2"));
            shapesFs.addArchive(shapes);
            Engine::instance().filesys = &shapesFs;
            script.ts()->execute(
                "datablock LinearProjectileData(TurretTestBolt) { dryVelocity = 200; lifetimeMS = 3000; };"
                "datablock TurretData(TestTurretBase) { shapeFile = \"turret_base_large.dts\"; maxCapacitorEnergy = 50; };"
                "datablock TurretImageData(TestTurretBarrel) { shapeFile = \"turret_mortar_large.dts\"; "
                "  projectile = TurretTestBolt; activationMS = 320; attackRadius = 200; "
                "  stateName[0] = \"Ready\"; stateTransitionOnTriggerDown[0] = \"Fire\"; "
                "  stateName[1] = \"Fire\"; stateFire[1] = true; stateTransitionOnTriggerUp[1] = \"Ready\"; };"
                "datablock PlayerData(TurretVictimArmor) { mass = 90; boxSize = \"1.2 1.2 2.3\"; };"
                "function TestTurretBase::selectTarget(%this, %turret) { $turretSelects++; %turret.setTargetObject(TurretVictim.getId()); }"
                "new Player(TurretVictim) { dataBlock = TurretVictimArmor; };"
                "TurretVictim.setTransform(\"50 0 400 0 0 1 0\");"
                "new Turret(TestTurret) { dataBlock = TestTurretBase; initialBarrel = TestTurretBarrel; position = \"0 0 399\"; };"
                "TestTurret.setCapacitorRechargeRate(0.5);"
                "TestTurret.scopeToClient(ThreadLinkClient);"
                "$turretBarrel = TestTurret.getMountedImage(0).getName();");
            assert(script.ts()->getGlobal("$turretBarrel").toString() == "TestTurretBarrel");
            auto* turret = EngineObjects::get<TurretObject>("TestTurret");
            assert(turret && turret->state == TurretObject::Dormant);
            bool fired = false;
            for (int i = 0; i < 60; ++i) {
                turret->processMove(nullptr);
                fired = fired || turret->getImageTriggerState(0);
            }
            assert(script.ts()->getGlobal("$turretSelects").toInt() > 0);
            assert(turret->state == TurretObject::Active && turret->activationLevel == 1.0f);
            assert(std::abs(turret->currPhi - 90.0f) < 1.0f);
            assert(fired && turret->getImageTriggerState(0));
            // The mount node follows the turn thread: the barrel faces +x.
            const auto mount = turret->getMountTransform(0);
            assert(mount[11] > 399.0f && mount[1] > 0.9f);
            {
                // TSShape::bounds in shape space (z up): the floor turret
                // stands on its origin.
                float lo[3], hi[3];
                assert(shapeFileBounds("turret_indoor_deployf.dts", lo, hi));
                assert(lo[2] > -0.05f && hi[2] > 0.8f && lo[1] < -0.4f);
            }
            script.ts()->execute("$turretTarget = TestTurret.getTargetObject(); $victimId = TurretVictim.getId();"
                                 "$capacitor = TestTurret.getCapacitorLevel();");
            assert(script.ts()->getGlobal("$turretTarget").toInt() == script.ts()->getGlobal("$victimId").toInt());
            assert(script.ts()->getGlobal("$capacitor").toInt() == 30);
            script.ts()->execute("TestTurret.setCapacitorLevel(7.9); $capacitor = TestTurret.getCapacitorLevel();");
            assert(script.ts()->getGlobal("$capacitor").toInt() == 7);
            for (int i = 0; i < 6; ++i, now += 0.2) {
                server->checkPacketSend(now);
                client.checkPacketSend(now + 0.1);
            }
            assert(parser.getParseFault().empty());
            const int turretGhost = server->ghostIndex(ScriptEngine::instance().objectKey(turret->script));
            assert(turretGhost >= 0);
            const GhostEntry* turretEntry = parser.getGhostTracker().getGhost(turretGhost);
            assert(turretEntry && turretEntry->className == "Turret" && turretEntry->hasTurretAim);
            assert(turretEntry->turretActivation == 1.0f && std::abs(turretEntry->turretPhi - 0.25f) < 0.005f);
            script.ts()->execute("TestTurret.setAutoFire(false); $turretTarget = TestTurret.getTargetObject();");
            assert(script.ts()->getGlobal("$turretTarget").toInt() == 0);
            for (const char* name : {"TestTurret", "TurretVictim"}) ScriptEngine::instance().deleteScriptObject(name);
            Engine::instance().filesys = nullptr;
        }
    }
    {
        // ShapeBase::thinkAboutLocking: a seeker image locks onto a hot target
        // in its cone after seekTime * (2 - heat), not onto a cold one.
        script.ts()->execute("datablock PlayerData(LockArmor) { mass = 90; maxEnergy = 60; boxSize = \"1.2 1.2 2.3\"; };"
                             "datablock ShapeBaseImageData(LockSeekImage) { isSeeker = true; seekRadius = 400; "
                             "  maxSeekAngle = 8; seekTime = 0.5; };"
                             "new Player(LockShooter) { dataBlock = LockArmor; };"
                             "new Player(LockHot) { dataBlock = LockArmor; };"
                             "LockShooter.setTransform(\"0 0 500 0 0 1 0\"); LockHot.setTransform(\"0 60 500 0 0 1 0\");"
                             "LockShooter.mountImage(LockSeekImage, 0); LockHot.setHeat(1);");
        auto* shooter = EngineObjects::get<PlayerObject>("LockShooter");
        assert(shooter);
        ClientMoveIn still;
        still.exact = true;
        auto* hot = EngineObjects::get<PlayerObject>("LockHot");
        // Both fall together (no ground here), the target staying in the cone.
        for (int i = 0; i < 40; ++i) {
            shooter->processMove(&still);
            hot->processMove(nullptr);
        }
        script.ts()->execute("$lockedOn = LockShooter.getLockedTarget(); $isLocked = LockShooter.isLocked();"
                             "$hotId = LockHot.getId();");
        assert(script.ts()->getGlobal("$isLocked").toInt() == 1);
        assert(script.ts()->getGlobal("$lockedOn").toInt() == script.ts()->getGlobal("$hotId").toInt());
        script.ts()->execute("LockHot.setHeat(0);");
        for (int i = 0; i < 4; ++i) {
            shooter->processMove(&still);
            hot->processMove(nullptr);
        }
        script.ts()->execute("$isLocked = LockShooter.isLocked();");
        assert(script.ts()->getGlobal("$isLocked").toInt() == 0);
        // ShapeBase::setLockedTarget: a shape locks (true), an unknown id
        // unlocks (false), 0 unlocks (true).
        script.ts()->execute("$set = LockShooter.setLockedTarget(LockHot.getId()); $lockedOn = LockShooter.getLockedTarget();");
        assert(script.ts()->getGlobal("$set").toInt() == 1);
        assert(script.ts()->getGlobal("$lockedOn").toInt() == script.ts()->getGlobal("$hotId").toInt());
        script.ts()->execute("$set = LockShooter.setLockedTarget(999999); $isLocked = LockShooter.isLocked();");
        assert(script.ts()->getGlobal("$set").toInt() == 0 && script.ts()->getGlobal("$isLocked").toInt() == 0);
        script.ts()->execute("$set = LockShooter.setLockedTarget(0);");
        assert(script.ts()->getGlobal("$set").toInt() == 1);
        // SceneObject::getObjectBox: a player's box stands on its feet;
        // ShapeBase::getControllingObject: 0 for an object nobody controls.
        script.ts()->execute("$box = LockShooter.getObjectBox(); $owner = LockShooter.getControllingObject();");
        assert(script.ts()->getGlobal("$box").toString() == "-0.6 -0.6 0 0.6 0.6 2.3");
        assert(script.ts()->getGlobal("$owner").toInt() == 0);
        for (const char* name : {"LockShooter", "LockHot"}) ScriptEngine::instance().deleteScriptObject(name);
    }
    {
        // V12 Path::finishPath leaves out the final marker's duration.
        const size_t before = PathManager::paths().size();
        script.ts()->execute("new SimGroup(MissionGroup) { new Path(TestPath) {"
                             "  new Marker() { seqNum = 2; position = \"3 3 3\"; msToNext = 500; };"
                             "  new Marker(PathFirstMarker) { seqNum = 1; position = \"1 1 1\"; msToNext = 250; }; }; };"
                             "pathOnMissionLoadDone();");
        const auto& paths = PathManager::paths();
        assert(paths.size() == before + 1);
        const auto& path = paths.back();
        assert(path.positions.size() == 2 && path.positions[0].x == 1.0f && path.positions[1].x == 3.0f);
        assert(path.msToNext[0] == 250 && path.msToNext[1] == 500 && path.totalTime == 250);
        // V12 PathManagerEvent::pack reads the current state at send time,
        // including for events queued before a marker was edited.
        GameConnection pathConnection;
        pathConnection.curRate.packetSize = 4096;
        PathManager::transmitPaths(pathConnection);
        script.ts()->execute("PathFirstMarker.msToNext = 100; pathOnMissionLoadDone();");
        PathManager::transmitPaths(pathConnection);
        int revisions = 0;
        pathConnection.deliver = [&](const std::vector<uint8_t>& packet) {
            V12BitStream stream(packet.data(), packet.size());
            V12::DnetHeader header;
            assert(V12::readDnetHeader(stream, header));
            assert(!stream.readFlag() && !stream.readFlag()); // unchanged rates
            assert(stream.readU32() == 0); // move acknowledgement
            for (int i = 0; i < 6; ++i) assert(!stream.readFlag()); // no control object
            while (stream.readFlag()) { stream.readUnsigned(4); stream.readUnsigned(32); }
            assert(!stream.readFlag()); // no camera FOV update
            assert(!stream.readFlag()); // no unordered events
            while (stream.readFlag()) {
                if (!stream.readFlag()) stream.readUnsigned(7); // ordered sequence
                assert(stream.readUnsigned(6) == GameConnection::PathManagerEvent);
                assert(stream.readFlag()); // NewPaths
                const uint32_t count = stream.readU32();
                assert(count == before + 1);
                for (uint32_t i = 0; i < count; ++i) {
                    const uint32_t total = stream.readU32();
                    const uint32_t points = stream.readU32();
                    if (i == before) {
                        assert(points == 2);
                        assert(total == 100u);
                    }
                    for (uint32_t j = 0; j < points; ++j) {
                        stream.readF32(); stream.readF32(); stream.readF32();
                        const uint32_t duration = stream.readU32();
                        if (i == before && j == 0)
                            assert(duration == 100u);
                    }
                }
                ++revisions;
            }
            assert(!stream.failed());
        };
        pathConnection.checkPacketSend(0.0);
        assert(revisions == 2);
        // Finished paths rebuild on Marker membership changes without another
        // pathOnMissionLoadDone, including deletion and group-to-group moves.
        script.ts()->execute("new Marker(AddedPathMarker) { seqNum = 3; position = \"5 5 5\"; msToNext = 400; };"
                             "TestPath.add(AddedPathMarker);");
        assert(PathManager::paths()[before].positions.size() == 3);
        assert(PathManager::paths()[before].totalTime == 600);
        script.ts()->execute("TestPath.remove(AddedPathMarker);");
        assert(PathManager::paths()[before].positions.size() == 2);
        assert(PathManager::paths()[before].totalTime == 100);
        script.ts()->execute("TestPath.add(AddedPathMarker); AddedPathMarker.delete();");
        assert(PathManager::paths()[before].positions.size() == 2);
        assert(PathManager::paths()[before].totalTime == 100);
        script.ts()->execute("new Path(OtherTestPath); MissionGroup.add(OtherTestPath); pathOnMissionLoadDone();"
                             "OtherTestPath.add(PathFirstMarker);");
        assert(PathManager::paths().size() == before + 2);
        assert(PathManager::paths()[before].positions.size() == 1);
        assert(PathManager::paths()[before].positions[0].x == 3.0f);
        assert(PathManager::paths()[before].totalTime == 0);
        assert(PathManager::paths()[before + 1].positions.size() == 1);
        assert(PathManager::paths()[before + 1].positions[0].x == 1.0f);
        assert(PathManager::paths()[before + 1].totalTime == 0);
    }
    {
        // math/mathTypes.cc: AngAxisF matrices as the engine builds them.
        script.ts()->execute("$mulV = MatrixMulVector(\"0 0 0 0 0 1 1.5707963\", \"1 0 0\");"
                             "$mulP = MatrixMulPoint(\"1 2 3 0 0 1 0\", \"1 1 1\");"
                             "$create = MatrixCreate(\"1 2 3\", \"0 0 1 180\");");
        float x = 9, y = 9, z = 9;
        std::sscanf(script.ts()->getGlobal("$mulV").toString().c_str(), "%f %f %f", &x, &y, &z);
        assert(std::abs(x) < 1e-5f && std::abs(y + 1.0f) < 1e-5f && std::abs(z) < 1e-5f);
        assert(script.ts()->getGlobal("$mulP").toString() == "2 3 4");
        assert(script.ts()->getGlobal("$create").toString() == "1 2 3 0 0 1 3.14159");
    }
    {
        // A controlled Player: its packet data (Player::writePacketData)
        // decodes as the control player with the server's position, and
        // moves run Player::processTick.
        script.ts()->execute("datablock PlayerData(LinkArmor) { maxForwardSpeed = 14; runForce = 4200; mass = 90; "
                             "  maxEnergy = 60; boxSize = \"1.2 1.2 2.3\"; };"
                             "new GameConnection(PlayerLinkClient);"
                             "new Player(PlayerLinkPlayer) { dataBlock = LinkArmor; };"
                             "PlayerLinkPlayer.setTransform(\"5 6 400 0 0 1 0\");");
        auto* server = EngineObjects::get<GameConnection>("PlayerLinkClient");
        auto* player = EngineObjects::get<PlayerObject>("PlayerLinkPlayer");
        assert(server && player);
        assert(std::abs(player->transform[11] - 400.0f) < 1e-4f);
        GameConnection client;
        client.isServer = false;
        DemoParser parser;
        int packets = 0;
        GameState last{};
        bool sawPlayer = false;
        server->deliver = [&](const std::vector<uint8_t>& p) { client.receivePacket(p.data(), p.size()); };
        client.onServerPacket = [&](const std::vector<uint8_t>& p) {
            PacketData pd = parser.parsePacket(p.data(), p.size(), packets++);
            for (const auto& ev : pd.events)
                if (ev.ghostMessage >= 0) client.clientGhostMessage(ev.ghostMessage, ev.ghostSequence, (uint32_t)ev.ghostCount);
            if (pd.gameState.controlPlayer.hasPosition) { last = pd.gameState; sawPlayer = true; }
        };
        client.deliver = [&](const std::vector<uint8_t>& p) {
            parser.onSendPacketTrigger();
            server->receivePacket(p.data(), p.size());
        };
        server->activateGhosting();
        double now = 500.0;
        for (int i = 0; i < 20 && !server->isGhosting(); ++i, now += 1.0) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.5);
        }
        assert(server->isGhosting());
        script.ts()->execute("PlayerLinkClient.setControlObject(PlayerLinkPlayer);");
        for (int tick = 0; tick < 20; ++tick) {
            client.pushMove(ClientMoveIn{});
            client.checkPacketSend(now);
            SimState::advanceServer(now);
            server->checkPacketSend(now + 0.01);
            now += 0.032;
        }
        // The whole control state again after ControlStateSkipAmount packets.
        for (int i = 0; i < GameConnection::ControlStateSkipAmount + 4; ++i, now += 0.2) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.1);
        }
        assert(parser.getParseFault().empty());
        const int ghostIndex = server->ghostIndex(ScriptEngine::instance().objectKey(
            ScriptEngine::instance().findObject("PlayerLinkPlayer")));
        assert(ghostIndex >= 0);
        const GhostEntry* ghost = parser.getGhostTracker().getGhost(ghostIndex);
        assert(ghost && ghost->className == "Player");
        // Falling under gravity: the client's control data is the server's.
        assert(player->transform[11] < 400.0f);
        assert(sawPlayer);
        assert(std::abs(last.controlPlayer.position.x - 5.0f) < 1e-4f);
        assert(std::abs(last.controlPlayer.position.z - player->transform[11]) < 1e-3f);
    }
    {
        // Mounted images (shapeImage.cc): a ShapeBaseImageData state machine
        // on a controlled Player. The fire trigger of a move drives image
        // slot 0 (Player::updateMove); entering the fire state bumps the
        // networked fireCount and runs the state's script on the image
        // datablock; the client decodes the image in the ghost's ImageMask.
        script.ts()->execute(
            "datablock PlayerData(ImageArmor) { maxForwardSpeed = 14; runForce = 4200; mass = 90; "
            "  maxEnergy = 60; boxSize = \"1.2 1.2 2.3\"; };"
            // The source interpreter's datablock body takes no array fields
            // (parseDatablock); the states are set as fields afterwards.
            "datablock ShapeBaseImageData(LinkTestImage) { offset = \"0 0.5 0\"; };"
            "LinkTestImage.stateName[0] = \"Activate\"; LinkTestImage.stateTimeoutValue[0] = 0.2;"
            "LinkTestImage.stateTransitionOnTimeout[0] = \"Ready\"; LinkTestImage.stateAllowImageChange[0] = false;"
            "LinkTestImage.stateName[1] = \"Ready\"; LinkTestImage.stateTransitionOnTriggerDown[1] = \"Fire\";"
            "LinkTestImage.stateName[2] = \"Fire\"; LinkTestImage.stateFire[2] = true; LinkTestImage.stateScript[2] = \"onFire\";"
            "LinkTestImage.stateTimeoutValue[2] = 0.1; LinkTestImage.stateTransitionOnTimeout[2] = \"Reload\";"
            "LinkTestImage.stateName[3] = \"Reload\"; LinkTestImage.stateTimeoutValue[3] = 0.1;"
            "LinkTestImage.stateTransitionOnTimeout[3] = \"Ready\";"
            "datablock ShapeBaseImageData(LinkOtherImage) { }; LinkOtherImage.stateName[0] = \"Idle\";"
            "function LinkTestImage::onMount(%data, %obj, %slot) { $imgMounted = %slot; $imgMountObj = %obj; }"
            "function LinkTestImage::onUnmount(%data, %obj, %slot) { $imgUnmounted++; }"
            "function LinkTestImage::onFire(%data, %obj, %slot) { $imgFired++; $imgFireSlot = %slot; $imgFireObj = %obj; }"
            "new GameConnection(ImageLinkClient);"
            "new Player(ImageLinkPlayer) { dataBlock = ImageArmor; };"
            "ImageLinkPlayer.setTransform(\"5 6 400 0 0 1 0\");"
            "$imgFired = 0; $imgUnmounted = 0;"
            "ImageLinkPlayer.mountImage(LinkTestImage, 0);"
            "$imgState0 = ImageLinkPlayer.getImageState(0);"
            "$imgMountedId = ImageLinkPlayer.getMountedImage(0);"
            "$imgSlot = ImageLinkPlayer.getMountSlot(LinkTestImage);"
            "$imgIsMounted = ImageLinkPlayer.isImageMounted(LinkTestImage);"
            "$imgLoaded = ImageLinkPlayer.getImageLoaded(0);"
            // Activate disallows image changes: the other image waits.
            "ImageLinkPlayer.mountImage(LinkOtherImage, 0);"
            "$imgPending = ImageLinkPlayer.getPendingImage(0);"
            "ImageLinkPlayer.mountImage(LinkTestImage, 0);"
            "$imgPendingAfter = ImageLinkPlayer.getPendingImage(0);"
            "$imgMuzzlePoint = ImageLinkPlayer.getMuzzlePoint(0);"
            "$imgMuzzleVector = ImageLinkPlayer.getMuzzleVector(0);");
        auto* server = EngineObjects::get<GameConnection>("ImageLinkClient");
        auto* player = EngineObjects::get<PlayerObject>("ImageLinkPlayer");
        assert(server && player);
        ScriptObject* playerObject = ScriptEngine::instance().findObject("ImageLinkPlayer");
        const int playerId = ScriptEngine::instance().objectId(playerObject);
        const int imageId = ScriptEngine::instance().objectId(ScriptEngine::instance().findObject("LinkTestImage"));
        const int otherId = ScriptEngine::instance().objectId(ScriptEngine::instance().findObject("LinkOtherImage"));
        assert(imageId >= 3 && imageId <= 2050);
        assert(script.ts()->getGlobal("$imgMounted").toInt() == 0);
        assert(script.ts()->getGlobal("$imgMountObj").toInt() == playerId);
        assert(script.ts()->getGlobal("$imgState0").toString() == "Activate");
        assert(script.ts()->getGlobal("$imgMountedId").toInt() == imageId);
        assert(script.ts()->getGlobal("$imgSlot").toInt() == 0);
        assert(script.ts()->getGlobal("$imgIsMounted").toInt() == 1);
        assert(script.ts()->getGlobal("$imgLoaded").toInt() == 1); // loaded defaults to true
        assert(script.ts()->getGlobal("$imgPending").toInt() == otherId);
        assert(script.ts()->getGlobal("$imgPendingAfter").toInt() == 0);
        assert(player->getMountedImage(0) && player->getMountedImage(0)->id == imageId);
        // Muzzle: the image offset from the eye-height mount at yaw 0.
        float mx = 0, my = 0, mz = 0;
        std::sscanf(script.ts()->getGlobal("$imgMuzzlePoint").toString().c_str(), "%f %f %f", &mx, &my, &mz);
        assert(std::abs(mx - 5.0f) < 1e-3f && std::abs(my - 6.5f) < 1e-3f && mz > 401.0f && mz < 403.0f);
        assert(script.ts()->getGlobal("$imgMuzzleVector").toString() == "0 1 0");

        GameConnection client;
        client.isServer = false;
        DemoParser parser;
        int packets = 0;
        server->deliver = [&](const std::vector<uint8_t>& p) { client.receivePacket(p.data(), p.size()); };
        client.onServerPacket = [&](const std::vector<uint8_t>& p) {
            PacketData pd = parser.parsePacket(p.data(), p.size(), packets++);
            for (const auto& ev : pd.events)
                if (ev.ghostMessage >= 0) client.clientGhostMessage(ev.ghostMessage, ev.ghostSequence, (uint32_t)ev.ghostCount);
        };
        client.deliver = [&](const std::vector<uint8_t>& p) {
            parser.onSendPacketTrigger();
            server->receivePacket(p.data(), p.size());
        };
        server->activateGhosting();
        double now = 700.0;
        for (int i = 0; i < 20 && !server->isGhosting(); ++i, now += 1.0) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.5);
        }
        assert(server->isGhosting());
        script.ts()->execute("ImageLinkClient.setControlObject(ImageLinkPlayer);");
        auto tick = [&](const ClientMoveIn& move) {
            client.pushMove(move);
            client.checkPacketSend(now);
            SimState::advanceServer(now);
            server->checkPacketSend(now + 0.01);
            now += 0.032;
        };
        // Activate times out (0.2 s) into Ready; the ghost goes out with
        // the image mounted (initial update).
        for (int i = 0; i < 15; ++i) tick(ClientMoveIn{});
        assert(std::string(player->getImageState(0)) == "Ready");
        assert(player->images[0].fireCount == 0);
        assert(script.ts()->getGlobal("$imgFired").toInt() == 0);
        const int ghostIndex = server->ghostIndex(ScriptEngine::instance().objectKey(playerObject));
        assert(ghostIndex >= 0);
        const GhostEntry* ghost = parser.getGhostTracker().getGhost(ghostIndex);
        assert(ghost && ghost->mountedImages[0].datablockId == imageId - 3);
        assert(ghost->mountedImages[0].fireCount == 0);
        // One tick of the fire trigger: Ready -> Fire.
        ClientMoveIn fire;
        fire.trigger[0] = true;
        tick(fire);
        assert(script.ts()->getGlobal("$imgFired").toInt() == 1);
        assert(script.ts()->getGlobal("$imgFireSlot").toInt() == 0);
        assert(script.ts()->getGlobal("$imgFireObj").toInt() == playerId);
        assert(player->images[0].fireCount == 1);
        assert(player->isImageFiring(0));
        // Released: Fire -> Reload -> Ready, no second shot.
        for (int i = 0; i < 15; ++i) tick(ClientMoveIn{});
        for (int i = 0; i < 20; ++i, now += 0.1) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.05);
        }
        assert(std::string(player->getImageState(0)) == "Ready");
        assert(script.ts()->getGlobal("$imgFired").toInt() == 1);
        assert(parser.getParseFault().empty());
        ghost = parser.getGhostTracker().getGhost(ghostIndex);
        assert(ghost && ghost->className == "Player");
        assert(ghost->mountedImages[0].datablockId == imageId - 3);
        assert(ghost->mountedImages[0].fireCount == 1);
        assert(ghost->mountedImages[0].loaded && !ghost->mountedImages[0].triggerDown);
        // Unmounting runs onUnmount and empties the slot on the client too.
        script.ts()->execute("ImageLinkPlayer.unmountImage(0); $imgAfterUnmount = ImageLinkPlayer.getMountedImage(0);");
        assert(script.ts()->getGlobal("$imgUnmounted").toInt() == 1);
        assert(script.ts()->getGlobal("$imgAfterUnmount").toInt() == 0);
        for (int i = 0; i < 10; ++i, now += 0.1) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.05);
        }
        assert(parser.getParseFault().empty());
        ghost = parser.getGhostTracker().getGhost(ghostIndex);
        assert(ghost && ghost->mountedImages[0].datablockId == -1);
    }
    {
        // Projectiles (projectile.cc, linearProjectile.cc and the retail
        // proj*.cc): created from script with retail-like datablocks, they
        // tick on the server against a ground plane and a Player, run the
        // datablock's onCollision / onExplode (RadiusExplosion's container
        // search), and ghost in the layout the client's readers decode,
        // explosions included.
        auto savedTriangles = serverCollision().triangles;
        auto savedWater = serverCollision().water;
        // No water here (an earlier block left a lava WaterBlock at 0 0 50).
        serverCollision().water = [](float, float) { return std::numeric_limits<float>::quiet_NaN(); };
        serverCollision().triangles = [](const Point3F&, const Point3F&, std::vector<PlayerPrediction::Triangle>& out) {
            out.push_back({{-1000, -1000, 0}, {1000, -1000, 0}, {1000, 1000, 0}, {0, 0, 1}});
            out.push_back({{-1000, -1000, 0}, {1000, 1000, 0}, {-1000, 1000, 0}, {0, 0, 1}});
        };
        // The same flat ground as terrain for the container's rays.
        auto savedGeometry = serverCollision().geometry;
        serverCollision().geometry = [](const Point3F& lo, const Point3F& hi, bool terrain, bool,
                                        std::vector<PlayerPrediction::Triangle>& out,
                                        std::vector<const ScriptObject*>* owners) {
            if (!terrain) return;
            serverCollision().triangles(lo, hi, out);
            if (owners) owners->resize(out.size(), nullptr);
        };
        script.ts()->execute(
            "datablock PlayerData(ProjArmor) { maxForwardSpeed = 14; runForce = 4200; mass = 90; maxEnergy = 60; "
            "  boxSize = \"1.2 1.2 2.3\"; maxDamage = 1.0; };"
            "datablock LinearProjectileData(ProjDisc) { directDamage = 0.5; hasDamageRadius = true; indirectDamage = 0.5; "
            "  damageRadius = 7.5; kickBackStrength = 1750; dryVelocity = 90; wetVelocity = 50; velInheritFactor = 0.5; "
            "  fizzleTimeMS = 5000; lifetimeMS = 5000; explodeOnDeath = true; };"
            "datablock TracerProjectileData(ProjTracer) { directDamage = 0.1; dryVelocity = 425; wetVelocity = 100; "
            "  fizzleTimeMS = 3000; lifetimeMS = 3000; tracerLength = 15; tracerWidth = 0.1; };"
            "datablock GrenadeProjectileData(ProjGrenade) { hasDamageRadius = true; indirectDamage = 0.4; damageRadius = 15; "
            "  grenadeElasticity = 0.3; grenadeFriction = 0.2; armingDelayMS = 250; muzzleVelocity = 40; gravityMod = 1.9; };"
            "datablock EnergyProjectileData(ProjBolt) { directDamage = 0.15; grenadeElasticity = 0.998; grenadeFriction = 0; "
            "  armingDelayMS = 500; muzzleVelocity = 90; drag = 0.05; gravityMod = 0; };"
            "datablock BombProjectileData(ProjBomb) { hasDamageRadius = true; indirectDamage = 1.1; damageRadius = 30; "
            "  grenadeElasticity = 0.25; grenadeFriction = 0.4; armingDelayMS = 2000; muzzleVelocity = 0.1; drag = 0.3; };"
            "datablock FlareProjectileData(ProjFlare) { grenadeElasticity = 0.35; grenadeFriction = 0.2; armingDelayMS = 6000; "
            "  muzzleVelocity = 15; drag = 0.1; gravityMod = 0.15; };"
            "datablock SeekerProjectileData(ProjMissile) { hasDamageRadius = true; indirectDamage = 0.8; damageRadius = 8; "
            "  lifetimeMS = 6000; muzzleVelocity = 10; maxVelocity = 80; turningSpeed = 110; acceleration = 200; "
            "  proximityRadius = 3; flechetteDelayMs = 550; };"
            "datablock SniperProjectileData(ProjSniper) { directDamage = 0.4; maxRifleRange = 1000; fadeTime = 1.0; };"
            "datablock TargetProjectileData(ProjLaser) { maxRifleRange = 1000; };"
            "datablock ShockLanceProjectileData(ProjLance) { zapDuration = 1.0; boltLength = 16.0; };"
            "datablock ELFProjectileData(ProjElf) { beamRange = 75; };"
            "datablock RepairProjectileData(ProjRepair) { beamRange = 10; };"
            "function ProjectileData::onCollision(%data, %proj, %col, %mod, %pos, %normal) {"
            "  $projCollision = $projCollision @ %data.getName() SPC %col SPC %mod @ \";\"; }"
            "function ProjectileData::onExplode(%data, %proj, %pos, %mod) {"
            "  $projExplode = $projExplode @ %data.getName() @ \";\";"
            "  InitContainerRadiusSearch(%pos, %data.damageRadius, $TypeMasks::PlayerObjectType);"
            "  while ((%t = containerSearchNext()) != 0)"
            "    $projRadius = $projRadius @ %t SPC containerSearchCurrRadDamageDist() SPC"
            "      calcExplosionCoverage(%pos, %t, $TypeMasks::TerrainObjectType) @ \";\"; }"
            "function ProjElf::zapTarget(%data, %proj, %target, %targeter) { $projZap = %target SPC %targeter; }"
            "function ProjElf::unzapTarget(%data, %proj, %target, %targeter) { $projUnzap = %target; }"
            // A burst of twelve projectiles: OptionsDlg's T1/LAN preset
            // ghosts them all before they expire.
            "$pref::Net::PacketRateToClient = 32; $pref::Net::PacketSize = 450; $pref::Net::PacketRateToServer = 32;"
            "new GameConnection(ProjClient);"
            "new Camera(ProjCamera) { position = \"0 0 20\"; };"
            "new Player(ProjTarget) { dataBlock = ProjArmor; };"
            "ProjTarget.setTransform(\"0 40 0 0 0 1 0\");"
            "new Player(ProjShooter) { dataBlock = ProjArmor; };"
            "ProjShooter.setTransform(\"0 -5 0 0 0 1 0\");"
            "new Player(ProjZapper) { dataBlock = ProjArmor; };"
            "ProjZapper.setTransform(\"0 -5 5 0 0 1 0\");");
        auto* server = EngineObjects::get<GameConnection>("ProjClient");
        assert(server);
        GameConnection client;
        client.isServer = false;
        script.ts()->execute("$pref::Net::PacketRateToClient = \"\"; $pref::Net::PacketSize = \"\"; "
                             "$pref::Net::PacketRateToServer = \"\";");
        DemoParser parser;
        parser.consumeExplosions();
        int packets = 0;
        std::set<std::string> classes;
        std::vector<DemoParser::PendingExplosion> explosions;
        server->deliver = [&](const std::vector<uint8_t>& p) { client.receivePacket(p.data(), p.size()); };
        client.onServerPacket = [&](const std::vector<uint8_t>& p) {
            PacketData pd = parser.parsePacket(p.data(), p.size(), packets++);
            for (const auto& ev : pd.events)
                if (ev.ghostMessage >= 0) client.clientGhostMessage(ev.ghostMessage, ev.ghostSequence, (uint32_t)ev.ghostCount);
            for (auto& e : parser.consumeExplosions()) explosions.push_back(e);
            for (int i = 0; i < 1024; ++i)
                if (const GhostEntry* g = parser.getGhostTracker().getGhost(i))
                    if (g->className.find("Projectile") != std::string::npos) classes.insert(g->className);
        };
        client.deliver = [&](const std::vector<uint8_t>& p) {
            parser.onSendPacketTrigger();
            server->receivePacket(p.data(), p.size());
        };
        server->activateGhosting();
        double now = 700.0;
        for (int i = 0; i < 20 && !server->isGhosting(); ++i, now += 1.0) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.5);
        }
        assert(server->isGhosting());
        script.ts()->execute("ProjCamera.scopeToClient(ProjClient); ProjClient.setControlObject(ProjCamera);");
        auto step = [&](int ticks) {
            for (int tick = 0; tick < ticks; ++tick) {
                SimState::advanceServer(now);
                server->checkPacketSend(now + 0.01);
                client.checkPacketSend(now + 0.02);
                now += 0.032;
            }
        };
        step(1);
        // (Torch's parser does not take `new (%class)()` yet, so each is spelled out.)
        auto fire = [&](const char* var, const char* cls, const char* data, const char* pos, const char* dir,
                        const char* shooter = "ProjShooter") {
            script.ts()->execute(std::string("$") + var + " = new " + cls + "() { dataBlock = " + data +
                                 "; initialPosition = \"" + pos + "\"; initialDirection = \"" + dir +
                                 "\"; sourceObject = " + shooter + "; sourceSlot = 0; vehicleObject = 0; };"
                                 "$" + var + ".scopeToClient(ProjClient);");
        };
        fire("projDisc", "LinearProjectile", "ProjDisc", "0 0 1", "0 1 0");
        fire("projGren", "GrenadeProjectile", "ProjGrenade", "0 0 5", "1 0 0");
        fire("projTracer", "TracerProjectile", "ProjTracer", "5 0 1", "0 0 -1");
        fire("projBolt", "EnergyProjectile", "ProjBolt", "-5 0 1", "0 -1 0");
        fire("projBomb", "BombProjectile", "ProjBomb", "10 10 8", "0 0 -1");
        fire("projFlare", "FlareProjectile", "ProjFlare", "-10 -10 3", "0 0 1");
        fire("projMissile", "SeekerProjectile", "ProjMissile", "0 0 3", "0 1 0");
        fire("projSniper", "SniperProjectile", "ProjSniper", "0 0 1", "0 1 0");
        fire("projLaser", "TargetProjectile", "ProjLaser", "0 0 1", "0 1 0");
        fire("projLance", "ShockLanceProjectile", "ProjLance", "0 38 1", "0 1 0");
        // The ELF's source is in the air when it fires (no image is mounted, so
        // the muzzle is the shape's origin).
        fire("projElf", "ELFProjectile", "ProjElf", "0 0 1", "0 1 0", "ProjZapper");
        script.ts()->execute(
            "$projMissile.setObjectTarget(ProjTarget);"
            "$projMissileTarget = $projMissile.getTargetObject();"
            "$projSniper.setEnergyPercentage(0.5);"
            "$projRepair = new RepairProjectile() { dataBlock = ProjRepair; initialPosition = \"0 0 1\"; "
            "  initialDirection = \"0 1 0\"; sourceObject = ProjShooter; sourceSlot = 0; targetObject = ProjTarget; };"
            "$projRepair.scopeToClient(ProjClient);");
        // The sniper hit the target in onAdd.
        const int targetId = ScriptEngine::instance().objectId(ScriptEngine::instance().findObject("ProjTarget"));
        assert(script.ts()->getGlobal("$projCollision").toString().find("ProjSniper " + std::to_string(targetId)) !=
               std::string::npos);
        assert(script.ts()->getGlobal("$projMissileTarget").toInt() == targetId);
        const std::string discKey = script.ts()->getGlobal("$projDisc").toString();
        auto* disc = EngineObjects::get<LinearProjectileObject>(discKey);
        assert(disc && !disc->segments[0].cutShort && disc->numSegments == 1);
        step(60);
        assert(parser.getParseFault().empty());
        // The disc struck the Player (a dynamic hit: the explosion update).
        const std::string collisions = script.ts()->getGlobal("$projCollision").toString();
        assert(collisions.find("ProjDisc " + std::to_string(targetId) + " 1") != std::string::npos);
        const std::string exploded = script.ts()->getGlobal("$projExplode").toString();
        assert(exploded.find("ProjDisc;") != std::string::npos);
        assert(exploded.find("ProjGrenade;") != std::string::npos);
        assert(exploded.find("ProjTracer;") != std::string::npos);
        assert(exploded.find("ProjBomb;") != std::string::npos);
        assert(exploded.find("ProjBolt") == std::string::npos); // unarmed bolt: mirrored off the ground
        // RadiusExplosion's search found the target, in the open.
        const std::string radius = script.ts()->getGlobal("$projRadius").toString();
        assert(radius.find(std::to_string(targetId) + " ") != std::string::npos);
        assert(radius.find(" 1;") != std::string::npos);
        // The ELF latched onto the Player in front of it.
        assert(script.ts()->getGlobal("$projZap").toString().find(std::to_string(targetId)) == 0);
        bool discExplosion = false, groundExplosion = false;
        for (const auto& e : explosions) {
            if (std::fabs(e.position.y - 39.4f) < 0.2f && std::fabs(e.position.z - 1.0f) < 0.1f) discExplosion = true;
            if (std::fabs(e.position.z) < 0.1f && e.normal.z > 0.99f) groundExplosion = true;
        }
        assert(discExplosion && groundExplosion);
        for (const char* cls : {"LinearProjectile", "TracerProjectile", "GrenadeProjectile", "EnergyProjectile",
                                "BombProjectile", "FlareProjectile", "SeekerProjectile", "SniperProjectile",
                                "TargetProjectile", "ShockLanceProjectile", "ELFProjectile", "RepairProjectile"})
            assert(classes.count(cls));
        // A spent grenade is deleted DeleteWaitTicks after it explodes; a
        // linear projectile stays hidden until its forecast end (+13 ticks).
        step(40);
        disc = EngineObjects::get<LinearProjectileObject>(discKey);
        assert(disc && disc->hidden);
        assert(!ScriptEngine::instance().findObject(script.ts()->getGlobal("$projGren").toString().c_str()));
        assert(parser.getParseFault().empty());
        // (the delete() native reaches for the client World, absent here)
        for (const char* var : {"$projElf", "$projLaser", "$projRepair", "$projFlare"})
            ScriptEngine::instance().deleteScriptObject(script.ts()->getGlobal(var).toString());
        assert(script.ts()->getGlobal("$projUnzap").toInt() == targetId);
        serverCollision().triangles = savedTriangles;
        serverCollision().geometry = savedGeometry;
        serverCollision().water = savedWater;
    }
    {
        // Vehicles (vehicle.cc, hoverVehicle.cc, flyingVehicle.cc): the
        // Rigid body over a ground plane. A HoverVehicle settles on its
        // stabilizer springs, a FlyingVehicle holds its height on the
        // hovering jet, and the hover's ghost decodes in the client's reader.
        auto savedTriangles = serverCollision().triangles;
        auto savedWater = serverCollision().water;
        serverCollision().water = [](float, float) { return std::numeric_limits<float>::quiet_NaN(); };
        serverCollision().triangles = [](const Point3F&, const Point3F&, std::vector<PlayerPrediction::Triangle>& out) {
            out.push_back({{-1000, -1000, 0}, {1000, -1000, 0}, {1000, 1000, 0}, {0, 0, 1}});
            out.push_back({{-1000, -1000, 0}, {1000, 1000, 0}, {-1000, 1000, 0}, {0, 0, 1}});
        };
        // The same flat ground as terrain for the container's rays.
        auto savedGeometry = serverCollision().geometry;
        serverCollision().geometry = [](const Point3F& lo, const Point3F& hi, bool terrain, bool,
                                        std::vector<PlayerPrediction::Triangle>& out,
                                        std::vector<const ScriptObject*>* owners) {
            if (!terrain) return;
            serverCollision().triangles(lo, hi, out);
            if (owners) owners->resize(out.size(), nullptr);
        };
        script.ts()->execute(
            "datablock HoverVehicleData(TestHover) { mass = 400; dragForce = 25 / 45.0; mainThrustForce = 30; "
            "  strafeThrustForce = 20; stabLenMin = 2.25; stabLenMax = 3.75; stabSpringConstant = 30; "
            "  stabDampingConstant = 16; floatingGravMag = 3.5; maxEnergy = 150; };"
            "datablock FlyingVehicleData(TestFlyer) { mass = 150; maxAutoSpeed = 15; autoAngularForce = 400; "
            "  autoLinearForce = 300; hoverHeight = 5; jetForce = 3000; maxEnergy = 150; };"
            "new GameConnection(VehLinkClient);"
            "new HoverVehicle(TestHoverV) { dataBlock = TestHover; position = \"0 0 6\"; };"
            "new FlyingVehicle(TestFlyerV) { dataBlock = TestFlyer; position = \"30 0 12\"; };"
            "$hoverClass = TestHoverV.getDataBlock().className;");
        // GameBaseData::onAdd: className defaults to the C++ class name.
        assert(script.ts()->getGlobal("$hoverClass").toString() == "HoverVehicleData");
        auto* hover = EngineObjects::get<HoverVehicleObject>("TestHoverV");
        auto* flyer = EngineObjects::get<FlyingVehicleObject>("TestFlyerV");
        assert(hover && flyer);
        for (int i = 0; i < 250; ++i) {
            hover->processMove(nullptr);
            flyer->processMove(nullptr);
        }
        // The hover's box floats above the ground, at rest.
        assert(hover->transform[11] > 0.05f && hover->transform[11] < 4.0f);
        assert(std::abs(hover->getVelocity().z) < 0.5f);
        assert(std::abs(flyer->transform[11] - 12.0f) < 1.0f);

        auto* server = EngineObjects::get<GameConnection>("VehLinkClient");
        assert(server);
        GameConnection client;
        client.isServer = false;
        DemoParser parser;
        int packets = 0;
        server->deliver = [&](const std::vector<uint8_t>& p) { client.receivePacket(p.data(), p.size()); };
        client.onServerPacket = [&](const std::vector<uint8_t>& p) {
            PacketData pd = parser.parsePacket(p.data(), p.size(), packets++);
            for (const auto& ev : pd.events)
                if (ev.ghostMessage >= 0) client.clientGhostMessage(ev.ghostMessage, ev.ghostSequence, (uint32_t)ev.ghostCount);
        };
        client.deliver = [&](const std::vector<uint8_t>& p) {
            parser.onSendPacketTrigger();
            server->receivePacket(p.data(), p.size());
        };
        server->activateGhosting();
        double now = 900.0;
        for (int i = 0; i < 20 && !server->isGhosting(); ++i, now += 1.0) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.5);
        }
        assert(server->isGhosting());
        script.ts()->execute("TestHoverV.scopeToClient(VehLinkClient); TestFlyerV.scopeToClient(VehLinkClient);");
        for (int i = 0; i < 20; ++i, now += 0.2) {
            server->checkPacketSend(now);
            client.checkPacketSend(now + 0.1);
        }
        assert(parser.getParseFault().empty());
        const int hoverGhost = server->ghostIndex(ScriptEngine::instance().objectKey(hover->script));
        const int flyerGhost = server->ghostIndex(ScriptEngine::instance().objectKey(flyer->script));
        assert(hoverGhost >= 0 && flyerGhost >= 0);
        const GhostEntry* ghost = parser.getGhostTracker().getGhost(hoverGhost);
        assert(ghost && ghost->className == "HoverVehicle");
        assert(std::abs(ghost->position.z - hover->transform[11]) < 0.05f);
        assert(parser.getGhostTracker().getGhost(flyerGhost)->className == "FlyingVehicle");
        {
            // Vehicle::advanceToCollision: a player in the hover's way is
            // pushed along (Player::displaceObject), not run into.
            script.ts()->execute("datablock PlayerData(PushArmor) { mass = 90; maxEnergy = 60; boxSize = \"1.2 1.2 2.3\"; };"
                                 "new Player(PushPlayer) { dataBlock = PushArmor; };");
            auto* pushed = EngineObjects::get<PlayerObject>("PushPlayer");
            assert(pushed);
            const float startX = hover->transform[3] + 5.0f;
            pushed->setTransform({1, 0, 0, startX, 0, 1, 0, hover->transform[7], 0, 0, 1, 0, 0, 0, 0, 1});
            for (int i = 0; i < 10; ++i) pushed->processMove(nullptr);
            const float groundX = pushed->transform[3];
            hover->applyImpulse({hover->transform[3], hover->transform[7], hover->transform[11]}, {400.0f * 15.0f, 0, 0});
            float maxX = groundX;
            for (int i = 0; i < 40; ++i) {
                hover->processMove(nullptr);
                pushed->processMove(nullptr);
                maxX = std::max(maxX, pushed->transform[3]);
            }
            assert(maxX > groundX + 1.0f);
            ScriptEngine::instance().deleteScriptObject("PushPlayer");
        }
        {
            // VehicleBlocker (a flag's): a box only vehicles collide with.
            float lo[3], hi[3];
            hover->worldBox(lo, hi);
            const float wall = hi[0] + 4.0f;
            char buffer[256];
            std::snprintf(buffer, sizeof(buffer),
                          "new VehicleBlocker(TestBlocker) { position = \"%g %g 0\"; dimensions = \"2 6 20\"; };",
                          wall + 2.0f, hover->transform[7]);
            script.ts()->execute(buffer);
            hover->applyImpulse({hover->transform[3], hover->transform[7], hover->transform[11]}, {400.0f * 15.0f, 0, 0});
            float maxFront = hi[0];
            for (int i = 0; i < 60; ++i) {
                hover->processMove(nullptr);
                hover->worldBox(lo, hi);
                maxFront = std::max(maxFront, hi[0]);
            }
            assert(maxFront < wall + 0.5f);
            ScriptEngine::instance().deleteScriptObject("TestBlocker");
        }
        for (const char* name : {"TestHoverV", "TestFlyerV"}) ScriptEngine::instance().deleteScriptObject(name);
        serverCollision().triangles = savedTriangles;
        serverCollision().geometry = savedGeometry;
        serverCollision().water = savedWater;
    }
    {
        // ProjectileData::calculateAim: a linear shot at a still target goes
        // straight at it; a grenade's arc lands on it (the quartic solver);
        // a sniper shot past maxRifleRange cannot be aimed.
        script.ts()->execute(
            "datablock LinearProjectileData(AimDisc) { dryVelocity = 90; velInheritFactor = 0.5; lifetimeMS = 5000; };"
            "datablock GrenadeProjectileData(AimGren) { muzzleVelocity = 47; velInheritFactor = 0.5; gravityMod = 1.0; "
            "  lifetimeMS = 5000; };"
            "datablock SniperProjectileData(AimSnipe) { maxRifleRange = 1000; };");
        Point3F vMin, vMax;
        float tMin, tMax;
        auto* disc = ScriptEngine::instance().findObject("AimDisc");
        assert(ProjectileAim::calculateAim(disc, {0, 90, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, &vMin, &tMin, &vMax, &tMax));
        assert(std::abs(vMin.y - 1.0f) < 1e-4f && std::abs(tMin - 1.0f) < 1e-3f);
        auto* gren = ScriptEngine::instance().findObject("AimGren");
        assert(ProjectileAim::calculateAim(gren, {0, 60, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, &vMin, &tMin, &vMax, &tMax));
        // Fired along vMin at 47 m/s under 9.81 m/s^2, it lands at (0, 60, 0).
        const float x = vMin.y * 47 * tMin, z = vMin.z * 47 * tMin - 0.5f * 9.81f * tMin * tMin;
        assert(std::abs(x - 60.0f) < 0.05f && std::abs(z) < 0.05f && vMin.z > 0);
        auto* snipe = ScriptEngine::instance().findObject("AimSnipe");
        assert(!ProjectileAim::calculateAim(snipe, {0, 1500, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, &vMin, &tMin, &vMax, &tMax));
        assert(ProjectileAim::calculateAim(snipe, {0, 500, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, &vMin, &tMin, &vMax, &tMax));
    }
    {
        // ForceFieldBare: closed, its box blocks every mover (and rays);
        // open() fades it over fadeMS and then it blocks only vehicles.
        script.ts()->execute(
            "datablock ForceFieldBareData(TestField) { fadeMS = 64; teamPermiable = true; };"
            "new ForceFieldBare(TestFieldF) { dataBlock = TestField; position = \"0 0 0\"; scale = \"4 0.25 4\"; };"
            "new Player(TestFieldP) { dataBlock = ProjArmor; };");
        auto* field = EngineObjects::get<ForceFieldBareObject>("TestFieldF");
        auto* walker = EngineObjects::get<PlayerObject>("TestFieldP");
        assert(field && walker && field->state == ForceFieldBareObject::Closed);
        {
            Point3F lo{}, hi{};
            field->worldBox(lo, hi);
            assert(std::fabs((lo.x + hi.x) * 0.5f - 2.0f) < 1e-5f);
            assert(std::fabs((lo.y + hi.y) * 0.5f - 0.125f) < 1e-5f);
            assert(std::fabs((lo.z + hi.z) * 0.5f - 2.0f) < 1e-5f);
        }
        std::vector<PlayerPrediction::Triangle> tris;
        ForceFields::gather(nullptr, {-1, -1, -1}, {1, 1, 1}, tris);
        assert(tris.size() == 12);
        // Same sensor group (no targets: 0) and teamPermiable: the player passes.
        tris.clear();
        ForceFields::gather(walker, {-1, -1, -1}, {1, 1, 1}, tris);
        assert(tris.empty());
        // PhysicalZone (forceField.cs puts one in every field): the
        // polyhedron's twelve outward triangles while active, none after
        // deactivate().
        script.ts()->execute("new PhysicalZone(TestFieldZone) { position = \"0 0 0\"; scale = \"4 0.25 4\";"
                             "  polyhedron = \"0 1 0 1 0 0 0 -1 0 0 0 100\"; velocityMod = 0.1;"
                             "  gravityMod = 0.5; appliedForce = \"1 2 3\"; rotation = \"0 0 1 90\"; };");
        {
            const float effectLo[3] = {-1, -1, -1}, effectHi[3] = {1, 1, 1};
            const auto effect = PhysicalZones::effects(effectLo, effectHi);
            assert(effect.gravityMod == 0.5f && std::fabs(effect.appliedForce.x - 2.0f) < 1e-5f &&
                   std::fabs(effect.appliedForce.y + 1.0f) < 1e-5f && effect.appliedForce.z == 3.0f);
            std::vector<PlayerPrediction::Zone> zones;
            PhysicalZones::gather({-1, -1, -1}, {1, 1, 1}, zones);
            assert(zones.size() == 1 && zones[0].triangles.size() == 12 && zones[0].velocityMod == 0.1f);
            for (const auto& t : zones[0].triangles) {
                const Point3F c{0.125f, -2.0f, 200.0f};
                assert(PlayerPrediction::dot(t.n, PlayerPrediction::sub(t.a, c)) > 0);
            }
            script.ts()->execute("TestFieldZone.deactivate();");
            const auto inactiveEffect = PhysicalZones::effects(effectLo, effectHi);
            assert(inactiveEffect.gravityMod == 1.0f && inactiveEffect.appliedForce.x == 0.0f);
            zones.clear();
            PhysicalZones::gather({-1, -1, -1}, {1, 1, 1}, zones);
            assert(zones.empty());
            ScriptEngine::instance().deleteScriptObject("TestFieldZone");
        }
        // ShapeBase::isInForceField: the closed field reaching into the
        // player's box; none once the player stands clear.
        walker->setTransform({1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1});
        script.ts()->execute("$inField = TestFieldP.isInForceField(); $fieldId = TestFieldF.getId();"
                             "TestFieldP.setTransform(\"1 20 0 0 0 1 0\"); $outField = TestFieldP.isInForceField();"
                             "$mod = mMod(-7, 3) SPC mMod(7.9, 3);");
        assert(script.ts()->getGlobal("$inField").toInt() == script.ts()->getGlobal("$fieldId").toInt());
        assert(script.ts()->getGlobal("$outField").toInt() == 0);
        assert(script.ts()->getGlobal("$mod").toString() == "-1 1");
        script.ts()->execute("TestFieldF.open();");
        assert(field->state == ForceFieldBareObject::Opening);
        for (int i = 0; i < 3; ++i) field->processMove(nullptr);
        assert(field->isOpen());
        tris.clear();
        ForceFields::gather(nullptr, {-1, -1, -1}, {1, 1, 1}, tris);
        assert(tris.empty());
        for (const char* name : {"TestFieldF", "TestFieldP"}) ScriptEngine::instance().deleteScriptObject(name);
    }
    {
        // netDispatch.cc over real loopback UDP: setNetPort opens the
        // server's port, connect() runs the challenge / connect request, the
        // server's GameConnection gets onConnect(args...) and the client's
        // ServerConnection the server's packets.
        TorqueScript* ts = script.ts();
        uint16_t port = 0;
        {
            const int probe = socket(AF_INET, SOCK_DGRAM, 0);
            sockaddr_in local{};
            local.sin_family = AF_INET;
            local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            assert(bind(probe, reinterpret_cast<sockaddr*>(&local), sizeof local) == 0);
            socklen_t length = sizeof local;
            assert(getsockname(probe, reinterpret_cast<sockaddr*>(&local), &length) == 0);
            port = ntohs(local.sin_port);
            close(probe);
        }
        ts->execute(
            "function GameConnection::onConnect(%client, %name, %raceGender, %skin, %voice, %voicePitch) {"
            "  $netConnectArgs = %name @ \"|\" @ %raceGender @ \"|\" @ %skin @ \"|\" @ %voice @ \"|\" @ %voicePitch;"
            "  $netClient = %client; $netClientAddress = %client.getAddress();"
            "  commandToClient(%client, 'NetHello', \"world\", 42); }"
            "function GameConnection::onDrop(%client, %reason) { $netDrop = %client @ \":\" @ %reason; }"
            "function ServerConnectionAccepted() { $netAccepted = $netAccepted + 1; }"
            "function serverCmdTorchSmokeJoin(%client, %team) { $netJoinClient = %client; $netJoinTeam = %team; }"
            "function serverCmdUse(%client, %item) { $netUseClient = %client; $netUseItem = %item; }"
            "function onChallengeRequestRejected(%msg) { $netChallengeReject = %msg; }"
            "function onConnectRequestRejected(%msg) { $netConnectReject = %msg; }"
            "function onConnectionToServerLost(%msg) { $netLost = %msg; }");
        ts->setGlobal("$Host::MaxPlayers", VMValue(16));
        ts->setGlobal("$HostGamePlayerCount", VMValue(0));
        ts->setGlobal("$Host::Password", VMValue(""));
        ts->setGlobal("$ServerName", VMValue("Torch Loopback"));
        ts->callFunction("setNetPort", {VMValue((int)port)});
        ts->callFunction("allowConnections", {VMValue(1)});

        GameConnection* clientConnection = nullptr;
        std::vector<std::vector<uint8_t>> clientPackets;
        DemoParser parser;
        bool hello = false, streamBegun = false;
        auto savedStarted = gLocalClientStarted;
        gLocalClientStarted = [&](GameConnection& connection) {
            clientConnection = &connection;
            connection.onServerPacket = [&](const std::vector<uint8_t>& packet) { clientPackets.push_back(packet); };
        };
        auto pump = [&](const std::function<bool()>& done) {
            bool finished = false;
            for (int i = 0; i < 1500 && !(finished = done()); ++i) {
                const double now = Timer::now();
                netInterfaceProcess(now);
                serverNetProcess(now);
                clientNetProcess(now);
                if (!streamBegun && clientConnection) {
                    parser.beginLiveStream(clientConnection->getConnectSequence());
                    streamBegun = true;
                }
                for (const auto& packet : clientPackets) {
                    PacketData pd = parser.parsePacket(packet.data(), packet.size(), -1);
                    for (const auto& event : pd.events)
                        if (event.classId == T2Demo::NetEventClassFirst + 9 &&
                            event.arguments.size() == 3 && event.arguments[0] == "NetHello" &&
                            event.arguments[1] == "world" && event.arguments[2] == "42")
                            hello = true;
                }
                clientPackets.clear();
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            return finished;
        };
        const std::string address = "127.0.0.1:" + std::to_string(port);
        ts->callFunction("connect", {VMValue(address), VMValue(""), VMValue("Tester"), VMValue("Human Male"),
                                     VMValue("beagle"), VMValue("Male1")});
        assert(pump([&] {
            return hello;
        }));
        assert(ts->getGlobal("$netConnectArgs").toString() == "Tester|Human Male|beagle|Male1|");
        assert(ts->getGlobal("$netClientAddress").toString().rfind("IP:127.0.0.1:", 0) == 0);
        assert(ts->getGlobal("$netAccepted").toInt() == 1);
        assert(clientConnection && !clientConnection->isServer);
        auto* serverSide = EngineObjects::get<GameConnection>(ts->getGlobal("$netClient").toString());
        assert(serverSide && serverSide->isServer && serverSide->address.rfind("IP:127.0.0.1:", 0) == 0);
        auto* named = EngineObjects::get<GameConnection>("ServerConnection");
        assert(named == clientConnection && named->address == "IP:127.0.0.1:" + std::to_string(port));
        ScriptObject* clientGroup = ScriptEngine::instance().findObject("ClientGroup");
        assert(clientGroup);

        // A live player joins after mission ghosting through the same tagged
        // RemoteCommandEvent path used by commandToServer('ClientJoinGame').
        ts->execute("commandToServer('TorchSmokeJoin', 0);");
        assert(pump([&] { return !ts->getGlobal("$netJoinClient").toString().empty(); }));
        assert(ts->getGlobal("$netJoinClient").toString() ==
               ts->getGlobal("$netClient").toString());
        assert(ts->getGlobal("$netJoinTeam").toString() == "0");

        // Stock weapon commands are lowercase on the wire but dispatch to the
        // server's capitalized serverCmdUse callback.
        ts->execute("commandToServer('use', \"TargetingLaser\");");
        assert(pump([&] { return !ts->getGlobal("$netUseItem").toString().empty(); }));
        assert(ts->getGlobal("$netUseClient").toString() ==
               ts->getGlobal("$netClient").toString());
        assert(ts->getGlobal("$netUseItem").toString() == "TargetingLaser");

        ClientMoveIn forwardMove;
        forwardMove.y = 32;
        forwardMove.trigger[0] = true;
        assert(clientConnection->pushMove(forwardMove));
        assert(pump([&] { return !serverSide->moves.empty(); }));
        assert(serverSide->moves.front().y == 32 && serverSide->moves.front().trigger[0]);

        // handleGamePingRequest: the server answers from $ServerName.
        {
            const int query = socket(AF_INET, SOCK_DGRAM, 0);
            sockaddr_in server{};
            server.sin_family = AF_INET;
            server.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            server.sin_port = htons(port);
            const auto request = V12::buildGameQuery(V12::OobGamePingRequest, 0, 0x1234);
            sendto(query, request.data(), request.size(), 0, reinterpret_cast<sockaddr*>(&server), sizeof server);
            fcntl(query, F_SETFL, O_NONBLOCK);
            uint8_t reply[1500];
            ssize_t got = -1;
            pump([&] { got = recv(query, reply, sizeof reply, 0); return got > 0; });
            assert(got > 6 && reply[0] == 16);
            V12BitStream stream(reply + 1, (size_t)got - 1);
            stream.readU8();
            assert(stream.readU32() == 0x1234);
            assert(stream.readHuffmanString() == "VER5");
            assert(stream.readU32() == V12::ProtocolVersion);
            stream.readU32();
            stream.readU32();
            assert(stream.readHuffmanString() == "Torch Loopback");
            close(query);
        }

        // Disconnect() deletes the ServerConnection: GameConnection::onRemove
        // sends the Disconnect, and the server drops the client.
        const std::string serverKey = ts->getGlobal("$netClient").toString();
        ts->execute("ServerConnection.delete();");
        assert(!ScriptEngine::instance().findObject("ServerConnection"));
        assert(pump([&] { return !ts->getGlobal("$netDrop").toString().empty(); }));
        assert(ts->getGlobal("$netDrop").toString() == serverKey + ":");
        assert(!EngineObjects::get<GameConnection>(serverKey));

        // A server with a password turns a wrong one away at the challenge.
        ts->setGlobal("$Host::Password", VMValue("secret"));
        ts->callFunction("connect", {VMValue("IP:" + address), VMValue("wrong"), VMValue("Tester")});
        assert(pump([&] { return !ts->getGlobal("$netChallengeReject").toString().empty(); }));
        assert(ts->getGlobal("$netChallengeReject").toString() == "PASSWORD");
        assert(ts->getGlobal("$netAccepted").toInt() == 1);

        // A full server rejects the connect request.
        ts->setGlobal("$Host::Password", VMValue(""));
        ts->setGlobal("$Host::MaxPlayers", VMValue(0));
        ts->callFunction("connect", {VMValue(address), VMValue(""), VMValue("Tester")});
        assert(pump([&] { return !ts->getGlobal("$netConnectReject").toString().empty(); }));
        assert(ts->getGlobal("$netConnectReject").toString() == "CR_SERVERFULL");
        assert(ts->getGlobal("$netAccepted").toInt() == 1);

        ts->callFunction("allowConnections", {VMValue(0)});
        gLocalClientStarted = savedStarted;
    }
    {
        const std::string guiSource(reinterpret_cast<const char*>(gameGuiData.data()), gameGuiData.size());
        utilityScript->registerNative("loadGameGuiLayoutForTest", [&](const auto&) -> VMValue {
            utilityScript->executeNested(guiSource, "gui/GameGui.gui");
            return VMValue(1);
        });
        utilityScript->execute("loadGameGuiLayoutForTest();");
        GuiRenderer gui;
        gui.refresh();
        auto* playerView = gui.findControl("GMW_PlayerModel");
        auto* light = gui.findControl("GMW_LightRdo");
        auto* medium = gui.findControl("GMW_MediumRdo");
        auto* heavy = gui.findControl("GMW_HeavyRdo");
        assert(playerView && light && medium && heavy);
        assert(light->visible && medium->visible && heavy->visible);
        assert(light->posY == 209.0f && medium->posY == 239.0f && heavy->posY == 269.0f);
        assert(playerView->parent && playerView->parent == light->parent &&
               light->parent == medium->parent && medium->parent == heavy->parent);
        const auto& siblings = playerView->parent->children;
        const auto playerIt = std::find(siblings.begin(), siblings.end(), playerView);
        const auto lightIt = std::find(siblings.begin(), siblings.end(), light);
        const auto mediumIt = std::find(siblings.begin(), siblings.end(), medium);
        const auto heavyIt = std::find(siblings.begin(), siblings.end(), heavy);
        assert(playerIt < lightIt && lightIt < mediumIt && mediumIt < heavyIt);
    }
    return 0;
}
