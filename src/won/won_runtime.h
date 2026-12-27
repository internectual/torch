#pragma once
#include <chrono>
#include <vector>
// Torch's WON runtime: the bridge between the script natives (WONStartLogin,
// WONLoginResult, WONGetAuthInfo, GetIRCServerList ...) and the WON client and
// emulator. Mirrors what the retail executable does natively. Engine-free;
// won_natives.cpp binds it to TorqueScript.
#include "won/cd_key.h"
#include "won/won_client.h"
#include "won/won_emulator.h"

#include <atomic>
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <string>
#include <thread>

namespace won {

struct WonSettings {
    enum class Mode { Off, Local, Remote };
    Mode mode = Mode::Off;
    // remote: the directory to ask, and the root key to trust.
    std::string directoryHost = "127.0.0.1";
    int directoryPort = 15104;
    std::string verifierPath;  // verifier.der; defaults to <stateDir>/verifier.der
    // local: the embedded emulator.
    std::string stateDir;      // keys.json, verifier.der ... ("" = in-memory keys)
    std::string bind = "127.0.0.1", advertise = "127.0.0.1";
    int basePort = 15104;
    bool autoEnroll = true;
    bool tribesnextServerAuth = false;  // a dedicated server requires the T2CSRI exchange of its players
    bool refreshTribesnext = true;   // fetch/refresh a TribesNext account's key on login (local logins only)
    bool accountCreation = false;    // the stock Create Account dialog may create accounts
    // TribesNext: the T2CSRI client and server scripts, and where the account stores
    // (public.store / private.store) are looked up (the mod folders of the output and data dirs).
    bool tribesnext = true;
    std::string publicAddress;            // this server's public address for T2CSRI's man-in-the-middle check
    std::vector<std::string> storeDirs;
    uint32_t passwordIterations = 310000;  // PBKDF2 cost for new native accounts
    std::string masterSources = "tribesnext,lan";  // "tribesnext,lan,torque=host:port"
    std::string backends;               // ordered JSON backend list (overrides masterSources); "" = default
    bool meshSettings = false;         // explicit choices from the WON panel or torch.cfg
    bool meshAuth = false, meshMaster = false, meshCommunity = false, meshGameAuth = false;
    std::string meshSidecar, meshBootstrap, meshDefaultSidecar;
    std::string tribesnextMasterUrl = kTribesNextMasterUrl;
    CdKeyPolicy cdKeyPolicy = CdKeyPolicy::Optional;
    std::string cdKeyProduct = "Tribes2";
    std::vector<std::string> motdEditors;
    int connectTimeoutMs = 8000;
};

class WonRuntime {
public:
    static WonRuntime& instance();
    // Installs the embedded TribesNext scripts into the script engine; set by the natives
    // binding and run once WON is enabled (a later Apply from the dev panel runs it too).
    void setScriptInstaller(std::function<void()> installer) { installScripts_ = std::move(installer); }
    void runScriptInstaller() { if (installScripts_) installScripts_(); }
    ~WonRuntime() { shutdown(); }

    // Applies settings (starting the embedded emulator in Local mode). Returns
    // false with `error` if the emulator cannot start; the mode is then Off.
    bool configure(const WonSettings& settings, std::string* error = nullptr);
    // What configure() did beyond the plain mode, e.g. that a WON service already running on the ports
    // (t2launch's wonemu) is used instead of starting one. Empty when nothing to say.
    const std::string& note() const { return note_; }
    std::string meshLoginTicketPath() const;
    void shutdown();
    WonSettings::Mode mode() const { return settings_.mode; }
    bool enabled() const { return settings_.mode != WonSettings::Mode::Off; }
    const WonSettings& settings() const { return settings_; }
    Emulator* emulator() { return emulator_.get(); }

