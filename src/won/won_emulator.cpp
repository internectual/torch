#include "won/won_emulator.h"

#include "won/hash.h"
#include "won/tribesnext.h"
#include "won/won_json.h"
#include "won/won_dbproxy.h"
#include "won/won_irc.h"

#include <algorithm>
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace won {

static std::string sha256Hex(const std::string& text) { return hexEncode(sha256(toBytes(text))); }

// The address the directory hands out: the configured one, else the bind address, else (when
// listening on every interface) the address that routes outward.
static std::string resolveAdvertise(const std::string& bind, const std::string& advertise) {
    auto resolve = [](const std::string& host) {
        in_addr a{};
        if (inet_pton(AF_INET, host.c_str(), &a) == 1) return host;
        addrinfo hints{};
        hints.ai_family = AF_INET;
        addrinfo* res = nullptr;
        if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) throw WonError("cannot resolve " + host);
        char buf[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &((sockaddr_in*)res->ai_addr)->sin_addr, buf, sizeof buf);
        freeaddrinfo(res);
        return std::string(buf);
    };
    if (!advertise.empty()) return resolve(advertise);
    if (bind.empty() || bind == "0.0.0.0") {
        int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        std::string out = "127.0.0.1";
        if (fd >= 0) {
            sockaddr_in probe{};
            probe.sin_family = AF_INET;
            probe.sin_port = htons(9);
            inet_pton(AF_INET, "192.0.2.1", &probe.sin_addr);
            if (::connect(fd, (sockaddr*)&probe, sizeof probe) == 0) {
                sockaddr_in me{};
                socklen_t len = sizeof me;
                char buf[INET_ADDRSTRLEN];
                if (getsockname(fd, (sockaddr*)&me, &len) == 0) out = inet_ntop(AF_INET, &me.sin_addr, buf, sizeof buf);
            }
            ::close(fd);
        }
        return out;
    }
    return resolve(bind);
}

Emulator::Emulator(EmulatorConfig config) : config_(std::move(config)) {
    std::string db = config_.communityDb;
    if (db.empty()) db = config_.stateDir.empty() ? std::string(":memory:") : config_.stateDir + "/community.sqlite3";
    community_ = std::make_shared<CommunityStore>(db);
    community_->setPasswordIterations(config_.passwordIterations, config_.minVerifyIterations);
    irc_ = std::make_shared<IrcHub>();
    recoverySecret_ = randomBytes(32);
    robot_ = std::make_shared<RobotClient>(config_.robotBaseUrl, config_.robotTransport);
    // The backends: as given, or derived from the master sources with the default auth and IRC.
    backends_ = config_.backends.empty()
                    ? backendsFromMasterSources(parseMasterSources(config_.masterSources, config_.tribesnextMasterUrl),
                                                config_.tribesnextMasterUrl)
                    : config_.backends;
    if (config_.backends.empty() && config_.autoBackends) {
        // Only the native accounts unless a TribesNext store is configured.
        if (config_.tribesnextStoreDirs.empty()) backends_.erase(backends_.begin());
    }
}

void Emulator::requestStop() {
    {
        std::lock_guard<std::mutex> lock(stopMu_);
        stop_ = true;
    }
    stopCv_.notify_all();
}

void Emulator::waitForStop() {
    std::unique_lock<std::mutex> lock(stopMu_);
    stopCv_.wait(lock, [this] { return stop_; });
}

