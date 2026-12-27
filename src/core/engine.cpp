#include "script/remote_debug.h"
#include "script/render_modifiers.h"
#include "core/hook_options.h"
#include "postfx/postfx_runtime.h"
#include "core/engine.h"
#include "platform/paths.h"
#include "platform/process.h"
#include "vision/vision_service.h"
#include "vision/vision_canvas.h"
#include "vision/gl_stream.h"
#include "script/mem_patch.h"
#include "core/t2_version.h"
#include "won/won_runtime.h"
#include "core/frame_telemetry.h"
#include "core/action_map_owner.h"
#include "game/live_move.h"
#include "sim/sim_state.h"
#include "sim/game_connection.h"
#include "sim/net_interface.h"
#include "core/console_args.h"
#include "core/input_parity.h"
#include "core/config.h"
#include <tuple>
#include <GL/glew.h>
#include "fs/vol_archive.h"
#include "fs/vl2_archive.h"
#include "fs/zip_archive.h"
#include "script/torquescript.h"
#include "render/shader.h"
#include "render/renderer.h"
#include "render/dif_loader.h"
#include "game/hud.h"
#include "game/camera_tour.h"
#include "game/mission_discovery.h"
#include "render/environment_commands.h"
#include "fs/path_policy.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <cmath>
#include <cerrno>
#include <vector>
#include <chrono>
#include <thread>
#include <filesystem>
#include <sys/file.h>
#include <map>
#include <limits>

// ─── Key Bindings ─────────────────────────────────────────────────
static std::map<std::string, int> s_bindings = {
    {"forward", 26}, {"backward", 22}, {"left", 4}, {"right", 7},
    {"jump", 44}, {"jet", 225}, {"fire", -1}, {"altfire", -3},
    {"reload", 21},
    {"f1", 58}, {"f3", 60}, {"f4", 61},
    {"chat", 40}, {"console", 53},
};

static std::map<int, const char*> s_scancodeNames = {
    {4, "A"}, {7, "D"}, {22, "S"}, {26, "W"},
    {20, "Q"}, {8, "E"}, {21, "R"}, {23, "T"},
    {44, "SPACE"}, {40, "ENTER"}, {53, "GRAVE"},
    {225, "LSHIFT"}, {229, "RSHIFT"},
    {43, "TAB"}, {58, "F1"}, {59, "F2"}, {60, "F3"}, {61, "F4"},
    {224, "LCTRL"}, {225, "LSHIFT"}, {226, "LALT"}, {227, "LGUI"},
    {228, "RCTRL"}, {229, "RSHIFT"}, {230, "RALT"}, {231, "RGUI"},
    {-1, "MOUSE1"}, {-2, "MOUSE2"}, {-3, "MOUSE3"},
};

int Engine::getBind(const char* action) const {
    auto it = s_bindings.find(action);
    return it != s_bindings.end() ? it->second : -1;
}

void Engine::setBind(const char* action, int scancode) {
    s_bindings[action] = scancode;
}

const char* Engine::scancodeName(int scancode) const {
    auto it = s_scancodeNames.find(scancode);
    return it != s_scancodeNames.end() ? it->second : "?";
}

int Engine::nameToScancode(const char* name) const {
    for (auto& [sc, n] : s_scancodeNames)
        if (strcasecmp(name, n) == 0) return sc;
    // Try as number
    char* end;
    long n = strtol(name, &end, 10);
    if (*end == 0) return (int)n;
    return -1;
}

bool Engine::toggleConsoleKeyEdge() {
    auto& input = platform().input();
    // Shared per-scancode previous state so the main-loop handler and the
    // nested event pump (executeNested during loading) agree on one edge.
    static bool prevToggleSc[512]{};
    // Resolve the set of scancodes bound to toggleConsole on the global map
    // from the actionBindingStore (which RemapDlg remaps into).
    std::vector<int> toggleScs;
    for (auto& [k, be] : actionBindingStore()) {
        const auto& [obj, dev, key] = k;
        if (obj == "GlobalActionMap" && dev == 0 && be.cmdOn == "toggleConsole") {
            int sc = GuiRenderer::keyNameToScancode(key);
            if (sc >= 0 && sc < 512) toggleScs.push_back(sc);
        }
    }
    // Default: '~' (grave) when no toggleConsole bind exists yet (startup).
    if (toggleScs.empty()) toggleScs.push_back(SCANCODE_GRAVE);
    bool edge = false;
    for (int sc : toggleScs) {
        // A key consumed by a GuiInputCtrl capture (consumedSc set) must not
        // toggle, even after the capture dialog is popped (still held).
        if (!platform().remoteKeyDown(sc) && input.keysDown[sc] && !input.consumedSc[sc] && !prevToggleSc[sc])
            edge = true;
    }
    for (int i = 0; i < 512; ++i) prevToggleSc[i] = input.keysDown[i];
    return edge;
}

void Engine::syncBindsFromActionMap() {
    const std::pair<const char*, const char*> actions[] = {
        {"forward", "moveforward"}, {"backward", "movebackward"},
        {"left", "moveleft"}, {"right", "moveright"},
        {"jump", "jump"}, {"jet", "jet"},
    };
    auto& actionBinds = actionBindingStore();
    for (const auto& [action, command] : actions) {
        for (const auto& [key, binding] : actionBinds) {
            const auto& [obj, device, keyName] = key;
            if (obj != "moveMap" || binding.cmdOn != command) continue;
            int sc = -1;
            if (device == 0) {
                sc = GuiRenderer::keyNameToScancode(keyName);
            } else if (device == 1 && keyName.rfind("button", 0) == 0) {
                const int button = atoi(keyName.c_str() + 6);
                sc = button == 0 ? -1 : button == 1 ? -3 : -button;
            }
            if (sc >= 0 || (device == 1 && sc < 0)) {
                setBind(action, sc);
                break;
            }
        }
        // A script may not define every native action (notably fire and
        // reload). Keep the native default/remap instead of erasing it.
    }
}
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <fstream>
#include <sys/stat.h>
#include <sstream>
#include <unordered_set>
#include <algorithm>
#include <ctime>
#include <climits>

// Static lock path buffer for signal-safe cleanup
static char s_lockPath[256];

// Object Tree state (file-scope for click handling access)
static std::string g_configPath = "torch.cfg";

// ---- Spectator tools (client-local) -----------------------------------------
// Camera tours of mission objectives and numbered quick cams. They only move
// the free camera, so they never touch the network, simulation or datablocks.
namespace {
CameraTour::Tour g_cameraTour;
CameraTour::QuickCams g_quickCams;
size_t g_loggedStop = (size_t)-1;  // last tour stop named in the console

Point3F yUpToTorque(const Point3F& p) { return {p.x, -p.z, p.y}; }

// The free camera is in Torque space during demo playback (World::render
// converts it) and in Y-up world space otherwise.
void setFreeCamTorque(Game& game, const CameraTour::Pose& pose) {
    const bool demo = game.isDemoPlaying();
    game.setFreeCamPos(demo ? pose.position : Math::torquePointToYUp(pose.position));
    game.setFreeCamTarget(demo ? pose.target : Math::torquePointToYUp(pose.target));
}

// Interiors and terrain between two Torque-space points.
float tourSight(const Point3F& from, const Point3F& to) {
    auto& game = Engine::instance().game();
    if (!game.hasWorld()) return 1.0f;
    ProjectilePhysics::RayHit hit;
    return game.world().castStaticRay(Math::torquePointToYUp(from), Math::torquePointToYUp(to), hit)
        ? (float)hit.t : 1.0f;
}

// Moving the camera away from your own character is an advantage in a match, so
// the camera commands work only in mission preview, local inspection and
// recording playback, never while connected to a game.
bool cameraCommandsAllowed(const Game& game) {
    return LiveMovePolicy::shouldAllowCameraCommand(
        game.isLiveClient(), game.isMapperMode(), game.isConnected());
}

bool refuseCameraCommand(const Game& game, const char* name) {
    if (cameraCommandsAllowed(game)) return false;
    Console::instance().printf(LogLevel::Warn, "%s: not available while connected to a game", name);
    return true;
}

// Called once per frame before Game::update. Ends the tour as soon as the user
// leaves free-camera mode (F1) so it never fights their input.
// As World::addObject measures mission objects: the farthest mesh vertex.
float meshRadius(const DTSShape& shape) {
    float squared = 0.0f;
    for (const auto& mesh : shape.meshes)
        for (const auto& v : mesh.vertices)
            squared = std::max(squared, v.pos.x * v.pos.x + v.pos.y * v.pos.y + v.pos.z * v.pos.z);
    return std::sqrt(squared);
}

// The model a demo ghost is drawn with: its datablock's, else its own.
std::string ghostShapeName(const DemoParser& demo, const GhostEntry& ghost) {
    if (ghost.hasDatablock) {
        const auto& blocks = demo.getInitialBlock().dataBlocks;
        const auto block = blocks.find((uint32_t)ghost.datablockId);
        if (block != blocks.end() && !block->second.decoded.shapeFile.empty())
            return block->second.decoded.shapeFile;
    }
    return ghost.shapePath;
}

// Objectives the recording currently has in scope. Mission objects do not
// include them during playback.
std::vector<CameraTour::Subject> demoTourSubjects(const DemoParser& demo) {
    std::vector<CameraTour::Subject> subjects;
    const auto& tracker = demo.getGhostTracker();
    for (const int index : tracker.getAllIndices()) {
        const GhostEntry* ghost = tracker.getGhost(index);
        if (!ghost || !ghost->hasPosition) continue;
        const std::string shape = ghostShapeName(demo, *ghost);
        const CameraTour::Kind kind = ghost->isFlag ? CameraTour::Kind::Flag
                                                    : CameraTour::classify(ghost->className, shape);
        if (kind == CameraTour::Kind::Other) continue;
        // Weapon packs and beacons can carry these words; only fixed classes count.
        if (!ghost->isFlag && ghost->className != "StaticShape" && ghost->className != "Turret") continue;
        CameraTour::Subject subject;
        subject.kind = kind;
        subject.pos = {ghost->position.x, ghost->position.y, ghost->position.z};
        subject.radius = std::max(2.0f, ghost->shape && ghost->shape->loaded ? meshRadius(*ghost->shape) : 3.0f);
        subject.name = shape;
        subject.id = index;
        subject.lifetime = ghost->lifetime;
        subjects.push_back(subject);
    }
    return subjects;
}

void tickCameraTour(Game& game) {
    if (!g_cameraTour.active()) return;
    if (!game.isFreeCamActive() || !cameraCommandsAllowed(game)) { g_cameraTour.stop(); return; }
    const float now = (float)Timer::now();
    // Follow a demo objective that moves (a dropped flag) while it is shown.
    if (auto* moving = g_cameraTour.mutableCurrent(now);
        moving && moving->id >= 0 && game.isDemoPlaying() && game.getDemoParser()) {
        const GhostEntry* ghost = game.getDemoParser()->getGhostTracker().getGhost(moving->id);
        if (ghost && ghost->lifetime == moving->lifetime && ghost->hasPosition)
            moving->pos = {ghost->position.x, ghost->position.y, ghost->position.z};
    }
    const auto pose = g_cameraTour.pose(now, tourSight);
    if (!pose) return;
    setFreeCamTorque(game, *pose);
    // Name each stop once, so a bad view can be traced to its object.
    const size_t index = g_cameraTour.stopIndex(now);
    const auto* stop = g_cameraTour.current(now);
    if (stop && index != g_loggedStop) {
        g_loggedStop = index;
        Console::instance().printf(LogLevel::Info,
            "camtour: stop %zu %s at %.1f %.1f %.1f radius %.1f, camera %.1f m away",
            index + 1, stop->name.c_str(), stop->pos.x, stop->pos.y, stop->pos.z,
            stop->radius, std::sqrt(CameraTour::distSq(pose->position, pose->target)));
    }
}
} // namespace

static bool persistConfigValue(const std::string& configPath, const std::string& key,
                               const std::string& value) {
    std::ifstream in(configPath);
    std::vector<std::string> lines;
    bool replaced = false;
    std::string line;
    while (in && std::getline(in, line)) {
        std::string probe = line;
        const auto eq = probe.find('=');
        if (eq != std::string::npos) {
            probe = probe.substr(0, eq);
            while (!probe.empty() && (probe.back() == ' ' || probe.back() == '\t' || probe.back() == '\r'))
                probe.pop_back();
            while (!probe.empty() && (probe.front() == ' ' || probe.front() == '\t'))
                probe.erase(probe.begin());
            if (probe == key) {
                line = key + " = " + value;
                replaced = true;
            }
        }
        lines.push_back(line);
    }
    if (!replaced) lines.push_back(key + " = " + value);

    const std::string tempPath = configPath + ".tmp";
    std::ofstream out(tempPath, std::ios::trunc);
    if (!out) return false;
    for (const auto& saved : lines) out << saved << '\n';
    out.close();
    return std::rename(tempPath.c_str(), configPath.c_str()) == 0;
}

Engine::Engine() {}
Engine::~Engine() {}

Engine& Engine::instance() {
    static Engine eng;
    return eng;
}

