#pragma once
// Master-server service (wonemu.py handle_master_datagram :3606 and its
// source helpers): the Torque master UDP protocol, a table of heartbeating
// game servers ("lan"), the TribesNext HTTP list ("tribesnext") and a
// read-only Torque master proxy ("torque"), merged in order.
#include "won/won_traffic.h"
#include "won/won_wire.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace won {

constexpr size_t kTorqueMasterPacketMax = 1500;
constexpr size_t kTorqueMasterServerSize = 6;
constexpr size_t kTorqueMasterMaxServers = (kTorqueMasterPacketMax - 12) / kTorqueMasterServerSize;
extern const char* const kTribesNextMasterUrl;  // http://master.tribesnext.com

struct ServerAddress {
    uint8_t ip[4] = {0, 0, 0, 0};
    uint16_t port = 0;
    bool operator==(const ServerAddress& o) const { return port == o.port && memcmp(ip, o.ip, 4) == 0; }
    bool operator<(const ServerAddress& o) const {
        int c = memcmp(ip, o.ip, 4);
        return c != 0 ? c < 0 : port < o.port;
    }
    std::string toString() const;
    static bool parse(const std::string& hostPort, ServerAddress& out);  // dotted IPv4 only
};

// A game server's info response (type 12), see parse_game_info.
struct GameInfo {
    std::string gameType, missionType;
    uint32_t playerCount = 0, maxPlayers = 0, regions = 0, version = 0, infoFlags = 0, numBots = 0, cpuSpeed = 0;
    std::vector<uint32_t> players;
};
GameInfo parseGameInfo(const Bytes& data);
Bytes encodeGameInfo(uint32_t session, uint32_t key, const GameInfo& info, bool lokiLayout = false);

// A server-list request (type 6), see parse_torque_list_request.
struct ListQuery {
    uint32_t flags = 0, session = 0, key = 0, packetIndex = 0xff;
    std::string gameType, missionType;
    uint32_t minPlayers = 0, maxPlayers = 0, regions = 0, version = 0, infoFlags = 0, maxBots = 0, minCpu = 0;
    std::vector<uint32_t> buddies;
};
ListQuery parseListRequest(const Bytes& payload);
Bytes encodeListRequest(const ListQuery& q);

// ---- sources ----
struct MasterSource {
    enum class Kind { Lan, TribesNext, Torque } kind = Kind::Lan;
    std::string address;  // tribesnext: base URL; torque: host:port; lan: empty
};
// "kind[=address],..." (wonemu parse_master_sources). Throws WonError on a bad spec.
std::vector<MasterSource> parseMasterSources(const std::string& spec,
                                             const std::string& tribesnextUrl = kTribesNextMasterUrl);
std::string formatMasterSources(const std::vector<MasterSource>& sources);

// HTTP GET returning the body; throws WonError on failure. The default uses libcurl.
using HttpFetcher = std::function<std::string(const std::string& url)>;
HttpFetcher curlFetcher(int timeoutSeconds = 3);

// TribesNext helpers (tribesnext_servers / tribesnext_types / tribesnext_heartbeat_path).
std::string tribesNextListPath(const ListQuery& q);
std::vector<ServerAddress> parseServerLines(const std::string& text);
void parseTribesNextTypes(const std::string& text, std::vector<std::string>& gameTypes,
                          std::vector<std::string>& missionTypes);
std::string tribesNextHeartbeatPath(const std::string& ip, int port);
bool isLocalAddress(const std::string& ip);

class MasterService {
public:
    explicit MasterService(HttpFetcher fetcher = curlFetcher());
    // Where datagram events (heartbeats, info, list and game-type requests) are logged; may be null.
    void setLog(TrafficLog* log) { log_ = log; }
    ~MasterService() { stop(); }

    void setSources(std::vector<MasterSource> sources);
    std::vector<MasterSource> sources() const;

    // Binds UDP host:port (0 = ephemeral) and serves it on a thread.
    bool start(const std::string& host, int port);
    void stop();
    int port() const { return port_; }
    const std::string& error() const { return error_; }

    // One datagram in, the replies out (also used directly by tests).
    std::vector<Bytes> handleDatagram(const Bytes& data, const std::string& peerIp, int peerPort);

    // The merged server list for a query, and merged game/mission types.
    std::vector<ServerAddress> list(const ListQuery& q);
    void gameTypes(std::vector<std::string>& games, std::vector<std::string>& missions);
    // Servers heartbeating to this master (expired entries dropped).
    struct LiveServer {
        ServerAddress address;
        GameInfo info;
        double ageSeconds = 0;
    };
    std::vector<LiveServer> liveServers();
    void setHeartbeatTimeoutSeconds(int s) { timeoutSeconds_ = s; }
    // Blocks until in-flight TribesNext heartbeat publications finish (tests, shutdown).
    void waitForPublishes();

private:
    TrafficLog* log_ = nullptr;
    void logEvent(const char* name, const std::string& peer, int64_t count = -1);
    HttpFetcher fetch_;
    mutable std::mutex mu_;
    std::vector<MasterSource> sources_;
    struct Entry {
        GameInfo info;
        std::chrono::steady_clock::time_point last;
    };
    std::map<ServerAddress, Entry> servers_;
    struct Session {
        uint32_t session, key;
        std::chrono::steady_clock::time_point at;
    };
    std::map<ServerAddress, Session> sessions_;
    int timeoutSeconds_ = 180;
    std::vector<std::future<void>> publishes_;
    int fd_ = -1, port_ = 0;
    std::string error_;
    std::atomic<bool> stopping_{false};
    std::thread thread_;

    std::vector<ServerAddress> localServers(const ListQuery& q);
    void expireLocked();
};

// Torque master UDP client: ask another master (host:port) for its list/types.
std::vector<ServerAddress> torqueMasterServers(const ListQuery& q, const std::string& address,
                                               int timeoutMs = 2000);
void torqueMasterTypes(const std::string& address, std::vector<std::string>& games,
                       std::vector<std::string>& missions, int timeoutMs = 2000);

}  // namespace won