std::string Emulator::identityJson() const {
    Json j = Json::object();
    j.set("identity", "T2LAUNCH-WONEMU/1");
    Json ports = Json::object();
    // Read from the listeners, which know their port as soon as they bind (this can be asked
    // while start() is still finishing).
    ports.set("directory", directoryServer_.port());
    ports.set("auth", authServer_.port());
    ports.set("dbproxy", dbproxyServer_.port());
    ports.set("irc", ircServer_.port());
    ports.set("master", master_.port());
    j.set("ports", ports);
    j.set("empty_directory", config_.emptyDirectory);
    j.set("pid", (int64_t)getpid());
    j.set("stage", "directory + local-account Auth1 + IRC auth + SQLite community DB + Torque/TribesNext master proxy");
    j.set("implementation_sha256", config_.implementation);
    j.set("backends", formatBackends(backends_));
    j.set("bind_address", config_.bind);
    j.set("advertise_address", advertise_);
    j.set("refresh_tribesnext", config_.refreshTribesnext);
    j.set("account_creation", config_.accountCreation);
    std::vector<std::string> editors;
    for (const std::string& e : config_.motdEditors) editors.push_back(e);
    std::sort(editors.begin(), editors.end());
    std::string joined;
    for (const std::string& e : editors) joined += (joined.empty() ? "" : ",") + e;
    j.set("motd_editors", joined);
    j.set("verifier_sha256", hexEncode(sha256(publicKeyDer(keys_.root))));
    j.set("auth_key_sha256", hexEncode(sha256(publicKeyDer(keys_.auth))));
    j.set("private_store_path_sha256",
          config_.tribesnextStoreDirs.empty() ? Json() : Json(sha256Hex(config_.tribesnextStoreDirs[0] + "/private.store")));
    j.set("community_db_path_sha256", sha256Hex(communityDbPath_));
    return j.dump();
}

void Emulator::start() {
    if (running_) return;
    if (config_.stateDir.empty()) {
        keys_ = Keys{makeKey(config_.rootGroup ? *config_.rootGroup : localAuthGroup()), makeKey(localAuthGroup())};
    } else {
        ProvisionOptions opt;
        opt.nativeAuthProfile = config_.nativeAuthProfile;
        opt.rootGroup = config_.rootGroup;
        keys_ = provisionKeys(config_.stateDir, opt);
    }
    if (!config_.stateDir.empty()) log_.open(config_.stateDir + "/traffic.jsonl");
    communityDbPath_ = config_.communityDb.empty() ? (config_.stateDir.empty() ? ":memory:" : config_.stateDir + "/community.sqlite3")
                                                    : config_.communityDb;
    advertise_ = resolveAdvertise(config_.bind, config_.advertise);
    // The DBProxy key is per process and certified by the auth key when a peer asks.
    dbproxyKey_ = makeKey({keys_.auth.p, keys_.auth.q, keys_.auth.g});
    // The account backends the list names, in priority order.
    if (config_.autoBackends) {
        for (const std::string& kind : authOrder(backends_)) {
            if (kind == "tribesnext" && !config_.tribesnextStoreDirs.empty())
                addBackend(std::make_shared<TribesNextAccounts>(config_.tribesnextStoreDirs));
            else if (kind == "native") {
                auto native = std::make_shared<NativeAccounts>(community_);
                native->setAutoEnroll(config_.autoEnroll);
                addBackend(native);
            }
        }
    }
    auto bindPort = [&](int index) {
        if (config_.ports[index] >= 0) return config_.ports[index];
        return config_.basePort ? config_.basePort + index : 0;
    };
    // The five services in start order (auth, master, dbproxy, irc, directory).
    // Every frame of the auth and DBProxy connections is logged as size + SHA-256, never as bytes.
    auto framed = [this](const char* service, void (*handler)(Emulator&, FrameSocket&, const std::string&)) {
        return [this, service, handler](FrameSocket& s, const std::string& ip, int) {
            const uint64_t connection = nextConnectionId();
            auto serviceEvent = [this, service, connection](const char* name, Json ev = Json::object()) {
                ev.set("service", service);
                ev.set("connection", (int64_t)connection);
                log_.event(name, ev);
            };
            Json peer = Json::object();
            peer.set("peer", ip);
            serviceEvent("connected", peer);
            s.tap = [this, serviceEvent](bool sent, const Bytes& payload) {
                serviceEvent(sent ? "sent" : "received", frameDigest(payload));
            };
            try {
                handler(*this, s, ip);
            } catch (const WonError& ex) {
                Json err = Json::object();
                err.set("error", ex.what());
                serviceEvent("connection_error", err);
                throw;
            }
            serviceEvent("disconnected");
        };
    };
    if (!authServer_.start(config_.bind, bindPort(1), framed("auth", handleAuthConnection)))
        throw WonError("auth: " + authServer_.error());
    ports_.auth = authServer_.port();
    master_.setLog(&log_);
    master_.setSources(backendsMasterSources(backends_));
    if (!master_.start(config_.bind, bindPort(4))) {
        authServer_.stop();
        throw WonError("master: " + master_.error());
    }
    ports_.master = master_.port();
    auto fail = [&](const std::string& what, const std::string& error) {
        authServer_.stop();
        master_.stop();
        dbproxyServer_.stop();
        ircServer_.stop();
        throw WonError(what + ": " + error);
    };
    if (!dbproxyServer_.start(config_.bind, bindPort(2), framed("dbproxy", handleDbproxyConnection)))
        fail("dbproxy", dbproxyServer_.error());
    ports_.dbproxy = dbproxyServer_.port();
    if (!ircServer_.start(config_.bind, bindPort(3), [this](FrameSocket& s, const std::string& ip, int) {
            handleIrcConnection(*this, s, ip);
        }))
        fail("irc", ircServer_.error());
    ports_.irc = ircServer_.port();
    records_ = config_.emptyDirectory ? DirectoryRecords{{"/TitanServers/Auth", {}}, {"/TitanServers/DBProxy", {}}, {"/Tribes2", {}}}
                                      : directoryRecords(ports_, advertise_);
    if (!directoryServer_.start(config_.bind, bindPort(0), [this](FrameSocket& s, const std::string& ip, int) {
            const std::string identity = "T2LAUNCH-WONEMU/1";
            Bytes payload;
            while (s.recvFrame(payload)) {
                const std::string text = toString(payload);
                // Launcher health checks and STOP identify this service; this machine only.
                if (text.rfind(identity, 0) == 0) {
                    if (!s.fromThisMachine()) {
                        log_.event("control_refused");
                        return;
                    }
                    if (text == identity) {
                        s.sendFrame(toBytes(identityJson()));
                        continue;
                    }
                    if (text == identity + " STOP") {
                        s.sendFrame(toBytes(identity + " STOPPING"));
                        requestStop();
                        return;
                    }
                }
                GetDirRequest q = decodeGetDir(payload);
                Json ev = Json::object();
                ev.set("path", q.path);
                ev.set("flags", (int64_t)q.flags);
                ev.set("peer", ip);
                log_.event("getdir", ev);
                s.sendAll(getDirResponse(q, records_));
            }
        })) {
        fail("directory", directoryServer_.error());
    }
    ports_.directory = directoryServer_.port();
    running_ = true;
}

