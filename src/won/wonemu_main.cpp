// torch_wonemu: the WON emulator as its own process, with the command line,
// control channel (identity probe, STOP) and state directory of t2launch's
// wonemu.py, so a launcher can run this in its place.
#include "won/cd_key.h"
#include "won/community_store.h"
#include "won/hash.h"
#include "won/won_backends.h"
#include "won/won_emulator.h"
#include "won/won_json.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace won;

namespace {

constexpr const char* kIdentity = "T2LAUNCH-WONEMU/1";
const int kDefaultPorts[5] = {15104, 15105, 15106, 15107, 15108};
const char* const kServiceNames[5] = {"directory", "auth", "dbproxy", "irc", "master"};

std::string envOr(const char* name, const std::string& fallback) {
    const char* v = getenv(name);
    return v && *v ? v : fallback;
}

std::string homeDir() { return envOr("HOME", "/tmp"); }

struct Options {
    std::string action;  // "", ensure, stop, reserve, cdkey
    std::string reserveUser;
    std::string logDir, clientBinary, authKeyProfile, privateStore, communityDb;
    std::string backends, masterSources, masterBackend, bindAddress, advertiseAddress, tribesnextUrl, motdEditors;
    std::string cdKeyPolicy, cdKeyProduct;
    int basePort = 0;
    int ports[5] = {-1, -1, -1, -1, -1};
    bool refresh = false, accountCreation = true, emptyDirectory = false;
};

void usage(FILE* out) {
    fprintf(out,
            "usage: torch_wonemu [options]\n"
            "  The WON emulator (directory, auth, DBProxy, IRC, master) with t2launch's wonemu.py interface.\n"
            "actions (default: run in the foreground):\n"
            "  --ensure                    start/reuse the local service and wait for readiness\n"
            "  --stop                      stop the identified local service\n"
            "  --reserve-local-account U   reserve a local login; the first game login enrolls its password\n"
            "  --generate-cd-key           print a CD key the game's Create Account dialog accepts\n"
            "options:\n"
            "  --log-dir DIR               state directory (default $XDG_STATE_HOME/t2launch/wonemu)\n"
            "  --client-binary FILE        retail binary the root key group is read from (default ~/t2-linux/tribes2.dynamic)\n"
            "  --auth-key-profile P        compat | native (T2LAUNCH_AUTH_KEY_PROFILE)\n"
            "  --private-store FILE        TribesNext private.store (default base/private.store beside the binary)\n"
            "  --community-db FILE         SQLite community database (default LOG_DIR/community.sqlite3)\n"
            "  --backends JSON             ordered backend list [{kind, auth, master, irc}] (T2LAUNCH_WON_BACKENDS)\n"
            "  --master-sources LIST       e.g. tribesnext=URL,lan,torque=HOST:PORT (T2LAUNCH_MASTER_SOURCES)\n"
            "  --master-backend B          local | tribesnext | hybrid (T2LAUNCH_MASTER_BACKEND)\n"
            "  --bind-address A            address the services listen on (T2LAUNCH_WON_BIND)\n"
            "  --advertise-address A       address the directory gives clients (T2LAUNCH_WON_ADVERTISE)\n"
            "  --base-port N               directory port; auth, DBProxy, IRC and master follow (T2LAUNCH_WON_BASE_PORT)\n"
            "  --directory-port/--auth-port/--dbproxy-port/--irc-port/--master-port N\n"
            "  --tribesnext-master-url URL HTTP base of the TribesNext master service\n"
            "  --refresh-tribesnext        refresh a TribesNext account's key on login\n"
            "  --no-account-creation       refuse the game's Create Account dialog\n"
            "  --motd-editors LIST         native accounts that may edit the MOTD and news (comma separated)\n"
            "  --empty-directory           serve successful directory queries with no entities\n"
            "  --cd-key-policy P           strict (default, as wonemu) | optional | off\n"
            "  --cd-key-product NAME       product name in the CD key check (default Tribes2)\n");
}

bool parseArgs(int argc, char** argv, Options& o) {
    o.logDir = envOr("XDG_STATE_HOME", homeDir() + "/.local/state") + "/t2launch/wonemu";
    o.clientBinary = homeDir() + "/t2-linux/tribes2.dynamic";
    o.authKeyProfile = envOr("T2LAUNCH_AUTH_KEY_PROFILE", "compat");
    o.backends = envOr("T2LAUNCH_WON_BACKENDS", "");
    o.masterSources = envOr("T2LAUNCH_MASTER_SOURCES", "");
    o.masterBackend = envOr("T2LAUNCH_MASTER_BACKEND", "hybrid");
    o.bindAddress = envOr("T2LAUNCH_WON_BIND", "127.0.0.1");
    o.advertiseAddress = envOr("T2LAUNCH_WON_ADVERTISE", "");
    o.basePort = atoi(envOr("T2LAUNCH_WON_BASE_PORT", "0").c_str());
    o.tribesnextUrl = envOr("T2LAUNCH_TRIBESNEXT_MASTER_URL", kTribesNextMasterUrl);
    o.refresh = envOr("T2LAUNCH_REFRESH_TRIBESNEXT", "0") == "1";
    o.accountCreation = envOr("T2LAUNCH_WON_ACCOUNT_CREATION", "1") != "0";
    o.motdEditors = envOr("T2LAUNCH_WON_MOTD_EDITORS", "");
    o.cdKeyPolicy = envOr("TORCH_WON_CDKEY_POLICY", "strict");
    o.cdKeyProduct = "Tribes2";
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&](std::string& out) {
            if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", a.c_str()); return false; }
            out = argv[++i];
            return true;
        };
        if (a == "-h" || a == "--help") { usage(stdout); exit(0); }
        else if (a == "--ensure") o.action = "ensure";
        else if (a == "--stop") o.action = "stop";
        else if (a == "--generate-cd-key") o.action = "cdkey";
        else if (a == "--reserve-local-account") { o.action = "reserve"; if (!value(o.reserveUser)) return false; }
        else if (a == "--log-dir") { if (!value(o.logDir)) return false; }
        else if (a == "--client-binary") { if (!value(o.clientBinary)) return false; }
        else if (a == "--auth-key-profile") { if (!value(o.authKeyProfile)) return false; }
        else if (a == "--private-store") { if (!value(o.privateStore)) return false; }
        else if (a == "--community-db") { if (!value(o.communityDb)) return false; }
        else if (a == "--backends") { if (!value(o.backends)) return false; }
        else if (a == "--master-sources") { if (!value(o.masterSources)) return false; }
        else if (a == "--master-backend") { if (!value(o.masterBackend)) return false; }
        else if (a == "--bind-address") { if (!value(o.bindAddress)) return false; }
        else if (a == "--advertise-address") { if (!value(o.advertiseAddress)) return false; }
        else if (a == "--tribesnext-master-url") { if (!value(o.tribesnextUrl)) return false; }
        else if (a == "--motd-editors") { if (!value(o.motdEditors)) return false; }
        else if (a == "--cd-key-policy") { if (!value(o.cdKeyPolicy)) return false; }
        else if (a == "--cd-key-product") { if (!value(o.cdKeyProduct)) return false; }
        else if (a == "--base-port") { std::string v; if (!value(v)) return false; o.basePort = atoi(v.c_str()); }
        else if (a == "--refresh-tribesnext") o.refresh = true;
        else if (a == "--no-account-creation") o.accountCreation = false;
        else if (a == "--empty-directory") o.emptyDirectory = true;
        else {
            bool matched = false;
            for (int s = 0; s < 5; ++s)
                if (a == std::string("--") + kServiceNames[s] + "-port") {
                    std::string v;
                    if (!value(v)) return false;
                    o.ports[s] = atoi(v.c_str());
                    matched = true;
                }
            if (!matched) { fprintf(stderr, "unknown option %s\n", a.c_str()); usage(stderr); return false; }
        }
    }
    if (o.basePort && (o.basePort < 1 || o.basePort > 65535 - 4)) {
        fprintf(stderr, "--base-port must leave room for five consecutive ports\n");
        return false;
    }
    // Per-service ports: an explicit flag wins, then base-port + offset, then the stock port.
    for (int s = 0; s < 5; ++s)
        if (o.ports[s] < 0) o.ports[s] = o.basePort ? o.basePort + s : kDefaultPorts[s];
    return true;
}

