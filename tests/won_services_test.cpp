// DBProxy (account create/lookup/edit over the wire) and IRC (WON login, chat
// hub, DBQ query tunnel) against the emulator.
#include "won/won_client.h"
#include "won/won_dbproxy.h"
#include "won/won_emulator.h"

#include <chrono>
#include <cstdio>
#include <unistd.h>

using namespace won;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)

// A minimal IRC connection speaking WON's login.
struct Irc {
    FrameSocket sock;
    std::string buf;
    std::string nick, ident;

    // Waits for a line containing `needle`; other lines are skipped. "" on timeout.
    std::string expect(const std::string& needle, int ms = 3000) {
        auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        sock.setTimeout(100);
        for (;;) {
            for (size_t eol; (eol = buf.find("\r\n")) != std::string::npos;) {
                std::string line = buf.substr(0, eol);
                buf.erase(0, eol + 2);
                if (line.find(needle) != std::string::npos) return line;
            }
            if (std::chrono::steady_clock::now() > end) return "";
            uint8_t tmp[2048];
            long n = sock.recvSome(tmp, sizeof tmp);
            if (n == 0) return "";
            if (n > 0) buf.append((const char*)tmp, (size_t)n);
        }
    }
    void send(const std::string& line) { sock.sendAll(toBytes(line + "\r\n")); }
};

static std::string tokenArg(const std::string& line) {  // last space-separated word
    return line.substr(line.rfind(' ') + 1);
}

static bool ircLogin(Irc& irc, int port, const std::string& local, const LoginOutcome& login) {
    irc.sock = FrameSocket::connectTo("127.0.0.1", port, 3000, local);
    irc.send("CERT " + ircCertToken());
    std::string challenge = irc.expect("CHALLENGE");
    if (challenge.empty()) return false;
    std::string response = ircChallengeResponse(tokenArg(challenge), login);
    if (response.empty()) return false;
    irc.send("CHALRESP " + response);
    std::string reply = irc.expect("CHALRESP_REPLY");
    if (reply.empty() || !ircVerifyReply(tokenArg(reply), login)) return false;
    // ":wonemu.local CHALRESP_REPLY nick ident token"
    size_t a = reply.find("CHALRESP_REPLY ") + 15, b = reply.find(' ', a), c = reply.find(' ', b + 1);
    irc.nick = reply.substr(a, b - a);
    irc.ident = reply.substr(b + 1, c - b - 1);
    return true;
}

