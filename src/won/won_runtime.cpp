#include "won/won_runtime.h"

#include "won/won_dbproxy.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <unistd.h>
#include <iterator>

namespace won {

WonRuntime& WonRuntime::instance() {
    static WonRuntime runtime;
    return runtime;
}

static bool readVerifier(const std::string& path, DsaKey& out, std::string* error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        if (error) *error = "cannot read WON verifier " + path;
        return false;
    }
    Bytes der((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    try {
        out = readDerPublic(der);
    } catch (const WonError& e) {
        if (error) *error = std::string("bad WON verifier: ") + e.what();
        return false;
    }
    return true;
}

bool WonRuntime::configure(const WonSettings& settings, std::string* error) {
    shutdown();
    note_.clear();
    settings_ = settings;
    if (settings_.mode == WonSettings::Mode::Off) return true;
    if (settings_.mode == WonSettings::Mode::Local) {
        EmulatorConfig cfg;
        cfg.bind = settings_.bind;
        cfg.advertise = settings_.advertise;
        cfg.basePort = settings_.basePort;
        cfg.stateDir = settings_.stateDir;
        cfg.cdKeyPolicy = settings_.cdKeyPolicy;
        cfg.cdKeyProduct = settings_.cdKeyProduct;
        cfg.motdEditors = settings_.motdEditors;
        cfg.passwordIterations = settings_.passwordIterations;
        cfg.minVerifyIterations = std::min<uint32_t>(100000, settings_.passwordIterations);
        cfg.masterSources = settings_.masterSources;
        cfg.tribesnextMasterUrl = settings_.tribesnextMasterUrl;
        cfg.autoBackends = true;
        cfg.autoEnroll = settings_.autoEnroll;
        cfg.refreshTribesnext = settings_.refreshTribesnext;
        cfg.accountCreation = settings_.accountCreation;
        auto envMesh = [](const char* name, const char* legacy) -> std::string {
            const char* v = std::getenv(name);
            if (!v || !*v) v = std::getenv(legacy);
            return v ? v : "";
        };
        std::string sidecar = settings_.meshSidecar.empty()
                                  ? envMesh("TORCH_WON_MESH_SIDECAR", "T2LAUNCH_WON_MESH_SIDECAR")
                                  : settings_.meshSidecar;
        if (settings_.meshSettings) {
            const bool enabled = settings_.meshAuth || settings_.meshMaster || settings_.meshCommunity || settings_.meshGameAuth;
            if (!enabled) sidecar.clear();
            else if (sidecar.empty())
                sidecar = !settings_.meshDefaultSidecar.empty() &&
                           access(settings_.meshDefaultSidecar.c_str(), X_OK) == 0
                               ? settings_.meshDefaultSidecar : "won-mesh";
        } else if (!sidecar.empty()) {
            settings_.meshMaster = settings_.meshCommunity = true;
        }
        if (!sidecar.empty() && sidecar[0] == '~' && sidecar.size() > 1 && sidecar[1] == '/') {
            if (const char* home = std::getenv("HOME")) sidecar = std::string(home) + sidecar.substr(1);
        }
        cfg.meshSidecar = sidecar;
        std::string peers = settings_.meshBootstrap.empty()
                                ? envMesh("TORCH_WON_MESH_BOOTSTRAP", "T2LAUNCH_WON_MESH_BOOTSTRAP")
                                : settings_.meshBootstrap;
        if (!cfg.meshSidecar.empty()) {
            size_t start = 0;
            while (start < peers.size()) {
                const size_t end = peers.find(',', start);
                std::string address = peers.substr(start, end == std::string::npos ? end : end - start);
                const auto first = address.find_first_not_of(" \t\r\n");
                const auto last = address.find_last_not_of(" \t\r\n");
                if (first != std::string::npos) cfg.meshBootstrapPeers.push_back(address.substr(first, last - first + 1));
                if (end == std::string::npos) break;
                start = end + 1;
            }
        }
        if (settings_.tribesnext) cfg.tribesnextStoreDirs = settings_.storeDirs;
        std::unique_ptr<Emulator> emu;
        try {
            if (!settings_.backends.empty()) cfg.backends = parseBackends(settings_.backends, settings_.tribesnextMasterUrl);
            if (settings_.meshSettings) {
                if (cfg.backends.empty()) {
                    cfg.backends = backendsFromMasterSources(
                        parseMasterSources(cfg.masterSources, cfg.tribesnextMasterUrl), cfg.tribesnextMasterUrl);
                    if (cfg.tribesnextStoreDirs.empty()) cfg.backends.erase(cfg.backends.begin());
                }
                std::erase_if(cfg.backends, [](const Backend& b) { return b.kind == "mesh"; });
                if (!cfg.meshSidecar.empty()) {
                    Backend mesh;
                    mesh.kind = "mesh";
                    mesh.auth = {settings_.meshAuth, "", true};
                    mesh.master = {settings_.meshMaster, "", true};
                    mesh.irc = {settings_.meshCommunity, "", true};
                    cfg.backends.insert(cfg.backends.begin(), mesh);
                }
            }
            emu = std::make_unique<Emulator>(cfg);
        } catch (const WonError& e) {
            if (error) *error = e.what();
            settings_.mode = WonSettings::Mode::Off;
            return false;
        }
        try {
            emu->start();
        } catch (const WonError& e) {
            // The ports are taken by another program: this emulator is Torch's own, so it takes free ports instead
            // of using whatever is listening there.
            const std::string busy = e.what();
            bool recovered = false;
            if (busy.find("in use") != std::string::npos && cfg.basePort != 0) {
                try {
                    cfg.basePort = 0;
                    emu = std::make_unique<Emulator>(cfg);
                    emu->start();
                    note_ = "port " + std::to_string(settings_.basePort) + " is in use by another program; the local emulator is using free ports instead";
                    recovered = true;
                } catch (const WonError& retry) {
                    if (error) *error = retry.what();
                }
            }
            if (!recovered) {
                if (error && error->empty()) *error = busy;
                settings_.mode = WonSettings::Mode::Off;
                return false;
            }
        }
        root_ = emu->rootPublic();
        settings_.directoryHost = "127.0.0.1";
        settings_.directoryPort = emu->ports().directory;
        emulator_ = std::move(emu);
        if (settings_.tribesnext) runScriptInstaller();
        return true;
    }
    // Remote: trust the configured verifier.
    const std::string path = !settings_.verifierPath.empty() ? settings_.verifierPath
                                                              : settings_.stateDir + "/verifier.der";
    if (!readVerifier(path, root_, error)) {
        settings_.mode = WonSettings::Mode::Off;
        return false;
    }
    if (settings_.tribesnext) runScriptInstaller();
    return true;
}

void WonRuntime::joinWorker() {
    if (worker_.joinable()) worker_.join();
}

void WonRuntime::shutdown() {
    joinWorker();
    if (emulator_) emulator_->stop();
    emulator_.reset();
    std::lock_guard<std::mutex> lock(mu_);
    running_ = haveResult_ = false;
    outcome_ = LoginOutcome{};
    settings_.mode = WonSettings::Mode::Off;
}

void WonRuntime::runAsync(std::function<LoginOutcome()> job) {
    joinWorker();
    {
        std::lock_guard<std::mutex> lock(mu_);
        running_ = true;
        haveResult_ = false;
    }
    worker_ = std::thread([this, job = std::move(job)] {
        LoginOutcome o = job();
        std::lock_guard<std::mutex> lock(mu_);
        outcome_ = std::move(o);
        running_ = false;
        haveResult_ = true;
    });
}

bool WonRuntime::dbproxyAddress(std::string& host, int& port) {
    try {
        for (const ServiceEntity& e : directoryLookup(settings_.directoryHost, settings_.directoryPort,
                                                       "/TitanServers/DBProxy", settings_.connectTimeoutMs)) {
            host = e.address;
            port = e.port;
            return true;
        }
    } catch (const WonError&) {
    }
    return false;
}

void WonRuntime::startLogin(const std::string& username, const std::string& password, bool serverLogin,
                            bool editAcct) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        lastUser_ = username;
        lastPassword_ = password;
        lastServerLogin_ = serverLogin;
    }
    LoginRequest req;
    req.username = serverLogin ? "Tribes2Server" : username;
    req.password = serverLogin ? "Tribes2Server" : password;
    req.client = serverLogin ? "Tribes2Server" : "Tribes2";
    req.rootPublic = root_;
    req.timeoutMs = settings_.connectTimeoutMs;
    const std::string host = settings_.directoryHost;
    const int port = settings_.directoryPort;
    Emulator* local = emulator_.get();
    runAsync([this, req, host, port, editAcct, local] {
        LoginOutcome o = wonLoginViaDirectory(host, port, req);
        if (o.ok && editAcct) {
            try {
                if (local) {
                    if (auto info = local->community()->accountInfo(o.name)) {
                        o.email = info->email;
                        o.sendInfo = info->sendInfo;
                    }
                } else {
                    std::string dbHost;
                    int dbPort = 0;
                    if (dbproxyAddress(dbHost, dbPort)) {
                        DbproxyResult r = DbproxyPeer::open(dbHost, dbPort, o, req.timeoutMs).accountInfo();
                        if (r.ok && r.status == 0 && !r.body.empty()) {
                            Reader br(r.body);
                            o.email = toString(br.take(br.u8()));
                            std::map<uint32_t, bool> flags;
                            const uint32_t n = br.u16();
                            for (uint32_t i = 0; i < n && br.remaining() >= 4; ++i) {
                                br.u16();
                                Bytes d = br.take(br.u16());
                                if (d.size() >= 3) o.sendInfo = d[2] != 0;
                            }
                        }
                    }
                }
            } catch (const WonError&) {
            }
        }
        return o;
    });
}

