#include "won/won_master.h"

#include "won/hash.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <curl/curl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <set>
#include <sys/socket.h>
#include <unistd.h>

namespace won {

const char* const kTribesNextMasterUrl = "http://master.tribesnext.com";

// ---------------- addresses ----------------

std::string ServerAddress::toString() const {
    char buf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, ip, buf, sizeof buf);
    return std::string(buf) + ":" + std::to_string(port);
}

bool ServerAddress::parse(const std::string& hostPort, ServerAddress& out) {
    size_t colon = hostPort.rfind(':');
    if (colon == std::string::npos) return false;
    in_addr a{};
    if (inet_pton(AF_INET, hostPort.substr(0, colon).c_str(), &a) != 1) return false;
    const std::string portText = hostPort.substr(colon + 1);
    if (portText.empty() || portText.find_first_not_of("0123456789") != std::string::npos || portText.size() > 5)
        return false;
    int port = atoi(portText.c_str());
    if (port < 1 || port > 65535) return false;
    memcpy(out.ip, &a, 4);
    out.port = (uint16_t)port;
    return true;
}

// secrets.randbelow(0xffff): session and key numbers in a master handshake.
static uint32_t random16() {
    Bytes b = randomBytes(2);
    return (uint32_t)((b[0] | (b[1] << 8)) % 0xffff);
}

static std::string lowerAscii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

// ---------------- packet formats ----------------

GameInfo parseGameInfo(const Bytes& data) {
    Reader r(data);
    r.take(6);
    GameInfo i;
    i.gameType = r.torqueString();
    i.missionType = r.torqueString();
    if (r.remaining() % 4 == 2) {  // Loki #25034 server: player count first, 16-bit CPU speed
        i.playerCount = r.u8();
        i.maxPlayers = r.u8();
        i.regions = r.u32();
        i.version = r.u32();
        i.infoFlags = r.u8();
        i.numBots = r.u8();
        i.cpuSpeed = r.u16();
    } else {
        i.maxPlayers = r.u8();
        i.regions = r.u32();
        i.version = r.u32();
        i.infoFlags = r.u8();
        i.numBots = r.u8();
        i.cpuSpeed = r.u32();
        i.playerCount = r.u8();
    }
    for (uint32_t n = 0; n < i.playerCount; ++n) i.players.push_back(r.u32());
    if (!r.atEnd()) throw WonError("Trailing bytes in game-info response");
    return i;
}

Bytes encodeGameInfo(uint32_t session, uint32_t key, const GameInfo& i, bool loki) {
    Bytes b;
    put8(b, 12);
    put8(b, 0);
    putLE16(b, session);
    putLE16(b, key);
    putTorqueString(b, i.gameType);
    putTorqueString(b, i.missionType);
    if (loki) {
        put8(b, i.playerCount); put8(b, i.maxPlayers); putLE32(b, i.regions); putLE32(b, i.version);
        put8(b, i.infoFlags); put8(b, i.numBots); putLE16(b, i.cpuSpeed);
    } else {
        put8(b, i.maxPlayers); putLE32(b, i.regions); putLE32(b, i.version);
        put8(b, i.infoFlags); put8(b, i.numBots); putLE32(b, i.cpuSpeed); put8(b, i.playerCount);
    }
    for (uint32_t p : i.players) putLE32(b, p);
    return b;
}

ListQuery parseListRequest(const Bytes& payload) {
    Reader r(payload);
    const uint32_t header = r.u8();
    ListQuery q;
    q.flags = r.u8();
    q.session = r.u16();
    q.key = r.u16();
    if (header != 6) throw WonError("Not a Torque master server-list request");
    q.packetIndex = r.u8();
    q.gameType = r.torqueString();
    q.missionType = r.torqueString();
    q.minPlayers = r.u8();
    q.maxPlayers = r.u8();
    q.regions = r.u32();
    q.version = r.u32();
    q.infoFlags = r.u8();
    q.maxBots = r.u8();
    q.minCpu = r.u16();
    const uint32_t buddies = r.u8();
    for (uint32_t i = 0; i < buddies; ++i) q.buddies.push_back(r.u32());
    if (!r.atEnd()) throw WonError("Trailing bytes in Torque master server-list request");
    return q;
}

