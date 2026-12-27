#include "core/engine.h"
#include "core/timer.h"
#include "game/demo.h"
#include "game/game.h"
#include "net/network.h"
#include "script/script_engine.h"
#include "script/torquescript.h"
#include "sim/game_connection.h"
#include "sim/net_interface.h"
#include "won/game_mesh_auth.h"
#include "won/won_runtime.h"

#include <arpa/inet.h>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

// The retail fixture checks admission in its own log. This mode drives the
// production observer transport without extracting assets or opening a UI.
static int probeRetailServer(int port, const char* expectedPeer, const std::string& outcome) {
    if (port < 1 || port > 65535) return 2;
    Timer timer;
    Engine::instance().tim = &timer;
    Connection observer;
    bool transport = false, rejected = false, legacyChallenge = false;
    observer.setConnectCallback([&](bool ok) {
        if (ok) {
            transport = true;
            observer.sendCommandPacket("WatchOnly ImaWatcher");
        } else {
            rejected = true;
        }
    });
    observer.setClientCommandCallback([&](const auto& raw, const auto&) {
        if (!raw.empty() && raw.front() == "t2csri_pokeClient") legacyChallenge = true;
    });
    if (!observer.connect("127.0.0.1", static_cast<uint16_t>(port), expectedPeer)) return 2;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!rejected && !legacyChallenge && std::chrono::steady_clock::now() < deadline) {
        observer.update();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    observer.disconnect();
    Engine::instance().tim = nullptr;
    if (!transport) return 1;
    if (outcome == "legacy-challenge") return legacyChallenge && !rejected ? 0 : 1;
    return rejected == (outcome == "reject") ? 0 : 1;
}