bool Engine::init(int argc, char* argv[]) {
    quitRequested = false;
    running = false;
    maxFrames = 0;
    demoMode = false;
    Console::instance().setVariable("demoMode", "0");
    // These are explicit defaults. Config and command-line values are applied
    // after them; runtime scripts may still intentionally override them.
    Console::instance().setVariable("demoMasterServer", "");
    Console::instance().setVariable("demoAllowConnect", "0");
    Console::instance().setVariable("demoAllowWatch", "1");
    // Check for help before any output
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-help") == 0 || strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fprintf(stdout, "Torch v" TORCH_VERSION_STRING " — Tribes 2 Open Source Client\n");
            fprintf(stdout, "Usage: torch [options]\n");
            fprintf(stdout, "       torch --replay-packet-fault DIRECTORY (offline)\n");
            fprintf(stdout, "       torch --mesh-files [file sharing options]\n");
            fprintf(stdout, "       torch --mesh-identity [identity options]\n");
            fprintf(stdout, "       torch --mesh-profiles [--port LOCAL_WON_PORT]\n\n");
            fprintf(stdout, "Options:\n");
             fprintf(stdout, "  -data <dir>        Tribes 2 data directory\n");
             fprintf(stdout, "  -output <dir>      Runtime output and console.log directory\n");
             fprintf(stdout, "  -mod <path>        Active data mod path (default: base)\n");
             fprintf(stdout, "  -width <pixels>    Window width\n");
             fprintf(stdout, "  -height <pixels>   Window height\n");
             fprintf(stdout, "  -online            Set the retail online startup flag\n");
             fprintf(stdout, "  -nologin           Skip login/bootstrap transitions\n");
             fprintf(stdout, "  -demo <file.rec>   Play a demo recording\n");
             fprintf(stdout, "  --demo <file.rec>  Alias for -demo\n");
             fprintf(stdout, "  -playdemo <file.rec> Alias for -demo\n");
             fprintf(stdout, "  -demo-mode         Run stock scripts in Tribes 2 Demo mode (not playback)\n");
             fprintf(stdout, "  -demo-master-server <url>  Override demo-mode master URL (empty = LAN)\n");
             fprintf(stdout, "  -won <off|local|remote>  WON emulator: host one here (default), use another, or off (torch.cfg wonMode)\n");
             fprintf(stdout, "  -won-server <host:port>  Use the WON directory at host:port (implies -won remote)\n");
             fprintf(stdout, "  -won-verifier <file>     Root key (verifier.der) a remote WON server's key block is checked against\n");
             fprintf(stdout, "  -won-master-sources <list>  Master sources, e.g. tribesnext,lan,torque=host:port\n");
             fprintf(stdout, "  -won-base-port <n>       First port of a local emulator (directory; default 15104)\n");
             fprintf(stdout, "  -won-bind <address>      Address a local emulator listens on (0.0.0.0 for every interface)\n");
              fprintf(stdout, "  -t2-build <n>            Set target build metadata: 25034, 24834 or a custom id (torch.cfg t2Build)\n");
             fprintf(stdout, "  demoMasterServer  Config: demo-mode master URL (default: empty = LAN)\n");
             fprintf(stdout, "  demoAllowConnect  Config: allow player connects in demo mode (default: 0)\n");
             fprintf(stdout, "  demoAllowWatch    Config: allow observer connects in demo mode (default: 1)\n");
             fprintf(stdout, "  isDemo()          Script state: explicit demo build mode, not playback\n");
             fprintf(stdout, "  isDemoPlaying()   Script state: active .rec recording playback\n");
            fprintf(stdout, "  -preview <map>     Load a map and take a screenshot\n");
            fprintf(stdout, "  -mapper <map>      Load a mission for free-fly inspection\n");
            fprintf(stdout, "  -mapper-camera <n> Use authored Observer camera n\n");
            fprintf(stdout, "  -campos x y z      Preview camera position\n");
            fprintf(stdout, "  -camtarget x y z   Preview camera target\n");
             fprintf(stdout, "  -testshape <path>  Load and display a native DTS shape\n");
             fprintf(stdout, "  -shapeviewer,-sv   Open the stock shape browser\n");
             fprintf(stdout, "  -testdif <path>    Load and dump DIF interior stats\n");
            fprintf(stdout, "  -preload,-p <files> Comma-separated scripts/guis to preload\n");
             fprintf(stdout, "  -version,-v,--version Show version\n");
            fprintf(stdout, "  -init,-i <file>     Init script (auto-exec, saved to config)\n");
            fprintf(stdout, "  -exec,-e <file>    Execute a script file at startup\n");
            fprintf(stdout, "  -compile,-c <file>  Compile a script to .dso and exit\n");
             fprintf(stdout, "  -watermark,-w <path> Preview PNG in bottom-right corner\n");
             fprintf(stdout, "  -previewImg <path> Alias for -watermark\n");
            fprintf(stdout, "  -canvasBg <path>   Background image for GUI canvas\n");
            fprintf(stdout, "  -quit-after-frames <n> Stop after n rendered frames (0 = unlimited)\n");
            fprintf(stdout, "  -frametiming       Record per-frame/net pacing to <output>/frametimes.csv and print a summary at exit\n");
            fprintf(stdout, "  -debug             Enable debug logging and diagnostics\n");
             fprintf(stdout, "  -help,--help,-h    Show this help\n\n");
            fprintf(stdout, "Console commands:\n");
            fprintf(stdout, "  connect(\"host:port\")        Join a server (retail script call)\n");
            fprintf(stdout, "  watchServer <host:port>     Connect as an anonymous observer\n");
            fprintf(stdout, "  loadMission <name>          Load a local mission\n");
             fprintf(stdout, "  playdemo <path>             Play a demo recording\n");
            fprintf(stdout, "  quit                        Exit\n\n");
            fprintf(stdout, "Diagnostics: stderr includes TORCH-RUN-START; console.log is written\n");
            fprintf(stdout, "under -output (default: ~/.torch).\n\n");
            fprintf(stdout, "Script args are passed through unmodified to the init script.\n\n");
            fprintf(stdout, "Controls:\n");
            fprintf(stdout, "  WASD               Move / free camera\n");
            fprintf(stdout, "  Mouse              Look around\n");
            fprintf(stdout, "  Left Click         Fire weapon\n");
            fprintf(stdout, "  Right Click        Alt fire\n");
            fprintf(stdout, "  Space              Jump / Jet\n");
            fprintf(stdout, "  F1                 Free camera toggle\n");
            fprintf(stdout, "  F2                 Orbit camera (demo)\n");
            fprintf(stdout, "  1-3                Select authored camera (mapper)\n");
            fprintf(stdout, "  R / Right Click    Cycle spectate target (demo/observer)\n");
            fprintf(stdout, "  F3                 Open recorded target finder (demo)\n");
            fprintf(stdout, "  F4                 Toggle first-person camera (demo)\n");
            fprintf(stdout, "  P                  Pause demo\n");
            fprintf(stdout, "  .                  Step demo frame\n");
             fprintf(stdout, "  Tab                Scoreboard\n");
             fprintf(stdout, "  ~                  Console\n");
             fprintf(stdout, "  Pause              Developer panel\n");
             fprintf(stdout, "  Alt+Enter          Toggle fullscreen\n");
             fprintf(stdout, "  Print Screen       Save a screenshot under the output directory\n");
             fprintf(stdout, "  F12                Save a camera/mission snapshot to snapshot.png\n");
             fprintf(stdout, "  ESC                Pause / Quit\n");
            fprintf(stdout, "  1-0                Select weapon\n");
            fprintf(stdout, "  -mapper mode:\n");
            fprintf(stdout, "  WASD+Mouse         Free-fly camera\n");
            fprintf(stdout, "  Shift              3x camera speed\n");
            fprintf(stdout, "  Ctrl               0.25x camera speed\n");
            fprintf(stdout, "  Space/Ctrl         Move up/down\n");
            fprintf(stdout, "  ESC                Quit\n");
            std::exit(0);
        }
        if (strcmp(argv[i], "-version") == 0 || strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            fprintf(stdout, "Torch v" TORCH_VERSION_STRING "\n");
            std::exit(0);
        }
    }

    // Reject malformed engine options before taking the single-instance lock.
    // Unknown arguments remain available to TorqueScript as passthrough args.
    const char* valueOptions[] = {
        "-data", "-preview", "-mapper", "-mapper-camera", "-demo", "--demo",
                 "-playdemo", "-demo-master-server", "-testshape", "-testdif", "-exec", "-e", "-compile", "-c",
        "-init", "-i", "-quit-after-frames", "-output", "-mod", "-preload", "-p",
        "-previewImg", "-w", "-watermark", "-canvasBg", "-width", "-height",
        "-won", "-won-server", "-won-verifier", "-won-master-sources", "-won-base-port", "-won-bind",
        "-t2-build", nullptr
    };
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-campos") == 0 || strcmp(argv[i], "-camtarget") == 0) {
            auto numericCoordinate = [](const char* value) {
                char* end = nullptr;
                errno = 0;
                const float parsed = strtof(value, &end);
                return errno != ERANGE && end != value && *end == '\0' && std::isfinite(parsed);
            };
            if (i + 3 >= argc || !numericCoordinate(argv[i + 1]) ||
                !numericCoordinate(argv[i + 2]) || !numericCoordinate(argv[i + 3])) {
                fprintf(stderr, "Missing value for %s\n", argv[i]);
                return false;
            }
            i += 3;
            continue;
        }
        bool takesValue = false;
        for (int n = 0; valueOptions[n]; ++n) {
            if (strcmp(argv[i], valueOptions[n]) == 0) { takesValue = true; break; }
        }
        if (!takesValue) continue;
        if (i + 1 >= argc || argv[i + 1][0] == '-') {
            fprintf(stderr, "Missing value for %s\n", argv[i]);
            return false;
        }
        if (strcmp(argv[i], "-quit-after-frames") == 0) {
            int frames = 0;
            if (!parseNonNegativeInt(argv[i + 1], frames)) {
                fprintf(stderr, "Invalid frame count: %s\n", argv[i + 1]);
                return false;
            }
        } else if (strcmp(argv[i], "-mapper-camera") == 0) {
            int camera = 0;
            if (!parseNonNegativeInt(argv[i + 1], camera)) {
                fprintf(stderr, "Invalid mapper camera: %s\n", argv[i + 1]);
                return false;
            }
        }
        ++i;
    }

    // Incremental links can reuse this object file for many builds.
    struct stat executable{};
    std::tm modified{};
    char timestamp[64]{};
    if (::stat(torch_executable_path().c_str(), &executable) == 0 &&
        localtime_r(&executable.st_mtime, &modified) &&
        std::strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S %Z", &modified))
        Console::instance().printf(LogLevel::Info, "Torch v" TORCH_VERSION_STRING " (executable modified %s)", timestamp);
    else
        Console::instance().printf(LogLevel::Info, "Torch v" TORCH_VERSION_STRING);

    // Single-instance lock
    snprintf(s_lockPath, sizeof(s_lockPath), "%s/torch.lock", torchTempDir().c_str());
    lockFd = open(s_lockPath, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (lockFd < 0 || flock(lockFd, LOCK_EX | LOCK_NB) < 0) {
        if (lockFd >= 0) { close(lockFd); lockFd = -1; }
        Console::instance().printf(LogLevel::Error, "Another instance is already running");
        return false;
    }
    [[maybe_unused]] auto releaseLock = [this]() {
        if (lockFd >= 0) { close(lockFd); unlink(s_lockPath); lockFd = -1; }
    };

    // Signal handlers for crash cleanup
    {
        static int* lockFdPtr = &lockFd;
#ifdef _WIN32
        auto handler = [](int sig) {
            if (lockFdPtr && *lockFdPtr >= 0) { close(*lockFdPtr); unlink(s_lockPath); *lockFdPtr = -1; }
            _exit(128 + sig);
        };
        signal(SIGINT, handler);
        signal(SIGTERM, handler);
#else
        struct sigaction sa{};
        sa.sa_handler = [](int sig) {
            if (lockFdPtr && *lockFdPtr >= 0) { close(*lockFdPtr); unlink(s_lockPath); *lockFdPtr = -1; }
            _exit(128 + sig);
        };
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;
        sigaction(SIGINT, &sa, nullptr);
        sigaction(SIGTERM, &sa, nullptr);
#endif
    }

    // Load config from torch.cfg
    std::string dataDir = ".";
    std::string outputDir = "";
    std::string modPath = "base";
    std::string exeDir = ".";
    std::map<std::string, std::string> wonCfg, t2Cfg, wonCli, t2Cli;
    std::string initScriptSetting;  // from torch.cfg; empty = no init script
    std::string configPath = "torch.cfg";
    g_configPath = configPath;
    if (argc > 0) {
        const auto executable = torch_executable_path();
        if (!executable.empty()) exeDir = std::filesystem::path(executable).parent_path().string();
    }
    {
        std::ifstream cfg("torch.cfg");
        if (!cfg) {
            // Try next to the executable
            std::string cfgPath = exeDir + "/torch.cfg";
            cfg.clear();
            cfg.open(cfgPath);
            if (cfg) configPath = cfgPath;
        }
        g_configPath = configPath;
        if (cfg) {
            std::string line;
            while (std::getline(cfg, line)) {
                // Skip comments and empty lines
                if (line.empty() || line[0] == '#' || line[0] == ';') continue;
                auto eq = line.find('=');
                if (eq == std::string::npos) continue;
                std::string key = line.substr(0, eq);
                std::string val = line.substr(eq + 1);
                // Trim whitespace
                auto trim = [](std::string& s) {
                    while (!s.empty() && (s[0]==' '||s[0]=='\t'||s[0]=='\r')) s.erase(0,1);
                    while (!s.empty() && (s.back()==' '||s.back()=='\t'||s.back()=='\r')) s.pop_back();
                };
                trim(key); trim(val);
                if (key.rfind("hook.", 0) == 0) HookOptions::instance().set(key.substr(5), val);
                if (key == "dataDir") dataDir = val;
                if (key == "outputDir") outputDir = val;
                if (key == "modPath") modPath = val;
                if (key == "initScript") initScriptSetting = val;
                if (key == "demoMasterServer")
                    Console::instance().setVariable("demoMasterServer", val.c_str());
                if (key == "demoAllowConnect")
                    Console::instance().setVariable("demoAllowConnect", val.c_str());
                if (key == "demoAllowWatch")
                    Console::instance().setVariable("demoAllowWatch", val.c_str());
                // WON emulator (src/won): off | local | remote, and its options.
                // The targeted Tribes 2 release: build identifier, demo header tag, DSO marker.
                if (key == "t2Build") t2Cfg["build"] = val;
                if (key == "t2DemoTag") t2Cfg["demoTag"] = val;
                if (key == "t2DsoMarker") t2Cfg["dsoMarker"] = val;
                if (key == "wonMode") wonCfg["mode"] = val;
                if (key == "wonEndpoint") wonCfg["endpoint"] = val;
                if (key == "wonVerifier") wonCfg["verifier"] = val;
                if (key == "wonBind") wonCfg["bind"] = val;
                if (key == "wonAdvertise") wonCfg["advertise"] = val;
                if (key == "wonBasePort") wonCfg["basePort"] = val;
                if (key == "wonCdKeyPolicy") wonCfg["cdKeyPolicy"] = val;
                if (key == "wonAutoEnroll") wonCfg["autoEnroll"] = val;
                if (key == "wonRefreshTribesnext") wonCfg["refreshTribesnext"] = val;
                if (key == "wonAccountCreation") wonCfg["accountCreation"] = val;
                if (key == "wonCdKeyProduct") wonCfg["cdKeyProduct"] = val;
                if (key == "wonMotdEditors") wonCfg["motdEditors"] = val;
                if (key == "wonTribesNext") wonCfg["tribesnext"] = val;
                // netTrace = 1: log each remote command a connection carries (the TORCH_NET_TRACE switch), to see
                // where a join stops.
                if (key == "netTrace" && val != "0" && val != "false") setenv("TORCH_NET_TRACE", "1", 0);
                // memPatch = off | warn | write (script/mem_patch.h). Default warn.
                if (key == "memPatch") MemPatch::setMode(MemPatch::parseMode(val));
                if (key == "wonStoreDirs") wonCfg["storeDirs"] = val;
                if (key == "wonServerTribesNextAuth") wonCfg["serverTribesnextAuth"] = val;
                if (key == "wonPublicAddress") wonCfg["publicAddress"] = val;
                if (key == "wonMasterSources") wonCfg["masterSources"] = val;
                if (key == "wonMeshAuth") wonCfg["meshAuth"] = val;
                if (key == "wonMeshMaster") wonCfg["meshMaster"] = val;
                if (key == "wonMeshCommunity") wonCfg["meshCommunity"] = val;
                if (key == "wonMeshGameAuth") wonCfg["meshGameAuth"] = val;
                if (key == "wonMeshSidecar") wonCfg["meshSidecar"] = val;
                if (key == "wonMeshBootstrap") wonCfg["meshBootstrap"] = val;
                if (key == "wonTribesNextMasterUrl") wonCfg["tribesnextMasterUrl"] = val;
                // New rendering configuration options
                if (key == "terrainLightmapResolution") {
                    Console::instance().setVariable("terrainLightmapResolution", val.c_str());
                }
                if (key == "enableDynamicShadows") {
                    Console::instance().setVariable("enableDynamicShadows", val.c_str());
                }
                if (key == "detailTextureCount") {
                    Console::instance().setVariable("detailTextureCount", val.c_str());
                }
                if (key == "previewImg") previewImgPath = val;
                if (key == "canvasBg") canvasBgPath = val;
                if (key == "preload") {
                    // Comma-separated list of files to load at startup
                    size_t pos = 0, comma;
                    while ((comma = val.find(',', pos)) != std::string::npos) {
                        std::string f = val.substr(pos, comma - pos);
                        auto trim = [](std::string& s) { while (!s.empty()&&s[0]==' ') s.erase(0,1); while (!s.empty()&&s.back()==' ') s.pop_back(); };
                        trim(f);
                        if (!f.empty()) preloadFiles.push_back(f);
                        pos = comma + 1;
                    }
                    std::string f = val.substr(pos);
                    auto trim = [](std::string& s) { while (!s.empty()&&s[0]==' ') s.erase(0,1); while (!s.empty()&&s.back()==' ') s.pop_back(); };
                    trim(f);
                    if (!f.empty()) preloadFiles.push_back(f);
                }
            }
        }
    }
    // Expand ~ to $HOME in directory paths
    auto expandHome = [](std::string& p) {
        if (!p.empty() && p[0] == '~') {
            const char* home = getenv("HOME");
#ifdef _WIN32
            if (!home || !*home) home = getenv("USERPROFILE");
#endif
            if (home) p = std::string(home) + p.substr(1);
        }
    };
    expandHome(dataDir);
    if (dataDir == ".") dataDir = exeDir + "/data";

    // Parse args
    bool noLogin = false;
    bool frameTimingRequested = false;
    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "-data") == 0) && i + 1 < argc) dataDir = argv[i + 1];
        if ((strcmp(argv[i], "-width") == 0) && i + 1 < argc)
            Console::instance().setVariable("videoWidth", argv[i + 1]);
        if (strcmp(argv[i], "-height") == 0 && i + 1 < argc)
            Console::instance().setVariable("videoHeight", argv[i + 1]);
        if (strcmp(argv[i], "-quit-after-frames") == 0 && i + 1 < argc) {
            parseNonNegativeInt(argv[i + 1], maxFrames);
        }
        if (strcmp(argv[i], "-output") == 0 && i + 1 < argc) outputDir = argv[i + 1];
        if (strcmp(argv[i], "-mod") == 0 && i + 1 < argc) {
            modPath = argv[i + 1];
        }
        if (strcmp(argv[i], "-online") == 0) Console::instance().setVariable("online", "1");
        if (strcmp(argv[i], "-demo-mode") == 0) {
            demoMode = true;
            Console::instance().setVariable("demoMode", "1");
        }
        if (strcmp(argv[i], "-demo-master-server") == 0 && i + 1 < argc)
            Console::instance().setVariable("demoMasterServer", argv[i + 1]);
        // Emulator and targeted release; these win over the environment and torch.cfg.
        if (i + 1 < argc) {
            const char* v = argv[i + 1];
            if (strcmp(argv[i], "-won") == 0) wonCli["mode"] = v;
            else if (strcmp(argv[i], "-won-server") == 0) { wonCli["mode"] = "remote"; wonCli["endpoint"] = v; }
            else if (strcmp(argv[i], "-won-verifier") == 0) wonCli["verifier"] = v;
            else if (strcmp(argv[i], "-won-master-sources") == 0) wonCli["masterSources"] = v;
            else if (strcmp(argv[i], "-won-base-port") == 0) wonCli["basePort"] = v;
            else if (strcmp(argv[i], "-won-bind") == 0) wonCli["bind"] = v;
            else if (strcmp(argv[i], "-t2-build") == 0) t2Cli["build"] = v;
        }
        if (strcmp(argv[i], "-nologin") == 0) noLogin = true;
        if (strcmp(argv[i], "-frametiming") == 0) frameTimingRequested = true;
        if (strcmp(argv[i], "-debug") == 0) Console::instance().setLogLevel(LogLevel::Debug);
        if (strcmp(argv[i], "-preview") == 0 && i + 1 < argc) previewMap = argv[i + 1];
        if (strcmp(argv[i], "-mapper") == 0 && i + 1 < argc) { mapperMap = argv[i + 1]; mapperMode = true; noLogin = true; }
        if (strcmp(argv[i], "-mapper-camera") == 0 && i + 1 < argc)
            mapperCamera = atoi(argv[i + 1]);
        if (strcmp(argv[i], "-campos") == 0 && i + 3 < argc) {
            previewCamPos.x = (float)atof(argv[i + 1]);
            previewCamPos.y = (float)atof(argv[i + 2]);
            previewCamPos.z = (float)atof(argv[i + 3]);
            usePreviewCam = true;
            explicitPreviewCamera = true;
        }
        if (strcmp(argv[i], "-camtarget") == 0 && i + 3 < argc) {
            previewCamTarget.x = (float)atof(argv[i + 1]);
            previewCamTarget.y = (float)atof(argv[i + 2]);
            previewCamTarget.z = (float)atof(argv[i + 3]);
            usePreviewCam = true;
            explicitPreviewCamera = true;
        }
        if ((strcmp(argv[i], "-demo") == 0 || strcmp(argv[i], "--demo") == 0 ||
             strcmp(argv[i], "-playdemo") == 0) && i + 1 < argc)
            demoPath = argv[i + 1];
        if (strcmp(argv[i], "-testshape") == 0 && i + 1 < argc)
            testShapePath = argv[i + 1];
        if (strcmp(argv[i], "-testdif") == 0 && i + 1 < argc)
            testDifPath = argv[i + 1];
        if (strcmp(argv[i], "-shapeviewer") == 0 || strcmp(argv[i], "-sv") == 0)
            shapeViewerMode = true;
        if ((strcmp(argv[i], "-exec") == 0 || strcmp(argv[i], "-e") == 0) && i + 1 < argc)
            execFile = argv[i + 1];
        if ((strcmp(argv[i], "-init") == 0 || strcmp(argv[i], "-i") == 0) && i + 1 < argc) {
            execFile = argv[i + 1];
            Console::instance().setVariable("initScript", argv[i + 1]);
            persistConfigValue(g_configPath, "initScript", argv[i + 1]);
        }
        if ((strcmp(argv[i], "-compile") == 0 || strcmp(argv[i], "-c") == 0) && i + 1 < argc)
            compileFile = argv[i + 1];
        if ((strcmp(argv[i], "-previewImg") == 0 || strcmp(argv[i], "-w") == 0 || strcmp(argv[i], "-watermark") == 0) && i + 1 < argc)
            previewImgPath = argv[i + 1];
        if (strcmp(argv[i], "-canvasBg") == 0 && i + 1 < argc)
            canvasBgPath = argv[i + 1];
        if ((strcmp(argv[i], "-preload") == 0 || strcmp(argv[i], "-p") == 0) && i + 1 < argc) {
            std::string val = argv[i + 1];
            size_t pos = 0, comma;
            while ((comma = val.find(',', pos)) != std::string::npos) {
                std::string f = val.substr(pos, comma - pos);
                auto trim = [](std::string& s) { while (!s.empty()&&s[0]==' ') s.erase(0,1); while (!s.empty()&&s.back()==' ') s.pop_back(); };
                trim(f);
                if (!f.empty()) preloadFiles.push_back(f);
                pos = comma + 1;
            }
            std::string f = val.substr(pos);
            auto trim = [](std::string& s) { while (!s.empty()&&s[0]==' ') s.erase(0,1); while (!s.empty()&&s.back()==' ') s.pop_back(); };
            trim(f);
            if (!f.empty()) preloadFiles.push_back(f);
        }
    }
    // A demo must not enter the normal login/bootstrap transition. The demo
    // is loaded explicitly after the GUI is ready below.
    if (demoPath.empty()) demoPath = findDemoLaunchPath(argc, argv);
    // Preview and mapper are local inspection modes, so neither may enter the
    // retail login transition before its world is loaded.
    noLogin = shouldSkipLogin(demoMode, !demoPath.empty(),
                              noLogin || mapperMode || !previewMap.empty());

    // Command-line output overrides are parsed after config initialization.
    // Rebind the runtime paths so previews and scripts use the same root.
    expandHome(dataDir);
    expandHome(outputDir);
    std::string zipDataPath;
    std::string zipDataPrefix;
    {
        const size_t qualifier = dataDir.find('#');
        const std::string archivePath = dataDir.substr(0, qualifier);
        std::string extension = std::filesystem::path(archivePath).extension().string();
        for (char& c : extension) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (extension == ".zip") {
            zipDataPath = archivePath;
            if (qualifier != std::string::npos) zipDataPrefix = dataDir.substr(qualifier + 1);
            for (char& c : zipDataPrefix) if (c == '\\') c = '/';
            while (!zipDataPrefix.empty() && zipDataPrefix.front() == '/') zipDataPrefix.erase(zipDataPrefix.begin());
            while (!zipDataPrefix.empty() && zipDataPrefix.back() == '/') zipDataPrefix.pop_back();
            if (!zipDataPrefix.empty() && !TorchPath::isSafeLogicalPath(zipDataPrefix.c_str())) {
                Console::instance().printf(LogLevel::Error, "Unsafe dataDir archive prefix: %s", zipDataPrefix.c_str());
                return false;
            }
        } else if (qualifier != std::string::npos) {
            Console::instance().printf(LogLevel::Error, "dataDir qualifier requires a .zip archive: %s", dataDir.c_str());
            return false;
        }
    }
    if (outputDir.empty()) {
        const char* home = getenv("HOME");
#ifdef _WIN32
        if (!home || !*home) home = getenv("USERPROFILE");
#endif
        outputDir = home ? std::string(home) + "/.torch" :
            (zipDataPath.empty() ? dataDir : std::string("."));
    }
    Console::instance().setVariable("dataDir", dataDir.c_str());
    // initScript comes from torch.cfg (may be empty); -init overrides it.
    if (!initScriptSetting.empty() && !*Console::instance().getStringVariable("initScript", ""))
        Console::instance().setVariable("initScript", initScriptSetting.c_str());
    Console::instance().setVariable("modPath", modPath.c_str());
    std::error_code outputError;
    std::filesystem::create_directories(outputDir, outputError);
    if (outputError) {
        Console::instance().printf(LogLevel::Error, "Cannot create output directory: %s", outputDir.c_str());
    } else {
        Console::instance().setVariable("outputDir", outputDir.c_str());
        Console::instance().setLogFile((outputDir + "/console.log").c_str());
        Console::instance().setVariable("$ConsoleLogPath", (outputDir + "/console.log").c_str());
    }
    // Targeted Tribes 2 release (core/t2_version.h): t2Build picks a preset (25034, 24834) or a custom
    // build identifier; t2DemoTag / t2DsoMarker then override the preset's tags. Numbers take 0x hex.
    {
        auto pick = [&](const char* key, const char* env) {
            if (auto c = t2Cli.find(key); c != t2Cli.end()) return c->second;
            const char* e = getenv(env);
            if (e && *e) return std::string(e);
            auto it = t2Cfg.find(key);
            return it == t2Cfg.end() ? std::string() : it->second;
        };
        auto number = [](const std::string& s, uint32_t& out) {
            char* end = nullptr;
            unsigned long v = strtoul(s.c_str(), &end, 0);
            if (s.empty() || *end) return false;
            out = (uint32_t)v;
            return true;
        };
        uint32_t v = 0;
        std::string build = pick("build", "TORCH_T2_BUILD");
        if (build == "demo") build = "24837";
        if (!build.empty()) {
            if (number(build, v)) T2Version::selectBuild(v);
            else Console::instance().printf(LogLevel::Warn, "t2Build '%s' is not a number", build.c_str());
        }
        const std::string tag = pick("demoTag", "TORCH_T2_DEMO_TAG");
        if (!tag.empty() && number(tag, v)) T2Version::state().demoTag = v;
        const std::string marker = pick("dsoMarker", "TORCH_T2_DSO_MARKER");
        if (!marker.empty() && number(marker, v)) T2Version::state().dsoMarker = v;
        // A demo target runs from demo_base with isDemo()==1 and its compiled-only init
        // script, unless -mod / -init chose otherwise.
        if (const T2Version::Target* t = T2Version::presetForBuild(T2Version::build()); t && t->isDemo) {
            bool modGiven = false, initGiven = false;
            for (int i = 1; i + 1 < argc; ++i) {
                modGiven |= strcmp(argv[i], "-mod") == 0;
                initGiven |= strcmp(argv[i], "-init") == 0 || strcmp(argv[i], "-i") == 0;
            }
            if (!modGiven && *t->modDir) {
                modPath = t->modDir;
                Console::instance().setVariable("modPath", modPath.c_str());
            }
            if (!initGiven && *t->initScript)
                Console::instance().setVariable("initScript", t->initScript);
            demoMode = true;
            Console::instance().setVariable("demoMode", "1");
        }
        Console::instance().printf(LogLevel::Info, "Targeting Tribes 2 build %u (demo tag 0x%08X, DSO marker 0x%x)",
                                   (unsigned)T2Version::build(), (unsigned)T2Version::demoTag(),
                                   (unsigned)T2Version::dsoMarker());
    }
    // WON emulator: cfg keys, overridden by TORCH_WON_* environment variables.
    {
        auto pick = [&](const char* key, const char* env) {
            if (auto c = wonCli.find(key); c != wonCli.end()) return c->second;
            const char* e = getenv(env);
            if (e && *e) return std::string(e);
            auto it = wonCfg.find(key);
            return it == wonCfg.end() ? std::string() : it->second;
        };
        // The defaults are written to torch.cfg the first time, so they stay on (the TribesNext .store
        // and online play need them) and show up there to edit.
        if (!g_configPath.empty()) {
            for (const auto& [cfgKey, key, value] : {std::tuple<const char*, const char*, const char*>{"wonMode", "mode", "local"},
                                                     {"wonRefreshTribesnext", "refreshTribesnext", "1"},
                                                     {"wonAccountCreation", "accountCreation", "0"},
                                                     {"wonMasterSources", "masterSources", "tribesnext,lan"}})
                if (!wonCfg.count(key)) {
                    persistConfigValue(g_configPath, cfgKey, value);
                    wonCfg[key] = value;
                }
        }
        won::WonSettings ws;
        const std::string mode = pick("mode", "TORCH_WON_MODE");
        // On by default: a local emulator, unless torch.cfg, the environment or -won says otherwise.
        ws.mode = mode == "remote" ? won::WonSettings::Mode::Remote
                : mode == "off" ? won::WonSettings::Mode::Off : won::WonSettings::Mode::Local;
        const auto readMeshFlag = [&](const char* key, const char* env, bool& value) {
            const std::string flag = pick(key, env);
            if (!flag.empty()) {
                ws.meshSettings = true;
                value = flag == "1" || flag == "true";
            }
        };
        readMeshFlag("meshAuth", "TORCH_WON_MESH_AUTH", ws.meshAuth);
        readMeshFlag("meshMaster", "TORCH_WON_MESH_MASTER", ws.meshMaster);
        readMeshFlag("meshCommunity", "TORCH_WON_MESH_COMMUNITY", ws.meshCommunity);
        readMeshFlag("meshGameAuth", "TORCH_WON_MESH_GAME_AUTH", ws.meshGameAuth);
        ws.meshSidecar = pick("meshSidecar", "TORCH_WON_MESH_SIDECAR");
        ws.meshBootstrap = pick("meshBootstrap", "TORCH_WON_MESH_BOOTSTRAP");
        #ifdef _WIN32
        const char* meshExecutable = "/won-mesh.exe";
#else
        const char* meshExecutable = "/won-mesh";
#endif
        ws.meshDefaultSidecar = exeDir + meshExecutable;
#ifdef TORCH_SOURCE_DIR
        if (!std::filesystem::is_regular_file(ws.meshDefaultSidecar))
            ws.meshDefaultSidecar = std::string(TORCH_SOURCE_DIR) + "/third_party/wonemu/p2p" + meshExecutable;
#endif
        ws.stateDir = outputDir + "/won";
        if (ws.mode == won::WonSettings::Mode::Off) won::WonRuntime::instance().configure(ws);
        else {
            const std::string endpoint = pick("endpoint", "TORCH_WON_ENDPOINT");
            if (!endpoint.empty()) {
                size_t colon = endpoint.rfind(':');
                ws.directoryHost = colon == std::string::npos ? endpoint : endpoint.substr(0, colon);
                if (colon != std::string::npos) ws.directoryPort = atoi(endpoint.c_str() + colon + 1);
            }
            ws.verifierPath = pick("verifier", "TORCH_WON_VERIFIER");
            const std::string bind = pick("bind", "TORCH_WON_BIND");
            if (!bind.empty()) ws.bind = ws.advertise = bind;
            const std::string adv = pick("advertise", "TORCH_WON_ADVERTISE");
            if (!adv.empty()) ws.advertise = adv;
            const std::string bp = pick("basePort", "TORCH_WON_BASE_PORT");
            if (!bp.empty()) ws.basePort = atoi(bp.c_str());
            ws.cdKeyPolicy = won::parseCdKeyPolicy(pick("cdKeyPolicy", "TORCH_WON_CDKEY_POLICY"));
            const std::string ms = pick("masterSources", "TORCH_WON_MASTER_SOURCES");
            if (!ms.empty()) ws.masterSources = ms;
            const std::string tnUrl = pick("tribesnextMasterUrl", "TORCH_WON_TRIBESNEXT_MASTER_URL");
            if (!tnUrl.empty()) ws.tribesnextMasterUrl = tnUrl;
            const std::string product = pick("cdKeyProduct", "TORCH_WON_CDKEY_PRODUCT");
            if (!product.empty()) ws.cdKeyProduct = product;
            const std::string editors = pick("motdEditors", "TORCH_WON_MOTD_EDITORS");
            for (size_t p = 0; p <= editors.size() && !editors.empty();) {
                size_t c = editors.find(',', p);
                std::string name = editors.substr(p, c == std::string::npos ? std::string::npos : c - p);
                while (!name.empty() && name.front() == ' ') name.erase(name.begin());
                while (!name.empty() && name.back() == ' ') name.pop_back();
                if (!name.empty()) ws.motdEditors.push_back(name);
                if (c == std::string::npos) break;
                p = c + 1;
            }
            const std::string tn = pick("tribesnext", "TORCH_WON_TRIBESNEXT");
            if (!tn.empty()) ws.tribesnext = tn != "0" && tn != "false";
            ws.publicAddress = pick("publicAddress", "TORCH_WON_PUBLIC_ADDRESS");
            // TribesNext keeps public.store / private.store in the game's mod folder.
            ws.storeDirs.push_back(outputDir + "/" + modPath);
            // More folders holding public.store / private.store (a retail install's base folder, say),
            // comma separated; the first folder above is where a fetched account key is saved.
            {
                const std::string extra = pick("storeDirs", "TORCH_WON_STORE_DIRS");
                for (size_t p = 0; p <= extra.size() && !extra.empty();) {
                    size_t c = extra.find(',', p);
                    std::string dir = extra.substr(p, c == std::string::npos ? std::string::npos : c - p);
                    while (!dir.empty() && dir.front() == ' ') dir.erase(dir.begin());
                    while (!dir.empty() && dir.back() == ' ') dir.pop_back();
                    if (!dir.empty()) ws.storeDirs.push_back(dir);
                    if (c == std::string::npos) break;
                    p = c + 1;
                }
            }
            if (std::filesystem::is_directory(std::filesystem::path(dataDir) / modPath))
                ws.storeDirs.push_back((std::filesystem::path(dataDir) / modPath).string());
            const std::string enroll = pick("autoEnroll", "TORCH_WON_AUTOENROLL");
            if (!enroll.empty()) ws.autoEnroll = enroll != "0" && enroll != "false";
            const std::string refresh = pick("refreshTribesnext", "TORCH_WON_REFRESH_TRIBESNEXT");
            if (!refresh.empty()) ws.refreshTribesnext = refresh != "0" && refresh != "false";
            const std::string serverAuth = pick("serverTribesnextAuth", "TORCH_WON_SERVER_TRIBESNEXT_AUTH");
            if (!serverAuth.empty()) ws.tribesnextServerAuth = serverAuth != "0" && serverAuth != "false";
            const std::string create = pick("accountCreation", "TORCH_WON_ACCOUNT_CREATION");
            if (!create.empty()) ws.accountCreation = create != "0" && create != "false";
            std::string err;
            const char* modeName = ws.mode == won::WonSettings::Mode::Remote ? "remote" : "local";
            if (won::WonRuntime::instance().configure(ws, &err)) {
                Console::instance().printf(LogLevel::Info, "WON: %s mode, directory %s:%d", modeName,
                                           won::WonRuntime::instance().settings().directoryHost.c_str(),
                                           won::WonRuntime::instance().settings().directoryPort);
                if (!won::WonRuntime::instance().note().empty())
                    Console::instance().printf(LogLevel::Info, "WON: %s", won::WonRuntime::instance().note().c_str());
            } else {
                Console::instance().printf(LogLevel::Error, "WON: %s mode unavailable: %s", modeName, err.c_str());
            }
        }
    }
    if (frameTimingRequested || getenv("TORCH_FRAMETIMING")) {
        FrameTelemetry::get().enable(outputDir + "/frametimes.csv");
        Console::instance().printf(LogLevel::Info, "Frame timing on: %s/frametimes.csv", outputDir.c_str());
    }

    // Store command-line args for passthrough to init scripts (exclude engine-only flags)
    {
        // Engine flags that take no value args (or are already consumed)
        auto isEngineFlag = [](const char* a) {
            const char* flags[] = {
                "-help", "-h", "--help", "-version", "-v", "--version",
                "-shapeviewer", "-sv",
                nullptr
            };
            for (int f = 0; flags[f]; f++)
                if (strcmp(a, flags[f]) == 0) return true;
            return false;
        };
        // Engine flags that take 1 value arg
        auto isEngineFlagWithArg = [](const char* a) {
            const char* flags[] = {
                "-data", "-preview", "-mapper", "-mapper-camera", "-demo", "--demo", "-playdemo", "-testshape",
                "-testdif", "-preload", "-p", "-previewImg", "-w", "-watermark", "-canvasBg",
                 "-exec", "-e", "-compile", "-c", "-init", "-i", "-quit-after-frames", "-output", "-mod",
                 "-demo-master-server",
                "-won", "-won-server", "-won-verifier", "-won-master-sources", "-won-base-port", "-won-bind",
                "-t2-build",
                "-width", "-height",
                nullptr
            };
            for (int f = 0; flags[f]; f++)
                if (strcmp(a, flags[f]) == 0) return true;
            return false;
        };
        // Engine flags that take 3 value args
        auto isEngineFlagWith3Args = [](const char* a) {
            return strcmp(a, "-campos") == 0 || strcmp(a, "-camtarget") == 0;
        };
        for (int i = 0; i < argc; i++) {
            if (isEngineFlag(argv[i])) continue;
            if (isEngineFlagWithArg(argv[i])) { i++; continue; } // skip flag + its arg
            if (isEngineFlagWith3Args(argv[i])) { i += 3; continue; } // skip flag + 3 args
            if (!cmdArgs.empty()) cmdArgs += " ";
            cmdArgs += argv[i];
        }
    }

    // Init subsystems
    tim = new Timer;
    con = &Console::instance();
    plat = new Platform;
    filesys = new FileSystem;
    ren = new Renderer;
    aud = new AudioSystem;
    scr = new ScriptEngine;
    net = new NetworkManager;
    g = new Game;
    gLocalClientStarted = [this](GameConnection& connection) { g->startLiveClient(connection); };
    g->menu().setActive(false);
    gui = new GuiRenderer;

    // Platform
    PlatformConfig pconfig;
    pconfig.title = "TORCH";
    pconfig.width = Console::instance().getIntVariable("videoWidth", 1920);
    pconfig.height = Console::instance().getIntVariable("videoHeight", 1080);
