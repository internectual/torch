// WON runtime: the logic behind WONStartLogin / WONLoginResult / WONGetAuthInfo
// / WONStartCreateAccount, against the embedded emulator.
#include "won/won_runtime.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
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
#ifndef _WIN32
    if (const char* sidecar = std::getenv("WONEMU_TEST_MESH_SIDECAR")) {
        char root[] = "/tmp/torch-mesh-backend.XXXXXX";
        CHECK(mkdtemp(root));
        struct Cleanup {
            std::filesystem::path root;
            ~Cleanup() { std::error_code e; std::filesystem::remove_all(root, e); }
        } cleanup{root};
        WonSettings mesh;
        mesh.mode = WonSettings::Mode::Local;
        mesh.basePort = 0;
        mesh.stateDir = root;
        mesh.meshSettings = mesh.meshAuth = mesh.meshMaster = mesh.meshCommunity = true;
        mesh.meshSidecar = sidecar;
        mesh.tribesnext = false;
        CHECK(w.configure(mesh, &err));
        const std::string ticketPath = w.meshLoginTicketPath();
        CHECK(!ticketPath.empty());
        std::ifstream in(ticketPath);
        const Json ticket = Json::parse(std::string(std::istreambuf_iterator<char>(in), {}));
        const auto user = ticket.find("username")->asString();
        w.startLogin(user, ticket.find("password")->asString());
        CHECK(field(waitResult(w), 0) == "OK");
        CHECK(field(w.authInfo(), 0) == user);
        w.startLogin(user, "BADMESHLOGIN0000");
        CHECK(field(waitResult(w), 0) == "Error");
        mesh.meshAuth = mesh.meshMaster = mesh.meshCommunity = false;
        CHECK(w.configure(mesh, &err));
        CHECK(w.meshLoginTicketPath().empty() && !std::filesystem::exists(ticketPath));

        // A mixed profile can turn on Mesh master or Community without
        // taking over Native account creation/sign-in or issuing a ticket.
        mesh.accountCreation = true;
        mesh.passwordIterations = 1000;
        mesh.cdKeyPolicy = CdKeyPolicy::Off;
        mesh.meshMaster = true;
        CHECK(w.configure(mesh, &err));
        CHECK(w.meshLoginTicketPath().empty() && !std::filesystem::exists(ticketPath));
        w.startCreateAccount("MixedNative", "MixedNative", "fixture", "");
        CHECK(field(waitResult(w), 0) == "OK");
        mesh.meshMaster = false;
        mesh.meshCommunity = true;
        CHECK(w.configure(mesh, &err));
        CHECK(w.meshLoginTicketPath().empty() && !std::filesystem::exists(ticketPath));
        w.startLogin("MixedNative", "fixture");
        CHECK(field(waitResult(w), 0) == "OK");
        CHECK(!w.ircServerList().empty());
        const auto mixedChat = w.loginIrc("");
        CHECK(!mixedChat.empty() && mixedChat.rfind("ERROR", 0) != 0);
        w.shutdown();
    }
#endif
    puts("won runtime ok");
    return 0;
}
