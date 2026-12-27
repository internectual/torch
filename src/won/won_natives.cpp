#include "core/hook_options.h"
#include "won/won_natives.h"

#include "script/script_engine.h"
#include "core/console.h"
#include "script/torquescript.h"
#include "won/tribesnext.h"
#include "won/tribesnext_native.h"
#include "won/tribesnext_scripts.h"
#include "won/credential_script.h"
#include "won/credential_store.h"
#include "won/won_runtime.h"

#include "won/hash.h"

#include <chrono>
#include <cctype>
#include <map>
#include <mutex>
#include <optional>

namespace won {

namespace {

// The unlocked TribesNext account the client answers T2CSRI challenges with.
std::mutex g_tnMutex;
std::optional<AccountCredentials> g_tnCredentials;

// The account of the last ordinary login, held until its result arrives. The stock script saves a
// password itself (LoginPasswordBox.savePassword(), after a successful login with REMEMBER PASSWORD
// ticked); this is only for the other half: a successful login with the box unticked drops any
// password saved earlier, and a failed attempt leaves it alone.
struct PendingLogin {
    bool set = false;
    std::string user;
};
PendingLogin g_pendingLogin;

bool meshAuthContextMatches(const AccountCertificate& identity, const std::string& serverPeerId,
                            const std::string& clientNonce, const std::string& serverNonce,
                            const std::string& response) {
    if (serverPeerId.empty() || serverPeerId.size() > 256 ||
        serverPeerId.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != std::string::npos ||
        clientNonce.size() != 64 || serverNonce.size() != 64 || response.empty() || response.size() > 2048)
        return false;
    try {
        const BigInt client = BigInt::fromHex(clientNonce), server = BigInt::fromHex(serverNonce);
        if (client.isZero() || server.isZero()) return false;
        std::string clientLower = clientNonce, serverLower = serverNonce;
        for (char& c : clientLower) c = (char)std::tolower((unsigned char)c);
        for (char& c : serverLower) c = (char)std::tolower((unsigned char)c);
        const std::string fingerprint = hexEncode(sha256(toBytes(identity.wireText)));
        std::string transcript("wonemu-mesh-auth-v1\0", sizeof("wonemu-mesh-auth-v1\0") - 1);
        transcript += serverPeerId;
        transcript.push_back('\0');
        transcript += clientLower;
        transcript.push_back('\0');
        transcript += serverLower;
        transcript.push_back('\0');
        transcript += fingerprint;
        const BigInt range = identity.modulus - BigInt(3);
        if (range <= BigInt(0)) return false;
        const BigInt expected = BigInt::fromBytesBE(sha256(toBytes(transcript))) % range + BigInt(2);
        const BigInt actual = BigInt::fromHex(response);
        return actual < identity.modulus && actual == expected;
    } catch (const WonError&) {
        return false;
    }
}

void finishPendingLogin(const std::string& result) {
    if (!g_pendingLogin.set) return;
    const bool ok = result.rfind("OK", 0) == 0;
    if (!ok && result.rfind("Error", 0) != 0) return;  // still waiting
    PendingLogin login = std::move(g_pendingLogin);
    g_pendingLogin = PendingLogin{};
    if (ok && !Console::instance().getBoolVariable("pref::RememberPassword", false))
        CredentialStore::instance().forget(login.user);
}

// A TribesNext server does the T2CSRI exchange for players without a WON certificate. The
// handlers go in once the server scripts have loaded (a dedicated server only: a hosting
// player's own connection would otherwise be challenged too).
const char* const kServerBootstrap = R"(
function t2launch_tnServerBoot() {
 if (!isObject(ServerGroup)) { schedule(1000, 0, "t2launch_tnServerBoot"); return; }
 if ($Host::Dedicated && hook_option("server.tribesnext_auth") $= "1") t2launch_tnInstallServer();
}
t2launch_tnServerBoot();
)";

}  // namespace