std::string resolvePath(const std::string& p) {
    char buf[4096];
    if (realpath(p.c_str(), buf)) return buf;
    const size_t slash = p.rfind('/');
    if (slash != std::string::npos && realpath(p.substr(0, slash).c_str(), buf)) return std::string(buf) + p.substr(slash);
    return p;
}

std::string selfSha256() {
    std::string path = "/proc/self/exe";
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return "unknown";
    Bytes data;
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.insert(data.end(), buf, buf + n);
    fclose(f);
    return hexEncode(sha256(data));
}

std::string dirOf(const std::string& p) {
    const size_t slash = p.rfind('/');
    return slash == std::string::npos ? "." : p.substr(0, slash);
}

// The backends the options name (wonemu's --backends, or built from the master sources).
std::vector<Backend> resolveBackends(const Options& o) {
    if (!o.backends.empty() && o.backends.find_first_not_of(" \t\r\n") != std::string::npos)
        return parseBackends(o.backends, o.tribesnextUrl);
    std::vector<MasterSource> sources = !o.masterSources.empty() ? parseMasterSources(o.masterSources, o.tribesnextUrl)
                                                                 : masterBackendSources(o.masterBackend, o.tribesnextUrl);
    return backendsFromMasterSources(sources, o.tribesnextUrl);
}