#ifndef TORCH_DEDICATED
    if (!plat->init(pconfig)) { releaseLock(); return false; }
    plat->onToggleFullscreen = [] { Console::instance().execute("toggleFullscreen();"); };
#endif

    // File System - only the configured stock Tribes 2 installation is a
    // production resource source. Project-local assets and generated output
    // must not silently alter startup or map rendering.
    std::vector<std::string> paths;
    auto addDataPath = [&paths](const std::string& path) {
        if (path.empty() || std::find(paths.begin(), paths.end(), path) != paths.end()) return;
        std::error_code error;
        if (std::filesystem::is_directory(path, error)) paths.push_back(path);
    };

    // Keep the configured root semantics explicit.  A dataDir may itself be
    // the extracted base directory, or it may be an installation root with
    // base/classic siblings.  Loose files are searched in this order.
    const std::filesystem::path configuredRoot(zipDataPath.empty() ? dataDir : std::string());
    const std::string configuredName = zipDataPath.empty()
        ? configuredRoot.filename().string() : std::filesystem::path(zipDataPrefix).filename().string();
    const bool directBase = strcasecmp(configuredName.c_str(), "base") == 0;
    const std::filesystem::path installRoot = directBase ? configuredRoot.parent_path() : configuredRoot;
    const std::filesystem::path baseRoot = directBase ? configuredRoot : installRoot / "base";
    std::filesystem::path activeRoot;
    if (std::filesystem::path(modPath).is_absolute())
        activeRoot = modPath;
    else if (strcasecmp(modPath.c_str(), "base") == 0)
        activeRoot = baseRoot;
    else
        activeRoot = installRoot / modPath;

    // export() writes to <outputDir>/<mod>, standing in for the game's own
    // mod folder: mount it first so scripts read back what they wrote
    // (console_start's exec of prefs/ClientPrefs.cs).
    if (!outputDir.empty()) {
        std::error_code error;
        std::filesystem::create_directories(std::filesystem::path(outputDir) / modPath, error);
        addDataPath((std::filesystem::path(outputDir) / modPath).string());
        // The output root stands in for the game directory too: scripts name
        // some files from there (alxPlayMusic's base/music/<track>.mp3).
        addDataPath(outputDir);
    }
    if (zipDataPath.empty()) {
        addDataPath(activeRoot.string());
        addDataPath(baseRoot.string());
        if (!directBase) addDataPath(configuredRoot.string());
    }
    filesys->init(paths);
    filesys->setOriginalOnly(true);

    // Mount all game archives
    auto& fs = *filesys;
    std::vector<std::string> archives;

    // Scan base directory for .vl2 and .vol files
    auto scanArchives = [&](const std::string& dir) {
        std::vector<std::string> found;
        std::error_code error;
        for (std::filesystem::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
            if (!it->is_regular_file(error)) continue;
            std::string extension = it->path().extension().string();
            for (char& c : extension) c = (char)std::tolower((unsigned char)c);
            if (extension == ".vl2" || extension == ".vol")
                found.push_back(it->path().string());
        }
        std::sort(found.begin(), found.end());
        return found;
    };

    // Add base/fallback archives first and the active mod last.  FileSystem
    // searches archives in reverse mount order, matching loose-file priority.
    std::vector<std::string> archiveRoots;
    auto addArchiveRoot = [&archiveRoots](const std::filesystem::path& path) {
        const std::string value = path.string();
        if (value.empty() || std::find(archiveRoots.begin(), archiveRoots.end(), value) != archiveRoots.end()) return;
        std::error_code error;
        if (std::filesystem::is_directory(path, error)) archiveRoots.push_back(value);
    };
    ZipArchive* zipRoot = nullptr;
    if (!zipDataPath.empty()) {
        zipRoot = new ZipArchive;
        if (zipRoot->open(zipDataPath.c_str(), zipDataPrefix.c_str())) {
            fs.addArchive(zipRoot);
            std::vector<std::string> virtualArchiveRoots;
            auto addVirtualRoot = [&](std::string root) {
                if (!root.empty() && root.back() != '/') root.push_back('/');
                if (std::find(virtualArchiveRoots.begin(), virtualArchiveRoots.end(), root) ==
                    virtualArchiveRoots.end()) virtualArchiveRoots.push_back(std::move(root));
            };
            addVirtualRoot(directBase ? "" : "base");
            addVirtualRoot("");
            if (modPath != "base") addVirtualRoot(modPath);
            for (const auto& root : virtualArchiveRoots) {
                std::vector<std::string> found;
                const std::string pattern = root + "*.vl2";
                zipRoot->listFiles(pattern.c_str(), found);
                std::sort(found.begin(), found.end());
                archives.insert(archives.end(), found.begin(), found.end());
            }
        } else {
            delete zipRoot;
            zipRoot = nullptr;
        }
    } else {
        addArchiveRoot(baseRoot);
        addArchiveRoot(configuredRoot);
        addArchiveRoot(activeRoot);
        for (const auto& path : archiveRoots) {
            auto found = scanArchives(path);
            archives.insert(archives.end(), found.begin(), found.end());
        }
    }

    // MapGenius is the generated modern-rendering overlay. Mount it after the
    // stock archives so its profiles and encoded companions win deterministically.
    auto isMapGeniusArchive = [](const std::string& path) {
        std::string name = std::filesystem::path(path).filename().string();
        for (char& c : name) c = (char)std::tolower((unsigned char)c);
        return name == "mapgenius.vl2";
    };
    std::stable_sort(archives.begin(), archives.end(), [&](const std::string& a, const std::string& b) {
        return !isMapGeniusArchive(a) && isMapGeniusArchive(b);
    });
    std::vector<std::string> mountedMapGenius;
    auto reportMapGeniusMount = [&](const std::string& path) {
        if (!isMapGeniusArchive(path)) return;
        mountedMapGenius.push_back(path);
        Console::instance().printf(LogLevel::Info, "Mounted MapGenius VL2: %s", path.c_str());
    };
    auto reportMapGeniusFailure = [&](const std::string& path) {
        if (isMapGeniusArchive(path))
            Console::instance().printf(LogLevel::Warn, "Failed to mount MapGenius VL2: %s", path.c_str());
    };
    Console::instance().printf(LogLevel::Info, "Found %zu archives", archives.size());
    for (auto& a : archives) {
        if (zipRoot) {
            auto* nested = new ZipArchive;
            if (nested->openMember(*zipRoot, a.c_str())) {
                fs.addArchive(nested);
                reportMapGeniusMount(a);
            } else {
                delete nested;
                reportMapGeniusFailure(a);
            }
            continue;
        }
        std::string extension = std::filesystem::path(a).extension().string();
        for (char& c : extension) c = (char)std::tolower((unsigned char)c);
        if (extension == ".vl2") {
            auto* vl2 = new Vl2Archive;
            if (vl2->open(a.c_str())) {
                fs.addArchive(vl2);
                Console::instance().printf(LogLevel::Debug, "Mounted VL2: %s", a.c_str());
                reportMapGeniusMount(a);
            } else {
                delete vl2;
                reportMapGeniusFailure(a);
            }
        } else {
            auto* vol = new VolArchive;
            if (vol->open(a.c_str())) {
                fs.addArchive(vol);
                Console::instance().printf(LogLevel::Debug, "Mounted VOL: %s", a.c_str());
            } else {
                delete vol;
            }
        }
    }

    // The optional grid sky ships with T2Launch separately from the original
    // game data. When the configured game ZIP does not contain it, use an
    // existing launcher copy rather than requiring the ZIP to be modified.
    // Explicit output-directory add-ons below still take precedence.
    if (fs.read("textures/grid.dml").empty()) {
        std::vector<std::filesystem::path> candidates;
        if (const char* dir = std::getenv("T2LAUNCH_DIR"); dir && *dir)
            candidates.emplace_back(std::filesystem::path(dir) / "zGridSkyBox.vl2");
        if (const char* home = std::getenv("HOME"); home && *home)
            candidates.emplace_back(std::filesystem::path(home) / "t2launch" / "zGridSkyBox.vl2");
        for (const auto& path : candidates) {
            std::error_code error;
            if (!std::filesystem::is_regular_file(path, error)) continue;
            auto* vl2 = new Vl2Archive;
            if (vl2->open(path.string().c_str())) {
                fs.addArchive(vl2);
                Console::instance().printf(LogLevel::Info, "Mounted grid sky VL2: %s", path.string().c_str());
                break;
            }
            delete vl2;
        }
    }

    // Map packs and other add-on archives dropped in the output directory's
    // mod folder (<output>/<mod>/*.vl2, where export() already writes) mount
    // last, as a mod folder would. This is how a pack the data source lacks
    // (a zip cannot be extended) supplies its terrain, e.g. TWL_Damnation.
    if (!outputDir.empty()) {
        const std::string addOnRoot = (std::filesystem::path(outputDir) / modPath).string();
        auto alreadyMounted = [&](const std::string& archive) {
            if (zipRoot) return false;
            for (const auto& mounted : archives) {
                std::error_code error;
                if (std::filesystem::equivalent(archive, mounted, error) && !error) return true;
            }
            return false;
        };
        // MapGenius is a base overlay even when a different mod is active.
        // The normal add-on scan below already covers it for the base mod.
        if (strcasecmp(modPath.c_str(), "base") != 0) {
            const auto baseOverlayRoot = std::filesystem::path(outputDir) / "base";
            for (const std::string& archive : scanArchives(baseOverlayRoot.string())) {
                if (!isMapGeniusArchive(archive) || alreadyMounted(archive)) continue;
                auto* vl2 = new Vl2Archive;
                if (vl2->open(archive.c_str())) {
                    fs.addArchive(vl2);
                    reportMapGeniusMount(archive);
                } else {
                    delete vl2;
                    reportMapGeniusFailure(archive);
                }
            }
        }
        auto outputArchives = scanArchives(addOnRoot);
        std::stable_sort(outputArchives.begin(), outputArchives.end(), [&](const auto& a, const auto& b) {
            return !isMapGeniusArchive(a) && isMapGeniusArchive(b);
        });
        for (const std::string& archive : outputArchives) {
            if (alreadyMounted(archive)) continue;
            std::string extension = std::filesystem::path(archive).extension().string();
            for (char& c : extension) c = (char)std::tolower((unsigned char)c);
            if (extension != ".vl2") continue;
            auto* vl2 = new Vl2Archive;
            if (vl2->open(archive.c_str())) {
                fs.addArchive(vl2);
                Console::instance().printf(LogLevel::Info, "Mounted add-on VL2: %s", archive.c_str());
                reportMapGeniusMount(archive);
            } else {
                delete vl2;
                reportMapGeniusFailure(archive);
            }
        }
    }

    Console::instance().addCommand("mapGeniusStatus", [mountedMapGenius](int32_t, const char* const*) {
        auto& console = Console::instance();
        if (mountedMapGenius.empty()) {
            console.printf(LogLevel::Warn, "MapGenius.vl2 is not mounted. Check dataDir/base and outputDir/base.");
            return;
        }
        for (const auto& path : mountedMapGenius)
            console.printf(LogLevel::Info, "Mounted MapGenius VL2: %s", path.c_str());
    }, "mapGeniusStatus - show mounted MapGenius archives");

    if (!testDifPath.empty()) {
        std::string sourceName = testDifPath;
        std::vector<uint8_t> data = fs.read(testDifPath.c_str());
        if (data.empty()) {
            std::string fullPath = testDifPath;
            struct stat st;
            if (stat(fullPath.c_str(), &st) != 0) fullPath = dataDir + "/" + testDifPath;
            std::ifstream difFile(fullPath, std::ios::binary);
            if (difFile) {
                data.assign(std::istreambuf_iterator<char>(difFile), {});
                sourceName = fullPath;
            }
        }
        if (data.empty()) {
            Console::instance().printf(LogLevel::Error, "testdif: cannot resolve '%s'", testDifPath.c_str());
        } else {
            DIFLoadResult r = loadDIF(data.data(), data.size(), sourceName.c_str(), true);
            if (r.loaded) {
                size_t totalVerts = 0, totalTris = 0;
                for (auto& m : r.meshes) { totalVerts += m.vertices.size(); totalTris += m.indices.size() / 3; }
                Console::instance().printf(LogLevel::Info, "--- DIF test: '%s' ---", sourceName.c_str());
                Console::instance().printf(LogLevel::Info, "  Meshes:    %zu", r.meshes.size());
                Console::instance().printf(LogLevel::Info, "  Vertices:  %zu", totalVerts);
                Console::instance().printf(LogLevel::Info, "  Triangles: %zu", totalTris);
                Console::instance().printf(LogLevel::Info, "  Textures:  %zu", r.textures.size());
                Console::instance().printf(LogLevel::Info, "  Lightmaps: %zu", r.lightmaps.size());
                Console::instance().printf(LogLevel::Info, "  Materials: %zu", r.materialNames.size());
                Console::instance().printf(LogLevel::Info, "  BSP nodes: %zu", r.interiorBSP.size());
                Console::instance().printf(LogLevel::Info, "  Zones:     %zu", r.interiorZoneNeighbors.size());
                Console::instance().printf(LogLevel::Info, "  Portals:   %zu", r.interiorPortals.size());
                Console::instance().printf(LogLevel::Info, "  Alarm:     %s", r.hasAlarmState ? "yes" : "no");
                Console::instance().printf(LogLevel::Info, "  Animated lights: %zu (%zu relit lightmaps)",
                                           r.lighting.lights.size(), r.lighting.plans.size());
                int lLoaded = 0;
                for (auto& lm : r.lightmaps) if (lm.loaded) lLoaded++;
                Console::instance().printf(LogLevel::Info, "  Lightmaps loaded: %d/%zu", lLoaded, r.lightmaps.size());
            } else {
                Console::instance().printf(LogLevel::Error, "testdif: failed to load '%s'", sourceName.c_str());
            }
        }
        exit(0);
    }

    // Renderer
#ifndef TORCH_DEDICATED
    if (!ren->init(plat->nativeWindow())) { releaseLock(); return false; }
    ren->config().width = plat->drawableWidth();
    ren->config().height = plat->drawableHeight();
    {
        // ReShade-compatible post-processing (needs a GL 4.3 context).
        auto& fx = PostFx::Runtime::instance();
        if (fx.init(plat->glMajor, plat->glMinor)) {
            auto& opts = HookOptions::instance();
            const std::string base = outputDir + "/reshade-shaders";
            auto pick = [&](const char* key, const std::string& fallback) {
                const std::string v = opts.get(key);
                return v.empty() ? fallback : v;
            };
            fx.setPaths(pick("postfx.shader_path", base + "/Shaders"), pick("postfx.texture_path", base + "/Textures"),
                        pick("postfx.preset_path", base + "/Presets"));
            fx.setEnabled(opts.getBool("postfx.enabled"));
            const std::string preset = opts.get("postfx.preset");
            if (!preset.empty()) fx.loadPreset(preset);
        }
    }
    plat->setResizeCallback([this](int w, int h) { ren->onResize(w, h); });
    plat->onDevPanelDraw = [this](int32_t w, int32_t h, int32_t pw, int32_t ph) {
        devPanel.draw(*ren, *plat, w, h, pw, ph);
    };
    plat->onFrameComposed = [this] { ren->flushQueuedScreenshots(); };
    plat->onLocalCanvasDraw = [this] { Vision::Canvas::instance().draw(*ren, *plat, *g); };
    // Copy the saved file's full path to the clipboard.
    ren->onScreenshotSaved = [this](const std::string& path) {
        std::error_code ec;
        const auto abs = std::filesystem::absolute(path, ec);
        plat->setClipboardText(ec ? path : abs.string());
    };
    // Print Screen: the whole window as composed (scene, GUI and dev panel) into
    // <output>/screenshots/torch_<date>_<time>.png, taken just before the buffer swap.
    plat->onPrintScreen = [this] {
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_r(&now, &local);
        char stamp[48];
        std::strftime(stamp, sizeof(stamp), "screenshots/torch_%Y%m%d_%H%M%S.png", &local);
        const std::string outputDir = Console::instance().getStringVariable("outputDir", "");
        std::string path;
        if (!TorchPath::safeOutputPath(outputDir.c_str(), stamp, path)) {
            Console::instance().printf(LogLevel::Error, "Unsafe screenshot path: %s", stamp);
            return;
        }
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
        ren->queueScreenshot(path);
    };
    {
        DevPanel::Hooks hooks;
        hooks.cmdArgs = &cmdArgs;
        hooks.showMinimap = &showMinimap;
        hooks.launchScript = [this](const std::string& path) {
            if (path.empty() || !scr->ts()) return;
            auto data = Engine::instance().fs().read(path.c_str());
            if (data.empty()) {
                Console::instance().printf(LogLevel::Warn, "Script not found: %s", path.c_str());
                return;
            }
            Console::instance().printf(LogLevel::Info, "Launching script: %s (%zu bytes)", path.c_str(), data.size());
            scr->ts()->execute(std::string((const char*)data.data(), data.size()), path);
            if (gui) gui->refresh();
            persistConfigValue(g_configPath, "initScript", path);
        };
        hooks.saveConfig = [](const std::string& key, const std::string& value) {
            if (!g_configPath.empty()) persistConfigValue(g_configPath, key, value);
        };
        hooks.copyText = [this](const std::string& text) { plat->setClipboardText(text); };
        devPanel.setHooks(std::move(hooks));
    }

    // Load GFT fonts from data directory
    Font* lucidaFont = nullptr;
    {
        std::vector<std::string> fontFiles = {"fonts/Arial_12.gft", "fonts/Arial_13.gft", "fonts/Arial_14.gft",
                          "fonts/Arial_16.gft", "fonts/Arial_18.gft", "fonts/Arial_20.gft",
                          "fonts/Arial Bold_10.gft", "fonts/Arial Bold_12.gft", "fonts/Arial Bold_13.gft",
                          "fonts/Arial Bold_14.gft", "fonts/Arial Bold_16.gft", "fonts/Arial Bold_18.gft",
                          "fonts/Arial Bold_24.gft", "fonts/Arial Bold_32.gft",
                          "fonts/Verdana_10.gft", "fonts/Verdana_12.gft", "fonts/Verdana_13.gft",
                          "fonts/Verdana_14.gft", "fonts/Verdana_16.gft", "fonts/Verdana_18.gft",
                          "fonts/Verdana Bold_12.gft", "fonts/Verdana Bold_13.gft", "fonts/Verdana Bold_14.gft",
                          "fonts/Verdana Bold_16.gft", "fonts/Verdana Bold_24.gft", "fonts/Verdana Bold_36.gft",
                          "fonts/Verdana Italic_13.gft", "fonts/Verdana Italic_14.gft",
                          "fonts/Lucida Console_12.gft", "fonts/Sui Generis_14.gft",
                          "fonts/Univers_12.gft", "fonts/Univers_14.gft", "fonts/Univers_16.gft", "fonts/Univers_18.gft", "fonts/Univers_22.gft",
                          "fonts/Univers Bold_16.gft", "fonts/Univers Bold_18.gft",
                          "fonts/Univers Condensed_10.gft", "fonts/Univers Condensed_12.gft", "fonts/Univers Condensed_14.gft",
                          "fonts/Univers Condensed_16.gft", "fonts/Univers Condensed_18.gft", "fonts/Univers Condensed_20.gft",
                          "fonts/Univers Condensed_22.gft", "fonts/Univers condensed_28.gft", "fonts/Univers condensed_30.gft",
                          "fonts/Univers Condensed Bold_20.gft", "fonts/Univers italic_16.gft",
                          "fonts/times_24.gft", "fonts/times_36.gft"};
        // Retail ships more sizes than any hardcoded list (Sui Generis 20/22,
        // Verdana Bold/Italic 12/16 ...): load every stock .gft, skipping
        // names already listed (file names differ only in case).
        {
            auto lower = [](std::string v) { for (char& c : v) c = (char)tolower((unsigned char)c); return v; };
            std::set<std::string> seen;
            for (auto& f : fontFiles) seen.insert(lower(f));
            std::vector<std::string> listed;
            fs.listFiles("fonts/*.gft", listed);
            for (auto& f : listed)
                if (seen.insert(lower(f)).second) fontFiles.push_back(f);
        }
        for (const std::string& fontFile : fontFiles) {
            const char* f = fontFile.c_str();
            auto fdata = fs.read(f);
            if (fdata.empty()) continue;
            auto* ft = new Font;
            if (ft->loadGFT(fdata.data(), fdata.size())) {
                // Extract name/size from filename
                std::string fn = f;
                // Remove fonts/ prefix and .gft suffix
                if (fn.find("fonts/") == 0) fn = fn.substr(6);
                size_t dot = fn.rfind('.');
                if (dot != std::string::npos) fn = fn.substr(0, dot);
                // Parse "Name_Size" format
                size_t us = fn.rfind('_');
                if (us != std::string::npos) {
                    ft->fontName = fn.substr(0, us);
                    ft->fontSize = atoi(fn.substr(us + 1).c_str());
                } else {
                    ft->fontName = fn;
                    ft->fontSize = ft->charHeight;
                }
                ren->addFont(ft);
                if (ft->fontName == "Lucida Console" && ft->fontSize == 12)
                    lucidaFont = ft;
                if (ft->fontName == "Verdana Bold" && ft->fontSize == 16)
                    panelHeaderFont = ft;
                Console::instance().printf(LogLevel::Debug, "Loaded font: %s %d", ft->fontName.c_str(), ft->fontSize);
            } else {
                delete ft;
            }
        }
        // Scale the dev panel overlay font for modern displays; leave game canvas fonts at 1.0
        float fontScale = 1.0f; (void)fontScale;
        // Use an original GFT only. Never synthesize a font when stock
        // resources are unavailable.
        if (panelHeaderFont && !panelHeaderFont->loaded) panelHeaderFont = nullptr;
        if (lucidaFont && lucidaFont->loaded) {
            overlayFont = lucidaFont;
            overlayFont->defaultScale = 1.0f;
            overlayFontOwned = false;
            ren->defaultFont = overlayFont;
            Console::instance().printf(LogLevel::Info, "Overlay font: Lucida Console 12.gft");
        }
    }

    // Audio
    aud->init();
