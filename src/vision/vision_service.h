#pragma once
// The engine side of Vision: owns the HTTP/SSE host, builds the telemetry Frame
// from the running game (live client, observer connection or demo playback),
// serves the loaded mission's map files, and holds the state of the in-window
// view. Options (hook.vision.*): enable, port, bind_all, view = off|web|canvas,
// web_root.
#include "vision/vision_feed.h"
#include "vision/vision_host.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <mutex>
#include <string>
#include <vector>

class Game;

namespace Vision {

// The map files a mission page asks for, built on the game thread so the host
// thread only copies strings.
struct MapAssets {
    std::string map;            // lowercase key
    std::string infoJson, terrainBin, objectsJson, interiorsBin, knowledgeJson;
};

class Service {
public:
    static Service& instance();

    // Per frame, on the game thread. Starts/stops the host to match the options
    // and publishes a state about 10 times a second.
    void update(Game& game, double now);
    // Server commands as the client receives them (Game's command tap).
    void onCommand(const std::vector<std::string>& raw);
    void shutdown();

    // Options as currently set.
    bool enabled() const;
    std::string view() const;     // off (game) | canvas (Vision on the local display)
    void setEnabled(bool on);
    void setView(const std::string& view);

    bool running() const { return host && host->running(); }
    std::string url() const;
    size_t clients() const { return host ? host->clientCount() : 0; }
    std::string lastError() const { return error; }
    bool hasWebRoot() const { return !activeRoot.empty(); }
    const std::string& webRoot() const { return activeRoot; }
    // The frame the page and the canvas both show.
    const Frame& frame() const { return current; }
    bool hasFrame() const { return haveFrame; }
    const std::vector<Event>& recentEvents() const { return eventLog; }
    const std::vector<Chat>& recentChat() const { return chatLog; }
    // Mission files for the native view.
    const MapAssets* assets() const { return haveAssets ? &mapAssets : nullptr; }
    // The mission's authored objects (game thread only).
    const std::vector<MapObject>& mapObjects() const { return missionObjects; }

    // The web player: /play streams the game canvas (GL command stream) to a browser.
    std::string playUrl(bool control = false) const;
    std::string playMode() const;     // off | view | control
    size_t playClients() const;
    std::string playToken() const { return activeToken; }

    // Directory holding index.html: hook.vision.web_root, else assets/vision/web
    // next to the executable, in its parent directories (build tree) or the cwd.
    static std::string locateWebRoot(const std::string& configured);

private:
    Service();
    ~Service();
    void startHost();
    void stopHost();
    bool collect(Game& game, Frame& f);
    void buildAssets(Game& game, const std::string& mission);
    void publishFrame(double now, bool forceHello);

    void handlePlayInput(uint64_t id, const std::string& message);
    void sendPlayState(bool force);
    std::string activeToken, configuredToken, configuredRoot, activeMode;
    uint64_t controller = 0;
    mutable std::mutex playMutex;
    std::set<uint64_t> playIds;
    std::string lastPlayState;
    std::atomic<bool> forcePlayState{false};
    std::unique_ptr<Host> host;
    std::string activeRoot;
    std::string error;
    uint16_t activePort = 0;
    bool activeBindAll = false;
    bool started = false;
    bool failed = false;

    Frame current;
    bool haveFrame = false;
    Messages messages;
    std::vector<Event> eventLog;     // newest last, capped
    std::vector<Chat> chatLog;
    double lastTick = 0, lastHello = 0;
    std::string publishedBoot, publishedMap;
    std::string sessionKey;          // what the current boot belongs to
    int sessionCounter = 0;

    std::vector<MapObject> missionObjects;
    std::mutex assetMutex;
    MapAssets mapAssets;
    bool haveAssets = false;
    std::string assetsFor;           // mission the assets were built for
};

} // namespace Vision