void Emulator::stop() {
    if (!running_) return;
    directoryServer_.stop();
    ircServer_.stop();
    dbproxyServer_.stop();
    authServer_.stop();
    master_.stop();
    running_ = false;
}

DsaKey Emulator::rootPublic() const {
    DsaKey k = keys_.root;
    k.x = BigInt();
    return k;
}

void Emulator::addBackend(std::shared_ptr<AccountBackend> backend) {
    std::lock_guard<std::mutex> lock(mu_);
    accountBackends_.push_back(std::move(backend));
}

void Emulator::logResult(const char* event, const char* result) {
    Json ev = Json::object();
    ev.set("result", result);
    log_.event(event, ev);
}

AuthResult Emulator::authenticate(const std::string& username, const std::string& password,
                                  bool fromThisMachine) {
    std::vector<std::shared_ptr<AccountBackend>> backends;
    {
        std::lock_guard<std::mutex> lock(mu_);
        backends = accountBackends_;
    }
    AuthResult best;
    for (const auto& b : backends) {
        AuthResult r = b->authenticate(username, password, fromThisMachine);
        const bool tribesnext = std::string(b->kind()) == "tribesnext";
        // An account not installed here is fetched from TribesNext with the name and password, then checked like any other.
        bool recovered = false;
        if (tribesnext && r.outcome == AuthOutcome::AccountMissing && fromThisMachine && config_.refreshTribesnext) {
            recovered = recoverTribesnextAccount(username, password) == "refreshed";
            if (recovered) r = b->authenticate(username, password, fromThisMachine);
        }
        if (r.outcome == AuthOutcome::Valid) {
            if (tribesnext && !recovered && fromThisMachine && config_.refreshTribesnext)
                refreshTribesnextAccount(username, password);  // best effort; the login already succeeded
            return r;
        }
        // Report the most specific failure: a known account beats a missing one.
        if (best.outcome == AuthOutcome::AccountMissing || r.outcome == AuthOutcome::Invalid) best = r;
    }
    return best;
}

