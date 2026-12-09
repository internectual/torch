#include "vision/vision_service.h"

#include "core/console.h"
#include "core/engine.h"
#include "core/hook_options.h"
#include "fs/file_system.h"
#include "game/demo.h"
#include "game/game.h"
#include "game/mission_discovery.h"
#include "game/mission_parser.h"
#include "game/observer_parity.h"
#include "vision/gl_stream.h"
#include "vision/vision_json.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#include <unistd.h>

#ifndef TORCH_SOURCE_DIR
#define TORCH_SOURCE_DIR ""
#endif

namespace Vision {

namespace {

constexpr double kPiService = 3.14159265358979323846;

double unixNow() {
    using namespace std::chrono;
    return duration_cast<duration<double>>(system_clock::now().time_since_epoch()).count();
}

// Fields of the page's flat input messages ({"t":"key","sc":4,"down":1}). The page is
// the only author, but anything on the socket may be hostile: no allocation by
// claimed length, every read bounded.
bool jsonField(const std::string& m, const char* name, std::string& out) {
    const std::string key = std::string("\"") + name + "\":";
    const size_t at = m.find(key);
    if (at == std::string::npos) return false;
    size_t i = at + key.size();
    if (i >= m.size()) return false;
    if (m[i] == '"') {
        const size_t end = m.find('"', i + 1);
        if (end == std::string::npos) return false;
        out = m.substr(i + 1, end - i - 1);
        return true;
    }
    size_t j = i;
    while (j < m.size() && (std::isdigit((unsigned char)m[j]) || m[j] == '-' || m[j] == '.' || m[j] == 'e' || m[j] == 'E' || m[j] == '+')) ++j;
    if (j == i) return false;
    out = m.substr(i, j - i);
    return true;
}
double jsonNum(const std::string& m, const char* name, double fallback = 0) {
    std::string v;
    return jsonField(m, name, v) ? atof(v.c_str()) : fallback;
}

std::string lower(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// "missions/Katabatic.mis" -> "Katabatic".
std::string missionBase(const std::string& path) {
    std::string name = path;
    for (auto& c : name) if (c == '\\') c = '/';
    if (auto slash = name.rfind('/'); slash != std::string::npos) name = name.substr(slash + 1);
    if (auto dot = name.rfind('.'); dot != std::string::npos) name = name.substr(0, dot);
    while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.pop_back();
    return name;
}

bool hasIndex(const std::filesystem::path& dir) {
    std::error_code ec;
    return std::filesystem::exists(dir / "index.html", ec);
}

std::string exeDir() {
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return ".";
    buf[n] = 0;
    return std::filesystem::path(buf).parent_path().string();
}

// A ghost's team: the roster's, else the ghost's own, else its sensor group.
int teamFor(const GhostEntry& g) {
    if (g.teamId > 0) return g.teamId;
    if (g.sensorGroup > 0) return g.sensorGroup;
    return 0;
}

std::string objectKind(const GhostEntry& g) {
    const std::string cls = lower(g.className);
    const std::string text = lower(g.targetType + " " + g.shapeName);
    if (cls == "turret") return "turret";
    if (cls == "beaconobject") return "beacon";
    if (cls == "forcefieldbare") return "forcefield";
    if (cls == "staticshape" || cls == "shapebase") {
        if (text.find("generator") != std::string::npos) return "generator";
        if (text.find("station") != std::string::npos || text.find("inventory") != std::string::npos) return "station";
        if (text.find("sensor") != std::string::npos) return "sensor";
        if (text.find("turret") != std::string::npos) return "turret";
    }
    if (cls == "item" && text.find("mine") != std::string::npos) return "mine";
    return "";
}

void yawFromQuat(const Vec4& q, double& yaw) {
    // Torque player rotations are about Z. Measured against the velocity of fast
    // runners in recordings (TORCH_VISION_TRACE), the page's yaw (0 faces +Y,
    // positive toward +X) is the quaternion's rotation about Z with its sign.
    const double fx = 2.0 * (q.x * q.y - q.w * q.z);
    const double fy = 1.0 - 2.0 * (q.x * q.x + q.z * q.z);
    yaw = -std::atan2(fx, fy);
}

} // namespace

Service& Service::instance() {
    static Service s;
    return s;
}

static std::string encodePlayToken(const std::string& input) {
    const char hex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : input) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

Service::Service() = default;
Service::~Service() { stopHost(); }

bool Service::enabled() const { return HookOptions::instance().getBool("vision.enable"); }

std::string Service::view() const {
    std::string v = lower(HookOptions::instance().get("vision.view"));
    return v == "canvas" ? v : "off";
}

void Service::setEnabled(bool on) { HookOptions::instance().set("vision.enable", on ? "1" : "0"); }
void Service::setView(const std::string& v) { HookOptions::instance().set("vision.view", v); }

std::string Service::playMode() const {
    const std::string v = lower(HookOptions::instance().get("vision.play"));
    return v == "off" || v == "control" ? v : "view";
}
std::string Service::playUrl(bool control) const {
    if (!running()) return "";
    std::string u = "http://127.0.0.1:" + std::to_string(host->port()) + "/play.html";
    if (control) u += "?control=1";
    if (!activeToken.empty()) u += (control ? "&token=" : "?token=") + encodePlayToken(activeToken);
    return u;
}
size_t Service::playClients() const {
    std::lock_guard<std::mutex> lock(playMutex);
    return playIds.size();
}

void Service::handlePlayInput(uint64_t id, const std::string& m) {
    std::lock_guard<std::mutex> lock(playMutex);
    if (!playIds.count(id)) return;
    std::string t;
    if (!jsonField(m, "t", t)) return;
    if (t == "renderAck") {
        const double packets = jsonNum(m, "n", -1);
        if (packets >= 0 && packets <= 9007199254740991.0 && packets == std::floor(packets))
            GLS::Stream::get().acknowledge(id, static_cast<uint64_t>(packets));
        return;
    }
    if (controller != id || !Engine::instance().hasPlatform()) return;
    Platform::RemoteInput in;
    if (t == "key") {
        in.kind = Platform::RemoteInput::Key;
        const double code = jsonNum(m, "sc");
        // Native-only shortcuts: SDL PrintScreen (70) and Pause (72).
        if (!(code >= 1 && code < 512) || code != std::floor(code) || code == SCANCODE_GRAVE || code == 70 || code == SCANCODE_PAUSE) return;
        in.code = (int)code;
        in.down = jsonNum(m, "down") != 0;
    } else if (t == "mb") {
        in.kind = Platform::RemoteInput::Button;
        const double button = jsonNum(m, "b");
        if (!(button >= 1 && button < 8) || button != std::floor(button)) return;
        in.code = (int)button;
        in.down = jsonNum(m, "down") != 0;
    } else if (t == "mm") {
        in.kind = Platform::RemoteInput::Motion;
        std::string v;
        if (jsonField(m, "fx", v)) { in.hasPosition = true; in.fx = atof(v.c_str()); in.fy = jsonNum(m, "fy"); }
        in.dx = std::clamp(jsonNum(m, "dx"), -4000.0, 4000.0);
        in.dy = std::clamp(jsonNum(m, "dy"), -4000.0, 4000.0);
    } else if (t == "wheel") {
        in.kind = Platform::RemoteInput::Wheel;
        in.dy = std::clamp(jsonNum(m, "dy"), -100.0, 100.0);
    } else if (t == "release") {
        Engine::instance().platform().releaseRemoteInput();
        return;
    } else if (t == "text") {
        in.kind = Platform::RemoteInput::Text;
        std::string s;
        if (!jsonField(m, "s", s) || s.size() > 64) return;
        for (char c : s) if ((unsigned char)c >= 0x20 && (unsigned char)c < 0x7f) in.text += c;
        if (in.text.empty()) return;
    } else {
        return;
    }
    Engine::instance().platform().injectRemoteInput(in);
}

// What the page needs to behave like the game's own window: whether the game has
// captured the pointer (mouse-look), and the canvas size.
void Service::sendPlayState(bool force) {
    if (!host || !Engine::instance().hasPlatform()) return;
    auto& plat = Engine::instance().platform();
    char buf[200];
    snprintf(buf, sizeof buf, "{\"t\":\"state\",\"relative\":%d,\"cursor\":%d,\"w\":%d,\"h\":%d,",
             plat.relativeMouseWanted() ? 1 : 0, plat.mouseVisibleWanted() ? 1 : 0, plat.width(), plat.height());
    const std::string state = buf;
    if (!force && state == lastPlayState) return;
    lastPlayState = state;
    std::lock_guard<std::mutex> lock(playMutex);
    for (uint64_t id : playIds)
        host->wsSend(id, state + "\"control\":" + (id == controller ? "1}" : "0}"), false);
}

std::string Service::url() const {
    if (!running()) return "";
    return "http://127.0.0.1:" + std::to_string(host->port()) + "/";
}

std::string Service::locateWebRoot(const std::string& configured) {
    namespace fs = std::filesystem;
    if (!configured.empty()) {
        const fs::path p(configured);
        return hasIndex(p) ? p.string() : std::string();
    }
    const fs::path exe(exeDir());
    const fs::path candidates[] = {
        exe / "assets/vision/web", exe / "../assets/vision/web", exe / "../share/torch/assets/vision/web",
        exe / "../../assets/vision/web", fs::path(TORCH_SOURCE_DIR) / "assets/vision/web",
        fs::current_path() / "assets/vision/web"};
    for (const auto& c : candidates)
        if (!c.empty() && hasIndex(c)) {
            std::error_code ec;
            const fs::path canon = fs::weakly_canonical(c, ec);
            return ec ? c.string() : canon.string();
        }
    return "";
}

void Service::startHost() {
    if (host && host->running()) return;
    auto& options = HookOptions::instance();
    configuredRoot = options.get("vision.web_root");
    activeRoot = locateWebRoot(configuredRoot);
    host = std::make_unique<Host>();
    Host::Options o;
    o.port = (uint16_t)options.getFloat("vision.port");
    o.loopbackOnly = !options.getBool("vision.bind_all");
    o.webRoot = activeRoot;
    activePort = o.port;
    activeBindAll = !o.loopbackOnly;
    host->setMapProvider([this](const std::string& map, const std::string& what, std::string& body,
                                std::string& mime) {
        std::lock_guard<std::mutex> lock(assetMutex);
        if (!haveAssets || lower(map) != mapAssets.map) return false;
        if (what == "info.json") { body = mapAssets.infoJson; mime = "application/json"; }
        else if (what == "terrain.bin") { body = mapAssets.terrainBin; mime = "application/octet-stream"; }
        else if (what == "objects.json") { body = mapAssets.objectsJson; mime = "application/json"; }
        else if (what == "interiors.bin") { body = mapAssets.interiorsBin; mime = "application/octet-stream"; }
        else if (what == "knowledge.json") { body = mapAssets.knowledgeJson; mime = "application/json"; }
        else return false;
        return true;
    });
    // A configured token works on loopback too; binding to the network always requires one.
    activeMode = playMode();
    configuredToken = options.get("vision.token");
    activeToken = configuredToken;
    if (activeBindAll && activeToken.empty()) {
        static const char* hex = "0123456789abcdef";
        std::random_device rd;
        for (int i = 0; i < 24; ++i) activeToken += hex[rd() & 15];
    }
    o.playEnabled = activeMode != "off";
    o.playTokenRequired = o.playEnabled && !activeToken.empty();
    for (bool wantsControl : {false, true}) {
        Host::WebSocketHandler h;
        h.authorize = [this](const std::string& query) {
            if (activeToken.empty()) return true;
            const std::string want = "token=" + encodePlayToken(activeToken);
            size_t at = 0;
            while (at <= query.size()) {
                size_t end = query.find('&', at);
                const std::string part = query.substr(at, end == std::string::npos ? std::string::npos : end - at);
                if (part.size() == want.size()) {
                    unsigned diff = 0;
                    for (size_t i = 0; i < part.size(); ++i) diff |= (unsigned)(part[i] ^ want[i]);
                    if (!diff) return true;
                }
                if (end == std::string::npos) break;
                at = end + 1;
            }
            return false;
        };
        h.onOpen = [this, mode = activeMode, wantsControl](uint64_t id, const std::string& query) {
            host->wsSend(id, std::string("{\"t\":\"hello\",\"mode\":\"") + mode + "\"}", false);
            if (mode == "off") return;
            {
                std::lock_guard<std::mutex> lock(playMutex);
                playIds.insert(id);
                if (wantsControl && mode == "control" && !controller) controller = id;
            }
            forcePlayState = true;
            const std::string options = "&" + query + "&";
            const uint8_t snapshotTextureMode = options.find("&snaptex=1&") == std::string::npos ? 0
                : options.find("&snaptexevict=1&") == std::string::npos ? 1 : 2;
            GLS::Stream::get().addClient(id, snapshotTextureMode);
        };
        h.onMessage = [this](uint64_t id, const std::string& m, bool binary) { if (!binary) handlePlayInput(id, m); };
        h.onClose = [this](uint64_t id) {
            {
                std::lock_guard<std::mutex> lock(playMutex);
                playIds.erase(id);
                if (controller == id) {
                    controller = 0;
                    if (Engine::instance().hasPlatform()) Engine::instance().platform().releaseRemoteInput();
                }
            }
            GLS::Stream::get().removeClient(id);
        };
        host->setWebSocket(wantsControl ? "/ws/control" : "/ws/play", std::move(h));
    }
    {
        GLS::Sink sink;
        sink.send = [this](uint64_t id, const std::string& msg) { return host && host->wsSend(id, msg, true); };
        sink.backlog = [this](uint64_t id) { return host ? host->wsBacklog(id) : (size_t)0; };
        sink.resync = [this](uint64_t id) {
            if (host) host->wsClose(id);
        };
        GLS::Stream::get().setSink(std::move(sink));
    }
    std::string err;
    if (!host->start(o, &err)) {
        error = err.empty() ? "could not start" : err;
        failed = true;
        Console::instance().printf(LogLevel::Error, "Vision: cannot listen on port %u: %s", (unsigned)o.port,
                                   error.c_str());
        host.reset();
        return;
    }
    error.clear();
    failed = false;
    publishedBoot.clear();
    publishedMap.clear();
    if (activeRoot.empty())
        Console::instance().printf(LogLevel::Warn,
            "Vision: the web page was not found (set hook.vision.web_root); the event stream and map files are still served");
    Console::instance().printf(LogLevel::Info, "Vision: %s%s  (web root %s)", url().c_str(),
                               activeBindAll ? " and on all interfaces" : "",
                               activeRoot.empty() ? "none" : activeRoot.c_str());
}

void Service::stopHost() {
    {
        std::lock_guard<std::mutex> lock(playMutex);
        for (uint64_t id : playIds) GLS::Stream::get().removeClient(id);
        playIds.clear();
        if (controller && Engine::instance().hasPlatform()) Engine::instance().platform().releaseRemoteInput();
        controller = 0;
    }
    if (host) {
        GLS::Stream::get().setSink(GLS::Sink{});
        host->stop();
        host.reset();
        Console::instance().printf(LogLevel::Info, "Vision: stopped");
    }
    haveFrame = false;
    publishedBoot.clear();
}

void Service::shutdown() { stopHost(); }

void Service::onCommand(const std::vector<std::string>& raw) {
    if (!enabled() || !running() || !haveFrame) return;
    static const bool trace = getenv("TORCH_VISION_TRACE") != nullptr;
    if (trace && !raw.empty() && (raw[0] == "ServerMessage" || raw[0] == "ChatMessage" || raw[0] == "MissionEnd")) {
        std::string line = "Vision cmd:";
        for (const auto& a : raw) line += " [" + a + "]";
        Console::instance().printf(LogLevel::Info, "%s", line.c_str());
    }
    std::vector<Event> events;
    std::vector<Chat> chat;
    messages.command(raw, events, chat);
    const double t = unixNow();
    for (Event& e : events) {
        const double* pos = nullptr;
        double p[3];
        const std::string& who = !e.victim.empty() && e.event == "kill" ? e.victim : e.who;
        for (const Player& pl : current.players)
            if (pl.hasPos && pl.name == who) {
                p[0] = pl.pos[0]; p[1] = pl.pos[1]; p[2] = pl.pos[2];
                pos = p;
                break;
            }
        if (e.event == "match-over") current.matchOver = true;
        host->publish("server", current.id, "event", eventJson(current, e, pos, t));
        eventLog.push_back(e);
        if (eventLog.size() > 60) eventLog.erase(eventLog.begin());
    }
    for (Chat& c : chat) {
        host->publish("server", current.id, "chat", chatJson(current, c, t));
        chatLog.push_back(c);
        if (chatLog.size() > 100) chatLog.erase(chatLog.begin());
    }
}

// The roster's player for a ghost: by target id, then by name.
static const DemoPlayerInfo* rosterFor(const std::vector<DemoPlayerInfo>& roster, const GhostEntry& g,
                                       const std::string& name) {
    if (g.targetId >= 0)
        for (const auto& p : roster)
            if (p.targetId == g.targetId) return &p;
    if (!name.empty())
        for (const auto& p : roster)
            if (p.name == name) return &p;
    return nullptr;
}

bool Service::collect(Game& game, Frame& f) {
    // Nothing to show on the shell or a loading screen: the world is not the mission's yet.
    if (game.state() != Game::Playing) return false;
    const DemoParser* parser = game.getDemoParser();
    const bool viaParser = parser && (game.isDemoPlaying() || game.isLiveClient());
    const bool viaConnection = !viaParser && game.isConnected();
    if (!viaParser && !viaConnection) return false;

    std::vector<int> indices;
    std::vector<DemoPlayerInfo> roster;
    auto ghostAt = [&](int i) -> const GhostEntry* {
        return viaParser ? parser->getGhostTracker().getGhost(i) : game.getLiveGhost(i);
    };
    std::string mission;
    if (viaParser) {
        indices = parser->getGhostTracker().getAllIndices();
        roster = parser->getPlayerInfo();
        mission = game.isLiveClient() && !game.getLiveMissionName().empty() ? game.getLiveMissionName()
                                                                              : missionBase(parser->currentMission());
        f.replay = !game.isLiveClient();
        f.replayTime = game.getDemoTime();
        f.replayTotal = game.getDemoTotalTime();
        if (f.replay) {
            f.recording = std::filesystem::path(Engine::instance().demoPath).filename().string();
            if (f.recording.empty()) f.recording = "recording";
        }
    } else {
        indices = game.getLiveGhostIndices();
        mission = game.getLiveMissionName();
        f.replay = false;
        f.replayTime = f.replayTotal = 0;
        f.recording.clear();
    }
    if (mission.empty()) return false;
    f.map = mission;
    f.gametype = game.liveMissionType();
    f.id = "torch";
    if (f.replay) f.name = f.recording;
    else if (auto* conn = game.activeConnection()) {
        char host[64];
        const uint32_t ip = conn->address().ip;
        snprintf(host, sizeof host, "%u.%u.%u.%u:%u", ip & 0xff, (ip >> 8) & 0xff, (ip >> 16) & 0xff,
                 (ip >> 24) & 0xff, (unsigned)conn->address().port);
        f.address = host;
        f.name = f.address;
        f.pingMs = (int)conn->ping();
    } else {
        f.name = "Live server (Torch client)";
    }

    f.players.clear();
    f.flags.clear();
    f.objects.clear();
    const int control = game.getControlGhostIndex();
    std::map<int, std::string> nameOf;  // ghost index -> player name, for flag carriers
    for (int index : indices) {
        const GhostEntry* g = ghostAt(index);
        if (!g) continue;
        if (ObserverParity::isPlayerClass(g->className)) {
            Player p;
            p.name = plainName(g->playerName);
            const DemoPlayerInfo* info = rosterFor(roster, *g, g->playerName);
            if (p.name.empty() && info) p.name = plainName(info->name);
            if (p.name.empty()) p.name = "Player " + std::to_string(index);
            p.team = info && info->teamId > 0 ? info->teamId : teamFor(*g);
            if (info) {
                if (info->score) { p.hasScore = true; p.score = *info->score; }
                if (info->ping > 0) p.ping = info->ping;
            }
            if (g->hasPosition) {
                const Vec3& at = g->hasRendered ? g->renderPos : g->position;
                p.hasPos = true;
                p.pos[0] = at.x; p.pos[1] = at.y; p.pos[2] = at.z;
            }
            if (g->hasRotation) {
                p.hasYaw = true;
                yawFromQuat(g->hasRendered ? g->renderRotation : g->rotation, p.yaw);
            }
            const float maxHp = g->maxHealth > 0 ? g->maxHealth : 100.0f;
            p.health = std::clamp(100.0 * g->health / maxHp, 0.0, 100.0);
            p.energy = std::clamp((double)g->energy, 0.0, 100.0);
            p.dead = g->health <= 0.0f || g->damageState >= 2;
            p.speed = std::sqrt((double)g->velocity.x * g->velocity.x + (double)g->velocity.y * g->velocity.y +
                                (double)g->velocity.z * g->velocity.z);
            p.controlled = index == control;
            {
                // TORCH_VISION_TRACE: is the page's yaw (0 = +Y, positive toward +X) the way the
                // player moves? Compares facing with the velocity heading of fast runners, both signs.
                static const bool trace = getenv("TORCH_VISION_TRACE") != nullptr;
                static double sumPlus = 0, sumMinus = 0;
                static int samples = 0;
                if (trace && p.hasYaw && p.speed > 12 && std::hypot((double)g->velocity.x, (double)g->velocity.y) > 10) {
                    const double heading = std::atan2((double)g->velocity.x, (double)g->velocity.y);
                    sumPlus += std::fabs(std::remainder(heading - p.yaw, 2 * kPiService));
                    sumMinus += std::fabs(std::remainder(heading + p.yaw, 2 * kPiService));
                    if (++samples % 400 == 0) {
                        Console::instance().printf(LogLevel::Info, "Vision yaw check: %d samples, mean error yaw=%.2f rad, -yaw=%.2f rad",
                                                   samples, sumPlus / samples, sumMinus / samples);
                    }
                }
            }
            int k = 0, d = 0;
            if (messages.kills(p.name, k, d)) { p.hasStats = true; p.kills = k; p.deaths = d; }
            nameOf[index] = p.name;
            f.players.push_back(std::move(p));
            continue;
        }
        if (g->isFlag) {
            Flag fl;
            fl.team = g->flagTeamId > 0 ? g->flagTeamId : teamFor(*g);
            if (g->hasPosition) {
                const Vec3& at = g->hasRendered ? g->renderPos : g->position;
                fl.hasPos = true;
                fl.pos[0] = at.x; fl.pos[1] = at.y; fl.pos[2] = at.z;
            }
            if (g->mountObject >= 0) {
                fl.status = "carried";
                f.flags.push_back(fl);
                f.flags.back().carrier = std::to_string(g->mountObject);  // resolved below
            } else {
                // At home when it rests on its authored stand; otherwise it was dropped.
                bool home = g->itemStatic;
                if (!home && fl.hasPos)
                    for (const MapObject& o : missionObjects) {
                        if ((o.kind != "flagstand" && o.kind != "flag") || (o.team != fl.team && o.team != 0)) continue;
                        const double dx = o.pos[0] - fl.pos[0], dy = o.pos[1] - fl.pos[1];
                        if (dx * dx + dy * dy < 12.0 * 12.0) { home = true; break; }
                    }
                fl.status = home ? "home" : "dropped";
                f.flags.push_back(fl);
            }
            continue;
        }
        const std::string kind = objectKind(*g);
        if (!kind.empty() && g->hasPosition && index >= 0 && index < 1024) {
            WorldObject o;
            o.id = index;
            o.kind = kind;
            o.team = teamFor(*g);
            const Vec3& at = g->hasRendered ? g->renderPos : g->position;
            o.pos[0] = at.x; o.pos[1] = at.y; o.pos[2] = at.z;
            o.destroyed = g->damageState >= 2;
            f.objects.push_back(std::move(o));
        }
    }
    // A dead player's body stays ghosted next to the respawned player of the same name: one row each.
    {
        std::vector<Player> unique;
        for (Player& pl : f.players) {
            auto same = std::find_if(unique.begin(), unique.end(), [&](const Player& o) { return o.name == pl.name; });
            if (same == unique.end()) unique.push_back(std::move(pl));
            else if ((same->dead && !pl.dead) || (pl.controlled && !same->controlled)) *same = std::move(pl);
        }
        f.players = std::move(unique);
    }
    // Players the server lists but does not ghost to this client (out of scope): on the
    // scoreboard with what the roster knows, no position.
    for (const DemoPlayerInfo& info : roster) {
        const std::string name = plainName(info.name);
        if (name.empty() || std::any_of(f.players.begin(), f.players.end(), [&](const Player& o) { return o.name == name; }))
            continue;
        Player p;
        p.name = name;
        p.team = info.teamId > 0 ? info.teamId : 0;
        if (info.score) { p.hasScore = true; p.score = *info.score; }
        if (info.ping > 0) p.ping = info.ping;
        p.outOfScope = true;
        int k = 0, d = 0;
        if (messages.kills(p.name, k, d)) { p.hasStats = true; p.kills = k; p.deaths = d; }
        f.players.push_back(std::move(p));
    }
    // A carried flag has no position of its own: it moves with the carrier.
    for (Flag& fl : f.flags) {
        if (fl.status != "carried") continue;
        const int parent = atoi(fl.carrier.c_str());
        fl.carrier.clear();
        if (auto it = nameOf.find(parent); it != nameOf.end()) {
            fl.carrier = it->second;
            for (const Player& p : f.players)
                if (p.name == fl.carrier && p.hasPos) {
                    fl.hasPos = true;
                    fl.pos[0] = p.pos[0]; fl.pos[1] = p.pos[1]; fl.pos[2] = p.pos[2];
                }
        }
    }
    // Flags the ghosts do not show but the server announced.
    for (int team = 1; team <= 2; ++team) {
        const bool seen = std::any_of(f.flags.begin(), f.flags.end(), [&](const Flag& fl) { return fl.team == team; });
        const auto& note = messages.flagNote(team);
        if (!seen && note.status != "home" && !note.carrier.empty()) {
            Flag fl;
            fl.team = team;
            fl.status = note.status;
            fl.carrier = note.carrier;
            for (const Player& p : f.players)
                if (p.name == note.carrier && p.hasPos) {
                    fl.hasPos = true;
                    fl.pos[0] = p.pos[0]; fl.pos[1] = p.pos[1]; fl.pos[2] = p.pos[2];
                }
            f.flags.push_back(std::move(fl));
        }
    }
    // Carried flags the page treats as flags: drop ones without a position.
    f.flags.erase(std::remove_if(f.flags.begin(), f.flags.end(), [](const Flag& fl) { return !fl.hasPos; }),
                  f.flags.end());

    // Scores: what the server announced; else the observer connection's.
    f.hasTeamScores = messages.hasTeamScores();
    for (int t = 1; t <= 2; ++t) {
        f.teamScores[t - 1] = messages.teamScore(t);
        f.teamNames[t - 1] = messages.teamName(t);
    }
    if (!f.hasTeamScores) {
        for (const auto& [id, ts] : game.getLiveTeamScores())
            if (id >= 1 && id <= 2) {
                f.hasTeamScores = true;
                f.teamScores[id - 1] = ts.score;
                f.teamNames[id - 1] = ts.name;
            }
    }
    f.matchOver = messages.matchOver() || game.liveMatchEnded();

    const auto& area = game.world().missionArea;
    f.area = Area{};
    if (area.valid) {
        f.area.valid = true;
        f.area.x = area.x;
        f.area.y = -area.z;  // engine Z is Torque -Y
        f.area.w = area.width;
        f.area.h = area.height;
    }
    return true;
}

void Service::buildAssets(Game& game, const std::string& mission) {
    MapAssets a;
    a.map = lower(mission);
    a.knowledgeJson = "{\"cells\":{},\"discrepancies\":{}}";
    TerrainBlock* tb = game.world().terrain();
    if (tb && tb->loaded && !tb->heights.empty()) {
        Area area;
        const auto& ma = game.world().missionArea;
        if (ma.valid) { area.valid = true; area.x = ma.x; area.y = -ma.z; area.w = ma.width; area.h = ma.height; }
        // torch keeps heights in metres (the .ter file's 11.5 fixed point divided by 32);
        // send them back in the file's own 1/32 m steps.
        const double scale = 1.0 / 32.0 * tb->heightScale;
        a.infoJson = buildInfoJson(tb->size, tb->squareSize, tb->worldOffset.x, -tb->worldOffset.z, scale, area);
        a.terrainBin = packTerrain(tb->heights, scale);
        // Mission objects with their teams, from the .mis the mission was built from.
        std::vector<MapObject> objects;
        std::string path, content;
        if (resolveMissionFile(Engine::instance().fs(), mission, path, content)) {
            const auto parsed = parseMisFile(content);
            for (const MisObject& o : parsed) {
                const std::string data = getProp(o.props, "datablock");
                const std::string kind = classifyMissionObject(o.className, data);
                const std::string position = getProp(o.props, "position");
                if (kind.empty() || position.empty()) continue;
                MapObject m;
                m.kind = kind;
                m.name = o.objName;
                m.data = data;
                m.team = o.teamId;
                if (!m.team) m.team = o.objName.rfind("Team1", 0) == 0 ? 1 : o.objName.rfind("Team2", 0) == 0 ? 2 : 0;
                const Point3F p = parsePos(position);
                m.pos[0] = std::round(p.x * 100) / 100;
                m.pos[1] = std::round(p.y * 100) / 100;
                m.pos[2] = std::round(p.z * 100) / 100;
                objects.push_back(std::move(m));
            }
        }
        a.objectsJson = buildObjectsJson(area, objects);
        missionObjects = objects;
        // Interior hulls: the loaded world's collision triangles, back in Torque space
        // (engine (x, y, z) is Torque (x, -z, y)).
        const auto& tris = game.world().collision().triangles;
        std::string& bin = a.interiorsBin;
        bin.reserve(tris.size() * 36);
        auto put = [&bin](const Point3F& v) {
            const float out[3] = {v.x, -v.z, v.y};
            bin.append(reinterpret_cast<const char*>(out), sizeof out);
        };
        for (const CollisionTri& t : tris) {
            if (t.forceField) continue;
            put(t.v0); put(t.v1); put(t.v2);
        }
    }
    if (!tb || !tb->loaded) missionObjects.clear();
    std::lock_guard<std::mutex> lock(assetMutex);
    mapAssets = std::move(a);
    haveAssets = !mapAssets.infoJson.empty();
    // Not built yet (no terrain during a load): try again on the next tick.
    assetsFor = haveAssets ? mission : std::string();
}

void Service::publishFrame(double now, bool forceHello) {
    const double t = unixNow();
    const bool newHello = forceHello || current.boot != publishedBoot || current.map != publishedMap ||
                          now - lastHello > 5.0;
    if (newHello) {
        host->publish("server", current.id, "hello", helloJson(current, t));
        publishedBoot = current.boot;
        publishedMap = current.map;
        lastHello = now;
    }
    host->publish("server", current.id, "state", stateJson(current, t));
}

void Service::update(Game& game, double now) {
    const bool want = enabled();
    auto& opts = HookOptions::instance();
    bool optionsChanged = (uint16_t)opts.getFloat("vision.port") != activePort ||
                                opts.getBool("vision.bind_all") != activeBindAll || playMode() != activeMode ||
                                opts.get("vision.token") != configuredToken || opts.get("vision.web_root") != configuredRoot;
    if (want && !host && (!failed || optionsChanged)) { startHost(); optionsChanged = false; }
    if (!want && host) stopHost();
    if (!want) {
        failed = false;  // a later enable tries again
        return;
    }
    if (!host) {
        // A failed start retries when the options change (the dev panel's toggle clears failed).
        return;
    }
    // A mode/token change must also revoke existing browser controls.
    if (optionsChanged) {
        stopHost();
        startHost();
        if (!host) return;
    }
    if (GLS::Stream::get().clientCount() > 0) sendPlayState(forcePlayState.exchange(false));
    if (now - lastTick < 0.1) return;
    lastTick = now;
    static bool tapped = false;
    if (!tapped) {
        game.setCommandTap([this](const std::vector<std::string>& raw) { onCommand(raw); });
        tapped = true;
    }

    Frame f;
    f.id = "torch";
    if (!collect(game, f)) {
        if (haveFrame) {
            host->publish("server", current.id, "source_expired",
                          std::string("{\"v\":1,\"src\":\"server\",\"id\":\"") + current.id +
                              "\",\"kind\":\"source_expired\",\"t\":" + std::to_string(unixNow()) + "}");
            haveFrame = false;
            sessionKey.clear();
        }
        return;
    }
    const std::string key = f.map + "|" + f.recording + "|" + f.address + "|" + (f.replay ? "r" : "l");
    if (key != sessionKey) {
        sessionKey = key;
        ++sessionCounter;
        messages.reset();
        eventLog.clear();
        chatLog.clear();
        char boot[64];
        snprintf(boot, sizeof boot, "%lld-%d", (long long)unixNow(), sessionCounter);
        current.boot = boot;
    }
    // The page asks for /map/<name>/... as soon as it sees the map, so the files must exist
    // before the first message: wait for the terrain to finish loading (a mission without any
    // terrain publishes after a few seconds with no map files).
    static double assetsWaitStart = 0;
    if (lower(f.map) != lower(assetsFor)) {
        buildAssets(game, f.map);
        if (lower(f.map) != lower(assetsFor)) {
            if (assetsWaitStart == 0) assetsWaitStart = now;
            if (now - assetsWaitStart < 5.0) return;
            assetsFor = f.map;
        }
        assetsWaitStart = 0;
    }
    // A demo that restarts or seeks backwards starts its tallies over.
    static double lastReplayTime = 0;
    if (f.replay) {
        if (f.replayTime + 1.0 < lastReplayTime) { messages.reset(); eventLog.clear(); chatLog.clear(); }
        lastReplayTime = f.replayTime;
    }
    // Re-collect the tallies now that a reset may have cleared them.
    const std::string boot = current.boot;
    current = std::move(f);
    current.boot = boot;
    haveFrame = true;
    publishFrame(now, false);
}

} // namespace Vision