std::string authenticateMeshPeer(const std::string& peerId) {
    if (peerId.empty() || peerId.size() > 256 ||
        peerId.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != std::string::npos)
        return "ERR:invalid_peer_id";
    AccountCredentials credentials;
    {
        std::lock_guard<std::mutex> lock(g_tnMutex);
        if (!g_tnCredentials || !verifyCertificate(g_tnCredentials->certificate.wireText))
            return "ERR:locked_or_invalid_identity";
        credentials = *g_tnCredentials;
    }
    std::string clientNonce;
    try { clientNonce = hexEncode(randomBytes(32)); }
    catch (const WonError&) { return "ERR:secure_random_unavailable"; }
    WonRuntime& runtime = WonRuntime::instance();
    const std::string challenge = runtime.meshAuthExchangeBegin(
        peerId, credentials.certificate.wireText, clientNonce);
    if (challenge.rfind("ERR:", 0) == 0) return challenge;
    std::vector<std::string> fields;
    size_t start = 0;
    while (start <= challenge.size()) {
        const size_t end = challenge.find('\t', start);
        fields.push_back(challenge.substr(start, end == std::string::npos ? end : end - start));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    if (fields.size() != 4 || fields[1] != peerId || fields[2].size() != 64 || fields[3].empty())
        return "ERR:invalid_mesh_challenge";
    std::string proof;
    try { proof = decryptChallengeHex(credentials, fields[3]); }
    catch (const WonError&) { return "ERR:challenge_invalid"; }
    if (!meshAuthContextMatches(credentials.certificate, peerId, clientNonce, fields[2], proof))
        return "ERR:challenge_context_mismatch";
    return runtime.meshAuthExchangeComplete(fields[0], proof);
}

void registerWonNatives(TorqueScript& ts) {
    auto arg = [](const std::vector<VMValue>& a, size_t i) { return i < a.size() ? a[i].toString() : std::string(); };

    ts.registerNative("WONInit", [](const auto&) -> VMValue { return VMValue(1); });
    ts.registerNative("WONDisableFutureCalls", [](const auto&) -> VMValue { return VMValue(1); });

    // Login: with the WON runtime off there is no account service, so a login
    // completes at once and the stock success path takes over.
    ts.registerNative("WONLoginResult", [](const auto&) -> VMValue {
        WonRuntime& w = WonRuntime::instance();
        if (!w.enabled()) return VMValue(std::string("OK\t0\t\t"));
        std::string result = w.loginResult();
        finishPendingLogin(result);
        return VMValue(result);
    });
    // WONSavedPassword(name): the password remembered for that account, or "".
    ts.registerNative("WONSavedPassword", [arg](const auto& a) -> VMValue {
        const auto saved = CredentialStore::instance().load(arg(a, 0));
        return VMValue(saved ? *saved : std::string());
    });
    // GuiLoginPasswordCtrl::savePassword: the engine's half of REMEMBER PASSWORD. The stock script calls it on
    // LoginPasswordBox (or EA_NewPassword while editing an account) once a login has succeeded. The control's
    // bound variable holds the password, and $LoginName is the account.
    ts.registerNative("GuiLoginPasswordCtrl::savePassword", [&ts, arg](const auto& a) -> VMValue {
        std::string variable = "$LoginPassword";
        if (const ScriptObject* control = ScriptEngine::instance().findObject(arg(a, 0).c_str())) {
            const auto field = control->fields.find("variable");
            if (field != control->fields.end() && !field->second.toString().empty()) variable = field->second.toString();
        }
        const std::string user = ts.getGlobal("$LoginName").toString();
        const std::string password = ts.getGlobal(variable).toString();
        std::string where;
        if (!CredentialStore::validUser(user) || !CredentialStore::validPassword(password)) {
            Console::instance().printf(LogLevel::Warn, "Login: nothing to remember (no account name or password)");
        } else if (CredentialStore::instance().save(user, password, &where)) {
            Console::instance().printf(LogLevel::Info, "Login: password remembered for %s (%s)", user.c_str(), where.c_str());
        } else {
            Console::instance().printf(LogLevel::Warn, "Login: could not remember the password");
        }
        return VMValue(1);
    });
    ts.registerNative("WONForgetSavedPassword", [arg](const auto& a) -> VMValue {
        CredentialStore::instance().forget(arg(a, 0));
        return VMValue(1);
    });
    ts.registerNative("WONStartLogin", [arg](const auto& a) -> VMValue {
        WonRuntime& w = WonRuntime::instance();
        const bool editAcct = arg(a, 2) == "1" || arg(a, 2) == "true";
        if (w.enabled()) w.startLogin(arg(a, 0), arg(a, 1), false, editAcct);
        // The Edit Account login is not a game login; only a real one may be remembered.
        g_pendingLogin = PendingLogin{};
        if (w.enabled() && !editAcct && CredentialStore::validUser(arg(a, 0)) && CredentialStore::validPassword(arg(a, 1)))
            g_pendingLogin = PendingLogin{true, arg(a, 0)};
        return VMValue(1);
    });
    ts.registerNative("WONServerLogin", [arg](const auto& a) -> VMValue {
        WonRuntime& w = WonRuntime::instance();
        if (w.enabled()) {
            w.startLogin("", "", true);
        } else if (a.size() >= 2) {
            Console::instance().setVariable("WON::username", arg(a, 0).c_str());
            Console::instance().setVariable("WON::password", arg(a, 1).c_str());
        }
        return VMValue(1);
    });
    ts.registerNative("WONStartCreateAccount", [arg](const auto& a) -> VMValue {
        WonRuntime& w = WonRuntime::instance();
        if (w.enabled()) w.startCreateAccount(arg(a, 0), arg(a, 1), arg(a, 2), arg(a, 3));
        return VMValue(1);
    });
    // Edit Account and the forgotten login/password fetches (DBProxy).
    ts.registerNative("WONStartUpdateAccount", [arg](const auto& a) -> VMValue {
        WonRuntime& w = WonRuntime::instance();
        const std::string flag = arg(a, 2);
        if (w.enabled()) w.startUpdateAccount(arg(a, 0), arg(a, 1), flag == "1" || flag == "true");
        return VMValue(1);
    });
    ts.registerNative("WONStartEmailFetch", [arg](const auto& a) -> VMValue {
        WonRuntime& w = WonRuntime::instance();
        if (w.enabled()) w.startEmailFetch(arg(a, 0), false);
        return VMValue(1);
    });
    ts.registerNative("WONStartLoginInfoFetch", [arg](const auto& a) -> VMValue {
        WonRuntime& w = WonRuntime::instance();
        if (w.enabled()) w.startEmailFetch(arg(a, 0), true);
        return VMValue(1);
    });

    ts.registerNative("WONGetAuthInfo", [](const auto&) -> VMValue {
        return VMValue(WonRuntime::instance().authInfo());
    });
    // WONLoginIRC() -> CERT token; WONLoginIRC(challenge) -> response; WONLoginIRC(reply) -> OK/ERROR.
    ts.registerNative("WONLoginIRC", [arg](const auto& a) -> VMValue {
        WonRuntime& w = WonRuntime::instance();
        return VMValue(w.enabled() ? w.loginIrc(arg(a, 0)) : std::string("ERROR"));
    });
    // IRCGetTriple(nick): "name", "tag", "append" for a WON IRC name of the form name^tag (a trailing ^ appends).
    ts.registerNative("IRCGetTriple", [arg](const auto& a) -> VMValue {
        const std::string nick = arg(a, 0);
        const size_t caret = nick.find('^');
        if (caret == std::string::npos) return VMValue(nick + "\t\t0");
        std::string tag = nick.substr(caret + 1);
        bool append = !tag.empty() && tag.back() == '^';
        if (append) tag.pop_back();
        return VMValue(nick.substr(0, caret) + "\t" + tag + "\t" + (append ? "1" : "0"));
    });
    // ---- TribesNext / T2CSRI natives (what t2launch's hook adds to the executable) ----
    ts.registerNative("hook_sha1", [arg](const auto& a) -> VMValue { return VMValue(sha1Hex(arg(a, 0))); });
    ts.registerNative("hook_rand64", [](const auto&) -> VMValue { return VMValue(rand64Hex()); });
    ts.registerNative("hook_rsa_mod_exp", [arg](const auto& a) -> VMValue {
        const std::string r = rsaModExpHex(arg(a, 0), arg(a, 1), arg(a, 2));
        return VMValue(r.empty() ? std::string("ERR:rsa") : r);
    });
    ts.registerNative("hook_tn_ipv4_hex", [arg](const auto& a) -> VMValue { return VMValue(ipv4Hex(arg(a, 0))); });
    ts.registerNative("hook_tn_hex_ipv4", [arg](const auto& a) -> VMValue { return VMValue(hexIpv4(arg(a, 0))); });
    ts.registerNative("hook_tn_verify_cert", [arg](const auto& a) -> VMValue {
        return VMValue(std::string(verifyCertificate(arg(a, 0)) ? "1" : "0"));
    });
    // Diagnostics only.
    // The T2CSRI steps go to the log, so a refused join says how far the handshake got.
    for (const char* name : {"hook_tn_trace", "hook_tn_join_trace", "hook_tn_ip_trace"})
        ts.registerNative(name, [name, arg](const auto& a) -> VMValue {
            std::string text;
            for (size_t i = 0; i < a.size(); ++i) text += (i ? " " : "") + arg(a, i);
            Console::instance().printf(LogLevel::Info, "T2CSRI %s: %s", name + 5, text.c_str());
            return VMValue(std::string(""));
        });
    ts.registerNative("hook_option", [arg](const auto& a) -> VMValue {
        if (arg(a, 0) == "server.public_address")
            return VMValue(HookOptions::instance().serverPublicAddress(WonRuntime::instance().settings().publicAddress));
        if (HookOptions::instance().known(arg(a, 0))) return VMValue(HookOptions::instance().get(arg(a, 0)));
        // Server-side T2CSRI authentication is opt-in (t2launch's server.tribesnext_auth): it refuses clients that
        // present no TribesNext account, which is every client of a plain local server.
        if (arg(a, 0) == "server.tribesnext_auth") return VMValue(std::string(WonRuntime::instance().settings().tribesnextServerAuth ? "1" : "0"));
        return VMValue(std::string());
    });
    // hook_tn_unlock(name, password): unlock an account from the stores in the mod folders.
    ts.registerNative("hook_tn_unlock", [arg](const auto& a) -> VMValue {
        const std::string user = arg(a, 0), password = arg(a, 1);
        const WonSettings& settings = WonRuntime::instance().settings();
        auto unlockFrom = [&](const std::string& dir) {
            try {
                AccountCredentials c = unlockAccount(dir + "/public.store", dir + "/private.store", user, password);
                std::lock_guard<std::mutex> lock(g_tnMutex);
                g_tnCredentials = c;
                return true;
            } catch (const WonError&) {
                return false;
            }
        };
        bool installedSomewhere = false;
        Console::instance().printf(LogLevel::Info, "TribesNext: unlocking %s from %zu store folder(s)", user.c_str(), settings.storeDirs.size());
        for (const std::string& dir : settings.storeDirs) {
            if (unlockFrom(dir)) {
                Console::instance().printf(LogLevel::Info, "TribesNext: unlocked %s from %s", user.c_str(), dir.c_str());
                return VMValue(std::string("ok"));
            }
            installedSomewhere = installedSomewhere || privateStoreContains(dir + "/private.store", user);
        }
        // The account is not installed here: with "fetch/refresh" on, ask TribesNext for its key (the T2CSRI
        // RECOVER request) and install it in the first store folder. A failure is not retried for a few minutes.
        if (!installedSomewhere && settings.refreshTribesnext && !settings.storeDirs.empty()) {
            static std::mutex failMutex;
            static std::map<std::string, std::chrono::steady_clock::time_point> failures;
            const std::string attempt = user + "\n" + sha1Hex(password);
            const auto now = std::chrono::steady_clock::now();
            {
                std::lock_guard<std::mutex> lock(failMutex);
                auto it = failures.find(attempt);
                if (it != failures.end() && it->second > now) return VMValue(std::string("failed"));
            }
            const std::string& dir = settings.storeDirs.front();
            try {
                recoverAccount(user, password, dir + "/public.store", dir + "/private.store", tcpAccountServer("", 0, 8000));
                Console::instance().printf(LogLevel::Info, "TribesNext: installed the account key for %s in %s", user.c_str(), dir.c_str());
                if (unlockFrom(dir)) return VMValue(std::string("ok"));
            } catch (const WonError& e) {
                Console::instance().printf(LogLevel::Warn, "TribesNext: could not fetch the account key for %s: %s", user.c_str(), e.what());
            }
            std::lock_guard<std::mutex> lock(failMutex);
            failures[attempt] = now + std::chrono::minutes(5);
        }
        Console::instance().printf(LogLevel::Warn, "TribesNext: could not unlock %s (%s)", user.c_str(),
                                   installedSomewhere ? "the stored key did not open with that password" : "no key stored for that name");
        return VMValue(std::string("failed"));
    });
    ts.registerNative("hook_tn_clear", [](const auto&) -> VMValue {
        std::lock_guard<std::mutex> lock(g_tnMutex);
        g_tnCredentials.reset();
        return VMValue(std::string(""));
    });
    ts.registerNative("hook_tn_certificate_length", [](const auto&) -> VMValue {
        std::lock_guard<std::mutex> lock(g_tnMutex);
        return VMValue(std::to_string(g_tnCredentials ? g_tnCredentials->certificate.wireText.size() : 0));
    });
    ts.registerNative("hook_tn_certificate_chunk", [arg](const auto& a) -> VMValue {
        std::lock_guard<std::mutex> lock(g_tnMutex);
        if (!g_tnCredentials) return VMValue(std::string(""));
        const size_t offset = (size_t)std::max(0, atoi(arg(a, 0).c_str()));
        const std::string& t = g_tnCredentials->certificate.wireText;
        return VMValue(offset < t.size() ? t.substr(offset, 200) : std::string());
    });
    ts.registerNative("hook_tn_decrypt", [arg](const auto& a) -> VMValue {
        std::lock_guard<std::mutex> lock(g_tnMutex);
        return VMValue(g_tnCredentials ? decryptChallengeHex(*g_tnCredentials, arg(a, 0)) : std::string());
    });
    // Mesh authentication uses the installed TribesNext key without exposing
    // it. The caller must supply the peer ID reported by the authenticated
    // libp2p connection, plus the server's fresh nonce and encrypted challenge.
    ts.registerNative("mesh_auth_begin", [arg](const auto& a) -> VMValue {
        if (arg(a, 0) != "tribesnext") return VMValue(std::string("ERR:unsupported_account_kind"));
        std::lock_guard<std::mutex> lock(g_tnMutex);
        if (!g_tnCredentials) return VMValue(std::string("ERR:locked"));
        if (!verifyCertificate(g_tnCredentials->certificate.wireText))
            return VMValue(std::string("ERR:invalid_identity"));
        try {
            return VMValue(hexEncode(randomBytes(32)));
        } catch (const WonError&) {
            return VMValue(std::string("ERR:secure_random_unavailable"));
        }
    });
    ts.registerNative("mesh_auth_respond", [arg](const auto& a) -> VMValue {
        const std::string serverPeerId = arg(a, 0), clientNonce = arg(a, 1), serverNonce = arg(a, 2);
        const std::string ciphertext = arg(a, 3), accountKind = arg(a, 4);
        if (accountKind != "tribesnext") return VMValue(std::string("ERR:unsupported_account_kind"));
        if (serverPeerId.empty() || serverPeerId.size() > 256 || ciphertext.empty() || ciphertext.size() > kMaxRsaHexChars)
            return VMValue(std::string("ERR:invalid_input"));
        std::lock_guard<std::mutex> lock(g_tnMutex);
        if (!g_tnCredentials) return VMValue(std::string("ERR:locked"));
        if (!verifyCertificate(g_tnCredentials->certificate.wireText))
            return VMValue(std::string("ERR:invalid_identity"));
        try {
            const std::string proof = decryptChallengeHex(*g_tnCredentials, ciphertext);
            if (!meshAuthContextMatches(g_tnCredentials->certificate, serverPeerId,
                                        clientNonce, serverNonce, proof))
                return VMValue(std::string("ERR:challenge_context_mismatch"));
            return VMValue(proof);
        } catch (const WonError&) {
            return VMValue(std::string("ERR:challenge_invalid"));
        }
    });
    ts.registerNative("mesh_auth_start", [arg](const auto& a) -> VMValue {
        if (arg(a, 1) != "tribesnext") return VMValue(std::string("ERR:unsupported_account_kind"));
        const std::string peerId = arg(a, 0);
        if (peerId.empty() || peerId.size() > 256) return VMValue(std::string("ERR:invalid_peer_id"));
        std::string certificate;
        {
            std::lock_guard<std::mutex> lock(g_tnMutex);
            if (!g_tnCredentials || !verifyCertificate(g_tnCredentials->certificate.wireText))
                return VMValue(std::string("ERR:locked_or_invalid_identity"));
            certificate = g_tnCredentials->certificate.wireText;
        }
        std::string nonce;
        try { nonce = hexEncode(randomBytes(32)); }
        catch (const WonError&) { return VMValue(std::string("ERR:secure_random_unavailable")); }
        const std::string exchange = WonRuntime::instance().meshAuthExchangeBegin(peerId, certificate, nonce);
        if (exchange.rfind("ERR", 0) == 0) return VMValue(exchange);
        return VMValue(nonce + "\t" + exchange);
    });
    ts.registerNative("mesh_auth_finish", [arg](const auto& a) -> VMValue {
        const std::string challengeId = arg(a, 0), proof = arg(a, 1);
        if (challengeId.empty() || proof.empty() || proof.size() > 4096)
            return VMValue(std::string("ERR:invalid_input"));
        return VMValue(WonRuntime::instance().meshAuthExchangeComplete(challengeId, proof));
    });
    ts.registerNative("mesh_server_list", [](const auto&) -> VMValue {
        return VMValue(WonRuntime::instance().meshServerList());
    });
    ts.registerNative("mesh_identity_public", [](const auto&) -> VMValue {
        return VMValue(WonRuntime::instance().meshIdentityPublic());
    });
    ts.registerNative("mesh_identity_sign", [](const auto& a) -> VMValue {
        const std::string transcript = a.empty() ? std::string() : a[0].toString();
        return VMValue(WonRuntime::instance().meshIdentitySign(transcript));
    });
    ts.registerNative("mesh_identity_nonce", [](const auto&) -> VMValue {
        return VMValue(WonRuntime::instance().meshIdentityNonce());
    });
    ts.registerNative("mesh_identity_verify", [](const auto& a) -> VMValue {
        auto arg = [&](size_t i) { return i < a.size() ? a[i].toString() : std::string(); };
        return VMValue(WonRuntime::instance().meshIdentityVerify(arg(0), arg(1), arg(2), arg(3)));
    });
    ts.registerNative("mesh_authenticate_peer", [](const auto& a) -> VMValue {
        const std::string result = authenticateMeshPeer(a.empty() ? std::string() : a[0].toString());
        if (result.rfind("ERR:", 0) == 0) return VMValue(result);
        const std::string peerId = a.empty() ? std::string() : a[0].toString();
        Console::instance().setVariable("meshAuthIdentity", result.c_str());
        Console::instance().setVariable("meshAuthPeerId", peerId.c_str());
        return VMValue(result);
    });
    ts.registerNative("t2launch_tnInstallServer", [&ts](const auto&) -> VMValue {
        ts.execute(kTribesNextServerCoreScript, "tribesnext_server_core");
        ts.execute(kTribesNextServerScript, "tribesnext_server");
        Console::instance().printf(LogLevel::Info, "TribesNext: T2CSRI server authentication installed");
        return VMValue(1);
    });
    // The client handlers go in as soon as WON is on; the server half waits for the server scripts.
    WonRuntime::instance().setScriptInstaller([&ts] {
        static bool installed = false;
        if (installed) return;
        installed = true;
        ts.execute(kTribesNextClientScript, "tribesnext_client");
        ts.execute(kServerBootstrap, "tribesnext_server_boot");
    });
    if (WonRuntime::instance().enabled() && WonRuntime::instance().settings().tribesnext)
        WonRuntime::instance().runScriptInstaller();
    if (WonRuntime::instance().enabled()) ts.execute(kCredentialPrefillScript, "credential_prefill");

    ts.registerNative("GetIRCServerList", [](const auto&) -> VMValue {
        return VMValue(WonRuntime::instance().ircServerList());
    });
}

bool tribesnextUnlockedAccount(AccountCredentials& out) {
    std::lock_guard<std::mutex> lock(g_tnMutex);
    if (!g_tnCredentials) return false;
    out = *g_tnCredentials;
    return true;
}

}  // namespace won