std::string Emulator::recoverTribesnextAccount(const std::string& username, const std::string& password) {
    constexpr int kFailureSeconds = 5 * 60;
    auto lower = [](std::string s) {
        for (char& ch : s) ch = (char)tolower((unsigned char)ch);
        return s;
    };
    // Keyed by name and an HMAC of the password under a per-process secret, so a typo followed by the
    // right password is not blocked.
    const auto attempt = std::make_pair(lower(username), hmacSha256(recoverySecret_, Bytes(password.begin(), password.end())));
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(recoveryMu_);
        for (auto it = recoveryFailures_.begin(); it != recoveryFailures_.end();)
            it = it->second <= now ? recoveryFailures_.erase(it) : std::next(it);
        if (recoveryFailures_.count(attempt)) {
            logResult("tribesnext_recovery", "recently_failed");
            return "recently_failed";
        }
    }
    const std::string result = refreshTribesnextAccount(username, password);
    if (result != "refreshed") {
        std::lock_guard<std::mutex> lock(recoveryMu_);
        recoveryFailures_[attempt] = now + std::chrono::seconds(kFailureSeconds);
    }
    return result;
}

std::string Emulator::refreshTribesnextAccount(const std::string& username, const std::string& password) {
    if (config_.tribesnextStoreDirs.empty()) {
        logResult("tribesnext_recovery", "store_missing");
        return "store_missing";
    }
    const std::string& dir = config_.tribesnextStoreDirs.front();
    try {
        recoverAccount(username, password, dir + "/public.store", dir + "/private.store",
                       config_.accountServer ? config_.accountServer : tcpAccountServer("", 0, 8000));
    } catch (const WonError&) {
        logResult("tribesnext_recovery", "failed");
        return "failed";
    }
    logResult("tribesnext_recovery", "refreshed");
    return "refreshed";
}

void Emulator::registerAuthSession(const std::string& ip, AuthSession session) {
    std::lock_guard<std::mutex> lock(mu_);
    session.created = std::chrono::steady_clock::now();
    sessions_[ip] = std::move(session);
}

bool Emulator::findAuthSession(const std::string& ip, AuthSession& out) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = sessions_.find(ip);
    if (it == sessions_.end()) return false;
    if (std::chrono::steady_clock::now() - it->second.created > std::chrono::seconds(config_.authSessionSeconds)) {
        sessions_.erase(it);
        return false;
    }
    out = it->second;
    return true;
}

void Emulator::dropAuthSession(const std::string& ip) {
    std::lock_guard<std::mutex> lock(mu_);
    sessions_.erase(ip);
}

std::vector<std::pair<std::string, AuthSession>> Emulator::authSessions() {
    std::lock_guard<std::mutex> lock(mu_);
    return {sessions_.begin(), sessions_.end()};
}

// ---------------- DBProxy support ----------------

bool Emulator::openPeerSession(const std::string& ip, const Bytes& key, const AuthSession& auth) {
    std::lock_guard<std::mutex> lock(mu_);
    PeerSession p;
    p.key = key;
    p.username = auth.username;
    p.provider = auth.provider;
    p.userId = auth.userId;
    p.created = std::chrono::steady_clock::now();
    peers_[ip] = p;
    return true;
}

bool Emulator::peerSession(const std::string& ip, PeerSession& out) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = peers_.find(ip);
    if (it == peers_.end()) return false;
    if (std::chrono::steady_clock::now() - it->second.created > std::chrono::seconds(3600)) {
        peers_.erase(it);
        return false;
    }
    out = it->second;
    return true;
}

bool Emulator::advancePeerSequence(const std::string& ip, uint32_t sequence, uint32_t& replySequence) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = peers_.find(ip);
    if (it == peers_.end() || sequence <= it->second.clientSequence) return false;
    it->second.clientSequence = sequence;
    replySequence = ++it->second.serverSequence;
    return true;
}

bool Emulator::accountExists(const std::string& username) {
    if (community_->localAccountExists(username)) return true;
    for (const std::string& dir : config_.tribesnextStoreDirs)
        if (privateStoreContains(dir + "/private.store", username)) return true;
    return false;
}

