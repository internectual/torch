// The IRC relay: a player whose chat backend is a remote (TribesNext) IRC server has chat commands sent
// upstream and the server's replies mirrored to the game; losing the upstream falls back to local chat.
#include "won/won_client.h"
#include "won/won_emulator.h"
#include "won/won_irc.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>

using namespace won;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)

struct Irc {
    FrameSocket sock;
    std::string buf;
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

static std::string tokenArg(const std::string& line) { return line.substr(line.rfind(' ') + 1); }

// An upstream IRC network that registers a nick (renamed once, to prove the NICK mirroring), hides nothing
// itself, answers PINGs, and echoes JOIN / PRIVMSG as the nick would see them.
struct Upstream {
    TcpServer server;
    std::mutex mu;
    std::vector<std::string> received;
    std::atomic<int> dropAfter{0};  // close the connection once this many lines arrived (0: never)
    bool start() {
        return server.start("127.0.0.1", 0, [this](FrameSocket& s, const std::string&, int) {
            s.setTimeout(200);
            std::string buf, nick = "?";
            uint8_t tmp[1024];
            for (;;) {
                long n = s.recvSome(tmp, sizeof tmp);
                if (n == 0) return;
                if (n > 0) buf.append((const char*)tmp, (size_t)n);
                for (size_t eol; (eol = buf.find("\r\n")) != std::string::npos;) {
                    std::string line = buf.substr(0, eol);
                    buf.erase(0, eol + 2);
                    size_t count;
                    {
                        std::lock_guard<std::mutex> lock(mu);
                        received.push_back(line);
                        count = received.size();
                    }
                    auto say = [&](const std::string& l) { s.sendAll(toBytes(l + "\r\n")); };
                    if (line.rfind("NICK ", 0) == 0) nick = line.substr(5) + "_up";
                    else if (line.rfind("USER ", 0) == 0) {
                        say(":up.example 001 " + nick + " :Welcome");
                        say(":up.example 372 " + nick + " :message of the day (hidden)");
                        say("PING :keepalive");
                    } else if (line.rfind("JOIN ", 0) == 0) say(":" + nick + "!u@h JOIN :" + line.substr(5));
                    else if (line.rfind("PRIVMSG ", 0) == 0) say(":Someone!s@h " + line);
                    if (dropAfter && (int)count >= dropAfter) return;
                }
            }
        });
    }
    bool saw(const std::string& line) {
        std::lock_guard<std::mutex> lock(mu);
        for (const auto& r : received) if (r == line) return true;
        return false;
    }
};

int main() {
    // Nick forming.
    CHECK(ircNickname("Warrior One") == "Warrior_One");
    CHECK(ircNickname("a~b@c#d") == "abcd" && ircNickname("###") == "Tribes2Player" && ircNickname(std::string(40, 'x')).size() == 30);
    CHECK(ircRelayCommand("PRIVMSG") && !ircRelayCommand("QUIT") && !ircRelayCommand("PING"));
    bool bad = false;
    try { IrcRelay r("nocolon", "n", "1", {}); } catch (const WonError&) { bad = true; }
    CHECK(bad);

    Upstream up;
    CHECK(up.start());
    EmulatorConfig cfg;
    cfg.basePort = 0;
    cfg.passwordIterations = cfg.minVerifyIterations = 1000;
    // Native accounts and community; chat goes to the "TribesNext" IRC server at the fake upstream's address.
    cfg.backends = parseBackends("[{\"kind\":\"tribesnext\",\"auth\":false,\"master\":false,\"irc\":\"127.0.0.1:" +
                                 std::to_string(up.server.port()) + "\"},"
                                 "{\"kind\":\"native\",\"auth\":true,\"master\":false,\"irc\":true}]");
    Emulator emu(cfg);
    emu.addBackend(std::make_shared<NativeAccounts>(emu.community()));
    emu.start();
    {
        std::string community, kind, address;
        emu.sessionBackends("local", false, community, kind, address);
        CHECK(community == "native" && kind == "tribesnext" && !address.empty());
    }
    emu.community()->createLocalAccount("Chatter", 1000000010, "pw");

    LoginRequest req;
    req.username = "Chatter";
    req.password = "pw";
    req.rootPublic = emu.rootPublic();
    LoginOutcome login = wonLoginViaDirectory("127.0.0.1", emu.ports().directory, req);
    CHECK(login.ok);
    Irc irc;
    irc.sock = FrameSocket::connectTo("127.0.0.1", emu.ports().irc, 3000);
    irc.send("CERT " + ircCertToken());
    std::string challenge = irc.expect("CHALLENGE");
    CHECK(!challenge.empty());
    irc.send("CHALRESP " + ircChallengeResponse(tokenArg(challenge), login));
    CHECK(!irc.expect("CHALRESP_REPLY").empty());

    // Lines sent before registration are queued, then flushed; the upstream's PING is answered by the relay.
    irc.send("JOIN #relay");
    irc.send("PRIVMSG #relay :hello upstream");
    CHECK(!irc.expect(" NICK :Chatter_up").empty());  // the upstream renamed us; the game is told
    CHECK(!irc.expect("JOIN :#relay").empty());
    std::string echoed = irc.expect("PRIVMSG #relay :hello upstream");
    CHECK(!echoed.empty() && echoed.find(":Someone!s@h") == 0);
    CHECK(up.saw("NICK Chatter") && up.saw("JOIN #relay") && up.saw("PRIVMSG #relay :hello upstream"));
    // The registration numerics are hidden, the nick change is mirrored, and PINGs are answered upstream.
    CHECK(irc.buf.find(" 001 ") == std::string::npos && irc.buf.find(" 372 ") == std::string::npos);
    for (int i = 0; i < 50 && !up.saw("PONG :keepalive"); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(up.saw("PONG :keepalive"));
    // Local chat does not see the message: nobody else is in the local hub, and it was not echoed locally.
    CHECK(emu.irc().members("#relay").empty());

    // Losing the upstream: the game is told, and chat falls back to the local hub.
    up.dropAfter = 1;  // the next line from the game makes the fake server hang up
    irc.send("PRIVMSG #relay :last words");
    CHECK(!irc.expect("Disconnected from TribesNext chat").empty());
    irc.send("JOIN #local");
    CHECK(!irc.expect("JOIN").empty());
    CHECK(emu.irc().members("#local").size() == 1);

    emu.stop();
    printf("won irc relay ok\n");
    return 0;
}