bool WonRuntime::updateCertificate() {
    if (!enabled() || !lastLogin().ok) return false;
    std::string user, password;
    bool serverLogin = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (running_) return false;
        const auto now = std::chrono::steady_clock::now();
        certificateUpdates_.erase(std::remove_if(certificateUpdates_.begin(), certificateUpdates_.end(),
            [&](auto at) { return now - at >= std::chrono::minutes(10); }), certificateUpdates_.end());
        if (certificateUpdates_.size() >= 4) return false;
        certificateUpdates_.push_back(now);
        user = lastUser_;
        password = lastPassword_;
        serverLogin = lastServerLogin_;
    }
    startLogin(user, password, serverLogin);
    return true;
}

void WonRuntime::startUpdateAccount(const std::string& password, const std::string& email, bool sendInfo) {
    const LoginOutcome login = lastLogin();
    if (!login.ok) return failNow(-1, "WS_TimedOut", "not logged in");
    StockAccountFields f;
    f.password = password;
    f.email = email;
    f.sendInfo = sendInfo;
    Emulator* local = emulator_.get();
    const int timeout = settings_.connectTimeoutMs;
    runAsync([this, login, f, local, timeout] {
        LoginOutcome o = login;
        int status = 0;
        std::string text;
        if (local) {
            PeerSession peer;
            peer.username = login.name;
            auto res = local->updateStockAccount(peer, f);
            status = res.first;
            text = res.second;
        } else {
            std::string host;
            int port = 0;
            if (!dbproxyAddress(host, port)) {
                o.ok = false;
                o.status = -1;
                o.code = "WS_TimedOut";
                return o;
            }
            try {
                DbproxyResult r = DbproxyPeer::open(host, port, login, timeout).updateAccount(f);
                status = r.ok ? r.status : -1;
                text = r.ok ? r.text : r.error;
            } catch (const WonError& e) {
                status = -1;
                text = e.what();
            }
        }
        if (status != 0) {
            o.ok = false;
            o.status = status;
            o.code = status == kDbShowText ? "" : "WS_DBProxyServ_DBError";
            o.error = text;
        }
        return o;
    });
}