uint32_t Emulator::authUserId(const std::string& username, const std::string& provider) {
    if (provider == "local") {
        if (auto id = community_->localAccountUserId(username)) return (uint32_t)*id;
    }
    for (const std::string& dir : config_.tribesnextStoreDirs)
        if (uint32_t guid = publicStoreGuid(dir + "/public.store", username)) return guid;
    if (auto id = community_->localAccountUserId(username)) return (uint32_t)*id;
    return localAuthUserId(username);
}

std::set<std::string> Emulator::knownAccountNames(const std::string& extra) {
    auto lower = [](std::string s) {
        for (char& ch : s) ch = (char)tolower((unsigned char)ch);
        return s;
    };
    std::set<std::string> names;
    for (const std::string& dir : config_.tribesnextStoreDirs)
        for (const std::string& n : privateStoreUsernames(dir + "/private.store")) names.insert(lower(n));
    for (const std::string& n : community_->localAccountUsernames()) names.insert(lower(n));
    names.insert(lower(extra));
    return names;
}

static std::string lowerAscii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

std::pair<int, std::string> Emulator::createStockAccount(const StockAccountFields& f, bool thisMachine) {
    if (!config_.accountCreation) return {kDbShowText, "Account creation is turned off on this server."};
    if (!cdKeyAcceptable(config_.cdKeyPolicy, f.cdKey, config_.cdKeyProduct)) return {kDbInvalidCdKey, ""};
    // The client uppercases the login name; keep the warrior name's capitalization when they are the same name.
    const std::string username = lowerAscii(f.warrior) == lowerAscii(f.login) ? f.warrior : f.login;
    // The first auth backend that can create: native always, TribesNext only for this machine with a store
    // (its keys are installed for, and used by, this machine).
    std::string provider;
    for (const Backend& b : backends_) {
        if (!b.auth.enabled) continue;
        if (b.kind == "native" || (b.kind == "tribesnext" && thisMachine && !config_.tribesnextStoreDirs.empty())) {
            provider = b.kind;
            break;
        }
    }
    if (provider.empty()) return {kDbShowText, "This server cannot create accounts for another machine."};
    if (provider == "native") {
        // Login names: letters, digits and underscores, 3 to 16 characters.
        bool valid = f.login.size() >= 3 && f.login.size() <= 16;
        for (char ch : f.login)
            valid = valid && ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_');
        if (!valid) return {kDbInvalidUserName, ""};
    }
    if (accountExists(username)) return {kDbUserExists, ""};
    auto logCreated = [&](const char* result) {
        Json ev = Json::object();
        ev.set("provider", provider);
        ev.set("result", result);
        log_.event("account_created", ev);
    };
    try {
        if (provider == "tribesnext") {
            const std::string& dir = config_.tribesnextStoreDirs.front();
            if (config_.accountServer) createAccount(username, f.password, dir + "/public.store", dir + "/private.store", config_.accountServer);
            else createAccount(username, f.password, dir + "/public.store", dir + "/private.store");
        } else {
            const int64_t userId = localAuthUserId(username);
            community_->createLocalAccount(username, userId, f.password);
            if (f.warrior != username && !f.warrior.empty()) community_->updateProfile(username, userId, {{"display_name", f.warrior}});
        }
    } catch (const AccountServerError& e) {
        logCreated(e.code.c_str());
        if (e.code == "TAKEN") return {kDbUserExists, ""};
        if (e.code == "TOOSHORT" || e.code == "TOOLONG" || e.code == "INVALID" || e.code == "INVALIDNAME") return {kDbInvalidUserName, ""};
        return {kDbShowText, e.what()};
    } catch (const WonError& e) {
        logCreated("rejected");
        return {kDbShowText, e.what()};
    }
    community_->setAccountInfo(username, provider, f.email, f.sendInfo);
    logCreated("created");
    return {0, ""};
}

std::pair<int, std::string> Emulator::updateStockAccount(const PeerSession& peer, const StockAccountFields& f) {
    try {
        if (community_->verifyLocalAccount(peer.username, f.password) != PasswordCheck::Valid)
            community_->setLocalPassword(peer.username, f.password);
        community_->setAccountInfo(peer.username, "native", f.email, f.sendInfo);
    } catch (const WonError& e) {
        return {kDbShowText, e.what()};
    }
    return {0, ""};
}