int main() {
    EmulatorConfig cfg;
    cfg.basePort = 0;
    cfg.passwordIterations = cfg.minVerifyIterations = 1000;
    cfg.cdKeyPolicy = CdKeyPolicy::Strict;
    cfg.motdEditors = {"Editor"};
    Emulator emu(cfg);
    emu.addBackend(std::make_shared<NativeAccounts>(emu.community()));
    emu.start();
    const int dbPort = emu.ports().dbproxy, ircPort = emu.ports().irc;

    // ---- DBProxy: Create Account over the wire ----
    StockAccountFields f;
    f.login = "TESTER";  // the client uppercases the login name
    f.warrior = "Tester";
    f.password = "pw-1";
    f.email = "tester@example.invalid";
    f.cdKey = generateCdKey();
    f.sendInfo = true;
    DbproxyResult r = dbproxyCreateAccount("127.0.0.1", dbPort, f);
    CHECK(r.ok && r.status == 0);
    CHECK(emu.community()->localAccountName("tester") == "Tester");  // warrior capitalization kept
    auto info = emu.community()->accountInfo("Tester");
    CHECK(info && info->email == "tester@example.invalid" && info->sendInfo && info->provider == "native");
    r = dbproxyCreateAccount("127.0.0.1", dbPort, f);
    CHECK(r.ok && r.status == kDbUserExists);
    StockAccountFields bad = f;
    bad.login = "OTHER"; bad.warrior = "Other"; bad.cdKey = "AAAA-AAAA-AAAA-AAAA-AAAA";
    r = dbproxyCreateAccount("127.0.0.1", dbPort, bad);
    CHECK(r.ok && r.status == kDbInvalidCdKey);
    bad.cdKey = generateCdKey(); bad.login = "x!";
    r = dbproxyCreateAccount("127.0.0.1", dbPort, bad);
    CHECK(r.ok && r.status == kDbInvalidUserName);
    r = dbproxyLookup("127.0.0.1", dbPort, "Tester");
    CHECK(r.ok && r.status == 0 && r.body.size() == 4);
    r = dbproxyLookup("127.0.0.1", dbPort, "Nobody");
    CHECK(r.ok && r.status == -1);

    // ---- log in, then the peer-authenticated Edit Account ----
    LoginRequest req;
    req.username = "tester";
    req.password = "pw-1";
    req.rootPublic = emu.rootPublic();
    LoginOutcome login = wonLoginViaDirectory("127.0.0.1", emu.ports().directory, req);
    CHECK(login.ok && login.name == "Tester");
    DbproxyPeer peer = DbproxyPeer::open("127.0.0.1", dbPort, login);
    r = peer.accountInfo();
    CHECK(r.ok && r.status == 0 && r.body.size() > 1 && toString(slice(r.body, 1, r.body[0])) == "tester@example.invalid");
    StockAccountFields edit;
    edit.password = "pw-2";
    edit.email = "new@example.invalid";
    r = peer.updateAccount(edit);
    CHECK(r.ok && r.status == 0);
    CHECK(emu.community()->accountInfo("Tester")->email == "new@example.invalid");
    CHECK(emu.community()->verifyLocalAccount("Tester", "pw-2") == PasswordCheck::Valid);
    r = peer.accountInfo();  // sequence numbers keep increasing across requests
    CHECK(r.ok && toString(slice(r.body, 1, r.body[0])) == "new@example.invalid");

    // ---- IRC: two users ----
    LoginRequest reqA = req;
    reqA.password = "pw-2";
    login = wonLoginViaDirectory("127.0.0.1", emu.ports().directory, reqA);  // session for 127.0.0.1
    CHECK(login.ok);
    Irc a;
    CHECK(ircLogin(a, ircPort, "", login));
    CHECK(a.nick == "Tester" && a.ident == std::to_string(login.userId));

    // A second account, logged in from another loopback address.
    StockAccountFields second = f;
    second.login = "SECOND"; second.warrior = "Second"; second.password = "pw-3"; second.cdKey = generateCdKey();
    CHECK(dbproxyCreateAccount("127.0.0.1", dbPort, second).status == 0);
    // Without an auth session the IRC server refuses.
    {
        FrameSocket s = FrameSocket::connectTo("127.0.0.1", ircPort, 3000, "127.0.0.3");
        Irc none;
        none.sock = std::move(s);
        CHECK(!none.expect("ERROR :Authentication required", 2000).empty());
    }
    LoginRequest reqB = req;
    reqB.username = "Second"; reqB.password = "pw-3";
    LoginOutcome loginB;
    {
        // Log in from 127.0.0.2 so the auth session is keyed to that address.
        auto entries = directoryLookup("127.0.0.1", emu.ports().directory, "/TitanServers/Auth");
        // wonLogin connects from the default source; emulate a second peer by registering the session directly.
        loginB = wonLogin([&] { LoginRequest x = reqB; x.host = entries[0].address; x.port = entries[0].port; return x; }());
        CHECK(loginB.ok);
        AuthSession s;
        CHECK(emu.findAuthSession("127.0.0.1", s));  // the latest login owns 127.0.0.1 ...
        s.created = std::chrono::steady_clock::now();
        emu.registerAuthSession("127.0.0.2", s);      // ... so give B its own address
        // and restore A's session for 127.0.0.1
        AuthSession aSession;
        aSession.username = login.name; aSession.userId = login.userId; aSession.sessionKey = login.sessionKey;
        aSession.reply = login.reply; aSession.clientKey = login.clientKey; aSession.provider = "local";
        emu.registerAuthSession("127.0.0.1", aSession);
    }
    Irc b;
    CHECK(ircLogin(b, ircPort, "127.0.0.2", loginB));
    CHECK(b.nick == "Second");

    // Chat: both join, see each other, messages reach the others.
    a.send("JOIN #lobby");
    CHECK(!a.expect("JOIN :#lobby").empty());
    b.send("JOIN #lobby");
    CHECK(!b.expect(" 353 ").empty());
    CHECK(!a.expect("Second!").empty());  // A sees B's JOIN
    a.send("PRIVMSG #lobby :hello lobby");
    CHECK(!a.expect("PRIVMSG #lobby :hello lobby").empty());  // echoed to the sender
    CHECK(!b.expect("PRIVMSG #lobby :hello lobby").empty());
    b.send("PRIVMSG Tester :psst");
    CHECK(!a.expect("PRIVMSG Tester :psst").empty());
    a.send("PRIVMSG Nobody :anyone?");
    CHECK(!a.expect(" 401 ").empty());
    a.send("PING :abc");
    CHECK(!a.expect("PONG :abc").empty());
    b.send("PART #lobby");
    CHECK(!a.expect("PART #lobby").empty());

    // ---- DBQ tunnel ----
    a.send("DBQAX 7 0 100:");
    std::string motd = a.expect("DBMSG 7 1 :");
    CHECK(motd.find("Welcome to the local Tribes 2 community server.") != std::string::npos);
    a.send("DBQAX 8 4 0:ignored");  // updating the MOTD needs an editor
    CHECK(a.expect("DBMSG 8 1 :").find("MOTD editors can change the message of the day") != std::string::npos);
    // Post and list news; the query text travels in chunks.
    a.send("DBQA 9 :105\tFirst ");
    a.send("DBQAX 9 1 0:post\tbody text");
    std::string posted = a.expect("DBMSG 9 1 :");
    CHECK(posted.find("Article submitted") != std::string::npos);
    a.send("DBQAX 10 C100 0:105");
    a.send("DBQAX 11 C0 0:");
    std::string newsSelect = a.expect("DBMSG 10 1 :");
    CHECK(!newsSelect.empty());
    std::string newsList = a.expect("DBMSG 11 1 :");
    CHECK(newsList.find("First post") != std::string::npos && newsList.find("body text") != std::string::npos);
    a.send("DBQAX 12 99 0:");
    CHECK(a.expect("DBMSG 12 1 :").find("Unsupported DBProxy query 99") != std::string::npos);
    // Online status: A and B are online, an unknown id is not.
    a.send("DBQAX 13 69 0:" + a.ident + "\t" + b.ident + "\t12345");
    CHECK(a.expect("DBMSG 13 1 :").find("110") != std::string::npos);
    // A cancelled chunked query leaves nothing behind.
    a.send("DBQA 14 :junk");
    a.send("DBQC 14");

    // Presence ends with the connection.
    b.sock.close();
    for (int i = 0; i < 30 && emu.onlineUserIds().count(loginB.userId); ++i) usleep(100000);
    CHECK(!emu.onlineUserIds().count(loginB.userId));

    emu.stop();
    puts("won services ok");
    return 0;
}