EmulatorConfig buildConfig(const Options& o) {
    EmulatorConfig cfg;
    cfg.bind = o.bindAddress;
    cfg.advertise = o.advertiseAddress;
    for (int s = 0; s < 5; ++s) cfg.ports[s] = o.ports[s];
    cfg.stateDir = o.logDir;
    cfg.communityDb = resolvePath(o.communityDb.empty() ? o.logDir + "/community.sqlite3" : o.communityDb);
    cfg.emptyDirectory = o.emptyDirectory;
    cfg.accountCreation = o.accountCreation;
    cfg.refreshTribesnext = o.refresh;
    cfg.nativeAuthProfile = o.authKeyProfile == "native";
    cfg.backends = resolveBackends(o);
    cfg.autoBackends = true;
    cfg.tribesnextMasterUrl = o.tribesnextUrl;
    cfg.cdKeyPolicy = parseCdKeyPolicy(o.cdKeyPolicy, CdKeyPolicy::Strict);
    cfg.cdKeyProduct = o.cdKeyProduct;
    const std::string privateStore = o.privateStore.empty() ? dirOf(o.clientBinary) + "/base/private.store" : o.privateStore;
    cfg.tribesnextStoreDirs = {dirOf(resolvePath(privateStore))};
    cfg.clientBinary = o.clientBinary;
    cfg.implementation = selfSha256();
    for (size_t p = 0; p <= o.motdEditors.size() && !o.motdEditors.empty();) {
        size_t c = o.motdEditors.find(',', p);
        std::string name = o.motdEditors.substr(p, c == std::string::npos ? std::string::npos : c - p);
        while (!name.empty() && isspace((unsigned char)name.front())) name.erase(name.begin());
        while (!name.empty() && isspace((unsigned char)name.back())) name.pop_back();
        if (!name.empty()) cfg.motdEditors.push_back(name);
        if (c == std::string::npos) break;
        p = c + 1;
    }
    // The root group a retail client verifies against, read from its binary when it is there.
    struct stat st;
    if (stat(o.clientBinary.c_str(), &st) == 0) {
        try {
            cfg.rootGroup = verifierGroupFromElf(o.clientBinary);
        } catch (const WonError& e) {
            fprintf(stderr, "[wonemu] %s: %s; using the local root group\n", o.clientBinary.c_str(), e.what());
        }
    } else {
        fprintf(stderr, "[wonemu] %s not found; retail clients need its root group, using the local one\n", o.clientBinary.c_str());
    }
    return cfg;
}

std::string controlHost(const std::string& bind) {
    return bind.empty() || bind == "0.0.0.0" || bind.rfind("127.", 0) == 0 || bind == "localhost" ? "127.0.0.1" : bind;
}