bool Emulator::isMotdEditor(const std::string& username, const std::string& provider) const {
    if (provider == "tribesnext") return false;
    const std::string name = lowerAscii(username);
    for (const std::string& e : config_.motdEditors)
        if (lowerAscii(e) == name) return true;
    return false;
}

void Emulator::sessionBackends(const std::string& provider, bool hasCredentials, std::string& community, std::string& chatKind,
                               std::string& chatAddress) const {
    community.clear();
    chatKind.clear();
    chatAddress.clear();
    const auto irc = ircBackends(backends_);
    for (const auto& b : irc)
        if (b.first == "native" || (b.first == "tribesnext" && provider == "tribesnext" && hasCredentials)) {
            community = b.first;
            break;
        }
    // Chat goes to the first backend that offers it: native, or one with an address.
    for (const auto& b : irc)
        if (b.first == "native" || !b.second.empty()) {
            chatKind = b.first;
            chatAddress = b.second;
            break;
        }
}

bool Emulator::mergesNativeCommunity(const std::string& community) const {
    if (community != "tribesnext") return false;
    for (const auto& b : ircBackends(backends_))
        if (b.first == "native") return true;
    return false;
}

std::vector<AuthTribe> Emulator::authInfoTribes(const std::string& username, const std::string& provider,
                                                const AccountCredentials* tribesnext) {
    std::vector<AuthTribe> memberships;
    if (provider == "server") return memberships;
    try {
        if (provider == "tribesnext") {
            uint32_t guid = 0;
            for (const std::string& dir : config_.tribesnextStoreDirs)
                if ((guid = publicStoreGuid(dir + "/public.store", username))) break;
            if (tribesnext && guid) {
                RobotProfile profile = robot_->userView(*tribesnext, std::to_string(guid));
                for (const RobotMembership& m : profile.memberships) {
                    AuthTribe t;
                    t.id = (uint32_t)atoll(m.id.c_str());
                    t.name = m.name;
                    t.tag = m.tag;
                    std::string ap = m.append;
                    while (!ap.empty() && isspace((unsigned char)ap.back())) ap.pop_back();
                    while (!ap.empty() && isspace((unsigned char)ap.front())) ap.erase(ap.begin());
                    t.append = ap == "1";
                    t.rank = (uint32_t)atoll(m.rank.c_str());
                    t.title = m.title;
                    memberships.push_back(t);
                }
            }
        } else {
            for (const SqlRow& t : community_->listProfileTribes(username)) {
                AuthTribe a;
                a.id = (uint32_t)t.at("tribe_id").asInt();
                a.name = t.at("name").asString();
                a.tag = t.at("tag").asString();
                a.append = t.at("appending").asInt() != 0;
                a.rank = (uint32_t)t.at("access").asInt();
                a.title = t.at("title").asString();
                memberships.push_back(a);
            }
        }
    } catch (const WonError&) {
        return {};
    }
    // The stock client shows its MOTD and news edit controls to members of tribe 1402; the store never
    // gives a real tribe that id.
    if (isMotdEditor(username, provider)) {
        AuthTribe t;
        t.id = kReservedTribeEditors;
        t.name = "T2Launch Editors";
        memberships.push_back(t);
    }
    std::vector<AuthTribe> tribes;
    for (const AuthTribe& t : memberships) {
        if (tribes.size() == kAuthInfoMaxTribes) break;
        try {
            t2AuthInfoBlob("", {t});  // skip a tribe whose strings exceed the client's limits
        } catch (const WonError&) {
            continue;
        }
        tribes.push_back(t);
    }
    return tribes;
}

void Emulator::updateIrcPresence(int64_t userId, uint64_t connection, bool online) {
    std::lock_guard<std::mutex> lock(mu_);
    auto& set = presence_[userId];
    if (online) {
        set.insert(connection);
    } else {
        set.erase(connection);
        if (set.empty()) presence_.erase(userId);
    }
}

std::set<int64_t> Emulator::onlineUserIds() {
    std::lock_guard<std::mutex> lock(mu_);
    std::set<int64_t> out;
    for (const auto& kv : presence_) out.insert(kv.first);
    return out;
}

}  // namespace won