#endif

    // Script engine
    scr->init();

    // Network
    net->init();

    // Game
    g->init();
    // isDemoPlaying() is the active recording state, not a pending command-line
    // path. The latter must not survive a failed load or stopped playback.
    scr->setDemoStateProvider([this]() { return g->isDemoPlaying() && !g->isLiveClient(); });
    auto* recordScript = scr->ts();
    recordScript->registerNative("isRecordingDemo", [this](const auto&) -> VMValue {
        return VMValue(g->isNativeRecording());
    });
    recordScript->registerNative("startRecord", [this, outputDir](const auto& args) -> VMValue {
        if (!V12::supportsNativeRecordingTarget()) {
            Console::instance().printf(LogLevel::Warn,
                "Live .rec writing requires a 25034 target (0x00330004); build %u/tag 0x%08X was requested. Playback still supports both formats.",
                (unsigned)T2Version::build(), (unsigned)T2Version::demoTag());
            return VMValue(false);
        }
        if (args.size() != 1 || !g->canStartNativeRecording()) {
            Console::instance().printf(LogLevel::Warn,
                "Recording needs a live world with a compatible startup snapshot.");
            return VMValue(false);
        }
        const std::string logical = args[0].toString();
        const auto relative = std::filesystem::path(logical);
        std::string path;
        if (relative.parent_path() != "recordings" || relative.extension() != ".rec" ||
            !TorchPath::safeOutputPath(outputDir.c_str(), ("base/" + logical).c_str(), path))
            return VMValue(false);
        std::error_code error;
        if (std::filesystem::exists(path, error) || error) return VMValue(false);
        const bool started = g->startNativeRecording(path);
        Console::instance().printf(started ? LogLevel::Info : LogLevel::Warn,
            started ? "Recording: %s" : "Recording not available for this live snapshot: %s", logical.c_str());
        return VMValue(started);
    });
    recordScript->registerNative("stopRecord", [this](const auto&) -> VMValue {
        if (!g->isNativeRecording()) return VMValue(false);
        const auto filename = g->stopNativeRecording();
        if (filename.empty()) {
            Console::instance().printf(LogLevel::Warn, "No completed recording was saved.");
            return VMValue(false);
        }
        Console::instance().printf(LogLevel::Info, "Recording saved: %s", filename.c_str());
        if (scr->ts()->hasFunction("demoRecordComplete")) scr->ts()->callFunction("demoRecordComplete", {});
        return VMValue(true);
    });
    scr->setDemoModeProvider([this]() {
        return isDemoBuildMode(demoMode, g->config().dedicated);
    });
    scr->setClientStateProvider([]() { return true; });
    scr->setConnectionStateProvider([this]() {
        ScriptConnectionState state;
        const auto& config = g->config();
        state.clientName = config.playerName;
        state.online = config.online && g->isConnected();
        state.missionName = g->liveMissionDisplayName();
        state.missionType = g->liveMissionType();
        state.missionCrc = g->getLiveMissionCrc();
        if (auto* connection = g->activeConnection()) {
            state.serverAddress = connection->address().toString();
            state.serverPort = connection->address().port;
            state.observer = true;
        }
        return state;
    });
    scr->setControlObjectProvider([this]() {
        if (g->isDemoPlaying()) return g->getControlGhostIndex();
        if (auto* connection = g->activeConnection()) {
            const auto id = connection->observerControlGhost();
            return id ? (int)id : -1;
        }
        return -1;
    });
    scr->setCameraObjectProvider([this]() {
        if (g->isDemoPlaying()) {
            const int spectate = g->getSpectateGhostIndex();
            return spectate >= 0 ? spectate : g->getControlGhostIndex();
        }
        if (auto* connection = g->activeConnection()) {
            const auto id = connection->observerControlGhost();
            return id ? (int)id : -1;
        }
        return -1;
    });
    scr->setObjectStateProvider([this](int id, ScriptObjectState& state) {
        const GhostEntry* ghost = nullptr;
        if (g->isDemoPlaying() && g->getDemoParser())
            ghost = g->getDemoParser()->getGhostTracker().getGhost(id);
        if (!ghost) ghost = g->getLiveGhost(id);
        if (!ghost) return false;
        state.datablockId = ghost->datablockId > 0 ? ghost->datablockId : 0;
        state.className = ghost->className;
         state.shapeName = ghost->shapePath.empty() ? ghost->shapeName : ghost->shapePath;
         state.name = ghost->playerName;
         state.position = {ghost->position.x, ghost->position.y, ghost->position.z};
         state.rotation = {ghost->rotation.x, ghost->rotation.y, ghost->rotation.z};
         state.rotationW = ghost->rotation.w;
         state.velocity = {ghost->velocity.x, ghost->velocity.y, ghost->velocity.z};
         state.health = ghost->health;
         state.maxHealth = ghost->maxHealth;
          state.energy = ghost->energy;
          state.repairRate = 0.0f;
         state.sensorGroup = ghost->sensorGroup;
         state.hasRotation = ghost->hasRotation;
         state.hasVelocity = ghost->hasVelocity;
          state.hasHealth = true;
          state.hasMaxHealth = true;
           state.hasEnergy = true;
          state.damageState = ghost->damageState;
          state.hasDamageState = true;
          for (int i = 0; i < 8; ++i) {
             state.mountedImages[i].datablockId = ghost->mountedImages[i].datablockId;
             state.mountedImages[i].mountPoint = ghost->mountedImages[i].mountPoint;
             state.mountedImages[i].loaded = ghost->mountedImages[i].loaded;
              state.mountedImages[i].firing = ghost->mountedImages[i].isFiring;
          }
          for (int i = 0; i < 4; ++i) {
              state.threads[i].sequence = ghost->threads[i].sequence;
              state.threads[i].state = ghost->threads[i].state;
              state.threads[i].timescale = ghost->threads[i].timescale;
              state.threads[i].position = ghost->threads[i].position;
              state.threads[i].forward = ghost->threads[i].forward;
              state.threads[i].atEnd = ghost->threads[i].atEnd;
              state.threads[i].valid = ghost->threads[i].valid;
          }
         state.teamId = ghost->teamId >= 0 ? ghost->teamId : 0;
          state.headPitch = ghost->headPitch;
          state.headYaw = ghost->headYaw;
          state.hasHeadAngles = ghost->headPitch != 0.0f || ghost->headYaw != 0.0f;
          state.barrelPitch = ghost->barrelPitch;
          state.barrelYaw = ghost->barrelYaw;
          state.hasTurretAim = ghost->hasTurretAim;
           state.shieldLevel = ghost->shieldLevel;
           state.shieldNormal = {ghost->shieldNormal.x,ghost->shieldNormal.y,ghost->shieldNormal.z};
           state.shieldRevision = ghost->shieldRevision;
           state.hasShield = ghost->hasShield;
          state.state = ghost->damageState;
        return true;
    });
    scr->setLoadoutStateProvider([this]() {
        ScriptLoadoutState state;
        if (g->isDemoPlaying() && g->getDemoParser()) {
            const auto& parser = *g->getDemoParser();
            const auto& weapons = parser.getWeaponsHud();
            state.hasWeapons = true;
            state.weaponAmmo = weapons.slots;
            state.currentWeapon = weapons.activeIndex;
            auto ammo = weapons.slots.find(weapons.activeIndex);
            state.ammo = ammo == weapons.slots.end() ? -1 : ammo->second;
            if (state.ammo < 0 && parser.getAmmoHud().count >= 0)
                state.ammo = parser.getAmmoHud().count;
            state.weaponCount = (int)weapons.slots.size();
            const auto& inventory = parser.getInventoryHud();
            state.hasInventory = true;
            for (const auto& item : inventory.slots)
                state.inventory[std::to_string(item.first)] = item.second;
            const auto& backpack = parser.getBackpackHud();
            state.hasBackpack = true;
            state.backpackIndex = backpack.packIndex;
            state.backpackActive = backpack.active;
            return state;
        }
        const auto& player = g->player();
        state.hasWeapons = true;
        state.weaponCount = player.weaponCount();
        state.currentWeapon = player.currentWeapon();
        for (int i = 0; i < player.weaponCount(); ++i)
            state.weaponAmmo[i] = player.weapon(i).ammo;
        if (state.currentWeapon >= 0 && state.currentWeapon < player.weaponCount())
            state.ammo = player.weapon(state.currentWeapon).ammo;
        return state;
    });
    // Script mutations are accepted only for the currently controlled live
    // player.  Demo ghosts and other clients remain read-only snapshots.
    auto isControlledPlayer = [this](int objectId) {
        return objectId > 0 && objectId == g->getControlGhostIndex() &&
               !g->isDemoPlaying() && !g->activeConnection();
    };
    scr->setHealthMutationProvider([this, isControlledPlayer](int objectId, float health) {
        if (!isControlledPlayer(objectId)) return false;
        g->player().setHealth(health);
        return true;
    });
    scr->setEnergyMutationProvider([this, isControlledPlayer](int objectId, float energy) {
        if (!isControlledPlayer(objectId)) return false;
        g->player().setEnergy(energy);
        return true;
    });
    scr->setRepairRateMutationProvider([this, isControlledPlayer](int objectId, float rate) {
        if (!isControlledPlayer(objectId)) return false;
        g->player().setRepairRate(rate);
        return true;
    });
    scr->setWeaponAmmoMutationProvider([this, isControlledPlayer](int objectId, int slot, int ammo) {
        if (!isControlledPlayer(objectId) || slot < 0 || slot >= g->player().weaponCount())
            return false;
        auto& weapon = g->player().weapon(slot);
        if (weapon.type < 0) return false;
        weapon.ammo = ammo;
        return true;
    });
    scr->setCurrentWeaponMutationProvider([this, isControlledPlayer](int objectId, int slot) {
        if (!isControlledPlayer(objectId) || slot < 0 || slot >= g->player().weaponCount() ||
            !weaponIsSelectable(g->player().weapon(slot))) return false;
        g->player().selectWeapon(slot);
        return true;
    });
    scr->setTeamMutationProvider([this, isControlledPlayer](int objectId, int team) {
        if (!isControlledPlayer(objectId) || team < 0) return false;
        g->player().setTeam(team);
        return true;
    });
    // Mounted images and control-object changes require server-side vehicle
    // state that the current client model does not own.  Leave them rejected
    // rather than creating a script-only state that gameplay cannot observe.
    scr->setMountedImageMutationProvider([](int, int, int) { return false; });
    scr->setControlObjectMutationProvider([](int, int) { return false; });

    // Register console commands
    con->addCommand("postfx_preset", [](int32_t argc, const char* const* argv) {
        auto& fx = PostFx::Runtime::instance();
        if (!fx.available()) { Console::instance().printf(LogLevel::Warn, "postfx unavailable (needs OpenGL 4.3)"); return; }
        if (argc < 2) { Console::instance().printf(LogLevel::Info, "preset: %s", fx.presetName().c_str()); return; }
        if (fx.loadPreset(argv[1])) {
            HookOptions::instance().set("postfx.preset", argv[1]);
            if (!g_configPath.empty()) persistConfigValue(g_configPath, "hook.postfx.preset", argv[1]);
        }
    }, "postfx_preset [name] - load a ReShade preset (.ini) or show the current one");
    con->addCommand("postfx_check", [](int32_t, const char* const*) {
        int failed = 0, total = 0;
        for (const auto& [file, error] : PostFx::Runtime::instance().checkAll()) {
            ++total;
            if (error.empty()) { Console::instance().printf(LogLevel::Info, "postfx_check OK    %s", file.c_str()); continue; }
            ++failed;
            Console::instance().printf(LogLevel::Warn, "postfx_check FAIL  %s: %.400s", file.c_str(), error.c_str());
        }
        Console::instance().printf(LogLevel::Info, "postfx_check: %d of %d effects compile", total - failed, total);
    }, "postfx_check - compile every effect in the shaders folder and report failures");
    con->addCommand("camtour", [](int32_t argc, const char* const* argv) {
        auto& game = Engine::instance().game();
        if (refuseCameraCommand(game, "camtour")) return;
        if (!game.hasWorld()) { Console::instance().printf(LogLevel::Info, "camtour: no mission loaded"); return; }
        std::string kinds;
        for (int i = 1; i < argc; ++i) { kinds += argv[i]; kinds += ' '; }
        std::vector<CameraTour::Subject> subjects;
        const bool demo = game.isDemoPlaying() && game.getDemoParser();
        if (demo) subjects = demoTourSubjects(*game.getDemoParser());
        for (const auto& obj : game.world().objects()) {
            if (demo || !obj.visible) continue;
            const CameraTour::Kind kind = CameraTour::classify(obj.className, obj.shapeName);
            if (kind == CameraTour::Kind::Other) continue;
            CameraTour::Subject subject;
            subject.kind = kind;
            subject.pos = obj.pos;
            subject.radius = std::max(2.0f, obj.boundsRadius);
            subject.name = obj.shapeName;
            subjects.push_back(subject);
        }
        auto stops = CameraTour::buildTour(std::move(subjects), CameraTour::parseKinds(kinds));
        if (stops.empty()) {
            Console::instance().printf(LogLevel::Info, "camtour: no flags, generators, stations or turrets in this mission");
            return;
        }
        const size_t count = stops.size();
        g_cameraTour.start(std::move(stops), (float)Timer::now());
        g_loggedStop = (size_t)-1;
        game.setFreeCamActive(true);
        Console::instance().printf(LogLevel::Info, "camtour: %zu stops; press F1 or run camtour_stop to end", count);
    }, "camtour [flags|generators|stations|turrets ...] - fly the free camera around mission objectives");
    con->addCommand("camtour_stop", [](int32_t, const char* const*) {
        g_cameraTour.stop();
    }, "camtour_stop - end the camera tour");
    con->addCommand("quickcam_save", [](int32_t argc, const char* const* argv) {
        auto& game = Engine::instance().game();
        const int slot = argc > 1 ? atoi(argv[1]) : -1;
        const bool free = game.isFreeCamActive();
        const auto& r = Engine::instance().renderer();
        // The renderer's camera is always Y-up.
        CameraTour::Pose pose{yUpToTorque(r.cameraPos), yUpToTorque(r.cameraTarget)};
        if (free) {
            const bool demo = game.isDemoPlaying();
            pose = {demo ? game.getFreeCamPos() : yUpToTorque(game.getFreeCamPos()),
                    demo ? game.getFreeCamTarget() : yUpToTorque(game.getFreeCamTarget())};
        }
        if (!g_quickCams.save(slot, pose)) {
            Console::instance().printf(LogLevel::Warn, "usage: quickcam_save <0-9>");
            return;
        }
        Console::instance().printf(LogLevel::Info, "quickcam %d saved: %s", slot,
                                   CameraTour::QuickCams::format(pose).c_str());
    }, "quickcam_save <0-9> - remember the current camera");
    con->addCommand("quickcam", [](int32_t argc, const char* const* argv) {
        auto& game = Engine::instance().game();
        if (refuseCameraCommand(game, "quickcam")) return;
        std::optional<CameraTour::Pose> pose;
        if (argc == 2) pose = g_quickCams.get(atoi(argv[1]));
        // "quickcam x y z tx ty tz" jumps to a pose copied from chat or a link.
        if (argc == 7) {
            std::string text;
            for (int i = 1; i < argc; ++i) { text += argv[i]; text += ' '; }
            pose = CameraTour::QuickCams::parse(text);
        }
        if (!pose) {
            Console::instance().printf(LogLevel::Warn, "usage: quickcam <0-9> | quickcam x y z tx ty tz");
            return;
        }
        g_cameraTour.stop();
        game.setFreeCamActive(true);
        setFreeCamTorque(game, *pose);
    }, "quickcam <0-9> | quickcam x y z tx ty tz - jump the free camera to a saved or pasted position");
    con->addCommand("quickcam_show", [](int32_t argc, const char* const* argv) {
        const auto pose = g_quickCams.get(argc > 1 ? atoi(argv[1]) : -1);
        if (!pose) { Console::instance().printf(LogLevel::Warn, "quickcam_show: empty slot"); return; }
        Console::instance().printf(LogLevel::Info, "%s", CameraTour::QuickCams::format(*pose).c_str());
    }, "quickcam_show <0-9> - print a saved camera as text you can share");
    con->addCommand("postfx_reload", [](int32_t, const char* const*) {
        PostFx::Runtime::instance().reload();
    }, "postfx_reload - recompile the loaded preset's effects");
    con->addCommand("postfx_list", [](int32_t, const char* const*) {
        auto& fx = PostFx::Runtime::instance();
        for (const auto& p : fx.listPresets()) Console::instance().printf(LogLevel::Info, "preset  %s", p.c_str());
        for (const auto& t : fx.techniques())
            Console::instance().printf(LogLevel::Info, "%s  %s@%s", t.enabled ? "on " : "off", t.name.c_str(), t.effect.c_str());
    }, "postfx_list - list presets and the loaded effects' techniques");
    con->addCommand("postfx_toggle", [](int32_t argc, const char* const* argv) {
        if (argc < 2) return;
        auto& fx = PostFx::Runtime::instance();
        bool on = true;
        for (const auto& t : fx.techniques())
            if (t.name == argv[1]) on = !t.enabled;
        if (!fx.setTechniqueEnabled(argv[1], on))
            Console::instance().printf(LogLevel::Warn, "no such technique: %s", argv[1]);
    }, "postfx_toggle <technique> - turn a technique on or off");
    con->addCommand("postfx_enable", [](int32_t argc, const char* const* argv) {
        const bool on = argc < 2 || atoi(argv[1]) != 0;
        PostFx::Runtime::instance().setEnabled(on);
        HookOptions::instance().set("postfx.enabled", on ? "1" : "0");
    }, "postfx_enable [0|1] - turn post-processing on or off");

    con->addCommand("setDetailScale", [](int32_t argc, const char* const* argv) {
        if (argc > 1) {
            float v = atof(argv[1]);
            Engine::instance().renderer().config().detailScale = v;
            Console::instance().printf(LogLevel::Info, "detailScale set to %f", v);
        }
    }, "setDetailScale <float> - set texture tiling factor");

    con->addCommand("enableNormalMap", [](int32_t argc, const char* const* argv) {
        if (argc > 1) {
            int v = atoi(argv[1]);
            Engine::instance().renderer().config().useNormalMap = (v != 0);
            Console::instance().printf(LogLevel::Info, "useNormalMap %s", v ? "ON" : "OFF");
        }
    }, "enableNormalMap <0|1> - toggle normal mapping");

    con->addCommand("setShadowResolution", [](int32_t argc, const char* const* argv) {
        if (argc > 1) {
            int sz = atoi(argv[1]);
            auto& renderer = Engine::instance().renderer();
            if (renderer.initShadowMap(sz)) {
                renderer.config().shadowMapSize = sz;
                Console::instance().printf(LogLevel::Info, "Shadow map size set to %d", sz);
            }
        }
    }, "setShadowResolution <size> - set shadow map resolution");

    con->addCommand("setFogDensity", [](int32_t argc, const char* const* argv) {
        if (argc > 1) {
            float d = atof(argv[1]);
            auto& engine = Engine::instance();
            auto& fog = engine.game().world().fog;
            if (applyFogDensity(fog.distance, fog.density, d)) {
                fog.enabled = true;
                engine.renderer().config().fogDensity = d;
                Console::instance().printf(LogLevel::Info, "fogDensity set to %f", d);
            } else {
                Console::instance().printf(LogLevel::Warn, "fogDensity rejected: %f", d);
            }
        }
    }, "setFogDensity <float> - override mission fog density");

    con->addCommand("setFogDistance", [](int32_t argc, const char* const* argv) {
        if (argc > 1) {
            float d = atof(argv[1]);
            auto& fog = Engine::instance().game().world().fog;
            if (applyFogDistance(fog.distance, fog.density, d)) {
                fog.enabled = true;
                Console::instance().printf(LogLevel::Info, "fogDistance set to %f", d);
            } else {
                Console::instance().printf(LogLevel::Warn, "fogDistance rejected: %f", d);
            }
        }
    }, "setFogDistance <float> - set live mission fog distance");

    con->addCommand("setFogColor", [](int32_t argc, const char* const* argv) {
        if (argc >= 5) {
            ColorF c{(float)atof(argv[1]), (float)atof(argv[2]), (float)atof(argv[3]), (float)atof(argv[4])};
            auto& engine = Engine::instance();
            if (applyFogColor(engine.game().world().fog.color, c.r, c.g, c.b, c.a)) {
                engine.game().world().fog.enabled = true;
                engine.renderer().config().fogColor = c;
                engine.renderer().config().fogColorOverride = true;
                Console::instance().printf(LogLevel::Info, "fogColor set to %.2f %.2f %.2f %.2f", c.r, c.g, c.b, c.a);
            } else {
                Console::instance().printf(LogLevel::Warn, "fogColor rejected");
            }
        }
    }, "setFogColor <r> <g> <b> <a> - override mission fog color");

    con->addCommand("quit", [this](int32_t argc, const char* const* argv) {
        // Persist prefs like the stock shell does in LoginDone — otherwise
        // warriors created in a session vanish on restart.
        if (auto* ts = scr ? scr->ts() : nullptr)
            ts->execute("export(\"$pref::*\", \"prefs/ClientPrefs.cs\", false);", "quit-export");
        quit();
    });

    con->addCommand("dumppopup", [this](int32_t, const char* const*) {
        auto* ctl = gui ? gui->findControl("GMW_SkinPopup") : nullptr;
        if (!ctl) { Console::instance().printf(LogLevel::Info, "[DP] not found"); return; }
        Console::instance().printf(LogLevel::Info, "[DP] %s items=%zu selRow=%d text=[%s] ctl=%p",
            ctl->name.c_str(), ctl->menuItems.size(), ctl->selectedRow, ctl->text.c_str());
        for (size_t i = 0; i < ctl->menuItems.size(); i++)
            Console::instance().printf(LogLevel::Info, "[DP]   [%zu] id=%d text=[%s]", i,
                ctl->menuItems[i].id, ctl->menuItems[i].text.c_str());
    }, "dumppopup - raw dump of GMW_SkinPopup items");

    con->addCommand("echo", [](int32_t argc, const char* const* argv) {
        std::string msg;
        for (int i = 1; i < argc; i++) {
            if (i > 1) msg += " ";
            msg += argv[i];
        }
        Console::instance().printf(LogLevel::Info, "%s", msg.c_str());
    });

    con->addCommand("exec", [](int32_t argc, const char* const* argv) {
        if (argc > 1) {
            auto& scr = Engine::instance().script();
            if (scr.ts()) {
                scr.ts()->executeFile(argv[1]);
            } else {
                Console::instance().executeFile(argv[1]);
            }
        }
    });

    con->addCommand("testkey", [](int32_t argc, const char* const* argv) {
        if (argc < 2) return;
        const int sc = GuiRenderer::keyNameToScancode(argv[1]);
        if (sc >= 0 && sc < 512) Engine::instance().testKeyTaps.push_back(sc);
    }, "testkey <name>: tap a key as if pressed (for scripted tests)");

    con->addCommand("devpanel", [](int32_t argc, const char* const* argv) {
        auto& engine = Engine::instance();
        const std::string action = argc > 1 ? argv[1] : "toggle";
        const bool want = action == "on" ? true : action == "off" ? false : !engine.overlayActive();
        if (want != engine.overlayActive()) engine.toggleOverlay();
        if (argc > 3) engine.devPanel.setTabs(atoi(argv[2]), atoi(argv[3]));
    }, "devpanel [on|off|toggle] [rightTab bottomTab]: show or hide the developer panel (Pause)");

    con->addCommand("frametiming", [](int32_t argc, const char* const* argv) {
        auto& telemetry = FrameTelemetry::get();
        const std::string action = argc > 1 ? argv[1] : "report";
        if (action == "on") {
            const std::string outputDir = Console::instance().getStringVariable("outputDir", "");
            const std::string name = argc > 2 ? argv[2] : "frametimes.csv";
            std::string path;
            if (!TorchPath::safeOutputPath(outputDir.c_str(), name.c_str(), path)) {
                Console::instance().printf(LogLevel::Error, "Unsafe frametiming path: %s", name.c_str());
                return;
            }
            telemetry.enable(path);
            Console::instance().printf(LogLevel::Info, "Frame timing on: %s", path.c_str());
        } else if (action == "off") {
            telemetry.disable();
        } else {
            std::string text = telemetry.summary();
            for (size_t start = 0; start < text.size();) {
                size_t end = text.find('\n', start);
                if (end == std::string::npos) end = text.size();
                Console::instance().printf(LogLevel::Info, "%s", text.substr(start, end - start).c_str());
                start = end + 1;
            }
            if (telemetry.writeCsv(telemetry.path()))
                Console::instance().printf(LogLevel::Info, "Frame timing written: %s", telemetry.path().c_str());
        }
    }, "frametiming [on [file]|off|report] - per-frame pacing telemetry (CSV + percentile summary)");

    con->addCommand("screenshot", [this](int32_t argc, const char* const* argv) {
        const char* requested = argc > 1 ? argv[1] : "screenshot.png";
        const std::string outputDir = Console::instance().getStringVariable("outputDir", "");
        std::string path;
        if (!TorchPath::safeOutputPath(outputDir.c_str(), requested, path)) {
            Console::instance().printf(LogLevel::Error, "Unsafe screenshot path: %s", requested);
            return;
        }
        std::filesystem::create_directories(std::filesystem::path(path).parent_path());
        // "raw" leaves ReShade-style post-processing out of this one shot.
        if (argc > 2 && strcmp(argv[2], "raw") == 0) PostFx::Runtime::instance().skipNextFrame();
        ren->queueScreenshot(path);
    }, "screenshot [path] [raw] - save a screenshot to path (default: screenshot.png); raw omits post-processing");

    // DEBUG: inject a GUI mouse click through the real input path; cycles
    // JOIN -> HOST -> WARRIOR tab centers each call (scheduler drops args).
    con->addCommand("dumpLM", [this](int32_t, const char* const*) {
        if (!gui) return;
        std::function<void(GuiControl*)> walk = [&](GuiControl* c) {
            if (!c) return;
            if (c->className == "ShellLaunchMenu" || c->name.find("Launch") != std::string::npos)
                Console::instance().printf(LogLevel::Info, "[LM] %s [%s] kids=%d items=%d open=%d vis=%d pos=%g,%g ext=%g,%g",
                    c->name.c_str(), c->className.c_str(), (int)c->children.size(),
                    (int)c->menuItems.size(), c->menuOpen, (int)c->visible,
                    c->posX, c->posY, c->extentX, c->extentY);
            for (auto* ch : c->children) walk(ch);
        };
        for (auto* d : gui->dialogStackForDebug()) walk(d);
        if (gui->getCanvas()) walk(gui->getCanvas());
    }, "dumpLM - LAUNCH menu state");
    con->addCommand("testclickXY", [this](int32_t argc, const char* const* argv) {
        if (argc < 2 || !gui) return;
        // Accept "x,y" (scheduler-safe) or separate args
        std::string a = argv[1];
        int x = 0, y = 0;
        if (!a.empty() && !isdigit((unsigned char)a[0])) {
            // control name: click its absolute center (screen layout independent)
            GuiControl* found = nullptr;
            std::function<void(GuiControl*)> walk = [&](GuiControl* c) {
                if (!c || found) return;
                if (c->name == a) { found = c; return; }
                for (auto* ch : c->children) walk(ch);
            };
            for (auto* d : gui->dialogStackForDebug()) walk(d);
            if (!found && gui->getCanvas()) walk(gui->getCanvas());
            if (!found) { Console::instance().printf(LogLevel::Info, "testclickXY: no control %s", a.c_str()); return; }
            float ax = found->posX, ay = found->posY;
            for (auto* p = found->parent; p && p != gui->getCanvas(); p = p->parent) { ax += p->posX; ay += p->posY; }
            x = (int)(ax + found->extentX * 0.5f); y = (int)(ay + found->extentY * 0.5f);
            Console::instance().printf(LogLevel::Info, "testclickXY: %s -> %d,%d", a.c_str(), x, y);
            bool r = gui->handleInput(x, y, true);
            Console::instance().printf(LogLevel::Info, "testclickXY(%d,%d) -> %d", x, y, (int)r);
            return;
        }
        if (argc >= 3) { x = atoi(argv[1]); y = atoi(argv[2]); }
        else { size_t c = a.find(','); if (c != std::string::npos) { x = atoi(a.substr(0,c).c_str()); y = atoi(a.substr(c+1).c_str()); } }
        bool r = gui->handleInput(x, y, true);
        gui->handleDragRelease();  // a click is a press and its release (header sorts and drags finish there)
        Console::instance().printf(LogLevel::Info, "testclickXY(%d,%d) -> %d argc=%d a1=[%s] a2=[%s]", x, y, (int)r, argc, argc>1?argv[1]:"?", argc>2?argv[2]:"?");
    }, "testclickXY x,y - click at position");
    con->addCommand("testclick", [this](int32_t, const char* const*) {
        static const int pts[3][2] = {{119,54},{271,54},{423,54}};
        static int i = 0;
        int x = pts[i][0], y = pts[i][1]; i = (i+1)%3;
        bool r = gui && gui->handleInput(x, y, true);
        Console::instance().printf(LogLevel::Info, "testclick(%d,%d) -> %d", x, y, (int)r);
    }, "testclick - simulate a GUI click on the next top tab");

    // DEBUG: single click at TRAINING launch-tab center
    // DEBUG: click the NEW ALIAS button (located by its command text)
    con->addCommand("testclickNA", [this](int32_t, const char* const*) {
        if (!gui) return;
        GuiControl* target = nullptr;
        std::function<void(GuiControl*,float,float)> walk=[&](GuiControl* c,float ox,float oy){
            if (!c||target) return;
            float ax=ox+c->posX, ay=oy+c->posY;
            if (c->command.find("createNewAlias") != std::string::npos) { target=c; return; }
            for (auto* ch : c->children) walk(ch,ax,ay);
        };
        for (auto* d : gui->dialogStackForDebug()) walk(d,0,0);
        if (!target) { Console::instance().printf(LogLevel::Warn,"testclickNA: not found"); return; }
        float ax=target->posX, ay=target->posY;
        for (auto* p=target->parent; p; p=p->parent){ax+=p->posX; ay+=p->posY;}
        bool r = gui->handleInput(ax+target->extentX/2, ay+target->extentY/2, true);
        Console::instance().printf(LogLevel::Info,"testclickNA (%.0f,%.0f)->%d",ax+target->extentX/2,ay+target->extentY/2,(int)r);
    }, "testclickNA - click NEW ALIAS");

    // DEBUG: focus the NEW WARRIOR name field for keyboard input
    con->addCommand("testfocusName", [this](int32_t, const char* const*) {
        if (!gui) return;
        GuiControl* target = nullptr;
        std::function<void(GuiControl*)> walk=[&](GuiControl* c){
            if (!c||target) return;
            if (c->name == "NW_NameEdit") { target=c; return; }
            for (auto* ch : c->children) walk(ch);
        };
        for (auto* d : gui->dialogStackForDebug()) walk(d);
        if (gui->getCanvas()) walk(gui->getCanvas());
        if (!target) { Console::instance().printf(LogLevel::Warn,"testfocusName: not found"); return; }
        gui->setFocused(target);
        Engine::instance().platform().startTextInput();
        target->cursorPos = (int)target->text.size();
        Console::instance().printf(LogLevel::Info,"testfocusName focused NW_NameEdit");
    }, "testfocusName - focus the new-warrior name field");

    // DEBUG: press+release Enter through the polled keyboard state
    con->addCommand("testenter", [this](int32_t, const char* const*) {
        auto& inp = plat->input();
        static bool down=false;
        inp.keysDown[40] = !down; // 40 = SDL_SCANCODE_RETURN
        down=!down;
    }, "testenter - toggle Enter key state");

    // DEBUG: click a dialog button located by its command text
    // testclickDEL -> DELETE ALIAS button, testclickYES -> confirm-Yes button
    auto clickBtnByCommand = [this](const char* needle) {
        if (!gui) return;
        GuiControl* target = nullptr;
        std::function<void(GuiControl*,float,float)> walk=[&](GuiControl* c,float ox,float oy){
            if (!c||target) return;
            float ax=ox+c->posX, ay=oy+c->posY;
            if (c->command.find(needle) != std::string::npos && c->visible) { target=c; return; }
            for (auto* ch : c->children) walk(ch,ax,ay);
        };
        for (auto* d : gui->dialogStackForDebug()) walk(d,0,0);
        if (!target) { Console::instance().printf(LogLevel::Warn,"clickBtn: '%s' not found", needle); return; }
        float ax=target->posX, ay=target->posY;
        for (auto* p=target->parent; p; p=p->parent){ax+=p->posX; ay+=p->posY;}
        bool r = gui->handleInput((int)(ax+target->extentX/2), (int)(ay+target->extentY/2), true);
        Console::instance().printf(LogLevel::Info,"clickBtn '%s' (%.0f,%.0f)->%d",needle,ax+target->extentX/2,ay+target->extentY/2,(int)r);
    };
    con->addCommand("testclickDEL", [clickBtnByCommand](int32_t, const char* const*) {
        clickBtnByCommand("GM_WarriorPane.deleteWarrior");
    }, "testclickDEL - click DELETE ALIAS");
    con->addCommand("testclickYES", [clickBtnByCommand](int32_t, const char* const*) {
        clickBtnByCommand("doDeleteWarrior");
    }, "testclickYES - click message-box Yes");
    // DEBUG: report which control hit-tests at the DELETE ALIAS button center
    con->addCommand("testhitDEL", [this](int32_t, const char* const*) {        if (!gui) return;
        std::function<void(GuiControl*,float,float,const char*)> walk=[&](GuiControl* c,float ox,float oy,const char* where){
            if (!c) return;
            float ax=ox+c->posX, ay=oy+c->posY;
            if (503>=ax && 503<ax+c->extentX && 382>=ay && 382<ay+c->extentY)
                Console::instance().printf(LogLevel::Info,"HIT[%s] %s/%s xy=%.0f,%.0f ext=%.0fx%.0f vis=%d act=%d cmd=[%s]",
                    where,c->name.c_str(),c->className.c_str(),ax,ay,c->extentX,c->extentY,(int)c->visible,(int)c->active,c->command.c_str());
            for (auto* ch : c->children) walk(ch,ax,ay,where);
        };
        auto& ds = gui->dialogStackForDebug();
        for (size_t i=0;i<ds.size();i++) walk(ds[i],0,0,"dlg");
        if (gui->getCanvas()) walk(gui->getCanvas(),0,0,"canvas");
        GuiControl* h = gui->hitTestTop(503, 382);
        Console::instance().printf(LogLevel::Info, "testhitDEL top=%s", h ? h->name.c_str() : "<none>");
    }, "testhitDEL - who covers (503,382)?");
    con->addCommand("testclickLT", [this](int32_t, const char* const*) {
        bool r = gui && gui->handleInput(200, 460, true);
        Console::instance().printf(LogLevel::Info, "testclickLT(200,460) -> %d", (int)r);
    }, "testclickLT - click the TRAINING launch tab");

    // DEBUG: dump dialog stack tree
    con->addCommand("dumpstack", [this](int32_t, const char* const*) {
        if (!gui) return;
        std::function<void(GuiControl*,int)> walk = [&](GuiControl* c, int d) {
            if (!c) return;
            if (!c->menuItems.empty()) {
                std::string items;
                for (auto& m : c->menuItems) items += (items.empty() ? "" : ",") + m.text;
                Console::instance().printf(LogLevel::Info, "[STK] %*s  items(%zu): %s",
                    d*2,"",c->menuItems.size(),items.c_str());
            }
            Console::instance().printf(LogLevel::Info, "[STK] %*s'%s'(%s) ext=%.0fx%.0f vis=%d ctl=%p kids=%d",
                d*2,"",c->name.c_str(),c->className.c_str(),c->extentX,c->extentY,(int)c->visible,
                (void*)c,(int)c->children.size());
            for (auto* ch : c->children) walk(ch,d+1);
        };
        auto& st = gui->dialogStackForDebug();
        Console::instance().printf(LogLevel::Info, "[STK] stack size=%d", (int)st.size());
        for (auto* d : st) { Console::instance().printf(LogLevel::Info, "[STK] --- dlg ---"); walk(d,0); }
    }, "dumpstack - print dialog stack");

    con->addCommand("CreateAccount", [](int32_t, const char* const*) {
        Console::instance().printf(LogLevel::Info, "CreateAccount called (stub)");
    });

    con->addCommand("PasswordProcess", [](int32_t, const char* const*) {
        Console::instance().printf(LogLevel::Info, "PasswordProcess called (stub)");
    });

    // Init script path management (value comes from torch.cfg, not hardcoded)
    con->addCommand("log", [](int32_t, const char* const*) {
        std::string logPath = Console::instance().getStringVariable("$ConsoleLogPath", "console.log");
        Console::instance().printf(LogLevel::Info, "Console log: %s", logPath.c_str());
    }, "/log - show the console log file path");

    con->addCommand("playweapon", [this](int32_t argc, const char* const* argv) {
        if (argc > 1 && aud) {
            std::string path = std::string("audio/fx/weapons/") + argv[1] + ".wav";
            auto* buf = aud->loadSound(path.c_str());
            if (buf) {
                if (auto* src = aud->createSource()) {
                    src->play(buf);
                    Console::instance().printf(LogLevel::Info, "Playing: %s", path.c_str());
                } else {
                    Console::instance().printf(LogLevel::Warn, "Audio source limit reached");
                }
            } else {
                Console::instance().printf(LogLevel::Warn, "Weapon sound not found: %s", path.c_str());
            }
        }
    }, "/playweapon <name> - play a weapon sound (e.g. spinfusor_fire)");

    con->addCommand("playsound", [this](int32_t argc, const char* const* argv) {
        if (argc > 1 && aud) {
            auto* buf = aud->loadSound(argv[1]);
            if (buf) {
                if (auto* src = aud->createSource()) {
                    src->play(buf);
                    Console::instance().printf(LogLevel::Info, "Playing: %s", argv[1]);
                } else {
                    Console::instance().printf(LogLevel::Warn, "Audio source limit reached");
                }
            } else {
                Console::instance().printf(LogLevel::Warn, "Sound not found: %s", argv[1]);
            }
        }
    }, "/playsound <path> - play a sound file");

    con->addCommand("queryLan", [this](int32_t, const char* const*) {
        if (net) net->queryLanServers();
        Console::instance().printf(LogLevel::Info, "Querying LAN servers...");
    }, "/queryLan - broadcast LAN server query");

    con->addCommand("bind", [this](int32_t argc, const char* const* argv) {
        // Legacy standalone bind <action> <key> console command.
        if (argc < 3) { Console::instance().printf(LogLevel::Warn, "Usage: bind <action> <key>"); return; }
        int sc = nameToScancode(argv[2]);
        if (sc < 0) { Console::instance().printf(LogLevel::Warn, "Unknown key: %s", argv[2]); return; }
        setBind(argv[1], sc);
        Console::instance().printf(LogLevel::Info, "Bound '%s' to %s (%d)", argv[1], scancodeName(sc), sc);
    }, "bind <action> <key> - Bind a key to an action (e.g. bind forward W)");

    con->addCommand("listbinds", [this](int32_t, const char* const*) {
        Console::instance().printf(LogLevel::Info, "Key bindings:");
        for (auto& [action, sc] : s_bindings)
            Console::instance().printf(LogLevel::Info, "  %s = %s (%d)", action.c_str(), scancodeName(sc), sc);
    }, "listbinds - Show all key bindings");

    con->addCommand("colorblind", [this](int32_t, const char* const*) {
        colorBlindMode = !colorBlindMode;
        Console::instance().printf(LogLevel::Info, "Color-blind mode: %s", colorBlindMode ? "ON" : "OFF");
    }, "colorblind - Toggle color-blind friendly palette");

    con->addCommand("showBrowser", [](int32_t, const char* const*) {
        auto& gui = Engine::instance().guiRenderer();
        if (gui.findControl("FindServerDlg")) {
            gui.pushDialog("FindServerDlg");
            Engine::instance().network().queryLanServers();
        }
    }, "/showBrowser - show the server browser dialog");

    con->addCommand("setScriptPath", [](int32_t argc, const char* const* argv) {
        if (argc > 1) {
            Console::instance().setVariable("initScript", argv[1]);
            Console::instance().printf(LogLevel::Info, "Init script set to: %s", argv[1]);
        } else {
            Console::instance().printf(LogLevel::Info, "Init script: %s", Console::instance().getStringVariable("initScript", ""));
        }
    }, "setScriptPath <path> - set the init script path (relative to dataDir)");

    Console::instance().printf(LogLevel::Info, "Engine initialized successfully");

    // T2 device type constants for ActionMap.bind(device, key, command)
    if (scr->ts()) {
        scr->ts()->setGlobal("$keyboard", VMValue(0));
        scr->ts()->setGlobal("$mouse", VMValue(1));
        scr->ts()->setGlobal("$joystick", VMValue(2));
        // Gate the Options > Graphics anisotropy slider / compression menu.
        scr->ts()->setGlobal("$AnisotropySupported", VMValue(GLEW_EXT_texture_filter_anisotropic ? 1 : 0));
        // Fresh profiles hold "" (slider at LOW); keep full anisotropic filtering, as terrain already had.
        if (GLEW_EXT_texture_filter_anisotropic &&
            Console::instance().getStringVariable("$pref::OpenGL::anisotropy", "")[0] == '\0')
            Console::instance().setVariable("$pref::OpenGL::anisotropy", "1");
        scr->ts()->setGlobal("$TextureCompressionSupported",
                             VMValue((GLEW_ARB_texture_compression && GLEW_EXT_texture_compression_s3tc) ? 1 : 0));
    }

    // Set up $Game::argc and $Game::argv from command-line args (for console_start.cs)
    if (scr->ts()) {
        auto* ts = scr->ts();
        std::vector<std::string> args;
        // Parse cmdArgs into individual words
        std::string a;
        for (char c : cmdArgs) {
            if (c == ' ') { if (!a.empty()) { args.push_back(a); a.clear(); } }
            else a += c;
        }
        if (!a.empty()) args.push_back(a);
        // A recording plays from the shell, so the stock bootstrap must run
        // its offline path (console_start's -nologin) to console_end.cs.
        if ((!demoPath.empty() || mapperMode) && std::find(args.begin(), args.end(), "-nologin") == args.end())
            args.push_back("-nologin");
        ts->setGlobal("$Game::argc", VMValue((int32_t)args.size()));
        for (size_t i = 0; i < args.size(); i++)
            ts->setGlobal("$Game::argv[" + std::to_string(i) + "]", VMValue(args[i]));
        for (size_t i = 0; i < args.size(); i++)
            ts->setGlobal("$ARGV[" + std::to_string(i) + "]", VMValue(args[i]));
        for (size_t i = 0; i < args.size(); i++)
            Console::instance().printf(LogLevel::Info, "Game::argv[%zu] = %s", i, args[i].c_str());
    }

    // -compile: compile a script to a Tribes 2 DSO and exit.
    if (!compileFile.empty()) {
        const VMValue result = scr->ts()
            ? scr->ts()->callFunction("compile", {VMValue(compileFile)}) : VMValue(0);
        if (result.toInt() != 0)
            Console::instance().printf(LogLevel::Info, "Compile: %s completed for build %u",
                compileFile.c_str(), (unsigned)T2Version::build());
        else
            Console::instance().printf(LogLevel::Error, "Compile: %s failed", compileFile.c_str());
        quit();
        return result.toInt() != 0;
    }

    // Wire console commands into TorqueScript interpreter.  A script
    // native of the same name (the engine's console function, e.g. the
    // retail connect()) keeps precedence over the Torch command.
    if (scr->ts()) {
        auto* tsi = scr->ts();
        con->forEach([tsi](const char* name, const Console::ConsoleItem& item) {
            std::string lower = name;
            for (auto& c : lower) c = (char)tolower((unsigned char)c);
            if (item.type == Console::ConsoleItem::Command && !tsi->getNatives().count(lower)) {
                tsi->registerNative(name, [item](const auto& args) -> VMValue {
                    // Two-pass marshalling: taking c_str() during insertion
                    // dangles every earlier pointer when the vector grows.
                    std::vector<std::string> storage;
                    storage.reserve(args.size());
                    for (auto& a : args) storage.push_back(a.toString());
                    std::vector<const char*> argv;
                    argv.reserve(args.size() + 1);
                    argv.push_back(item.name.c_str());
                    for (auto& s : storage) argv.push_back(s.c_str());
                    if (item.cmd) item.cmd((int32_t)argv.size(), argv.data());
                    return VMValue(1);
                });
            }
        });
        tsi->registerNative("playDemo", [this](const auto& args) -> VMValue {
            if (args.empty() || !g) return VMValue(0);
            return VMValue(g->playDemo(args[0].toString().c_str()) ? 1 : 0);
        });
        Console::instance().printf(LogLevel::Info, "Registered console commands as TS natives");
        // Override 'bind' native with ActionMap-aware version (console command version
        // doesn't understand T2's moveMap.bind(device, key, command) signature).
        // Binds are also recorded in actionBindingStore() so ActionMap::save /
        // getBinding can serialize and query them.
        scr->ts()->registerNative("bind", [](const auto& args) -> VMValue {
            auto& s_actionBinds = actionBindingStore();
            // Detect method call: args[0] is an ActionMap ScriptObject name
            size_t start = 0;
            std::string objName;
            if (!args.empty()) {
                auto* obj = ScriptEngine::instance().findObject(args[0].toString().c_str());
                const std::string candidate = args[0].toString();
                if (obj || candidate == "moveMap" || candidate == "GlobalActionMap" ||
                    candidate == "observerMap") {
                    objName = candidate;
                    start = 1;
                }
            }
            // T2 bind(device, key, [flags, modifier,] command) — device is "keyboard"/"mouse"/"joystick"/0/1/2
            if (args.size() - start < 3) {
                // Fallback: old-style bind <action> <key> from console
                if (args.size() >= 2) {
                    int sc = Engine::instance().nameToScancode(args.back().toString().c_str());
                    if (sc >= 0) {
                        Engine::instance().setBind(args[0].toString().c_str(), sc);
                        return VMValue(1);
                    }
                }
                return VMValue(0);
            }
            // Parse device
            std::string devStr = args[start].toString();
            const int device = actionMapDeviceIndex(devStr);
            if (device < 0) { Console::instance().printf(LogLevel::Debug, "TS: bind unknown device '%s'", devStr.c_str()); return VMValue(0); }
            std::string keyName = args[start + 1].toString();
            std::string command = args.back().toString();
            // Remapping an action replaces its previous key on that map. This
            // also keeps ActionMap::getBinding from returning a stale key.
            if (!objName.empty()) {
                for (auto it = s_actionBinds.begin(); it != s_actionBinds.end();) {
                    const auto& [k, be] = *it;
                    const auto& [o, d, ke] = k;
                    if (o == objName && d == device &&
                        (be.cmdOn == command || ke == keyName))
                        it = s_actionBinds.erase(it);
                    else
                        ++it;
                }
            }
            ActionBinding bound;
            if (!makeActionBind(args, start, bound)) return VMValue(0);
            s_actionBinds[{objName, device, keyName}] = bound;
            if (objName == "moveMap" || objName == "GlobalActionMap") {
                const char* action = nullptr;
                if (command == "moveforward") action = "forward";
                else if (command == "movebackward") action = "backward";
                else if (command == "moveleft") action = "left";
                else if (command == "moveright") action = "right";
                else if (command == "jump") action = "jump";
                else if (command == "jet") action = "jet";
                else if (command == "reload") action = "reload";
                else if (command == "toggleConsole") action = "console";
                if (action) {
                    int sc = -1;
                    bool valid = false;
                    if (device == 0) {
                        sc = Engine::instance().nameToScancode(keyName.c_str());
                        valid = sc >= 0;
                    }
                    else if (device == 1 && keyName.rfind("button", 0) == 0) {
                        const int button = atoi(keyName.c_str() + 6);
                        sc = button == 0 ? -1 : button == 1 ? -3 : -button;
                        valid = button >= 0 && button < 8;
                    }
                    if (valid) {
                        Engine::instance().setBind(action, sc);
                    }
                }
            }
            Console::instance().printf(LogLevel::Debug, "TS: bind(%s, %d, '%s') = '%s'",
                objName.empty() ? "?" : objName.c_str(), device, keyName.c_str(), command.c_str());
            return VMValue(0);
        });
        scr->ts()->registerNative("bindcmd", [](const auto& args) -> VMValue {
            auto& s_actionBinds = actionBindingStore();
            size_t start = 0;
            std::string objName;
            if (!args.empty()) {
                auto* obj = ScriptEngine::instance().findObject(args[0].toString().c_str());
                const std::string candidate = args[0].toString();
                if (obj || candidate == "moveMap" || candidate == "GlobalActionMap" ||
                    candidate == "observerMap") {
                    objName = candidate;
                    start = 1;
                }
            }
            if (args.size() - start < 4) return VMValue(0);
            std::string devStr = args[start].toString();
            const int device = actionMapDeviceIndex(devStr);
            std::string keyName = args[start + 1].toString();
            std::string cmdOn = args[start + 2].toString();
            std::string cmdOff = args[start + 3].toString();
            s_actionBinds[{objName, device, keyName}] = {cmdOn, cmdOff, true};
            Console::instance().printf(LogLevel::Debug, "TS: bindcmd(%s, %d, '%s') on='%s' off='%s'",
                objName.empty() ? "?" : objName.c_str(), device, keyName.c_str(), cmdOn.c_str(), cmdOff.c_str());
            return VMValue(1);
        });
        scr->ts()->registerNative("unbind", [](const auto& args) -> VMValue {
            auto& s_actionBinds = actionBindingStore();
            size_t start = 0;
            std::string objName;
            if (!args.empty()) {
                auto* obj = ScriptEngine::instance().findObject(args[0].toString().c_str());
                const std::string candidate = args[0].toString();
                if (obj || candidate == "moveMap" || candidate == "GlobalActionMap" ||
                    candidate == "observerMap") {
                    objName = candidate;
                    start = 1;
                }
            }
            if (args.size() - start < 2) return VMValue(0);
            std::string devStr = args[start].toString();
            const int device = actionMapDeviceIndex(devStr);
            std::string keyName = args[start + 1].toString();
            s_actionBinds.erase({objName, device, keyName});
            return VMValue(1);
        });
        // ActionMap::clearMap: every binding of this map goes.
        scr->ts()->registerNative("ActionMap::clearMap", [](const auto& args) -> VMValue {
            if (args.empty()) return VMValue("");
            const std::string map = args[0].toString();
            auto& binds = actionBindingStore();
            for (auto it = binds.begin(); it != binds.end();)
                it = strcasecmp(std::get<0>(it->first).c_str(), map.c_str()) == 0 ? binds.erase(it) : std::next(it);
            return VMValue("");
        });
        // ActionMap::isRelativeAxis(device, action): Torch's binds carry no
        // relative-axis flag, so a bound axis answers false; an unbound one
        // warns as retail does.
        scr->ts()->registerNative("ActionMap::isRelativeAxis", [](const auto& args) -> VMValue {
            if (args.size() < 3) return VMValue(0);
            const auto& binds = actionBindingStore();
            if (!binds.count({args[0].toString(), actionMapDeviceIndex(args[1].toString()), args[2].toString()}))
                Console::instance().printf(LogLevel::Warn,
                    "The input event specified by %s %s is not in this action map!",
                    args[1].toString().c_str(), args[2].toString().c_str());
            return VMValue(0);
        });
        scr->ts()->registerNative("copybind", [](const auto& args) -> VMValue {
            auto& binds = actionBindingStore();
            if (args.size() < 3) return VMValue(0);
            const std::string dest = args[0].toString();
            const std::string source = args[1].toString();
            const std::string command = args[2].toString();
            for (const auto& [key, binding] : binds) {
                const auto& [map, device, keyName] = key;
                if (map == source && binding.cmdOn == command) {
                    binds[{dest, device, keyName}] = binding;
                    return VMValue(1);
                }
            }
            return VMValue(0);
        });
    }

    // Set font scale before init script so GGIntro and LoginDlg use the same scale
    {
        Engine::instance().renderer().setFontScale(1.0f);
    }

    // Execute init script — the script defines the entire execution flow.
    // The init script (console_start.cs) parses args, creates profiles,
    // GUI controls, and execs any other scripts it needs.
    if (scr->ts()) {
        // -nologin reaches console_start.cs in $Game::argv; the script owns
        // the offline path (console_end.cs, PlayOffline).
        std::string initPath = Console::instance().getStringVariable("initScript", "");
        auto initData = fs.read(initPath.c_str());
        if (!initData.empty()) {
            // The init script loads and exports prefs itself; modes that skip
            // it (the mapper) never write ClientPrefs.
            allowClientPrefsExport(true);
            std::string src((const char*)initData.data(), initData.size());
            scr->ts()->executeNested(src, initPath);
            Console::instance().printf(LogLevel::Info, "Init script: %s (%zu bytes)", initPath.c_str(), initData.size());
        } else if (auto initDso = fs.read((initPath + ".dso").c_str());
                   !initDso.empty() &&
                   (allowClientPrefsExport(true),
                    scr->ts()->executeDsoBytes(initDso, initPath + ".dso", initPath))) {
            // Compiled-only install (the demo): init is console_start_demo.cs.dso.
            Console::instance().printf(LogLevel::Info, "Init script: %s.dso (%zu bytes)", initPath.c_str(), initDso.size());
        } else {
            Console::instance().printf(LogLevel::Warn, "Init script not found: %s", initPath.c_str());
        }
    }

    // Initialize GUI renderer from script-created objects