void WonRuntime::startEmailFetch(const std::string& loginOrEmail, bool byEmail) {
    // No mail is ever sent: wonemu answers whether the name exists, nothing more.
    if (byEmail) return failNow(kDbNoModule, "WS_DBProxyServ_NoModule", "no mail module");
    if (settings_.mode == WonSettings::Mode::Local && emulator_)
        return emulator_->accountExists(loginOrEmail) ? failNow(kDbNoModule, "WS_DBProxyServ_NoModule", "no mail module")
                                                      : failNow(kDbUserDoesNotExist, "WS_DBProxyServ_UserDoesNotExist", "");
    return failNow(kDbNoModule, "WS_DBProxyServ_NoModule", "no mail module");
}

void WonRuntime::failNow(int status, const std::string& code, const std::string& error) {
    joinWorker();
    std::lock_guard<std::mutex> lock(mu_);
    outcome_ = LoginOutcome{};
    outcome_.status = status;
    outcome_.code = code;
    outcome_.error = error;
    running_ = false;
    haveResult_ = true;
}

void WonRuntime::startCreateAccount(const std::string& login, const std::string& warrior,
                                    const std::string& password, const std::string& cdKey) {
    if (settings_.mode == WonSettings::Mode::Local && emulator_) {
        StockAccountFields f;
        f.login = login;
        f.warrior = warrior;
        f.password = password;
        f.cdKey = cdKey;
        auto res = emulator_->createStockAccount(f, true);
        if (res.first != 0) return failDb(res.first, res.second);
        const std::string name = emulator_->community()->localAccountName(login).value_or(login);
        return startLogin(name, password);
    }
    // Remote: the stock Create Account request over the wire, then log in.
    StockAccountFields f;
    f.login = login;
    f.warrior = warrior;
    f.password = password;
    f.cdKey = cdKey;
    std::string host = settings_.directoryHost;
    int port = 0;
    try {
        for (const ServiceEntity& e : directoryLookup(settings_.directoryHost, settings_.directoryPort, "/TitanServers/DBProxy",
                                                       settings_.connectTimeoutMs)) {
            host = e.address;
            port = e.port;
        }
    } catch (const WonError& e) {
        return failNow(-1, "WS_TimedOut", e.what());
    }
    if (!port) return failNow(-1, "WS_TimedOut", "directory lists no DBProxy server");
    DbproxyResult res = dbproxyCreateAccount(host, port, f, settings_.connectTimeoutMs);
    if (!res.ok) return failNow(-1, "WS_TimedOut", res.error);
    if (res.status != 0) return failDb(res.status, res.text);
    startLogin(login, password);
}