int main(int argc, char** argv) {
    using namespace won::game_mesh;
    if (argc == 4) return probeRetailServer(std::atoi(argv[1]), argv[2], argv[3]);
    if (!std::getenv("T2LAUNCH_WON_ENDPOINTS")) {
        std::puts("Run this probe through tests/mesh_game_admission_test.py");
        return 77;
    }

    const char* gamePort = std::getenv("TORCH_MESH_TEST_PORT");
    assert(gamePort);
    const int requestedPort = std::atoi(gamePort);
    assert(requestedPort > 0 && requestedPort <= 65535);
    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    assert(udp >= 0);
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_port = htons(static_cast<uint16_t>(requestedPort));
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(udp, reinterpret_cast<sockaddr*>(&local), sizeof local) == 0);
    socklen_t length = sizeof local;
    assert(getsockname(udp, reinterpret_cast<sockaddr*>(&local), &length) == 0);
    const uint16_t port = ntohs(local.sin_port);
    close(udp);
    const std::string address = "127.0.0.1:" + std::to_string(port);

    ScriptEngine script;
    assert(script.init());
    auto* ts = script.ts();
    Timer timer;
    Game clientGame;
    NetworkManager network;
    auto& engine = Engine::instance();
    engine.tim = &timer;
    engine.scr = &script;
    engine.net = &network;
    engine.g = &clientGame;

    ts->execute(
        "function GameConnection::onConnect(%client) { $admitted = %client; }"
        "function GameConnection::onDrop(%client,%reason) { $dropped = %client; }"
        "function onConnectRequestRejected(%reason) { $joinRejected = %reason; }"
        "function onConnectionToServerLost(%reason) { $rejected = %reason; }"
        "function serverCmdWatchOnly(%client,%name) { $watchCount = $watchCount + 1; }");
    ts->setGlobal("$Host::MaxPlayers", VMValue(16));
    ts->callFunction("setNetPort", {VMValue((int)port)});
    ts->callFunction("allowConnections", {VMValue(1)});

    auto pump = [&](Connection* observer, const std::function<bool()>& done,
                    std::chrono::seconds timeout = std::chrono::seconds(5)) {
        const auto stopAt = std::chrono::steady_clock::now() + timeout;
        while (!done() && std::chrono::steady_clock::now() < stopAt) {
            if (observer) observer->update();
            const double now = Timer::now();
            netInterfaceProcess(now);
            serverNetProcess(now);
            clientNetProcess(now);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return done();
    };
    auto admitted = [&] { return !ts->getGlobal("$admitted").toString().empty(); };
    auto admittedObject = [&] {
        return script.findObject(ts->getGlobal("$admitted").toString().c_str());
    };
    std::string peer, key;
    assert(splitIdentity(won::WonRuntime::instance().meshIdentityPublic(), peer, key));
    auto inventory = [&](const std::string& owner) {
        network.setMeshServerOwners({{address, owner}});
    };
    auto assertMeshFields = [&] {
        const auto* obj = admittedObject();
        assert(obj && obj->fields.at("meshPeerId").toString() == peer);
        assert(obj->fields.at("meshKeyFingerprint").toString().size() == 64);
    };

    // Normal game startup has already advanced the timer before opening
    // joins. The observer treats transport sequence zero as no handshake.
    (void)Timer::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    unsetenv("TORCH_SERVER_MESH_AUTH");
    {
        Connection observer;
        assert(observer.connect("127.0.0.1", port));
        assert(pump(&observer, [&] { return admitted() && observer.state() >= Connection::Connected; }));
        assert(admittedObject()->fields.find("meshPeerId") == admittedObject()->fields.end());
        observer.disconnect();
        assert(pump(&observer, [&] { return !admittedObject(); }));
    }

    setenv("TORCH_SERVER_MESH_AUTH", "1", 1);
    ts->setGlobal("$admitted", VMValue(""));
    {
        Connection observer;
        auto wrong = peer;
        wrong.back() = wrong.back() == '1' ? '2' : '1';
        bool rejected = false;
        observer.setConnectCallback([&](bool ok) {
            if (ok) observer.sendCommandPacket("WatchOnly ImaWatcher");
            else rejected = true;
        });
        assert(observer.connect("127.0.0.1", port, wrong));
        assert(pump(&observer, [&] { return rejected; }));
        assert(!admitted());
        assert(ts->getGlobal("$watchCount").toInt() == 0);
    }
    {
        Connection observer;
        assert(observer.connect("127.0.0.1", port, peer));
        assert(pump(&observer, admitted));
        assertMeshFields();
        assert(pump(&observer, [&] { return ts->getGlobal("$watchCount").toInt() == 1; }));
        observer.disconnect();
        assert(pump(&observer, [&] { return !admittedObject(); }));
    }

    ts->setGlobal("$admitted", VMValue(""));
    assert(pump(nullptr, [&] {
        const auto owners = won::WonRuntime::instance().meshServerOwners();
        const auto found = owners.find(address);
        return found != owners.end() && found->second == peer;
    }));
    for (const auto& stale : {std::string(), peer + "stale"}) {
        ts->setGlobal("$joinRejected", VMValue(""));
        inventory(stale);
        ts->callFunction("connect", {VMValue(address), VMValue(""), VMValue("Tester")});
        assert(ts->getGlobal("$joinRejected").toString().find("ambiguous") != std::string::npos);
        assert(!admitted());
    }
    inventory(peer);
    DemoParser parser;
    gLocalClientStarted = [&](GameConnection& conn) {
        parser.beginLiveStream(conn.getConnectSequence());
        conn.onServerPacket = [&](const std::vector<uint8_t>& packet) {
            const auto data = parser.parsePacket(packet.data(), packet.size(), -1);
            for (const auto& event : data.events) {
                if (!event.arguments.empty() &&
                    (event.arguments.front() == Challenge || event.arguments.front() == Admitted))
                    clientGame.dispatchClientCommand(event.rawArguments, event.taggedArguments);
            }
        };
    };
    ts->callFunction("connect", {VMValue(address), VMValue(""), VMValue("Tester")});
    assert(pump(nullptr, admitted));
    assertMeshFields();
    ts->execute("ServerConnection.delete();");
    assert(pump(nullptr, [&] { return !admittedObject(); }));

    // A transport connection that never answers must never reach onConnect
    // or call onDrop as an admitted player when the proof expires.
    ts->setGlobal("$admitted", VMValue(""));
    ts->setGlobal("$dropped", VMValue(""));
    ts->setGlobal("$rejected", VMValue(""));
    gLocalClientStarted = {};
    ts->callFunction("connect", {VMValue(address), VMValue(""), VMValue("NoProof")});
    assert(pump(nullptr, [&] { return !ts->getGlobal("$rejected").toString().empty(); },
                std::chrono::seconds(20)));
    assert(ts->getGlobal("$rejected").toString() == "Mesh identity challenge expired");
    assert(!admitted() && ts->getGlobal("$dropped").toString().empty());

    unsetenv("TORCH_SERVER_MESH_AUTH");
    gLocalClientStarted = {};
    netInterfaceShutdown();
    engine.g = nullptr;
    engine.net = nullptr;
    engine.scr = nullptr;
    engine.tim = nullptr;
    std::puts("PASS: legacy join, wrong mesh owner, Torch observer and player mesh admission, stale and ambiguous cached pins, unanswered proof expiry");
}
