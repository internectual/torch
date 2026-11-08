// Emulator auth + directory loopback: Torch's WON client against Torch's WON server.
#include "won/won_accounts.h"
#include "won/won_client.h"
#include "won/won_emulator.h"

#include <cstdio>
#include <fstream>
#include <memory>
#include <sstream>
#include <unistd.h>

using namespace won;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)

int main() {
    EmulatorConfig cfg;
    cfg.basePort = 0;  // ephemeral ports
    char logDir[] = "/tmp/torch-won-log-XXXXXX";
    CHECK(mkdtemp(logDir));
    cfg.stateDir = logDir;  // traffic.jsonl lives here
    cfg.passwordIterations = cfg.minVerifyIterations = 1000;
    Emulator emu(cfg);
    auto accounts = std::make_shared<NativeAccounts>(emu.community());
    CHECK(accounts->createAccount("Warrior One", "s3cret"));
    CHECK(!accounts->createAccount("warrior one", "other"));
    emu.addBackend(accounts);
    emu.start();

    // Directory: the auth entry points at the running auth service.
    auto entries = directoryLookup("127.0.0.1", emu.ports().directory, "/TitanServers/Auth");
    CHECK(entries.size() == 1 && entries[0].name == "AuthServer" && entries[0].port == emu.ports().auth);
    CHECK(entries[0].address == "127.0.0.1");
    auto tribes2 = directoryLookup("127.0.0.1", emu.ports().directory, "/Tribes2");
    CHECK(tribes2.size() == 2 && tribes2[0].name == "IRCServer" && tribes2[1].name == "MasterServer");
    bool threw = false;
    try { directoryLookup("127.0.0.1", emu.ports().directory, "/Nope"); } catch (const WonError&) { threw = true; }
    CHECK(threw);

    LoginRequest req;
    req.username = "warrior one";  // the client's name casing is not the account's
    req.password = "s3cret";
    req.rootPublic = emu.rootPublic();
    LoginOutcome ok = wonLoginViaDirectory("127.0.0.1", emu.ports().directory, req);
    if (!ok.ok) fprintf(stderr, "login error: %s (%s)\n", ok.error.c_str(), ok.code.c_str());
    CHECK(ok.ok);
    CHECK(ok.name == "Warrior One" && ok.warrior == "Warrior One");
    CHECK(ok.userId >= kLocalUserIdBase && ok.userId <= kLocalUserIdLimit);
    CHECK(ok.clientKey.hasPrivate());
    AuthSession session;
    CHECK(emu.findAuthSession("127.0.0.1", session));
    CHECK(session.username == "Warrior One" && session.reply == ok.reply && session.clientKey.y == ok.clientKey.y);

    req.password = "wrong";
    LoginOutcome bad = wonLoginViaDirectory("127.0.0.1", emu.ports().directory, req);
    CHECK(!bad.ok && bad.status == -1507 && bad.code == "WS_AuthServ_BadPassword");
    req.username = "nobody";
    LoginOutcome missing = wonLoginViaDirectory("127.0.0.1", emu.ports().directory, req);
    CHECK(!missing.ok && missing.status == -1506 && missing.code == "WS_AuthServ_UserNotFound");

    // A dedicated server's fixed login is always accepted.
    LoginRequest srv = req;
    srv.username = srv.password = srv.client = "Tribes2Server";
    LoginOutcome server = wonLoginViaDirectory("127.0.0.1", emu.ports().directory, srv);
    CHECK(server.ok && server.name == "Tribes2Server");

    // A client that trusts a different root rejects the server's key block.
    LoginRequest untrusted = req;
    untrusted.username = "Warrior One";
    untrusted.password = "s3cret";
    untrusted.rootPublic = makeKey(localAuthGroup());
    untrusted.rootPublic.x = BigInt();
    LoginOutcome rejected = wonLoginViaDirectory("127.0.0.1", emu.ports().directory, untrusted);
    CHECK(!rejected.ok && rejected.error.find("signature") != std::string::npos);

    emu.stop();

    // The traffic log saw the connections, frames (digests only) and login outcomes, and no credentials.
    std::ifstream in(std::string(logDir) + "/traffic.jsonl");
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string log = ss.str();
    for (const char* event : {"\"event\":\"connected\"", "\"event\":\"received\"", "\"event\":\"sent\"", "\"event\":\"login_envelope\"",
                              "\"account_validation\":\"valid\"", "\"account_validation\":\"invalid\"", "\"account_validation\":\"account_missing\"",
                              "\"event\":\"auth_identity_selected\"", "\"service\":\"auth\"", "\"sha256\""}) {
        if (log.find(event) == std::string::npos) fprintf(stderr, "traffic log lacks %s\n", event);
        CHECK(log.find(event) != std::string::npos);
    }
    CHECK(log.find("s3cret") == std::string::npos && log.find("Warrior One") == std::string::npos);
    puts("won auth ok");
    return 0;
}