void WonRuntime::failDb(int status, const std::string& text) {
    // The script maps these code names to its own messages (console_start.cs).
    const char* code = status == kDbInvalidUserName ? "WS_DBProxyServ_InvalidUserName"
                       : status == kDbUserExists    ? "WS_DBProxyServ_UserExists"
                       : status == kDbInvalidCdKey  ? "WS_DBProxyServ_InvalidCDKey"
                       : status == kDbUserDoesNotExist ? "WS_DBProxyServ_UserDoesNotExist"
                       : status == kDbNoModule      ? "WS_DBProxyServ_AccountCreationDisabled"
                       : status == kDbDbError       ? "WS_DBProxyServ_DBError"
                                                    : "";
    failNow(status, code, text);
}

std::string WonRuntime::loginResult() {
    std::lock_guard<std::mutex> lock(mu_);
    if (running_) return "Waiting\tContacting authentication server...";
    if (!haveResult_) return "Error\t-1\tWS_TimedOut\t";
    // After an editAcct login the code and text fields carry the send-info flag and the email.
    if (outcome_.ok) return "OK\t" + std::string(outcome_.sendInfo ? "1" : "0") + "\t" + outcome_.email + "\t";
    return "Error\t" + std::to_string(outcome_.status ? outcome_.status : -1) + "\t" + outcome_.code + "\t" +
           outcome_.error;
}