Bytes encodeListRequest(const ListQuery& q) {
    Bytes b;
    put8(b, 6);
    put8(b, q.flags);
    putLE16(b, q.session);
    putLE16(b, q.key);
    put8(b, q.packetIndex);
    putTorqueString(b, q.gameType.empty() ? "any" : q.gameType);
    putTorqueString(b, q.missionType.empty() ? "any" : q.missionType);
    put8(b, q.minPlayers);
    put8(b, q.maxPlayers);
    putLE32(b, q.regions);
    putLE32(b, q.version);
    put8(b, q.infoFlags);
    put8(b, q.maxBots);
    putLE16(b, std::min<uint32_t>(q.minCpu, 0xffff));
    const size_t buddies = std::min<size_t>(q.buddies.size(), 255);
    put8(b, (uint32_t)buddies);
    for (size_t i = 0; i < buddies; ++i) putLE32(b, q.buddies[i]);
    return b;
}

// ---------------- sources ----------------

std::vector<MasterSource> parseMasterSources(const std::string& spec, const std::string& tribesnextUrl) {
    std::vector<MasterSource> out;
    size_t pos = 0;
    while (pos <= spec.size()) {
        size_t comma = spec.find(',', pos);
        std::string item = spec.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        pos = comma == std::string::npos ? spec.size() + 1 : comma + 1;
        auto trim = [](std::string s) {
            while (!s.empty() && isspace((unsigned char)s.front())) s.erase(s.begin());
            while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
            return s;
        };
        item = trim(item);
        if (item.empty()) continue;
        size_t eq = item.find('=');
        std::string kind = lowerAscii(trim(item.substr(0, eq)));
        std::string address = eq == std::string::npos ? "" : trim(item.substr(eq + 1));
        MasterSource s;
        if (kind == "lan") {
            s.kind = MasterSource::Kind::Lan;
        } else if (kind == "tribesnext") {
            s.kind = MasterSource::Kind::TribesNext;
            s.address = address.empty() ? tribesnextUrl : address;
            while (!s.address.empty() && s.address.back() == '/') s.address.pop_back();
            if (s.address.rfind("http://", 0) != 0 && s.address.rfind("https://", 0) != 0)
                throw WonError("TribesNext master source needs an http(s) URL: " + s.address);
        } else if (kind == "torque") {
            s.kind = MasterSource::Kind::Torque;
            ServerAddress probe;
            size_t colon = address.rfind(':');
            if (colon == std::string::npos || colon == 0 || address.substr(colon + 1).empty() ||
                address.substr(colon + 1).find_first_not_of("0123456789") != std::string::npos ||
                atoi(address.c_str() + colon + 1) < 1 || atoi(address.c_str() + colon + 1) > 65535)
                throw WonError("Expected host:port, got '" + address + "'");
            s.address = address;
        } else {
            throw WonError("Unknown master-server source kind: " + kind);
        }
        bool dup = false;
        for (const MasterSource& o : out) dup = dup || (o.kind == s.kind && o.address == s.address);
        if (!dup) out.push_back(s);
    }
    return out;
}

std::string formatMasterSources(const std::vector<MasterSource>& sources) {
    std::string out;
    for (const MasterSource& s : sources) {
        if (!out.empty()) out += ",";
        out += s.kind == MasterSource::Kind::Lan ? "lan" : s.kind == MasterSource::Kind::TribesNext ? "tribesnext" : "torque";
        if (!s.address.empty()) out += "=" + s.address;
    }
    return out;
}

// ---------------- HTTP ----------------

static size_t curlWrite(char* p, size_t size, size_t n, void* user) {
    std::string* out = (std::string*)user;
    if (out->size() + size * n > 1000000) return 0;
    out->append(p, size * n);
    return size * n;
}

HttpFetcher curlFetcher(int timeoutSeconds) {
    return [timeoutSeconds](const std::string& url) {
        CURL* curl = curl_easy_init();
        if (!curl) throw WonError("curl init failed");
        std::string body;
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "Tribes 2");
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, (long)timeoutSeconds);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, (long)timeoutSeconds);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWrite);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        CURLcode rc = curl_easy_perform(curl);
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_cleanup(curl);
        if (rc != CURLE_OK) throw WonError(std::string("HTTP request failed: ") + curl_easy_strerror(rc));
        if (status >= 400) throw WonError("HTTP status " + std::to_string(status));
        return body;
    };
}

static std::string percentEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '_' || c == '.' || c == '-' || c == '~') out += (char)c;
        else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