// The identity report of a service on `port`, or "" when nothing answers.
std::string health(int port, const std::string& bind) {
    try {
        FrameSocket s = FrameSocket::connectTo(controlHost(bind), port, 500);
        s.sendFrame(toBytes(kIdentity));
        Bytes reply;
        if (!s.recvFrame(reply)) return "";
        Json j = Json::parse(toString(reply));
        const Json* id = j.find("identity");
        return id && id->isString() && id->asString() == kIdentity ? toString(reply) : "";
    } catch (const WonError&) {
        return "";
    }
}

bool stopService(int port, const std::string& bind) {
    try {
        FrameSocket s = FrameSocket::connectTo(controlHost(bind), port, 1000);
        s.sendFrame(toBytes(std::string(kIdentity) + " STOP"));
        Bytes reply;
        return s.recvFrame(reply) && toString(reply) == std::string(kIdentity) + " STOPPING";
    } catch (const WonError&) {
        return false;
    }
}

volatile sig_atomic_t g_signalled = 0;
void onSignal(int) { g_signalled = 1; }

int runForeground(const Options& o) {
    EmulatorConfig cfg = buildConfig(o);
    Emulator emu(cfg);
    emu.start();
    printf("[wonemu] Ready on %s:%d (advertising %s); traffic log: %s/traffic.jsonl\n", cfg.bind.c_str(), emu.ports().directory,
           emu.advertisedAddress().c_str(), o.logDir.c_str());
    fflush(stdout);
    signal(SIGTERM, onSignal);
    signal(SIGINT, onSignal);
    signal(SIGPIPE, SIG_IGN);
    std::thread watcher([&] {
        while (!g_signalled && !emu.stopRequested()) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        emu.requestStop();
    });
    emu.waitForStop();
    watcher.join();
    emu.stop();
    return 0;
}

// The identity fields a running service must report for --ensure to reuse it.
std::string expectedIdentityMismatch(const Options& o, const std::string& reply, EmulatorConfig& cfg, Emulator& probe) {
    Json running = Json::parse(reply);
    Json expected = Json::parse(probe.identityJson());
    for (const char* key : {"empty_directory", "stage", "verifier_sha256", "auth_key_sha256", "implementation_sha256",
                            "refresh_tribesnext", "account_creation", "motd_editors", "private_store_path_sha256",
                            "community_db_path_sha256", "backends", "bind_address", "advertise_address"}) {
        const Json* a = running.find(key);
        const Json* b = expected.find(key);
        if (!a || !b || a->dump() != b->dump()) return key;
    }
    const Json* ports = running.find("ports");
    for (int s = 0; s < 5; ++s) {
        const Json* p = ports ? ports->find(kServiceNames[s]) : nullptr;
        if (!p || p->asInt() != o.ports[s]) return std::string("ports.") + kServiceNames[s];
    }
    (void)cfg;
    return "";
}