    // WONStartLogin / WONServerLogin: begin an asynchronous login.
    // editAcct: also fetch the account's email and send-info flag (the Edit Account dialog's values).
    void startLogin(const std::string& username, const std::string& password, bool serverLogin = false,
                    bool editAcct = false);
    // WONStartUpdateAccount: change the logged-in account's password, email and send-info flag.
    void startUpdateAccount(const std::string& password, const std::string& email, bool sendInfo);
    // WONStartEmailFetch / WONStartLoginInfoFetch: no mail is ever sent; reports the server's answer.
    void startEmailFetch(const std::string& loginOrEmail, bool byEmail);
    // WONStartCreateAccount: Local mode creates a native account (CD key policy
    // applies) and then logs in as it; other modes report that creation is unavailable.
    void startCreateAccount(const std::string& login, const std::string& warrior, const std::string& password,
                            const std::string& cdKey);
    // WONLoginResult(): "Waiting\t<text>" | "OK\t<code>\t<codeText>\t<error>" | "Error\t<code>\t<codeText>\t<error>"
    std::string loginResult();
    // WONUpdateCertificate(): log in again with the last credentials to renew
    // the certificate; false while one is running, when not logged in, or
    // after four renewals in ten minutes (the retail limit).
    bool updateCertificate();
    bool loggedIn() const;
    LoginOutcome lastLogin() const;

    // WONGetAuthInfo(): "" when not logged in.
    std::string authInfo() const;
    // queryMasterServer / queryMasterGameTypes against the directory's MasterServer
    // (the Torque master protocol over UDP). Empty on failure.
    // host:port of the directory's MasterServer; false when unreachable.
    bool masterAddress(std::string& address);
    // host:port of a directory service ("/TitanServers/DBProxy" ...).
    bool serviceAddress(const std::string& path, const std::string& name, std::string& host, int& port);
    std::vector<ServerAddress> masterList(const ListQuery& query);
    bool masterGameTypes(std::vector<std::string>& games, std::vector<std::string>& missions);
    // WONLoginIRC([token]): the CERT token, the answer to a challenge, or "OK"/"ERROR" for the reply.
    std::string loginIrc(const std::string& token);
    // Local-only wonemu control bridge for the P2P TribesNext proof exchange.
    std::string meshAuthExchangeBegin(const std::string& peerId, const std::string& certificate,
                                      const std::string& clientNonce);
    std::string meshAuthExchangeComplete(const std::string& challengeId, const std::string& proof);
    std::string meshIdentityPublic();
    std::string meshIdentitySign(const std::string& transcript);
    std::string meshIdentityNonce();
    std::string meshIdentityVerify(const std::string& peerId, const std::string& publicKey,
                                   const std::string& transcript, const std::string& signature);
    std::string meshGameTunnel(const std::string& peerId, uint16_t port);
    std::string meshServerList();
    // A present address with an empty owner is ambiguous.
    std::map<std::string, std::string> meshServerOwners();
    // GetIRCServerList(0): records "host:port".
    std::string ircServerList();

private:
    WonSettings settings_;
    std::string note_;
    std::unique_ptr<Emulator> emulator_;
    DsaKey root_;

    std::function<void()> installScripts_;
    mutable std::mutex mu_;
    std::thread worker_;
    bool running_ = false, haveResult_ = false;
    std::string lastUser_, lastPassword_;
    bool lastServerLogin_ = false;
    std::vector<std::chrono::steady_clock::time_point> certificateUpdates_;
    LoginOutcome outcome_;
    void joinWorker();
    void failNow(int status, const std::string& code, const std::string& error);
    void failDb(int status, const std::string& text);
    void runAsync(std::function<LoginOutcome()> job);
    bool dbproxyAddress(std::string& host, int& port);
};

// Value of a WONGetAuthInfo() record set for an identity (record 0: warrior,
// two reserved fields, guid; record 1: tribe count; then one record per tribe).
std::string formatAuthInfo(const LoginOutcome& login);

}  // namespace won