std::string tribesNextListPath(const ListQuery& q) {
    // The client's own default is lowercase "any"; TribesNext's filtered list only matches "Any".
    std::string game = q.gameType.empty() ? "Any" : q.gameType;
    std::string mission = q.missionType.empty() ? "Any" : q.missionType;
    if (lowerAscii(game) == "any") game = "Any";
    if (lowerAscii(mission) == "any") mission = "Any";
    // Torque's 0x80 flag asks for exact build matching; the HTTP list has no version
    // parameter, so the client's own local match applies after the merge.
    const uint32_t infoFlags = q.infoFlags & ~0x80u;
    const bool unfiltered = game == "Any" && mission == "Any" && q.minPlayers == 0 &&
                            (q.maxPlayers == 0 || q.maxPlayers == 100 || q.maxPlayers == 255) &&
                            (q.maxBots == 0 || q.maxBots == 16 || q.maxBots == 255) &&
                            (q.regions == 0 || q.regions == 0xffffffffu) && q.minCpu == 0 && infoFlags == 0 &&
                            q.buddies.empty();
    if (unfiltered) return "/list";
    std::string flags = std::to_string(infoFlags);
    for (uint32_t b : q.buddies) flags += " " + std::to_string(b);
    return "/list/" + percentEncode(game) + "/" + percentEncode(mission) + "/" + std::to_string(q.minPlayers) + "/" +
           std::to_string(q.maxPlayers) + "/" + std::to_string(q.maxBots) + "/" + percentEncode(flags);
}

std::vector<ServerAddress> parseServerLines(const std::string& text) {
    std::vector<ServerAddress> out;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = nl == std::string::npos ? text.size() : nl + 1;
        while (!line.empty() && isspace((unsigned char)line.back())) line.pop_back();
        while (!line.empty() && isspace((unsigned char)line.front())) line.erase(line.begin());
        ServerAddress a;
        if (ServerAddress::parse(line, a)) out.push_back(a);
    }
    return out;
}

void parseTribesNextTypes(const std::string& text, std::vector<std::string>& games,
                          std::vector<std::string>& missions) {
    std::set<std::string> g, m;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = nl == std::string::npos ? text.size() : nl + 1;
        size_t a = line.find_first_not_of(" \t\r");
        if (a == std::string::npos) continue;
        size_t sp = line.find_first_of(" \t", a);
        if (sp == std::string::npos) continue;
        std::string kind = line.substr(a, sp - a);
        size_t b = line.find_first_not_of(" \t", sp);
        if (b == std::string::npos) continue;
        std::string name = line.substr(b);
        while (!name.empty() && isspace((unsigned char)name.back())) name.pop_back();
        if (kind == "0") g.insert(name);
        else if (kind == "1") m.insert(name);
    }
    games.assign(g.begin(), g.end());
    missions.assign(m.begin(), m.end());
}

bool isLocalAddress(const std::string& ip) {
    in_addr a{};
    if (inet_pton(AF_INET, ip.c_str(), &a) != 1) return true;
    const uint32_t v = ntohl(a.s_addr);
    auto in = [&](uint32_t net, int bits) { return (v >> (32 - bits)) == (net >> (32 - bits)); };
    return v == 0 || in(0x7f000000, 8) || in(0xa9fe0000, 16) || in(0x0a000000, 8) || in(0xac100000, 12) ||
           in(0xc0a80000, 16) || in(0x64400000, 10);
}

std::string tribesNextHeartbeatPath(const std::string& ip, int port) {
    return isLocalAddress(ip) ? "/add/" + std::to_string(port) : "/add/" + std::to_string(port) + "/" + percentEncode(ip);
}

// ---------------- Torque master UDP client ----------------

static std::vector<Bytes> torqueExchange(const std::string& address, const Bytes& request, uint8_t replyType,
                                         int timeoutMs) {
    size_t colon = address.rfind(':');
    if (colon == std::string::npos) throw WonError("Expected host:port");
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(address.substr(0, colon).c_str(), address.substr(colon + 1).c_str(), &hints, &res) != 0 || !res)
        throw WonError("cannot resolve " + address);
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0 || ::connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        freeaddrinfo(res);
        if (fd >= 0) ::close(fd);
        throw WonError("cannot reach " + address);
    }
    freeaddrinfo(res);
    ::send(fd, request.data(), request.size(), 0);
    std::map<uint32_t, Bytes> pages;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    std::vector<Bytes> single;
    for (;;) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) break;
        pollfd p{fd, POLLIN, 0};
        if (poll(&p, 1, (int)std::max<long>(left, 50)) <= 0) break;
        uint8_t buf[kTorqueMasterPacketMax + 64];
        ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        if (n < 6) continue;
        Bytes data(buf, buf + n);
        if (data[0] != replyType || memcmp(&data[2], &request[2], 4) != 0) continue;
        if (replyType != 8) {
            single.push_back(data);
            break;
        }
        if (n < 8) continue;
        pages[data[6]] = data;
        if (data[7] && pages.size() >= data[7]) break;
    }
    ::close(fd);
    if (replyType != 8) return single;
    std::vector<Bytes> out;
    for (auto& kv : pages) out.push_back(kv.second);
    return out;
}