#ifndef TORCH_DEDICATED
    gui->init();
#endif

    // -exec: execute a file at startup (after gui init so Canvas calls work)
    if (scr->ts() && !execFile.empty()) {
        auto* ts = scr->ts();
        auto edata = fs.read(execFile.c_str());
        if (edata.empty()) {
            std::ifstream localExec(execFile, std::ios::binary);
            if (localExec)
                edata.assign(std::istreambuf_iterator<char>(localExec), {});
        }
        if (!edata.empty()) {
            Console::instance().printf(LogLevel::Info, "Exec: %s (%zu bytes)", execFile.c_str(), edata.size());
            RemoteDebug::noteSourceFile(execFile);
            ts->execute(std::string((const char*)edata.data(), edata.size()), execFile);
            // Sync any new GUI controls created by the script
            gui->refresh();
        } else {
            Console::instance().printf(LogLevel::Warn, "Exec: file not found: %s", execFile.c_str());
        }
    }

    // -preview mode: screenshot after map loads (implies -nologin)
    if (!previewMap.empty()) {
        g->startLocalGame(previewMap.c_str());
        // Auto-compute preview camera over the terrain center if not explicitly set
        if (!usePreviewCam && g->state() == Game::Playing) {
            if (!g->world().observerCameras().empty()) {
                const auto& camera = g->world().observerCameras().front();
                previewCamPos = Math::torquePointToYUp(camera.pos);
                const Point3F forward = Math::torqueCameraForwardToYUp(
                    camera.axis, Math::DEG2RAD(camera.angleDeg));
                previewCamTarget = {previewCamPos.x + forward.x * 100.0f,
                                    previewCamPos.y + forward.y * 100.0f,
                                    previewCamPos.z + forward.z * 100.0f};
                Console::instance().printf(LogLevel::Info, "Preview: using authored observer camera 1");
            } else {
                auto& tb = *g->world().terrain();
                float half = tb.size * tb.squareSize * 0.5f;
                float cx = tb.worldOffset.x + half;
                float cz = tb.worldOffset.z - half;
                float h = g->world().getHeight(cx, cz);
                if (h < 0) h = 0;
                previewCamTarget = {cx, h, cz};
                previewCamPos = {cx, h + half * 0.5f, cz - half * 0.8f};
            }
            usePreviewCam = true;
        }
    } else if (noLogin) {
        Console::instance().printf(LogLevel::Info, "-nologin: dev panel (Pause), ~ console");
        // Do not fabricate a warrior or dismiss stock dialogs here. The
        // original scripts own profile creation and shell transitions.
#ifndef TORCH_DEDICATED
        plat->processEvents();
        // In mapper mode, skip the shell render — we render the 3D world only
        if (!mapperMode) {
            ren->beginFrame({0.15f, 0.15f, 0.2f, 1.0f});
            if (gui) gui->render();
            ren->endFrame();
            ren->flushQueuedScreenshots(); plat->swapBuffers();
        }
#endif
    }

    // -testshape: load a native DTS shape for preview
    if (!testShapePath.empty()) {
        Console::instance().execute(("testshape(" + testShapePath + ")").c_str());
    }

    // -shapeviewer: launch shape browser
    if (shapeViewerMode) {
        noLogin = true;
        Console::instance().setVariable("$SkipLogin", "true");
        Console::instance().setVariable("$pref::SkipIntro", "true");
        Console::instance().setVariable("$pref::SkipGGIntro", "true");
        Console::instance().setVariable("$LaunchMode", "Offline");
        Console::instance().setVariable("$PlayingOnline", "0");
        Console::instance().setVariable("Engine::noLogin", "1");
        Console::instance().printf(LogLevel::Info, "Shape Viewer mode");
        // Hide any shell dialogs (login etc.) so none overlay the shape viewer
        if (gui) {
            auto dialogs = gui->dialogStackForDebug();
            for (auto it = dialogs.rbegin(); it != dialogs.rend(); ++it) {
                GuiControl* d = *it;
                if (d) gui->popDialog(d->name);
            }
        }
        // Defer shapeviewer command to after game init
        g->enterShapeViewer();
    }

    // -demo: played from the stock Recordings dialog once the shell is up.
    if (!demoPath.empty()) pendingDemo = demoPath;

    // -mapper: the stock shell boots (console_start's -nologin path), then
    // CreateServer loads the mission and its datablocks (startPendingMapper).
    if (mapperMode) mapperStage = 1;

    // Load key bindings. ClientPrefs may have reset ActiveConfig to empty, so
    // select the user's named map only after all persisted prefs are loaded.
    const std::string outDir = Console::instance().getStringVariable("outputDir", "");
    const std::string activeModPath = Console::instance().getStringVariable("modPath", "base");
    const std::filesystem::path prefs = std::filesystem::path(outDir) / activeModPath / "prefs";
    std::string activeName = Console::instance().getStringVariable(
        "$pref::Input::ActiveConfig", "");
    std::filesystem::path activePath = prefs / (activeName + ".cs");
    if (activeName.empty() || activeName == "MyConfig" ||
        !std::filesystem::is_regular_file(activePath)) {
        const auto wasd = prefs / "WASD.cs";
        if (std::filesystem::is_regular_file(wasd)) {
            activeName = "WASD";
            Console::instance().setVariable("$pref::Input::ActiveConfig", activeName.c_str());
            Console::instance().printf(LogLevel::Info, "Input config: using %s", activeName.c_str());
        }
    }
    const char* activeConfig = Console::instance().getStringVariable(
        "$pref::Input::ActiveConfig", "");
    if (activeConfig && *activeConfig && strcmp(activeConfig, ".") != 0) {
        bool safe = true;
        for (const unsigned char c : std::string(activeConfig)) {
            if (!(std::isalnum(c) || c == '_' || c == '-')) { safe = false; break; }
        }
        if (safe) {
            std::string path = "prefs/" + std::string(activeConfig) + ".cs";
            if (scr && scr->ts())
                scr->ts()->execute("exec(\"" + path + "\", true);", "active-input-config");
        }
    }
    // Script bootstrap files install the stock ESDF defaults. Re-apply the
    // persisted native bindings after the active config so those defaults do
    // not override the user's controls during startup.
    syncBindsFromActionMap();

    return true;
}