bool WonRuntime::loggedIn() const {
    std::lock_guard<std::mutex> lock(mu_);
    return haveResult_ && outcome_.ok;
}

LoginOutcome WonRuntime::lastLogin() const {
    std::lock_guard<std::mutex> lock(mu_);
    return outcome_;
}

std::string formatAuthInfo(const LoginOutcome& l) {
    if (!l.ok) return "";
    // Record 0 is name, "", "0", guid (t2launch's T2CSRI AuthInfo: name + tab tab 0 tab + guid).
    std::string s = l.warrior + "\t\t0\t" + std::to_string(l.userId) + "\n";
    s += std::to_string(l.tribes.size());
    for (const AuthTribe& t : l.tribes) {
        // name, tag, append, id, rank, title (webbrowser.cs reads id at 3 and rank at 4)
        s += "\n" + t.name + "\t" + t.tag + "\t" + (t.append ? "1" : "0") + "\t" + std::to_string(t.id) + "\t" +
             std::to_string(t.rank) + "\t" + t.title;
    }
    return s;
}

std::string WonRuntime::authInfo() const { return formatAuthInfo(lastLogin()); }

bool WonRuntime::masterAddress(std::string& address) {
    if (!enabled()) return false;
    try {
        for (const ServiceEntity& e : directoryLookup(settings_.directoryHost, settings_.directoryPort, "/Tribes2",
                                                       settings_.connectTimeoutMs))
            if (e.name == "MasterServer") {
                address = e.address + ":" + std::to_string(e.port);
                return true;
            }
    } catch (const WonError&) {
    }
    return false;
}

std::vector<ServerAddress> WonRuntime::masterList(const ListQuery& query) {
    std::string address;
    if (!masterAddress(address)) return {};
    try {
        return torqueMasterServers(query, address, 2500);
    } catch (const WonError&) {
        return {};
    }
}


bool WonRuntime::masterGameTypes(std::vector<std::string>& games, std::vector<std::string>& missions) {
    std::string address;
    if (!masterAddress(address)) return false;
    try {
        torqueMasterTypes(address, games, missions, 2500);
        return true;
    } catch (const WonError&) {
        return false;
    }
}

std::string WonRuntime::loginIrc(const std::string& token) {
    const LoginOutcome login = lastLogin();
    if (!login.ok) return "ERROR";
    if (token.empty()) return ircCertToken();
    try {
        const uint32_t subtype = parseWonIrcToken(token).subtype;
        if (subtype == 0x33) {
            std::string response = ircChallengeResponse(token, login);
            return response.empty() ? "ERROR" : response;
        }
        if (subtype == 0x35) return ircVerifyReply(token, login) ? "OK" : "ERROR";
    } catch (const WonError&) {
    }
    return "ERROR";
}

namespace {
std::string meshControlReply(const WonSettings& settings, const std::string& operation,
                             const std::vector<std::string>& fields, int timeoutMs = 40000) {
    std::string host = settings.directoryHost;
    int port = settings.directoryPort;
    const char* endpoints = std::getenv("T2LAUNCH_WON_ENDPOINTS");
    if (endpoints && *endpoints) {
        std::string first(endpoints);
        const size_t end = first.find_first_of(",;");
        if (end != std::string::npos) first.resize(end);
        const size_t colon = first.rfind(':');
        if (colon == std::string::npos) return "ERR:invalid_wonemu_endpoint";
        host = first.substr(0, colon);
        try { port = std::stoi(first.substr(colon + 1)); }
        catch (...) { return "ERR:invalid_wonemu_endpoint"; }
    }
    if (host != "localhost" && host.rfind("127.", 0) != 0) return "ERR:local_wonemu_required";
    try {
        FrameSocket socket = FrameSocket::connectTo(host, port, timeoutMs);
        socket.sendFrame(toBytes("T2LAUNCH-WONEMU/1 " + operation));
        for (const std::string& field : fields) socket.sendFrame(toBytes(field));
        Bytes response;
        if (!socket.recvFrame(response)) return "ERR:wonemu_control_closed";
        return toString(response);
    } catch (const std::exception& e) {
        return std::string("ERR:wonemu_control:") + e.what();
    }
}
}