int ensure(const Options& o, const char* self) {
    if (o.emptyDirectory) { fprintf(stderr, "--ensure serves a populated directory\n"); return 1; }
    mkdir(o.logDir.c_str(), 0700);
    chmod(o.logDir.c_str(), 0700);
    // An emulator built from these options (not started) tells us the identity the service must report.
    EmulatorConfig cfg = buildConfig(o);
    // Keys are provisioned by start(); do it on a probe with ephemeral ports so the identity hashes match.
    EmulatorConfig probeCfg = cfg;
    for (int& p : probeCfg.ports) p = 0;
    Emulator probe(probeCfg);
    probe.start();
    const int directoryPort = o.ports[0];
    std::string ready = health(directoryPort, o.bindAddress);
    if (!ready.empty()) {
        Json running = Json::parse(ready);
        // Compare ports with the real configuration; everything else with the probe.
        std::string mismatch = expectedIdentityMismatch(o, ready, cfg, probe);
        if (mismatch.empty()) {
            printf("[wonemu] Reusing PID %lld; logs: %s\n", (long long)running.find("pid")->asInt(), o.logDir.c_str());
            probe.stop();
            return 0;
        }
        fprintf(stderr, "[wonemu] Running service differs in %s; restarting\n", mismatch.c_str());
        if (!stopService(directoryPort, o.bindAddress)) {
            fprintf(stderr, "Running wonemu has different settings (%s); stop it before switching configuration\n", mismatch.c_str());
            probe.stop();
            return 1;
        }
        for (int i = 0; i < 50 && !health(directoryPort, o.bindAddress).empty(); ++i) usleep(100000);
        if (!health(directoryPort, o.bindAddress).empty()) {
            fprintf(stderr, "Existing wonemu did not stop; stop it before switching configuration\n");
            probe.stop();
            return 1;
        }
    }
    probe.stop();
    // Start a detached copy of ourselves running in the foreground mode.
    const std::string logPath = o.logDir + "/wonemu.log";
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 1; }
    if (pid == 0) {
        setsid();
        int fd = open(logPath.c_str(), O_CREAT | O_WRONLY | O_APPEND, 0600);
        int nul = open("/dev/null", O_RDONLY);
        dup2(nul, 0);
        dup2(fd, 1);
        dup2(fd, 2);
        std::vector<std::string> args = {self, "--log-dir", o.logDir, "--client-binary", o.clientBinary, "--auth-key-profile",
                                         o.authKeyProfile, "--community-db", cfg.communityDb, "--bind-address", o.bindAddress,
                                         "--tribesnext-master-url", o.tribesnextUrl, "--backends", formatBackends(cfg.backends),
                                         "--cd-key-policy", o.cdKeyPolicy, "--cd-key-product", o.cdKeyProduct,
                                         "--private-store", cfg.tribesnextStoreDirs[0] + "/private.store"};
        if (!o.advertiseAddress.empty()) { args.push_back("--advertise-address"); args.push_back(o.advertiseAddress); }
        for (int s = 0; s < 5; ++s) { args.push_back(std::string("--") + kServiceNames[s] + "-port"); args.push_back(std::to_string(o.ports[s])); }
        if (o.refresh) args.push_back("--refresh-tribesnext");
        if (!o.accountCreation) args.push_back("--no-account-creation");
        if (!o.motdEditors.empty()) { args.push_back("--motd-editors"); args.push_back(o.motdEditors); }
        std::vector<char*> cargs;
        for (std::string& a : args) cargs.push_back(a.data());
        cargs.push_back(nullptr);
        execv(self, cargs.data());
        _exit(127);
    }
    for (int i = 0; i < 50; ++i) {
        const std::string up = health(directoryPort, o.bindAddress);
        if (!up.empty()) {
            printf("[wonemu] Ready (PID %lld); logs: %s\n", (long long)Json::parse(up).find("pid")->asInt(), o.logDir.c_str());
            return 0;
        }
        int status = 0;
        if (waitpid(pid, &status, WNOHANG) == pid) {
            if (!health(directoryPort, o.bindAddress).empty()) return 0;
            fprintf(stderr, "wonemu failed to bind/start; see %s\n", logPath.c_str());
            return 1;
        }
        usleep(100000);
    }
    kill(pid, SIGTERM);
    waitpid(pid, nullptr, 0);
    fprintf(stderr, "wonemu readiness timeout; see %s\n", logPath.c_str());
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    if (!parseArgs(argc, argv, o)) return 2;
    try {
        if (o.action == "cdkey") {
            printf("%s\n", generateCdKey(o.cdKeyProduct).c_str());
            return 0;
        }
        if (o.action == "reserve") {
            mkdir(o.logDir.c_str(), 0700);
            CommunityStore store(o.communityDb.empty() ? o.logDir + "/community.sqlite3" : o.communityDb);
            Profile p = store.reserveLocalAccount(o.reserveUser, localAuthUserId(o.reserveUser));
            printf("[wonemu] Reserved local account %s; enter its chosen password at the game login screen.\n", p.username.c_str());
            return 0;
        }
        if (o.action == "stop") {
            if (health(o.ports[0], o.bindAddress).empty()) {
                fprintf(stderr, "No identified wonemu service is listening\n");
                return 1;
            }
            if (!stopService(o.ports[0], o.bindAddress)) { fprintf(stderr, "Unexpected stop response\n"); return 1; }
            printf("[wonemu] Stopping local service\n");
            return 0;
        }
        if (o.action == "ensure") return ensure(o, argv[0]);
        return runForeground(o);
    } catch (const WonError& e) {
        fprintf(stderr, "[wonemu] ERROR: %s\n", e.what());
        return 1;
    }
}
