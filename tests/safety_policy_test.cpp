#include "fs/path_policy.h"
#include "net/master_query.h"
#include "net/network.h"
#include "net/observer_score_hud.h"
#include "net/observer_replay_control.h"
#include "game/mission_parser.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>

static bool check(bool value, const char* expression) {
    if (!value) std::cerr << "failed: " << expression << "\n";
    return value;
}

#define CHECK(expr) if (!check((expr), #expr)) return 1

int main() {
    CHECK(TorchPath::isSafeLogicalPath("missions/RiverDance.mis"));
    CHECK(TorchPath::isSafeLogicalPath("textures/gui/button.png"));
    CHECK(!TorchPath::isSafeLogicalPath("/etc/passwd"));
    CHECK(!TorchPath::isSafeLogicalPath("../outside.cs"));
    CHECK(!TorchPath::isSafeLogicalPath("missions/../outside.mis"));
    CHECK(!TorchPath::isSafeLogicalPath("missions\\outside.mis"));
    CHECK(!TorchPath::isSafeLogicalPath("./mission.mis"));
    std::string safeOutput;
    CHECK(TorchPath::safeOutputPath("/tmp", "preview_RiverDance.png", safeOutput));
    CHECK(safeOutput == "/tmp/preview_RiverDance.png");
    CHECK(!TorchPath::safeOutputPath("/tmp", "../outside.png", safeOutput));
    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / "torch-safety-test";
    const std::filesystem::path tempOutside = std::filesystem::temp_directory_path() / "torch-safety-outside";
    std::filesystem::remove_all(tempRoot);
    std::filesystem::remove_all(tempOutside);
    std::filesystem::create_directories(tempRoot);
    std::filesystem::create_directories(tempOutside);
    std::ofstream(tempOutside / "secret.cs") << "secret";
    std::filesystem::create_symlink(tempOutside / "secret.cs", tempRoot / "link.cs");
    CHECK(TorchPath::staysWithinRoot(tempRoot.c_str(), (tempRoot / "link.cs").c_str()) == false);
    CHECK(TorchPath::staysWithinRoot(tempRoot.c_str(), (tempRoot / "inside.cs").c_str()));
    std::ofstream(tempRoot / "not-a-directory") << "x";
    CHECK(!TorchPath::safeOutputPath((tempRoot / "not-a-directory").c_str(), "out.txt", safeOutput));
    std::filesystem::remove_all(tempRoot);
    std::filesystem::remove_all(tempOutside);

    std::string host;
    uint16_t port = 0;
    CHECK(TorchMaster::parseAddressLine("  127.0.0.1:28000\r\n", host, port));
    CHECK(host == "127.0.0.1" && port == 28000);
    CHECK(!TorchMaster::parseAddressLine("127.0.0.1", host, port));
    CHECK(!TorchMaster::parseAddressLine("127.0.0.1:0", host, port));
    CHECK(!TorchMaster::parseAddressLine("127.0.0.1:70000", host, port));
    CHECK(!TorchMaster::parseAddressLine("../evil:28000", host, port));
    CHECK(!TorchMaster::parseAddressLine("host/name:28000", host, port));

    CHECK(isObserverSetupCommand({"setPlayerTeam", "0"}));
    CHECK(isObserverSetupCommand({"ScopeCommanderMap", "1"}));
    CHECK(isObserverSetupCommand({"WatchOnly", "ImaWatcher"}));
    CHECK(!isObserverSetupCommand({"setPlayerTeam", "1"}));
    CHECK(!isObserverSetupCommand({"WatchOnly", "ImaWatcher", "extra"}));
    CHECK(ObserverScoreHud::allows(true, "ShowHud", "scoreScreen"));
    CHECK(ObserverScoreHud::allows(true, "HideHud", "scoreScreen"));
    CHECK(!ObserverScoreHud::allows(false, "ShowHud", "scoreScreen"));
    CHECK(!ObserverScoreHud::allows(true, "ShowHud", "inventoryScreen"));
    CHECK(!ObserverScoreHud::allows(true, "HideHud", "vehicleHud"));
    CHECK(!ObserverScoreHud::allows(true, "ShowHud", "scoreScreenExtra"));
    CHECK(!ObserverScoreHud::allows(true, "Vote", "scoreScreen"));
    CHECK(ObserverReplayControl::allows(true, "MessageSent", "!follow 0"));
    CHECK(ObserverReplayControl::allows(true, "messageSent", "!follow 107"));
    CHECK(ObserverReplayControl::allows(true, "MessageSent", "!follow 1023"));
    CHECK(ObserverReplayControl::allows(true, "MessageSent", "!free"));
    CHECK(ObserverReplayControl::allows(true, "MessageSent", "!players"));
    CHECK(!ObserverReplayControl::allows(false, "MessageSent", "!follow 107"));
    CHECK(!ObserverReplayControl::allows(true, "OtherCommand", "!free"));
    CHECK(!ObserverReplayControl::allows(true, "MessageSent", "!follow 1024"));
    CHECK(!ObserverReplayControl::allows(true, "MessageSent", "!follow 7 extra"));
    CHECK(!ObserverReplayControl::allows(true, "MessageSent", "!follow -1"));
    CHECK(!ObserverReplayControl::allows(true, "MessageSent", "ordinary chat"));

    const auto mission = parseMisFile(
        "new SimGroup(MissionGroup) { new StaticShape(TestShape) { position = \"1 2 3\"; }; };");
    CHECK(mission.size() == 2);
    CHECK(mission[1].className == "StaticShape");
    CHECK(parseMisFile(std::string(MisParseBudget::MaxContentBytes + 1, 'x')).empty());
    std::string oversizedMission = "new StaticShape(Test) { field = \"";
    oversizedMission.append(MisParseBudget::MaxValueBytes + 1, 'x');
    oversizedMission += "\"; };";
    CHECK(parseMisFile(oversizedMission).empty());
    return 0;
}