#ifdef TORCH_DEDICATED
// The dedicated server's main loop (DemoGame::main with $Server::Dedicated):
// no window, renderer or audio; the scheduler, the net interface, the
// server's process list and its connections, and console input on stdin.
void Engine::runDedicated() {
#ifndef _WIN32
    const int stdinFlags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (stdinFlags >= 0) fcntl(STDIN_FILENO, F_SETFL, stdinFlags | O_NONBLOCK);
#endif
    std::string line;
    double lastFrame = Timer::now();
    while (running && !quitRequested) {
        const double now = Timer::now();
        SimState::advanceSimTime(now - lastFrame);
        lastFrame = now;
        net->update();
        scr->vm()->setVariable("time", (float)now);
        SimState::advanceServer(SimState::simTime());
        serverNetProcess(now);
        if (scr->ts()) scr->ts()->processScheduledEvents(SimState::simTime());
        RenderModifiers::instance().tick(now, true);
        netInterfaceProcess(now);
        RemoteDebug::process();
#ifdef _WIN32
        for (int c; (c = torch_read_stdin()) != EOF;) {
#else
        for (int c; (c = getchar()) != EOF;) {
#endif
            if (c != '\n') { line += (char)c; continue; }
            if (scr->ts()) scr->ts()->execute(line, "stdin");
            line.clear();
        }
        clearerr(stdin);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        FrameTelemetry::get().frameEnd(Timer::now(), 0.0);
    }
#ifndef _WIN32
    if (stdinFlags >= 0) fcntl(STDIN_FILENO, F_SETFL, stdinFlags);
#endif
    running = false;
}
#endif

// -mapper, stage 1: once console_end.cs has the shell up, CreateServer(mission,
// type) with the mission's first listed MissionTypes. Stage 2: once the server
// mission is running (its datablocks exist), build the inspection world.
void Engine::startPendingMapper() {
    auto* ts = scr ? scr->ts() : nullptr;
    if (!ts || !g) return;
    if (mapperStage == 1) {
        if (!gui || !gui->isDialogActive("LaunchToolbarDlg") || !ts->isFunction("CreateServer")) return;
        const std::string mission = std::filesystem::path(mapperMap).stem().string();
        std::string types;
        for (const std::string& candidate : missionFileCandidates(mapperMap)) {
            const std::string content = filesys->readText(candidate.c_str());
            if (content.empty()) continue;
            types = parseMissionMetadata(candidate, content).types;
            break;
        }
        std::istringstream words(types);
        std::string type;
        words >> type;
        if (type.empty()) {
            Console::instance().printf(LogLevel::Error, "Mapper mode: mission '%s' lists no MissionTypes",
                                       mapperMap.c_str());
            mapperStage = 0;
            quit();
            return;
        }
        Console::instance().printf(LogLevel::Info, "Mapper mode: CreateServer(%s, %s)", mission.c_str(), type.c_str());
        ts->callFunction("CreateServer", {VMValue(mission), VMValue(type)});
        mapperStage = 2;
        return;
    }
    if (mapperStage == 2 && ts->getGlobal("$MissionRunning").toBool()) {
        mapperStage = 3;
        loadMapperWorld();
    }
}

void Engine::loadMapperWorld() {
        Console::instance().printf(LogLevel::Info, "Mapper mode: loading '%s' for inspection", mapperMap.c_str());
        g->setMapperMode(true);
        g->setState(Game::Loading);
        if (g->world().load(mapperMap.c_str())) {
            g->setState(Game::Playing);
            if (!explicitPreviewCamera && mapperCamera > 0 &&
                mapperCamera <= (int)g->world().observerCameras().size()) {
                const auto& camera = g->world().observerCameras()[mapperCamera - 1];
                previewCamPos = Math::torquePointToYUp(camera.pos);
                Point3F forward = Math::torqueCameraForwardToYUp(
                    camera.axis, Math::DEG2RAD(camera.angleDeg));
                previewCamTarget = {
                    previewCamPos.x + forward.x * 100.0f,
                    previewCamPos.y + forward.y * 100.0f,
                    previewCamPos.z + forward.z * 100.0f,
                };
                Console::instance().printf(LogLevel::Info,
                    "Mapper: using observer camera %d", mapperCamera);
            } else if (!explicitPreviewCamera) {
                if (mapperCamera > 0)
                    Console::instance().printf(LogLevel::Warn,
                        "Mapper: authored camera %d is unavailable; using terrain center",
                        mapperCamera);
                // Set up camera over terrain center (like preview mode)
                auto& tb = *g->world().terrain();
                float half = tb.size * tb.squareSize * 0.5f;
                float cx = tb.worldOffset.x + half;
                float cz = tb.worldOffset.z - half;
                float h = g->world().getHeight(cx, cz);
                if (h < 0) h = 0;
                previewCamTarget = {cx, h, cz};
                // Position camera at a reasonable height above terrain for inspection view
                float camHeight = h + 80.0f;
                previewCamPos = {cx, camHeight, cz - half * 0.4f};
            }
            usePreviewCam = true;
            // Initialize free-fly camera from preview camera position
            g->setFreeCamActive(true);
            g->setFreeCamPos(previewCamPos);
            g->setFreeCamTarget(previewCamTarget);
            plat->setRelativeMouse(true);
            plat->showMouse(false);
            Console::instance().printf(LogLevel::Info, "Mapper mode: free-fly camera active (WASD + mouse)");
        } else {
            Console::instance().printf(LogLevel::Error, "Mapper mode: failed to load map '%s'", mapperMap.c_str());
            quit();
        }
        // Hide shell dialogs so only the 3D world is visible
        if (gui) {
            auto dialogs = gui->dialogStackForDebug();
            for (auto it = dialogs.rbegin(); it != dialogs.rend(); ++it) {
                GuiControl* d = *it;
                if (d) gui->popDialog(d->name);
            }
        }
    }

// -demo <file>: the stock flow a player takes. Once console_end.cs has the
// shell up (its launch toolbar is pushed over the launch screen), open
// RecordingsDlg (which lists recordings/*.rec), select the recording's row
// and run StartSelectedDemo().
void Engine::startPendingDemo() {
    auto* ts = scr ? scr->ts() : nullptr;
    if (!ts || !gui || !gui->isDialogActive("LaunchToolbarDlg") || !ts->isFunction("StartSelectedDemo") ||
        !ScriptEngine::instance().findObject("RecordingsDlg"))
        return;
    std::string name = std::filesystem::path(pendingDemo).stem().string();
    pendingDemo.clear();
    std::string escaped;
    for (char c : name) {
        if (c == '"' || c == '\\') escaped += '\\';
        escaped += c;
    }
    const std::string source =
        "Canvas.pushDialog(RecordingsDlg);\n"
        "%found = false;\n"
        "for (%i = 0; %i < RecordingsDlgList.rowCount(); %i++)\n"
        "   if (getField(RecordingsDlgList.getRowText(%i), 0) $= \"" + escaped + "\") {\n"
        "      RecordingsDlgList.setSelectedRow(%i);\n"
        "      %found = true;\n"
        "      break;\n"
        "   }\n"
        "if (%found) StartSelectedDemo();\n"
        "else error(\"-demo: recordings/" + escaped + ".rec is not in the recordings list\");\n";
    ts->executeNested(source, "-demo");
}

void Engine::run() {
    // A quit() issued before the loop starts (e.g. the final line of an
    // -exec script) must not be lost by forcing running=true below.
    if (quitRequested) { running = false; return; }
    running = true;
#ifdef TORCH_DEDICATED
    runDedicated();
    return;
#endif

    fprintf(stderr, "TORCH-RUN-START\n");
    double lastTime = Timer::now();
    double fpsTimer = 0;
    int devFps = 0;
    int frameCount = 0;

    bool loopFrameRan = false;
    while (running && plat->isRunning()) {
        // Every frame path (gameplay and demos included) honours
        // -quit-after-frames, not only the shell path at the loop's end.
        // The count includes loading-screen swaps, so at least one loop
        // frame (the mapper's auto-screenshot) always runs.
        if (loopFrameRan && maxFrames > 0 && plat->frameCount() >= (uint64_t)maxFrames) {
            quit();
            break;
        }
        loopFrameRan = true;
        RemoteDebug::process();
        if (!pendingDemo.empty()) startPendingDemo();
        if (mapperStage == 1 || mapperStage == 2) startPendingMapper();
        double now = Timer::now();
        float dt = (float)(now - lastTime);
        lastTime = now;

        // FPS counter, kept at the loop head so the gameplay, demo and mapper paths,
        // which swap and continue early, update $FPS::Real too.
        frameCount++;
        fpsTimer += dt;
        static float worstFrame = 0;
        worstFrame = std::max(worstFrame, dt);
        if (fpsTimer >= 1.0f) {
            if (g && (g->isLiveClient() || g->isDemoPlaying()) && getenv("TORCH_NET_TRACE")) {
                // The trace carries the per-stage cost too (the telemetry samples behind it).
                if (!FrameTelemetry::get().enabled())
                    FrameTelemetry::get().enable(std::string(Console::instance().getStringVariable("outputDir", "")) + "/frametimes.csv");
                Console::instance().printf(LogLevel::Info, "NET frames: %d fps, worst frame %.1f ms; %s", frameCount,
                                           worstFrame * 1000.0f, FrameTelemetry::get().takeWindow().c_str());
                Console::instance().printf(LogLevel::Info, "NET %s", g->ghostSummary().c_str());
            }
            worstFrame = 0;
            Console::instance().setVariable("$FPS::Real", std::to_string(frameCount).c_str());
            Console::instance().setVariable("$OpenGL::triCount3",
                                             std::to_string(ren->stats.triangles).c_str());
            char title[128];
            if (mapperMode)
                snprintf(title, sizeof(title), "Torch Mapper Mode - %s - %d FPS", mapperMap.c_str(), frameCount);
            else if (g && g->isLiveClient())
                snprintf(title, sizeof(title), "Torch - %s (%s) - %d FPS",
                         g->getLiveMissionName().empty() ? "Connecting" : g->getLiveMissionName().c_str(),
                         Console::instance().getBoolVariable("online") ? "Online" : "LAN",
                         frameCount);
            else
                snprintf(title, sizeof(title), "Torch - %d FPS", frameCount);
            plat->setTitle(title);
            //Console::instance().printf(LogLevel::Debug, "Heartbeat: %d FPS, dialogs=%zu", frameCount, gui ? gui->dialogCount() : 0);
            devFps = frameCount;
            frameCount = 0;
            fpsTimer = 0;
        }

        // Cap dt
        if (dt > 0.1f) dt = 0.1f;

        // Process events
        const double telEventsStart = Timer::now();
        static bool localVisionActive = false;
        const bool visionCanvas = Vision::Canvas::instance().wantsPointer(*g);
        if (visionCanvas != localVisionActive) {
            localVisionActive = visionCanvas;
            plat->setLocalCanvas(visionCanvas);
            g->resetInputState();
            if (gui) gui->handleDragRelease();
        }
        if (!plat->processEvents()) break;
        FrameTelemetry::get().stage(FrameTelemetry::Events, (Timer::now() - telEventsStart) * 1000.0);
        if (aud) aud->updateStreams();
        for (int sc : testKeyReleases) plat->input().keysDown[sc] = false;
        testKeyReleases.clear();
        for (int sc : testKeyTaps) {
            plat->input().keysDown[sc] = true;
            plat->input().keyPressQueue.push_back(sc);
            testKeyReleases.push_back(sc);
        }
        testKeyTaps.clear();
        if (plat->input().focusLost) {
            g->resetInputState();
            // SDL may omit button-up events when focus changes. Release GUI
            // capture so a later click cannot move an old slider/window.
            if (gui) gui->handleDragRelease();
        }

        // Pause key toggles the developer panel
        {
            static bool prevPause = false;
            bool pauseDown = plat->localUiInput().keysDown[SCANCODE_PAUSE];
            if (pauseDown && !prevPause) toggleOverlay();
            prevPause = pauseDown;
        }
        {
            DevPanel::Stats st;
            st.fps = devFps;
            st.frameMs = dt * 1000.0f;
            st.guiDialogs = gui ? gui->dialogCount() : 0;
            st.gameState = (int)g->state();
            st.demoPlaying = g->isDemoPlaying();
            st.demoBlocksDone = g->getDemoBlocksDone();
            st.demoBlocksTotal = g->getDemoBlocksTotal();
            if (const auto* parser = g->getDemoParser()) {
                st.mission = parser->currentMission();
                char pv[64];
                snprintf(pv, sizeof(pv), "0x%08X", (unsigned)parser->getHeader().protocolVersion);
                st.protocol = pv;
            }
            devPanel.setStats(st);
            devPanel.update(*plat);
        }
        Vision::Service::instance().update(*g, Timer::now());
        plat->drainRemoteInput(!(gui && gui->isDialogActive("ConsoleDlg")));

        // M key toggles minimap
        {
            static bool prevM = false;
            bool mDown = plat->input().keysDown[SCANCODE_M];
            if (mDown && !prevM) showMinimap = !showMinimap;
            prevM = mDown;
        }

        // ESC toggles pause menu (when not in console)
        if (!gui->isDialogActive("ConsoleDlg")) {
            static bool prevEsc = false;
            bool escDown = plat->input().keysDown[SCANCODE_ESCAPE];
            // In play, Escape belongs to the ActionMaps (moveMap: escapeFromGame,
            // the demo's GlobalActionMap: stopDemoPlayback, hudMap: closing a
            // HUD) and is dispatched with the other bindings below.
            const bool actionMapsOwnEscape = g->state() == Game::Playing && !g->isMapperMode();
            if (escDown && !prevEsc && !g->targetFinderOpen() && !actionMapsOwnEscape) {
                // When a GuiInputCtrl key-capture (e.g. RemapDlg) is active the
                // key belongs to the capture control: it will be forwarded to
                // onInputEvent (which cancels on Escape). Don't also pop here or
                // we'd tear down the dialog behind the stock handler's back.
                if (gui && gui->activeKeyCapture() != nullptr) {
                    // fall through to handleKeyboard capture
                } else {
                if (g->isShapeViewerActive()) {
                    g->shapeViewerActive = false;
                    g->shapeViewerShape = DTSShape{};
                    quit();
                } else {
                // ESC closes open popup menus first, then closes overlay dialogs.
                // Only pop dialogs if there are more than just content+base toolbar on
                // the stack; otherwise the base toolbar would disappear.
                bool popupClosed = false;
                {
                    auto& objs = ScriptEngine::instance().objects;
                    for (const auto& kv : objs) {
                        if (kv.second->className == "ShellLaunchMenu" || kv.second->className == "ShellPopupMenu" || kv.second->className == "GuiPopUpMenuCtrl") {
                            if (auto* ctl = gui->findControl(kv.first)) {
                                if (ctl->menuOpen) {
                                    ctl->menuOpen = false;
                                    popupClosed = true;
                                    break;
                                }
                            }
                        }
                    }
                }
                if (!popupClosed && gui->dialogCount() > 2) {
                    // Pop the topmost overlay dialog; never pop base dialogs.
                    // Base dialogs are at index 0 (content) and 1 (first push).
                    // Overlays start at index 2.  Skip persistent chrome (the
                    // LaunchToolbarDlg toolbar is kept on top of the stack and
                    // never popped), so Escape closes the real modal (e.g.
                    // RemapDlg / OptionsDlg) instead of hitting an unpoppable bar.
                    for (int i = (int)gui->dialogCount() - 1; i >= 2; --i) {
                        auto* dlg = gui->getDialog(i);
                        if (!dlg || dlg->name == "LaunchToolbarDlg") continue;
                        gui->popDialog(dlg->name);
                        break;
                    }
                } else if (g->isMapperMode()) {
                    // In mapper mode, ESC quits (no pause menu or shell)
                    quit();
                } else if (g->state() != Game::MenuScreen) {
                    g->setState(Game::MenuScreen);
                    g->menu().setActive(false);
                    gui->clearDialogs();
                    gui->setContent("LaunchGui");
                }
                }
                } // end else (capture not active)
            }
            prevEsc = escDown;
            if (escDown && !actionMapsOwnEscape) plat->input().consumedSc[SCANCODE_ESCAPE] = true;

            // Shape viewer: left/right arrows to cycle shapes (hold to repeat)
            if (g->isShapeViewerActive()) {
                static bool prevLeft = false, prevRight = false;
                static double leftRepeat = 0, rightRepeat = 0;
                constexpr double kInitialDelay = 0.35;
                constexpr double kRepeatRate  = 0.06;
                bool leftDown = plat->input().keysDown[SCANCODE_LEFT];
                bool rightDown = plat->input().keysDown[SCANCODE_RIGHT];
                double now = plat->time();
                if (leftDown && !prevLeft) { g->shapeViewerPrev(); leftRepeat = now + kInitialDelay; }
                else if (leftDown && now >= leftRepeat) { g->shapeViewerPrev(); leftRepeat = now + kRepeatRate; }
                if (rightDown && !prevRight) { g->shapeViewerNext(); rightRepeat = now + kInitialDelay; }
                else if (rightDown && now >= rightRepeat) { g->shapeViewerNext(); rightRepeat = now + kRepeatRate; }
                if (!leftDown) leftRepeat = 0;
                if (!rightDown) rightRepeat = 0;
                prevLeft = leftDown;
                prevRight = rightDown;
            }

            // Q during pause quits to desktop
            static bool prevQ = false;
            bool qDown = plat->input().keysDown[SCANCODE_Q];
            if (qDown && !prevQ && g->isGamePaused()) {
                quit();
            }
            prevQ = qDown;
        }

        // Toggle console via GUI ConsoleDlg on any key bound to
        // "toggleConsole" on GlobalActionMap (default: ~ / grave). This lets a
        // key remapped in RemapDlg (Options->Controls) actually toggle.
        {
            // While a GuiInputCtrl capture (e.g. RemapDlg) is active, the key
            // must be swallowed so it binds to the action instead of toggling
            // the console.
            bool capturing = gui && gui->activeKeyCapture() != nullptr;
            if (!capturing && toggleConsoleKeyEdge()) {
                if (gui->isDialogActive("ConsoleDlg")) {
                    gui->popDialog("ConsoleDlg");
                    plat->stopTextInput();
                    if (g->state() == Game::Playing) {
                        plat->setRelativeMouse(true);
                        plat->showMouse(false);
                    }
                } else {
                    plat->drainRemoteInput(false);
                    plat->input().textInput.clear();
                    gui->pushDialog("ConsoleDlg");
                    plat->startTextInput();
                    plat->setRelativeMouse(false);
                    plat->showMouse(true);
                }
            }
        }

        // Console text input handled by GuiConsoleEditCtrl
        {
            static bool prevBS = false, prevEnter = false, prevEsc = false;
            static bool prevUp = false, prevDown = false;
            static bool prevPgUp = false, prevPgDn = false, prevHome = false, prevEnd = false;
            static bool prevLeft = false, prevRight = false;
            static std::vector<std::string> history;
            static int historyIdx = -1;
            bool guiConsoleActive = gui && gui->isDialogActive("ConsoleDlg");
            if (guiConsoleActive) {
                GuiControl* entry = gui->findControl("ConsoleEntry");
                const std::string& ti = plat->input().textInput;
                if (!ti.empty()) {
                    if (entry) {
                        for (char c : ti) {
                            if (c >= 0x20 && c <= 0x7e && entry->text.size() < 200)
                                entry->text += c;
                        }
                    }
                }
                // Backspace
                if (plat->input().keysDown[SCANCODE_BACKSPACE] && (!prevBS || std::count(plat->input().keyRepeatQueue.begin(), plat->input().keyRepeatQueue.end(), (int)SCANCODE_BACKSPACE))) {
                    if (entry && !entry->text.empty()) entry->text.pop_back();
                }
                prevBS = plat->input().keysDown[SCANCODE_BACKSPACE];
                // Up arrow - history back
                if (plat->input().keysDown[SCANCODE_UP] && !prevUp) {
                    if (!history.empty()) {
                        if (historyIdx < 0) historyIdx = (int)history.size() - 1;
                        else if (historyIdx > 0) historyIdx--;
                        if (entry) entry->text = history[historyIdx];
                    }
                }
                prevUp = plat->input().keysDown[SCANCODE_UP];
                // Down arrow - history forward
                if (plat->input().keysDown[SCANCODE_DOWN] && !prevDown) {
                    if (!history.empty() && historyIdx >= 0) {
                        if (historyIdx < (int)history.size() - 1) {
                            historyIdx++;
                            if (entry) entry->text = history[historyIdx];
                        } else {
                            historyIdx = -1;
                            if (entry) entry->text.clear();
                        }
                    }
                }
                prevDown = plat->input().keysDown[SCANCODE_DOWN];
                // Enter - execute console command
                if (plat->input().keysDown[SCANCODE_RETURN] && !prevEnter) {
                    if (entry && !entry->text.empty()) {
                        std::string cmd = entry->text;
                        history.push_back(cmd);
                        historyIdx = -1;
                        entry->text.clear();
                        Console::instance().printf(LogLevel::Info, "==> %s", cmd.c_str());
                        // @ prefix: send to AI via file IPC
                        if (!cmd.empty() && cmd[0] == '@') {
                            std::string query = cmd.substr(1);
                            // Trim leading whitespace
                            while (!query.empty() && query[0] == ' ') query.erase(0, 1);
                            if (!query.empty()) {
                                std::string aiQPath = torchTempDir() + "/torch_ai_query.txt";
                                std::ofstream qf(aiQPath);
                                if (qf) qf << query;
                                Console::instance().printf(LogLevel::Info, "[AI] %s", query.c_str());
                            }
                        } else {
                            Console::instance().execute(cmd.c_str());
                        }
                    }
                }
                prevEnter = plat->input().keysDown[SCANCODE_RETURN];
                // Escape closes console
                if (plat->input().keysDown[SCANCODE_ESCAPE] && !prevEsc) {
                    gui->popDialog("ConsoleDlg");
                }
                prevEsc = plat->input().keysDown[SCANCODE_ESCAPE];
                // Scroll: PageUp/PageDown, Home/End, Left/Right
                auto findScroll = [&]() -> GuiControl* {
                    std::function<GuiControl*(GuiControl*)> f = [&](GuiControl* c) -> GuiControl* {
                        if (!c) return nullptr;
                        if (c->className == "GuiScrollCtrl" || c->className == "ShellScrollCtrl") return c;
                        for (auto* ch : c->children) { auto* r = f(ch); if (r) return r; }
                        return nullptr;
                    };
                    return f(gui->activeDialog());
                };
                GuiControl* sc = findScroll();
                if (sc) {
                    float pageH = sc->extentY * 0.9f;
                    if (plat->input().keysDown[SCANCODE_PAGEUP] && !prevPgUp) sc->scrollY += pageH;
                    if (plat->input().keysDown[SCANCODE_PAGEDOWN] && !prevPgDn) sc->scrollY -= pageH;
                    if (plat->input().keysDown[SCANCODE_HOME] && !prevHome) sc->scrollY = 1e10f;
                    if (plat->input().keysDown[SCANCODE_END] && !prevEnd) sc->scrollY = 0;
                    if (plat->input().keysDown[SCANCODE_LEFT] && !prevLeft) sc->scrollX -= 8;
                    if (plat->input().keysDown[SCANCODE_RIGHT] && !prevRight) sc->scrollX += 8;
                }
                prevPgUp = plat->input().keysDown[SCANCODE_PAGEUP];
                prevPgDn = plat->input().keysDown[SCANCODE_PAGEDOWN];
                prevHome = plat->input().keysDown[SCANCODE_HOME];
                prevEnd = plat->input().keysDown[SCANCODE_END];
                prevLeft = plat->input().keysDown[SCANCODE_LEFT];
                prevRight = plat->input().keysDown[SCANCODE_RIGHT];
            } else {
                prevBS = prevEnter = prevEsc = prevUp = prevDown = false;
                prevPgUp = prevPgDn = prevHome = prevEnd = prevLeft = prevRight = false;
            }
        }

        // Update subsystems
        // The stock video init applies setVerticalSync(!$pref::Video::disableVerticalSync), and the
        // Options dialog changes it while running (clientDefaults: vsync off). Follow the pref.
        if (scr && scr->ts()) {
            static int appliedVSync = -1;
            const VMValue pref = scr->ts()->getGlobal("$pref::Video::disableVerticalSync");
            if (!pref.toString().empty()) {
                const bool wantVSync = !pref.toBool();
                if ((int)wantVSync != appliedVSync) {
                    appliedVSync = wantVSync;
                    ren->config().vsync = wantVSync;
                    plat->setVSync(wantVSync);
                    Console::instance().printf(LogLevel::Info, "Vertical sync %s", wantVSync ? "on" : "off");
                }
            }
        }
        const double telNetStart = Timer::now();
        net->update();
        // Update active game connection (receive packets, handle timeouts)
        if (g && g->activeConnection()) g->activeConnection()->update();
        scr->vm()->setVariable("time", (float)now);
        {
            static double lastSimFrame = now;
            SimState::advanceSimTime(now - lastSimFrame);
            lastSimFrame = now;
        }
        if (scr->ts()) scr->ts()->processScheduledEvents(SimState::simTime());
        RenderModifiers::instance().tick(now, false);
        netInterfaceProcess(now);
        SimState::advanceServer(SimState::simTime());
        serverNetProcess(now);
        if (g) g->tickLiveClient((float)dt);
        clientNetProcess(now);
        FrameTelemetry::get().stage(FrameTelemetry::Net, (Timer::now() - telNetStart) * 1000.0);

        // Process GUI events
        if (gui) gui->update(dt);

        // GUI mouse input. Not while the mouse is captured for look: SDL keeps a virtual
        // pointer moving, and hit-testing it against hidden controls fires hover sounds.
        if (gui && gui->getCanvas() && !plat->isRelativeMouse()) {
            int mx = 0, my = 0;
            gui->mapMouse(plat->input().mouseX, plat->input().mouseY, mx, my);
            // Hover detection: set hovered state on control under mouse
            GuiControl* hover = gui->hitTestTop(mx, my);
            if (hover) {
                hover->hovered = true;
                // Compute hovered tab index for tab-group controls
                if (hover->className == "ShellTabGroupCtrl" || hover->className == "GuiTabBookCtrl") {
                    float ax = hover->posX, ay = hover->posY;
                    for (auto* p = hover->parent; p && p != gui->getCanvas(); p = p->parent) { ax += p->posX; ay += p->posY; }
                    const float tabH = 29;
                    hover->hoveredTab = -1;
                    float maxTabW, tabSpacing;
                    GuiRenderer::tabLayoutParams(hover, maxTabW, tabSpacing);
                    bool lsT = GuiRenderer::launchStyleTabs(hover);
                    if (my >= ay && my < ay + tabH) {
                        float tabX = ax + 2;
                        for (int ti = 0; ti < (int)hover->tabs.size(); ti++) {
                            // Blank filler tabs (addTab id gaps) occupy no
                            // layout space — skip them WITHOUT consuming
                            // width, matching the render/click loops.
                            if (hover->tabs[ti].text.empty()) continue;
                            float tw = lsT ? GuiRenderer::launchTabWidth(hover, ti, maxTabW) : maxTabW;
                            if (mx >= tabX && mx < tabX + tw) { hover->hoveredTab = ti; break; }
                            tabX += tw + tabSpacing;
                        }
                    }
                } else {
                    hover->hoveredTab = -1;
                }
            }
            // Track hovered item in any open ShellLaunchMenu popup (items render
            // outside the button's extent, so hitTest can't see them)
            GuiControl* pop = gui->launchPopupAt(mx, my);
            if (pop) {
                pop->hovered = true;
                float ax = pop->posX, ay = pop->posY;
                for (auto* p = pop->parent; p && p != gui->getCanvas(); p = p->parent) { ax += p->posX; ay += p->posY; }
                float popX, popY, popW, popH, lineH;
                GuiRenderer::launchPopupGeometry(pop, ax, ay, popX, popY, popW, popH, lineH);
                int idx = (int)((my - popY - 1.0f) / lineH); // +1px top frame inset
                pop->hoveredItem = (idx >= 0 && idx < (int)pop->menuItems.size() && !pop->menuItems[idx].isSeparator) ? idx : -1;
            }
            bool pressed = plat->input().mouseButtons[1] != 0;
            static bool prevPressed = false;
            bool secondaryPressed = plat->input().mouseButtons[3] != 0;
            static bool prevSecondaryPressed = false;
            // Engine GUI classes (GuiCommanderMap, GuiCommanderTree) take the
            // canvas mouse events first.
            const auto& keys = plat->input().keysDown;
            const uint8_t modifier = (uint8_t)(((keys[SCANCODE_LSHIFT] || keys[SCANCODE_RSHIFT]) ? 0x3 : 0) |
                                               ((keys[SCANCODE_LCTRL] || keys[SCANCODE_RCTRL]) ? 0xc : 0));
            if (gui->dispatchBehaviorMouse(mx, my, pressed, secondaryPressed, modifier)) {
                if (pressed) plat->input().consumedMouse[1] = true;
                if (secondaryPressed) plat->input().consumedMouse[3] = true;
                prevPressed = pressed;
                prevSecondaryPressed = secondaryPressed;
            } else if (pressed && !prevPressed) {
                if (gui->handleInput(mx, my, true))
                    plat->input().consumedMouse[1] = true;
            } else if (pressed) {
                gui->handleDrag(mx, my);
            } else if (!pressed && prevPressed) {
                gui->handleDragRelease();
            }
            if (secondaryPressed && !prevSecondaryPressed) {
                if (gui->handleSecondaryInput(mx, my))
                    plat->input().consumedMouse[3] = true;
            } else if (secondaryPressed && !pressed) {
                gui->handleDrag(mx, my); // right-drag zooms the GuiPlayerView
            } else if (!secondaryPressed && prevSecondaryPressed && !pressed) {
                gui->handleDragRelease();
            }
            prevPressed = pressed;
            prevSecondaryPressed = secondaryPressed;
        }

        // GUI keyboard input (text fields) — skip when console is active
        if (gui && !gui->isDialogActive("ConsoleDlg")) {
            gui->handleKeyboard();
        }

        // Mouse wheel: GUI scroll (position-aware) or weapon cycle
        {
            int wheel = plat->input().mouseWheel;
            if (wheel != 0) {
                if (gui) {
                    int mx = 0, my = 0;
                    gui->mapMouse(plat->input().mouseX, plat->input().mouseY, mx, my);
                    if (gui->handleScroll(mx, my, wheel)) {
                        // Consume the wheel so nothing else also scrolls
                        plat->input().mouseWheel = 0;
                    }
                }
            }
        }

        // Game update + 3D render (if playing / test shape / shape viewer)
        const bool liveShell = LiveMovePolicy::shouldAdvanceLivePlaybackInShell(
            g->state() == Game::MenuScreen, g->isLiveClient(), g->isDemoPlaying());
        if (liveShell) g->update(dt);
        bool isPlaying = (g->state() != Game::MenuScreen || g->isTestShapeLoaded() || g->isShapeViewerActive());
        // Shell screens (credits...) push their own ActionMaps; the play loop
        // below only dispatches them in play, so run the pushed maps here.
        if (!isPlaying && scr && scr->ts()) {
            auto* ts = scr->ts();
            const auto bindings = actionBindingStore();
            std::set<std::string> pushedMaps;
            for (const auto& [binding, action] : bindings) {
                const std::string& mapName = std::get<0>(binding);
                if (mapName == "GlobalActionMap" || pushedMaps.count(mapName)) continue;
                if (auto* map = ScriptEngine::instance().findObject(mapName.c_str()))
                    if (map->internals["__pushed"].toBool()) pushedMaps.insert(mapName);
            }
            if (!pushedMaps.empty()) {
                static std::map<std::tuple<std::string, int, std::string>, bool> previousShellBindings;
                const auto& keys = plat->input().keysDown;
                const std::vector<int> pressed = plat->input().keyPressQueue;
                std::set<int> taken;
                auto isDown = [&](int scancode) {
                    return keys[scancode] || std::find(pressed.begin(), pressed.end(), scancode) != pressed.end();
                };
                for (const auto& [binding, action] : bindings) {
                    const auto& [mapName, device, keyName] = binding;
                    if (!pushedMaps.count(mapName) || (device != 0 && device != 1)) continue;
                    if (strcasecmp(keyName.c_str(), "anykey") == 0) continue;
                    const uint8_t required = bindingModifierMask(keyName);
                    const uint8_t active =
                        ((keys[SCANCODE_LSHIFT] || keys[SCANCODE_RSHIFT]) ? modifierShift : 0) |
                        ((keys[SCANCODE_LCTRL] || keys[SCANCODE_RCTRL]) ? modifierCtrl : 0) |
                        ((keys[SCANCODE_LALT] || keys[SCANCODE_RALT]) ? modifierAlt : 0);
                    std::string key = keyName;
                    const auto space = key.rfind(' ');
                    if (space != std::string::npos) key = key.substr(space + 1);
                    int scancode = -1;
                    bool down = false;
                    if (device == 0) {
                        scancode = GuiRenderer::keyNameToScancode(key);
                        if (scancode < 0 || scancode >= 512) continue;
                        down = modifiedBindingDown(isDown(scancode), required, active);
                    } else {
                        if (key.rfind("button", 0) != 0) continue;
                        const int button = atoi(key.c_str() + 6);
                        const int platformButton = button == 0 ? 1 : button == 1 ? 3 : button;
                        if (platformButton < 0 || platformButton >= 8) continue;
                        down = modifiedBindingDown(plat->input().mouseButtons[platformButton], required, active);
                    }
                    const auto id = std::make_tuple(mapName, device, keyName);
                    const bool previous = previousShellBindings[id];
                    if (down == previous) continue;
                    previousShellBindings[id] = down;
                    const std::string& command = action.isCmd ? (down ? action.cmdOn : action.cmdOff) : action.cmdOn;
                    if (command.empty()) continue;
                    if (down && device == 0) taken.insert(scancode);
                    if (action.isCmd) ts->execute(command);
                    else if (ts->hasFunction(command)) ts->callFunction(command, {VMValue(down ? 1 : 0)});
                    if (!ScriptEngine::instance().findObject(mapName.c_str()) ||
                        !ScriptEngine::instance().findObject(mapName.c_str())->internals["__pushed"].toBool())
                        break; // the command popped its own map
                }
                // "anykey": one press no specific binding took.
                int anyPressed = -1;
                for (int scancode : pressed) {
                    if (scancode == SCANCODE_LSHIFT || scancode == SCANCODE_RSHIFT || scancode == SCANCODE_LCTRL ||
                        scancode == SCANCODE_RCTRL || scancode == SCANCODE_LALT || scancode == SCANCODE_RALT) continue;
                    if (taken.count(scancode)) continue;
                    anyPressed = scancode;
                    break;
                }
                if (anyPressed >= 0) {
                    for (const auto& [binding, action] : bindings) {
                        const auto& [mapName, device, keyName] = binding;
                        if (device != 0 || strcasecmp(keyName.c_str(), "anykey") != 0 || !pushedMaps.count(mapName) ||
                            action.cmdOn.empty()) continue;
                        auto* map = ScriptEngine::instance().findObject(mapName.c_str());
                        if (!map || !map->internals["__pushed"].toBool()) continue;
                        if (action.isCmd) ts->execute(action.cmdOn);
                        else if (ts->hasFunction(action.cmdOn)) ts->callFunction(action.cmdOn, {VMValue(1)});
                    }
                }
            }
        }
        if (isPlaying) {
            if (!gui->isDialogActive("ConsoleDlg") && !g->isGamePaused()) {
                auto& keys = plat->input().keysDown;
                const auto& pressedThisFrame = plat->input().keyPressQueue;
                const auto wasPressed = [&](int scancode) {
                    return std::find(pressedThisFrame.begin(), pressedThisFrame.end(), scancode) != pressedThisFrame.end();
                };
                const uint8_t activeModifiers =
                    ((keys[SCANCODE_LSHIFT] || keys[SCANCODE_RSHIFT]) ? modifierShift : 0) |
                    ((keys[SCANCODE_LCTRL] || keys[SCANCODE_RCTRL]) ? modifierCtrl : 0) |
                    ((keys[SCANCODE_LALT] || keys[SCANCODE_RALT]) ? modifierAlt : 0);
                const auto replayOwnsKey = [&](int scancode) {
                    return g->hasReplayViewControls() && activeModifiers == 0 &&
                           !gui->activeKeyCapture() &&
                           (scancode == SCANCODE_F3 || scancode == SCANCODE_F4) &&
                           !plat->input().consumedSc[scancode];
                };
                const bool replayF3 = replayOwnsKey(SCANCODE_F3);
                const bool replayF4 = replayOwnsKey(SCANCODE_F4);
                if (replayF3 && wasPressed(SCANCODE_F3)) {
                    g->toggleTargetFinder();
                    if (g->targetFinderOpen()) {
                        plat->setRelativeMouse(false);
                        plat->showMouse(true);
                    } else if (g->state() == Game::Playing) {
                        plat->setRelativeMouse(true);
                        plat->showMouse(false);
                    }
                }
                if (replayF4 && wasPressed(SCANCODE_F4)) g->toggleReplayFirstPerson();
                // Read input
                Game::InputMove input;
                auto& mButtons = plat->input().mouseButtons;
                auto* tsInput = scr ? scr->ts() : nullptr;
                static std::map<std::tuple<std::string, int, std::string>, bool>
                    previousActionBindings;
                if (tsInput && !g->isMapperMode()) {
                    // A bound command may bind or unbind (demoPlaybackComplete
                    // unbinds the demo keys from inside the escape binding), so
                    // walk a copy of the bindings.
                    const auto bindingsSnapshot = actionBindingStore();
                    // ActionMap "anykey" bindings (the voice menu's cancel) fire for a
                    // key press no specific binding of an already-active map took.
                    std::set<std::string> mapsActiveAtStart;
                    std::set<int> keysTakenByBindings;
                    if (replayF3) keysTakenByBindings.insert(SCANCODE_F3);
                    if (replayF4) keysTakenByBindings.insert(SCANCODE_F4);
                    for (const auto& [binding, action] : bindingsSnapshot) {
                        const std::string& mapName = std::get<0>(binding);
                        if (mapName == "GlobalActionMap") { mapsActiveAtStart.insert(mapName); continue; }
                        if (tsInput->getGlobal("$globalActionMapOnly").toBool()) continue;
                        if (auto* map = ScriptEngine::instance().findObject(mapName.c_str()))
                            if (map->internals["__pushed"].toBool()) mapsActiveAtStart.insert(mapName);
                    }
                    // Which pushed map takes each key (see action_map_owner.h).
                    std::vector<ActionMapKeys> pushedMapKeys;
                    {
                        std::map<std::string, ActionMapKeys> byMap;
                        for (const auto& [binding, action] : bindingsSnapshot) {
                            const auto& [mapName, device, keyName] = binding;
                            if (device != 0 || mapName == "GlobalActionMap" || !mapsActiveAtStart.count(mapName)) continue;
                            ActionMapKeys& entry = byMap[mapName];
                            if (entry.name.empty()) {
                                entry.name = mapName;
                                if (auto* map = ScriptEngine::instance().findObject(mapName.c_str()))
                                    entry.pushSeq = map->internals["__pushSeq"].toInt();
                            }
                            if (strcasecmp(keyName.c_str(), "anykey") == 0) { entry.anyKey = true; continue; }
                            std::string key = keyName;
                            const auto space = key.rfind(' ');
                            if (space != std::string::npos) key = key.substr(space + 1);
                            const int sc = GuiRenderer::keyNameToScancode(key);
                            if (sc >= 0 && sc < 512) entry.scancodes.insert(sc);
                        }
                        for (auto& [name, entry] : byMap) pushedMapKeys.push_back(std::move(entry));
                    }
                    // A tap shorter than a frame is down and up within one event poll;
                    // keyPressQueue still has it, so a binding sees the press.
                    auto keyIsDown = [&](int scancode) {
                        return keys[scancode] || wasPressed(scancode);
                    };
                    for (const auto& [binding, action] : bindingsSnapshot) {
                        const auto& [mapName, device, keyName] = binding;
                        // ActionMap stack: the global map always, others while
                        // pushed (PlayGui pushes moveMap through updateActionMaps;
                        // LobbyGui pops it).
                        // $globalActionMapOnly (set for demo playback): only the
                        // global map handles input.
                        bool mapActive = mapName == "GlobalActionMap";
                        if (!mapActive && !tsInput->getGlobal("$globalActionMapOnly").toBool()) {
                            if (auto* map = ScriptEngine::instance().findObject(mapName.c_str()))
                                mapActive = map->internals["__pushed"].toBool();
                        }
                        // bindCmd may have only a break command (the demo's
                        // escape: "" / "stopDemoPlayback();").
                        if ((action.cmdOn.empty() && action.cmdOff.empty()) || !mapActive) continue;
                        if (device == 1 && keyName == "zaxis") {
                            const int wheel = plat->input().mouseWheel;
                            if (wheel == 0) continue;
                            const float value = applyMouseAxisBinding(wheel > 0 ? 1.0f : -1.0f,
                                (action.flags & ActionBinding::Inverted) != 0,
                                (action.flags & ActionBinding::HasScale) ? action.scaleFactor : 1.0f);
                            const int steps = mouseWheelSteps(wheel);
                            for (int step = 0; step < steps; ++step) {
                                if (!action.isCmd && tsInput->hasFunction(action.cmdOn))
                                    tsInput->callFunction(action.cmdOn, {VMValue(value)});
                                else if (action.isCmd)
                                    tsInput->execute(action.cmdOn);
                            }
                            plat->input().mouseWheel = 0;
                            continue;
                        }
                        if (device == 1 && (keyName == "xaxis" || keyName == "yaxis")) {
                            if (!plat->isRelativeMouse() || (gui && gui->isCursorOn())) continue;
                            // The axis event value is the mouse delta.
                            const float delta = keyName == "xaxis"
                                ? (float)plat->input().mouseDeltaX
                                : (float)plat->input().mouseDeltaY;
                            const float value = applyMouseAxisBinding(delta,
                                (action.flags & ActionBinding::Inverted) != 0,
                                (action.flags & ActionBinding::HasScale) ? action.scaleFactor : 1.0f);
                            if (value != 0.0f && !action.isCmd && tsInput->hasFunction(action.cmdOn))
                                tsInput->callFunction(action.cmdOn, {VMValue(value)});
                            continue;
                        }
                        int inputIndex = -1;
                        bool down = false;
                        if (device == 2) {
                            const bool enabled = Console::instance().getBoolVariable(
                                "$pref::Input::JoystickEnabled", false);
                            if (!enabled || !plat->hasJoystick()) continue;
                            const int axis = JoystickInput::axisIndex(keyName);
                            if (axis >= 0) {
                                if (plat->input().consumedJoystickAxes[axis]) continue;
                                const float value = JoystickInput::applyAxisBinding(
                                    plat->input().joystickAxes[axis],
                                    (action.flags & ActionBinding::Inverted) != 0,
                                    (action.flags & ActionBinding::HasDeadZone) != 0,
                                    action.deadZoneBegin, action.deadZoneEnd,
                                    (action.flags & ActionBinding::HasScale) != 0,
                                    action.scaleFactor);
                                if (!action.cmdOn.empty() && !action.isCmd &&
                                    tsInput->hasFunction(action.cmdOn))
                                    tsInput->callFunction(action.cmdOn, {VMValue(value)});
                                continue;
                            }
                            const int button = JoystickInput::buttonIndex(keyName);
                            if (button >= 0) {
                                if (plat->input().consumedJoystickButtons[button]) continue;
                                down = plat->input().joystickButtons[button];
                            } else {
                                if (plat->input().consumedJoystickHat) continue;
                                down = JoystickInput::povPressed(plat->input().joystickHat, keyName);
                                if (!JoystickInput::povMask(keyName)) continue;
                            }
                        } else {
                            const uint8_t requiredModifiers = bindingModifierMask(keyName);
                            if (device == 0) {
                                std::string key = keyName;
                                const auto space = key.rfind(' ');
                                if (space != std::string::npos) key = key.substr(space + 1);
                                inputIndex = GuiRenderer::keyNameToScancode(key);
                                if (inputIndex < 0 || inputIndex >= 512) continue;
                                down = modifiedBindingDown(keyIsDown(inputIndex), requiredModifiers,
                                                           activeModifiers);
                            } else if (device == 1) {
                                std::string key = keyName;
                                const auto space = key.rfind(' ');
                                if (space != std::string::npos) key = key.substr(space + 1);
                                if (key.rfind("button", 0) != 0) continue;
                                const int button = atoi(key.c_str() + 6);
                                // SDL button numbering uses 1 for left and 3 for right.
                                inputIndex = 512 + button;
                                const int platformButton = button == 0 ? 1 : button == 1 ? 3 : button;
                                if (platformButton < 0 || platformButton >= (int)sizeof(plat->input().mouseButtons)) continue;
                                down = modifiedBindingDown(
                                    plat->isRelativeMouse() && !(gui && gui->isCursorOn()) &&
                                        plat->input().mouseButtons[platformButton], requiredModifiers,
                                    activeModifiers);
                            } else {
                                continue;
                            }
                        }
                        const auto bindingId = std::make_tuple(mapName, device, keyName);
                        const bool previous = previousActionBindings[bindingId];
                        if (down == previous) continue;
                        previousActionBindings[bindingId] = down;
                        // Keep the stock bindings installed; just give replay
                        // view controls priority while a local .rec is active.
                        if (device == 0 && ((replayF3 && inputIndex == SCANCODE_F3) ||
                                            (replayF4 && inputIndex == SCANCODE_F4))) continue;
                        // A map nearer the top of the stack took this key.
                        if (device == 0 && inputIndex >= 0 && mapName != "GlobalActionMap") {
                            const std::string owner = actionMapKeyOwner(pushedMapKeys, inputIndex);
                            if (!owner.empty() && owner != mapName) continue;
                        }
                        const std::string& command = action.isCmd
                            ? (down ? action.cmdOn : action.cmdOff)
                            : action.cmdOn;
                        if (command.empty()) continue;
                        if (down && device == 0 && inputIndex >= 0) keysTakenByBindings.insert(inputIndex);
                        if (command == "nextWeapon" || command == "prevWeapon") {
                            if (down && LiveMovePolicy::shouldMutateLocalWeaponState(
                                    g->isLiveClient())) {
                                g->player().weaponCycle(command == "nextWeapon" ? 1 : -1);
                            } else if (down && tsInput->hasFunction(command)) {
                                // The stock binding sends weapon cycling to the
                                // server; do not cycle Torch's unused local
                                // Player while viewing a live client.
                                tsInput->callFunction(command, {VMValue(1)});
                            }
                            continue;
                        }
                        // The live client's moves come from the scripts' $mv*
                        // variables; Torch's own sim reads the keys itself.
                        if (!g->isLiveClient() &&
                            (command == "moveforward" || command == "movebackward" ||
                             command == "moveleft" || command == "moveright" ||
                             command == "jump" || command == "jet"))
                            continue;
                        if (action.isCmd)
                            tsInput->execute(command);
                        else if (tsInput->hasFunction(command))
                            tsInput->callFunction(command, {VMValue(down ? 1 : 0)});
                        // A command that left play (escape: stopDemoPlayback)
                        // ends this frame's game input.
                        if (g->state() == Game::MenuScreen) break;
                    }
                    // Some live boot paths don't load the stock moveMap.
                    // Supply only the missing default, never replace a user binding.
                    if ((g->canStartNativeRecording() || g->isNativeRecording()) &&
                        !activeModifiers && !gui->activeKeyCapture()) {
                        if (wasPressed(SCANCODE_F3) && !plat->input().consumedSc[SCANCODE_F3] &&
                                !keysTakenByBindings.count(SCANCODE_F3) &&
                                !g->isNativeRecording()) {
                            char path[64];
                            for (int i = 0; i < 1000; ++i) {
                                snprintf(path, sizeof(path), "recordings/demo%03d.rec", i);
                                if (filesys->fileExists(path)) continue;
                                // As the stock beginDemoRecord: the client state first.
                                if (tsInput->isFunction("saveDemoSettings"))
                                    tsInput->callFunction("saveDemoSettings", {});
                                tsInput->callFunction("startRecord", {VMValue(path)});
                                break;
                            }
                            keysTakenByBindings.insert(SCANCODE_F3);
                        }
                        if (wasPressed(SCANCODE_F4) && !plat->input().consumedSc[SCANCODE_F4] &&
                                !keysTakenByBindings.count(SCANCODE_F4) &&
                                g->isNativeRecording()) {
                            tsInput->callFunction("stopRecord", {});
                            keysTakenByBindings.insert(SCANCODE_F4);
                        }
                    }
                    // "anykey": one cancel per frame with an untaken, non-modifier press.
                    if (g->state() != Game::MenuScreen) {
                        int anyPressed = -1;
                        for (int scancode : pressedThisFrame) {
                            if (scancode == SCANCODE_LSHIFT || scancode == SCANCODE_RSHIFT ||
                                scancode == SCANCODE_LCTRL || scancode == SCANCODE_RCTRL ||
                                scancode == SCANCODE_LALT || scancode == SCANCODE_RALT) continue;
                            if (keysTakenByBindings.count(scancode)) continue;
                            anyPressed = scancode;
                            break;
                        }
                        if (anyPressed >= 0) {
                            for (const auto& [binding, action] : bindingsSnapshot) {
                                const auto& [mapName, device, keyName] = binding;
                                if (device != 0 || strcasecmp(keyName.c_str(), "anykey") != 0 ||
                                    !mapsActiveAtStart.count(mapName) || action.cmdOn.empty()) continue;
                                if (action.isCmd) tsInput->execute(action.cmdOn);
                                else if (tsInput->hasFunction(action.cmdOn))
                                    tsInput->callFunction(action.cmdOn, {VMValue(1)});
                            }
                        }
                    }
                }
                const bool scriptInput = false;
                auto boundKeyDown = [&](const char* action) {
                    const int scancode = s_bindings[action];
                    return scancode >= 0 && scancode < (int)(sizeof(keys) / sizeof(keys[0])) && keys[scancode] != 0;
                };
                if (scriptInput) {
                    input.forward = tsInput->getGlobal("$mvForwardAction").toBool();
                    input.backward = tsInput->getGlobal("$mvBackwardAction").toBool();
                    input.left = tsInput->getGlobal("$mvLeftAction").toBool();
                    input.right = tsInput->getGlobal("$mvRightAction").toBool();
                    input.jump = (tsInput->getGlobal("$mvTriggerCount2").toInt() & 1) != 0;
                    input.jet = (tsInput->getGlobal("$mvTriggerCount3").toInt() & 1) != 0;
                } else {
                    input.forward = boundKeyDown("forward");
                    input.backward = boundKeyDown("backward");
                    input.left = boundKeyDown("left");
                    input.right = boundKeyDown("right");
                    input.jump = boundKeyDown("jump");
                    input.jet = boundKeyDown("jet");
                }
                input.freeCam = boundKeyDown("f1");
                if (scriptInput) {
                    input.fire = (tsInput->getGlobal("$mvTriggerCount0").toInt() & 1) != 0;
                    input.altFire = (tsInput->getGlobal("$mvTriggerCount1").toInt() & 1) != 0;
                } else {
                    // Mouse buttons drive the player only while the mouse is captured for
                    // play. With the cursor up (lobby, vote and team menus, target finder)
                    // a click belongs to the GUI and must not also fire the weapon.
                    const bool mouseForGame = plat->isRelativeMouse() && !(gui && gui->isCursorOn());
                    auto boundActionDown = [&](const char* action) {
                        const int binding = s_bindings[action];
                        if (binding >= 0 && binding < (int)(sizeof(keys) / sizeof(keys[0])))
                            return keys[binding] != 0;
                        const int button = -binding;
                        return mouseForGame && binding < 0 && button > 0 &&
                               button < (int)(sizeof(mButtons) / sizeof(mButtons[0])) &&
                               mButtons[button] != 0;
                    };
                    input.fire = boundActionDown("fire") || (mouseForGame && mButtons[1]);
                    input.altFire = boundActionDown("altfire") || (mouseForGame && mButtons[3]);
                }
                input.reload = boundKeyDown("reload");
                const bool demoPlayback = g->isDemoPlaying() && !g->isLiveClient();
                input.demoPause = demoPlayback && keys[SCANCODE_P] != 0;
                input.demoStepFrame = demoPlayback && keys[SCANCODE_PERIOD] != 0;
                input.demoShowEvents = demoPlayback && keys[SCANCODE_E] != 0;
                if (scriptInput) {
                    input.lookDelta = {
                        tsInput->getGlobal("$mvPitch").toFloat(),
                        tsInput->getGlobal("$mvYaw").toFloat(), 0};
                    tsInput->setGlobal("$mvPitch", VMValue(0.0f));
                    tsInput->setGlobal("$mvYaw", VMValue(0.0f));
                } else {
                    // Player yaw is positive from +Y forward toward +X right.
                    if (plat->isRelativeMouse() && !(gui && gui->isCursorOn()))
                        input.lookDelta = {
                            (float)plat->input().mouseDeltaY * 0.002f,
                            LiveMovePolicy::yawDeltaFromMouseX(
                                (float)plat->input().mouseDeltaX), 0};
                }
                static int lastNumKey = 0;
                for (int nk = 0; nk < 10; nk++) {
                    const int scancode = nk == 9 ? 39 : 30 + nk; // 1..9,0
                    if (keys[scancode]) {
                        if (lastNumKey != nk + 1) {
                            if (g->isMapperMode())
                                g->selectMapperObserverCamera(nk + 1);
                            else if (!scriptInput && !g->isMapperMode() &&
                                     LiveMovePolicy::shouldMutateLocalWeaponState(
                                         g->isLiveClient()))
                                g->player().selectWeapon(nk);
                            lastNumKey = nk + 1;
                        }
                        break;
                    }
                    if (lastNumKey) {
                        const int previousScancode = lastNumKey == 10 ? 39 : 29 + lastNumKey;
                        if (!keys[previousScancode]) lastNumKey = 0;
                    }
                }
                static bool wasInMenu = true;
                if (g->state() == Game::Playing && wasInMenu) { plat->setRelativeMouse(true); plat->showMouse(false); wasInMenu = false; }
                if (g->state() != Game::Playing) wasInMenu = true;
                if (!g->targetFinderOpen()) g->applyInput(input);
                else g->applyInput(Game::InputMove{});
            }
            {
                static double lastTiming = 0;
                double t0 = Timer::now();
                tickCameraTour(*g);
                g->update(dt);
                double t1 = Timer::now();
                g->render(dt);  // 3D render with own beginFrame/endFrame
                // ReShade uses GL operations the browser cannot replay. Skip
                // only the recorded frames, without changing the user's setting.
                PostFx::Runtime::instance().render(plat->drawableWidth(), plat->drawableHeight(), dt,
                                                   GLS::Stream::get().recordingFrame());
                if (FrameTelemetry::get().enabled()) {
                    auto& telemetry = FrameTelemetry::get();
                    telemetry.stage(FrameTelemetry::Update, (t1 - t0) * 1000.0);
                    telemetry.stage(FrameTelemetry::Render, (Timer::now() - t1) * 1000.0);
                    if (g->isLiveClient())
                        telemetry.playheadLag((double)(g->getDemoTotalTime() - g->getDemoTime()) * 1000.0);
                    if (g->isDemoPlaying()) telemetry.view(g->getDemoTime(), g->telemetryViewYaw());
                }
                const bool cursorOn = gui && gui->isCursorOn();
                if (LiveMovePolicy::shouldCaptureMouse(
                        g->state() == Game::Playing, g->targetFinderOpen(), cursorOn)) {
                    plat->setRelativeMouse(true);
                    plat->showMouse(false);
                } else if (g->state() == Game::Playing && cursorOn) {
                    plat->setRelativeMouse(false);
                    plat->showMouse(true);
                }
                // Shape preview: capture the test shape to a PNG (once)
                {
                    static bool shapePreviewSaved = false;
                    if (g->isTestShapeLoaded() && !shapePreviewSaved) {
                        const std::string outputDir = Console::instance().getStringVariable("outputDir", "");
                        std::string path;
                        if (TorchPath::safeOutputPath(outputDir.c_str(), "shape_preview.png", path) &&
                            ren->screenshot(path.c_str()))
                            Console::instance().printf(LogLevel::Info, "Shape preview saved: %s", path.c_str());
                        else Console::instance().printf(LogLevel::Error, "Shape preview failed");
                        shapePreviewSaved = true;
                    }
                }
                double t2 = Timer::now();
                (void)t0;
                (void)t2;
                if (t1 - lastTiming >= 5.0) {
                    lastTiming = t1;
                    //Console::instance().printf(LogLevel::Debug, "TIMING: update=%.1fms render=%.1fms total=%.1fms", (t1-t0)*1000, (t2-t1)*1000, (t2-t0)*1000);
                }
            }
            // Preview mode
            if (!previewMap.empty() && !previewDone) {
                static int previewWarmupFrames = 0;
                if (++previewWarmupFrames < 4) continue;
                std::string safeName = previewMap;
                for (char& c : safeName) {
                    if (!std::isalnum((unsigned char)c) && c != '_' && c != '-') c = '_';
                }
                const std::string outputDir = Console::instance().getStringVariable("outputDir", "");
                std::string path;
                const std::string fileName = "preview_" + safeName + ".png";
                if (!TorchPath::safeOutputPath(outputDir.c_str(), fileName.c_str(), path)) {
                    Console::instance().printf(LogLevel::Error, "Unsafe preview path: %s", fileName.c_str());
                } else if (ren->screenshot(path.c_str())) {
                    Console::instance().printf(LogLevel::Info, "Preview saved: %s", path.c_str());
                } else {
                    Console::instance().printf(LogLevel::Error, "Preview screenshot failed");
                }
                previewDone = true; quit();
            }
        }

        // Special 3D modes draw their own frame.
        if (g->isTestShapeLoaded() || g->isShapeViewerActive() || mapperStage == 3) {
            // Auto-screenshot on first frame in mapper mode
            static bool mapperScreenshotTaken = false;
             if (mapperMode && !mapperScreenshotTaken) {
                 const std::string outputDir = Console::instance().getStringVariable("outputDir", "");
                 std::string path;
                 if (!TorchPath::safeOutputPath(outputDir.c_str(), "torch_mapper.png", path)) {
                     Console::instance().printf(LogLevel::Error, "Unsafe mapper screenshot path");
                     mapperScreenshotTaken = true;
                     continue;
                 }
                // Build metadata string for reproducibility
                char meta[1024];
                auto& cam = ren->cameraPos;
                auto& camTarget = ren->cameraTarget;
                auto* tb = g->world().terrain();
                const char* missionName = mapperMap.c_str();
                if (tb && tb->loaded) {
                    snprintf(meta, sizeof(meta),
                        "TORCH_CAM=%.1f,%.1f,%.1f,%.1f,%.1f,%.1f;MISSION=%s;TEXCOORD=%.1f,%.1f,%.1f;SIZE=%.0f;SQ=%f",
                        (float)cam.x, (float)cam.y, (float)cam.z,
                        (float)camTarget.x, (float)camTarget.y, (float)camTarget.z,
                        missionName,
                        (float)tb->worldOffset.x, (float)tb->worldOffset.z, (float)tb->worldOffset.y,
                        (float)(tb->size * tb->squareSize), (float)tb->squareSize);
                } else {
                    snprintf(meta, sizeof(meta),
                        "TORCH_CAM=%.1f,%.1f,%.1f,%.1f,%.1f,%.1f;MISSION=%s",
                        (float)cam.x, (float)cam.y, (float)cam.z,
                        (float)camTarget.x, (float)camTarget.y, (float)camTarget.z,
                        missionName);
                }
                 if (ren->screenshot(path.c_str(), meta)) Console::instance().printf(LogLevel::Info, "Mapper screenshot saved: %s", path.c_str());
                mapperScreenshotTaken = true;
            }
            // F12: manual snapshot of current camera position
            {
                static bool prevF12 = false;
                bool f12Down = plat->input().keysDown[SCANCODE_F12];
                if (f12Down && !prevF12) {
                    const std::string outputDir = Console::instance().getStringVariable("outputDir", "");
                    std::string snapPath;
                    const bool safePath = TorchPath::safeOutputPath(outputDir.c_str(), "snapshot.png", snapPath);
                    char meta[1024];
                    auto& cam = ren->cameraPos;
                    auto& camTarget = ren->cameraTarget;
                    auto* tb = g->world().terrain();
                    const char* missionName = mapperMap.c_str();
                    if (tb && tb->loaded) {
                        snprintf(meta, sizeof(meta),
                            "TORCH_CAM=%.1f,%.1f,%.1f,%.1f,%.1f,%.1f;MISSION=%s;TEXCOORD=%.1f,%.1f,%.1f;SIZE=%.0f;SQ=%f",
                            (float)cam.x, (float)cam.y, (float)cam.z,
                            (float)camTarget.x, (float)camTarget.y, (float)camTarget.z,
                            missionName,
                            (float)tb->worldOffset.x, (float)tb->worldOffset.z, (float)tb->worldOffset.y,
                            (float)(tb->size * tb->squareSize), (float)tb->squareSize);
                    } else {
                        snprintf(meta, sizeof(meta),
                            "TORCH_CAM=%.1f,%.1f,%.1f,%.1f,%.1f,%.1f;MISSION=%s",
                            (float)cam.x, (float)cam.y, (float)cam.z,
                            (float)camTarget.x, (float)camTarget.y, (float)camTarget.z,
                            missionName);
                    }
                    if (safePath && ren->screenshot(snapPath.c_str(), meta)) {
                        Console::instance().printf(LogLevel::Info, "Snapshot saved: %s", snapPath.c_str());
                        std::error_code ec;
                        const auto abs = std::filesystem::absolute(snapPath, ec);
                        plat->setClipboardText(ec ? snapPath : abs.string());
                    }
                    else
                        Console::instance().printf(LogLevel::Error, "Snapshot failed: %s", snapPath);
                }
                prevF12 = f12Down;
            }
            ren->flushQueuedScreenshots(); plat->swapBuffers();
            continue;
        }

        // Gameplay owns the 3D frame and PlayGui HUD.
        if (isPlaying) {
            g->menu().setActive(false);
            if (gui) gui->render();
            ren->flushQueuedScreenshots(); plat->swapBuffers();
            continue;
        }

        // ─── Shell frame ───────────────────────────────────────────────────
        plat->setRelativeMouse(false);
        plat->showMouse(true);
        {
            auto& r = *ren;
            int w = (int)plat->width(), h = (int)plat->height();
            bool menuState = !isPlaying;

            if (menuState) r.beginFrame({0.05f, 0.05f, 0.08f, 1.0f});

            // Ortho projection for 2D rendering
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_CULL_FACE);
            glEnable(GL_BLEND);
            {
                MatrixF ortho;
                ortho.identity();
                ortho.m[0][0] = 2.0f / w;
                ortho.m[1][1] = -2.0f / h;
                ortho.m[0][3] = -1.0f;
                ortho.m[1][3] = 1.0f;
                r.setProjection(ortho);
                r.setView(MatrixF{});
                ren->setViewport(0, 0, w, h);
            }

            // Canvas background image (if specified)
            if (!canvasBgPath.empty()) {
                static uint32_t bgTex = 0;
                static int bgW = 0, bgH = 0;
                if (!bgTex) {
                    auto* tex = ren->loadTexture(canvasBgPath.c_str());
                    if (tex) { bgTex = tex->id; bgW = tex->width; bgH = tex->height; }
                }
                if (bgTex) {
                    ren->setViewport(0, 0, w, h);
                    float sx = 640.0f / bgW, sy = 480.0f / bgH;
                    float s = std::min(sx, sy);
                    float dw = bgW * s, dh = bgH * s;
                    float dx = (640 - dw) * 0.5f, dy = (480 - dh) * 0.5f;
                    r.drawTexturedRectUV({dx, dy, 0}, {dx + dw, dy + dh, 0}, bgTex, 0, 0, 1, 1);
                }
            }
            // GUI canvas: the shell renders at native resolution across the
            // whole window (anchors place bottom dialogs like the toolbar).
            // Drawn AFTER the dev panel (below) so the shell stays top-most.
            ren->setViewport(0, 0, w, h);

            // Ensure proper GL state for 2D rendering (GUI may have changed it)
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_CULL_FACE);
            glEnable(GL_BLEND);

            // Preview image in bottom-right corner
            if (!previewImgPath.empty()) {
                static uint32_t previewTex = 0;
                static int pW = 0, pH = 0;
                if (!previewTex) {
                    auto* tex = ren->loadTexture(previewImgPath.c_str());
                    if (tex) { previewTex = tex->id; pW = tex->width; pH = tex->height; }
                }
                if (previewTex) {
                    int maxW = w / 4, maxH = h / 4;
                    if (maxW < 100) maxW = 100;
                    if (maxH < 100) maxH = 100;
                    int dW = pW, dH = pH;
                    if (dW > maxW) { dH = dH * maxW / dW; dW = maxW; }
                    if (dH > maxH) { dW = dW * maxH / dH; dH = maxH; }
                    int rx = w - dW - 6, ry = h - dH - 6;
                    r.drawRectFill({(float)(rx - 2), (float)(ry - 2)}, {(float)(rx + dW + 2), (float)(ry + dH + 2)}, {0.2f, 0.2f, 0.2f, 0.8f});
                    r.drawTexturedRectUV({(float)rx, (float)ry}, {(float)(rx + dW), (float)(ry + dH)}, previewTex, 0, 0, 1, 1);
                }
            }

            // Shell GUI on top of everything in this pass (dev panel, panels)
            ren->setViewport(0, 0, w, h);
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_CULL_FACE);
            glEnable(GL_BLEND);
            if (menuState && gui && gui->getCanvas() && !g->isShapeViewerActive()) gui->render();

            if (menuState) r.endFrame();
        }


        // TORCH overlay + minimap
        ren->setViewport(0, 0, plat->width(), plat->height());
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glEnable(GL_BLEND);
        if (showMinimap && g->isDemoPlaying()) renderMinimap();

        ren->flushQueuedScreenshots(); plat->swapBuffers();
    }
}

