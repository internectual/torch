#pragma once
// The WON emulator core: owns the keys, the auth-session registry and the
// network services (directory, auth; DBProxy, IRC and master follow). Port of
// wonemu.py's `Emulator`. No engine dependencies, so it runs inside Torch's
// client or dedicated server, or standalone in tests.
#include "won/community_store.h"
#include "won/won_accounts.h"
#include "won/tribesnext_robot.h"
#include "won/won_backends.h"
#include "won/won_directory.h"
#include "won/cd_key.h"
#include "won/won_master.h"
#include "won/won_traffic.h"
#include "won/won_wire.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <optional>
#include <set>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace won {

struct EmulatorConfig {
    std::string bind = "127.0.0.1";       // address the listeners bind
    std::string advertise = "127.0.0.1";  // address the directory hands out
    int basePort = 15104;                 // directory; auth/dbproxy/irc/master follow; 0 = ephemeral
    // Per-service ports (directory, auth, dbproxy, irc, master); -1 takes basePort + offset.
    int ports[5] = {-1, -1, -1, -1, -1};
    bool emptyDirectory = false;          // serve successful directory queries with no entities
    std::string stateDir;                 // keys.json, verifier.der ... (empty: in-memory keys)
    bool nativeAuthProfile = false;
    // Dedicated servers log in as Tribes2Server/Tribes2Server and are always accepted.
    bool acceptServerLogin = true;
    int authSessionSeconds = 3600;
    // Password hashing cost for new native accounts (t2launch: 310000); tests lower it.
    uint32_t passwordIterations = 310000, minVerifyIterations = 100000;
    // Master-server sources, e.g. "tribesnext,lan,torque=host:port" (wonemu --master-sources).
    std::string masterSources = "lan";
    // Ordered backends (tribesnext / native / torque). Empty: derived from masterSources with
    // the native accounts only, as before. autoBackends installs the account backends the
    // list names (tests add their own).
    std::vector<Backend> backends;
    bool autoBackends = false;
    bool autoEnroll = false;              // native: an unknown login name enrolls itself
    bool refreshTribesnext = false;       // fetch/refresh a TribesNext account's key on login
    // How the TribesNext account server is reached for RECOVER / NAME / SIGN; empty uses the real server.
    AccountServerExchange accountServer;
    std::vector<std::string> tribesnextStoreDirs;  // folders holding public.store / private.store
    std::string communityDb;              // default <stateDir>/community.sqlite3
    std::optional<Group> rootGroup;       // retail clients: the group embedded in their binary
    std::string tribesnextMasterUrl = kTribesNextMasterUrl;
    // Stock Create Account dialog: allowed, and how strictly the CD key is checked.
    bool accountCreation = true;
    std::string clientBinary;             // retail client the root group was read from (identity only)
    std::string implementation;           // identifies this build in the identity report
    CdKeyPolicy cdKeyPolicy = CdKeyPolicy::Optional;
    std::string cdKeyProduct = "Tribes2";
    // Native accounts that may edit the MOTD and any news article (case-insensitive).
    std::vector<std::string> motdEditors;
    std::string defaultMotd = "Welcome to the local Tribes 2 community server.";
    // The TribesNext robot API: its base URL and (for tests) a transport that replaces HTTP.
    std::string robotBaseUrl = kRobotBaseUrl;
    std::shared_ptr<RobotTransport> robotTransport;
};

struct AuthSession {
    std::string username;
    uint32_t userId = 0;
    // The community and chat backends chosen for this login (Emulator::sessionBackends).
    std::string community = "native";  // "native" | "tribesnext" | "" (none)
    std::string chatKind, chatAddress;
    std::shared_ptr<AccountCredentials> tribesnext;  // the unlocked account key of a TribesNext login
    Bytes sessionKey, reply;
    DsaKey clientKey;
    std::string provider;
    std::chrono::steady_clock::time_point created;
};

// A DBProxy peer session: the Auth1 session's account plus the Blowfish key the
// 0x32..0x35 exchange agreed (the server's challenge) and the message counters.
struct PeerSession {
    Bytes key;
    std::string username, provider;
    uint32_t userId = 0;
    uint32_t clientSequence = 0, serverSequence = 0;
    std::chrono::steady_clock::time_point created;
};

// Fields of the stock Create Account / Edit Account requests.
struct StockAccountFields {
    std::string login, password, email, cdKey, warrior;
    bool sendInfo = false;
};

// DBProxy status codes the stock script turns into messages.
constexpr int kDbDbError = -2800, kDbShowText = -2801, kDbNoModule = -2802, kDbUserExists = -2803,
              kDbInvalidUserName = -2804, kDbUserDoesNotExist = -2806, kDbInvalidCdKey = -2807;

class IrcHub;

class Emulator {
public:
    explicit Emulator(EmulatorConfig config = {});
    ~Emulator() { stop(); }

    // Keys: provisioned in stateDir, or generated in memory when it is empty.
    // Throws WonError on a bind failure.
    void start();
    void stop();
    bool running() const { return running_; }

    const EmulatorConfig& config() const { return config_; }
    const Keys& keys() const { return keys_; }
    // The root public key a client must trust to verify this emulator's key blocks.
    DsaKey rootPublic() const;
    ServicePorts ports() const { return ports_; }