std::vector<ServerAddress> torqueMasterServers(const ListQuery& q, const std::string& address, int timeoutMs) {
    ListQuery req = q;
    req.session = random16();
    req.key = random16();
    req.packetIndex = 0xff;
    req.version = 0;  // let the client apply its own build match
    req.infoFlags = q.infoFlags & ~0x80u;
    std::vector<ServerAddress> out;
    for (const Bytes& reply : torqueExchange(address, encodeListRequest(req), 8, timeoutMs)) {
        const size_t count = getLE16(reply, 8);
        for (size_t off = 10; off + 6 <= reply.size() && off < 10 + count * 6; off += 6) {
            ServerAddress a;
            memcpy(a.ip, &reply[off], 4);
            a.port = (uint16_t)getLE16(reply, off + 4);
            out.push_back(a);
        }
    }
    return out;
}

void torqueMasterTypes(const std::string& address, std::vector<std::string>& games,
                       std::vector<std::string>& missions, int timeoutMs) {
    Bytes req;
    put8(req, 2);
    put8(req, 0);
    putLE16(req, (uint32_t)random16());
    putLE16(req, (uint32_t)random16());
    auto replies = torqueExchange(address, req, 4, timeoutMs);
    games.clear();
    missions.clear();
    if (replies.empty()) return;
    Reader r(replies[0]);
    r.take(6);
    for (uint32_t n = r.u8(), i = 0; i < n; ++i) games.push_back(r.torqueString());
    for (uint32_t n = r.u8(), i = 0; i < n; ++i) missions.push_back(r.torqueString());
}

// ---------------- MasterService ----------------

MasterService::MasterService(HttpFetcher fetcher) : fetch_(std::move(fetcher)) {}

void MasterService::setSources(std::vector<MasterSource> sources) {
    std::lock_guard<std::mutex> lock(mu_);
    sources_ = std::move(sources);
}

std::vector<MasterSource> MasterService::sources() const {
    std::lock_guard<std::mutex> lock(mu_);
    return sources_;
}

void MasterService::expireLocked() {
    const auto now = std::chrono::steady_clock::now();
    for (auto it = servers_.begin(); it != servers_.end();) {
        if (now - it->second.last > std::chrono::seconds(timeoutSeconds_)) {
            sessions_.erase(it->first);
            it = servers_.erase(it);
        } else {
            ++it;
        }
    }
}

std::vector<MasterService::LiveServer> MasterService::liveServers() {
    std::lock_guard<std::mutex> lock(mu_);
    expireLocked();
    std::vector<LiveServer> out;
    const auto now = std::chrono::steady_clock::now();
    for (const auto& kv : servers_)
        out.push_back({kv.first, kv.second.info, std::chrono::duration<double>(now - kv.second.last).count()});
    return out;
}

std::vector<ServerAddress> MasterService::localServers(const ListQuery& q) {
    std::vector<ServerAddress> out;
    std::lock_guard<std::mutex> lock(mu_);
    expireLocked();
    const uint32_t infoFlags = q.infoFlags & ~0x80u;
    for (const auto& kv : servers_) {
        const GameInfo& i = kv.second.info;
        if (!q.gameType.empty()) {
            const std::string g = lowerAscii(q.gameType);
            if (g != "any" && g != lowerAscii(i.gameType)) continue;
        }
        if (!q.missionType.empty()) {
            const std::string m = lowerAscii(q.missionType);
            if (m != "any" && m != lowerAscii(i.missionType)) continue;
        }
        if (i.playerCount < q.minPlayers) continue;
        if (q.maxPlayers != 0 && q.maxPlayers != 100 && i.playerCount > q.maxPlayers) continue;
        if (q.maxBots && i.numBots > q.maxBots) continue;
        if (q.regions && !(i.regions & q.regions)) continue;
        if (infoFlags && (i.infoFlags & infoFlags) != infoFlags) continue;
        if (q.minCpu && i.cpuSpeed < q.minCpu) continue;
        if (!q.buddies.empty()) {
            bool any = false;
            for (uint32_t b : q.buddies) any = any || std::find(i.players.begin(), i.players.end(), b) != i.players.end();
            if (!any) continue;
        }
        out.push_back(kv.first);
    }
    return out;
}

