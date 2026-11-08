// WON runtime: the logic behind WONStartLogin / WONLoginResult / WONGetAuthInfo
// / WONStartCreateAccount, against the embedded emulator.
#include "won/won_runtime.h"

#include <chrono>
#include <cstdio>
#include <thread>

using namespace won;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)

static std::string field(const std::string& s, int index) {
    size_t start = 0;
    for (int i = 0; i < index; ++i) {
        start = s.find('\t', start);
        if (start == std::string::npos) return "";
        ++start;
    }
    size_t end = s.find('\t', start);
    return s.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

static std::string waitResult(WonRuntime& w) {
    for (int i = 0; i < 400; ++i) {
        std::string r = w.loginResult();
        if (field(r, 0) != "Waiting") return r;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return "timeout";
}

int main() {
    WonRuntime& w = WonRuntime::instance();
    CHECK(!w.enabled());

    WonSettings s;
    s.mode = WonSettings::Mode::Local;
    s.accountCreation = true;  // off by default; this test creates accounts
    s.basePort = 0;
    s.cdKeyPolicy = CdKeyPolicy::Strict;
    s.passwordIterations = 1000;
    std::string err;
    CHECK(w.configure(s, &err));
    CHECK(w.enabled());

    // The IRC server list comes from the directory.
    CHECK(!w.ircServerList().empty());

    // Account creation obeys the CD key policy.
    w.startCreateAccount("Tester", "Tester", "pw", "");
    std::string r = waitResult(w);
    CHECK(field(r, 0) == "Error" && field(r, 1) == "-2807" && field(r, 2) == "WS_DBProxyServ_InvalidCDKey");
    w.startCreateAccount("Tester", "Tester", "pw", generateCdKey());
    r = waitResult(w);
    CHECK(field(r, 0) == "OK");
    CHECK(w.loggedIn());
    std::string info = w.authInfo();
    CHECK(field(info, 0) == "Tester");
    CHECK(!field(info, 3).empty() && field(info, 3).find('\n') != std::string::npos);  // guid then the tribe-count record

    w.startCreateAccount("tester", "Tester", "pw2", generateCdKey());
    r = waitResult(w);
    CHECK(field(r, 0) == "Error" && field(r, 2) == "WS_DBProxyServ_UserExists");
    w.startCreateAccount("x!", "x", "pw", generateCdKey());
    r = waitResult(w);
    CHECK(field(r, 2) == "WS_DBProxyServ_InvalidUserName");

    // Login: right password, wrong password.
    w.startLogin("Tester", "pw");
    CHECK(field(waitResult(w), 0) == "OK");
    w.startLogin("Tester", "nope");
    r = waitResult(w);
    CHECK(field(r, 0) == "Error" && field(r, 1) == "-1507" && field(r, 2) == "WS_AuthServ_BadPassword");
    CHECK(w.authInfo().empty());

    // A dedicated server's login.
    w.startLogin("", "", true);
    CHECK(field(waitResult(w), 0) == "OK");

    // Optional policy lets an empty key through; off ignores a bad one.
    s.cdKeyPolicy = CdKeyPolicy::Optional;
    CHECK(w.configure(s, &err));
    w.startCreateAccount("Opt", "Opt", "pw", "");
    CHECK(field(waitResult(w), 0) == "OK");
    s.cdKeyPolicy = CdKeyPolicy::Off;
    CHECK(w.configure(s, &err));
    w.startCreateAccount("Off", "Off", "pw", "garbage");
    CHECK(field(waitResult(w), 0) == "OK");

    // Edit Account: an editAcct login returns the stored email and flag, and the update applies.
    s.cdKeyPolicy = CdKeyPolicy::Off;
    CHECK(w.configure(s, &err));
    w.startCreateAccount("Editor1", "Editor1", "pw", "");
    CHECK(field(waitResult(w), 0) == "OK");
    w.startUpdateAccount("newpw", "me@example.invalid", true);
    CHECK(field(waitResult(w), 0) == "OK");
    w.startLogin("Editor1", "newpw", false, true);
    r = waitResult(w);
    CHECK(field(r, 0) == "OK" && field(r, 1) == "1" && field(r, 2) == "me@example.invalid");
    w.startEmailFetch("Editor1", false);
    CHECK(field(waitResult(w), 2) == "WS_DBProxyServ_NoModule");
    w.startEmailFetch("Ghost", false);
    CHECK(field(waitResult(w), 2) == "WS_DBProxyServ_UserDoesNotExist");

    // WONLoginIRC walks the token exchange the script drives.
    w.startLogin("Editor1", "newpw");
    CHECK(field(waitResult(w), 0) == "OK");
    CHECK(!w.loginIrc("").empty() && w.loginIrc("").rfind("ERROR", 0) != 0);
    CHECK(w.loginIrc("not a token") == "ERROR");

    w.shutdown();
    CHECK(!w.enabled());
    puts("won runtime ok");
    return 0;
}