void Engine::shutdown() {
    Vision::Service::instance().shutdown();
    netInterfaceShutdown();
    won::WonRuntime::instance().shutdown();
    if (!plat && !filesys && !ren && !aud && !scr && !net && !g && !gui && !tim)
        return;
    Console::instance().printf(LogLevel::Info, "Shutting down...");
    if (FrameTelemetry::get().sampleCount() > 0) {
        auto& telemetry = FrameTelemetry::get();
        const std::string text = telemetry.summary();
        for (size_t start = 0; start < text.size();) {
            size_t end = text.find('\n', start);
            if (end == std::string::npos) end = text.size();
            Console::instance().printf(LogLevel::Info, "%s", text.substr(start, end - start).c_str());
            start = end + 1;
        }
        if (!telemetry.path().empty() && telemetry.writeCsv(telemetry.path()))
            Console::instance().printf(LogLevel::Info, "Frame timing written: %s", telemetry.path().c_str());
    }

    // main.cc: the script onExit() runs as the game exits (console_end.cs
    // exports prefs there). Only when the init script loaded them.
    if (scr && scr->ts() && clientPrefsExportAllowed() && scr->ts()->isFunction("onExit"))
        scr->ts()->callFunction("onExit", {});

    // GUI callbacks need the script VM and platform while they sleep. Tear the
    // stack down before either subsystem is destroyed, then release the GUI.
    if (gui) {
        gui->clearDialogs();
        delete gui;
        gui = nullptr;
    }
    if (g) g->shutdown();
    if (net) net->shutdown();
    if (scr) scr->shutdown();
#ifndef TORCH_DEDICATED
    if (aud) aud->shutdown();
    if (ren) ren->shutdown();
#endif
    if (filesys) filesys->shutdown();
#ifndef TORCH_DEDICATED
    if (plat) plat->shutdown();
#endif

    delete g; g = nullptr;
    delete net; net = nullptr;
    delete scr; scr = nullptr;
    delete aud; aud = nullptr;
    delete ren; ren = nullptr;
    delete filesys; filesys = nullptr;
    delete plat; plat = nullptr;
    delete tim; tim = nullptr;

    Console::instance().printf(LogLevel::Info, "Goodbye");

    if (lockFd >= 0) { close(lockFd); unlink(s_lockPath); lockFd = -1; }
}