std::vector<ServerAddress> MasterService::list(const ListQuery& q) {
    std::vector<ServerAddress> results;
    for (const MasterSource& s : sources()) {
        try {
            if (s.kind == MasterSource::Kind::Lan) {
                for (auto& a : localServers(q)) results.push_back(a);
            } else if (s.kind == MasterSource::Kind::TribesNext) {
                for (auto& a : parseServerLines(fetch_(s.address + tribesNextListPath(q)))) results.push_back(a);
            } else {
                for (auto& a : torqueMasterServers(q, s.address)) results.push_back(a);
            }
        } catch (const WonError&) {
            // An unreachable upstream just contributes nothing.
        }
    }
    std::vector<ServerAddress> unique;
    std::set<ServerAddress> seen;
    for (auto& a : results)
        if (seen.insert(a).second) unique.push_back(a);
    return unique;
}

void MasterService::gameTypes(std::vector<std::string>& games, std::vector<std::string>& missions) {
    std::set<std::string> g, m;
    for (const MasterSource& s : sources()) {
        std::vector<std::string> sg, sm;
        try {
            if (s.kind == MasterSource::Kind::Lan) {
                for (auto& live : liveServers()) {
                    sg.push_back(live.info.gameType);
                    sm.push_back(live.info.missionType);
                }
            } else if (s.kind == MasterSource::Kind::TribesNext) {
                parseTribesNextTypes(fetch_(s.address + "/listtypes"), sg, sm);
            } else {
                torqueMasterTypes(s.address, sg, sm);
            }
        } catch (const WonError&) {
            continue;
        }
        for (auto& v : sg) if (!v.empty()) g.insert(v);
        for (auto& v : sm) if (!v.empty()) m.insert(v);
    }
    games.assign(g.begin(), g.end());
    missions.assign(m.begin(), m.end());
}

void MasterService::logEvent(const char* name, const std::string& peer, int64_t count) {
    if (!log_) return;
    Json ev = Json::object();
    ev.set("peer", peer);
    if (count >= 0) ev.set("count", count);
    log_->event(name, ev);
}