std::string WonRuntime::meshAuthExchangeBegin(const std::string& peerId, const std::string& certificate,
                                               const std::string& clientNonce) {
    if (emulator_) {
        Json response;
        std::string error;
        if (!emulator_->meshAuthBegin(peerId, certificate, clientNonce, response, error)) return "ERR:" + error;
        const Json* challenge = response.find("challenge_id");
        const Json* server = response.find("server_peer_id");
        const Json* nonce = response.find("server_nonce");
        const Json* ciphertext = response.find("ciphertext");
        if (!challenge || !server || !nonce || !ciphertext || !challenge->isString() || !server->isString() ||
            !nonce->isString() || !ciphertext->isString()) return "ERR:invalid_mesh_challenge";
        return challenge->asString() + "\t" + server->asString() + "\t" + nonce->asString() + "\t" + ciphertext->asString();
    }
    std::string result = meshControlReply(settings_, "MESH_AUTH_BEGIN", {peerId, certificate, clientNonce});
    if (result.rfind("ERR\t", 0) == 0) result = "ERR:" + result.substr(4);
    return result;
}

std::string WonRuntime::meshAuthExchangeComplete(const std::string& challengeId, const std::string& proof) {
    if (emulator_) {
        Json response;
        std::string error;
        if (!emulator_->meshAuthComplete(challengeId, proof, response, error)) return "ERR:" + error;
        const Json* username = response.find("username");
        const Json* guid = response.find("guid");
        const Json* fingerprint = response.find("fingerprint");
        if (!username || !guid || !fingerprint || !username->isString() || !guid->isString() || !fingerprint->isString())
            return "ERR:invalid_mesh_identity";
        return username->asString() + "\t" + guid->asString() + "\t" + fingerprint->asString();
    }
    std::string result = meshControlReply(settings_, "MESH_AUTH_COMPLETE", {challengeId, proof});
    if (result.rfind("ERR\t", 0) == 0) result = "ERR:" + result.substr(4);
    return result;
}

std::string WonRuntime::meshLoginTicketPath() const {
    if (!emulator_ || !settings_.meshAuth || settings_.stateDir.empty()) return {};
    return settings_.stateDir + "/mesh-login-" + std::to_string(settings_.directoryPort) + ".json";
}

std::string WonRuntime::meshIdentityPublic() {
    if (emulator_) {
        Json response;
        std::string error;
        if (!emulator_->meshIdentityPublic(response, error)) return "ERR:" + error;
        const Json* peer = response.find("peer_id");
        const Json* key = response.find("public_key");
        if (!peer || !key || !peer->isString() || !key->isString()) return "ERR:invalid_mesh_identity";
        return peer->asString() + "\t" + key->asString();
    }
    std::string result = meshControlReply(settings_, "MESH_IDENTITY_PUBLIC", {}, 750);
    if (result.rfind("ERR\t", 0) == 0) result = "ERR:" + result.substr(4);
    return result;
}

std::string WonRuntime::meshIdentitySign(const std::string& transcript) {
    static const std::string prefix = "wonemu-game-connection-v1\n";
    if (transcript.size() <= prefix.size() || transcript.size() > 1024 ||
        transcript.compare(0, prefix.size(), prefix) != 0) return "ERR:invalid_transcript";
    if (emulator_) {
        Json response;
        std::string error;
        if (!emulator_->meshIdentitySign(transcript, response, error)) return "ERR:" + error;
        const Json* peer = response.find("peer_id");
        const Json* signature = response.find("signature");
        if (!peer || !signature || !peer->isString() || !signature->isString()) return "ERR:invalid_mesh_signature";
        return peer->asString() + "\t" + signature->asString();
    }
    std::string result = meshControlReply(settings_, "MESH_IDENTITY_SIGN", {transcript}, 750);
    if (result.rfind("ERR\t", 0) == 0) result = "ERR:" + result.substr(4);
    return result;
}