    // Auth backends are tried in order; the first Valid answer wins.
    void addBackend(std::shared_ptr<AccountBackend> backend);
    AuthResult authenticate(const std::string& username, const std::string& password, bool fromThisMachine);

    void registerAuthSession(const std::string& ip, AuthSession session);
    bool findAuthSession(const std::string& ip, AuthSession& out);
    void dropAuthSession(const std::string& ip);
    std::vector<std::pair<std::string, AuthSession>> authSessions();

    MasterService& master() { return master_; }
    TrafficLog& log() { return log_; }
    const std::vector<Backend>& backends() const { return backends_; }
    // The report a launcher probes with (wonemu.py identity()), as compact JSON.
    std::string identityJson() const;
    // Control: STOP asks the owner of the process to shut the emulator down.
    void requestStop();
    void waitForStop();
    bool stopRequested() const { return stop_; }
    std::string advertisedAddress() const { return advertise_; }
    // The community database (accounts, profiles, news ...); in memory when stateDir is empty.
    std::shared_ptr<CommunityStore> community() { return community_; }
    // ---- DBProxy support ----
    const DsaKey& dbproxyKey() const { return dbproxyKey_; }
    bool openPeerSession(const std::string& ip, const Bytes& key, const AuthSession& auth);
    bool peerSession(const std::string& ip, PeerSession& out);
    // Counts one client message: false if `sequence` does not exceed the last one.
    bool advancePeerSequence(const std::string& ip, uint32_t sequence, uint32_t& replySequence);
    bool accountExists(const std::string& username);
    // A player's WON GUID (wonemu auth_user_id): a native account's stored GUID for a local login, else a
    // TribesNext certificate GUID from public.store, else the native one, else the name-derived default.
    uint32_t authUserId(const std::string& username, const std::string& provider = "");
    uint32_t accountUserId(const std::string& username) { return authUserId(username, ""); }
    // The lower-case names a query may refer to: installed TribesNext accounts, native accounts and `extra`.
    std::set<std::string> knownAccountNames(const std::string& extra);
    // Create Account: returns (status, text); status 0 is success.
    std::pair<int, std::string> createStockAccount(const StockAccountFields& fields, bool thisMachine);
    std::pair<int, std::string> updateStockAccount(const PeerSession& peer, const StockAccountFields& fields);
    // Installs a TribesNext account missing here (failures are not retried for a few minutes); returns
    // "refreshed", "failed", "store_missing" or "recently_failed".
    std::string recoverTribesnextAccount(const std::string& username, const std::string& password);
    std::string refreshTribesnextAccount(const std::string& username, const std::string& password);
    bool isMotdEditor(const std::string& username, const std::string& provider) const;
    // The memberships the Auth2 AuthInfo embeds (a lookup failure yields none).
    std::vector<AuthTribe> authInfoTribes(const std::string& username, const std::string& provider,
                                          const AccountCredentials* tribesnext = nullptr);
    // The community and chat backend of a login, in IRC priority order (wonemu session_backends).
    void sessionBackends(const std::string& provider, bool hasTribesNextCredentials, std::string& community,
                         std::string& chatKind, std::string& chatAddress) const;
    // Whether a TribesNext community session also sees the native records.
    bool mergesNativeCommunity(const std::string& community) const;
    RobotClient& robot() { return *robot_; }

    // ---- IRC presence (who is online) ----
    void updateIrcPresence(int64_t userId, uint64_t connection, bool online);
    std::set<int64_t> onlineUserIds();
    IrcHub& irc() { return *irc_; }
    uint64_t nextConnectionId() { return ++connectionCounter_; }

    size_t authConnections() const { return authServer_.activeConnections(); }

private:
    friend void handleAuthConnection(Emulator&, FrameSocket&, const std::string&);
    void logResult(const char* event, const char* result);
    EmulatorConfig config_;
    Keys keys_;
    ServicePorts ports_;
    bool running_ = false;
    DirectoryRecords records_;
    TcpServer directoryServer_, authServer_, dbproxyServer_, ircServer_;
    DsaKey dbproxyKey_;
    std::map<std::string, PeerSession> peers_;
    std::map<int64_t, std::set<uint64_t>> presence_;
    std::shared_ptr<IrcHub> irc_;
    std::atomic<uint64_t> connectionCounter_{0};
    MasterService master_;
    std::shared_ptr<RobotClient> robot_;
    TrafficLog log_;
    std::vector<Backend> backends_;
    std::string advertise_, communityDbPath_;
    std::mutex stopMu_;
    std::condition_variable stopCv_;
    bool stop_ = false;
    std::shared_ptr<CommunityStore> community_;
    std::mutex mu_;
    Bytes recoverySecret_;
    std::mutex recoveryMu_;
    std::map<std::pair<std::string, Bytes>, std::chrono::steady_clock::time_point> recoveryFailures_;
    std::vector<std::shared_ptr<AccountBackend>> accountBackends_;
    std::map<std::string, AuthSession> sessions_;
};

// Server-side auth connection handler (won_auth.cpp).
void handleAuthConnection(Emulator& emulator, FrameSocket& socket, const std::string& peerIp);

}  // namespace won