std::vector<Bytes> MasterService::handleDatagram(const Bytes& data, const std::string& peerIp, int peerPort) {
    std::vector<Bytes> replies;
    if (data.size() < 6) return replies;
    const uint32_t type = data[0];
    uint32_t session = getLE16(data, 2), key = getLE16(data, 4);
    ServerAddress peer;
    if (!ServerAddress::parse(peerIp + ":" + std::to_string(peerPort), peer)) return replies;
    try {
        if (type == 22) {  // game heartbeat
            logEvent("master_heartbeat", peerIp + ":" + std::to_string(peerPort));
            {
                std::lock_guard<std::mutex> lock(mu_);
                auto& e = servers_[peer];
                e.last = std::chrono::steady_clock::now();
                session = (uint32_t)random16();
                key = (uint32_t)random16();
                sessions_[peer] = {session, key, e.last};
            }
            Bytes r;
            put8(r, 10); put8(r, 0); putLE16(r, session); putLE16(r, key);
            replies.push_back(r);
        } else if (type == 12) {  // game info response
            std::vector<std::string> publishTo;
            {
                std::lock_guard<std::mutex> lock(mu_);
                auto it = sessions_.find(peer);
                if (it == sessions_.end() || it->second.session != session || it->second.key != key ||
                    std::chrono::steady_clock::now() - it->second.at > std::chrono::seconds(30))
                    return replies;
            }
            GameInfo info = parseGameInfo(data);
            logEvent("master_game_info", peerIp + ":" + std::to_string(peerPort));
            {
                std::lock_guard<std::mutex> lock(mu_);
                auto& e = servers_[peer];
                e.info = info;
                e.last = std::chrono::steady_clock::now();
                sessions_.erase(peer);
                for (const MasterSource& s : sources_)
                    if (s.kind == MasterSource::Kind::TribesNext)
                        publishTo.push_back(s.address + tribesNextHeartbeatPath(peerIp, peerPort));
            }
            // Publishing is an HTTP round trip; keep it off the datagram thread.
            std::lock_guard<std::mutex> lock(mu_);
            for (auto it = publishes_.begin(); it != publishes_.end();) {
                if (it->wait_for(std::chrono::seconds(0)) == std::future_status::ready) it = publishes_.erase(it);
                else ++it;
            }
            for (const std::string& url : publishTo)
                publishes_.push_back(std::async(std::launch::async, [fetch = fetch_, url] {
                    try { fetch(url); } catch (const WonError&) {}
                }));
        } else if (type == 6) {  // server-list request
            ListQuery q = parseListRequest(data);
            std::vector<ServerAddress> servers = list(q);
            logEvent("master_server_list", peerIp + ":" + std::to_string(peerPort), (int64_t)servers.size());
            size_t packets = std::max<size_t>(1, (servers.size() + kTorqueMasterMaxServers - 1) / kTorqueMasterMaxServers);
            if (packets > 254) {
                servers.resize(254 * kTorqueMasterMaxServers);
                packets = 254;
            }
            for (size_t i = 0; i < packets; ++i) {
                const size_t begin = i * kTorqueMasterMaxServers;
                const size_t end = std::min(servers.size(), begin + kTorqueMasterMaxServers);
                Bytes r;
                put8(r, 8); put8(r, 0); putLE16(r, session); putLE16(r, key);
                put8(r, (uint32_t)i); put8(r, (uint32_t)packets);
                putLE16(r, (uint32_t)(end > begin ? end - begin : 0));
                for (size_t k = begin; k < end; ++k) {
                    r.insert(r.end(), servers[k].ip, servers[k].ip + 4);
                    putLE16(r, servers[k].port);
                }
                replies.push_back(r);
            }
        } else if (type == 2) {  // game-type request
            std::vector<std::string> games, missions;
            gameTypes(games, missions);
            logEvent("master_game_types", peerIp + ":" + std::to_string(peerPort), (int64_t)games.size());
            if (games.size() > 255) games.resize(255);
            if (missions.size() > 255) missions.resize(255);
            Bytes r;
            put8(r, 4); put8(r, 0); putLE16(r, session); putLE16(r, key);
            put8(r, (uint32_t)games.size());
            for (auto& g : games) putTorqueString(r, g);
            put8(r, (uint32_t)missions.size());
            for (auto& m : missions) putTorqueString(r, m);
            replies.push_back(r);
        } else if (type == 24) {  // master info request
            Bytes r;
            put8(r, 26); put8(r, 0); putLE16(r, session); putLE16(r, key);
            putTorqueString(r, "TribesNext / Torch Master");
            putTorqueString(r, "0");
            putLE16(r, (uint32_t)std::min<size_t>(list(ListQuery{}).size(), 0xffff));
            replies.push_back(r);
        }
    } catch (const WonError&) {
        // Malformed packets are dropped.
    }
    return replies;
}

bool MasterService::start(const std::string& host, int port) {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { error_ = "socket failed"; return false; }
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host.c_str(), &a.sin_addr) != 1 || ::bind(fd, (sockaddr*)&a, sizeof a) != 0) {
        error_ = std::string("cannot bind UDP ") + host + ":" + std::to_string(port) + ": " + strerror(errno);
        ::close(fd);
        return false;
    }
    socklen_t len = sizeof a;
    getsockname(fd, (sockaddr*)&a, &len);
    port_ = ntohs(a.sin_port);
    fd_ = fd;
    stopping_ = false;
    thread_ = std::thread([this] {
        while (!stopping_) {
            pollfd p{fd_, POLLIN, 0};
            if (poll(&p, 1, 100) <= 0) continue;
            uint8_t buf[2048];
            sockaddr_in from{};
            socklen_t fl = sizeof from;
            ssize_t n = ::recvfrom(fd_, buf, sizeof buf, 0, (sockaddr*)&from, &fl);
            if (n <= 0) continue;
            char ip[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
            for (const Bytes& r : handleDatagram(Bytes(buf, buf + n), ip, ntohs(from.sin_port)))
                ::sendto(fd_, r.data(), r.size(), 0, (sockaddr*)&from, fl);
        }
    });
    return true;
}

void MasterService::waitForPublishes() {
    std::vector<std::future<void>> pending;
    {
        std::lock_guard<std::mutex> lock(mu_);
        pending.swap(publishes_);
    }
    for (auto& f : pending) f.wait();
}

void MasterService::stop() {
    waitForPublishes();
    if (fd_ < 0) return;
    stopping_ = true;
    if (thread_.joinable()) thread_.join();
    ::close(fd_);
    fd_ = -1;
}

}  // namespace won