std::string WonRuntime::meshIdentityNonce() {
    if (emulator_) { Json response; std::string error; if (!emulator_->meshIdentityNonce(response, error)) return "ERR:" + error;
        const Json* nonce = response.find("nonce"); return nonce && nonce->isString() ? nonce->asString() : "ERR:invalid_nonce"; }
    std::string result = meshControlReply(settings_, "MESH_IDENTITY_NONCE", {}, 750);
    if (result.rfind("ERR\t", 0) == 0) result = "ERR:" + result.substr(4); return result;
}

std::string WonRuntime::meshIdentityVerify(const std::string& peer, const std::string& key,
                                           const std::string& transcript, const std::string& signature) {
    static const std::string prefix = "wonemu-game-connection-v1\n";
    if (transcript.size() <= prefix.size() || transcript.size() > 1024 || transcript.compare(0, prefix.size(), prefix) != 0)
        return "ERR:invalid_transcript";
    if (emulator_) { Json response; std::string error; if (!emulator_->meshIdentityVerify(peer, key, transcript, signature, response, error)) return "ERR:" + error;
        const Json* verified = response.find("verified"); return verified && verified->type() == Json::Type::Bool && verified->asBool() ? "1" : "0"; }
    std::string result = meshControlReply(settings_, "MESH_IDENTITY_VERIFY", {peer, key, transcript, signature}, 750);
    if (result.rfind("ERR\t", 0) == 0) result = "ERR:" + result.substr(4); return result;
}

std::string WonRuntime::meshGameTunnel(const std::string& peerId, uint16_t port) {
    if (emulator_) {
        Json response;
        std::string error;
        if (!emulator_->meshGameTunnel(peerId, port, response, error)) return "ERR:" + error;
        if (!port) return "1";
        const Json* address = response.find("address");
        const Json* route = response.find("game_route");
        if (!address || !route || !address->isString() || !route->isString()) return "ERR:invalid game tunnel reply";
        return address->asString() + "\t" + route->asString();
    }
    std::string result = port ? meshControlReply(settings_, "MESH_GAME_TUNNEL_OPEN", {peerId, std::to_string(port)}, 10500)
                              : meshControlReply(settings_, "MESH_GAME_TUNNEL_CLOSE", {peerId}, 2000);
    if (result.rfind("ERR\t", 0) == 0) result[3] = ':';
    return result;
}

std::string WonRuntime::meshServerList() {
    if (emulator_) return emulator_->meshServerListJson().dump();
    return meshControlReply(settings_, "MESH_SERVERS", {});
}

std::map<std::string, std::string> WonRuntime::meshServerOwners() {
    std::map<std::string, std::string> owners;
    try {
        const Json payload = Json::parse(meshServerList());
        const Json* servers = payload.find("servers");
        if (!servers || !servers->isArray()) return owners;
        for (const Json& item : servers->items()) {
            const Json* address = item.find("address");
            const Json* peer = item.find("peer_id");
            if (address && peer && address->isString() && peer->isString() &&
                !address->asString().empty() && !peer->asString().empty()) {
                auto [entry, inserted] = owners.emplace(address->asString(), peer->asString());
                if (!inserted && entry->second != peer->asString()) entry->second.clear();
            }
        }
    } catch (const WonError&) {
    }
    return owners;
}

std::string WonRuntime::ircServerList() {
    if (!enabled()) return "";
    try {
        auto entries = directoryLookup(settings_.directoryHost, settings_.directoryPort, "/Tribes2",
                                       settings_.connectTimeoutMs);
        std::string out;
        for (const ServiceEntity& e : entries) {
            if (e.name != "IRCServer") continue;
            if (!out.empty()) out += "\n";
            out += e.address + ":" + std::to_string(e.port);
        }
        return out;
    } catch (const WonError&) {
        return "";
    }
}

}  // namespace won