void Engine::renderMinimap() {
    const auto& path = g->getDemoPath();
    if (path.empty()) return;

    // Compute bounds of all path points (x,z)
    float minX = path[0].x, maxX = path[0].x;
    float minZ = path[0].z, maxZ = path[0].z;
    for (auto& p : path) {
        if (p.x < minX) minX = p.x;
        if (p.x > maxX) maxX = p.x;
        if (p.z < minZ) minZ = p.z;
        if (p.z > maxZ) maxZ = p.z;
    }
    float rangeX = maxX - minX;
    float rangeZ = maxZ - minZ;
    if (rangeX < 1.0f) rangeX = 1.0f;
    if (rangeZ < 1.0f) rangeZ = 1.0f;

    auto w = (float)plat->width();
    auto h = (float)plat->height();
    float mapSize = 200.0f;
    float margin = 16.0f;
    float ox = w - mapSize - margin; // right edge
    float oy = h - mapSize - margin; // bottom edge

    // Build orthographic projection mapping minimap area to NDC
    MatrixF ortho;
    ortho.identity();
    ortho.m[0][0] = 2.0f / mapSize;
    ortho.m[1][1] = -2.0f / mapSize; // flip Y so top = north
    ortho.m[0][3] = -1.0f - (2.0f * ox / mapSize);
    ortho.m[1][3] = 1.0f + (2.0f * oy / mapSize);

    // Background: dark rectangle (draw as 2 triangles via line shader approximation)
    auto* ls = ShaderManager::getLineShader();
    if (!ls) return;
    ls->bind();
    ls->setUniform("uProjection", ortho);
    MatrixF id; id.identity();
    ls->setUniform("uView", id);

    // Draw border rectangle using lines
    {
        ls->setUniform("uColor", Point3F{0.3f, 0.3f, 0.4f});
        std::vector<Point3F> border = {
            {ox, oy, 0}, {ox + mapSize, oy, 0}, {ox + mapSize, oy + mapSize, 0},
            {ox, oy + mapSize, 0}, {ox, oy, 0}
        };
        size_t bc = border.size();
        std::vector<float> verts(bc * 3);
        for (size_t i = 0; i < bc; i++) { verts[i*3] = border[i].x; verts[i*3+1] = border[i].y; verts[i*3+2] = 0; }
        uint32_t vao, vbo;
        glGenVertexArrays(1, &vao); glGenBuffers(1, &vbo);
        glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, verts.size()*sizeof(float), verts.data(), GL_STATIC_DRAW);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3*sizeof(float), 0);
        glEnableVertexAttribArray(0);
        glDrawArrays(GL_LINE_STRIP, 0, (GLsizei)bc);
        glDeleteVertexArrays(1, &vao); glDeleteBuffers(1, &vbo);
    }

    // Draw path trail in green
    if (path.size() > 1) {
        ls->setUniform("uColor", Point3F{0.2f, 0.8f, 0.2f});
        size_t pc = path.size();
        // Subsample to avoid too many verts
        int step = (int)(pc / 4000) + 1;
        std::vector<float> verts;
        verts.reserve((pc / step + 1) * 3);
        for (size_t i = 0; i < pc; i += step) {
            float nx = ox + (path[i].x - minX) / rangeX * mapSize;
            float ny = oy + (path[i].z - minZ) / rangeZ * mapSize;
            verts.push_back(nx); verts.push_back(ny); verts.push_back(0);
        }
        uint32_t vao, vbo;
        glGenVertexArrays(1, &vao); glGenBuffers(1, &vbo);
        glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, verts.size()*sizeof(float), verts.data(), GL_STATIC_DRAW);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3*sizeof(float), 0);
        glEnableVertexAttribArray(0);
        glDrawArrays(GL_LINE_STRIP, 0, (GLsizei)(verts.size() / 3));
        glDeleteVertexArrays(1, &vao); glDeleteBuffers(1, &vbo);
    }

    // Current position marker (red cross)
    if (g->demoHasPosition() && !path.empty()) {
        auto& last = path.back();
        float cx = ox + (last.x - minX) / rangeX * mapSize;
        float cy = oy + (last.z - minZ) / rangeZ * mapSize;
        float ms = 4;
        ls->setUniform("uColor", Point3F{1.0f, 0.2f, 0.2f});
        std::vector<Point3F> cross = {
            {cx - ms, cy, 0}, {cx + ms, cy, 0},
            {cx, cy - ms, 0}, {cx, cy + ms, 0}
        };
        std::vector<float> verts(cross.size() * 3);
        for (size_t i = 0; i < cross.size(); i++) { verts[i*3] = cross[i].x; verts[i*3+1] = cross[i].y; verts[i*3+2] = 0; }
        uint32_t vao, vbo;
        glGenVertexArrays(1, &vao); glGenBuffers(1, &vbo);
        glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, verts.size()*sizeof(float), verts.data(), GL_STATIC_DRAW);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3*sizeof(float), 0);
        glEnableVertexAttribArray(0);
        glDrawArrays(GL_LINES, 0, (GLsizei)(verts.size() / 3));
        glDeleteVertexArrays(1, &vao); glDeleteBuffers(1, &vbo);
    }
}

bool Engine::isRunning() const { return running; }
