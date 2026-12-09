#pragma once
// Vision host: torch serves the Shazbot Vision web page itself. A small HTTP/1.1
// server on its own thread offers
//   /                      the page's static files from Options::webRoot
//   /events                server-sent events: the Vision v1 telemetry messages
//   /sources               {"hello":[...],"messages":N}
//   /play-status           browser player availability and token requirement
//   /map/<name>/<what>     info.json, terrain.bin, objects.json, interiors.bin,
//                          knowledge.json, from the map provider the engine installs
// The hub keeps what a page that joins late needs (hellos, latest state per
// source, the last 200 chat lines), like Shazbot's aggregator. Messages go in
// through publish(), from any thread. The same feed drives the browser page and
// the in-game canvas view, so there is one data path.
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace Vision {

class Host {
public:
    struct Options {
        uint16_t port = 28998;     // 0 picks a free port (tests)
        bool loopbackOnly = true;  // false: also reachable from other machines
        std::string webRoot;       // directory with index.html and friends
        bool playEnabled = false;
        bool playTokenRequired = false;
    };
    // A WebSocket endpoint (RFC 6455) on the same port, for the GL stream player: the
    // page upgrades /ws/play, receives binary frames and sends input back. Cross-site
    // pages are refused (the Origin must be this host), then `authorize` sees the query
    // string (the access token). Callbacks run on the host thread, outside its lock.
    struct WebSocketHandler {
        std::function<bool(const std::string& query)> authorize;
        std::function<void(uint64_t id, const std::string& query)> onOpen;
        std::function<void(uint64_t id, const std::string& message, bool binary)> onMessage;
        std::function<void(uint64_t id)> onClose;
    };
    void setWebSocket(const std::string& path, WebSocketHandler handler);
    // Queue one message for a client (false when it is gone). Thread-safe.
    bool wsSend(uint64_t id, const std::string& payload, bool binary = true);
    // Flush already-queued complete messages, then send a WebSocket Close.
    bool wsClose(uint64_t id);
    size_t wsBacklog(uint64_t id) const;  // bytes queued and not yet written
    size_t wsClientCount() const;

    // Fills `body` and `mime` for /map/<map>/<what>; false answers 404.
    using MapProvider = std::function<bool(const std::string& map, const std::string& what,
                                           std::string& body, std::string& mime)>;

    Host();
    ~Host();
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    bool start(const Options& options, std::string* error = nullptr);
    void stop();
    bool running() const;
    uint16_t port() const;
    size_t clientCount() const;  // connected event streams

    void setMapProvider(MapProvider provider);

    // One telemetry message. `json` is the complete object text; src, id and
    // kind are repeated so the hub can key it. kind "state" is coalesced to
    // 20 Hz per source; "hello" and "chat" are remembered for late pages.
    void publish(const std::string& src, const std::string& id, const std::string& kind,
                 const std::string& json);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace Vision
